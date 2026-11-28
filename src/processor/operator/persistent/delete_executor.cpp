#include "processor/operator/persistent/delete_executor.h"

#include <memory>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/assert.h"
#include "common/exception/message.h"
#include "common/vector/value_vector.h"
#include "processor/execution_context.h"
#include "storage/partition_storage_registry.h"
#include "storage/table/rel_table.h"

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace processor {

void NodeDeleteInfo::init(const ResultSet& resultSet) {
    nodeIDVector = resultSet.getValueVector(nodeIDPos).get();
}

NodeTableDeleteInfo NodeTableDeleteInfo::forTable(main::ClientContext* context, table_id_t tableID,
    DataPos pkPos) {
    auto* table = PartitionStorageRegistry::resolveNodeTableByID(context, tableID);
    NodeTableDeleteInfo info{table, {}, {}, pkPos};
    auto* transaction = Transaction::Get(*context);
    for (const auto* entry :
        catalog::Catalog::Get(*context)->getRelGroupEntries(transaction, false)) {
        for (const auto& rel : entry->getRelEntryInfos()) {
            if (rel.nodePair.srcTableID == tableID) {
                info.fwdRelTables.insert(
                    StorageManager::Get(*context)->getTable(rel.oid)->ptrCast<RelTable>());
            }
            if (rel.nodePair.dstTableID == tableID) {
                info.bwdRelTables.insert(
                    StorageManager::Get(*context)->getTable(rel.oid)->ptrCast<RelTable>());
            }
        }
    }
    return info;
}

void NodeTableDeleteInfo::init(const ResultSet& resultSet) {
    pkVector = resultSet.getValueVector(pkPos).get();
}

static void throwDeleteNodeWithConnectedEdgesError(const std::string& tableName,
    offset_t nodeOffset, RelDataDirection direction) {
    throw RuntimeException(ExceptionMessage::violateDeleteNodeWithConnectedEdgesConstraint(
        tableName, std::to_string(nodeOffset), RelDirectionUtils::relDirectionToString(direction)));
}

void NodeTableDeleteInfo::deleteFromRelTable(Transaction* transaction,
    ValueVector* nodeIDVector) const {
    for (auto& relTable : fwdRelTables) {
        relTable->throwIfNodeHasRels(transaction, RelDataDirection::FWD, nodeIDVector,
            throwDeleteNodeWithConnectedEdgesError);
    }
    for (auto& relTable : bwdRelTables) {
        relTable->throwIfNodeHasRels(transaction, RelDataDirection::BWD, nodeIDVector,
            throwDeleteNodeWithConnectedEdgesError);
    }
}

void NodeTableDeleteInfo::detachDeleteFromRelTable(Transaction* transaction,
    RelTableDeleteState* detachDeleteState) const {
    for (auto& relTable : fwdRelTables) {
        detachDeleteState->detachDeleteDirection = RelDataDirection::FWD;
        relTable->detachDelete(transaction, detachDeleteState);
    }
    for (auto& relTable : bwdRelTables) {
        detachDeleteState->detachDeleteDirection = RelDataDirection::BWD;
        relTable->detachDelete(transaction, detachDeleteState);
    }
}

void NodeDeleteExecutor::init(ResultSet* resultSet, ExecutionContext*) {
    info.init(*resultSet);
    if (info.deleteType == DeleteNodeType::DETACH_DELETE) {
        const auto tempSharedState = std::make_shared<DataChunkState>();
        dstNodeIDVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID());
        relIDVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID());
        dstNodeIDVector->setState(tempSharedState);
        relIDVector->setState(tempSharedState);
        detachDeleteState = std::make_unique<RelTableDeleteState>(*info.nodeIDVector,
            *dstNodeIDVector, *relIDVector);
        batchSrcNodeIDVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID());
        batchDstNodeIDVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID());
        batchRelIDVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID());
    }
}

void NodeDeleteExecutor::appendToBatch(internalID_t nodeID) {
    batchNodeIDs.push_back(nodeID);
}

void NodeDeleteExecutor::flushBatch(const std::vector<internalID_t>& nodeIDs,
    ValueVector& srcNodeIDVector, const std::unordered_set<RelTable*>& fwdRelTables,
    const std::unordered_set<RelTable*>& bwdRelTables, Transaction* transaction) {
    if (nodeIDs.empty()) {
        return;
    }
    const auto srcState = std::make_shared<DataChunkState>();
    const auto relState = std::make_shared<DataChunkState>();
    srcNodeIDVector.setState(srcState);
    batchDstNodeIDVector->setState(relState);
    batchRelIDVector->setState(relState);
    srcState->getSelVectorUnsafe().setSelSize(nodeIDs.size());
    for (auto i = 0u; i < nodeIDs.size(); i++) {
        srcNodeIDVector.setValue(i, nodeIDs[i]);
    }
    for (auto& relTable : fwdRelTables) {
        relTable->detachDeleteBatch(transaction, srcNodeIDVector, *batchDstNodeIDVector,
            *batchRelIDVector, RelDataDirection::FWD);
    }
    for (auto& relTable : bwdRelTables) {
        relTable->detachDeleteBatch(transaction, srcNodeIDVector, *batchDstNodeIDVector,
            *batchRelIDVector, RelDataDirection::BWD);
    }
}

