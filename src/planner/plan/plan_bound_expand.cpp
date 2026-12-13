#include <algorithm>

#include "binder/expression/expression_util.h"
#include "binder/expression_visitor.h"
#include "common/enums/extend_direction_util.h"
#include "main/client_context.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/operator_properties.h"
#include "planner/plan_subquery_helpers.h"
#include "planner/planner.h"
#include "transaction/transaction.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

// Helpers for bound expand (generalized lookup join for adjacency). They mirror the
// lookup-join credibility analysis in plan_join_order.cpp so the two INLJ paths share
// one contract: a small flat trusted outer plus a cost comparison. Kept file-local to
// avoid widening the Planner interface for a single caller; see the comment on
// LookupOuterAnalysis in plan_join_order.cpp for why the estimate alone is unreliable on
// IC5-style outers.
struct BoundExpandOuterAnalysis {
    bool trusted = true;
    double uncertainty = 1.0;
    uint32_t maxExtendDepth = 0;
};

static double boundExpandFanoutUncertainty(const binder::RelExpression& rel,
    common::ExtendDirection direction, const CardinalityEstimator& estimator, bool& ok) {
    ok = false;
    const auto dirs = direction == common::ExtendDirection::BOTH ?
                          std::vector<common::RelDataDirection>{common::RelDataDirection::FWD,
                              common::RelDataDirection::BWD} :
                          std::vector<common::RelDataDirection>{
                              common::ExtendDirectionUtil::getRelDataDirection(direction)};
    auto worstRatio = 1.0;
    auto sawStats = false;
    for (auto tableID : rel.getInnerRelTableIDs()) {
        for (auto relDir : dirs) {
            const auto* stats = estimator.getRelDirectionStats(tableID, relDir);
            if (stats == nullptr || stats->maxDegree == 0) {
                return 1.0;
            }
            sawStats = true;
            worstRatio = std::max(worstRatio,
                static_cast<double>(stats->maxDegree) / std::max<double>(stats->avgDegree, 1.0));
        }
    }
    if (!sawStats) {
        return 1.0;
    }
    ok = true;
    return worstRatio;
}

static void analyzeBoundExpandOuterPlan(const planner::LogicalOperator* op,
    const CardinalityEstimator& estimator, uint32_t extendDepth,
    BoundExpandOuterAnalysis& analysis) {
    if (!analysis.trusted) {
        return;
    }
    using T = planner::LogicalOperatorType;
    const auto type = op->getOperatorType();
    switch (type) {
    case T::EXTEND:
    case T::PACKED_EXTEND: {
        analysis.maxExtendDepth = std::max(analysis.maxExtendDepth, extendDepth + 1);
        const auto& extend = op->constCast<planner::BaseLogicalExtend>();
        bool ok = false;
        const auto factor =
            boundExpandFanoutUncertainty(*extend.getRel(), extend.getDirection(), estimator, ok);
        if (!ok) {
            analysis.trusted = false;
            return;
        }
        analysis.uncertainty *= factor;
        extendDepth += 1;
        break;
    }
    case T::HASH_JOIN: {
        if (op->constCast<planner::LogicalHashJoin>().getJoinType() != common::JoinType::INNER) {
            analysis.trusted = false;
            return;
        }
        break;
    }
    case T::UNION_ALL: {
        auto worst = 1.0;
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            BoundExpandOuterAnalysis branch{true, 1.0, extendDepth};
            analyzeBoundExpandOuterPlan(op->getChild(i).get(), estimator, extendDepth, branch);
            if (!branch.trusted) {
                analysis.trusted = false;
                return;
            }
            worst = std::max(worst, branch.uncertainty);
            analysis.maxExtendDepth = std::max(analysis.maxExtendDepth, branch.maxExtendDepth);
        }
        analysis.uncertainty *= worst;
        return;
    }
    case T::QUERY_PRIMARY_KEY_LOOKUP:
    case T::SCAN_NODE_TABLE:
    case T::FILTER:
    case T::PROJECTION:
    case T::FLATTEN:
    case T::ORDER_BY:
    case T::LIMIT:
    case T::CROSS_PRODUCT:
    case T::NODE_LABEL_FILTER:
        break;
    default:
        analysis.trusted = false;
        return;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        analyzeBoundExpandOuterPlan(op->getChild(i).get(), estimator, extendDepth, analysis);
    }
}

