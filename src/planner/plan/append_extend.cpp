#include <algorithm>
#include <cmath>
#include <utility>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/constants.h"
#include "common/enums/join_type.h"
#include "main/attached_database.h"
#include "main/database_manager.h"
#include "planner/join_order/cost_model.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/extend/logical_packed_extend.h"
#include "planner/operator/extend/logical_recursive_extend.h"
#include "planner/operator/extend/recursive_join_type.h"
#include "planner/operator/logical_node_label_filter.h"
#include "planner/operator/logical_path_property_probe.h"
#include "planner/planner.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::binder;
using namespace lbug::catalog;
using namespace lbug::transaction;
using namespace lbug::function;

namespace lbug {
namespace planner {

static std::unordered_set<table_id_t> getBoundNodeTableIDSet(const RelExpression& rel,
    ExtendDirection extendDirection) {
    std::unordered_set<table_id_t> result;
    for (auto entry : rel.getEntries()) {
        auto& groupEntry = entry->constCast<RelGroupCatalogEntry>();
        switch (extendDirection) {
        case ExtendDirection::FWD: {
            result.merge(groupEntry.getBoundNodeTableIDSet(RelDataDirection::FWD));
        } break;
        case ExtendDirection::BWD: {
            result.merge(groupEntry.getBoundNodeTableIDSet(RelDataDirection::BWD));
        } break;
        case ExtendDirection::BOTH: {
            result.merge(groupEntry.getBoundNodeTableIDSet(RelDataDirection::FWD));
            result.merge(groupEntry.getBoundNodeTableIDSet(RelDataDirection::BWD));
        } break;
        default:
            UNREACHABLE_CODE;
        }
    }
    return result;
}

static std::unordered_set<table_id_t> getNbrNodeTableIDSet(const RelExpression& rel,
    ExtendDirection extendDirection) {
    std::unordered_set<table_id_t> result;
    for (auto entry : rel.getEntries()) {
        auto& groupEntry = entry->constCast<RelGroupCatalogEntry>();
        switch (extendDirection) {
        case ExtendDirection::FWD: {
            result.merge(groupEntry.getNbrNodeTableIDSet(RelDataDirection::FWD));
        } break;
        case ExtendDirection::BWD: {
            result.merge(groupEntry.getNbrNodeTableIDSet(RelDataDirection::BWD));
        } break;
        case ExtendDirection::BOTH: {
            result.merge(groupEntry.getNbrNodeTableIDSet(RelDataDirection::FWD));
            result.merge(groupEntry.getNbrNodeTableIDSet(RelDataDirection::BWD));
        } break;
        default:
            UNREACHABLE_CODE;
        }
    }
    return result;
}

void Planner::appendNonRecursiveExtend(const std::shared_ptr<NodeExpression>& boundNode,
    const std::shared_ptr<NodeExpression>& nbrNode, const std::shared_ptr<RelExpression>& rel,
    ExtendDirection direction, bool extendFromSource, const expression_vector& properties,
    LogicalPlan& plan) {
    // Filter bound node label if we know some incoming nodes won't have any outgoing rel. This
    // cannot be done at binding time because the pruning is affected by extend direction.
    auto boundNodeTableIDSet = getBoundNodeTableIDSet(*rel, direction);
    if (boundNode->getNumEntries() > boundNodeTableIDSet.size()) {
        appendNodeLabelFilter(boundNode->getInternalID(), boundNodeTableIDSet, plan);
    }
    auto properties_ = properties;
    // Append extend
    auto extend = make_shared<LogicalExtend>(boundNode, nbrNode, rel, direction, extendFromSource,
        properties_, plan.getLastOperator());
    {
        auto* dbManager = main::DatabaseManager::Get(*clientContext);
        for (auto* entry : rel->getEntries()) {
            auto dbName = rel->getDbName(entry);
            if (!dbName.empty()) {
                auto* attachedDB = dbManager->getAttachedDatabase(dbName);
                if (attachedDB != nullptr && attachedDB->ownsCatalog() &&
                    attachedDB->getDBType() != common::ATTACHED_LBUG_DB_TYPE) {
                    extend->setRequireBoundFlatten(true);
                    break;
                }
            }
        }
    }
    extend->computeFactorizedSchema();
    // Update cost & cardinality. The factorized groups stay nested (hence the multiplier
    // below), but the flat output estimate must model fan-out or the DP enumerator ties
    // every extend at its input cardinality and always prefers the smallest seed (e.g. a
    // 1-row PK anchor over a SIP-prunable filtered start whose forward fan-out is huge).
    auto transaction = Transaction::Get(*clientContext);
    const auto extensionRate =
        cardinalityEstimator.getExtensionRate(*rel, *boundNode, direction, transaction);
    const auto outputCardinality =
        cardinalityEstimator.multiply(extensionRate, plan.getLastOperator()->getCardinality());
    // The extend flattens an unflat bound group in its schema without a FLATTEN operator, which
    // would drop that group's multiplier, an earlier hop's fan-out. Carry it into the neighbour
    // group's multiplier, so flat estimates (card * multipliers: FLATTEN, join keys, lookup
    // probes) still count it. A flat bound group's multiplier is already counted, by a FLATTEN
    // or an earlier extend from the same node.
    //
    // Store the input (factorized) cardinality: propagating the flat fan-out as the extend
    // cardinality counts the rate twice (e.g. LSQB Q8's 16k tags x246 fan-out explodes to 976M
    // phantom rows two hops down), which makes DP avoid small SIP-prunable seeds and regressed
    // Q8 755ms -> 1.3s. This hop's fan-out still reaches DP through the extend cost below, so
    // chains with huge fan-out (Q12) keep comparing honestly.
    const auto boundGroup = plan.getSchema()->getGroup(boundNode->getInternalID());
    const auto multiplier =
        boundGroup->isFlat() ? extensionRate : extensionRate * boundGroup->getMultiplier();
    extend->setCardinality(plan.getLastOperator()->getCardinality());
    plan.setCost(CostModel::computeExtendCost(plan, outputCardinality));
    auto group = extend->getSchema()->getGroup(nbrNode->getInternalID());
    group->setMultiplier(multiplier);
    plan.setLastOperator(std::move(extend));
    auto nbrNodeTableIDSet = getNbrNodeTableIDSet(*rel, direction);
    if (nbrNodeTableIDSet.size() > nbrNode->getNumEntries()) {
        appendNodeLabelFilter(nbrNode->getInternalID(), nbrNode->getTableIDsSet(), plan);
    }
}

void Planner::appendPackedExtend(const std::shared_ptr<NodeExpression>& boundNode,
    const std::shared_ptr<NodeExpression>& nbrNode, const std::shared_ptr<RelExpression>& rel,
    ExtendDirection direction, bool extendFromSource, const expression_vector& properties,
    LogicalPlan& plan) {
    auto boundNodeTableIDSet = getBoundNodeTableIDSet(*rel, direction);
    if (boundNode->getNumEntries() > boundNodeTableIDSet.size()) {
        appendNodeLabelFilter(boundNode->getInternalID(), boundNodeTableIDSet, plan);
    }
    auto extend = make_shared<LogicalPackedExtend>(boundNode, nbrNode, rel, direction,
        extendFromSource, properties, plan.getLastOperator());
    extend->computeFactorizedSchema();
    auto transaction = Transaction::Get(*clientContext);
    const auto extensionRate =
        cardinalityEstimator.getExtensionRate(*rel, *boundNode, direction, transaction);
    const auto outputCardinality =
        cardinalityEstimator.multiply(extensionRate, plan.getLastOperator()->getCardinality());
    // Keep the input (factorized) cardinality so downstream flat estimates (card * multiplier)
    // do not count the fan-out twice. Unlike appendNonRecursiveExtend, the bound group stays
    // unflat and keeps its multiplier, so it is not multiplied in here.
    extend->setCardinality(plan.getLastOperator()->getCardinality());
    plan.setCost(CostModel::computeExtendCost(plan, outputCardinality));
    auto group = extend->getSchema()->getGroup(nbrNode->getInternalID());
    group->setMultiplier(extensionRate);
    plan.setLastOperator(std::move(extend));
    auto nbrNodeTableIDSet = getNbrNodeTableIDSet(*rel, direction);
    if (nbrNodeTableIDSet.size() > nbrNode->getNumEntries()) {
        appendNodeLabelFilter(nbrNode->getInternalID(), nbrNode->getTableIDsSet(), plan);
    }
}

void Planner::appendRecursiveExtend(const std::shared_ptr<NodeExpression>& boundNode,
    const std::shared_ptr<NodeExpression>& nbrNode, const std::shared_ptr<RelExpression>& rel,
    ExtendDirection direction, LogicalPlan& plan) {
    // GDS pipeline
    auto recursiveInfo = rel->getRecursiveInfo();
    // Fill bind data with direction information. This can only be decided at planning time.
    auto bindData = recursiveInfo->bindData.get();
    bindData->nodeOutput = nbrNode;
    bindData->nodeInput = boundNode;
    bindData->extendDirection = direction;
    // If we extend from right to left, we need to print path in reverse direction.
    bindData->flipPath = *boundNode == *rel->getRightNode();
    auto resultColumns = recursiveInfo->function->getResultColumns(*bindData);
    auto recursiveExtend = std::make_shared<LogicalRecursiveExtend>(recursiveInfo->function->copy(),
        *recursiveInfo->bindData, resultColumns);
    if (recursiveInfo->nodePredicate != nullptr) {
        auto p = getNodeSemiMaskPlan(SemiMaskTargetType::RECURSIVE_EXTEND_PATH_NODE,
            *recursiveInfo->node, recursiveInfo->nodePredicate);
        recursiveExtend->addChild(p.getLastOperator());
    }
    recursiveExtend->computeFactorizedSchema();
    auto probePlan = LogicalPlan();
    probePlan.setLastOperator(std::move(recursiveExtend));
    // Scan path node property pipeline
    std::shared_ptr<LogicalOperator> pathNodePropertyScanRoot = nullptr;
    if (!recursiveInfo->nodeProjectionList.empty()) {
        auto pathNodePropertyScanPlan = LogicalPlan();
        createPathNodePropertyScanPlan(recursiveInfo->node, recursiveInfo->nodeProjectionList,
            pathNodePropertyScanPlan);
        pathNodePropertyScanRoot = pathNodePropertyScanPlan.getLastOperator();
    }
    // Scan path rel property pipeline
    std::shared_ptr<LogicalOperator> pathRelPropertyScanRoot = nullptr;
    if (!recursiveInfo->relProjectionList.empty()) {
        auto pathRelPropertyScanPlan = LogicalPlan();
        auto relProperties = recursiveInfo->relProjectionList;
        // Foreign-backed rels expose only the foreign columns and carry no
        // internal _ID property expression; look it up defensively so
        // planning a variable-length pattern over attached tables does not
        // throw (local execution still reports the unsupported scan later,
        // and the push-down optimizer replaces the whole subtree anyway).
        if (recursiveInfo->rel->hasPropertyExpression(InternalKeyword::ID)) {
            auto relInternalID = recursiveInfo->rel->getInternalID();
            // On ANY graphs the rel's internal ID is the physical `_id` column, which
            // the binder already kept in relProjectionList: isInternalID() only matches
            // the exact `_ID` spelling, while the case-insensitive property map resolves
            // `_ID` to `_id`. Pushing it again would insert the same unique name twice
            // into the extend schema.
            const auto alreadyProjected =
                std::any_of(relProperties.begin(), relProperties.end(), [&](const auto& property) {
                    return property->getUniqueName() == relInternalID->getUniqueName();
                });
            if (!alreadyProjected) {
                relProperties.push_back(std::move(relInternalID));
            }
        }
        bool extendFromSource = *boundNode == *rel->getSrcNode();
        createPathRelPropertyScanPlan(recursiveInfo->node, recursiveInfo->nodeCopy,
            recursiveInfo->rel, direction, extendFromSource, relProperties,
            pathRelPropertyScanPlan);
        pathRelPropertyScanRoot = pathRelPropertyScanPlan.getLastOperator();
    }
    // Construct path by probing scanned properties
    auto pathPropertyProbe =
        std::make_shared<LogicalPathPropertyProbe>(rel, probePlan.getLastOperator(),
            pathNodePropertyScanRoot, pathRelPropertyScanRoot, RecursiveJoinType::TRACK_PATH);
    pathPropertyProbe->direction = direction;
    pathPropertyProbe->extendFromLeft = *boundNode == *rel->getLeftNode();
    pathPropertyProbe->pathNodeIDs = recursiveInfo->bindData->pathNodeIDsExpr;
    pathPropertyProbe->pathEdgeIDs = recursiveInfo->bindData->pathEdgeIDsExpr;
    pathPropertyProbe->computeFactorizedSchema();
    auto transaction = Transaction::Get(*clientContext);
    auto extensionRate =
        cardinalityEstimator.getExtensionRate(*rel, *boundNode, direction, transaction);
    auto resultCard =
        cardinalityEstimator.multiply(extensionRate, plan.getLastOperator()->getCardinality());
    pathPropertyProbe->setCardinality(resultCard);
    probePlan.setLastOperator(pathPropertyProbe);
    // Recursive execution runs one graph search per bound source node (see
    // RecursiveExtend::executeInternal), so its cost grows with the number of sources, not
    // just the input/output cardinalities. Without a per-source term, seeding from 16k tags
    // looks as cheap as seeding from 70 tag classes whenever the (direction-independent)
    // output estimates tie, even though the former does ~200x more per-source GDS setup
    // work (measured ~0.5ms/source vs ~0.5us/output pair on LDBC SNB SF1, hence the factor).
    probePlan.setCost(plan.getCardinality() * PlannerKnobs::RECURSIVE_EXTEND_SOURCE_COST);

    // Join with input node
    auto joinConditions = expression_vector{boundNode->getInternalID()};
    appendHashJoin(joinConditions, JoinType::INNER, probePlan, plan, plan);
    // Hash join above is joining input node with its properties. So 1-1 match is guaranteed and
    // thus should not change cardinality.
    plan.getLastOperator()->setCardinality(resultCard);
}

void Planner::createPathNodePropertyScanPlan(const std::shared_ptr<NodeExpression>& node,
    const expression_vector& properties, LogicalPlan& plan) {
    appendScanNodeTable(node->getInternalID(), node->getTableIDs(), properties, plan, node.get());
}

void Planner::createPathRelPropertyScanPlan(const std::shared_ptr<NodeExpression>& boundNode,
    const std::shared_ptr<NodeExpression>& nbrNode, const std::shared_ptr<RelExpression>& rel,
    ExtendDirection direction, bool extendFromSource, const expression_vector& properties,
    LogicalPlan& plan) {
    appendScanNodeTable(boundNode->getInternalID(), boundNode->getTableIDs(), {}, plan,
        boundNode.get());
    appendNonRecursiveExtend(boundNode, nbrNode, rel, direction, extendFromSource, properties,
        plan);
    appendProjection(properties, plan);
}

void Planner::appendNodeLabelFilter(std::shared_ptr<Expression> nodeID,
    std::unordered_set<table_id_t> tableIDSet, LogicalPlan& plan) {
    auto filter = std::make_shared<LogicalNodeLabelFilter>(std::move(nodeID), std::move(tableIDSet),
        plan.getLastOperator());
    filter->computeFactorizedSchema();
    plan.setLastOperator(std::move(filter));
}

} // namespace planner
} // namespace lbug