void SingleLabelNodeDeleteExecutor::init(ResultSet* resultSet, ExecutionContext* context) {
    NodeDeleteExecutor::init(resultSet, context);
    tableInfo.init(*resultSet);
    constraintHelper = std::make_unique<NodeDeleteConstraintHelper>();
    constraintHelper->init(context->clientContext, tableInfo.table);
    if (!constraintHelper->active()) {
        constraintHelper.reset();
    }
}

void SingleLabelNodeDeleteExecutor::finalize(ExecutionContext* context) {
    // Batch vectors are only allocated for DETACH_DELETE. ProcessorTask::run() executes a
    // copy() of the operator tree while ProcessorTask::finalize() finalizes the ORIGINAL
    // tree, whose executor was never init()ed (vectors null, batch empty). Dereferencing
    // a null vector is UB and aborts under _GLIBCXX_ASSERTIONS (see #1536).
    if (info.deleteType != DeleteNodeType::DETACH_DELETE || !batchSrcNodeIDVector ||
        batchNodeIDs.empty()) {
        return;
    }
    auto transaction = Transaction::Get(*context->clientContext);
    flushBatch(batchNodeIDs, *batchSrcNodeIDVector, tableInfo.fwdRelTables, tableInfo.bwdRelTables,
        transaction);
    batchNodeIDs.clear();
}

