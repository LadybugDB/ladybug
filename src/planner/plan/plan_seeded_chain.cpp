#include <algorithm>
#include <optional>
#include <unordered_map>

#include "binder/binder.h"
#include "binder/expression/aggregate_function_expression.h"
#include "binder/expression_visitor.h"
#include "main/client_context.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_distinct.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_unwind.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/plan_subquery_helpers.h"
#include "planner/planner.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

// ---- Property collect-membership unnest with PK-seeded chain ----
// Shape: WITH ... COLLECT(n.Prop) AS list ... MATCH <linear chain> WHERE m.Prop IN list,
// where m.Prop is m's single-table primary key (e.g. LDBC SNB Q12's tag.ID IN tags).
// tryUnnestCollectMembership only handles node/rel elements; a property element
// cannot seed the DP enumerator (correlation is node-ID-centric), so the leg is planned
// directly instead:
//   1. UNWIND(list AS freshElem)+DISTINCT on the outer plan. The element gets a FRESH
//      variable: the same `var.Prop` name may be bound in both parts, so reusing the
//      collect arg would collide scopes.
//   2. PK lookup of the seed node keyed by the unwound values (every ID comes from the
//      node's own table, so the lookup is exact and the IN predicate is consumed).
//   3. index-nested-loop extends along the linear chain away from the seed.
//   4. when the far end carries a constant PK equality (person anchor), stop one hop
//      short and meet the anchor side (PK scan + one extend, plus the meeting node's
//      properties) with an INNER hash join on the meeting node's ID instead of
//      expanding into the anchor: the expansion fans out (6k friends -> 260k person
//      rows) only to be filtered back to one person, while the meet keeps both sides
//      small and SIP-prunable.
// Fires only for a single-graph leg that is a simple path from the seed node, with the
// seed property the single-table PK (backed by a PK index), no predicate touching any
// leg variable except the consumed IN and the anchor PK, and all rels non-recursive.
// Anything else returns false and the caller falls back to regular planning.

// Top-down search for the nearest AGGREGATE producing the collect variable via a
// single-arg COLLECT. Unlike findCollectAggregate (which serves the node-element
// rewrite and requires group keys), a global (keyless) collect is accepted: unwinding
// it still yields exactly the collected values.
static planner::LogicalOperator* findPropertyCollectAggregate(planner::LogicalOperator* op,
    const std::string& collectVarName, std::shared_ptr<Expression>& collectArg,
    expression_vector& groupKeys) {
    if (op->getOperatorType() == LogicalOperatorType::AGGREGATE) {
        auto& aggregate = op->constCast<LogicalAggregate>();
        for (auto& aggExpr : aggregate.getAggregates()) {
            if (aggExpr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
                continue;
            }
            auto& aggFunc = aggExpr->constCast<AggregateFunctionExpression>();
            if (aggFunc.getFunction().name != function::CollectFunction::name ||
                aggFunc.getNumChildren() != 1) {
                continue;
            }
            if (aggExpr->getUniqueName() == collectVarName) {
                collectArg = aggFunc.getChild(0);
                groupKeys = aggregate.getKeys();
                return op;
            }
        }
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (auto found = findPropertyCollectAggregate(op->getChild(i).get(), collectVarName,
                collectArg, groupKeys)) {
            return found;
        }
    }
    return nullptr;
}

static bool isVarFree(const std::shared_ptr<Expression>& expr) {
    auto collector = DependentVarNameCollector();
    collector.visit(expr);
    return collector.getVarNames().empty();
}

