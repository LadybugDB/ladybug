#include <algorithm>

#include "binder/expression/property_expression.h"
#include "main/client_context.h"
#include "planner/operator/persistent/logical_delete.h"
#include "planner/operator/persistent/logical_insert.h"
#include "planner/operator/persistent/logical_merge.h"
#include "planner/operator/persistent/logical_set.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/plan_subquery_helpers.h"
#include "planner/planner.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

// Correlated variant of tryPlanQueryPrimaryKeyLookup for OPTIONAL MATCH: when the optional
// clause matches a single node by primary key against outer expressions (e.g.
// OPTIONAL MATCH (p:Post {ID: msgId})), plan the right side as an expressions scan of the
// correlated bindings feeding a keyed PK lookup, then LEFT-hash-join as usual. PK
// uniqueness guarantees at most one match per outer row, so this preserves Left Join
// semantics exactly while avoiding a full node-table scan (which the generic correlated
// path would build). Returns false (caller falls back) when inapplicable.
bool Planner::findCorrelatedPrimaryKeyLookupKey(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, const expression_vector& corrExprs,
    const Schema& outerSchema, std::shared_ptr<Expression>& key,
    expression_vector& residualPredicates) {
    key = nullptr;
    residualPredicates.clear();
    if (queryGraphCollection.getNumQueryGraphs() != 1) {
        return false;
    }
    auto queryGraph = queryGraphCollection.getQueryGraph(0);
    if (queryGraph->getNumQueryNodes() != 1 || queryGraph->getNumQueryRels() != 0) {
        return false;
    }
    auto node = queryGraph->getQueryNode(0);
    auto tableIDs = node->getTableIDs();
    if (tableIDs.size() != 1) {
        return false;
    }
    auto tableID = tableIDs[0];
    auto* table =
        storage::StorageManager::tryGetNativeNodeTable(*clientContext, *node->getEntry(0));
    if (!table || !table->hasUsablePrimaryKeyIndex()) {
        return false;
    }
    std::unordered_set<std::string> corrNames;
    for (auto& expr : corrExprs) {
        corrNames.insert(expr->getUniqueName());
    }
    for (auto& predicate : predicates) {
        if (predicate->expressionType != ExpressionType::EQUALS) {
            residualPredicates.push_back(predicate);
            continue;
        }
        auto lhs = predicate->getChild(0);
        auto rhs = predicate->getChild(1);
        if (isNodePrimaryKey(*rhs, *node, tableID)) {
            std::swap(lhs, rhs);
        }
        // The key must be computable from the correlated bindings alone: every outer
        // expression it depends on has to be part of the expressions scan below.
        // A constant key (no outer dependents) never qualifies, so this check cannot
        // steal legs the unnest branch serves.
        auto usableKey = false;
        if (key == nullptr && isNodePrimaryKey(*lhs, *node, tableID)) {
            usableKey = true;
            for (auto& dep : getDependentExprs(rhs, outerSchema)) {
                if (!corrNames.contains(dep->getUniqueName())) {
                    usableKey = false;
                    break;
                }
            }
            if (getDependentExprs(rhs, outerSchema).empty()) {
                usableKey = false;
            }
        }
        if (!usableKey) {
            residualPredicates.push_back(predicate);
            continue;
        }
        key = rhs;
    }
    if (key == nullptr) {
        return false;
    }
    return true;
}