void SingleLabelNodeDeleteExecutor::delete_(ExecutionContext* context) {
    DASSERT(tableInfo.pkVector->state == info.nodeIDVector->state);
    NodeTableDeleteState deleteState{*info.nodeIDVector, *tableInfo.pkVector};
    deleteState.constraintHelper = constraintHelper.get();
    auto transaction = Transaction::Get(*context->clientContext);
    if (!tableInfo.table->delete_(transaction, deleteState)) {
        return;
    }
    switch (info.deleteType) {
    case DeleteNodeType::DELETE: {
        tableInfo.deleteFromRelTable(transaction, info.nodeIDVector);
    } break;
    case DeleteNodeType::DETACH_DELETE: {
        const auto& selVector = info.nodeIDVector->state->getSelVector();
        const auto pos = selVector[0];
        if (!info.nodeIDVector->isNull(pos)) {
            appendToBatch(info.nodeIDVector->getValue<internalID_t>(pos));
        }
        if (batchNodeIDs.size() >= BATCH_SIZE) {
            flushBatch(batchNodeIDs, *batchSrcNodeIDVector, tableInfo.fwdRelTables,
                tableInfo.bwdRelTables, transaction);
            batchNodeIDs.clear();
        }
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

void MultiLabelNodeDeleteExecutor::init(ResultSet* resultSet_, ExecutionContext* context) {
    NodeDeleteExecutor::init(resultSet_, context);
    resultSet = resultSet_;
    constraintHelpers.clear();
    for (auto& [tableID, tableInfo] : tableInfos) {
        tableInfo.init(*resultSet);
        auto helper = std::make_unique<NodeDeleteConstraintHelper>();
        helper->init(context->clientContext, tableInfo.table);
        if (helper->active()) {
            constraintHelpers.emplace(tableID, std::move(helper));
        }
    }
}

void MultiLabelNodeDeleteExecutor::finalize(ExecutionContext* context) {
    // Batch vectors are only allocated for DETACH_DELETE. See above (#1536).
    if (info.deleteType != DeleteNodeType::DETACH_DELETE || !batchSrcNodeIDVector ||
        batchNodeIDs.empty()) {
        return;
    }
    auto transaction = Transaction::Get(*context->clientContext);
    table_id_map_t<std::vector<internalID_t>> tableIDToNodeIDs;
    for (const auto nodeID : batchNodeIDs) {
        tableIDToNodeIDs[nodeID.tableID].push_back(nodeID);
    }
    for (auto& [tableID, nodeIDs] : tableIDToNodeIDs) {
        const auto& tableInfo = tableInfos.at(tableID);
        flushBatch(nodeIDs, *batchSrcNodeIDVector, tableInfo.fwdRelTables, tableInfo.bwdRelTables,
            transaction);
    }
    batchNodeIDs.clear();
}

const NodeTableDeleteInfo& MultiLabelNodeDeleteExecutor::resolveTable(ExecutionContext* context,
    table_id_t tableID) {
    if (auto it = tableInfos.find(tableID); it != tableInfos.end()) {
        return it->second;
    }
    auto* client = context->clientContext;
    const auto& child = catalog::Catalog::Get(*client)
                            ->getTableCatalogEntry(Transaction::Get(*client), tableID)
                            ->constCast<catalog::NodeTableCatalogEntry>();
    auto parent = parentPKPositions.find(child.getParentTableID());
    if (!child.isPartitionChild() || parent == parentPKPositions.end()) {
        throw RuntimeException("DELETE encountered a node outside the bound table labels.");
    }
    auto tableInfo = NodeTableDeleteInfo::forTable(client, tableID, parent->second);
    tableInfo.init(*resultSet);
    return tableInfos.emplace(tableID, std::move(tableInfo)).first->second;
}

void MultiLabelNodeDeleteExecutor::delete_(ExecutionContext* context) {
    auto& nodeIDSelVector = info.nodeIDVector->state->getSelVector();
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    const auto pos = nodeIDSelVector[0];
    if (info.nodeIDVector->isNull(pos)) {
        return;
    }
    const auto nodeID = info.nodeIDVector->getValue<internalID_t>(pos);
    const auto& tableInfo = resolveTable(context, nodeID.tableID);
    NodeTableDeleteState deleteState{*info.nodeIDVector, *tableInfo.pkVector};
    if (const auto it = constraintHelpers.find(nodeID.tableID); it != constraintHelpers.end()) {
        deleteState.constraintHelper = it->second.get();
    }
    auto transaction = Transaction::Get(*context->clientContext);
    if (!tableInfo.table->delete_(transaction, deleteState)) {
        return;
    }
    switch (info.deleteType) {
    case DeleteNodeType::DELETE: {
        tableInfo.deleteFromRelTable(transaction, info.nodeIDVector);
    } break;
    case DeleteNodeType::DETACH_DELETE: {
        appendToBatch(nodeID);
        if (batchNodeIDs.size() >= BATCH_SIZE) {
            finalize(context);
        }
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

void RelDeleteInfo::init(const ResultSet& resultSet) {
    srcNodeIDVector = resultSet.getValueVector(srcNodeIDPos).get();
    dstNodeIDVector = resultSet.getValueVector(dstNodeIDPos).get();
    relIDVector = resultSet.getValueVector(relIDPos).get();
}

void RelDeleteExecutor::init(ResultSet* resultSet, ExecutionContext*) {
    info.init(*resultSet);
}

void SingleLabelRelDeleteExecutor::init(ResultSet* resultSet, ExecutionContext* context) {
    RelDeleteExecutor::init(resultSet, context);
    constraintHelper = std::make_unique<RelDeleteConstraintHelper>();
    constraintHelper->init(context->clientContext, table);
    if (!constraintHelper->active()) {
        constraintHelper.reset();
    }
}

void SingleLabelRelDeleteExecutor::delete_(ExecutionContext* context) {
    RelTableDeleteState deleteState{*info.srcNodeIDVector, *info.dstNodeIDVector,
        *info.relIDVector};
    deleteState.constraintHelper = constraintHelper.get();
    table->delete_(Transaction::Get(*context->clientContext), deleteState);
}

void MultiLabelRelDeleteExecutor::init(ResultSet* resultSet, ExecutionContext* context) {
    RelDeleteExecutor::init(resultSet, context);
    constraintHelpers.clear();
    for (auto& [tableID, relTable] : tableIDToTableMap) {
        auto helper = std::make_unique<RelDeleteConstraintHelper>();
        helper->init(context->clientContext, relTable);
        if (helper->active()) {
            constraintHelpers.emplace(tableID, std::move(helper));
        }
    }
}

void MultiLabelRelDeleteExecutor::delete_(ExecutionContext* context) {
    auto& idSelVector = info.relIDVector->state->getSelVector();
    DASSERT(idSelVector.getSelSize() == 1);
    const auto pos = idSelVector[0];
    const auto relID = info.relIDVector->getValue<internalID_t>(pos);
    DASSERT(tableIDToTableMap.contains(relID.tableID));
    auto table = tableIDToTableMap.at(relID.tableID);
    RelTableDeleteState deleteState{*info.srcNodeIDVector, *info.dstNodeIDVector,
        *info.relIDVector};
    if (const auto it = constraintHelpers.find(relID.tableID); it != constraintHelpers.end()) {
        deleteState.constraintHelper = it->second.get();
    }
    table->delete_(Transaction::Get(*context->clientContext), deleteState);
}

} // namespace processor
} // namespace lbug
