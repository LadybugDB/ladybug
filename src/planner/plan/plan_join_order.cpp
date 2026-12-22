#include <algorithm>
#include <cmath>

#include "binder/bound_scan_source.h"
#include "binder/expression/property_expression.h"
#include "binder/expression_visitor.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/catalog_entry_type.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/enums/extend_direction_util.h"
#include "common/enums/join_type.h"
#include "common/enums/rel_direction.h"
#include "common/enums/table_type.h"
#include "common/exception/runtime.h"
#include "common/utils.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "planner/join_order/cost_model.h"
#include "planner/join_order/join_plan_solver.h"
#include "planner/join_order/join_tree_constructor.h"
#include "planner/operator/extend/base_logical_extend.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "planner/planner.h"
#include "transaction/transaction.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

// True when the expression reads at least one variable (a node, relationship or scalar variable
// introduced by WITH). A predicate for which this is false is constant for the whole query -- a
// literal, or an expression over parameters, whose values are fixed for one execution but unknown
// at plan time.
static bool dependsOnAnyVariable(const std::shared_ptr<Expression>& expression) {
    auto collector = DependentVarNameCollector();
    collector.visit(expression);
    return !collector.getVarNames().empty();
}

// True when the predicates contain an equality between an expression over the given node
// and a constant (variable-free) expression, e.g. a restated outer filter like a.ID = 123
// inside an OPTIONAL MATCH / EXISTS subquery. Shared with the subquery unnesting logic in
// plan_subquery.cpp (which treats such predicates as filters rather than join keys).
static bool hasConstantPredicate(const binder::NodeExpression& node,
    const binder::expression_vector& predicates) {
    for (auto& predicate : predicates) {
        if (predicate->expressionType != common::ExpressionType::EQUALS) {
            continue;
        }
        auto lhsHasVars = dependsOnAnyVariable(predicate->getChild(0));
        auto rhsHasVars = dependsOnAnyVariable(predicate->getChild(1));
        if (lhsHasVars == rhsHasVars) {
            continue;
        }
        auto side = lhsHasVars ? predicate->getChild(0) : predicate->getChild(1);
        auto collector = DependentVarNameCollector();
        collector.visit(side);
        if (collector.getVarNames().contains(node.getUniqueName())) {
            return true;
        }
    }
    return false;
}

LogicalPlan Planner::planQueryGraphCollectionInNewContext(
    const QueryGraphCollection& queryGraphCollection, const QueryGraphPlanningInfo& info) {
    auto prevContext = enterNewContext();
    auto plan = planQueryGraphCollection(queryGraphCollection, info);
    exitContext(std::move(prevContext));
    return plan;
}

static int32_t getConnectedQueryGraphIdx(const QueryGraphCollection& queryGraphCollection,
    const QueryGraphPlanningInfo& info, const std::vector<bool>& skipGraph) {
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        if (skipGraph[i]) {
            continue;
        }
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        for (auto& queryNode : queryGraph->getQueryNodes()) {
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                return i;
            }
        }
    }
    return -1;
}

LogicalPlan Planner::planQueryGraphCollection(const QueryGraphCollection& queryGraphCollection,
    const QueryGraphPlanningInfo& info) {
    DASSERT(queryGraphCollection.getNumQueryGraphs() > 0);
    auto& corrExprs = info.corrExprs;
    // CORRELATED planning plans every query graph but the one that carries the ExpressionsScan in
    // isolation, so a graph of only correlated nodes and no rels (e.g. `(n3)` in OPTIONAL MATCH
    // where n3 is from the outer plan) would be a full node-table scan that multiplies cardinality
    // (#697). Such graphs are skipped; the ExpressionsScan provides their nodes, so it is planned
    // with a graph that is not skipped, or on its own. UNNEST_CORRELATED planning joins the plan
    // back on every correlated node ID, so it needs these graphs planned.
    std::vector<bool> skipGraph(queryGraphCollection.getNumQueryGraphs(), false);
    bool anyNonSkipped = false;
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        if (queryGraph->getNumQueryRels() == 0 &&
            info.subqueryType == SubqueryPlanningType::CORRELATED) {
            bool allNodesCorrelated = true;
            for (auto& node : queryGraph->getQueryNodes()) {
                if (!info.containsCorrExpr(*node->getInternalID())) {
                    allNodesCorrelated = false;
                    break;
                }
            }
            skipGraph[i] = allNodesCorrelated;
        }
        if (!skipGraph[i]) {
            anyNonSkipped = true;
        }
    }
    auto bareGraph = skipGraph;
    // If every graph would be skipped, preserve the first one to keep the plan valid.
    if (!anyNonSkipped && queryGraphCollection.getNumQueryGraphs() > 0) {
        skipGraph[0] = false;
    }
    // Pick a query graph to plan ExpressionsScan. If -1 is returned, we fall back to cross
    // product.
    int32_t queryGraphIdxToPlanExpressionsScan = -1;
    if (info.subqueryType == SubqueryPlanningType::CORRELATED) {
        queryGraphIdxToPlanExpressionsScan =
            getConnectedQueryGraphIdx(queryGraphCollection, info, skipGraph);
    }

    // CountExistenceOptimizer leaves an input with a volatile predicate unlimited, so it keeps the
    // usual plan. The pipeline checks the names of its copy nodes against its own query graph
    // only, so it is not used next to other graphs.
    const bool firstMatchOnly =
        info.firstMatchOnly && queryGraphCollection.getNumQueryGraphs() == 1 &&
        std::none_of(info.predicates.begin(), info.predicates.end(),
            [](const auto& predicate) { return ExpressionVisitor::isVolatile(*predicate); });
    std::unordered_set<uint32_t> evaluatedPredicatesIndices;
    std::vector<LogicalPlan> planPerQueryGraph;
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        if (skipGraph[i]) {
            continue;
        }
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        // Extract predicates for current query graph
        std::unordered_set<uint32_t> predicateToEvaluateIndices;
        for (auto j = 0u; j < info.predicates.size(); ++j) {
            // A predicate that depends on no variable cannot be assigned to a query graph, even
            // though `canProjectExpression` answers true for it (vacuously — it has no variable
            // that the graph fails to contain). Assigning it marks it evaluated, and the join
            // order search below then never emits it: `isExpressionNewlyMatched` reports an
            // empty variable set as already matched in the previous subgraph, at every step.
            // The predicate would be silently dropped from the plan.
            //
            // Literals were already excluded here, which is why `WHERE 1 = 2` still filtered
            // while `WHERE $depth >= 2` did not: a predicate built from parameters is not a
            // literal and cannot be folded, because its value arrives only at execution.
            // Leaving both to the remaining-predicate pass below gives them a real filter.
            if (!dependsOnAnyVariable(info.predicates[j])) {
                continue;
            }
            if (evaluatedPredicatesIndices.contains(j)) {
                continue;
            }
            if (queryGraph->canProjectExpression(info.predicates[j])) {
                predicateToEvaluateIndices.insert(j);
            }
        }
        evaluatedPredicatesIndices.insert(predicateToEvaluateIndices.begin(),
            predicateToEvaluateIndices.end());
        expression_vector predicatesToEvaluate;
        for (auto idx : predicateToEvaluateIndices) {
            predicatesToEvaluate.push_back(info.predicates[idx]);
        }
        LogicalPlan plan;
        auto newInfo = info;
        newInfo.predicates = predicatesToEvaluate;
        newInfo.firstMatchOnly = firstMatchOnly;
        switch (info.subqueryType) {
        case SubqueryPlanningType::NONE:
        case SubqueryPlanningType::UNNEST_CORRELATED: {
            plan = planQueryGraph(*queryGraph, newInfo);
        } break;
        case SubqueryPlanningType::CORRELATED: {
            if (i == (uint32_t)queryGraphIdxToPlanExpressionsScan) {
                // Plan ExpressionsScan with current query graph.
                plan = planQueryGraph(*queryGraph, newInfo);
            } else {
                // Plan current query graph as an isolated query graph.
                newInfo.subqueryType = SubqueryPlanningType::NONE;
                plan = planQueryGraph(*queryGraph, newInfo);
            }
        } break;
        default:
            UNREACHABLE_CODE;
        }
        planPerQueryGraph.push_back(std::move(plan));
    }
    // Fail to plan ExpressionsScan with any query graph. Plan it independently and fall back to
    // cross product.
    if (info.subqueryType == SubqueryPlanningType::CORRELATED &&
        queryGraphIdxToPlanExpressionsScan == -1) {
        auto plan = LogicalPlan();
        appendExpressionsScan(corrExprs, plan);
        appendDistinct(corrExprs, plan);
        planPerQueryGraph.push_back(std::move(plan));
    }
    // Take cross products
    auto plan = planPerQueryGraph[0].copy();
    for (auto i = 1u; i < planPerQueryGraph.size(); ++i) {
        appendCrossProduct(plan, planPerQueryGraph[i], plan);
    }
    // In correlated planning the ExpressionsScan replays NULL outer nodes too, and the join back
    // matches NULL keys, but a NULL node matches no pattern. A pattern that is one bare graph needs
    // no filter: in OPTIONAL MATCH it adds nothing to the row and a path over a NULL node is NULL,
    // EXISTS and COUNT already filter their outer nodes, and the binder rejects such a MERGE.
    if (queryGraphCollection.getNumQueryGraphs() > 1) {
        for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
            if (!bareGraph[i]) {
                continue;
            }
            for (auto& node : queryGraphCollection.getQueryGraph(i)->getQueryNodes()) {
                appendNotNullFilter(node->getInternalID(), plan);
            }
        }
    }
    // Apply remaining predicates
    expression_vector remainingPredicates;
    for (auto i = 0u; i < info.predicates.size(); ++i) {
        if (!evaluatedPredicatesIndices.contains(i)) {
            remainingPredicates.push_back(info.predicates[i]);
        }
    }
    for (auto& predicate : remainingPredicates) {
        appendFilter(predicate, plan);
    }
    return plan;
}

