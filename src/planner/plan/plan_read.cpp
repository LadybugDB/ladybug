#include <algorithm>

#include "binder/binder.h"
#include "binder/expression/property_expression.h"
#include "binder/expression_visitor.h"
#include "binder/query/reading_clause/bound_load_from.h"
#include "binder/query/reading_clause/bound_match_clause.h"
#include "binder/query/reading_clause/bound_table_function_call.h"
#include "binder/query/reading_clause/bound_unwind_clause.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "main/client_context.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/planner.h"
#include "storage/storage_manager.h"
#include "transaction/transaction.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

void Planner::planReadingClause(const BoundReadingClause& readingClause, LogicalPlan& plan) {
    switch (readingClause.getClauseType()) {
    case ClauseType::MATCH: {
        planMatchClause(readingClause, plan);
    } break;
    case ClauseType::UNWIND: {
        planUnwindClause(readingClause, plan);
    } break;
    case ClauseType::TABLE_FUNCTION_CALL: {
        planTableFunctionCall(readingClause, plan);
    } break;
    case ClauseType::LOAD_FROM: {
        planLoadFrom(readingClause, plan);
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

void Planner::planMatchClause(const BoundReadingClause& readingClause, LogicalPlan& plan) {
    auto& boundMatchClause = readingClause.constCast<BoundMatchClause>();
    auto queryGraphCollection = boundMatchClause.getQueryGraphCollection();
    auto predicates = boundMatchClause.getConjunctivePredicates();
    switch (boundMatchClause.getMatchClauseType()) {
    case MatchClauseType::MATCH: {
        if (plan.isEmpty()) {
            auto info = QueryGraphPlanningInfo();
            info.predicates = predicates;
            info.hint = boundMatchClause.getHint();
            plan = planQueryGraphCollection(*queryGraphCollection, info);
        } else {
            planRegularMatch(*queryGraphCollection, predicates, plan, boundMatchClause.getHint());
        }
    } break;
    case MatchClauseType::OPTIONAL_MATCH: {
        planOptionalMatch(*queryGraphCollection, predicates, nullptr /* mark */,
            boundMatchClause.getMatchedFlag(), plan, boundMatchClause.getHint());
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

void Planner::planUnwindClause(const BoundReadingClause& boundReadingClause, LogicalPlan& plan) {
    if (plan.isEmpty()) { // UNWIND [1, 2, 3, 4] AS x RETURN x
        appendDummyScan(plan);
    }
    appendUnwind(boundReadingClause, plan);
    auto& unwindClause = boundReadingClause.constCast<BoundUnwindClause>();
    if (unwindClause.getNode() != nullptr) {
        unwoundNodes.push_back({unwindClause.getNode(), unwindClause.getOutExpr()});
    }
}

static bool hasOnlyNativeTables(const main::ClientContext& context, const NodeExpression& node) {
    auto entries = node.getEntries();
    return !entries.empty() && std::ranges::all_of(entries, [&](const auto* entry) {
        return storage::StorageManager::tryGetNativeNodeTable(context, *entry) != nullptr;
    });
}

// A node that UNWIND creates has the catalog entries of its tables but no database names, so the
// scan of getNodePropertyScanPlan resolves each table by its ID, in this database first. That is
// reliable only if every entry is a node table of this database's own catalog, not one of an
// attached database, and is not read through a scan function.
static bool hasOnlyLocalTables(const main::ClientContext& context, const NodeExpression& node) {
    auto* catalog = catalog::Catalog::Get(context);
    auto* transaction = transaction::Transaction::Get(context);
    auto entries = node.getEntries();
    return !entries.empty() && std::ranges::all_of(entries, [&](const auto* entry) {
        const auto tableID = entry->getTableID();
        if (entry->getType() != catalog::CatalogEntryType::NODE_TABLE_ENTRY ||
            !catalog->containsTable(transaction, tableID) ||
            catalog->getTableCatalogEntry(transaction, tableID) != entry) {
            return false;
        }
        const auto& nodeEntry = entry->template constCast<catalog::NodeTableCatalogEntry>();
        return !nodeEntry.getScanFunction().has_value() &&
               nodeEntry.getReferencedEntry() == nullptr;
    });
}

// Whether a write runs between the operator that put the expression into scope and this one. A
// CREATE does not count: it changes no property of a node that is already in the rows.
static bool isWrittenSinceRead(const LogicalOperator& op, const Expression& expression) {
    if (op.getOperatorType() != LogicalOperatorType::INSERT &&
        LogicalOperatorUtils::isUpdate(op.getOperatorType())) {
        return true;
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        auto child = op.getChild(i);
        if (child->getSchema()->isExpressionInScope(expression) &&
            isWrittenSinceRead(*child, expression)) {
            return true;
        }
    }
    return false;
}

// Until the query writes, the list element holds the node's current values, and its fields can be
// read as the node's properties.
bool Planner::tryAppendElementProperties(const UnwoundNode& unwound,
    const expression_vector& properties, LogicalPlan& plan) {
    auto& element = unwound.element;
    auto& type = element->getDataType();
    if (hasPlannedUpdate || !plan.getSchema()->isExpressionInScope(*element) ||
        type.getLogicalTypeID() != LogicalTypeID::NODE) {
        return false;
    }
    auto projected = plan.getSchema()->getExpressionsInScope();
    expression_map<std::shared_ptr<Expression>> outputs;
    Binder binder(clientContext);
    for (auto& property : properties) {
        auto name = property->constCast<PropertyExpression>().getPropertyName();
        const auto idx = StructType::getFieldIdx(type, name);
        if (idx == INVALID_STRUCT_FIELD_IDX ||
            StructType::getField(type, idx).getType() != property->getDataType()) {
            return false;
        }
        auto field = binder.getExpressionBinder()->bindStructPropertyExpression(element, name);
        // This binder numbers names from 0 again, so the literal with the field's name could get
        // the name of a variable of the query, e.g. _0_id.
        field->getChild(1)->setUniqueName("_field_" + property->getUniqueName());
        field->setUniqueName(property->getUniqueName());
        outputs.insert({field, property});
        projected.push_back(std::move(field));
    }
    auto projection = std::make_shared<LogicalProjection>(std::move(projected),
        plan.getLastOperator(), std::move(outputs));
    projection->computeFactorizedSchema();
    projection->setCardinality(plan.getCardinality());
    plan.setLastOperator(std::move(projection));
    return true;
}

// A node that UNWIND takes out of a list arrives with its ID and the list element. Before a clause
// uses it, its properties are added to the outer rows: from the element or, once the query has
// written, from the table. The clause and the later ones up to the next WITH read them from there,
// as for a node an earlier MATCH scanned. A subquery returns none of them, so only the ones it
// reads are added. A write can leave the rows of one node with values read before different writes,
// so the ones a later clause reads are then dropped and fetched again. After a write, the outer
// rows are accumulated first, so the fetch reads the writes.
void Planner::appendUnwoundNodeProperties(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& clauseExpressions, bool onlyRead, LogicalPlan& plan) {
    auto collector = PropertyExprCollector();
    for (auto& expression : clauseExpressions) {
        collector.visit(expression);
    }
    auto readProperties = collector.getPropertyExprs();
    expression_set read{readProperties.begin(), readProperties.end()};
    for (auto& unwound : unwoundNodes) {
        if (queryGraphCollection.contains(unwound.node->getUniqueName())) {
            appendUnwoundNodeProperties(unwound, read, onlyRead, plan);
        }
    }
}

void Planner::appendUnwoundNodeProperties(const UnwoundNode& unwound, const expression_set& read,
    bool onlyRead, LogicalPlan& plan) {
    auto& node = unwound.node;
    auto nodeID = node->getInternalID();
    auto& schema = *plan.getSchema();
    if (!schema.isExpressionInScope(*nodeID)) {
        return;
    }
    expression_vector properties;
    expression_set stale;
    for (auto& property : getProperties(*node)) {
        if (property->constCast<PropertyExpression>().isInternalID()) {
            continue;
        }
        if (!schema.isExpressionInScope(*property)) {
            if (!onlyRead || read.contains(property)) {
                properties.push_back(property);
            }
        } else if (read.contains(property) &&
                   isWrittenSinceRead(*plan.getLastOperator(), *property)) {
            stale.insert(property);
            properties.push_back(property);
        }
    }
    if (properties.empty() || tryAppendElementProperties(unwound, properties, plan) ||
        !hasOnlyLocalTables(*clientContext, *node)) {
        return;
    }
    if (!stale.empty()) {
        expression_vector kept;
        for (auto& expression : schema.getExpressionsInScope()) {
            if (!stale.contains(expression)) {
                kept.push_back(expression);
            }
        }
        appendProjection(kept, plan);
    }
    const auto afterWrites = plan.hasUpdate();
    if (afterWrites) {
        tryAppendAccumulate(plan);
    }
    if (hasOnlyNativeTables(*clientContext, *node)) {
        appendFlattens(LogicalQueryPrimaryKeyLookup::getGroupsPosToFlatten(nodeID,
                           true /* batchKeys */, *plan.getSchema()),
            plan);
        auto lookup = std::make_shared<LogicalQueryPrimaryKeyLookup>(node->getTableIDs(), nodeID,
            properties, nodeID, plan.getSchema()->getGroupPos(*nodeID), plan.getLastOperator(),
            true /* batchKeys */, true /* keepUnmatched */);
        lookup->computeFactorizedSchema();
        lookup->setCardinality(plan.getCardinality());
        plan.setLastOperator(std::move(lookup));
        return;
    }
    cardinalityEstimator.init(*node);
    auto scanPlan = getNodePropertyScanPlan(*node);
    appendHashJoin(expression_vector{nodeID}, JoinType::LEFT, plan, scanPlan, plan);
    if (afterWrites) {
        plan.getLastOperator()->cast<LogicalHashJoin>().getSIPInfoUnsafe().direction =
            SIPDirection::PROBE_TO_BUILD;
    }
}

class PredicatesDependencyAnalyzer {
public:
    explicit PredicatesDependencyAnalyzer(const expression_vector& outputColumns) {
        for (auto& column : outputColumns) {
            columnNameSet.insert(column->getUniqueName());
        }
    }

    void analyze(const expression_vector& predicates) {
        predicatesDependsOnlyOnOutputColumns.clear();
        predicatesWithOtherDependencies.clear();
        for (auto& predicate : predicates) {
            if (hasExternalDependency(predicate)) {
                predicatesWithOtherDependencies.push_back(predicate);
            } else {
                predicatesDependsOnlyOnOutputColumns.push_back(predicate);
            }
        }
    }

private:
    bool hasExternalDependency(const std::shared_ptr<Expression>& expression) {
        auto collector = DependentVarNameCollector();
        collector.visit(expression);
        for (auto& name : collector.getVarNames()) {
            if (!columnNameSet.contains(name)) {
                return true;
            }
        }
        return false;
    }

public:
    expression_vector predicatesDependsOnlyOnOutputColumns;
    expression_vector predicatesWithOtherDependencies;

private:
    std::unordered_set<std::string> columnNameSet;
};

void Planner::planTableFunctionCall(const BoundReadingClause& readingClause, LogicalPlan& plan) {
    auto& boundCall = readingClause.constCast<BoundTableFunctionCall>();
    auto analyzer = PredicatesDependencyAnalyzer(boundCall.getBindData()->columns);
    analyzer.analyze(boundCall.getConjunctivePredicates());
    DASSERT(boundCall.getTableFunc().getLogicalPlanFunc);
    boundCall.getTableFunc().getLogicalPlanFunc(this, readingClause,
        analyzer.predicatesDependsOnlyOnOutputColumns, plan);
    if (!analyzer.predicatesWithOtherDependencies.empty()) {
        appendFilters(analyzer.predicatesWithOtherDependencies, plan);
    }
}

void Planner::planLoadFrom(const BoundReadingClause& readingClause, LogicalPlan& plan) {
    auto& loadFrom = readingClause.constCast<BoundLoadFrom>();
    auto analyzer = PredicatesDependencyAnalyzer(loadFrom.getInfo()->bindData->columns);
    analyzer.analyze(loadFrom.getConjunctivePredicates());
    auto op = getTableFunctionCall(*loadFrom.getInfo());
    planReadOp(std::move(op), analyzer.predicatesDependsOnlyOnOutputColumns, plan);
    if (!analyzer.predicatesWithOtherDependencies.empty()) {
        appendFilters(analyzer.predicatesWithOtherDependencies, plan);
    }
}

void Planner::planReadOp(std::shared_ptr<LogicalOperator> op, const expression_vector& predicates,
    LogicalPlan& plan) {
    if (!plan.isEmpty()) {
        auto tmpPlan = LogicalPlan();
        tmpPlan.setLastOperator(std::move(op));
        if (!predicates.empty()) {
            appendFilters(predicates, tmpPlan);
        }
        appendCrossProduct(plan, tmpPlan, plan);
    } else {
        plan.setLastOperator(std::move(op));
        if (!predicates.empty()) {
            appendFilters(predicates, plan);
        }
    }
}

} // namespace planner
} // namespace lbug