bool Planner::tryPlanPropertySeededChain(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, LogicalPlan& leftPlan) {
    if (!clientContext->getClientConfig()->enablePlanOptimizer) {
        return false;
    }
    if (leftPlan.isEmpty() || leftPlan.hasUpdate() ||
        queryGraphCollection.getNumQueryGraphs() != 1) {
        return false;
    }
    auto queryGraph = queryGraphCollection.getQueryGraph(0);
    if (queryGraph->getNumQueryRels() == 0) {
        return false;
    }
    for (auto i = 0u; i < queryGraph->getNumQueryRels(); ++i) {
        if (queryGraph->getQueryRel(i)->getRelType() != QueryRelType::NON_RECURSIVE) {
            return false;
        }
    }
    // 1. Find the single convertible IN predicate: outer-scope list, leg-local
    // single-label property element.
    auto outerScope = collectOuterScopeNames(*leftPlan.getSchema());
    auto legVars = collectGraphVarNames(queryGraphCollection);
    int convertIdx = -1;
    std::shared_ptr<Expression> listObj;
    std::shared_ptr<Expression> elemProp;
    for (auto i = 0u; i < predicates.size(); ++i) {
        auto& pred = predicates[i];
        if (!isListContainsFunc(pred) || pred->getNumChildren() != 2) {
            continue;
        }
        auto c0 = pred->getChild(0);
        auto c1 = pred->getChild(1);
        auto c0Outer = outerScope.contains(c0->getUniqueName());
        auto c1Outer = outerScope.contains(c1->getUniqueName());
        std::shared_ptr<Expression> listSide;
        std::shared_ptr<Expression> elemSide;
        if (c0Outer && !c1Outer) {
            listSide = c0;
            elemSide = c1;
        } else if (c1Outer && !c0Outer) {
            listSide = c1;
            elemSide = c0;
        } else {
            return false;
        }
        if (elemSide->expressionType != ExpressionType::PROPERTY ||
            !elemSide->constCast<PropertyExpression>().isSingleLabel()) {
            return false;
        }
        auto& elemPropRef = elemSide->constCast<PropertyExpression>();
        if (!legVars.contains(elemPropRef.getVariableName()) ||
            legVars.contains(listSide->getUniqueName())) {
            return false;
        }
        if (convertIdx >= 0) {
            return false;
        }
        convertIdx = static_cast<int>(i);
        listObj = listSide;
        elemProp = elemSide;
    }
    if (convertIdx < 0) {
        return false;
    }
    auto collectName = listObj->getUniqueName();
    // Every other predicate must be free of hidden references; leg-variable touches are
    // validated below (only the anchor PK may remain).
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (static_cast<int>(i) == convertIdx) {
            continue;
        }
        if (containsSubqueryOrLambda(predicates[i]) || containsRef(predicates[i], collectName)) {
            return false;
        }
    }
    // 2. Validate the producing COLLECT: single-arg over a property of the same
    // table/property, null-free subtree, no fan-out above it.
    std::shared_ptr<Expression> collectArg;
    expression_vector groupKeys;
    auto aggOp = findPropertyCollectAggregate(leftPlan.getLastOperator().get(), collectName,
        collectArg, groupKeys);
    if (aggOp == nullptr || collectArg == nullptr ||
        collectArg->expressionType != ExpressionType::PROPERTY ||
        !collectArg->constCast<PropertyExpression>().isSingleLabel()) {
        return false;
    }
    auto& collectProp = collectArg->constCast<PropertyExpression>();
    auto& elemPropRef = elemProp->constCast<PropertyExpression>();
    if (collectProp.getSingleTableID() != elemPropRef.getSingleTableID() ||
        collectProp.getPropertyName() != elemPropRef.getPropertyName()) {
        return false;
    }
    if (subtreeHasNullSupply(aggOp)) {
        return false;
    }
    std::vector<planner::LogicalOperator*> path;
    if (!findPath(leftPlan.getLastOperator().get(), aggOp, path) || pathHasFanOut(path)) {
        return false;
    }
    auto& schema = *leftPlan.getSchema();
    auto listScoped = findInScope(schema, collectName);
    if (listScoped == nullptr) {
        return false;
    }
    expression_vector distinctKeys;
    for (auto& key : groupKeys) {
        auto scoped = findInScope(schema, key->getUniqueName());
        if (scoped == nullptr) {
            return false;
        }
        distinctKeys.push_back(scoped);
    }
    // 3. Seed viability: the element's node, single table, PK with an index.
    std::shared_ptr<NodeExpression> seedNode;
    for (auto i = 0u; i < queryGraph->getNumQueryNodes(); ++i) {
        auto node = queryGraph->getQueryNode(i);
        if (node->getUniqueName() == elemPropRef.getVariableName()) {
            seedNode = node;
            break;
        }
    }
    if (seedNode == nullptr || seedNode->getTableIDs().size() != 1) {
        return false;
    }
    auto seedTableID = seedNode->getTableIDs()[0];
    if (!elemPropRef.isPrimaryKey(seedTableID)) {
        return false;
    }
    auto* seedTable =
        storage::StorageManager::tryGetNativeNodeTable(*clientContext, *seedNode->getEntry(0));
    if (!seedTable || !seedTable->hasUsablePrimaryKeyIndex()) {
        return false;
    }
    // Anchor: a constant PK equality on another single-table node (at most one), and no
    // other predicate may touch any leg variable.
    std::shared_ptr<NodeExpression> anchorNode;
    int anchorPredIdx = -1;
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (static_cast<int>(i) == convertIdx) {
            continue;
        }
        auto& pred = predicates[i];
        if (pred->expressionType != ExpressionType::EQUALS) {
            // Residual non-equality predicates are applied after the chain; they must not
            // touch leg variables (they cannot be placed mid-chain).
            if (!isVarFree(pred)) {
                auto collector = DependentVarNameCollector();
                collector.visit(pred);
                for (auto& var : collector.getVarNames()) {
                    if (legVars.contains(var)) {
                        return false;
                    }
                }
            }
            continue;
        }
        auto lhs = pred->getChild(0);
        auto rhs = pred->getChild(1);
        bool matched = false;
        for (auto n = 0u; n < queryGraph->getNumQueryNodes(); ++n) {
            auto node = queryGraph->getQueryNode(n);
            if (node->getTableIDs().size() != 1) {
                continue;
            }
            auto tableID = node->getTableIDs()[0];
            auto l = lhs;
            auto r = rhs;
            if (isNodePrimaryKey(*r, *node, tableID)) {
                std::swap(l, r);
            }
            if (isNodePrimaryKey(*l, *node, tableID) && isVarFree(r)) {
                if (anchorNode != nullptr || node->getUniqueName() == seedNode->getUniqueName()) {
                    return false;
                }
                anchorNode = node;
                anchorPredIdx = static_cast<int>(i);
                matched = true;
                break;
            }
        }
        if (!matched) {
            // A leg-variable-touching equality that is not the anchor disqualifies.
            auto collector = DependentVarNameCollector();
            collector.visit(pred);
            for (auto& var : collector.getVarNames()) {
                if (legVars.contains(var)) {
                    return false;
                }
            }
        }
    }
    // 4. Linearity walk from the seed. Stops at the anchor (meet mode) or at the path
    // end (full-walk mode, anchor-free only).
    std::unordered_map<std::string, std::shared_ptr<NodeExpression>> nodeByName;
    for (auto i = 0u; i < queryGraph->getNumQueryNodes(); ++i) {
        auto node = queryGraph->getQueryNode(i);
        nodeByName[node->getUniqueName()] = node;
    }
    struct ChainStep {
        std::shared_ptr<RelExpression> rel;
        std::shared_ptr<NodeExpression> nbr;
    };
    std::vector<ChainStep> steps;
    std::unordered_set<std::string> usedRels;
    std::shared_ptr<RelExpression> meetRel;
    auto meetNode = seedNode;
    auto cur = seedNode;
    auto numRels = queryGraph->getNumQueryRels();
    while (true) {
        std::vector<ChainStep> cands;
        for (auto i = 0u; i < numRels; ++i) {
            auto rel = queryGraph->getQueryRel(i);
            if (usedRels.contains(rel->getUniqueName())) {
                continue;
            }
            auto srcIsCur = *rel->getSrcNode() == *cur;
            auto dstIsCur = *rel->getDstNode() == *cur;
            if (srcIsCur && dstIsCur) {
                return false;
            }
            if (!srcIsCur && !dstIsCur) {
                continue;
            }
            auto nbr = srcIsCur ? rel->getDstNode() : rel->getSrcNode();
            cands.push_back({rel, nbr});
        }
        if (cands.size() != 1) {
            if (!cands.empty() || anchorNode != nullptr || usedRels.size() != numRels) {
                return false;
            }
            break;
        }
        auto stepRel = cands[0].rel;
        auto stepNbr = cands[0].nbr;
        if (anchorNode != nullptr && *stepNbr == *anchorNode) {
            meetRel = stepRel;
            meetNode = cur;
            break;
        }
        steps.push_back({stepRel, stepNbr});
        usedRels.insert(stepRel->getUniqueName());
        cur = stepNbr;
        if (steps.size() > numRels) {
            return false;
        }
    }
    if (meetRel != nullptr && usedRels.size() + 1 != numRels) {
        return false;
    }
    // 5. Mutate: UNWIND + DISTINCT, PK lookup, chain extends, anchor meet.
    // Hand-built scans bypass DP enumeration, which normally initializes the cardinality
    // estimator (planQueryGraph); initialize it for this leg explicitly.
    cardinalityEstimator.init(*queryGraph);
    Binder binder(clientContext);
    auto freshElem = std::make_shared<PropertyExpression>(elemPropRef);
    freshElem->setUniqueName(binder.getUniqueExpressionName(elemProp->getUniqueName()));
    auto unwind =
        std::make_shared<LogicalUnwind>(listScoped, freshElem, nullptr, leftPlan.getLastOperator());
    appendFlattens(unwind->getGroupsPosToFlatten(), leftPlan);
    unwind->setChild(0, leftPlan.getLastOperator());
    unwind->computeFactorizedSchema();
    leftPlan.setLastOperator(unwind);
    distinctKeys.push_back(freshElem);
    expression_vector payloads;
    for (auto& expr : leftPlan.getSchema()->getExpressionsInScope()) {
        auto name = expr->getUniqueName();
        if (name == collectName || name == freshElem->getUniqueName()) {
            continue;
        }
        bool isKey = false;
        for (auto& key : distinctKeys) {
            isKey = isKey || name == key->getUniqueName();
        }
        if (!isKey) {
            payloads.push_back(expr);
        }
    }
    auto distinct = std::make_shared<LogicalDistinct>(distinctKeys, leftPlan.getLastOperator());
    distinct->setPayloads(std::move(payloads));
    appendFlattens(distinct->getGroupsPosToFlatten(), leftPlan);
    distinct->setChild(0, leftPlan.getLastOperator());
    distinct->computeFactorizedSchema();
    leftPlan.setLastOperator(distinct);
    // PK lookup of the seed node keyed by the unwound values.
    appendFlattens(leftPlan.getSchema()->getGroupsPosInScope(), leftPlan);
    auto seedProps = getProperties(*seedNode);
    seedProps.erase(std::remove_if(seedProps.begin(), seedProps.end(),
                        [](const std::shared_ptr<Expression>& expression) {
                            return expression->constCast<PropertyExpression>().isInternalID();
                        }),
        seedProps.end());
    const auto dependentExprs = getDependentExprs(freshElem, *leftPlan.getSchema());
    DASSERT(!dependentExprs.empty());
    const auto outputGroupPos = leftPlan.getSchema()->getGroupPos(*dependentExprs[0]);
    for ([[maybe_unused]] auto& dependentExpr : dependentExprs) {
        DASSERT(leftPlan.getSchema()->getGroupPos(*dependentExpr) == outputGroupPos);
    }
    auto lookup =
        std::make_shared<LogicalQueryPrimaryKeyLookup>(seedTableID, seedNode->getInternalID(),
            seedProps, freshElem, outputGroupPos, leftPlan.getLastOperator());
    lookup->computeFactorizedSchema();
    lookup->setCardinality(leftPlan.getCardinality());
    leftPlan.setLastOperator(std::move(lookup));
    // Walk the chain.
    auto curObj = seedNode;
    for (auto& step : steps) {
        auto dir = chainExtendDirection(*step.rel, *curObj);
        appendExtend(curObj, step.nbr, step.rel, dir, getProperties(*step.rel), leftPlan);
        curObj = step.nbr;
    }
    // Anchor meet: PK scan + one extend, the meeting node's properties, then the meet
    // join. Skipped in anchor-free full-walk mode.
    if (meetRel != nullptr) {
        LogicalPlan anchorPlan;
        appendScanNodeTable(anchorNode->getInternalID(), anchorNode->getTableIDs(),
            getProperties(*anchorNode), anchorPlan, anchorNode.get());
        appendFilter(predicates[anchorPredIdx], anchorPlan);
        auto meetDir = chainExtendDirection(*meetRel, *anchorNode);
        appendExtend(anchorNode, meetNode, meetRel, meetDir, getProperties(*meetRel), anchorPlan);
        LogicalPlan propsPlan;
        appendScanNodeTable(meetNode->getInternalID(), meetNode->getTableIDs(),
            getProperties(*meetNode), propsPlan, meetNode.get());
        appendHashJoin(expression_vector{meetNode->getInternalID()}, JoinType::INNER, anchorPlan,
            propsPlan, anchorPlan);
        appendHashJoin(expression_vector{meetNode->getInternalID()}, JoinType::INNER, leftPlan,
            anchorPlan, leftPlan);
    }
    // Attach any still-missing leg-node properties (extends bind IDs only; the seed
    // lookup and anchor scan carry their own).
    for (auto i = 0u; i < queryGraph->getNumQueryNodes(); ++i) {
        auto node = queryGraph->getQueryNode(i);
        expression_vector missing;
        for (auto& prop : getProperties(*node)) {
            if (!leftPlan.getSchema()->isExpressionInScope(*prop)) {
                missing.push_back(prop);
            }
        }
        if (missing.empty()) {
            continue;
        }
        LogicalPlan propsPlan;
        appendScanNodeTable(node->getInternalID(), node->getTableIDs(), missing, propsPlan,
            node.get());
        appendHashJoin(expression_vector{node->getInternalID()}, JoinType::INNER, leftPlan,
            propsPlan, leftPlan);
    }
    // Residual predicates (none may touch leg variables by construction).
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (static_cast<int>(i) == convertIdx || static_cast<int>(i) == anchorPredIdx) {
            continue;
        }
        appendFilter(predicates[i], leftPlan);
    }
    return true;
}