LogicalPlan Planner::planQueryGraph(const QueryGraph& queryGraph,
    const QueryGraphPlanningInfo& info) {
    auto prevPlanningInfo = currentQueryGraphPlanningInfo;
    currentQueryGraphPlanningInfo = &info;
    context.init(&queryGraph, info.predicates);
    cardinalityEstimator.init(queryGraph);
    if (info.hint != nullptr) {
        auto constructor =
            JoinTreeConstructor(queryGraph, propertyExprCollection, info.predicates, info);
        auto joinTree = constructor.construct(info.hint);
        auto plan = JoinPlanSolver(this).solve(joinTree);
        currentQueryGraphPlanningInfo = prevPlanningInfo;
        return plan.copy();
    }
    planBaseTableScans(info);
    context.currentLevel++;
    while (context.currentLevel < context.maxLevel) {
        planLevel(context.currentLevel++);
    }

    auto fullyMatchedSubqueryGraph = context.getFullyMatchedSubqueryGraph();
    if (!context.containPlans(fullyMatchedSubqueryGraph)) {
        if (context.subPlansTable->hasExceededPlanLimit()) {
            throw RuntimeException(
                "Query planning exceeded the join enumeration limits. Try simplifying the MATCH "
                "pattern, splitting it into multiple query parts, or using a join hint.");
        }
        throw RuntimeException("Unable to construct a complete plan for the query graph.");
    }
    auto& plans = context.getPlans(fullyMatchedSubqueryGraph);
    auto bestIdx = 0;
    for (auto i = 1u; i < plans.size(); ++i) {
        if (plans[i].getCost() < plans[bestIdx].getCost()) {
            bestIdx = i;
        }
    }
    auto bestPlan = plans[bestIdx].copy();
    // The pipeline reaches its first match without reading a build side. It starts from a node's
    // own scan plan, which holds the node's predicates only when no outer query binds the node.
    if (info.firstMatchOnly && info.subqueryType == SubqueryPlanningType::NONE &&
        queryGraph.getNumQueryRels() > 0) {
        double pipelineCost = 0;
        auto pipeline = planFirstMatchPipeline(queryGraph, pipelineCost);
        const auto maxCost =
            PlannerKnobs::FIRST_MATCH_MAX_COST_RATIO * static_cast<double>(bestPlan.getCost());
        if (pipeline.has_value() && pipelineCost < maxCost) {
            bestPlan = std::move(*pipeline);
        }
    }
    if (queryGraph.isEmpty()) {
        appendEmptyResult(bestPlan);
    }
    currentQueryGraphPlanningInfo = prevPlanningInfo;
    return bestPlan;
}

void Planner::planLevel(uint32_t level) {
    DASSERT(level > 1);
    if (level > MAX_LEVEL_TO_PLAN_EXACTLY) {
        planLevelApproximately(level);
    } else {
        planLevelExactly(level);
    }
}

void Planner::planLevelExactly(uint32_t level) {
    auto maxLeftLevel = floor(level / 2.0);
    for (auto leftLevel = 1u; leftLevel <= maxLeftLevel; ++leftLevel) {
        auto rightLevel = level - leftLevel;
        if (leftLevel > 1) { // wcoj requires at least 2 rels
            planWCOJoin(leftLevel, rightLevel);
        }
        planInnerJoin(leftLevel, rightLevel);
    }
}

void Planner::planLevelApproximately(uint32_t level) {
    planInnerJoin(1, level - 1);
}

void Planner::planBaseTableScans(const QueryGraphPlanningInfo& info) {
    auto queryGraph = context.getQueryGraph();
    switch (info.subqueryType) {
    case SubqueryPlanningType::NONE: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            planNodeScan(nodePos);
        }
    } break;
    case SubqueryPlanningType::UNNEST_CORRELATED: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            auto queryNode = queryGraph->getQueryNode(nodePos);
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                // NodeID will be a join condition with outer plan so very likely we will apply a
                // semi mask later in the optimization stage. So we can assume the cardinality will
                // not exceed outer plan cardinality.
                cardinalityEstimator.rectifyCardinality(*queryNode->getInternalID(),
                    info.corrExprsCard);
                // In un-nested subquery, e.g. MATCH (a) OPTIONAL MATCH (a)-[e1]->(b), the inner
                // query ("(a)-[e1]->(b)") needs to scan a, which is already scanned in the outer
                // query (a). To avoid scanning storage twice, we keep track of node table "a" and
                // make sure when planning inner query, we only scan internal ID of "a".
                // Exception: a correlated node carrying a constant predicate (e.g. a restated
                // outer filter like a.ID = 123) must be scanned with properties so the
                // predicate is applied as a filter. An ID-only scan would silently drop it
                // (level-1 filter emission only sees full node scans), producing wrong
                // results for unnested EXISTS/OPTIONAL subqueries.
                if (hasConstantPredicate(*queryNode, info.predicates)) {
                    planNodeScan(nodePos);
                } else {
                    planNodeIDScan(nodePos);
                }
            } else {
                planNodeScan(nodePos);
            }
        }
    } break;
    case SubqueryPlanningType::CORRELATED: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            auto queryNode = queryGraph->getQueryNode(nodePos);
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                continue;
            }
            planNodeScan(nodePos);
        }
        planCorrelatedExpressionsScan(info);
    } break;
    default:
        UNREACHABLE_CODE;
    }
    for (auto relPos = 0u; relPos < queryGraph->getNumQueryRels(); ++relPos) {
        planRelScan(relPos, info);
    }
}

