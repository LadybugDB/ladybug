#include <algorithm>
#include <cmath>
#include <optional>

#include "binder/binder.h"
#include "binder/expression/property_expression.h"
#include "binder/expression_binder.h"
#include "common/assert.h"
#include "common/constants.h"
#include "common/system_config.h"
#include "common/utils.h"
#include "main/client_context.h"
#include "optimizer/index_key_util.h"
#include "planner/operator/logical_filter.h"
#include "planner/plan_subquery_helpers.h"
#include "planner/planner.h"
#include "transaction/transaction.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

static bool needsProperties(const expression_vector& properties) {
    for (auto& property : properties) {
        if (!property->constCast<PropertyExpression>().isInternalID()) {
            return true;
        }
    }
    return false;
}

struct ClosingNode {
    // A node expression of its own over the same tables, for the extend to bind.
    std::shared_ptr<NodeExpression> copy;
    // The copy is the node already bound.
    std::shared_ptr<Expression> isSameNode;
};

static ClosingNode createClosingNode(Binder& binder, const NodeExpression& node) {
    std::unordered_map<catalog::TableCatalogEntry*, std::string> dbNames;
    for (auto* entry : node.getEntries()) {
        auto dbName = node.getDbName(entry);
        if (!dbName.empty()) {
            dbNames.emplace(entry, dbName);
        }
    }
    auto copy = binder.createQueryNode(node.getUniqueName(), node.getEntries(), dbNames, {});
    auto isSameNode = binder.getExpressionBinder()->createEqualityComparisonExpression(
        copy->getInternalID(), node.getInternalID());
    return ClosingNode{std::move(copy), std::move(isSameNode)};
}

static bool isPrimaryKeyEquality(const Expression& predicate) {
    if (predicate.expressionType != ExpressionType::EQUALS) {
        return false;
    }
    for (auto i = 0u; i < 2; ++i) {
        const auto& key = *predicate.getChild(i);
        if (key.expressionType == ExpressionType::PROPERTY &&
            key.constCast<PropertyExpression>().isPrimaryKey() &&
            optimizer::IndexKeyUtil::isConstant(predicate.getChild(1 - i))) {
            return true;
        }
    }
    return false;
}

struct StartScan {
    double numScannedRows;
    // A filter compares the primary key with a constant, which keeps at most one row.
    bool hasKeyEquality;
};

// The node table scan under a level-1 plan's filters. An extend reads rels from the offsets of a
// node table scan, as in an index nested loop join. Nodes of foreign or remotely routed tables are
// read by a scan function instead.
static std::optional<StartScan> getStartScan(const LogicalPlan& plan) {
    auto hasKeyEquality = false;
    auto* op = plan.getLastOperator().get();
    while (op->getOperatorType() == LogicalOperatorType::FILTER ||
           op->getOperatorType() == LogicalOperatorType::FLATTEN ||
           op->getOperatorType() == LogicalOperatorType::PROJECTION) {
        if (op->getOperatorType() == LogicalOperatorType::FILTER &&
            isPrimaryKeyEquality(*op->constCast<LogicalFilter>().getPredicate())) {
            hasKeyEquality = true;
        }
        op = op->getChild(0).get();
    }
    if (op->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return std::nullopt;
    }
    return StartScan{static_cast<double>(op->getCardinality()), hasKeyEquality};
}

std::optional<LogicalPlan> Planner::planFirstMatchPipeline(const QueryGraph& queryGraph,
    double& flatCost) {
    for (auto nodePos = 0u; nodePos < queryGraph.getNumQueryNodes(); ++nodePos) {
        auto subgraph = context.getEmptySubqueryGraph();
        subgraph.addQueryNode(nodePos);
        if (!context.containPlans(subgraph) ||
            !getStartScan(context.getPlans(subgraph)[0]).has_value()) {
            return std::nullopt;
        }
    }
    std::optional<LogicalPlan> best;
    for (auto nodePos = 0u; nodePos < queryGraph.getNumQueryNodes(); ++nodePos) {
        double cost = 0;
        auto plan = planFirstMatchPipelineFrom(queryGraph, nodePos, cost);
        if (plan.has_value() && (!best.has_value() || cost < flatCost)) {
            best = std::move(plan);
            flatCost = cost;
        }
    }
    return best;
}