bool Planner::tryPlanCorrelatedPrimaryKeyLookup(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, const expression_vector& corrExprs,
    const Schema& outerSchema, cardinality_t corrExprsCard, LogicalPlan& rightPlan) {
    if (!clientContext->getClientConfig()->enablePlanOptimizer) {
        return false;
    }
    std::shared_ptr<Expression> key;
    expression_vector residualPredicates;
    if (!findCorrelatedPrimaryKeyLookupKey(queryGraphCollection, predicates, corrExprs, outerSchema,
            key, residualPredicates)) {
        return false;
    }
    // Re-derive the validated single node/table (infallible: the finder above checked
    // this exact shape).
    auto node = queryGraphCollection.getQueryGraph(0)->getQueryNode(0);
    auto tableID = node->getTableIDs()[0];
    appendExpressionsScan(corrExprs, rightPlan);
    rightPlan.getLastOperator()->setCardinality(corrExprsCard);
    appendDistinct(corrExprs, rightPlan);
    appendQueryPrimaryKeyLookup(*node, tableID, std::move(key), rightPlan);
    appendFilters(residualPredicates, rightPlan);
    return true;
}

template<typename INFO>
static bool infosWriteTable(const std::vector<INFO>& infos, table_id_t tableID) {
    return std::any_of(infos.begin(), infos.end(), [&](const INFO& info) {
        return info.pattern->template constCast<NodeOrRelExpression>().getTableIDsSet().contains(
            tableID);
    });
}

static bool writesTable(const LogicalOperator& op, table_id_t tableID) {
    switch (op.getOperatorType()) {
    case LogicalOperatorType::INSERT: {
        if (infosWriteTable(op.constCast<LogicalInsert>().getInfos(), tableID)) {
            return true;
        }
    } break;
    case LogicalOperatorType::SET_PROPERTY: {
        if (infosWriteTable(op.constCast<LogicalSetProperty>().getInfos(), tableID)) {
            return true;
        }
    } break;
    case LogicalOperatorType::DELETE: {
        if (infosWriteTable(op.constCast<LogicalDelete>().getInfos(), tableID)) {
            return true;
        }
    } break;
    case LogicalOperatorType::MERGE: {
        auto& merge = op.constCast<LogicalMerge>();
        if (infosWriteTable(merge.getInsertNodeInfos(), tableID) ||
            infosWriteTable(merge.getOnCreateSetNodeInfos(), tableID) ||
            infosWriteTable(merge.getOnMatchSetNodeInfos(), tableID)) {
            return true;
        }
    } break;
    default:
        break;
    }
    for (auto& child : op.getChildren()) {
        if (writesTable(*child, tableID)) {
            return true;
        }
    }
    return false;
}

// The lookup writes into the group of the key's inputs, so they must all be in one group.
static bool dependsOnOneGroup(const std::shared_ptr<Expression>& expression, const Schema& schema) {
    const auto dependentExprs = getDependentExprs(expression, schema);
    if (dependentExprs.empty()) {
        return false;
    }
    const auto groupPos = schema.getGroupPos(*dependentExprs[0]);
    for (auto& dependentExpr : dependentExprs) {
        if (schema.getGroupPos(*dependentExpr) != groupPos) {
            return false;
        }
    }
    return true;
}

// The first equality between the node's primary key and an expression of the input rows
// becomes the lookup key; its predicate is marked as used.
static std::shared_ptr<Expression> findQueryPrimaryKeyLookupKey(const NodeExpression& node,
    table_id_t tableID, const expression_vector& predicates, const Schema& schema,
    std::vector<bool>& usedPredicates) {
    for (auto i = 0u; i < predicates.size(); ++i) {
        auto& predicate = predicates[i];
        if (usedPredicates[i] || predicate->expressionType != ExpressionType::EQUALS) {
            continue;
        }
        auto lhs = predicate->getChild(0);
        auto rhs = predicate->getChild(1);
        if (isNodePrimaryKey(*rhs, node, tableID)) {
            std::swap(lhs, rhs);
        }
        if (isNodePrimaryKey(*lhs, node, tableID) && schema.evaluable(*rhs) &&
            dependsOnOneGroup(rhs, schema)) {
            usedPredicates[i] = true;
            return rhs;
        }
    }
    return nullptr;
}

