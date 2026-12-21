#include "optimizer/count_rel_table_optimizer.h"

#include <optional>

#include "binder/binder.h"
#include "binder/expression/aggregate_function_expression.h"
#include "binder/expression/case_expression.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/node_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/rel_expression.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/node_table_id_pair.h"
#include "common/constants.h"
#include "common/enums/extend_direction_util.h"
#include "common/enums/join_type.h"
#include "common/enums/path_semantic.h"
#include "common/enums/storage_format.h"
#include "function/aggregate/count.h"
#include "function/aggregate/count_star.h"
#include "function/aggregate_function.h"
#include "function/arithmetic/vector_arithmetic_functions.h"
#include "function/gds/rec_joins.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/extend/logical_recursive_extend.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_path_property_probe.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/scan/logical_count_anti_edge_chain.h"
#include "planner/operator/scan/logical_count_extend_chain.h"
#include "planner/operator/scan/logical_count_rel_table.h"
#include "planner/operator/scan/logical_grouped_reachable_count.h"
#include "planner/operator/scan/logical_reachable_count.h"
#include "planner/operator/scan/logical_rel_degree_table.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "storage/storage_manager.h"
#include "storage/table/table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::planner;
using namespace lbug::binder;
using namespace lbug::catalog;

namespace lbug {
namespace optimizer {

void CountRelTableOptimizer::rewrite(LogicalPlan* plan) {
    visitOperator(plan->getLastOperator());
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::visitOperator(
    const std::shared_ptr<LogicalOperator>& op) {
    // bottom-up traversal
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        op->setChild(i, visitOperator(op->getChild(i)));
    }
    auto result = visitOperatorReplaceSwitch(op);
    result->computeFlatSchema();
    return result;
}

static LogicalOperator* skipProjections(LogicalOperator* op);
static bool containsOp(const LogicalOperator* root, const LogicalOperator* target);
static bool isNativeRelGroupEntry(const RelGroupCatalogEntry* entry);
static bool isNativeNodeEntry(const NodeTableCatalogEntry* entry);

// The count fast paths enumerate every node offset, so the scan must not filter nodes.
static bool isUnrestrictedScan(const LogicalScanNodeTable& scan) {
    if (scan.getScanType() != LogicalScanNodeTableType::SCAN) {
        return false;
    }
    for (auto& predicateSet : scan.getPropertyPredicates()) {
        if (!predicateSet.isEmpty()) {
            return false;
        }
    }
    return true;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteAntiEdgeChainCount(
    std::shared_ptr<LogicalOperator> op) {
    // Target pattern (LSQB q9 shape): COUNT(*) over an inner hash join of
    //   probe: FILTER[NOT(EXISTS{MATCH (a)-[:R]-(b)})] over
    //          HASH_JOIN[MARK keys={a,b}] of
    //            probe: FILTER[id(a)<>id(b)] over chain(a--R--n1--R--b) from scan(n1)
    //            build: anti-edge R-extend over scan(a)
    //   build: filter-free chain of extends from scan(n2=b)
    // i.e. a path n0-R-n1-R-n2-...-nN whose first two hops are R extends from the scan of the
    // middle node n1 (any FWD/BWD/BOTH direction combination), plus an anti-edge between n0
    // and n2 (same rel R), plus a filter-free suffix chain from n2. The count is computed with
    // count arithmetic T - A - S (see CountAntiEdgeChain), parameterized by the enumeration
    // directions of the two chain hops and of the anti-edge match.
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return op;
    }
    auto aggregate = op->ptrCast<LogicalAggregate>();
    if (aggregate->hasKeys() || aggregate->getDependentKeys().size() != 0 ||
        aggregate->getAggregates().size() != 1) {
        return op;
    }
    auto aggExpr = aggregate->getAggregates()[0];
    if (aggExpr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        return op;
    }
    auto aggFuncExpr = aggExpr->ptrCast<AggregateFunctionExpression>();
    if (aggFuncExpr->getFunction().name != function::CountStarFunction::name ||
        aggFuncExpr->isDistinct() || aggFuncExpr->getNumChildren() != 0) {
        return op;
    }
    auto transaction = transaction::Transaction::Get(*_context);
    if (transaction != nullptr && transaction->isWriteTransaction()) {
        return op;
    }

    // Collect the subtree. Allowed ops: projections, extends, node-ID hash joins,
    // unrestricted scans, and filters (classified below).
    std::vector<LogicalExtend*> extends;
    std::vector<LogicalHashJoin*> joins;
    std::vector<LogicalFilter*> filters;
    std::function<bool(LogicalOperator*)> collect = [&](LogicalOperator* current) -> bool {
        switch (current->getOperatorType()) {
        case LogicalOperatorType::PROJECTION:
            return collect(current->getChild(0).get());
        case LogicalOperatorType::SCAN_NODE_TABLE:
            return isUnrestrictedScan(current->constCast<LogicalScanNodeTable>());
        case LogicalOperatorType::EXTEND:
        case LogicalOperatorType::PACKED_EXTEND:
            extends.push_back(current->ptrCast<LogicalExtend>());
            return collect(current->getChild(0).get());
        case LogicalOperatorType::HASH_JOIN:
            joins.push_back(current->ptrCast<LogicalHashJoin>());
            return collect(current->getChild(0).get()) && collect(current->getChild(1).get());
        case LogicalOperatorType::FILTER:
            filters.push_back(current->ptrCast<LogicalFilter>());
            return collect(current->getChild(0).get());
        default:
            return false;
        }
    };
    if (!collect(op->getChild(0).get())) {
        return op;
    }

    // Exactly one MARK join and one top INNER join, and >= 4 extends
    // (2 triangle hops + anti-edge + >= 1 suffix hop). The join orderer may
    // alternatively plan the two triangle hops as a bushy hash join on the
    // middle node (one extra INNER join inside the MARK probe) instead of
    // stacked extends; that shape is accepted and parsed below.
    LogicalHashJoin* markJoin = nullptr;
    std::vector<LogicalHashJoin*> innerJoins;
    for (auto* join : joins) {
        if (join->getJoinType() == JoinType::MARK) {
            if (markJoin != nullptr) {
                return op;
            }
            markJoin = join;
        } else {
            innerJoins.push_back(join);
        }
    }
    if (markJoin == nullptr || innerJoins.empty() || innerJoins.size() > 2 || extends.size() < 4) {
        return op;
    }
    LogicalHashJoin* topJoin = nullptr;
    LogicalHashJoin* triangleJoin = nullptr;
    if (innerJoins.size() == 1) {
        topJoin = innerJoins[0];
    } else {
        // One INNER must be the top join (MARK in its subtree); the other, if
        // any, must be the bushy triangle join inside the MARK probe.
        for (auto* join : innerJoins) {
            if (containsOp(join, markJoin)) {
                if (topJoin != nullptr) {
                    return op;
                }
                topJoin = join;
            } else {
                if (triangleJoin != nullptr) {
                    return op;
                }
                triangleJoin = join;
            }
        }
        if (topJoin == nullptr || triangleJoin == nullptr) {
            return op;
        }
    }
    if (topJoin->getJoinType() != JoinType::INNER || topJoin->getJoinNodeIDs().size() != 1) {
        return op;
    }
    const auto topKey = topJoin->getJoinNodeIDs()[0];

    // The anti-filter must be NOT(X) where X is the mark expression of the MARK join.
    if (!markJoin->hasMark()) {
        return op;
    }
    const auto& markExpr = markJoin->getMark();
    LogicalFilter* antiFilter = nullptr;
    for (auto* filter : filters) {
        if (filter->getPredicate()->expressionType == ExpressionType::NOT &&
            *filter->getPredicate()->getChild(0) == *markExpr) {
            if (antiFilter != nullptr) {
                return op;
            }
            antiFilter = filter;
        }
    }
    if (antiFilter == nullptr) {
        return op;
    }

    // All other filters must be NOT_EQUALS between internal-ID properties.
    for (auto* filter : filters) {
        if (filter == antiFilter) {
            continue;
        }
        const auto& predicate = filter->getPredicate();
        if (predicate->expressionType != ExpressionType::NOT_EQUALS ||
            predicate->getNumChildren() != 2 ||
            predicate->getChild(0)->expressionType != ExpressionType::PROPERTY ||
            predicate->getChild(1)->expressionType != ExpressionType::PROPERTY ||
            !predicate->getChild(0)->ptrCast<PropertyExpression>()->isInternalID() ||
            !predicate->getChild(1)->ptrCast<PropertyExpression>()->isInternalID()) {
            return op;
        }
    }

    // Anti-edge endpoints come from the MARK join keys; the rel table comes from the single
    // anti-edge extend, which must be one of the MARK join's children.
    std::shared_ptr<NodeExpression> antiNodeA;
    std::shared_ptr<NodeExpression> antiNodeB;
    catalog::RelGroupCatalogEntry* antiRelEntry = nullptr;
    LogicalExtend* antiEdgeExtend = nullptr;
    common::ExtendDirection antiEdgeDir = common::ExtendDirection::BOTH;
    LogicalOperator* markProbeChild = nullptr;
    {
        const auto markKeys = markJoin->getJoinNodeIDs();
        if (markKeys.size() != 2) {
            return op;
        }
        std::vector<std::string> keyNames;
        for (auto& key : markKeys) {
            if (key->expressionType != ExpressionType::PROPERTY ||
                !key->ptrCast<PropertyExpression>()->isInternalID()) {
                return op;
            }
            keyNames.push_back(key->ptrCast<PropertyExpression>()->getVariableName());
        }
        if (keyNames[0] == keyNames[1]) {
            return op;
        }
        for (auto ci = 0u; ci < 2; ++ci) {
            auto* child = skipProjections(markJoin->getChild(ci).get());
            if (child->getOperatorType() != LogicalOperatorType::EXTEND &&
                child->getOperatorType() != LogicalOperatorType::PACKED_EXTEND) {
                continue;
            }
            auto ext = child->ptrCast<LogicalExtend>();
            auto rel = ext->getRel();
            if (rel->getNumEntries() != 1) {
                continue;
            }
            auto* relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
            if (relGroupEntry->getScanFunction().has_value() ||
                !isNativeRelGroupEntry(relGroupEntry)) {
                continue;
            }
            auto* extendChild = skipProjections((ext->getChild(0).get()));
            if (extendChild->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
                continue;
            }
            const auto boundName = ext->getBoundNode()->getUniqueName();
            const auto nbrName = ext->getNbrNode()->getUniqueName();
            const bool match = (boundName == keyNames[0] && nbrName == keyNames[1]) ||
                               (boundName == keyNames[1] && nbrName == keyNames[0]);
            if (!match) {
                continue;
            }
            antiRelEntry = relGroupEntry;
            antiEdgeExtend = ext;
            antiEdgeDir = ext->getDirection();
            markProbeChild = markJoin->getChild(1 - ci).get();
            // Resolve node expressions: the extend endpoints are the nodes named by the keys.
            auto nodeByName = [&](const std::string& name) -> std::shared_ptr<NodeExpression> {
                return boundName == name ? ext->getBoundNode() : ext->getNbrNode();
            };
            antiNodeA = nodeByName(keyNames[0]);
            antiNodeB = nodeByName(keyNames[1]);
            break;
        }
        if (antiEdgeExtend == nullptr) {
            return op;
        }
    }

    // Parse the MARK join's other child (the prefix chain): exactly 2 extends of the anti rel
    // group, both sharing the scan root node, with other endpoints {antiNodeA, antiNodeB};
    // only id(a)<>id(b) NOT_EQUALS filters allowed. The scan root is the middle node n1. The
    // hop directions (FWD/BWD/BOTH) are recorded per endpoint for the operator arithmetic.
    std::shared_ptr<NodeExpression> midNode;
    common::ExtendDirection chainN0Dir = common::ExtendDirection::BOTH;
    common::ExtendDirection chainN2Dir = common::ExtendDirection::BOTH;
    // Bushy triangle: the join orderer may hash-join two single-hop extends on the
    // middle node instead of stacking them. Semantically identical to the linear
    // chain (same two hops, same mid scan root, same id<> filter above).
    if (triangleJoin != nullptr) {
        if (!containsOp(markProbeChild, triangleJoin)) {
            return op;
        }
        if (triangleJoin->getJoinType() != JoinType::INNER ||
            triangleJoin->getJoinNodeIDs().size() != 1) {
            return op;
        }
        const auto midKey = triangleJoin->getJoinNodeIDs()[0];
        if (midKey->expressionType != ExpressionType::PROPERTY ||
            !midKey->ptrCast<PropertyExpression>()->isInternalID()) {
            return op;
        }
        const auto midName = midKey->ptrCast<PropertyExpression>()->getVariableName();
        auto* current = skipProjections(markProbeChild);
        // Only id(a)<>id(b) NOT_EQUALS filters may sit above the bushy join.
        while (current->getOperatorType() == LogicalOperatorType::FILTER) {
            const auto predicate = current->ptrCast<LogicalFilter>()->getPredicate();
            if (predicate->expressionType != ExpressionType::NOT_EQUALS ||
                predicate->getNumChildren() != 2) {
                return op;
            }
            const auto& c0 = predicate->getChild(0);
            const auto& c1 = predicate->getChild(1);
            const auto isIdProp = [&](const std::shared_ptr<Expression>& e) {
                return e->expressionType == ExpressionType::PROPERTY &&
                       e->ptrCast<PropertyExpression>()->isInternalID();
            };
            if (!isIdProp(c0) || !isIdProp(c1)) {
                return op;
            }
            const auto n0 = antiNodeA->getUniqueName();
            const auto n2 = antiNodeB->getUniqueName();
            const auto v0 = c0->ptrCast<PropertyExpression>()->getVariableName();
            const auto v1 = c1->ptrCast<PropertyExpression>()->getVariableName();
            if (!((v0 == n0 && v1 == n2) || (v0 == n2 && v1 == n0))) {
                return op;
            }
            current = skipProjections(current->getChild(0).get());
        }
        if (current != triangleJoin) {
            return op;
        }
        std::vector<LogicalExtend*> chainExtends;
        for (auto i = 0u; i < 2; ++i) {
            auto* branch = skipProjections(triangleJoin->getChild(i).get());
            if (branch->getOperatorType() != LogicalOperatorType::EXTEND &&
                branch->getOperatorType() != LogicalOperatorType::PACKED_EXTEND) {
                return op;
            }
            auto* ext = branch->ptrCast<LogicalExtend>();
            if (ext->getRel()->getNumEntries() != 1 ||
                ext->getRel()->getEntry(0)->ptrCast<RelGroupCatalogEntry>() != antiRelEntry) {
                return op;
            }
            auto* scanChild = skipProjections(ext->getChild(0).get());
            if (scanChild->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
                return op;
            }
            auto* scan = scanChild->ptrCast<LogicalScanNodeTable>();
            if (scan->getNodeID()->expressionType != ExpressionType::PROPERTY ||
                !scan->getNodeID()->ptrCast<PropertyExpression>()->isInternalID() ||
                scan->getNodeID()->ptrCast<PropertyExpression>()->getVariableName() != midName) {
                return op;
            }
            chainExtends.push_back(ext);
        }
        midNode = nullptr;
        for (auto* ext : chainExtends) {
            if (ext->getBoundNode()->getUniqueName() == midName) {
                midNode = ext->getBoundNode();
                break;
            }
            if (ext->getNbrNode()->getUniqueName() == midName) {
                midNode = ext->getNbrNode();
            }
        }
        if (midNode == nullptr) {
            return op;
        }
        const auto aName = antiNodeA->getUniqueName();
        const auto bName = antiNodeB->getUniqueName();
        std::unordered_set<std::string> others;
        std::unordered_map<std::string, common::ExtendDirection> hopDirByOther;
        for (auto* ext : chainExtends) {
            const auto boundName = ext->getBoundNode()->getUniqueName();
            const auto nbrName = ext->getNbrNode()->getUniqueName();
            if (boundName == midName) {
                others.insert(nbrName);
                hopDirByOther[nbrName] = ext->getDirection();
            } else if (nbrName == midName) {
                others.insert(boundName);
                hopDirByOther[boundName] = ext->getDirection();
            } else {
                return op;
            }
        }
        if (others.size() != 2 || !others.contains(aName) || !others.contains(bName)) {
            return op;
        }
        chainN0Dir = hopDirByOther.at(aName);
        chainN2Dir = hopDirByOther.at(bName);
    } else {
        auto* current = skipProjections(markProbeChild);
        std::vector<LogicalExtend*> chainExtends;
        LogicalScanNodeTable* scanNode = nullptr;
        while (true) {
            if (current->getOperatorType() == LogicalOperatorType::FILTER) {
                const auto predicate = current->ptrCast<LogicalFilter>()->getPredicate();
                if (predicate->expressionType != ExpressionType::NOT_EQUALS ||
                    predicate->getNumChildren() != 2) {
                    return op;
                }
                const auto& c0 = predicate->getChild(0);
                const auto& c1 = predicate->getChild(1);
                const auto isIdProp = [&](const std::shared_ptr<Expression>& e) {
                    return e->expressionType == ExpressionType::PROPERTY &&
                           e->ptrCast<PropertyExpression>()->isInternalID();
                };
                if (!isIdProp(c0) || !isIdProp(c1)) {
                    return op;
                }
                const auto n0 = antiNodeA->getUniqueName();
                const auto n2 = antiNodeB->getUniqueName();
                const auto v0 = c0->ptrCast<PropertyExpression>()->getVariableName();
                const auto v1 = c1->ptrCast<PropertyExpression>()->getVariableName();
                if (!((v0 == n0 && v1 == n2) || (v0 == n2 && v1 == n0))) {
                    return op;
                }
                current = skipProjections(current->getChild(0).get());
                continue;
            }
            if (current->getOperatorType() == LogicalOperatorType::EXTEND ||
                current->getOperatorType() == LogicalOperatorType::PACKED_EXTEND) {
                chainExtends.push_back(current->ptrCast<LogicalExtend>());
                current = skipProjections(current->getChild(0).get());
                continue;
            }
            break;
        }
        if (current->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE ||
            chainExtends.size() != 2) {
            return op;
        }
        scanNode = current->ptrCast<LogicalScanNodeTable>();
        // The scan's nodeID is the internal-ID property of the mid node; recover the mid node
        // variable name from it and the mid NodeExpression from the chain extends (each
        // extension shares the scan root as one endpoint).
        if (scanNode->getNodeID()->expressionType != ExpressionType::PROPERTY ||
            !scanNode->getNodeID()->ptrCast<PropertyExpression>()->isInternalID()) {
            return op;
        }
        const auto midName =
            scanNode->getNodeID()->ptrCast<PropertyExpression>()->getVariableName();
        midNode = nullptr;
        for (auto* ext : chainExtends) {
            if (ext->getBoundNode()->getUniqueName() == midName) {
                midNode = ext->getBoundNode();
                break;
            }
            if (ext->getNbrNode()->getUniqueName() == midName) {
                midNode = ext->getNbrNode();
            }
        }
        if (midNode == nullptr) {
            return op;
        }
        const auto aName = antiNodeA->getUniqueName();
        const auto bName = antiNodeB->getUniqueName();
        // Both extends must share the scan root as one endpoint, with the two anti-edge
        // endpoints as the other endpoints (one each).
        std::unordered_set<std::string> others;
        std::unordered_map<std::string, common::ExtendDirection> hopDirByOther;
        for (auto* ext : chainExtends) {
            if (ext->getRel()->getEntry(0)->ptrCast<RelGroupCatalogEntry>() != antiRelEntry) {
                return op;
            }
            const auto boundName = ext->getBoundNode()->getUniqueName();
            const auto nbrName = ext->getNbrNode()->getUniqueName();
            if (boundName == midName) {
                others.insert(nbrName);
                hopDirByOther[nbrName] = ext->getDirection();
            } else if (nbrName == midName) {
                others.insert(boundName);
                hopDirByOther[boundName] = ext->getDirection();
            } else {
                return op;
            }
        }
        if (others.size() != 2 || !others.contains(aName) || !others.contains(bName)) {
            return op;
        }
        chainN0Dir = hopDirByOther.at(aName);
        chainN2Dir = hopDirByOther.at(bName);
    }

    // Parse the top join's other child as the filter-free suffix chain rooted at the scan of
    // the top join key node (n2).
    std::vector<CountChainHop> suffixHops;
    {
        auto* suffixChild = containsOp(topJoin->getChild(0).get(), antiFilter) ?
                                topJoin->getChild(1).get() :
                                topJoin->getChild(0).get();
        auto* current = skipProjections(suffixChild);
        std::vector<LogicalExtend*> chainExtends;
        LogicalScanNodeTable* scanNode = nullptr;
        while (true) {
            if (current->getOperatorType() == LogicalOperatorType::EXTEND ||
                current->getOperatorType() == LogicalOperatorType::PACKED_EXTEND) {
                chainExtends.push_back(current->ptrCast<LogicalExtend>());
                current = skipProjections(current->getChild(0).get());
                continue;
            }
            break;
        }
        if (current->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE ||
            chainExtends.empty()) {
            return op;
        }
        scanNode = current->ptrCast<LogicalScanNodeTable>();
        const auto cName = topKey->ptrCast<PropertyExpression>()->getVariableName();
        if (scanNode->getNodeID()->expressionType != ExpressionType::PROPERTY ||
            scanNode->getNodeID()->ptrCast<PropertyExpression>()->getVariableName() != cName) {
            return op;
        }
        // Build suffix hops in n2-outward order (reverse of the top-down walk order). Each hop
        // must extend from the previous hop's "to" node (starting at n2 = c).
        auto currentName = cName;
        for (auto it = chainExtends.rbegin(); it != chainExtends.rend(); ++it) {
            auto* ext = *it;
            auto rel = ext->getRel();
            if (rel->getNumEntries() != 1) {
                return op;
            }
            auto* relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
            if (relGroupEntry->getScanFunction().has_value() ||
                !isNativeRelGroupEntry(relGroupEntry)) {
                return op;
            }
            if (ext->getDirection() == ExtendDirection::BOTH) {
                return op;
            }
            const auto boundName = ext->getBoundNode()->getUniqueName();
            const auto nbrName = ext->getNbrNode()->getUniqueName();
            const bool fromIsBound = boundName == currentName;
            const bool fromIsNbr = nbrName == currentName;
            if (!fromIsBound && !fromIsNbr) {
                return op;
            }
            const auto toName = fromIsBound ? nbrName : boundName;
            const bool fromIsSrc =
                fromIsBound ? ext->extendFromSourceNode() : !ext->extendFromSourceNode();
            const auto scanDirection = fromIsSrc ? RelDataDirection::FWD : RelDataDirection::BWD;
            const auto fromIsSrcFinal = fromIsSrc;
            CountChainHop hop;
            auto matched = false;
            const auto fromTableID = fromIsSrcFinal ?
                                         relGroupEntry->getRelEntryInfos()[0].nodePair.srcTableID :
                                         relGroupEntry->getRelEntryInfos()[0].nodePair.dstTableID;
            const auto toTableID = fromIsSrcFinal ?
                                       relGroupEntry->getRelEntryInfos()[0].nodePair.dstTableID :
                                       relGroupEntry->getRelEntryInfos()[0].nodePair.srcTableID;
            // The from/to node expressions must be single-table and match the rel entry pair.
            const NodeExpression* fromNode = nullptr;
            const NodeExpression* toNode = nullptr;
            if (fromIsBound) {
                fromNode = ext->getBoundNode().get();
                toNode = ext->getNbrNode().get();
            } else {
                fromNode = ext->getNbrNode().get();
                toNode = ext->getBoundNode().get();
            }
            if (fromNode->isMultiLabeled() || toNode->isMultiLabeled() ||
                fromNode->getNumEntries() != 1 || toNode->getNumEntries() != 1) {
                return op;
            }
            if (fromTableID != fromNode->getTableIDs()[0] ||
                toTableID != toNode->getTableIDs()[0]) {
                return op;
            }
            // Parity with the extend-chain path, which gates every node it touches. The
            // binder refuses to mix icebug-disk tables with native ones, but there is no
            // equivalent guard for Arrow-backed tables, so the rel group's format alone
            // cannot vouch for its endpoints.
            if (!isNativeNodeEntry(fromNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>()) ||
                !isNativeNodeEntry(toNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>())) {
                return op;
            }
            hop.relScans.push_back({relGroupEntry->getRelEntryInfos()[0].oid, scanDirection,
                fromTableID, toTableID, relGroupEntry->getName()});
            matched = true;
            (void)matched;
            suffixHops.push_back(std::move(hop));
            currentName = toName;
        }
    }

    // n0, n1, n2 must all bind the same single node table.
    const auto midTableID = midNode->getTableIDs()[0];
    if (antiNodeA->isMultiLabeled() || antiNodeB->isMultiLabeled() ||
        antiNodeA->getNumEntries() != 1 || antiNodeB->getNumEntries() != 1 ||
        midNode->isMultiLabeled() || midNode->getNumEntries() != 1) {
        return op;
    }
    if (antiNodeA->getTableIDs()[0] != midTableID || antiNodeB->getTableIDs()[0] != midTableID) {
        return op;
    }
    // n0, n1 and n2 all bind midTableID, so gating that one entry covers every node the
    // operator's node-group arithmetic touches.
    if (!isNativeNodeEntry(midNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>())) {
        return op;
    }

    std::vector<common::table_id_t> antiRelTableIDs;
    antiRelTableIDs.push_back(antiRelEntry->getRelEntryInfos()[0].oid);
    auto result = std::make_shared<LogicalCountAntiEdgeChain>(std::move(suffixHops), antiRelEntry,
        std::move(antiRelTableIDs), midTableID, chainN0Dir, chainN2Dir, antiEdgeDir,
        true /* hasNotEquals */, aggExpr);
    result->computeFlatSchema();
    return result;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteExtendChainCount(
    std::shared_ptr<LogicalOperator> op) {
    // Must be a keyless COUNT_STAR aggregate. Single-hop chains are handled by the (cheaper,
    // metadata-based) COUNT_REL_TABLE rewrite below, so require >= 2 hops.
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return op;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (aggregate.hasKeys() || aggregate.getDependentKeys().size() != 0 ||
        aggregate.getAggregates().size() != 1) {
        return op;
    }
    auto aggExpr = aggregate.getAggregates()[0];
    if (aggExpr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        return op;
    }
    auto& aggFuncExpr = aggExpr->constCast<AggregateFunctionExpression>();
    if (aggFuncExpr.getFunction().name != function::CountStarFunction::name ||
        aggFuncExpr.isDistinct() || aggFuncExpr.getNumChildren() != 0) {
        return op;
    }

    // The fast path enumerates the committed offset space of the node tables; it must not run
    // for transactions that can carry uncommitted node inserts beyond that space.
    auto transaction = transaction::Transaction::Get(*_context);
    if (transaction != nullptr && transaction->isWriteTransaction()) {
        return op;
    }

    // Collect the extends in the subtree. Only row-count-invariant operators may appear:
    // projections and node-ID-only inner hash joins; scans must be unrestricted. Anything else
    // (filters, multiplicity reducers, ...) can change row counts and disqualifies.
    std::vector<const LogicalExtend*> extends;
    std::function<bool(const LogicalOperator*)> collect =
        [&](const LogicalOperator* current) -> bool {
        switch (current->getOperatorType()) {
        case LogicalOperatorType::PROJECTION: {
            return collect(current->getChild(0).get());
        }
        case LogicalOperatorType::SCAN_NODE_TABLE: {
            return isUnrestrictedScan(current->constCast<LogicalScanNodeTable>());
        }
        case LogicalOperatorType::EXTEND:
        case LogicalOperatorType::PACKED_EXTEND: {
            extends.push_back(&current->constCast<LogicalExtend>());
            return collect(current->getChild(0).get());
        }
        case LogicalOperatorType::HASH_JOIN: {
            auto& join = current->constCast<LogicalHashJoin>();
            const auto joinConditions = join.getJoinConditions();
            if (join.getJoinType() != JoinType::INNER || joinConditions.size() != 1) {
                return false;
            }
            const auto& probeKey = joinConditions[0].first;
            const auto& buildKey = joinConditions[0].second;
            auto isNodeInternalID = [](const std::shared_ptr<Expression>& expression) {
                return expression->expressionType == ExpressionType::PROPERTY &&
                       expression->constCast<PropertyExpression>().isInternalID();
            };
            if (!isNodeInternalID(probeKey) || !isNodeInternalID(buildKey) ||
                probeKey->constCast<PropertyExpression>().getVariableName() !=
                    buildKey->constCast<PropertyExpression>().getVariableName()) {
                return false;
            }
            return collect(current->getChild(0).get()) && collect(current->getChild(1).get());
        }
        default:
            return false;
        }
    };
    if (!collect(op->getChild(0).get())) {
        return op;
    }
    if (extends.size() < 2) {
        return op;
    }

    // Validate the extends form a simple path over single-table nodes with single-entry,
    // storage-backed rel groups.
    struct ChainEdge {
        std::string u;
        std::string v;
        const LogicalExtend* extend;
        bool used = false;
    };
    std::vector<ChainEdge> edges;
    edges.reserve(extends.size());
    std::unordered_map<std::string, std::shared_ptr<NodeExpression>> chainNodes;
    for (auto extend : extends) {
        auto rel = extend->getRel();
        if (rel->getRelType() != QueryRelType::NON_RECURSIVE ||
            extend->getDirection() == ExtendDirection::BOTH || rel->getNumEntries() != 1) {
            return op;
        }
        auto* relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
        if (relGroupEntry->getScanFunction().has_value() || !isNativeRelGroupEntry(relGroupEntry)) {
            return op;
        }
        auto boundNode = extend->getBoundNode();
        auto nbrNode = extend->getNbrNode();
        if (boundNode->isMultiLabeled() || nbrNode->isMultiLabeled() ||
            boundNode->getNumEntries() != 1 || nbrNode->getNumEntries() != 1) {
            return op;
        }
        if (!isNativeNodeEntry(boundNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>()) ||
            !isNativeNodeEntry(nbrNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>())) {
            return op;
        }
        chainNodes.emplace(boundNode->getUniqueName(), boundNode);
        chainNodes.emplace(nbrNode->getUniqueName(), nbrNode);
        edges.push_back({boundNode->getUniqueName(), nbrNode->getUniqueName(), extend});
    }
    std::unordered_map<std::string, uint32_t> degrees;
    for (auto& edge : edges) {
        degrees[edge.u]++;
        degrees[edge.v]++;
        if (degrees[edge.u] > 2 || degrees[edge.v] > 2) {
            return op;
        }
    }
    if (edges.size() != chainNodes.size() - 1) {
        return op;
    }

    // Order the path starting at a degree-1 endpoint. At each interior node exactly one
    // incident edge is already used, so the next unused incident edge continues the path.
    auto orderPath = [&](const std::string& start) -> std::vector<std::string> {
        for (auto& edge : edges) {
            edge.used = false;
        }
        std::vector<std::string> ordered;
        ordered.push_back(start);
        auto current = start;
        for (auto step = 0u; step < edges.size(); ++step) {
            auto found = false;
            for (auto& edge : edges) {
                if (edge.used) {
                    continue;
                }
                if (edge.u == current) {
                    edge.used = true;
                    current = edge.v;
                    found = true;
                    break;
                }
                if (edge.v == current) {
                    edge.used = true;
                    current = edge.u;
                    found = true;
                    break;
                }
            }
            if (!found) {
                return {};
            }
            ordered.push_back(current);
        }
        return ordered;
    };

    // Build the hop specs. For each hop the scan direction is the rel direction keyed by the
    // hop's from-node: FWD when the from-node is the rel's src side, BWD when it is the dst.
    auto buildHops =
        [&](const std::vector<std::string>& ordered) -> std::optional<std::vector<CountChainHop>> {
        std::vector<CountChainHop> hops;
        hops.reserve(ordered.size() - 1);
        for (auto j = 0u; j + 1 < ordered.size(); ++j) {
            const auto& xName = ordered[j];
            const auto& yName = ordered[j + 1];
            auto x = chainNodes.at(xName);
            auto y = chainNodes.at(yName);
            const LogicalExtend* extend = nullptr;
            for (auto& edge : edges) {
                if ((edge.u == xName && edge.v == yName) || (edge.u == yName && edge.v == xName)) {
                    extend = edge.extend;
                    break;
                }
            }
            DASSERT(extend != nullptr);
            auto rel = extend->getRel();
            auto* relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
            const auto extendFromSource = extend->extendFromSourceNode();
            const auto xIsBound = xName == extend->getBoundNode()->getUniqueName();
            const auto fromIsSrc = xIsBound ? extendFromSource : !extendFromSource;
            const auto storage = relGroupEntry->getStorageDirection();
            if (storage != ExtendDirection::BOTH &&
                storage != (fromIsSrc ? ExtendDirection::FWD : ExtendDirection::BWD)) {
                return std::nullopt;
            }
            const auto scanDirection = fromIsSrc ? RelDataDirection::FWD : RelDataDirection::BWD;
            const auto xTableID = x->getTableIDs()[0];
            const auto yTableID = y->getTableIDs()[0];
            CountChainHop hop;
            for (auto& info : relGroupEntry->getRelEntryInfos()) {
                const auto fromTableID =
                    fromIsSrc ? info.nodePair.srcTableID : info.nodePair.dstTableID;
                const auto toTableID =
                    fromIsSrc ? info.nodePair.dstTableID : info.nodePair.srcTableID;
                if (fromTableID == xTableID && toTableID == yTableID) {
                    hop.relScans.push_back({info.oid, scanDirection, fromTableID, toTableID,
                        relGroupEntry->getName()});
                }
            }
            if (hop.relScans.empty()) {
                return std::nullopt;
            }
            hops.push_back(std::move(hop));
        }
        return hops;
    };

    // Both endpoints give the same count, but a rel table stored in one direction can only be
    // scanned from one of them.
    std::vector<std::string> endpoints;
    for (auto& [name, degree] : degrees) {
        if (degree == 1) {
            endpoints.push_back(name);
        }
    }
    for (auto& start : endpoints) {
        auto ordered = orderPath(start);
        if (ordered.empty()) {
            continue;
        }
        auto hops = buildHops(ordered);
        if (hops.has_value()) {
            auto result =
                std::make_shared<LogicalCountExtendChain>(std::move(hops.value()), aggExpr);
            result->computeFlatSchema();
            return result;
        }
    }
    return op;
}

bool CountRelTableOptimizer::isSimpleCount(LogicalOperator* op) const {
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return false;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();

    // Must have no keys (i.e., a simple aggregate without GROUP BY)
    if (aggregate.hasKeys()) {
        return false;
    }

    // Must have exactly one aggregate expression
    auto aggregates = aggregate.getAggregates();
    if (aggregates.size() != 1) {
        return false;
    }

    auto& aggExpr = aggregates[0];
    if (aggExpr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        return false;
    }
    auto& aggFuncExpr = aggExpr->constCast<AggregateFunctionExpression>();
    const auto& functionName = aggFuncExpr.getFunction().name;
    // Constant SUM is handled only by the COUNT_REL_TABLE rewrite below. The RelDegreeTable
    // rewrites write the raw degree as INT64 and cannot express SUM(constant) semantics
    // (no constant multiplier, no NULL-on-empty-input), so isSimpleCount must stay COUNT-only.
    if (functionName != function::CountStarFunction::name &&
        functionName != function::CountFunction::name) {
        return false;
    }

    if (aggFuncExpr.isDistinct()) {
        return false;
    }

    return true;
}

bool CountRelTableOptimizer::isConstantSum(LogicalOperator* op) const {
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return false;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (aggregate.hasKeys() || aggregate.getAggregates().size() != 1) {
        return false;
    }
    auto aggregates = aggregate.getAggregates();
    auto aggregateExpression = aggregates[0];
    if (aggregateExpression->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
        return false;
    }
    auto& aggregateFunction = aggregateExpression->constCast<AggregateFunctionExpression>();
    if (aggregateFunction.getFunction().name != function::AggregateSumFunction::name ||
        aggregateFunction.isDistinct() || aggregateFunction.getNumChildren() != 1) {
        return false;
    }
    auto child = aggregateFunction.getChild(0);
    return child->expressionType == ExpressionType::LITERAL &&
           !child->constCast<LiteralExpression>().isNull();
}

bool CountRelTableOptimizer::isLiteralOne(const Expression& expression) {
    if (expression.expressionType != ExpressionType::LITERAL) {
        return false;
    }
    auto value = expression.constCast<LiteralExpression>().getValue();
    if (value.isNull()) {
        return false;
    }
    switch (value.getDataType().getPhysicalType()) {
    case PhysicalTypeID::INT8:
        return value.getValue<int8_t>() == 1;
    case PhysicalTypeID::INT16:
        return value.getValue<int16_t>() == 1;
    case PhysicalTypeID::INT32:
        return value.getValue<int32_t>() == 1;
    case PhysicalTypeID::INT64:
        return value.getValue<int64_t>() == 1;
    case PhysicalTypeID::INT128:
        return value.getValue<int128_t>() == int128_t{int64_t{1}};
    case PhysicalTypeID::UINT8:
        return value.getValue<uint8_t>() == 1;
    case PhysicalTypeID::UINT16:
        return value.getValue<uint16_t>() == 1;
    case PhysicalTypeID::UINT32:
        return value.getValue<uint32_t>() == 1;
    case PhysicalTypeID::UINT64:
        return value.getValue<uint64_t>() == 1;
    case PhysicalTypeID::UINT128:
        return value.getValue<uint128_t>() == uint128_t{uint64_t{1}};
    default:
        return false;
    }
}

std::shared_ptr<Expression> CountRelTableOptimizer::getConstantSumChild(LogicalOperator* op) {
    DASSERT(op->getOperatorType() == LogicalOperatorType::AGGREGATE);
    auto& aggregate = op->constCast<LogicalAggregate>();
    DASSERT(aggregate.getAggregates().size() == 1);
    auto& aggregateFunction =
        aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    DASSERT(aggregateFunction.getFunction().name == function::AggregateSumFunction::name);
    DASSERT(aggregateFunction.getNumChildren() == 1);
    return aggregateFunction.getChild(0);
}

bool CountRelTableOptimizer::isCountStar(LogicalOperator* op) const {
    auto& aggregate = op->constCast<LogicalAggregate>();
    auto& aggFuncExpr = aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    return aggFuncExpr.getFunction().name == function::CountStarFunction::name;
}

bool CountRelTableOptimizer::isRelIDExpression(const std::shared_ptr<Expression>& expression,
    const RelExpression& rel) const {
    if (expression->expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    auto& property = expression->constCast<PropertyExpression>();
    return property.isInternalID() && *expression == *rel.getInternalID();
}

bool CountRelTableOptimizer::isCountRelID(LogicalOperator* op, const RelExpression& rel) const {
    auto& aggregate = op->constCast<LogicalAggregate>();
    auto& aggFuncExpr = aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    if (aggFuncExpr.getFunction().name != function::CountFunction::name) {
        return false;
    }
    if (aggFuncExpr.getNumChildren() != 1) {
        return false;
    }
    return isRelIDExpression(aggFuncExpr.getChild(0), rel);
}

bool CountRelTableOptimizer::isDistinctCountNodeKey(LogicalOperator* op,
    const std::shared_ptr<Expression>& nodeKey) const {
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return false;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (aggregate.hasKeys() || aggregate.getAggregates().size() != 1) {
        return false;
    }
    auto& aggFuncExpr = aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    if (aggFuncExpr.getFunction().name != function::CountFunction::name ||
        !aggFuncExpr.isDistinct() || aggFuncExpr.getNumChildren() != 1) {
        return false;
    }
    return *aggFuncExpr.getChild(0) == *nodeKey;
}

bool CountRelTableOptimizer::isCountNbr(LogicalOperator* op, const NodeExpression& nbr) const {
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return false;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (aggregate.getAggregates().size() != 1) {
        return false;
    }
    auto& aggFuncExpr = aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    if (aggFuncExpr.isDistinct()) {
        return false;
    }
    if (aggFuncExpr.getFunction().name == function::CountStarFunction::name &&
        aggFuncExpr.getNumChildren() == 0) {
        return true;
    }
    if (aggFuncExpr.getFunction().name != function::CountFunction::name ||
        aggFuncExpr.getNumChildren() != 1) {
        return false;
    }
    return *aggFuncExpr.getChild(0) == *nbr.getInternalID();
}

static bool relTablesForExtend(const LogicalExtend& extend, std::vector<table_id_t>& relTableIDs,
    RelGroupCatalogEntry*& relGroupEntry) {
    auto rel = extend.getRel();
    if (extend.getDirection() != ExtendDirection::FWD || rel->getNumEntries() != 1) {
        return false;
    }
    DASSERT(rel->getNumEntries() == 1);
    relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
    // Foreign-backed and extension-owned rel tables are scan-driven and own no CSR metadata
    // to count from; let the regular aggregate pipeline scan them instead.
    if (relGroupEntry->getScanFunction().has_value() || !isNativeRelGroupEntry(relGroupEntry)) {
        return false;
    }
    auto boundNodeTableIDs = extend.getBoundNode()->getTableIDsSet();
    auto nbrNodeTableIDs = extend.getNbrNode()->getTableIDsSet();
    for (auto& info : relGroupEntry->getRelEntryInfos()) {
        bool matches = extend.extendFromSourceNode() ?
                           boundNodeTableIDs.contains(info.nodePair.srcTableID) &&
                               nbrNodeTableIDs.contains(info.nodePair.dstTableID) :
                           boundNodeTableIDs.contains(info.nodePair.dstTableID) &&
                               nbrNodeTableIDs.contains(info.nodePair.srcTableID);
        if (matches) {
            relTableIDs.push_back(info.oid);
        }
    }
    return !relTableIDs.empty();
}

bool CountRelTableOptimizer::canOptimize(LogicalOperator* aggregate) const {
    // Pattern we're looking for:
    // AGGREGATE (COUNT_STAR or COUNT(rel._ID), no keys)
    //   -> PROJECTION (empty expressions, pass-through, or rel._ID)
    //      -> EXTEND (single rel table, no properties scanned)
    //         -> SCAN_NODE_TABLE (no properties scanned)
    //
    // Note: The projection between aggregate and extend might be empty or
    // just projecting the COUNT(rel) input.

    auto* current = aggregate->getChild(0).get();

    std::vector<LogicalProjection*> projections;
    while (current->getOperatorType() == LogicalOperatorType::PROJECTION) {
        projections.push_back(current->ptrCast<LogicalProjection>());
        current = current->getChild(0).get();
    }

    // Now we should have EXTEND
    if (current->getOperatorType() != LogicalOperatorType::EXTEND) {
        return false;
    }
    auto& extend = current->constCast<LogicalExtend>();

    // Don't optimize for undirected edges (BOTH direction) - the query pattern
    // (a)-[e]-(b) generates a plan that scans both directions, and optimizing
    // this would require special handling to avoid double counting.
    if (extend.getDirection() == ExtendDirection::BOTH) {
        return false;
    }

    // The rel should be a single table (not multi-labeled)
    auto rel = extend.getRel();
    if (rel->isMultiLabeled()) {
        return false;
    }

    // Foreign-backed rel tables are scan-driven and own no CSR metadata to
    // count from (ForeignRelTable::getNumTotalRows is not a CSR count); let
    // the regular aggregate pipeline scan them instead.
    for (auto entryIdx = 0u; entryIdx < rel->getNumEntries(); ++entryIdx) {
        auto* relGroupEntry = rel->getEntry(entryIdx)->ptrCast<RelGroupCatalogEntry>();
        if (relGroupEntry != nullptr && relGroupEntry->getScanFunction().has_value()) {
            return false;
        }
    }

    if (!isCountStar(aggregate) && !isCountRelID(aggregate, *rel) && !isConstantSum(aggregate)) {
        return false;
    }

    // Check if we're scanning any properties. COUNT(rel) needs only rel._ID; other rel properties
    // would make the relationship variable observable beyond simple cardinality.
    for (auto& property : extend.getProperties()) {
        if (!isRelIDExpression(property, *rel)) {
            return false;
        }
    }

    for (auto* projection : projections) {
        for (auto& expression : projection->getExpressionsToProject()) {
            if (expression->expressionType != ExpressionType::AGGREGATE_FUNCTION &&
                expression->expressionType != ExpressionType::LITERAL &&
                !isRelIDExpression(expression, *rel)) {
                return false;
            }
        }
    }

    // The child of extend should be SCAN_NODE_TABLE
    auto* extendChild = current->getChild(0).get();
    if (extendChild->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return false;
    }
    auto& scanNode = extendChild->constCast<LogicalScanNodeTable>();

    // The count covers every node, so the scan may neither read properties nor restrict nodes.
    if (!scanNode.getProperties().empty() || !isUnrestrictedScan(scanNode)) {
        return false;
    }

    return true;
}

static bool containsOp(const LogicalOperator* root, const LogicalOperator* target) {
    if (root == target) {
        return true;
    }
    for (auto i = 0u; i < root->getNumChildren(); ++i) {
        if (containsOp(root->getChild(i).get(), target)) {
            return true;
        }
    }
    return false;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::visitAggregateReplace(
    std::shared_ptr<LogicalOperator> op) {
    if (auto rewritten = tryRewriteAntiEdgeChainCount(op); rewritten != op) {
        return rewritten;
    }
    if (auto rewritten = tryRewriteExtendChainCount(op); rewritten != op) {
        return rewritten;
    }
    if (auto rewritten = tryRewriteReachableCount(op); rewritten != op) {
        return rewritten;
    }
    if (auto rewritten = tryRewriteGroupedReachableCount(op); rewritten != op) {
        return rewritten;
    }
    if (auto rewritten = tryRewriteActiveBoundCount(op); rewritten != op) {
        return rewritten;
    }
    if (auto rewritten = tryRewriteSortedOffsetCount(op); rewritten != op) {
        return rewritten;
    }
    if (!isSimpleCount(op.get()) && !isConstantSum(op.get())) {
        return op;
    }

    if (!canOptimize(op.get())) {
        return op;
    }

    // Find the EXTEND operator
    auto* current = op->getChild(0).get();
    while (current->getOperatorType() == LogicalOperatorType::PROJECTION) {
        current = current->getChild(0).get();
    }

    DASSERT(current->getOperatorType() == LogicalOperatorType::EXTEND);
    auto& extend = current->constCast<LogicalExtend>();
    auto rel = extend.getRel();
    auto boundNode = extend.getBoundNode();
    auto nbrNode = extend.getNbrNode();

    // Get the rel group entry
    DASSERT(rel->getNumEntries() == 1);
    auto* relGroupEntry = rel->getEntry(0)->ptrCast<RelGroupCatalogEntry>();
    if (auto* owner = relGroupEntry->getOwningCatalog();
        owner != nullptr && owner->getAttachedDatabase() != nullptr &&
        owner->getAttachedDatabase()->getDBType() != common::ATTACHED_LBUG_DB_TYPE) {
        return op;
    }

    // Determine the source and destination node table IDs based on extend direction.
    // If extendFromSource is true, then boundNode is the source and nbrNode is the destination.
    // If extendFromSource is false, then boundNode is the destination and nbrNode is the source.
    auto boundNodeTableIDs = boundNode->getTableIDsSet();
    auto nbrNodeTableIDs = nbrNode->getTableIDsSet();

    // Get only the rel table IDs that match the specific node table ID pairs in the query.
    // A rel table connects a specific (srcTableID, dstTableID) pair.
    std::vector<table_id_t> relTableIDs;
    for (auto& info : relGroupEntry->getRelEntryInfos()) {
        table_id_t srcTableID = info.nodePair.srcTableID;
        table_id_t dstTableID = info.nodePair.dstTableID;

        bool matches = false;
        if (extend.extendFromSourceNode()) {
            // boundNode is src, nbrNode is dst
            matches =
                boundNodeTableIDs.contains(srcTableID) && nbrNodeTableIDs.contains(dstTableID);
        } else {
            // boundNode is dst, nbrNode is src
            matches =
                boundNodeTableIDs.contains(dstTableID) && nbrNodeTableIDs.contains(srcTableID);
        }

        if (matches) {
            relTableIDs.push_back(info.oid);
        }
    }

    // If no matching rel tables, don't optimize (shouldn't happen for valid queries)
    if (relTableIDs.empty()) {
        return op;
    }

    // Get the result expression from the original aggregate.
    auto& aggregate = op->constCast<LogicalAggregate>();
    auto resultExpr = aggregate.getAggregates()[0];

    // Get the bound node table IDs as a vector
    std::vector<table_id_t> boundNodeTableIDsVec(boundNodeTableIDs.begin(),
        boundNodeTableIDs.end());

    const auto constantSum = isConstantSum(op.get());
    auto directConstantSum = false;
    if (constantSum) {
        directConstantSum = isLiteralOne(*getConstantSumChild(op.get()));
    }

    // SUM(1) can use the aggregate's expression as the count output directly. The physical
    // operator writes the count using SUM's result type and returns NULL for an empty input.
    if (!constantSum || directConstantSum) {
        auto countRelTable = std::make_shared<LogicalCountRelTable>(relGroupEntry,
            std::move(relTableIDs), std::move(boundNodeTableIDsVec), boundNode,
            extend.getDirection(), resultExpr, directConstantSum, rel->getDbName(relGroupEntry));
        countRelTable->computeFlatSchema();
        return countRelTable;
    }

    // For SUM(c), produce an INT64 metadata count and evaluate one typed multiplication above it.
    // The CASE preserves SUM's NULL-on-empty-input semantics.
    auto binder = Binder(_context);
    auto* expressionBinder = binder.getExpressionBinder();
    auto countExpr = binder.createInvisibleVariable("__count_rel_table", LogicalType::INT64());
    auto countRelTable = std::make_shared<LogicalCountRelTable>(relGroupEntry,
        std::move(relTableIDs), std::move(boundNodeTableIDsVec), boundNode, extend.getDirection(),
        countExpr, false, rel->getDbName(relGroupEntry));
    countRelTable->computeFlatSchema();

    auto resultType = resultExpr->getDataType().copy();
    auto countForProduct = expressionBinder->implicitCastIfNecessary(countExpr, resultType);
    auto constantValue = getConstantSumChild(op.get())->constCast<LiteralExpression>().getValue();
    auto constantForProduct = expressionBinder->createLiteralExpression(constantValue);
    constantForProduct = expressionBinder->implicitCastIfNecessary(constantForProduct, resultType);
    auto product = expressionBinder->bindScalarFunctionExpression(
        {countForProduct, constantForProduct}, function::MultiplyFunction::name);

    auto zero = expressionBinder->createLiteralExpression(Value{int64_t{0}});
    auto countIsZero = expressionBinder->createEqualityComparisonExpression(countExpr, zero);
    auto nullResult =
        expressionBinder->createNullLiteralExpression(Value::createNullValue(resultType));
    auto projectedSum =
        std::make_shared<CaseExpression>(resultType.copy(), product, resultExpr->getUniqueName());
    projectedSum->addCaseAlternative(countIsZero, nullResult);
    if (resultExpr->hasAlias()) {
        projectedSum->setAlias(resultExpr->getAlias());
    }

    auto projection = std::make_shared<LogicalProjection>(
        expression_vector{std::move(projectedSum)}, std::move(countRelTable));
    projection->computeFlatSchema();
    return projection;
}

// The count-chain, degree-table, and reachable-count fast paths iterate the committed node-group
// grid of native node tables and read the CSR of native rel tables exclusively through the main
// StorageManager::Get(*clientContext). Arrow-backed, icebug-disk, and all attached database
// tables (including ATTACHED_LBUG_DB_TYPE, whose tables live in a separate StorageManager) must
// therefore be excluded here; only single-hop LogicalCountRelTable (visitAggregateReplace) routes
// ATTACHED_LBUG_DB_TYPE via dbName.
static bool isNativeRelGroupEntry(const RelGroupCatalogEntry* entry) {
    return entry->getStorage().empty() && entry->getStorageFormat() == StorageFormat::NONE &&
           (entry->getOwningCatalog() == nullptr ||
               entry->getOwningCatalog()->getAttachedDatabase() == nullptr);
}

static bool isNativeNodeEntry(const NodeTableCatalogEntry* entry) {
    return entry->getStorage().empty() && entry->getStorageFormat() == StorageFormat::NONE &&
           (entry->getOwningCatalog() == nullptr ||
               entry->getOwningCatalog()->getAttachedDatabase() == nullptr);
}

static LogicalOperator* skipProjections(LogicalOperator* op) {
    while (op->getOperatorType() == LogicalOperatorType::PROJECTION) {
        op = op->getChild(0).get();
    }
    return op;
}

static bool isPropertyForNodePrimaryKey(const Expression& expression, const NodeExpression& node) {
    if (expression.expressionType != ExpressionType::PROPERTY || node.getNumEntries() != 1) {
        return false;
    }
    auto& property = expression.constCast<PropertyExpression>();
    return property.getVariableName() == node.getUniqueName() &&
           property.isPrimaryKey(node.getTableIDs()[0]);
}

static bool literalToOffset(const Expression& expression, offset_t& offset) {
    if (expression.expressionType != ExpressionType::LITERAL) {
        return false;
    }
    auto value = expression.constCast<LiteralExpression>().getValue();
    if (value.isNull()) {
        return false;
    }
    switch (value.getDataType().getPhysicalType()) {
    case PhysicalTypeID::INT8: {
        auto signedValue = value.getValue<int8_t>();
        if (signedValue < 0) {
            return false;
        }
        offset = static_cast<offset_t>(signedValue);
        return true;
    }
    case PhysicalTypeID::INT16: {
        auto signedValue = value.getValue<int16_t>();
        if (signedValue < 0) {
            return false;
        }
        offset = static_cast<offset_t>(signedValue);
        return true;
    }
    case PhysicalTypeID::INT32: {
        auto signedValue = value.getValue<int32_t>();
        if (signedValue < 0) {
            return false;
        }
        offset = static_cast<offset_t>(signedValue);
        return true;
    }
    case PhysicalTypeID::INT64: {
        auto signedValue = value.getValue<int64_t>();
        if (signedValue < 0) {
            return false;
        }
        offset = static_cast<offset_t>(signedValue);
        return true;
    }
    case PhysicalTypeID::UINT8: {
        offset = static_cast<offset_t>(value.getValue<uint8_t>());
        return true;
    }
    case PhysicalTypeID::UINT16: {
        offset = static_cast<offset_t>(value.getValue<uint16_t>());
        return true;
    }
    case PhysicalTypeID::UINT32: {
        offset = static_cast<offset_t>(value.getValue<uint32_t>());
        return true;
    }
    case PhysicalTypeID::UINT64: {
        offset = static_cast<offset_t>(value.getValue<uint64_t>());
        return true;
    }
    default:
        return false;
    }
}

static bool getPrimaryKeyOffsetPredicate(const Expression& predicate, const NodeExpression& node,
    offset_t& offset) {
    if (predicate.expressionType != ExpressionType::EQUALS || predicate.getNumChildren() != 2) {
        return false;
    }
    auto lhs = predicate.getChild(0);
    auto rhs = predicate.getChild(1);
    if (isPropertyForNodePrimaryKey(*lhs, node)) {
        return literalToOffset(*rhs, offset);
    }
    if (isPropertyForNodePrimaryKey(*rhs, node)) {
        return literalToOffset(*lhs, offset);
    }
    return false;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteReachableCount(
    std::shared_ptr<LogicalOperator> op) {
    // Target: AGGREGATE COUNT(DISTINCT <nbr._ID>) with no keys, over a variable-length
    // (a)-[r*lo..up]->(b) path whose source node `a` is fixed to a single node via a primary-key
    // predicate on a CSR-sorted node table. In this case count(distinct b) is exactly the number of
    // distinct nodes reachable from `a` by a walk of any length in [lo, up], which can be computed
    // by a bounded traversal without the recursive extend / hash-join subtree.
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return op;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (aggregate.hasKeys() || aggregate.getAggregates().size() != 1) {
        return op;
    }
    auto& aggFuncExpr = aggregate.getAggregates()[0]->constCast<AggregateFunctionExpression>();
    if (aggFuncExpr.getFunction().name != function::CountFunction::name ||
        !aggFuncExpr.isDistinct() || aggFuncExpr.getNumChildren() != 1) {
        return op;
    }
    auto countedExpr = aggFuncExpr.getChild(0);

    // Descend through projections to a hash join that binds the recursive extend output with the
    // fixed source node scan.
    auto* current = skipProjections(op->getChild(0).get());
    if (current->getOperatorType() != LogicalOperatorType::HASH_JOIN) {
        return op;
    }

    // Locate the recursive extend within the join subtree.
    LogicalRecursiveExtend* recursiveExtend = nullptr;
    std::function<void(LogicalOperator*)> findRecursive = [&](LogicalOperator* n) {
        if (recursiveExtend != nullptr) {
            return;
        }
        if (n->getOperatorType() == LogicalOperatorType::RECURSIVE_EXTEND) {
            recursiveExtend = n->ptrCast<LogicalRecursiveExtend>();
            return;
        }
        for (auto i = 0u; i < n->getNumChildren(); ++i) {
            findRecursive(n->getChild(i).get());
        }
    };
    findRecursive(current);
    if (recursiveExtend == nullptr) {
        return op;
    }

    auto& bindData = recursiveExtend->getBindData();
    // Only forward variable-length walks are handled. Traversals with a node predicate restrict the
    // reachable set and are left to the (correct) original plan.
    if (bindData.extendDirection != ExtendDirection::FWD ||
        bindData.semantic != common::PathSemantic::WALK || bindData.upperBound == 0 ||
        recursiveExtend->hasNodePredicate()) {
        return op;
    }
    auto boundNode = std::static_pointer_cast<NodeExpression>(bindData.nodeInput);
    auto nbrNode = std::static_pointer_cast<NodeExpression>(bindData.nodeOutput);
    if (boundNode->isMultiLabeled() || nbrNode->isMultiLabeled() ||
        !(*countedExpr == *nbrNode->getInternalID())) {
        return op;
    }

    // Identify the side of the hash join that carries the recursive extend; the other side is the
    // fixed source-node scan of `a`.
    auto subtreeHasRecursive = [](LogicalOperator* n) {
        std::function<bool(LogicalOperator*)> containsRec = [&](LogicalOperator* m) -> bool {
            if (m->getOperatorType() == LogicalOperatorType::RECURSIVE_EXTEND) {
                return true;
            }
            for (auto i = 0u; i < m->getNumChildren(); ++i) {
                if (containsRec(m->getChild(i).get())) {
                    return true;
                }
            }
            return false;
        };
        return containsRec(n);
    };
    auto* leftChild = current->getChild(0).get();
    auto* rightChild = current->getChild(1).get();
    auto* sourceSide = subtreeHasRecursive(leftChild) ? rightChild : leftChild;

    // Navigate to the source scan, skipping projection/semi-masker/filter operators.
    LogicalOperator* source = sourceSide;
    while (source->getOperatorType() == LogicalOperatorType::PROJECTION ||
           source->getOperatorType() == LogicalOperatorType::SEMI_MASKER) {
        source = source->getChild(0).get();
    }
    const LogicalFilter* sourceFilter = nullptr;
    if (source->getOperatorType() == LogicalOperatorType::FILTER) {
        sourceFilter = source->ptrCast<LogicalFilter>();
        source = skipProjections(source->getChild(0).get());
    }
    if (source->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return op;
    }
    auto& scan = source->constCast<LogicalScanNodeTable>();
    // When the destination is also pinned by its primary key, the join can put its scan here.
    if (!(*scan.getNodeID() == *boundNode->getInternalID())) {
        return op;
    }

    // Derive the fixed source offset from a primary-key literal. CSR (primary_key == rowid) lets us
    // turn the pk literal directly into a node offset without a lookup.
    offset_t offset = INVALID_OFFSET;
    if (sourceFilter != nullptr) {
        // An index scan under the filter restricts the source by another predicate.
        if (scan.getScanType() != LogicalScanNodeTableType::SCAN ||
            !getPrimaryKeyOffsetPredicate(*sourceFilter->getPredicate(), *boundNode, offset)) {
            return op;
        }
    } else if (scan.getScanType() == LogicalScanNodeTableType::PRIMARY_KEY_SCAN &&
               scan.getExtraInfo() != nullptr) {
        auto& primaryKeyScanInfo = scan.getExtraInfo()->constCast<PrimaryKeyScanInfo>();
        if (primaryKeyScanInfo.isRange || !primaryKeyScanInfo.key ||
            !literalToOffset(*primaryKeyScanInfo.key, offset)) {
            return op;
        }
    } else {
        return op;
    }

    // CSR gate: the invariant primary_key == rowid is only an explicit user declaration, so it must
    // be confirmed and unchanged since declaration.
    if (boundNode->getNumEntries() != 1) {
        return op;
    }
    auto tableID = boundNode->getTableIDs()[0];
    auto* nodeEntry = boundNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>();
    if (!nodeEntry->isCsr()) {
        return op;
    }
    auto* table = storage::StorageManager::Get(*_context)->getTable(tableID);
    if (!table || table->getChangeEpoch() != nodeEntry->getCsrChangeEpoch()) {
        return op;
    }

    auto relEntries = bindData.graphEntry.getRelEntries();
    if (relEntries.size() != 1) {
        return op;
    }
    auto* relGroupEntry = relEntries[0]->ptrCast<RelGroupCatalogEntry>();
    auto countExpr = op->constCast<LogicalAggregate>().getAggregates()[0];
    auto result = std::make_shared<LogicalReachableCount>(relGroupEntry, boundNode, nbrNode,
        bindData.extendDirection, bindData.lowerBound, bindData.upperBound, countExpr,
        std::vector<offset_t>{offset});
    result->computeFlatSchema();
    return result;
}

static bool isSupportedGroupKey(const Expression& key, const NodeExpression& nbrNode) {
    if (key.expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    auto& prop = key.constCast<PropertyExpression>();
    if (prop.getVariableName() != nbrNode.getUniqueName()) {
        return false;
    }
    if (prop.isInternalID()) {
        return true;
    }
    if (!prop.isSingleLabel() || !prop.hasProperty(nbrNode.getTableIDs()[0])) {
        return false;
    }
    switch (prop.getDataType().getPhysicalType()) {
    case PhysicalTypeID::BOOL:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::STRING:
        return true;
    default:
        return false;
    }
}

static bool isSupportedAvgChild(const Expression& child, const NodeExpression& nbrNode) {
    if (child.expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    auto& prop = child.constCast<PropertyExpression>();
    if (prop.getVariableName() != nbrNode.getUniqueName() || prop.isInternalID()) {
        return false;
    }
    if (!prop.isSingleLabel() || !prop.hasProperty(nbrNode.getTableIDs()[0])) {
        return false;
    }
    switch (prop.getDataType().getPhysicalType()) {
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::DOUBLE:
        return true;
    default:
        return false;
    }
}

// Operators that only forward their single child's rows, so they cannot change the
// multiset of rows feeding the join above them.
static bool isWalkPreservingPassThrough(LogicalOperatorType type) {
    return type == LogicalOperatorType::PROJECTION ||
           type == LogicalOperatorType::PATH_PROPERTY_PROBE;
}

// Strips walk-preserving pass-through operators, returning the first operator below them.
static LogicalOperator* skipWalkPreservingOps(LogicalOperator* op) {
    while (op != nullptr && isWalkPreservingPassThrough(op->getOperatorType())) {
        op = op->getChild(0).get();
    }
    return op;
}

// True when `op` is (below pass-through operators) a plain full scan of a single node table
// that contributes exactly one row per visible node. The grouped walk-count DP assumes
// precisely this of both sides of the aggregate's join, so anything that narrows the scan --
// property predicates, a primary-key or secondary-index scan, or any extra operator such as
// a filter, limit or semi-masker in between -- is rejected.
static const LogicalScanNodeTable* asUnfilteredFullScan(LogicalOperator* op) {
    op = skipWalkPreservingOps(op);
    if (op == nullptr || op->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return nullptr;
    }
    auto& scan = op->constCast<LogicalScanNodeTable>();
    if (!isUnrestrictedScan(scan) || scan.getExtraInfo() != nullptr ||
        scan.getTableIDs().size() != 1) {
        return nullptr;
    }
    return &scan;
}

// True when every join condition equates the internal ID of `varName` on both sides. Such a
// join is multiplicity preserving: the scan side holds exactly one row per visible node, so
// each walk row matches exactly one of them and the walk multiset passes through unchanged.
// Any other condition can change row multiplicities in ways the walk counts cannot capture.
static bool joinsOnlyOnInternalIDOf(const LogicalHashJoin& join, const std::string& varName) {
    bool hasJoinCondition = false;
    for (auto& condition : join.getJoinConditions()) {
        for (auto& key : {condition.first, condition.second}) {
            if (key->expressionType != ExpressionType::PROPERTY ||
                !key->constCast<PropertyExpression>().isInternalID() ||
                key->constCast<PropertyExpression>().getVariableName() != varName) {
                return false;
            }
        }
        hasJoinCondition = true;
    }
    return hasJoinCondition;
}

// The recursive side of the aggregate's join must be sourced from an unfiltered full scan of
// the bound node's table. That shows up in one of two shapes:
//
//   [PROJECTION|PATH_PROPERTY_PROBE]* -> RECURSIVE_EXTEND
//     RemoveUnnecessaryJoinOptimizer already dropped the HASH_JOIN that ties the recursion's
//     output back to its input node, and it only drops that join when the source side is a
//     bare SCAN_NODE_TABLE projecting no properties -- exactly one row per visible node. A
//     predicate, filter or any other operator on the source keeps the join in place, so an
//     absent join is itself proof that the source is unfiltered.
//
//   HASH_JOIN[INNER on boundNode._ID]
//     [PROJECTION|PATH_PROPERTY_PROBE]* -> RECURSIVE_EXTEND
//     [PROJECTION]*                      -> SCAN_NODE_TABLE(boundTable, unfiltered)
struct RecursiveSideMatch {
    LogicalRecursiveExtend* recursiveExtend = nullptr;
    // Null when the source join was already pruned away.
    const LogicalHashJoin* sourceJoin = nullptr;
    const LogicalScanNodeTable* sourceScan = nullptr;
};

// The CSR level-DP used by the rewrite has no rel-predicate filtering (rel filtering
// happens at scan time via relPredicateEvaluator), so any relationship predicate on the
// variable-length pattern must keep the original plan.
static bool hasRelPredicate(const function::RJBindData& bindData) {
    for (auto& relInfo : bindData.graphEntry.relInfos) {
        if (relInfo.predicate != nullptr) {
            return true;
        }
    }
    return false;
}

// Matches exactly one of those shapes, or returns an empty match. Matching strictly rather
// than searching the subtree for any RECURSIVE_EXTEND is the point: the rewrite drops the
// whole subtree and reconstructs its row multiset from per-end-node walk counts, so any
// operator that filters, limits or re-shapes rows in between (a source-node predicate scan, a
// LIMIT, a nested aggregate, a MARK/LEFT join, a semi masker) has to keep the original plan.
static RecursiveSideMatch matchFullTableRecursiveSide(LogicalOperator* op) {
    RecursiveSideMatch result;
    op = skipWalkPreservingOps(op);
    if (op == nullptr) {
        return result;
    }
    if (op->getOperatorType() == LogicalOperatorType::RECURSIVE_EXTEND) {
        result.recursiveExtend = op->ptrCast<LogicalRecursiveExtend>();
        return result;
    }
    if (op->getOperatorType() != LogicalOperatorType::HASH_JOIN) {
        return result;
    }
    auto& sourceJoin = op->constCast<LogicalHashJoin>();
    if (sourceJoin.getJoinType() != JoinType::INNER) {
        return result;
    }
    for (auto i = 0u; i < sourceJoin.getNumChildren(); ++i) {
        auto* child = skipWalkPreservingOps(sourceJoin.getChild(i).get());
        if (child == nullptr) {
            return RecursiveSideMatch{};
        }
        if (child->getOperatorType() == LogicalOperatorType::RECURSIVE_EXTEND) {
            if (result.recursiveExtend != nullptr) {
                return RecursiveSideMatch{}; // Two recursions: not the modelled shape.
            }
            result.recursiveExtend = child->ptrCast<LogicalRecursiveExtend>();
        } else if (auto* scan = asUnfilteredFullScan(child)) {
            if (result.sourceScan != nullptr) {
                return RecursiveSideMatch{};
            }
            result.sourceScan = scan;
        } else {
            return RecursiveSideMatch{};
        }
    }
    if (result.recursiveExtend == nullptr || result.sourceScan == nullptr) {
        return RecursiveSideMatch{};
    }
    result.sourceJoin = &sourceJoin;
    return result;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteGroupedReachableCount(
    std::shared_ptr<LogicalOperator> op) {
    // Target: AGGREGATE grouped by properties of the end node `b` with COUNT(*) / COUNT(b)
    // and at most one AVG(b.prop), over a full-table forward WALK variable-length path
    // (a)-[r*lo..up]->(b) with `a` and `b` bound to the same single node table:
    //
    //   MATCH (a:T)-[:R*0..3]->(b:T)
    //   RETURN b.active, count(b), avg(b.score)
    //
    // The unoptimized plan materializes every (a, b) walk in RECURSIVE_EXTEND before the
    // hash join + aggregate. The rewrite instead counts walks per distinct end node with a
    // level DP over CSR (O(up * E) time, O(V) memory) and folds the counts into the GROUP
    // BY accumulators, reading each end node's properties once.
    //
    // Because the walk counts are derived from "every visible source seeds the traversal,
    // every end node is counted once per walk", the whole subtree below the aggregate is
    // only replaceable when it is exactly that shape. Both scans feeding the aggregate's
    // join must be unfiltered full scans of their table, and both joins must be INNER
    // joins on the respective node's internal ID. Anything narrower -- a predicate on the
    // source node `a`, a filter, a limit, a nested join -- keeps the original plan.
    if (op->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return op;
    }
    auto& aggregate = op->constCast<LogicalAggregate>();
    if (!aggregate.hasKeys() || !aggregate.getDependentKeys().empty()) {
        return op;
    }
    auto keys = aggregate.getKeys();
    if (keys.empty()) {
        return op;
    }
    auto aggregates = aggregate.getAggregates();
    if (aggregates.empty() || aggregates.size() > 2) {
        return op;
    }
    auto* current = skipProjections(op->getChild(0).get());
    if (current->getOperatorType() != LogicalOperatorType::HASH_JOIN) {
        return op;
    }
    auto& join = current->constCast<LogicalHashJoin>();
    if (join.getJoinType() != JoinType::INNER) {
        return op;
    }
    // Exactly one side of the join must be the recursive-extend subtree and the other an
    // unfiltered full scan of the end-node table. Both checks are structural: anything less
    // specific risks reproducing the wrong row multiset.
    auto* leftChild = current->getChild(0).get();
    auto* rightChild = current->getChild(1).get();
    auto leftMatch = matchFullTableRecursiveSide(leftChild);
    auto rightMatch = matchFullTableRecursiveSide(rightChild);
    RecursiveSideMatch match;
    const LogicalScanNodeTable* buildScan = nullptr;
    if (leftMatch.recursiveExtend != nullptr && rightMatch.recursiveExtend == nullptr) {
        match = leftMatch;
        buildScan = asUnfilteredFullScan(rightChild);
    } else if (rightMatch.recursiveExtend != nullptr && leftMatch.recursiveExtend == nullptr) {
        match = rightMatch;
        buildScan = asUnfilteredFullScan(leftChild);
    } else {
        return op;
    }
    if (buildScan == nullptr) {
        return op;
    }
    auto* recursiveExtend = match.recursiveExtend;
    auto& bindData = recursiveExtend->getBindData();
    // v1 handles forward walks only; rejects bounded-source masks (the DP counts from the
    // full source table), node/relationship predicates, limits and non-walk semantics.
    // The level DP over CSR skips the scan-time relPredicateEvaluator, so any rel
    // predicate must keep the original plan (see #1127).
    if (bindData.extendDirection != ExtendDirection::FWD ||
        bindData.semantic != common::PathSemantic::WALK || bindData.upperBound == 0 ||
        recursiveExtend->hasNodePredicate() || hasRelPredicate(bindData) ||
        recursiveExtend->hasInputNodeMask() || recursiveExtend->hasOutputNodeMask() ||
        recursiveExtend->getLimitNum() != INVALID_LIMIT) {
        return op;
    }
    auto boundNode = std::static_pointer_cast<NodeExpression>(bindData.nodeInput);
    auto nbrNode = std::static_pointer_cast<NodeExpression>(bindData.nodeOutput);
    if (boundNode->isMultiLabeled() || nbrNode->isMultiLabeled() ||
        boundNode->getNumEntries() != 1 || nbrNode->getNumEntries() != 1 ||
        boundNode->getTableIDs()[0] != nbrNode->getTableIDs()[0]) {
        return op;
    }
    // The DP seeds the traversal from every visible node of the source table and folds each
    // end node's walk count into one output row. So the source must contribute exactly one
    // row per visible node: either its join was pruned (see matchFullTableRecursiveSide), or
    // it survives as an INNER join on the bound node's internal ID with an unfiltered scan of
    // the bound table on the other side.
    if (match.sourceScan != nullptr &&
        (match.sourceScan->getTableIDs()[0] != boundNode->getTableIDs()[0] ||
            !joinsOnlyOnInternalIDOf(*match.sourceJoin, boundNode->getUniqueName()))) {
        return op;
    }
    for (auto& key : keys) {
        if (!isSupportedGroupKey(*key, *nbrNode)) {
            return op;
        }
    }
    std::shared_ptr<Expression> countExpr;
    std::shared_ptr<Expression> avgExpr;
    std::shared_ptr<Expression> avgChild;
    for (auto& agg : aggregates) {
        if (agg->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
            return op;
        }
        auto& aggFunc = agg->constCast<AggregateFunctionExpression>();
        if (aggFunc.isDistinct()) {
            return op;
        }
        const auto& name = aggFunc.getFunction().name;
        if (name == function::CountStarFunction::name) {
            if (countExpr != nullptr || aggFunc.getNumChildren() != 0) {
                return op;
            }
            countExpr = agg;
        } else if (name == function::CountFunction::name) {
            if (countExpr != nullptr || aggFunc.getNumChildren() != 1) {
                return op;
            }
            if (!(*aggFunc.getChild(0) == *nbrNode->getInternalID())) {
                return op;
            }
            countExpr = agg;
        } else if (name == function::AggregateAvgFunction::name) {
            if (avgExpr != nullptr || aggFunc.getNumChildren() != 1) {
                return op;
            }
            if (!isSupportedAvgChild(*aggFunc.getChild(0), *nbrNode)) {
                return op;
            }
            avgExpr = agg;
            avgChild = aggFunc.getChild(0);
        } else {
            return op;
        }
    }
    if (countExpr == nullptr && avgExpr == nullptr) {
        return op;
    }
    // The aggregate's join must tie each walk to the single end-node scan row it matched,
    // which the per-node walk counts reproduce exactly.
    if (buildScan->getTableIDs()[0] != nbrNode->getTableIDs()[0] ||
        !joinsOnlyOnInternalIDOf(join, nbrNode->getUniqueName())) {
        return op;
    }
    auto relEntries = bindData.graphEntry.getRelEntries();
    if (relEntries.size() != 1) {
        return op;
    }
    auto* relGroupEntry = relEntries[0]->ptrCast<RelGroupCatalogEntry>();
    if (!isNativeRelGroupEntry(relGroupEntry) ||
        !isNativeNodeEntry(nbrNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>())) {
        return op;
    }
    auto result = std::make_shared<LogicalGroupedReachableCount>(relGroupEntry, boundNode, nbrNode,
        bindData.extendDirection, bindData.lowerBound, bindData.upperBound, keys, countExpr,
        avgExpr, avgChild, op->getCardinality());
    result->computeFlatSchema();
    return result;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteSortedOffsetCount(
    std::shared_ptr<LogicalOperator> op) {
    if (!isSimpleCount(op.get())) {
        return op;
    }
    auto* current = skipProjections(op->getChild(0).get());
    const LogicalFilter* filter = nullptr;
    if (current->getOperatorType() == LogicalOperatorType::FILTER) {
        filter = current->ptrCast<LogicalFilter>();
        current = skipProjections(current->getChild(0).get());
    }
    if (current->getOperatorType() != LogicalOperatorType::EXTEND) {
        return op;
    }
    auto& extend = current->constCast<LogicalExtend>();
    // The degree counts rows, so the count must not skip NULLs: count(*) or a count of the
    // neighbour.
    if (!isCountNbr(op.get(), *extend.getNbrNode())) {
        return op;
    }
    auto boundNode = extend.getBoundNode();
    if (boundNode->getNumEntries() != 1 || extend.getDirection() == ExtendDirection::BOTH ||
        !extend.getProperties().empty()) {
        return op;
    }
    auto tableID = boundNode->getTableIDs()[0];
    auto* nodeEntry = boundNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>();
    // The CSR declaration asserts primary_key == rowid (csr_index interchangeable with the rel
    // table's table_offset). This is only an explicit user declaration, not a derivable fact from
    // the sort order, so it must be gated on the CSR flag.
    if (!nodeEntry->isCsr()) {
        return op;
    }
    // Any mutation of the node table invalidates the CSR invariant, so disregard the
    // optimization if the table has been mutated since the CSR declaration.
    auto* table = storage::StorageManager::Get(*_context)->getTable(tableID);
    if (!table || table->getChangeEpoch() != nodeEntry->getCsrChangeEpoch()) {
        return op;
    }
    auto nodeKey = boundNode->tryGetPrimaryKey(tableID);
    if (!nodeKey) {
        return op;
    }
    auto* scan = current->getChild(0).get();
    if (scan->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return op;
    }
    auto& scanNode = scan->constCast<LogicalScanNodeTable>();
    offset_t offset = INVALID_OFFSET;
    if (filter) {
        if (scanNode.getScanType() != LogicalScanNodeTableType::SCAN ||
            !getPrimaryKeyOffsetPredicate(*filter->getPredicate(), *boundNode, offset)) {
            return op;
        }
    } else {
        if (scanNode.getScanType() != LogicalScanNodeTableType::PRIMARY_KEY_SCAN ||
            scanNode.getExtraInfo() == nullptr) {
            return op;
        }
        auto& primaryKeyScanInfo = scanNode.getExtraInfo()->constCast<PrimaryKeyScanInfo>();
        if (primaryKeyScanInfo.isRange || !primaryKeyScanInfo.key ||
            !literalToOffset(*primaryKeyScanInfo.key, offset)) {
            return op;
        }
    }
    for (auto& property : scanNode.getProperties()) {
        if (!(*property == *nodeKey)) {
            return op;
        }
    }
    std::vector<table_id_t> relTableIDs;
    RelGroupCatalogEntry* relGroupEntry = nullptr;
    if (!relTablesForExtend(extend, relTableIDs, relGroupEntry)) {
        return op;
    }
    auto countExpr = op->constCast<LogicalAggregate>().getAggregates()[0];
    auto result =
        std::make_shared<LogicalRelDegreeTable>(relGroupEntry, std::move(relTableIDs), boundNode,
            extend.getDirection(), RelDegreeTableMode::OFFSET_COUNT, nodeKey, countExpr, 1, offset);
    result->computeFlatSchema();
    return result;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteActiveBoundCount(
    std::shared_ptr<LogicalOperator> op) {
    auto* current = op->getChild(0).get();
    while (current->getOperatorType() == LogicalOperatorType::PROJECTION) {
        current = current->getChild(0).get();
    }
    if (current->getOperatorType() != LogicalOperatorType::EXTEND) {
        return op;
    }
    auto& extend = current->constCast<LogicalExtend>();
    auto boundNode = extend.getBoundNode();
    if (boundNode->isMultiLabeled()) {
        return op;
    }
    auto boundKey = boundNode->tryGetPrimaryKey(boundNode->getTableIDs()[0]);
    // The binder turns COUNT(DISTINCT u.key) into COUNT(DISTINCT u._ID) when the key is indexed.
    if (!boundKey || !(isDistinctCountNodeKey(op.get(), boundKey) ||
                         isDistinctCountNodeKey(op.get(), boundNode->getInternalID()))) {
        return op;
    }
    if (!extend.getProperties().empty()) {
        return op;
    }
    auto* scan = current->getChild(0).get();
    if (scan->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return op;
    }
    auto& scanNode = scan->constCast<LogicalScanNodeTable>();
    if (!isUnrestrictedScan(scanNode)) {
        return op;
    }
    for (auto& property : scanNode.getProperties()) {
        if (!(*property == *boundKey)) {
            return op;
        }
    }
    std::vector<table_id_t> relTableIDs;
    RelGroupCatalogEntry* relGroupEntry = nullptr;
    if (!relTablesForExtend(extend, relTableIDs, relGroupEntry)) {
        return op;
    }
    auto countExpr = op->constCast<LogicalAggregate>().getAggregates()[0];
    auto result =
        std::make_shared<LogicalRelDegreeTable>(relGroupEntry, std::move(relTableIDs), boundNode,
            extend.getDirection(), RelDegreeTableMode::ACTIVE_BOUND_COUNT, boundKey, countExpr, 1);
    result->computeFlatSchema();
    return result;
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::visitOrderByReplace(
    std::shared_ptr<LogicalOperator> op) {
    return tryRewriteDegreeTopK(op);
}

std::shared_ptr<LogicalOperator> CountRelTableOptimizer::tryRewriteDegreeTopK(
    std::shared_ptr<LogicalOperator> op) {
    auto& orderBy = op->constCast<LogicalOrderBy>();
    if (!orderBy.hasLimitNum() || orderBy.hasSkipNum() ||
        !ExpressionUtil::canEvaluateAsLiteral(*orderBy.getLimitNum()) ||
        orderBy.getExpressionsToOrderBy().size() != 1 || orderBy.getIsAscOrders().size() != 1 ||
        orderBy.getIsAscOrders()[0]) {
        return op;
    }
    const auto limit = ExpressionUtil::evaluateAsSkipLimit(*orderBy.getLimitNum());
    auto* current = op->getChild(0).get();
    while (current->getOperatorType() == LogicalOperatorType::PROJECTION) {
        current = current->getChild(0).get();
    }
    if (current->getOperatorType() != LogicalOperatorType::AGGREGATE) {
        return op;
    }
    auto& aggregate = current->constCast<LogicalAggregate>();
    if (aggregate.getKeys().size() != 1 || aggregate.getAggregates().size() != 1 ||
        aggregate.getDependentKeys().size() != 0 ||
        !(*orderBy.getExpressionsToOrderBy()[0] == *aggregate.getAggregates()[0])) {
        return op;
    }
    auto nodeKey = aggregate.getKeys()[0];
    auto* aggregateChild = current->getChild(0).get();
    while (aggregateChild->getOperatorType() == LogicalOperatorType::PROJECTION) {
        aggregateChild = aggregateChild->getChild(0).get();
    }
    if (aggregateChild->getOperatorType() != LogicalOperatorType::EXTEND) {
        return op;
    }
    auto& extend = aggregateChild->constCast<LogicalExtend>();
    auto boundNode = extend.getBoundNode();
    if (boundNode->isMultiLabeled() || boundNode->getNumEntries() != 1) {
        return op;
    }
    auto boundKey = boundNode->tryGetPrimaryKey(boundNode->getTableIDs()[0]);
    if (!boundKey || !(*nodeKey == *boundKey) || !isCountNbr(current, *extend.getNbrNode()) ||
        !extend.getProperties().empty()) {
        return op;
    }
    // TOP_K_DEGREES writes raw storage offsets as the group key, so it is only valid when
    // primary_key == rowid is explicitly declared (CSR) and unmutated since declaration.
    // Without this gate a STRING pk segfaults in writeNodeKey and a non-contiguous INT pk
    // silently returns offsets instead of key values (see #1031).
    {
        auto tableID = boundNode->getTableIDs()[0];
        auto* nodeEntry = boundNode->getEntry(0)->ptrCast<NodeTableCatalogEntry>();
        if (!nodeEntry->isCsr()) {
            return op;
        }
        auto* table = storage::StorageManager::Get(*_context)->getTable(tableID);
        if (!table || table->getChangeEpoch() != nodeEntry->getCsrChangeEpoch()) {
            return op;
        }
        // Exhaustive per #935: no `default:` so -Wswitch fails the build when a new
        // PhysicalTypeID is added, forcing a conscious allow/reject decision here.
        switch (nodeKey->getDataType().getPhysicalType()) {
        case PhysicalTypeID::INT8:
        case PhysicalTypeID::INT16:
        case PhysicalTypeID::INT32:
        case PhysicalTypeID::INT64:
        case PhysicalTypeID::UINT8:
        case PhysicalTypeID::UINT16:
        case PhysicalTypeID::UINT32:
        case PhysicalTypeID::UINT64:
        case PhysicalTypeID::INT128:
        case PhysicalTypeID::UINT128:
            break;
        case PhysicalTypeID::ANY:
        case PhysicalTypeID::BOOL:
        case PhysicalTypeID::DOUBLE:
        case PhysicalTypeID::FLOAT:
        case PhysicalTypeID::INTERVAL:
        case PhysicalTypeID::INTERNAL_ID:
        case PhysicalTypeID::ALP_EXCEPTION_FLOAT:
        case PhysicalTypeID::ALP_EXCEPTION_DOUBLE:
        case PhysicalTypeID::STRING:
        case PhysicalTypeID::JSON:
        case PhysicalTypeID::LIST:
        case PhysicalTypeID::ARRAY:
        case PhysicalTypeID::STRUCT:
        case PhysicalTypeID::POINTER:
            return op;
        }
    }
    auto* scan = aggregateChild->getChild(0).get();
    if (scan->getOperatorType() != LogicalOperatorType::SCAN_NODE_TABLE) {
        return op;
    }
    auto& scanNode = scan->constCast<LogicalScanNodeTable>();
    if (!isUnrestrictedScan(scanNode)) {
        return op;
    }
    for (auto& property : scanNode.getProperties()) {
        if (!(*property == *nodeKey)) {
            return op;
        }
    }
    std::vector<table_id_t> relTableIDs;
    RelGroupCatalogEntry* relGroupEntry = nullptr;
    if (!relTablesForExtend(extend, relTableIDs, relGroupEntry)) {
        return op;
    }
    auto result = std::make_shared<LogicalRelDegreeTable>(relGroupEntry, std::move(relTableIDs),
        boundNode, extend.getDirection(), RelDegreeTableMode::TOP_K_DEGREES, nodeKey,
        aggregate.getAggregates()[0], limit);
    result->computeFlatSchema();
    return result;
}

} // namespace optimizer
} // namespace lbug