// ---- Scalar-seeded chain for correlated PK equalities (Q6) ----
// Shape: MATCH <leg> WHERE n.Prop = <outer scalar> with n.Prop the node's single-table
// primary key (e.g. Q6's t.ID = knownTagId, bound outside). The equality is
// outer-dependent, so planRegularMatch would pull it above the join while the DP
// enumerator plans the leg standalone from full scans. Instead the leg is decorrelated:
// an ACCUMULATE + EXPRESSIONS_SCAN pair (the standard correlated-execution plumbing,
// linked by CorrelatedSubqueryUnnestSolver) feeds DISTINCT key values into a PK lookup
// of the seed node, tree-walk extends cover every rel (outer-bound neighbors first, so
// the chain correlates early), and the chain hash-joins back onto the outer plan on the
// correlated node IDs plus the key (airtight under multi-valued keys). Residuals
// evaluable in the chain apply before the join, the rest after; unfetched leg-node
// properties attach afterwards like the property-seeded chain above.
// Fires only for a single-graph, non-recursive leg with exactly one convertible PK
// equality (outer-evaluable key with an outer dependent; pure constants stay on the
// regular path), at least one outer-correlated node ID to join back on, and full
// acyclic rel coverage. Anything else returns false and the caller falls back untouched.
// Compared to the closed PR #1062 this needs no deep copy of the outer prefix (no
// operator audit list), no fresh variable copies (the build starts from the key alone,
// so the leg's own nodes are unbound and never collide with the outer scope), and no
// SIP flag on the main join (ACCUMULATE-probe joins skip SIP in HashJoinSIPOptimizer).
bool Planner::tryPlanScalarSeededChain(const QueryGraphCollection& queryGraphCollection,
    const expression_vector& predicates, LogicalPlan& leftPlan) {
    if (!clientContext->getClientConfig()->enablePlanOptimizer) {
        return false;
    }
    if (leftPlan.isEmpty() || leftPlan.hasUpdate() ||
        queryGraphCollection.getNumQueryGraphs() != 1) {
        return false;
    }
    auto queryGraph = queryGraphCollection.getQueryGraph(0);
    if (queryGraph->getNumQueryRels() == 0) {
        return false;
    }
    for (auto i = 0u; i < queryGraph->getNumQueryRels(); ++i) {
        if (queryGraph->getQueryRel(i)->getRelType() != QueryRelType::NON_RECURSIVE) {
            return false;
        }
    }
    auto outerScope = collectOuterScopeNames(*leftPlan.getSchema());
    auto legVars = collectGraphVarNames(queryGraphCollection);
    for (auto& pred : predicates) {
        if (isListContainsFunc(pred) || containsSubqueryOrLambda(pred)) {
            return false;
        }
    }
    // 1. The single convertible PK equality: node PK vs. an outer-evaluable key with at
    // least one outer dependent. A constant key (no dependents) never qualifies, so this
    // cannot steal legs better served by constant-driven planning.
    std::shared_ptr<NodeExpression> seedNode;
    std::shared_ptr<Expression> seedKey;
    int convertIdx = -1;
    for (auto i = 0u; i < predicates.size(); ++i) {
        auto& pred = predicates[i];
        if (pred->expressionType != ExpressionType::EQUALS) {
            continue;
        }
        auto lhs = pred->getChild(0);
        auto rhs = pred->getChild(1);
        for (auto n = 0u; n < queryGraph->getNumQueryNodes(); ++n) {
            auto node = queryGraph->getQueryNode(n);
            if (node->getTableIDs().size() != 1) {
                continue;
            }
            auto tableID = node->getTableIDs()[0];
            auto l = lhs;
            auto r = rhs;
            if (isNodePrimaryKey(*r, *node, tableID)) {
                std::swap(l, r);
            }
            if (!isNodePrimaryKey(*l, *node, tableID)) {
                continue;
            }
            if (!leftPlan.getSchema()->evaluable(*r) ||
                getDependentExprs(r, *leftPlan.getSchema()).empty()) {
                continue;
            }
            if (convertIdx >= 0) {
                return false;
            }
            convertIdx = static_cast<int>(i);
            seedNode = node;
            seedKey = r;
        }
    }
    if (convertIdx < 0) {
        return false;
    }
    if (outerScope.contains(seedNode->getUniqueName()) ||
        outerScope.contains(seedNode->getInternalID()->getUniqueName())) {
        return false;
    }
    auto seedTableID = seedNode->getTableIDs()[0];
    auto* seedTable =
        storage::StorageManager::tryGetNativeNodeTable(*clientContext, *seedNode->getEntry(0));
    if (!seedTable || !seedTable->hasUsablePrimaryKeyIndex()) {
        return false;
    }
    // Every other predicate must be a (possibly deferred) filter: no hidden constructs,
    // and all dependent variables bound by the chain (leg vars) or already bound (outer).
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (static_cast<int>(i) == convertIdx) {
            continue;
        }
        auto collector = DependentVarNameCollector();
        collector.visit(predicates[i]);
        for (auto& var : collector.getVarNames()) {
            if (!legVars.contains(var) && !outerScope.contains(var)) {
                return false;
            }
        }
    }
    // 2. Spanning-tree coverage from the seed. Steps toward outer-bound neighbors are
    // preferred: they correlate (filter) the chain early, while unbound fan-outs (Q6:
    // post->tag at ~3.5 per post) would otherwise multiply rows that later steps discard.
    // A rel with both ends bound is a cycle: bail. Unlike #1062 no fresh copies are
    // needed: the build below starts from the key alone, so every leg node is unbound
    // there and extending to it never collides with the outer scope.
    struct WalkStep {
        std::shared_ptr<RelExpression> rel;
        std::shared_ptr<NodeExpression> bound;
        std::shared_ptr<NodeExpression> nbr;
    };
    std::unordered_set<std::string> boundNames{seedNode->getUniqueName()};
    std::unordered_set<std::string> usedRels;
    std::vector<WalkStep> steps;
    auto numRels = queryGraph->getNumQueryRels();
    while (usedRels.size() < numRels) {
        std::optional<WalkStep> outerStep;
        std::optional<WalkStep> plainStep;
        for (auto i = 0u; i < numRels; ++i) {
            auto rel = queryGraph->getQueryRel(i);
            if (usedRels.contains(rel->getUniqueName())) {
                continue;
            }
            auto srcName = rel->getSrcNode()->getUniqueName();
            auto dstName = rel->getDstNode()->getUniqueName();
            if (srcName == dstName) {
                return false;
            }
            auto srcBound = boundNames.contains(srcName);
            auto dstBound = boundNames.contains(dstName);
            if (srcBound && dstBound) {
                return false;
            }
            std::shared_ptr<NodeExpression> boundObj;
            std::shared_ptr<NodeExpression> nbrObj;
            if (srcBound && !dstBound) {
                boundObj = rel->getSrcNode();
                nbrObj = rel->getDstNode();
            } else if (dstBound && !srcBound) {
                boundObj = rel->getDstNode();
                nbrObj = rel->getSrcNode();
            } else {
                continue;
            }
            auto isOuter = outerScope.contains(nbrObj->getInternalID()->getUniqueName());
            if (isOuter && !outerStep.has_value()) {
                outerStep = WalkStep{rel, boundObj, nbrObj};
            } else if (!isOuter && !plainStep.has_value()) {
                plainStep = WalkStep{rel, boundObj, nbrObj};
            }
        }
        const WalkStep* chosen = nullptr;
        if (outerStep.has_value()) {
            chosen = &outerStep.value();
        } else if (plainStep.has_value()) {
            chosen = &plainStep.value();
        } else {
            return false;
        }
        boundNames.insert(chosen->nbr->getUniqueName());
        steps.push_back(*chosen);
        usedRels.insert(chosen->rel->getUniqueName());
    }
    // Correlated node IDs to join back on (seed itself is never outer-bound: checked).
    std::vector<std::string> corrIDNames;
    for (auto i = 0u; i < queryGraph->getNumQueryNodes(); ++i) {
        auto node = queryGraph->getQueryNode(i);
        if (outerScope.contains(node->getInternalID()->getUniqueName())) {
            corrIDNames.push_back(node->getInternalID()->getUniqueName());
        }
    }
    if (corrIDNames.empty()) {
        return false;
    }
    auto keyOuter = findInScope(*leftPlan.getSchema(), seedKey->getUniqueName());
    if (keyOuter == nullptr) {
        return false;
    }
    // Resolve the probe-side join objects before mutating leftPlan (ACCUMULATE preserves
    // the expressions, so the shared_ptrs stay valid afterwards).
    expression_vector probeIDs;
    for (auto& name : corrIDNames) {
        auto probeObj = findInScope(*leftPlan.getSchema(), name);
        if (probeObj == nullptr) {
            return false;
        }
        probeIDs.push_back(probeObj);
    }
    // 3. Build the chain in an independent plan: DISTINCT keys -> PK lookup -> extends.
    // All fallible work happens here, before leftPlan is touched.
    cardinalityEstimator.init(*queryGraph);
    LogicalPlan build;
    appendExpressionsScan(expression_vector{keyOuter}, build);
    build.getLastOperator()->setCardinality(leftPlan.getCardinality());
    auto keyInBuild = findInScope(*build.getSchema(), keyOuter->getUniqueName());
    if (keyInBuild == nullptr) {
        return false;
    }
    appendDistinct(expression_vector{keyInBuild}, build);
    auto keyScoped = findInScope(*build.getSchema(), keyOuter->getUniqueName());
    if (keyScoped == nullptr) {
        return false;
    }
    appendFlattens(build.getSchema()->getGroupsPosInScope(), build);
    auto seedProps = getProperties(*seedNode);
    seedProps.erase(std::remove_if(seedProps.begin(), seedProps.end(),
                        [](const std::shared_ptr<Expression>& expression) {
                            return expression->constCast<PropertyExpression>().isInternalID();
                        }),
        seedProps.end());
    const auto dependentExprs = getDependentExprs(keyScoped, *build.getSchema());
    if (dependentExprs.empty()) {
        return false;
    }
    const auto outputGroupPos = build.getSchema()->getGroupPos(*dependentExprs[0]);
    auto lookup = std::make_shared<LogicalQueryPrimaryKeyLookup>(seedTableID,
        seedNode->getInternalID(), seedProps, keyScoped, outputGroupPos, build.getLastOperator());
    lookup->computeFactorizedSchema();
    lookup->setCardinality(build.getCardinality());
    build.setLastOperator(std::move(lookup));
    for (auto& step : steps) {
        auto dir = chainExtendDirection(*step.rel, *step.bound);
        appendExtend(step.bound, step.nbr, step.rel, dir, getProperties(*step.rel), build);
    }
    expression_vector deferred;
    for (auto i = 0u; i < predicates.size(); ++i) {
        if (static_cast<int>(i) == convertIdx) {
            continue;
        }
        if (build.getSchema()->evaluable(*predicates[i])) {
            appendFilter(predicates[i], build);
        } else {
            deferred.push_back(predicates[i]);
        }
    }
    auto keyBuild = findInScope(*build.getSchema(), keyOuter->getUniqueName());
    if (keyBuild == nullptr) {
        return false;
    }
    std::vector<expression_pair> joinConditions;
    for (auto i = 0u; i < corrIDNames.size(); ++i) {
        auto buildObj = findInScope(*build.getSchema(), corrIDNames[i]);
        if (buildObj == nullptr) {
            return false;
        }
        joinConditions.emplace_back(probeIDs[i], buildObj);
    }
    joinConditions.emplace_back(keyOuter, keyBuild);
    // 4. Decorrelate: ACCUMULATE the outer keys (links the EXPRESSIONS_SCAN above via
    // CorrelatedSubqueryUnnestSolver) and hash-join the chain back.
    appendAccumulate(expression_vector{keyOuter}, leftPlan);
    appendHashJoin(joinConditions, JoinType::INNER, nullptr, leftPlan, build, leftPlan);
    for (auto i = 0u; i < queryGraph->getNumQueryNodes(); ++i) {
        auto node = queryGraph->getQueryNode(i);
        expression_vector missing;
        for (auto& prop : getProperties(*node)) {
            if (!leftPlan.getSchema()->isExpressionInScope(*prop)) {
                missing.push_back(prop);
            }
        }
        if (missing.empty()) {
            continue;
        }
        LogicalPlan propsPlan;
        appendScanNodeTable(node->getInternalID(), node->getTableIDs(), missing, propsPlan,
            node.get());
        appendHashJoin(expression_vector{node->getInternalID()}, JoinType::INNER, leftPlan,
            propsPlan, leftPlan);
        // The probe carries the whole outer row, so a probe-to-build mask materializes
        // wide rows to prune a small dimension scan: never worth it. Build-to-probe
        // masks still apply.
        leftPlan.getLastOperator()->cast<LogicalHashJoin>().getSIPInfoUnsafe().position =
            SemiMaskPosition::PROHIBIT_PROBE_TO_BUILD;
    }
    for (auto& pred : deferred) {
        appendFilter(pred, leftPlan);
    }
    return true;
}

} // namespace planner
} // namespace lbug
