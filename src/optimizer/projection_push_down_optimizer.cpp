#include "optimizer/projection_push_down_optimizer.h"

#include <algorithm>

#include "binder/expression/lambda_expression.h"
#include "binder/expression/subquery_expression.h"
#include "binder/expression_visitor.h"
#include "function/gds/gds_function_collection.h"
#include "function/gds/rec_joins.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/extend/logical_recursive_extend.h"
#include "planner/operator/logical_accumulate.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_intersect.h"
#include "planner/operator/logical_node_label_filter.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_path_property_probe.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/logical_table_function_call.h"
#include "planner/operator/logical_unwind.h"
#include "planner/operator/logical_unwind_deduplicate.h"
#include "planner/operator/persistent/logical_copy_from.h"
#include "planner/operator/persistent/logical_delete.h"
#include "planner/operator/persistent/logical_insert.h"
#include "planner/operator/persistent/logical_merge.h"
#include "planner/operator/persistent/logical_set.h"
#include "planner/operator/scan/logical_index_look_up.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/operator/sip/logical_semi_masker.h"

using namespace lbug::common;
using namespace lbug::planner;
using namespace lbug::binder;
using namespace lbug::function;

namespace lbug {
namespace optimizer {

void ProjectionPushDownOptimizer::rewrite(LogicalPlan* plan) {
    visitOperator(plan->getLastOperator().get());
}

void ProjectionPushDownOptimizer::pruneAccumulates(LogicalPlan* plan) {
    onlyAccumulates = true;
    visitOperator(plan->getLastOperator().get());
}

void ProjectionPushDownOptimizer::visitOperator(LogicalOperator* op) {
    visitOperatorSwitch(op);
    if (op->getOperatorType() == LogicalOperatorType::PROJECTION) {
        // We will start a new optimizer once a projection is encountered.
        return;
    }
    // top-down traversal
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        visitOperator(op->getChild(i).get());
    }
    op->computeFlatSchema();
}

void ProjectionPushDownOptimizer::visitPathPropertyProbe(LogicalOperator* op) {
    if (onlyAccumulates) {
        return;
    }
    auto& pathPropertyProbe = op->cast<LogicalPathPropertyProbe>();
    auto child = pathPropertyProbe.getChild(0);
    DASSERT(child->getOperatorType() == LogicalOperatorType::RECURSIVE_EXTEND);
    if (nodeOrRelInUse.contains(pathPropertyProbe.getRel())) {
        return; // Path is needed
    }
    // Path is not needed
    pathPropertyProbe.setJoinType(planner::RecursiveJoinType::TRACK_NONE);
    auto extend = child->ptrCast<LogicalRecursiveExtend>();
    auto functionName = extend->getFunction().getFunctionName();
    if (functionName == VarLenJoinsFunction::name) {
        extend->getBindDataUnsafe().writePath = false;
    } else if (functionName == SingleSPPathsFunction::name) {
        extend->setFunction(SingleSPDestinationsFunction::getAlgorithm());
    } else if (functionName == AllSPPathsFunction::name) {
        extend->setFunction(AllSPDestinationsFunction::getAlgorithm());
    } else if (functionName == WeightedSPPathsFunction::name) {
        extend->setFunction(WeightedSPDestinationsFunction::getAlgorithm());
    }
    extend->setResultColumns(extend->getFunction().getResultColumns(extend->getBindData()));
}

void ProjectionPushDownOptimizer::visitExtend(LogicalOperator* op) {
    auto& extend = op->cast<LogicalExtend>();
    const auto boundNodeID = extend.getBoundNode()->getInternalID();
    collectExpressionsInUse(boundNodeID);
    if (onlyAccumulates) {
        return;
    }
    const auto nbrNodeID = extend.getNbrNode()->getInternalID();
    extend.setScanNbrID(propertiesInUse.contains(nbrNodeID));
}

void ProjectionPushDownOptimizer::visitAccumulate(LogicalOperator* op) {
    auto& accumulate = op->constCast<LogicalAccumulate>();
    if (accumulate.getAccumulateType() != AccumulateType::REGULAR) {
        return;
    }
    auto expressionsBeforePruning = accumulate.getPayloads();
    auto expressionsAfterPruning = pruneExpressions(expressionsBeforePruning);
    if (expressionsBeforePruning.size() == expressionsAfterPruning.size()) {
        return;
    }
    preAppendProjection(op, 0, expressionsAfterPruning);
}

void ProjectionPushDownOptimizer::visitSemiMasker(LogicalOperator* op) {
    auto& semiMasker = op->constCast<LogicalSemiMasker>();
    collectExpressionsInUse(semiMasker.getKey());
    if (semiMasker.getKeyType() == SemiMaskKeyType::NODE_ID_LIST) {
        auto& extraInfo = semiMasker.getExtraKeyInfo()->constCast<ExtraNodeIDListKeyInfo>();
        collectExpressionsInUse(extraInfo.srcNodeID);
        collectExpressionsInUse(extraInfo.dstNodeID);
    }
}

void ProjectionPushDownOptimizer::visitFilter(LogicalOperator* op) {
    auto& filter = op->constCast<LogicalFilter>();
    collectExpressionsInUse(filter.getPredicate());
}

void ProjectionPushDownOptimizer::visitNodeLabelFilter(LogicalOperator* op) {
    auto& filter = op->constCast<LogicalNodeLabelFilter>();
    collectExpressionsInUse(filter.getNodeID());
}

void ProjectionPushDownOptimizer::visitHashJoin(LogicalOperator* op) {
    auto& hashJoin = op->constCast<LogicalHashJoin>();
    for (auto& [probeJoinKey, buildJoinKey] : hashJoin.getJoinConditions()) {
        collectExpressionsInUse(probeJoinKey);
        collectExpressionsInUse(buildJoinKey);
    }
    if (onlyAccumulates ||
        hashJoin.getJoinType() == JoinType::MARK) { // no need to perform push down for mark join.
        return;
    }
    auto expressionsBeforePruning = hashJoin.getExpressionsToMaterialize();
    auto expressionsAfterPruning = pruneExpressions(expressionsBeforePruning);
    if (expressionsBeforePruning.size() == expressionsAfterPruning.size()) {
        // TODO(Xiyang): replace this with a separate optimizer.
        return;
    }
    preAppendProjection(op, 1, expressionsAfterPruning);
}

void ProjectionPushDownOptimizer::visitIndexLookUp(LogicalOperator* op) {
    auto& indexLookup = op->constCast<LogicalPrimaryKeyLookup>();
    // The lookup key is evaluated on top of the child pipeline (the copy-from source scan). If
    // it is not collected here, the source column it references may be pruned, causing the key
    // to silently evaluate to NULL and the lookup to produce no offsets.
    for (auto i = 0u; i < indexLookup.getNumInfos(); ++i) {
        const auto& info = indexLookup.getInfo(i);
        collectExpressionsInUse(info.key);
        for (auto& warningExpr : info.warningExprs) {
            collectExpressionsInUse(warningExpr);
        }
    }
}

void ProjectionPushDownOptimizer::visitIntersect(LogicalOperator* op) {
    auto& intersect = op->constCast<LogicalIntersect>();
    collectExpressionsInUse(intersect.getIntersectNodeID());
    for (auto i = 0u; i < intersect.getNumBuilds(); ++i) {
        auto childIdx = i + 1; // skip probe
        auto keyNodeID = intersect.getKeyNodeID(i);
        collectExpressionsInUse(keyNodeID);
        if (onlyAccumulates) {
            continue;
        }
        // Note: we have a potential bug under intersect.cpp. The following code ensures build key
        // and intersect key always appear as the first and second column. Should be removed once
        // the bug is fixed.
        expression_vector expressionsBeforePruning;
        expression_vector expressionsAfterPruning;
        for (auto& expression :
            intersect.getChild(childIdx)->getSchema()->getExpressionsInScope()) {
            if (expression->getUniqueName() == intersect.getIntersectNodeID()->getUniqueName() ||
                expression->getUniqueName() == keyNodeID->getUniqueName()) {
                continue;
            }
            expressionsBeforePruning.push_back(expression);
        }
        expressionsAfterPruning.push_back(keyNodeID);
        expressionsAfterPruning.push_back(intersect.getIntersectNodeID());
        for (auto& expression : pruneExpressions(expressionsBeforePruning)) {
            expressionsAfterPruning.push_back(expression);
        }
        if (expressionsBeforePruning.size() == expressionsAfterPruning.size()) {
            return;
        }

        preAppendProjection(op, childIdx, expressionsAfterPruning);
    }
}

void ProjectionPushDownOptimizer::visitProjection(LogicalOperator* op) {
    // Projection operator defines the start of a projection push down until the next projection
    // operator is seen.
    ProjectionPushDownOptimizer optimizer(this->semantic);
    optimizer.onlyAccumulates = onlyAccumulates;
    auto& projection = op->constCast<LogicalProjection>();
    for (auto& expression : projection.getExpressionsToProject()) {
        optimizer.collectExpressionsInUse(expression);
    }
    optimizer.visitOperator(op->getChild(0).get());
}

void ProjectionPushDownOptimizer::visitOrderBy(LogicalOperator* op) {
    auto& orderBy = op->constCast<LogicalOrderBy>();
    for (auto& expression : orderBy.getExpressionsToOrderBy()) {
        collectExpressionsInUse(expression);
    }
    auto child = orderBy.getChild(0);
    for (auto& expression : child->getSchema()->getExpressionsInScope()) {
        collectExpressionsInUse(expression);
    }
    auto expressionsBeforePruning = orderBy.getChild(0)->getSchema()->getExpressionsInScope();
    auto expressionsAfterPruning = pruneExpressions(expressionsBeforePruning);
    if (expressionsBeforePruning.size() == expressionsAfterPruning.size()) {
        return;
    }
    preAppendProjection(op, 0, expressionsAfterPruning);
}

void ProjectionPushDownOptimizer::visitUnwind(LogicalOperator* op) {
    auto& unwind = op->constCast<LogicalUnwind>();
    collectExpressionsInUse(unwind.getInExpr());
}

void ProjectionPushDownOptimizer::visitQueryPrimaryKeyLookup(LogicalOperator* op) {
    auto& lookup = op->constCast<LogicalQueryPrimaryKeyLookup>();
    // The key expression is evaluated on top of the child pipeline (e.g. a table function
    // scan). If it is not collected here, the scan column it references may be pruned,
    // causing the key to silently evaluate to NULL and the lookup to return no rows.
    collectExpressionsInUse(lookup.getKey());
    collectExpressionsInUse(lookup.getNodeID());
}

void ProjectionPushDownOptimizer::visitUnwindDeduplicate(LogicalOperator* op) {
    auto& dedup = op->constCast<LogicalUnwindDeduplicate>();
    // Deduplication keys are consumed by this operator but are not part of its output schema.
    for (auto& key : dedup.getKeyExpressions()) {
        collectExpressionsInUse(key);
    }
}

void ProjectionPushDownOptimizer::visitInsert(LogicalOperator* op) {
    auto& insert = op->constCast<LogicalInsert>();
    for (auto& info : insert.getInfos()) {
        visitInsertInfo(info);
    }
}

void ProjectionPushDownOptimizer::visitDelete(LogicalOperator* op) {
    auto& delete_ = op->constCast<LogicalDelete>();
    auto& infos = delete_.getInfos();
    DASSERT(!infos.empty());
    switch (infos[0].tableType) {
    case TableType::NODE: {
        for (auto& info : infos) {
            auto& node = info.pattern->constCast<NodeExpression>();
            collectExpressionsInUse(node.getInternalID());
            for (auto entry : node.getEntries()) {
                collectExpressionsInUse(node.getPrimaryKey(entry->getTableID()));
            }
        }
    } break;
    case TableType::REL: {
        for (auto& info : infos) {
            auto& rel = info.pattern->constCast<RelExpression>();
            collectExpressionsInUse(rel.getSrcNode()->getInternalID());
            collectExpressionsInUse(rel.getDstNode()->getInternalID());
            DASSERT(rel.getRelType() == QueryRelType::NON_RECURSIVE);
            if (!rel.isEmpty()) {
                collectExpressionsInUse(rel.getInternalID());
            }
        }
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

void ProjectionPushDownOptimizer::visitMerge(LogicalOperator* op) {
    auto& merge = op->constCast<LogicalMerge>();
    collectExpressionsInUse(merge.getExistenceMark());
    for (auto& info : merge.getInsertNodeInfos()) {
        visitInsertInfo(info);
    }
    for (auto& info : merge.getInsertRelInfos()) {
        visitInsertInfo(info);
    }
    for (auto& info : merge.getOnCreateSetNodeInfos()) {
        visitSetInfo(info);
    }
    for (auto& info : merge.getOnMatchSetNodeInfos()) {
        visitSetInfo(info);
    }
    for (auto& info : merge.getOnCreateSetRelInfos()) {
        visitSetInfo(info);
    }
    for (auto& info : merge.getOnMatchSetRelInfos()) {
        visitSetInfo(info);
    }
    // A node MERGE that gets no column besides its keys returns one row per node it creates (see
    // LogicalMerge), so dropping an aggregate that nothing reads would change the number of rows.
    for (auto& expression : merge.getChild(0)->getSchema()->getExpressionsInScope()) {
        if (expression->expressionType == ExpressionType::AGGREGATE_FUNCTION) {
            collectExpressionsInUse(expression);
        }
    }
    collectInternalIDsForPropertiesInUse(op->getChild(0).get());
}

void ProjectionPushDownOptimizer::visitSetProperty(LogicalOperator* op) {
    auto& set = op->constCast<LogicalSetProperty>();
    for (auto& info : set.getInfos()) {
        visitSetInfo(info);
    }
    collectInternalIDsForPropertiesInUse(op->getChild(0).get());
}

static void collectRelEndpointsInSubtree(const LogicalOperator* op,
    const std::unordered_set<std::string>& varNames,
    std::vector<std::shared_ptr<Expression>>& endpointIDs) {
    if (op == nullptr) {
        return;
    }
    switch (op->getOperatorType()) {
    case LogicalOperatorType::EXTEND: {
        auto rel = op->constCast<LogicalExtend>().getRel();
        if (rel != nullptr && !rel->isEmpty() && varNames.contains(rel->getUniqueName())) {
            endpointIDs.push_back(rel->getSrcNode()->getInternalID());
            endpointIDs.push_back(rel->getDstNode()->getInternalID());
        }
    } break;
    case LogicalOperatorType::INSERT: {
        for (auto& info : op->constCast<LogicalInsert>().getInfos()) {
            if (info.tableType == TableType::REL) {
                auto& rel = info.pattern->constCast<RelExpression>();
                if (varNames.contains(rel.getUniqueName())) {
                    endpointIDs.push_back(rel.getSrcNode()->getInternalID());
                    endpointIDs.push_back(rel.getDstNode()->getInternalID());
                }
            }
        }
    } break;
    case LogicalOperatorType::MERGE: {
        for (auto& info : op->constCast<LogicalMerge>().getInsertRelInfos()) {
            auto& rel = info.pattern->constCast<RelExpression>();
            if (varNames.contains(rel.getUniqueName())) {
                endpointIDs.push_back(rel.getSrcNode()->getInternalID());
                endpointIDs.push_back(rel.getDstNode()->getInternalID());
            }
        }
    } break;
    default:
        break;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        collectRelEndpointsInSubtree(op->getChild(i).get(), varNames, endpointIDs);
    }
}

void ProjectionPushDownOptimizer::collectInternalIDsForPropertiesInUse(
    const planner::LogicalOperator* childOp) {
    const auto* schema = childOp->getSchema();
    std::unordered_set<std::string> varNames;
    for (auto& expr : propertiesInUse) {
        if (expr->expressionType == ExpressionType::PROPERTY) {
            auto& prop = expr->constCast<PropertyExpression>();
            if (!prop.isInternalID()) {
                varNames.insert(prop.getVariableName());
            }
        }
    }
    if (varNames.empty()) {
        return;
    }
    for (auto& expr : schema->getExpressionsInScope()) {
        if (expr->expressionType == ExpressionType::PROPERTY) {
            auto& prop = expr->constCast<PropertyExpression>();
            if (prop.isInternalID() && varNames.contains(prop.getVariableName())) {
                collectExpressionsInUse(expr);
            }
        }
    }
    std::vector<std::shared_ptr<Expression>> endpointIDs;
    collectRelEndpointsInSubtree(childOp, varNames, endpointIDs);
    for (auto& endpointID : endpointIDs) {
        if (schema->isExpressionInScope(*endpointID)) {
            collectExpressionsInUse(endpointID);
        }
    }
}

void ProjectionPushDownOptimizer::visitCopyFrom(LogicalOperator* op) {
    auto& copyFrom = op->constCast<LogicalCopyFrom>();
    for (auto& expr : copyFrom.getInfo()->getSourceColumns()) {
        collectExpressionsInUse(expr);
    }
    if (copyFrom.getInfo()->offset) {
        collectExpressionsInUse(copyFrom.getInfo()->offset);
    }
}

void ProjectionPushDownOptimizer::visitTableFunctionCall(LogicalOperator* op) {
    if (onlyAccumulates) {
        return;
    }
    auto& tableFunctionCall = op->cast<LogicalTableFunctionCall>();
    std::vector<bool> columnSkips;
    auto expressionInUseByName = [](const auto& expressionsInUse, const auto& column) {
        return std::any_of(expressionsInUse.begin(), expressionsInUse.end(),
            [&](const auto& expr) { return expr->getUniqueName() == column->getUniqueName(); });
    };
    for (auto& column : tableFunctionCall.getBindData()->columns) {
        // Check both variablesInUse and propertiesInUse since foreign table columns
        // may be referenced as properties in the query (e.g., a.id) but represented
        // as variables in the table function bind data
        const auto inUse = variablesInUse.contains(column) || propertiesInUse.contains(column) ||
                           expressionInUseByName(variablesInUse, column) ||
                           expressionInUseByName(propertiesInUse, column);
        columnSkips.push_back(!inUse);
    }
    tableFunctionCall.setColumnSkips(std::move(columnSkips));
}

void ProjectionPushDownOptimizer::visitSetInfo(const binder::BoundSetPropertyInfo& info) {
    switch (info.tableType) {
    case TableType::NODE: {
        auto& node = info.pattern->constCast<NodeExpression>();
        collectExpressionsInUse(node.getInternalID());
    } break;
    case TableType::REL: {
        auto& rel = info.pattern->constCast<RelExpression>();
        collectExpressionsInUse(rel.getSrcNode()->getInternalID());
        collectExpressionsInUse(rel.getDstNode()->getInternalID());
        collectExpressionsInUse(rel.getInternalID());
    } break;
    default:
        UNREACHABLE_CODE;
    }
    collectExpressionsInUse(info.columnData);
}

void ProjectionPushDownOptimizer::visitInsertInfo(const LogicalInsertInfo& info) {
    if (info.tableType == TableType::REL) {
        auto& rel = info.pattern->constCast<RelExpression>();
        collectExpressionsInUse(rel.getSrcNode()->getInternalID());
        collectExpressionsInUse(rel.getDstNode()->getInternalID());
        collectExpressionsInUse(rel.getInternalID());
    }
    for (auto i = 0u; i < info.columnExprs.size(); ++i) {
        if (info.isReturnColumnExprs[i]) {
            collectExpressionsInUse(info.columnExprs[i]);
        }
        collectExpressionsInUse(info.columnDataExprs[i]);
    }
}

// See comments above this class for how to collect expressions in use.
void ProjectionPushDownOptimizer::collectExpressionsInUse(
    std::shared_ptr<binder::Expression> expression) {
    switch (expression->expressionType) {
    case ExpressionType::PROPERTY: {
        propertiesInUse.insert(expression);
        return;
    }
    case ExpressionType::VARIABLE: {
        variablesInUse.insert(expression);
        return;
    }
    case ExpressionType::PATTERN: {
        nodeOrRelInUse.insert(expression);
        for (auto& child : ExpressionChildrenCollector::collectChildren(*expression)) {
            collectExpressionsInUse(child);
        }
        return;
    }
    case ExpressionType::LAMBDA: {
        // A LambdaExpression stores its body (functionExpr) separately from its
        // expression children, so collectChildren() does not traverse into it.
        // We need to mark expressions referenced inside the lambda body as in use,
        // e.g. a path variable `p` referenced inside `any(x IN [...] WHERE p IS NOT NULL)`
        // depends on the path's recursive-rel segments being materialized.
        auto& lambdaExpression = expression->constCast<LambdaExpression>();
        if (lambdaExpression.getFunctionExpr() != nullptr) {
            collectExpressionsInUse(lambdaExpression.getFunctionExpr());
        }
        return;
    }
    case ExpressionType::SUBQUERY: {
        // The count of a COUNT subquery is computed by its own aggregate, which collectChildren()
        // does not return.
        collectExpressionsInUse(expression->constCast<SubqueryExpression>().getCountStarExpr());
        for (auto& child : ExpressionChildrenCollector::collectChildren(*expression)) {
            collectExpressionsInUse(child);
        }
        return;
    }
    case ExpressionType::AGGREGATE_FUNCTION: {
        aggregatesInUse.insert(expression);
        for (auto& child : ExpressionChildrenCollector::collectChildren(*expression)) {
            collectExpressionsInUse(child);
        }
        return;
    }
    default:
        for (auto& child : ExpressionChildrenCollector::collectChildren(*expression)) {
            collectExpressionsInUse(child);
        }
    }
}

binder::expression_vector ProjectionPushDownOptimizer::pruneExpressions(
    const binder::expression_vector& expressions) {
    expression_set expressionsAfterPruning;
    for (auto& expression : expressions) {
        switch (expression->expressionType) {
        case ExpressionType::PROPERTY: {
            if (propertiesInUse.contains(expression)) {
                expressionsAfterPruning.insert(expression);
            }
        } break;
        case ExpressionType::VARIABLE: {
            if (variablesInUse.contains(expression)) {
                expressionsAfterPruning.insert(expression);
            }
        } break;
        case ExpressionType::PATTERN: {
            if (nodeOrRelInUse.contains(expression)) {
                expressionsAfterPruning.insert(expression);
            }
        } break;
        case ExpressionType::AGGREGATE_FUNCTION: {
            if (aggregatesInUse.contains(expression)) {
                expressionsAfterPruning.insert(expression);
            }
        } break;
        default: // We don't track other expression types so always assume they will be in use.
            expressionsAfterPruning.insert(expression);
        }
    }
    return expression_vector{expressionsAfterPruning.begin(), expressionsAfterPruning.end()};
}

void ProjectionPushDownOptimizer::preAppendProjection(LogicalOperator* op, idx_t childIdx,
    binder::expression_vector expressions) {
    if (expressions.empty()) {
        // We don't have a way to handle
        return;
    }
    auto projection =
        std::make_shared<LogicalProjection>(std::move(expressions), op->getChild(childIdx));
    projection->computeFlatSchema();
    op->setChild(childIdx, std::move(projection));
}

} // namespace optimizer
} // namespace lbug