// A leg predicate can be pushed into the property-attach scan for `target` when it
// depends only on that target's variable. Parameters and literals carry no variable
// and are therefore always pushable; Schema::evaluable would reject any predicate
// mentioning a $parameter, which is exactly the IC9 regression
// (message.creationDate < $maxDate staying above the join).
static bool boundExpandPredicateOnlyOnTarget(const std::shared_ptr<binder::Expression>& pred,
    const binder::NodeExpression& target) {
    auto collector = binder::DependentVarNameCollector();
    collector.visit(pred);
    auto varNames = collector.getVarNames();
    if (varNames.empty()) {
        return true;
    }
    if (varNames.size() != 1) {
        return false;
    }
    return varNames.contains(target.getUniqueName());
}

// A literal LIMIT within the lookup cap anywhere in the outer signals a
// user-constrained driving side, where the per-tuple INLJ shape has proven
// worthwhile (WITH c LIMIT 1000 MATCH (c)-[...] goes from seconds to milliseconds;
// IC9 with LIMIT 1 ahead of the 2-hop expansion goes 160ms to 84ms). The LIMIT may
// sit below a fan-out — e.g. ahead of knows*1..2 whose post-DISTINCT outer is still
// 3k rows — so it does not prove the outer small; the pre/post-flatten cardinality
// caps still guard the estimate. It only skips the trust and cost analyses, which a
// LIMIT-constrained outer typically fails (RECURSIVE_EXTEND and DISTINCT are not on
// the allowlist) despite winning in practice.
static bool boundExpandOuterHasLimitWithinCap(const planner::LogicalOperator* op) {
    if (op->getOperatorType() == planner::LogicalOperatorType::LIMIT) {
        const auto& limit = op->constCast<planner::LogicalLimit>();
        if (limit.hasLimitNum() &&
            limit.getLimitNum()->expressionType == common::ExpressionType::LITERAL) {
            if (binder::ExpressionUtil::evaluateAsSkipLimit(*limit.getLimitNum()) <=
                common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY) {
                return true;
            }
        }
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (boundExpandOuterHasLimitWithinCap(op->getChild(i).get())) {
            return true;
        }
    }
    return false;
}

// Whether an outer ORDER BY reaches the new extend along an order-preserving path.
// An ORDER BY parked under an aggregate or a hash-join build is already unordered,
// so the extend cannot make it worse; only an order-preserving path forces the
// fallback that keeps late-fetch ordered-node tests stable.
static bool boundExpandBreaksOuterOrder(const planner::LogicalOperator* op) {
    const auto order = analyzeOperator(*op).orderPreservation;
    switch (order) {
    case OrderPreservation::PRESERVES_ORDER:
    case OrderPreservation::PRODUCES_ORDER:
        return true;
    case OrderPreservation::BREAKS_ORDER:
    case OrderPreservation::NONE:
        return false;
    }
    return false;
}

static bool boundExpandOuterOrderReaches(const planner::LogicalOperator* op) {
    if (op->getOperatorType() == planner::LogicalOperatorType::ORDER_BY) {
        return true;
    }
    if (!boundExpandBreaksOuterOrder(op)) {
        return false;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (boundExpandOuterOrderReaches(op->getChild(i).get())) {
            return true;
        }
    }
    return false;
}

