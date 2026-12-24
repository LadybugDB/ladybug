#include "binder/expression/node_rel_expression.h"
#include "binder/query/updating_clause/bound_delete_clause.h"
#include "binder/query/updating_clause/bound_insert_clause.h"
#include "binder/query/updating_clause/bound_merge_clause.h"
#include "binder/query/updating_clause/bound_set_clause.h"
#include "common/finally_wrapper.h"
#include "planner/operator/operator_properties.h"
#include "planner/operator/persistent/logical_merge.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/planner.h"

using namespace lbug::common;
using namespace lbug::binder;

namespace lbug {
namespace planner {

void Planner::planUpdatingClause(const BoundUpdatingClause& updatingClause, LogicalPlan& plan) {
    // Set only after the clause is planned: what it reads itself is read before its writes.
    FinallyWrapper markUpdate{[&] { hasPlannedUpdate = true; }};
    switch (updatingClause.getClauseType()) {
    case ClauseType::INSERT: {
        planInsertClause(updatingClause, plan);
        return;
    }
    case ClauseType::MERGE: {
        planMergeClause(updatingClause, plan);
        return;
    }
    case ClauseType::SET: {
        planSetClause(updatingClause, plan);
        return;
    }
    case ClauseType::DELETE_: {
        planDeleteClause(updatingClause, plan);
        return;
    }
    default:
        UNREACHABLE_CODE;
    }
}

void Planner::planInsertClause(const BoundUpdatingClause& updatingClause, LogicalPlan& plan) {
    auto& insertClause = updatingClause.constCast<BoundInsertClause>();
    if (plan.isEmpty()) { // E.g. CREATE (a:Person {age:20})
        appendDummyScan(plan);
    } else {
        // The path of a CREATE reads the properties of the nodes bound before it.
        for (auto& unwound : unwoundNodes) {
            if (insertClause.hasPathOver(*unwound.node)) {
                auto properties = getProperties(*unwound.node);
                appendUnwoundNodeProperties(unwound, {properties.begin(), properties.end()},
                    false /* onlyRead */, plan);
            }
        }
        appendAccumulate(plan);
    }
    if (insertClause.hasNodeInfo()) {
        appendInsertNode(insertClause.getNodeInfos(), plan);
    }
    if (insertClause.hasRelInfo()) {
        appendInsertRel(insertClause.getRelInfos(), plan);
    }
}

// Searches below `op` down to any pipeline breaker (accumulate, aggregation, distinct, sort, union,
// etc.). Build sides are searched too: RemoveUnnecessaryJoinOptimizer can drop a join whose probe
// side is a bare scan, which moves the build side into the MERGE's pipeline.
static bool pipelineLooksUpTable(const LogicalOperator& op, const table_id_set_t& tableIDs) {
    if (analyzeOperator(op).pipelineBehavior == PipelineBehavior::PIPELINE_BREAKER) {
        return false;
    }
    if (op.getOperatorType() == LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP) {
        for (const auto tid : op.constCast<LogicalQueryPrimaryKeyLookup>().getTableIDs()) {
            if (tableIDs.contains(tid)) {
                return true;
            }
        }
    }
    for (auto& child : op.getChildren()) {
        if (pipelineLooksUpTable(*child, tableIDs)) {
            return true;
        }
    }
    return false;
}

static table_id_set_t getWrittenNodeTables(const BoundMergeClause& mergeClause) {
    table_id_set_t tableIDs;
    auto add = [&](const Expression& pattern) {
        auto patternTableIDs = pattern.constCast<NodeOrRelExpression>().getTableIDsSet();
        tableIDs.insert(patternTableIDs.begin(), patternTableIDs.end());
    };
    for (auto* info : mergeClause.getInsertNodeInfos()) {
        add(*info->pattern);
    }
    for (auto& info : mergeClause.getOnCreateSetNodeInfos()) {
        add(*info.pattern);
    }
    for (auto& info : mergeClause.getOnMatchSetNodeInfos()) {
        add(*info.pattern);
    }
    return tableIDs;
}

void Planner::planMergeClause(const BoundUpdatingClause& updatingClause, LogicalPlan& plan) {
    auto& mergeClause = updatingClause.constCast<BoundMergeClause>();
    expression_vector predicates;
    if (mergeClause.hasPredicate()) {
        predicates = mergeClause.getPredicate()->splitOnAND();
    }
    // Collect merge hash keys. See LogicalMerge for details.
    expression_vector keys;
    for (auto& expr : mergeClause.getColumnDataExprs()) {
        if (expr->expressionType == ExpressionType::LITERAL ||
            expr->expressionType == ExpressionType::PARAMETER) {
            continue;
        }
        keys.push_back(expr);
    }
    if (!plan.isEmpty()) {
        for (auto& node : mergeClause.getQueryGraphCollection()->getQueryNodes()) {
            if (plan.getSchema()->isExpressionInScope(*node->getInternalID())) {
                keys.push_back(node->getInternalID());
            }
        }
    }
    auto existenceMark = mergeClause.getExistenceMark();
    {
        // See BoundMergeClause::SelfLoopRel.
        auto& selfLoops = mergeClause.getSelfLoopRels();
        FinallyWrapper restoreEndNodes{[&] {
            for (auto& selfLoop : selfLoops) {
                selfLoop.rel->setDstNode(selfLoop.rel->getSrcNode());
            }
        }};
        for (auto& selfLoop : selfLoops) {
            selfLoop.rel->setDstNode(selfLoop.matchEndNode);
        }
        planOptionalMatch(*mergeClause.getQueryGraphCollection(), predicates, existenceMark,
            nullptr /* matchedFlag */, plan, nullptr /* hint */);
    }
    // A per-row primary-key lookup in the MERGE's pipeline would see what the MERGE of an earlier
    // row wrote.
    if (pipelineLooksUpTable(*plan.getLastOperator(), getWrittenNodeTables(mergeClause))) {
        appendAccumulate(plan);
    }
    auto merge = std::make_shared<LogicalMerge>(existenceMark, keys, plan.getLastOperator());
    if (mergeClause.hasInsertNodeInfo()) {
        for (auto& info : mergeClause.getInsertNodeInfos()) {
            merge->addInsertNodeInfo(createLogicalInsertInfo(info)->copy());
        }
    }
    if (mergeClause.hasInsertRelInfo()) {
        for (auto& info : mergeClause.getInsertRelInfos()) {
            merge->addInsertRelInfo(createLogicalInsertInfo(info)->copy());
        }
    }
    if (mergeClause.hasOnCreateSetNodeInfo()) {
        for (auto& info : mergeClause.getOnCreateSetNodeInfos()) {
            merge->addOnCreateSetNodeInfo(info.copy());
        }
    }
    if (mergeClause.hasOnCreateSetRelInfo()) {
        for (auto& info : mergeClause.getOnCreateSetRelInfos()) {
            merge->addOnCreateSetRelInfo(info.copy());
        }
    }
    if (mergeClause.hasOnMatchSetNodeInfo()) {
        for (auto& info : mergeClause.getOnMatchSetNodeInfos()) {
            merge->addOnMatchSetNodeInfo(info.copy());
        }
    }
    if (mergeClause.hasOnMatchSetRelInfo()) {
        for (auto& info : mergeClause.getOnMatchSetRelInfos()) {
            merge->addOnMatchSetRelInfo(info.copy());
        }
    }
    appendFlattens(merge->getGroupsPosToFlatten(), plan);
    merge->setChild(0, plan.getLastOperator());
    merge->computeFactorizedSchema();
    plan.setLastOperator(merge);
}

void Planner::planSetClause(const BoundUpdatingClause& updatingClause, LogicalPlan& plan) {
    auto& setClause = updatingClause.constCast<BoundSetClause>();
    for (auto& info : setClause.getInfos()) {
        planSubqueryIfNecessary(info.columnData, plan);
    }
    appendAccumulate(plan);
    if (setClause.hasNodeInfo()) {
        appendSetProperty(setClause.getNodeInfos(), plan);
    }
    if (setClause.hasRelInfo()) {
        appendSetProperty(setClause.getRelInfos(), plan);
    }
}

void Planner::planDeleteClause(const BoundUpdatingClause& updatingClause, LogicalPlan& plan) {
    appendAccumulate(plan);
    auto& deleteClause = updatingClause.constCast<BoundDeleteClause>();
    if (deleteClause.hasRelInfo()) {
        appendDelete(deleteClause.getRelInfos(), plan);
    }
    if (deleteClause.hasRelInfo() && deleteClause.hasNodeInfo()) {
        appendAccumulate(plan);
    }
    if (deleteClause.hasNodeInfo()) {
        appendDelete(deleteClause.getNodeInfos(), plan);
    }
}

} // namespace planner
} // namespace lbug