void Planner::planCorrelatedExpressionsScan(const QueryGraphPlanningInfo& info) {
    auto queryGraph = context.getQueryGraph();
    auto newSubgraph = context.getEmptySubqueryGraph();
    auto& corrExprs = info.corrExprs;
    for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
        auto queryNode = queryGraph->getQueryNode(nodePos);
        if (info.containsCorrExpr(*queryNode->getInternalID())) {
            newSubgraph.addQueryNode(nodePos);
        }
    }
    auto plan = LogicalPlan();
    appendExpressionsScan(corrExprs, plan);
    plan.getLastOperator()->setCardinality(info.corrExprsCard);
    auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());
    appendFilters(predicates, plan);
    appendDistinct(corrExprs, plan);
    context.addPlan(newSubgraph, std::move(plan));
}

void Planner::planNodeScan(uint32_t nodePos) {
    auto node = context.queryGraph->getQueryNode(nodePos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryNode(nodePos);
    auto plan = LogicalPlan();
    auto properties = getProperties(*node);
    if (node->getEntries().size() == 1) {
        // getBoundScanInfo is the polymorphic authority: it returns non-null iff the
        // entry (or its referenced foreign entry) provides a scan function, covering
        // both FOREIGN_TABLE_ENTRY and shadow NODE_TABLE_ENTRY cases.  Regular native
        // entries return nullptr here, falling through to appendScanNodeTable.
        auto boundScanInfo =
            node->getEntries()[0]->getBoundScanInfo(clientContext, node->getUniqueName());
        if (boundScanInfo != nullptr) {
            // Use table function call for entries that supply a scan function
            appendTableFunctionCall(*boundScanInfo, plan);
        } else {
            appendScanNodeTable(node->getInternalID(), node->getTableIDs(), properties, plan,
                node.get());
        }
    } else {
        // Defensive: entries that provide their own scan function (e.g. remotely routed
        // partition substitutes installed by the binder) can only be planned as the single
        // entry of a pattern. The binder rejects mixes earlier; this guards against paths
        // that assemble entry sets without going through that expansion.
        for (auto* entry : node->getEntries()) {
            if (entry->getType() == catalog::CatalogEntryType::NODE_TABLE_ENTRY &&
                entry->ptrCast<catalog::NodeTableCatalogEntry>()->getScanFunction().has_value()) {
                throw RuntimeException(
                    "Cannot scan a mix of local tables and scan-function-backed entries.");
            }
        }
        appendScanNodeTable(node->getInternalID(), node->getTableIDs(), properties, plan,
            node.get());
    }
    auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());
    appendFilters(predicates, plan);
    context.addPlan(newSubgraph, std::move(plan));
}