// Each disconnected node of the clause, e.g. both nodes of
// MATCH (a {id: r.src}), (b {id: r.dst}), gets its own lookup. Keys are resolved against the
// input rows only, so a key that refers to another node of the clause keeps the join plan.
bool Planner::tryPlanQueryPrimaryKeyLookup(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, LogicalPlan& plan) {
    struct Lookup {
        std::shared_ptr<NodeExpression> node;
        table_id_t tableID;
        std::shared_ptr<Expression> key;
    };
    if (queryGraphCollection.getNumQueryGraphs() == 0) {
        return false;
    }
    std::vector<bool> usedPredicates(predicates.size(), false);
    std::vector<Lookup> lookups;
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        if (queryGraph->getNumQueryNodes() != 1 || queryGraph->getNumQueryRels() != 0) {
            return false;
        }
        auto node = queryGraph->getQueryNode(0);
        auto tableIDs = node->getTableIDs();
        if (tableIDs.size() != 1 || plan.getSchema()->isExpressionInScope(*node->getInternalID())) {
            return false;
        }
        auto* table =
            storage::StorageManager::tryGetNativeNodeTable(*clientContext, *node->getEntry(0));
        if (!table || !table->hasUsablePrimaryKeyIndex()) {
            return false;
        }
        auto key = findQueryPrimaryKeyLookupKey(*node, tableIDs[0], predicates, *plan.getSchema(),
            usedPredicates);
        if (key == nullptr) {
            return false;
        }
        lookups.push_back({std::move(node), tableIDs[0], std::move(key)});
    }
    // The lookups run in the pipeline of the earlier clauses, so writes to a looked-up table must
    // finish first or a row misses the writes of later rows. Accumulating only merges groups, so
    // each key still reads one group.
    if (std::any_of(lookups.begin(), lookups.end(), [&](const Lookup& lookup) {
            return writesTable(*plan.getLastOperator(), lookup.tableID);
        })) {
        tryAppendAccumulate(plan);
    }
    for (auto& lookup : lookups) {
        appendQueryPrimaryKeyLookup(*lookup.node, lookup.tableID, lookup.key, plan);
    }
    expression_vector residualPredicates;
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (!usedPredicates[i]) {
            residualPredicates.push_back(predicates[i]);
        }
    }
    appendFilters(residualPredicates, plan);
    return true;
}

void Planner::appendQueryPrimaryKeyLookup(const NodeExpression& node, table_id_t tableID,
    std::shared_ptr<Expression> key, LogicalPlan& plan) {
    // Same rule as FactorizationRewriter (which strips and re-derives these flattens): the key's
    // group stays unflat so the lookup probes a vector of keys per call, and planning sees the
    // schema it will run with.
    appendFlattens(LogicalQueryPrimaryKeyLookup::getGroupsPosToFlatten(key, true /* batchKeys */,
                       *plan.getSchema()),
        plan);
    auto properties = getProperties(node);
    properties.erase(std::remove_if(properties.begin(), properties.end(),
                         [](const std::shared_ptr<Expression>& expression) {
                             return expression->constCast<PropertyExpression>().isInternalID();
                         }),
        properties.end());
    const auto dependentExprs = getDependentExprs(key, *plan.getSchema());
    DASSERT(!dependentExprs.empty());
    const auto outputGroupPos = plan.getSchema()->getGroupPos(*dependentExprs[0]);
    for ([[maybe_unused]] auto& dependentExpr : dependentExprs) {
        DASSERT(plan.getSchema()->getGroupPos(*dependentExpr) == outputGroupPos);
    }
    auto lookup = std::make_shared<LogicalQueryPrimaryKeyLookup>(tableID, node.getInternalID(),
        properties, std::move(key), outputGroupPos, plan.getLastOperator(), true /* batchKeys */);
    lookup->computeFactorizedSchema();
    lookup->setCardinality(plan.getCardinality());
    plan.setLastOperator(std::move(lookup));
}

} // namespace planner
} // namespace lbug