// Bound expand: single-hop regular MATCH with exactly one bound endpoint, planned as
// a correlated index-nested-loop over CSR instead of scan + hash join.
// Generalizes the lookup-join idea (small-outer INLJ) from PK lookups to adjacency
// probes. Shares its guards so the two paths cannot diverge:
// - small flat trusted outer (same LOOKUP_JOIN_MAX_OUTER_CARDINALITY cap, checked
//   before and after flattening, since an unflat outer understates the probe count;
//   credibility analysis and extend-depth cap as in tryPlanLookupJoin);
// - cost comparison of the worst-case fan-out against the eliminated scan. An outer
//   with one row per bound node (DISTINCT or GROUP BY on it) needs no trust and no
//   worst case, and compares the rels read from either end instead. Both are skipped
//   only when the outer carries a literal LIMIT within the cap (a user-constrained
//   driving side where the INLJ win is largest, even though a deep LIMIT does not
//   prove the outer small);
// - flatten before extend kept through the optimizer by the LogicalExtend opt-in flag
//   (a DISTINCT/AGGREGATE outer is factorized; extending directly from factorized
//   batches under-parallelizes and misreads batches);
// - leg predicates pushed into the property-attach scan when they depend only on that
//   target (covers $parameters, which Schema::evaluable rejects);
// - null-free outer (hash-join NULL-key-drop vs extend semantics differ).
bool Planner::tryPlanBoundExpand(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, LogicalPlan& leftPlan) {
    if (!clientContext->getClientConfig()->enablePlanOptimizer) {
        return false;
    }
    if (leftPlan.isEmpty() || leftPlan.hasUpdate() ||
        queryGraphCollection.getNumQueryGraphs() != 1) {
        return false;
    }
    auto queryGraph = queryGraphCollection.getQueryGraph(0);
    if (queryGraph->getNumQueryRels() != 1) {
        return false;
    }
    auto rel = queryGraph->getQueryRel(0);
    if (rel->getRelType() != QueryRelType::NON_RECURSIVE) {
        return false;
    }
    auto srcNode = rel->getSrcNode();
    auto dstNode = rel->getDstNode();
    if (*srcNode == *dstNode) {
        return false;
    }
    if (subtreeHasNullSupply(leftPlan.getLastOperator().get())) {
        return false;
    }
    // A correlated extend fans out per outer row and (under parallelism) interleaves
    // groups, so it does not preserve an outer ORDER BY the way the hash-join path
    // does for the late-fetch ordered-node tests. Fall back only when the ORDER BY
    // reaches the extend along an order-preserving path; an ORDER BY parked under an
    // aggregate or hash-join build is already unordered.
    if (boundExpandOuterOrderReaches(leftPlan.getLastOperator().get())) {
        return false;
    }
    const bool srcBound = leftPlan.getSchema()->isExpressionInScope(*srcNode->getInternalID());
    const bool dstBound = leftPlan.getSchema()->isExpressionInScope(*dstNode->getInternalID());
    if (srcBound == dstBound) {
        return false;
    }
    // Every predicate must be evaluable inside the leg. Anything reaching into the
    // outer plan falls back to regular planning.
    for (auto& pred : predicates) {
        if (!getDependentExprs(pred, *leftPlan.getSchema()).empty()) {
            return false;
        }
    }
    // Same small-outer cap as lookup joins (INLJ precedent): per-tuple probes only pay
    // off for small outers, and a small outer also bounds the thread fan-out loss.
    if (leftPlan.getCardinality() > common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY) {
        return false;
    }
    auto boundNode = srcBound ? srcNode : dstNode;
    auto nbrNode = srcBound ? dstNode : srcNode;
    auto dir = chainExtendDirection(*rel, *boundNode);
    // Work on a copy so a late fallback leaves leftPlan (and its flattened
    // estimate for planRegularMatch) untouched, as tryPlanLookupJoin does.
    auto workingPlan = leftPlan.copy();
    cardinalityEstimator.init(*queryGraph);
    appendFlattens(workingPlan.getSchema()->getGroupsPosInScope(), workingPlan);
    if (workingPlan.getCardinality() > common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY) {
        return false;
    }
    const auto numProbes = workingPlan.getCardinality();
    // Credibility + cost: the outer estimate alone is unreliable on skewed multi-hop
    // shapes (see LookupOuterAnalysis in plan_join_order.cpp), so require a trusted outer and a
    // worst-case fan-out that still beats the eliminated scan. A literal LIMIT within
    // the cap anywhere in the outer skips both checks as a user-constrained-driving-side
    // heuristic (see boundExpandOuterHasLimitWithinCap); the pre/post-flatten caps above
    // still guard the estimate.
    const auto hasLimitWithinCap =
        boundExpandOuterHasLimitWithinCap(workingPlan.getLastOperator().get());
    if (!hasLimitWithinCap &&
        isGroupedUniquelyOnNode(*leftPlan.getLastOperator(), *boundNode->getInternalID())) {
        // One row per bound node: each rel list is read at most once, as a rel scan from
        // the bound side would. The hash join can only read less by starting from the
        // neighbours when a predicate leaves few of them: compare the estimated rels read
        // from either end.
        LogicalPlan nbrPlan;
        appendScanNodeTable(nbrNode->getInternalID(), nbrNode->getTableIDs(),
            getProperties(*nbrNode), nbrPlan, nbrNode.get());
        for (auto& pred : predicates) {
            if (boundExpandPredicateOnlyOnTarget(pred, *nbrNode)) {
                appendFilter(pred, nbrPlan);
            }
        }
        auto* transaction = transaction::Transaction::Get(*clientContext);
        const auto relsFromBound =
            static_cast<double>(numProbes) *
            cardinalityEstimator.getExtensionRate(*rel, *boundNode, dir, transaction);
        const auto relsFromNbr = static_cast<double>(nbrPlan.getCardinality()) *
                                 cardinalityEstimator.getExtensionRate(*rel, *nbrNode,
                                     chainExtendDirection(*rel, *nbrNode), transaction);
        if (relsFromBound > relsFromNbr) {
            return false;
        }
    } else if (!hasLimitWithinCap) {
        BoundExpandOuterAnalysis analysis;
        analyzeBoundExpandOuterPlan(workingPlan.getLastOperator().get(), cardinalityEstimator, 0,
            analysis);
        if (!analysis.trusted ||
            analysis.maxExtendDepth > common::PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_EXTEND_DEPTH) {
            return false;
        }
        auto* transaction = transaction::Transaction::Get(*clientContext);
        const auto extensionRate =
            cardinalityEstimator.getExtensionRate(*rel, *boundNode, dir, transaction);
        bool legOk = false;
        const auto legUncertainty =
            boundExpandFanoutUncertainty(*rel, dir, cardinalityEstimator, legOk);
        if (!legOk) {
            return false;
        }
        double innerCard = 0;
        for (auto tableID : nbrNode->getTableIDs()) {
            const auto* stats = cardinalityEstimator.getTableStats(tableID);
            if (stats == nullptr || !stats->storageStats.has_value()) {
                return false;
            }
            innerCard += static_cast<double>(stats->storageStats.value().getTableCard());
        }
        if (innerCard < 1.0) {
            return false;
        }
        const auto worstOutput =
            static_cast<double>(numProbes) * analysis.uncertainty * extensionRate * legUncertainty;
        if (!(worstOutput < innerCard)) {
            return false;
        }
    }
    appendExtend(boundNode, nbrNode, rel, dir, getProperties(*rel), workingPlan);
    // Keep the pre-extend FLATTEN through Remove/Factorization rewriters (opt-in).
    for (auto* op = workingPlan.getLastOperator().get(); op != nullptr;) {
        if (op->getOperatorType() == planner::LogicalOperatorType::EXTEND) {
            op->ptrCast<planner::LogicalExtend>()->setRequireBoundFlatten(true);
            break;
        }
        if (op->getNumChildren() != 1) {
            break;
        }
        // The attach label filter (if any) sits above the extend; anything deeper is
        // the outer plan, which must not be flagged.
        if (op->getOperatorType() != planner::LogicalOperatorType::NODE_LABEL_FILTER) {
            break;
        }
        op = op->getChild(0).get();
    }
    // The extend binds internal IDs only; attach missing node properties the same way
    // chained extends do (scan + inner join). Push leg predicates that depend only on
    // one attach target into that build side before the join so a selective neighbour
    // predicate (e.g. IC9's message.creationDate < $maxDate, parameterized) filters
    // the build instead of filtering after it.
    std::unordered_set<const Expression*> pushedRaw;
    for (const auto& target : {nbrNode, boundNode}) {
        expression_vector missing;
        for (auto& prop : getProperties(*target)) {
            if (!workingPlan.getSchema()->isExpressionInScope(*prop)) {
                missing.push_back(prop);
            }
        }
        if (missing.empty()) {
            continue;
        }
        LogicalPlan propsPlan;
        appendScanNodeTable(target->getInternalID(), target->getTableIDs(), missing, propsPlan,
            target.get());
        for (auto& pred : predicates) {
            if (pushedRaw.contains(pred.get())) {
                continue;
            }
            if (boundExpandPredicateOnlyOnTarget(pred, *target)) {
                appendFilter(pred, propsPlan);
                pushedRaw.insert(pred.get());
            }
        }
        appendHashJoin(expression_vector{target->getInternalID()}, common::JoinType::INNER,
            workingPlan, propsPlan, workingPlan);
    }
    for (auto& pred : predicates) {
        if (pushedRaw.contains(pred.get())) {
            continue;
        }
        appendFilter(pred, workingPlan);
    }
    leftPlan = std::move(workingPlan);
    return true;
}

} // namespace planner
} // namespace lbug