void Planner::planNodeIDScan(uint32_t nodePos) {
    auto node = context.queryGraph->getQueryNode(nodePos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryNode(nodePos);
    auto plan = LogicalPlan();
    appendScanNodeTable(node->getInternalID(), node->getTableIDs(), {}, plan, node.get());
    context.addPlan(newSubgraph, std::move(plan));
}

static std::pair<std::shared_ptr<NodeExpression>, std::shared_ptr<NodeExpression>>
getBoundAndNbrNodes(const RelExpression& rel, ExtendDirection direction) {
    DASSERT(direction != ExtendDirection::BOTH);
    auto boundNode = direction == ExtendDirection::FWD ? rel.getSrcNode() : rel.getDstNode();
    auto dstNode = direction == ExtendDirection::FWD ? rel.getDstNode() : rel.getSrcNode();
    return make_pair(boundNode, dstNode);
}

static ExtendDirection getExtendDirection(const binder::RelExpression& relExpression,
    const binder::NodeExpression& boundNode) {
    if (relExpression.getDirectionType() == binder::RelDirectionType::BOTH) {
        DASSERT(relExpression.getExtendDirections().size() == common::NUM_REL_DIRECTIONS);
        return ExtendDirection::BOTH;
    }
    if (relExpression.getSrcNodeName() == boundNode.getUniqueName()) {
        return ExtendDirection::FWD;
    } else {
        return ExtendDirection::BWD;
    }
}

static bool isExtensionAttachedRel(const main::ClientContext* context, const RelExpression& rel) {
    auto* dbManager = main::DatabaseManager::Get(*context);
    for (auto* entry : rel.getEntries()) {
        auto dbName = rel.getDbName(entry);
        if (!dbName.empty()) {
            auto* attachedDB = dbManager->getAttachedDatabase(dbName);
            if (attachedDB != nullptr && attachedDB->getDBType() != ATTACHED_LBUG_DB_TYPE &&
                attachedDB->ownsCatalog()) {
                return true;
            }
        }
    }
    return false;
}

void Planner::planRelScan(uint32_t relPos, const QueryGraphPlanningInfo& info) {
    const auto rel = context.queryGraph->getQueryRel(relPos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryRel(relPos);
    const auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());

    const auto srcNode = rel->getSrcNode();
    const auto dstNode = rel->getDstNode();
    const auto srcCorrelated = info.containsCorrExpr(*srcNode->getInternalID());
    const auto dstCorrelated = info.containsCorrExpr(*dstNode->getInternalID());

    // In correlated planning, prefer anchoring rel scan on the correlated endpoint if
    // exactly one endpoint is correlated. This keeps the planner/binder contract (semantic
    // correlation info) while avoiding syntax-driven special handling.
    if (info.subqueryType != SubqueryPlanningType::NONE) {
        if (srcCorrelated != dstCorrelated) {
            auto boundNode = srcCorrelated ? srcNode : dstNode;
            auto nbrNode = srcCorrelated ? dstNode : srcNode;
            auto plan = LogicalPlan();
            const auto extendDirection = getExtendDirection(*rel, *boundNode);
            appendScanNodeTable(boundNode->getInternalID(), boundNode->getTableIDs(), {}, plan,
                boundNode.get());
            // Use PackedExtend for eligible single-rel seeds so the bound node group stays unflat.
            // tryPlanPackedINLJoin depends on this when attaching a second rel as a sibling.
            if (clientContext->getClientConfig()->enablePackedPathExtend &&
                !isExtensionAttachedRel(clientContext, *rel) &&
                rel->getRelType() == QueryRelType::NON_RECURSIVE &&
                extendDirection != ExtendDirection::BOTH && predicates.empty()) {
                appendPackedExtend(boundNode, nbrNode, rel, extendDirection,
                    *boundNode == *rel->getSrcNode(), getProperties(*rel), plan);
            } else {
                appendExtend(boundNode, nbrNode, rel, extendDirection, getProperties(*rel), plan);
            }
            appendFilters(predicates, plan);
            context.addPlan(newSubgraph, std::move(plan));
            return;
        }
    }

    auto extendDirections = rel->getExtendDirections();
    // A path node predicate exempts the source node but checks every other node on the path,
    // including the destination, so a recursive search must seed from the source node for the
    // predicate roles to hold (see the guard in tryPlanINLJoin for the same reason). Only
    // emit the source-bound (FWD storage) plan when a node predicate is present. The
    // FWD-storage plan scans both storages at runtime for BOTH patterns. The BWD-storage
    // plan is only dropped when FWD storage is also available; with BWD-only storage there
    // is no source-bound alternative.
    if (rel->isRecursive() && rel->getRecursiveInfo()->nodePredicate != nullptr &&
        extendDirections.size() > 1) {
        extendDirections.erase(
            std::remove(extendDirections.begin(), extendDirections.end(), ExtendDirection::BWD),
            extendDirections.end());
    }
    for (const auto direction : extendDirections) {
        auto plan = LogicalPlan();
        auto [boundNode, nbrNode] = getBoundAndNbrNodes(*rel, direction);
        const auto extendDirection = getExtendDirection(*rel, *boundNode);
        appendScanNodeTable(boundNode->getInternalID(), boundNode->getTableIDs(), {}, plan,
            boundNode.get());
        // Use PackedExtend for eligible single-rel seeds so the bound node group stays unflat.
        // tryPlanPackedINLJoin depends on this when attaching a second rel as a sibling.
        if (clientContext->getClientConfig()->enablePackedPathExtend &&
            !isExtensionAttachedRel(clientContext, *rel) &&
            rel->getRelType() == QueryRelType::NON_RECURSIVE &&
            extendDirection != ExtendDirection::BOTH && predicates.empty()) {
            appendPackedExtend(boundNode, nbrNode, rel, extendDirection,
                *boundNode == *rel->getSrcNode(), getProperties(*rel), plan);
        } else {
            appendExtend(boundNode, nbrNode, rel, extendDirection, getProperties(*rel), plan);
        }
        appendFilters(predicates, plan);
        context.addPlan(newSubgraph, std::move(plan));
    }
}

void Planner::appendExtend(std::shared_ptr<NodeExpression> boundNode,
    std::shared_ptr<NodeExpression> nbrNode, std::shared_ptr<RelExpression> rel,
    ExtendDirection direction, const binder::expression_vector& properties, LogicalPlan& plan) {
    switch (rel->getRelType()) {
    case QueryRelType::NON_RECURSIVE: {
        auto extendFromSource = *boundNode == *rel->getSrcNode();
        appendNonRecursiveExtend(boundNode, nbrNode, rel, direction, extendFromSource, properties,
            plan);
    } break;
    case QueryRelType::VARIABLE_LENGTH_WALK:
    case QueryRelType::VARIABLE_LENGTH_TRAIL:
    case QueryRelType::VARIABLE_LENGTH_ACYCLIC:
    case QueryRelType::SHORTEST:
    case QueryRelType::ALL_SHORTEST:
    case QueryRelType::WEIGHTED_SHORTEST:
    case QueryRelType::ALL_WEIGHTED_SHORTEST: {
        appendRecursiveExtend(boundNode, nbrNode, rel, direction, plan);
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

static std::unordered_map<uint32_t, std::vector<std::shared_ptr<RelExpression>>>
populateIntersectRelCandidates(const QueryGraph& queryGraph, const SubqueryGraph& subgraph) {
    std::unordered_map<uint32_t, std::vector<std::shared_ptr<RelExpression>>>
        intersectNodePosToRelsMap;
    // Includes nodes bound only by the subgraph's rels, as getRelNbrPositions does.
    const auto connectedNodes = subgraph.getNodesSelectorWithRelEndpoints();
    for (auto relPos : subgraph.getRelNbrPositions()) {
        auto rel = queryGraph.getQueryRel(relPos);
        if (!queryGraph.containsQueryNode(rel->getSrcNodeName()) ||
            !queryGraph.containsQueryNode(rel->getDstNodeName())) {
            continue;
        }
        auto srcNodePos = queryGraph.getQueryNodeIdx(rel->getSrcNodeName());
        auto dstNodePos = queryGraph.getQueryNodeIdx(rel->getDstNodeName());
        auto isSrcConnected = connectedNodes[srcNodePos];
        auto isDstConnected = connectedNodes[dstNodePos];
        // Closing rel should be handled with inner join.
        if (isSrcConnected && isDstConnected) {
            continue;
        }
        auto intersectNodePos = isSrcConnected ? dstNodePos : srcNodePos;
        if (!intersectNodePosToRelsMap.contains(intersectNodePos)) {
            intersectNodePosToRelsMap.insert(
                {intersectNodePos, std::vector<std::shared_ptr<RelExpression>>{}});
        }
        intersectNodePosToRelsMap.at(intersectNodePos).push_back(rel);
    }
    return intersectNodePosToRelsMap;
}

void Planner::planWCOJoin(uint32_t leftLevel, uint32_t rightLevel) {
    DASSERT(leftLevel <= rightLevel);
    auto queryGraph = context.getQueryGraph();
    for (auto& rightSubgraph : context.subPlansTable->getSubqueryGraphs(rightLevel)) {
        auto candidates = populateIntersectRelCandidates(*queryGraph, rightSubgraph);
        for (auto& [intersectNodePos, rels] : candidates) {
            if (rels.size() == leftLevel) {
                auto intersectNode = queryGraph->getQueryNode(intersectNodePos);
                planWCOJoin(rightSubgraph, rels, intersectNode);
            }
        }
    }
}

// Check whether given node ID has sequential guarantee on the plan.
// A node is sequential if it is either the node scanned at the plan's root, or a neighbor
// node bound by an extend: each tuple produced by an extend carries exactly one value for
// the newly bound neighbor, so index (CSR) seeks on it are valid and we can continue
// extending (index nested loop join) from it. This allows linear multi-hop patterns to be
// planned as extend chains rooted at a selective node scan (e.g. a primary key or index
// scan), instead of falling back to hash joins after the first hop.
static bool isNodeSequentialOnPlan(const LogicalPlan& plan, const NodeExpression& node) {
    const auto targetID = node.getInternalID()->getUniqueName();
    auto* op = plan.getLastOperator().get();
    // Whether the target node is bound by an extend in the chain below the root scan. Such
    // nodes are only safe to keep extending (index nested loop join) when the chain is
    // selective. Chains without any selective predicate grow multiplicatively with each
    // hop (full scan -> all its neighbors -> all their neighbors, ...) and get materialized
    // as hash join build sides, which can exhaust the buffer pool on cyclic queries (e.g.
    // LSQB q3). We detect selectivity by the presence of a filter inside the chain (below
    // at least one extend). Filters on top of the outermost extend do not count: the
    // blowup happens below them.
    bool boundByExtend = false;
    bool sawExtend = false;
    bool filterInsideChain = false;
    while (op != nullptr) {
        switch (op->getOperatorType()) {
        case LogicalOperatorType::EXTEND:
        case LogicalOperatorType::PACKED_EXTEND: {
            const auto& extend = op->constCast<LogicalExtend>();
            if (extend.getNbrNode()->getInternalID()->getUniqueName() == targetID) {
                boundByExtend = true;
            }
            sawExtend = true;
            op = op->getChild(0).get();
        } break;
        case LogicalOperatorType::FLATTEN:
        case LogicalOperatorType::FILTER:
        case LogicalOperatorType::PROJECTION: { // operators we directly search through
            if (op->getOperatorType() == LogicalOperatorType::FILTER && sawExtend) {
                filterInsideChain = true;
            }
            op = op->getChild(0).get();
        } break;
        case LogicalOperatorType::SCAN_NODE_TABLE: {
            const auto& scan = op->constCast<LogicalScanNodeTable>();
            if (boundByExtend) {
                return filterInsideChain;
            }
            return scan.getNodeID()->getUniqueName() == targetID;
        }
        default:
            return false;
        }
    }
    return false;
}

// Joining a bare node scan (no properties, no filters) only re-checks that the node exists.
// RemoveUnnecessaryJoinOptimizer drops such a join when the kept key cannot be NULL, which holds
// for a node bound inside one query graph.
static bool hasOnlyBareScanPlans(const JoinOrderEnumeratorContext& context, uint32_t nodePos) {
    auto nodeSubgraph = context.getEmptySubqueryGraph();
    nodeSubgraph.addQueryNode(nodePos);
    if (!context.containPlans(nodeSubgraph)) {
        return false;
    }
    for (auto& plan : context.getPlans(nodeSubgraph)) {
        auto* op = plan.getLastOperator().get();
        if (op->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
            return false;
        }
        auto& scan = op->constCast<LogicalScanNodeTable>();
        if (scan.getScanType() != LogicalScanNodeTableType::SCAN || !scan.getProperties().empty() ||
            !scan.getTableDBMap().empty()) {
            return false;
        }
    }
    return true;
}

// As a heuristic for wcoj, we always pick rel scan that starts from the bound node.
static LogicalPlan getWCOJBuildPlanForRel(const std::vector<LogicalPlan>& candidatePlans,
    const NodeExpression& boundNode) {
    for (auto& candidatePlan : candidatePlans) {
        if (isNodeSequentialOnPlan(candidatePlan, boundNode)) {
            return candidatePlan.copy();
        }
    }
    return LogicalPlan();
}

void Planner::planWCOJoin(const SubqueryGraph& subgraph,
    const std::vector<std::shared_ptr<RelExpression>>& rels,
    const std::shared_ptr<NodeExpression>& intersectNode) {
    auto newSubgraph = subgraph;
    std::vector<SubqueryGraph> prevSubgraphs;
    prevSubgraphs.push_back(subgraph);
    expression_vector boundNodeIDs;
    std::vector<LogicalPlan> relPlans;
    const auto inCorrelatedSubquery =
        currentQueryGraphPlanningInfo != nullptr &&
        currentQueryGraphPlanningInfo->subqueryType == SubqueryPlanningType::CORRELATED;
    for (auto& rel : rels) {
        auto boundNode = rel->getSrcNodeName() == intersectNode->getUniqueName() ?
                             rel->getDstNode() :
                             rel->getSrcNode();

        // stop if the rel pattern's supported rel directions don't contain the current direction
        const auto extendDirection = getExtendDirection(*rel, *boundNode);
        if (extendDirection != ExtendDirection::BOTH &&
            !containsValue(rel->getExtendDirections(), extendDirection)) {
            return;
        }

        boundNodeIDs.push_back(boundNode->getInternalID());
        auto relPos = context.getQueryGraph()->getQueryRelIdx(rel->getUniqueName());
        auto prevSubgraph = context.getEmptySubqueryGraph();
        prevSubgraph.addQueryRel(relPos);
        prevSubgraphs.push_back(subgraph);
        newSubgraph.addQueryRel(relPos);
        // fetch build plans for rel
        auto relSubgraph = context.getEmptySubqueryGraph();
        relSubgraph.addQueryRel(relPos);
        DASSERT(context.subPlansTable->containSubgraphPlans(relSubgraph));
        auto& relPlanCandidates = context.subPlansTable->getSubgraphPlans(relSubgraph);
        auto relPlan = getWCOJBuildPlanForRel(relPlanCandidates, *boundNode);
        if (relPlan.isEmpty()) { // Cannot find a suitable rel plan.
            return;
        }
        // The build side scans the bound node's table, so a bare node is matched here instead of
        // being charged for a join the optimizer would remove. Outside correlated subqueries the
        // probe can start from that scan and be masked by the build keys, which costing misses.
        const auto boundNodePos =
            context.getQueryGraph()->getQueryNodeIdx(boundNode->getUniqueName());
        if (inCorrelatedSubquery && !newSubgraph.queryNodesSelector[boundNodePos] &&
            hasOnlyBareScanPlans(context, boundNodePos)) {
            newSubgraph.addQueryNode(boundNodePos);
        }
        relPlans.push_back(std::move(relPlan));
    }
    auto predicates =
        getNewlyMatchedExprs(prevSubgraphs, newSubgraph, context.getWhereExpressions());
    for (auto& leftPlan : context.getPlans(subgraph)) {
        // Disable WCOJ if intersect node is in the scope of probe plan. This happens in the case
        // like, MATCH (a)-[e1]->(b), (b)-[e2]->(a), (a)-[e3]->(b).
        // When we perform edge-at-a-time enumeration, at some point we will in the state of e1 as
        // probe side and e2, e3 as build side and we attempt to apply WCOJ. However, the right
        // approach is to build e1, e2, e3 and intersect on a common node (either a or b).
        // I tend to disable WCOJ for this case for now. The proper fix should be move to
        // node-at-a-time enumeration and re-enable WCOJ.
        // TODO(Xiyang): Fixme according to the description above.
        if (leftPlan.getSchema()->isExpressionInScope(*intersectNode->getInternalID())) {
            continue;
        }
        // Each bound node is selected or bound by one of the subgraph's rels, so the probe has it.
        for (auto& boundNodeID : boundNodeIDs) {
            DASSERT(leftPlan.getSchema()->isExpressionInScope(*boundNodeID));
        }
        auto leftPlanCopy = leftPlan.copy();
        std::vector<LogicalPlan> rightPlansCopy;
        rightPlansCopy.reserve(relPlans.size());
        for (auto& relPlan : relPlans) {
            rightPlansCopy.push_back(relPlan.copy());
        }
        appendIntersect(intersectNode->getInternalID(), boundNodeIDs, leftPlanCopy, rightPlansCopy);
        for (auto& predicate : predicates) {
            appendFilter(predicate, leftPlanCopy);
        }
        context.subPlansTable->addPlan(newSubgraph, std::move(leftPlanCopy));
    }
}

// E.g. Query graph (a)-[e1]->(b), (b)-[e2]->(a) and join between (a)-[e1] and [e2]
// Since (b) is not in the scope of any join subgraph, join node is analyzed as (a) only, However,
// [e1] and [e2] are also connected at (b) implicitly. So actual join nodes should be (a) and (b).
// We prune such join.
// Note that this does not mean we may lose good plan. An equivalent join can be found between [e2]
// and (a)-[e1]->(b).
static bool needPruneImplicitJoins(const SubqueryGraph& leftSubgraph,
    const SubqueryGraph& rightSubgraph, uint32_t numJoinNodes) {
    auto leftNodePositions = leftSubgraph.getNodePositionsIgnoringNodeSelector();
    auto rightNodePositions = rightSubgraph.getNodePositionsIgnoringNodeSelector();
    auto intersectionSize = 0u;
    for (auto& pos : leftNodePositions) {
        if (rightNodePositions.contains(pos)) {
            intersectionSize++;
        }
    }
    return intersectionSize != numJoinNodes;
}

void Planner::planInnerJoin(uint32_t leftLevel, uint32_t rightLevel) {
    DASSERT(leftLevel <= rightLevel);
    for (auto& rightSubgraph : context.subPlansTable->getSubqueryGraphs(rightLevel)) {
        for (auto& nbrSubgraph : rightSubgraph.getNbrSubgraphs(leftLevel)) {
            // E.g. MATCH (a)->(b) MATCH (b)->(c)
            // Since we merge query graph for multipart query, during enumeration for the second
            // match, the query graph is (a)->(b)->(c). However, we omit plans corresponding to the
            // first match (i.e. (a)->(b)).
            if (!context.containPlans(nbrSubgraph)) {
                continue;
            }
            auto joinNodePositions = rightSubgraph.getConnectedNodePos(nbrSubgraph);
            auto joinNodes = context.queryGraph->getQueryNodes(joinNodePositions);
            if (needPruneImplicitJoins(nbrSubgraph, rightSubgraph, joinNodes.size())) {
                continue;
            }
            // If index nested loop (INL) join is possible, we prune hash join plans
            if (tryPlanPackedINLJoin(rightSubgraph, nbrSubgraph, joinNodes)) {
                continue;
            }
            if (tryPlanINLJoin(rightSubgraph, nbrSubgraph, joinNodes)) {
                continue;
            }
            planInnerHashJoin(rightSubgraph, nbrSubgraph, joinNodes, leftLevel != rightLevel);
        }
    }
}

bool Planner::tryPlanPackedINLJoin(const SubqueryGraph& subgraph,
    const SubqueryGraph& otherSubgraph,
    const std::vector<std::shared_ptr<NodeExpression>>& joinNodes) {
    if (!clientContext->getClientConfig()->enablePackedPathExtend) {
        return false;
    }
    if (joinNodes.size() != 1) {
        return false;
    }
    if (!subgraph.isSingleRel() && !otherSubgraph.isSingleRel()) {
        return false;
    }
    if (subgraph.isSingleRel() && !otherSubgraph.isSingleRel()) {
        // Always put single rel subgraph to right.
        return tryPlanPackedINLJoin(otherSubgraph, subgraph, joinNodes);
    }
    auto relPos = UINT32_MAX;
    for (auto i = 0u; i < context.queryGraph->getNumQueryRels(); ++i) {
        if (otherSubgraph.queryRelsSelector[i]) {
            relPos = i;
        }
    }
    DASSERT(relPos != UINT32_MAX);
    auto rel = context.queryGraph->getQueryRel(relPos);
    if (rel->getRelType() != QueryRelType::NON_RECURSIVE ||
        isExtensionAttachedRel(clientContext, *rel)) {
        return false;
    }
    const auto& boundNode = joinNodes[0];
    auto nbrNode =
        boundNode->getUniqueName() == rel->getSrcNodeName() ? rel->getDstNode() : rel->getSrcNode();
    const auto nbrNodePos = context.queryGraph->getQueryNodeIdx(nbrNode->getUniqueName());
    if (subgraph.queryNodesSelector[nbrNodePos]) {
        return false;
    }
    auto extendDirection = getExtendDirection(*rel, *boundNode);
    if (extendDirection == ExtendDirection::BOTH ||
        !containsValue(rel->getExtendDirections(), extendDirection)) {
        return false;
    }
    auto newSubgraph = subgraph;
    newSubgraph.addQueryRel(relPos);
    auto predicates = getNewlyMatchedExprs(subgraph, newSubgraph, context.getWhereExpressions());
    if (!predicates.empty()) {
        return false;
    }
    bool hasAppliedINLJoin = false;
    for (auto& prevPlan : context.getPlans(subgraph)) {
        if (!isNodeSequentialOnPlan(prevPlan, *boundNode)) {
            continue;
        }
        auto boundGroupPos = prevPlan.getSchema()->getGroupPos(*boundNode->getInternalID());
        if (!prevPlan.getSchema()->canAttachSibling(boundGroupPos)) {
            continue;
        }
        auto plan = prevPlan.copy();
        appendPackedExtend(boundNode, nbrNode, rel, extendDirection,
            *boundNode == *rel->getSrcNode(), getProperties(*rel), plan);
        context.addPlan(newSubgraph, std::move(plan));
        hasAppliedINLJoin = true;
    }
    return hasAppliedINLJoin;
}

bool Planner::tryPlanINLJoin(const SubqueryGraph& subgraph, const SubqueryGraph& otherSubgraph,
    const std::vector<std::shared_ptr<NodeExpression>>& joinNodes) {
    if (joinNodes.size() > 1) {
        return false;
    }
    if (!subgraph.isSingleRel() && !otherSubgraph.isSingleRel()) {
        return false;
    }
    if (subgraph.isSingleRel() && !otherSubgraph.isSingleRel()) {
        // Always put single rel subgraph to right.
        return tryPlanINLJoin(otherSubgraph, subgraph, joinNodes);
    }
    auto relPos = UINT32_MAX;
    for (auto i = 0u; i < context.queryGraph->getNumQueryRels(); ++i) {
        if (otherSubgraph.queryRelsSelector[i]) {
            relPos = i;
        }
    }
    DASSERT(relPos != UINT32_MAX);
    auto rel = context.queryGraph->getQueryRel(relPos);
    const auto& boundNode = joinNodes[0];
    auto nbrNode =
        boundNode->getUniqueName() == rel->getSrcNodeName() ? rel->getDstNode() : rel->getSrcNode();
    auto extendDirection = getExtendDirection(*rel, *boundNode);
    // A path node predicate exempts the source node but checks every other node on the path,
    // including the destination, so a recursive search must seed from the source node for the
    // predicate roles to hold. Seeding from the destination instead inverts the roles: the
    // destination would be exempt and the source checked. The source- and destination-bound
    // legs otherwise tie in cost, and the tie is broken by plan-insertion order, which follows
    // unordered-map iteration and therefore differs across standard libraries (MSVC seeded
    // from the destination on Windows while libstdc++/libc++ seed from the source), flipping
    // single-pair SHORTEST results for direction-sensitive predicates. Refuse the
    // destination-bound leg when a node predicate is present; the caller falls back to the
    // hash-join path, which seeds from the source. When only the destination is bound there
    // is no source-bound alternative, and the fallback seeds from the destination the same
    // way, so nothing is lost.
    if (rel->isRecursive() && rel->getRecursiveInfo()->nodePredicate != nullptr &&
        *boundNode != *rel->getSrcNode()) {
        return false;
    }
    if (currentQueryGraphPlanningInfo != nullptr &&
        currentQueryGraphPlanningInfo->subqueryType != SubqueryPlanningType::NONE) {
        const auto srcCorrelated =
            currentQueryGraphPlanningInfo->containsCorrExpr(*rel->getSrcNode()->getInternalID());
        const auto dstCorrelated =
            currentQueryGraphPlanningInfo->containsCorrExpr(*rel->getDstNode()->getInternalID());
        if (srcCorrelated != dstCorrelated) {
            const auto expectedBoundNode = srcCorrelated ? rel->getSrcNode() : rel->getDstNode();
            if (*boundNode != *expectedBoundNode) {
                return false;
            }
        }
    }
    if (extendDirection != common::ExtendDirection::BOTH &&
        !common::containsValue(rel->getExtendDirections(), extendDirection)) {
        return false;
    }
    auto newSubgraph = subgraph;
    newSubgraph.addQueryRel(relPos);
    auto predicates = getNewlyMatchedExprs(subgraph, newSubgraph, context.getWhereExpressions());
    bool hasAppliedINLJoin = false;
    for (auto& prevPlan : context.getPlans(subgraph)) {
        if (isNodeSequentialOnPlan(prevPlan, *boundNode)) {
            auto plan = prevPlan.copy();
            appendExtend(boundNode, nbrNode, rel, extendDirection, getProperties(*rel), plan);
            appendFilters(predicates, plan);
            context.addPlan(newSubgraph, std::move(plan));
            hasAppliedINLJoin = true;
        }
    }
    return hasAppliedINLJoin;
}

// A bare single-node scan of the join node (a leaf SCAN with no filters, i.e. a pure
// payload fetch) qualifies as the inner side of a lookup join. Filtered scans stay on the
// hash path: their predicates are cheaper to apply before/within the join build.
static const LogicalScanNodeTable* getBareSingleNodeScan(const SubqueryGraph& subgraph,
    const LogicalPlan& plan, const NodeExpression& joinNode) {
    if (subgraph.getNumQueryRels() != 0 || subgraph.queryNodesSelector.count() != 1) {
        return nullptr;
    }
    auto* op = plan.getLastOperator().get();
    if (op == nullptr || op->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return nullptr;
    }
    auto& scan = op->constCast<LogicalScanNodeTable>();
    if (scan.getScanType() != LogicalScanNodeTableType::SCAN) {
        return nullptr;
    }
    if (!scan.getTableDBMap().empty()) {
        return nullptr;
    }
    if (scan.getNodeID()->getUniqueName() != joinNode.getInternalID()->getUniqueName()) {
        return nullptr;
    }
    if (scan.getTableIDs().size() != 1) {
        return nullptr;
    }
    return &scan;
}

// Credibility + bounded-fan-out analysis of a lookup-join outer plan.
//
// A lookup join replaces a full scan + hash join with per-tuple probes, so it must only
// fire when the outer side is provably small. The outer cardinality estimate alone is not
// sufficient: it compounds mean fan-outs and NDV guesses that can be off by orders of
// magnitude on skewed multi-hop patterns (observed: 112K-1.5M actual probes behind a
// <=1024 estimate on LDBC IC4/IC5-style shapes).
//
// (b2) Only operators with well-modeled cardinalities may appear in the outer plan:
// scans (exact counts / PK lookups / HLL-NDV equality / min-max ranges), row-preserving
// or row-reducing ops, and inner joins/cross products/unions of trusted children.
// Anything that guesses row counts wholesale (recursion, grouping/aggregation,
// mark/outer joins, unwinds, intersects, misc optimizer/executor ops) disqualifies the
// outer: fail closed. Extend chains are additionally capped at depth 2, since fan-out
// estimation error compounds multiplicatively per hop while the estimate itself has no
// skew model.
// (b3) Each non-recursive extend multiplies the estimate's uncertainty by the observed
// worst/mean fan-out ratio (ANALYZE CSR degree stats). The lookup fires only if the
// uncertainty-discounted estimate still fits comfortably inside the eliminated scan:
// numProbes * uncertainty < innerCard, where numProbes counts flat outer rows and so already
// includes the mean fan-out. Missing degree stats fail closed.
struct LookupOuterAnalysis {
    bool trusted = true;
    double uncertainty = 1.0;
    uint32_t maxExtendDepth = 0;
};

static double getExtendFanoutUncertainty(const binder::RelExpression& rel,
    common::ExtendDirection direction, const CardinalityEstimator& estimator, bool& ok) {
    ok = false;
    const auto dirs = direction == common::ExtendDirection::BOTH ?
                          std::vector<common::RelDataDirection>{common::RelDataDirection::FWD,
                              common::RelDataDirection::BWD} :
                          std::vector<common::RelDataDirection>{
                              common::ExtendDirectionUtil::getRelDataDirection(direction)};
    // Fail closed on unknown fan-out: without ANALYZE CSR degree stats there is no
    // bound on how many rows one outer row can fan out to. (A ONE-multiplicity rel
    // records maxDegree 1, so functional edges contribute a factor of exactly 1.)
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

static void analyzeLookupOuterPlan(const LogicalOperator* op, const CardinalityEstimator& estimator,
    uint32_t extendDepth, LookupOuterAnalysis& analysis) {
    if (!analysis.trusted) {
        return;
    }
    using T = LogicalOperatorType;
    const auto type = op->getOperatorType();
    switch (type) {
    case T::EXTEND:
    case T::PACKED_EXTEND: {
        analysis.maxExtendDepth = std::max(analysis.maxExtendDepth, extendDepth + 1);
        const auto& extend = op->constCast<BaseLogicalExtend>();
        bool ok = false;
        const auto factor =
            getExtendFanoutUncertainty(*extend.getRel(), extend.getDirection(), estimator, ok);
        if (!ok) {
            analysis.trusted = false;
            return;
        }
        analysis.uncertainty *= factor;
        extendDepth += 1;
        break;
    }
    case T::HASH_JOIN: {
        if (op->constCast<LogicalHashJoin>().getJoinType() != common::JoinType::INNER) {
            analysis.trusted = false;
            return;
        }
        break;
    }
    case T::UNION_ALL: {
        // Additive branches: the worst branch uncertainty dominates.
        auto worst = 1.0;
        for (auto i = 0u; i < op->getNumChildren(); ++i) {
            LookupOuterAnalysis branch{true, 1.0, extendDepth};
            analyzeLookupOuterPlan(op->getChild(i).get(), estimator, extendDepth, branch);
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
    // NOTE: rel scans have no logical operator of their own; rel traversal always
    // appears as EXTEND / PACKED_EXTEND, which is handled above.
    // A nested lookup preserves row count up to inner-join drops, so reusing its
    // cardinality as an upper bound is conservative (it can only make us fire less).
    case T::FILTER: {
        // Selectivity estimates on large inputs can undercount actual rows by an order of
        // magnitude (e.g. fixed fallback selectivities on range/multi-label filters). Discount
        // the outer cardinality by the filter's estimated reduction (capped at 10x per filter)
        // so we do not choose a contended point-lookup join when a small hash join is safer.
        const auto childCard = op->getChild(0)->getCardinality();
        const auto opCard = std::max<cardinality_t>(op->getCardinality(), 1);
        if (childCard > common::DEFAULT_VECTOR_CAPACITY && childCard > opCard) {
            analysis.uncertainty *= std::min<double>(10.0,
                static_cast<double>(childCard) / static_cast<double>(opCard));
        }
        break;
    }
    case T::QUERY_PRIMARY_KEY_LOOKUP:
    case T::SCAN_NODE_TABLE:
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
        analyzeLookupOuterPlan(op->getChild(i).get(), estimator, extendDepth, analysis);
    }
}

static bool hasCorrelatedNodeScan(const LogicalOperator& op, const QueryGraphPlanningInfo& info) {
    if (op.getOperatorType() == LogicalOperatorType::SCAN_NODE_TABLE) {
        const auto& scan = op.constCast<LogicalScanNodeTable>();
        if (scan.getScanType() == LogicalScanNodeTableType::SCAN &&
            info.containsCorrExpr(*scan.getNodeID())) {
            return true;
        }
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (hasCorrelatedNodeScan(*op.getChild(i), info)) {
            return true;
        }
    }
    return false;
}

bool Planner::tryPlanLookupJoin(const SubqueryGraph& innerSubgraph, const LogicalPlan& innerPlan,
    const LogicalPlan& outerPlan, const std::shared_ptr<NodeExpression>& joinNode,
    const expression_vector& predicates, const SubqueryGraph& newSubgraph, uint64_t maxCost) {
    if (!clientContext->getClientConfig()->enablePlanOptimizer) {
        return false;
    }
    auto* scan = getBareSingleNodeScan(innerSubgraph, innerPlan, *joinNode);
    if (scan == nullptr) {
        return false;
    }
    if (joinNode->getTableIDs().size() != 1) {
        return false;
    }
    auto tableID = scan->getTableIDs()[0];
    if (tableID != joinNode->getTableIDs()[0]) {
        return false;
    }
    // Per-tuple probes only pay off for small outer cardinalities (INLJ precedent). This
    // pre-filter on the factorized estimate runs before touching storage, so virtual/partition
    // table IDs without a storage entry never throw here; the cap on flat rows below decides.
    const auto outerCard = outerPlan.getCardinality();
    if (outerCard > PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY) {
        return false;
    }
    if (!hasUsablePrimaryKeyIndex(*joinNode)) {
        return false;
    }
    auto key = joinNode->getInternalID();
    if (!outerPlan.getSchema()->evaluable(*key)) {
        return false;
    }
    auto plan = outerPlan.copy();
    appendFlattens(plan.getSchema()->getGroupsPosInScope(), plan);
    // The lookup probes once per flat outer row. An extend leaves its neighbours in an unflat
    // group, so the factorized estimate checked above can be far below the number of probes.
    const auto numProbes = plan.getCardinality();
    if (numProbes > PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_CARDINALITY) {
        return false;
    }
    // planBaseTableScans estimates a correlated node's scan at the outer side's rows, expecting
    // the join with the outer side to mask it. tryProbeToBuildHJSIP skips that mask when the
    // outer side is estimated at least as large as this one (unless a LIMIT is pushed into it).
    // With no more probes than outer rows the scan then reads the whole table, and every row is
    // probed. Other reasons the mask can be missing are not covered here.
    const auto* info = currentQueryGraphPlanningInfo;
    if (info != nullptr && info->subqueryType == SubqueryPlanningType::UNNEST_CORRELATED &&
        numProbes <= info->corrExprsCard && hasCorrelatedNodeScan(*plan.getLastOperator(), *info)) {
        return false;
    }
    const auto outputGroupPos = plan.getSchema()->getGroupPos(*key);
    auto properties = getProperties(*joinNode);
    properties.erase(std::remove_if(properties.begin(), properties.end(),
                         [&](const std::shared_ptr<Expression>& expression) {
                             if (expression->constCast<PropertyExpression>().isInternalID()) {
                                 return true;
                             }
                             // Skip properties already bound by the outer plan: the lookup
                             // only needs to fetch the missing payload columns.
                             return plan.getSchema()->isExpressionInScope(*expression);
                         }),
        properties.end());
    // The lookup exists to fetch payload. With no unfetched properties it adds an
    // operator for zero benefit while hiding the equi-join from rewrites that match
    // on HASH_JOIN (e.g. COUNT_REL_TABLE over COUNT(*)), so stay on the hash path.
    if (properties.empty()) {
        return false;
    }
    // All fetched properties must exist in the inner table; otherwise fall back to
    // the hash join (the mapper would assert on a missing column).
    {
        if (joinNode->getNumEntries() != 1 || !joinNode->getDbName(joinNode->getEntry(0)).empty()) {
            return false;
        }
        auto* catalog = catalog::Catalog::Get(*clientContext);
        auto* tx = transaction::Transaction::Get(*clientContext);
        auto* tableEntry = catalog->getTableCatalogEntry(tx, tableID);
        for (auto& expression : properties) {
            auto& prop = expression->constCast<PropertyExpression>();
            const auto& propName = prop.getPropertyName();
            if (!tableEntry->containsProperty(propName) && !tableEntry->containsProperty("data")) {
                return false;
            }
        }
    }
    // (b2/b3) credibility + bounded fan-out: the outer estimate must come from
    // well-modeled operators, and probing must still win after discounting it by the
    // observed worst/mean fan-out of every extend in the outer plan. Failing either
    // means the outer side is not provably small -- fall back to the hash join.
    {
        LookupOuterAnalysis analysis;
        analyzeLookupOuterPlan(plan.getLastOperator().get(), cardinalityEstimator, 0, analysis);
        if (!analysis.trusted ||
            analysis.maxExtendDepth > PlannerKnobs::LOOKUP_JOIN_MAX_OUTER_EXTEND_DEPTH) {
            return false;
        }
        const auto discountedOuter = static_cast<double>(numProbes) * analysis.uncertainty;
        if (!(discountedOuter < static_cast<double>(innerPlan.getCardinality()))) {
            return false;
        }
    }
    const auto lookupCost = CostModel::computeLookupJoinCost(outerPlan, numProbes);
    if (lookupCost >= maxCost) {
        return false;
    }
    auto lookup = std::make_shared<LogicalQueryPrimaryKeyLookup>(tableID, joinNode->getInternalID(),
        properties, key, outputGroupPos, plan.getLastOperator());
    lookup->computeFactorizedSchema();
    lookup->setCardinality(numProbes);
    plan.setLastOperator(std::move(lookup));
    appendFilters(predicates, plan);
    plan.setCost(lookupCost);
    context.addPlan(newSubgraph, std::move(plan));
    return true;
}

void Planner::planInnerHashJoin(const SubqueryGraph& subgraph, const SubqueryGraph& otherSubgraph,
    const std::vector<std::shared_ptr<NodeExpression>>& joinNodes, bool flipPlan) {
    auto newSubgraph = subgraph;
    newSubgraph.addSubqueryGraph(otherSubgraph);
    auto maxCost = context.subPlansTable->getMaxCost(newSubgraph);
    expression_vector joinNodeIDs;
    for (auto& joinNode : joinNodes) {
        joinNodeIDs.push_back(joinNode->getInternalID());
    }
    auto predicates =
        getNewlyMatchedExprs(subgraph, otherSubgraph, newSubgraph, context.getWhereExpressions());
    for (auto& leftPlan : context.getPlans(subgraph)) {
        for (auto& rightPlan : context.getPlans(otherSubgraph)) {
            // Lookup join competes with hash join: when one side is a bare single-node
            // scan of the join node and the other side is small (e.g. Q1's Person
            // payload fetch), add the per-tuple PK lookup plan alongside the hash
            // candidates below. Each candidate is maxCost-gated and the cheapest plan
            // wins, so hash alternatives are never pruned.
            if (joinNodes.size() == 1) {
                tryPlanLookupJoin(subgraph, leftPlan, rightPlan, joinNodes[0], predicates,
                    newSubgraph, maxCost);
                tryPlanLookupJoin(otherSubgraph, rightPlan, leftPlan, joinNodes[0], predicates,
                    newSubgraph, maxCost);
            }
            const auto leftProbeCardinality = cardinalityEstimator.estimateHashJoin(joinNodeIDs,
                leftPlan.getLastOperatorRef(), rightPlan.getLastOperatorRef());
            if (CostModel::computeHashJoinCost(joinNodeIDs, leftPlan, rightPlan,
                    leftProbeCardinality) < maxCost) {
                auto leftPlanProbeCopy = leftPlan.copy();
                auto rightPlanBuildCopy = rightPlan.copy();
                appendHashJoin(joinNodeIDs, JoinType::INNER, leftPlanProbeCopy, rightPlanBuildCopy,
                    leftPlanProbeCopy);
                appendFilters(predicates, leftPlanProbeCopy);
                context.addPlan(newSubgraph, std::move(leftPlanProbeCopy));
            }
            // flip build and probe side to get another HashJoin plan
            const auto rightProbeCardinality = cardinalityEstimator.estimateHashJoin(joinNodeIDs,
                rightPlan.getLastOperatorRef(), leftPlan.getLastOperatorRef());
            if (flipPlan && CostModel::computeHashJoinCost(joinNodeIDs, rightPlan, leftPlan,
                                rightProbeCardinality) < maxCost) {
                auto leftPlanBuildCopy = leftPlan.copy();
                auto rightPlanProbeCopy = rightPlan.copy();
                appendHashJoin(joinNodeIDs, JoinType::INNER, rightPlanProbeCopy, leftPlanBuildCopy,
                    rightPlanProbeCopy);
                appendFilters(predicates, rightPlanProbeCopy);
                context.addPlan(newSubgraph, std::move(rightPlanProbeCopy));
            }
        }
    }
}

static bool isExpressionNewlyMatched(const std::vector<SubqueryGraph>& prevs,
    const SubqueryGraph& newSubgraph, const std::shared_ptr<Expression>& expression) {
    auto collector = DependentVarNameCollector();
    collector.visit(expression);
    auto variables = collector.getVarNames();
    for (auto& prev : prevs) {
        if (prev.containAllVariables(variables)) {
            return false; // matched in prev subgraph
        }
    }
    return newSubgraph.containAllVariables(variables);
}

expression_vector Planner::getNewlyMatchedExprs(const std::vector<SubqueryGraph>& prevs,
    const SubqueryGraph& new_, const expression_vector& exprs) {
    expression_vector result;
    for (auto& expr : exprs) {
        if (isExpressionNewlyMatched(prevs, new_, expr)) {
            result.push_back(expr);
        }
    }
    return result;
}

expression_vector Planner::getNewlyMatchedExprs(const SubqueryGraph& prev,
    const SubqueryGraph& new_, const expression_vector& exprs) {
    return getNewlyMatchedExprs(std::vector<SubqueryGraph>{prev}, new_, exprs);
}

expression_vector Planner::getNewlyMatchedExprs(const SubqueryGraph& leftPrev,
    const SubqueryGraph& rightPrev, const SubqueryGraph& new_, const expression_vector& exprs) {
    return getNewlyMatchedExprs(std::vector<SubqueryGraph>{leftPrev, rightPrev}, new_, exprs);
}

} // namespace planner
} // namespace lbug