// Scans the start node, then extends one rel at a time from a bound node: first a rel whose ends
// are both bound, else the one with the fewest neighbours per row. A rel between two bound nodes
// extends to a copy of one of them and keeps the rows where the copy is that node. The other nodes
// are bound by extends only, so they must not need properties.
//
// flatCost adds up the rows each step reads and writes, as if every group were flat, with the rows
// read from a node other than the start weighted by FIRST_MATCH_SCATTERED_READ_PENALTY. A closing
// step leaves the row count as it was before the step. Every step scales with the start's rows, so
// a filter on the start counts only when it compares the primary key for equality: estimates of
// other filters multiply per predicate and can be far too low. The pipeline's threads share the
// morsels of its start scan, which leaves threads idle when the start table is small.
std::optional<LogicalPlan> Planner::planFirstMatchPipelineFrom(const QueryGraph& queryGraph,
    uint32_t startNodePos, double& flatCost) {
    for (auto nodePos = 0u; nodePos < queryGraph.getNumQueryNodes(); ++nodePos) {
        if (nodePos != startNodePos &&
            needsProperties(getProperties(*queryGraph.getQueryNode(nodePos)))) {
            return std::nullopt;
        }
    }
    for (auto relPos = 0u; relPos < queryGraph.getNumQueryRels(); ++relPos) {
        if (queryGraph.getQueryRel(relPos)->getRelType() != QueryRelType::NON_RECURSIVE) {
            return std::nullopt;
        }
    }
    auto subgraph = context.getEmptySubqueryGraph();
    subgraph.addQueryNode(startNodePos);
    if (!context.containPlans(subgraph)) {
        return std::nullopt;
    }
    auto plan = context.getPlans(subgraph)[0].copy();
    const auto startScan = getStartScan(plan);
    if (!startScan.has_value()) {
        return std::nullopt;
    }
    auto* transaction = transaction::Transaction::Get(*clientContext);
    // One binder for the whole plan, so that two copies of the same node get different names.
    Binder binder(clientContext);
    const auto startRows = startScan->hasKeyEquality ? static_cast<double>(plan.getCardinality()) :
                                                       startScan->numScannedRows;
    auto rows = startRows;
    auto cost = rows;
    while (subgraph.queryRelsSelector.count() < queryGraph.getNumQueryRels()) {
        std::shared_ptr<RelExpression> rel;
        std::shared_ptr<NodeExpression> boundNode;
        std::shared_ptr<NodeExpression> nbrNode;
        uint32_t relPos = 0;
        uint32_t nbrNodePos = 0;
        auto direction = ExtendDirection::FWD;
        auto rate = 0.0;
        auto closes = false;
        for (auto pos = 0u; pos < queryGraph.getNumQueryRels(); ++pos) {
            if (subgraph.queryRelsSelector[pos]) {
                continue;
            }
            auto candidate = queryGraph.getQueryRel(pos);
            auto srcPos = queryGraph.getQueryNodeIdx(candidate->getSrcNodeName());
            auto dstPos = queryGraph.getQueryNodeIdx(candidate->getDstNodeName());
            const bool candidateCloses =
                subgraph.queryNodesSelector[srcPos] && subgraph.queryNodesSelector[dstPos];
            for (auto fromSrc : {true, false}) {
                if (!subgraph.queryNodesSelector[fromSrc ? srcPos : dstPos]) {
                    continue;
                }
                auto from = fromSrc ? candidate->getSrcNode() : candidate->getDstNode();
                auto candidateDirection = chainExtendDirection(*candidate, *from);
                if (candidateDirection != ExtendDirection::BOTH &&
                    !containsValue(candidate->getExtendDirections(), candidateDirection)) {
                    continue;
                }
                auto candidateRate = cardinalityEstimator.getExtensionRate(*candidate, *from,
                    candidateDirection, transaction);
                if (rel != nullptr &&
                    (closes != candidateCloses ? closes : candidateRate >= rate)) {
                    continue;
                }
                rel = candidate;
                boundNode = from;
                nbrNode = fromSrc ? candidate->getDstNode() : candidate->getSrcNode();
                relPos = pos;
                nbrNodePos = fromSrc ? dstPos : srcPos;
                direction = candidateDirection;
                rate = candidateRate;
                closes = candidateCloses;
            }
        }
        if (rel == nullptr) {
            return std::nullopt;
        }
        auto prevSubgraph = subgraph;
        subgraph.addQueryRel(relPos);
        const auto readsAtStart =
            boundNode->getUniqueName() == queryGraph.getQueryNode(startNodePos)->getUniqueName();
        cost += rows * (readsAtStart ? 1 : PlannerKnobs::FIRST_MATCH_SCATTERED_READ_PENALTY) +
                rows * rate;
        if (closes) {
            auto closing = createClosingNode(binder, *nbrNode);
            // The copy is named the way the binder names variables, so a variable can have its
            // name, such as `_0__2_b` for a variable written `_2_b`.
            const auto& copyName = closing.copy->getUniqueName();
            if (queryGraph.containsQueryNode(copyName) || queryGraph.containsQueryRel(copyName)) {
                return std::nullopt;
            }
            appendExtend(boundNode, closing.copy, rel, direction, getProperties(*rel), plan);
            appendFilter(closing.isSameNode, plan);
        } else {
            appendExtend(boundNode, nbrNode, rel, direction, getProperties(*rel), plan);
            subgraph.addQueryNode(nbrNodePos);
            rows *= rate;
        }
        appendFilters(getNewlyMatchedExprs(prevSubgraph, subgraph, context.getWhereExpressions()),
            plan);
    }
    // A query graph is connected, so adding every rel binds every node.
    DASSERT(subgraph.queryNodesSelector.count() == queryGraph.getNumQueryNodes());
    if (subgraph.queryNodesSelector.count() != queryGraph.getNumQueryNodes()) {
        return std::nullopt;
    }
    // When sub-node-group morsels are on for the transaction, ScanNodeTableSharedState cuts a
    // table with fewer node groups than threads into morsels of at least
    // CHUNKED_NODE_GROUP_CAPACITY rows. Clamped to the thread count, the count below matches the
    // scan's except for partly filled node groups. Columnar tables are never cut, which this does
    // not model.
    const auto morselRows =
        clientContext->isSubNodeGroupMorselEnabled(transaction->isWriteTransaction()) ?
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY :
            StorageConfig::NODE_GROUP_SIZE;
    const auto numThreads =
        static_cast<double>(std::max<uint64_t>(1, clientContext->getMaxNumThreadForExec()));
    const auto numMorsels = std::ceil(startRows / static_cast<double>(morselRows));
    flatCost = cost * numThreads / std::clamp(numMorsels, 1.0, numThreads);
    return plan;
}

} // namespace planner
} // namespace lbug
