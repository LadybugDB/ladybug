#include "processor/operator/persistent/set_executor.h"

#include "common/constants.h"
#include "main/client_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "transaction/transaction.h"

using namespace lbug::common;

namespace lbug {
namespace processor {

void StoragePropertyRefreshInfo::init(const ResultSet& resultSet) {
    idVector = resultSet.getValueVector(idPos).get();
    propertyVector = resultSet.getValueVector(propertyPos).get();
    if (isRel) {
        srcNodeIDVector = resultSet.getValueVector(srcNodeIDPos).get();
        dstNodeIDVector = resultSet.getValueVector(dstNodeIDPos).get();
    }
}

column_id_t StoragePropertyRefreshInfo::resolveColumnID(table_id_t tableID) const {
    if (singleColumnID != INVALID_COLUMN_ID) {
        return singleColumnID;
    }
    auto it = tableIDToColumnID.find(tableID);
    return it == tableIDToColumnID.end() ? INVALID_COLUMN_ID : it->second;
}

static bool isSimpleFixedType(const LogicalType& type) {
    switch (type.getPhysicalType()) {
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::LIST:
    case PhysicalTypeID::ARRAY:
    case PhysicalTypeID::STRUCT:
        return false;
    default:
        return true;
    }
}

static bool lookupSingleNodeColumn(transaction::Transaction* transaction,
    storage::MemoryManager* mm, storage::NodeTable* table, internalID_t nodeID,
    column_id_t columnID, ValueVector* outputVector, sel_t targetPos, bool directWrite) {
    auto singleState = DataChunkState::getSingleValueDataChunkState();
    ValueVector singleNodeIDVec(LogicalType::INTERNAL_ID(), mm, singleState);
    singleNodeIDVec.setValue<nodeID_t>(0, nodeID);
    if (directWrite && isSimpleFixedType(outputVector->dataType)) {
        storage::NodeTableScanState scanState(&singleNodeIDVec, {outputVector}, singleState);
        scanState.setToTable(transaction, table, {columnID}, {});
        table->initScanState(transaction, scanState, nodeID.tableID, nodeID.offset);
        return table->lookup(transaction, scanState);
    }
    ValueVector tempVec(outputVector->dataType.copy(), mm, singleState);
    storage::NodeTableScanState scanState(&singleNodeIDVec, {&tempVec}, singleState);
    scanState.setToTable(transaction, table, {columnID}, {});
    table->initScanState(transaction, scanState, nodeID.tableID, nodeID.offset);
    if (!table->lookup(transaction, scanState)) {
        return false;
    }
    if (directWrite) {
        outputVector->resetAuxiliaryBuffer();
    }
    outputVector->copyFromVectorData(targetPos, &tempVec, 0);
    return true;
}

static bool lookupSingleRelColumn(transaction::Transaction* transaction, storage::MemoryManager* mm,
    storage::RelTable* table, internalID_t srcNodeID, internalID_t dstNodeID, internalID_t relID,
    column_id_t columnID, ValueVector* outputVector, sel_t targetPos, bool directWrite) {
    auto singleState = DataChunkState::getSingleValueDataChunkState();
    ValueVector singleSrcVec(LogicalType::INTERNAL_ID(), mm, singleState);
    ValueVector singleDstVec(LogicalType::INTERNAL_ID(), mm, singleState);
    ValueVector singleRelVec(LogicalType::INTERNAL_ID(), mm, singleState);
    singleSrcVec.setValue<nodeID_t>(0, srcNodeID);
    singleDstVec.setValue<nodeID_t>(0, dstNodeID);
    singleRelVec.setValue<nodeID_t>(0, relID);
    if (directWrite && isSimpleFixedType(outputVector->dataType)) {
        return table->lookup(transaction, singleSrcVec, singleDstVec, singleRelVec, {columnID},
            {outputVector}, 0);
    }
    ValueVector tempVec(outputVector->dataType.copy(), mm, singleState);
    if (!table->lookup(transaction, singleSrcVec, singleDstVec, singleRelVec, {columnID},
            {&tempVec}, 0)) {
        return false;
    }
    if (directWrite) {
        outputVector->resetAuxiliaryBuffer();
    }
    outputVector->copyFromVectorData(targetPos, &tempVec, 0);
    return true;
}

void StoragePropertyRefreshInfo::refresh(ExecutionContext* context,
    const DirtyColumnTracker& dirtyColumns) const {
    if (dirtyColumns.empty()) {
        return;
    }
    if (isRel) {
        refreshRel(context, dirtyColumns);
    } else {
        refreshNode(context, dirtyColumns);
    }
}

void StoragePropertyRefreshInfo::refreshNode(ExecutionContext* context,
    const DirtyColumnTracker& dirtyColumns) const {
    auto& idSelVector = idVector->state->getSelVector();
    auto& propSelVector = propertyVector->state->getSelVector();
    bool sameState = (idVector->state == propertyVector->state);
    auto count = sameState ? idSelVector.getSelSize() : 1u;
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    auto* mm = storage::MemoryManager::Get(*context->clientContext);
    const bool directWrite = !sameState || count == 1;
    for (auto i = 0u; i < count; ++i) {
        auto idPosVal = idSelVector[i];
        if (idVector->isNull(idPosVal)) {
            continue;
        }
        auto nodeID = idVector->getValue<internalID_t>(idPosVal);
        auto columnID = resolveColumnID(nodeID.tableID);
        if (columnID == INVALID_COLUMN_ID || !dirtyColumns.isDirty(nodeID.tableID, columnID)) {
            continue;
        }
        storage::NodeTable* table = nullptr;
        if (auto it = tableIDToNodeTable.find(nodeID.tableID); it != tableIDToNodeTable.end()) {
            table = it->second;
        } else {
            table = storage::PartitionStorageRegistry::resolveNodeTableByID(context->clientContext,
                nodeID.tableID);
        }
        if (table == nullptr) {
            continue;
        }
        auto propPosVal = sameState ? idPosVal : propSelVector[0];
        lookupSingleNodeColumn(transaction, mm, table, nodeID, columnID, propertyVector, propPosVal,
            directWrite && propSelVector.getSelSize() == 1);
    }
}

void StoragePropertyRefreshInfo::refreshRel(ExecutionContext* context,
    const DirtyColumnTracker& dirtyColumns) const {
    auto& idSelVector = idVector->state->getSelVector();
    auto& propSelVector = propertyVector->state->getSelVector();
    bool sameState = (idVector->state == propertyVector->state);
    auto count = sameState ? idSelVector.getSelSize() : 1u;
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    auto* mm = storage::MemoryManager::Get(*context->clientContext);
    auto* sm = storage::StorageManager::Get(*context->clientContext);
    const bool directWrite = !sameState || count == 1;
    for (auto i = 0u; i < count; ++i) {
        auto idPosVal = idSelVector[i];
        if (idVector->isNull(idPosVal)) {
            continue;
        }
        auto srcPosVal = srcNodeIDVector->state->isFlat() ?
                             srcNodeIDVector->state->getSelVector()[0] :
                             srcNodeIDVector->state->getSelVector()[i];
        auto dstPosVal = dstNodeIDVector->state->isFlat() ?
                             dstNodeIDVector->state->getSelVector()[0] :
                             dstNodeIDVector->state->getSelVector()[i];
        if (srcNodeIDVector->isNull(srcPosVal) || dstNodeIDVector->isNull(dstPosVal)) {
            continue;
        }
        auto relID = idVector->getValue<internalID_t>(idPosVal);
        auto columnID = resolveColumnID(relID.tableID);
        if (columnID == INVALID_COLUMN_ID || !dirtyColumns.isDirty(relID.tableID, columnID)) {
            continue;
        }
        storage::RelTable* table = nullptr;
        if (auto it = tableIDToRelTable.find(relID.tableID); it != tableIDToRelTable.end()) {
            table = it->second;
        } else {
            table = sm->getTable(relID.tableID)->ptrCast<storage::RelTable>();
        }
        if (table == nullptr) {
            continue;
        }
        auto srcNodeID = srcNodeIDVector->getValue<internalID_t>(srcPosVal);
        auto dstNodeID = dstNodeIDVector->getValue<internalID_t>(dstPosVal);
        auto propPosVal = sameState ? idPosVal : propSelVector[0];
        lookupSingleRelColumn(transaction, mm, table, srcNodeID, dstNodeID, relID, columnID,
            propertyVector, propPosVal, directWrite && propSelVector.getSelSize() == 1);
    }
}

void PathPropertyRefreshInfo::init(const ResultSet& resultSet) {
    pathVector = resultSet.getValueVector(pathPos).get();
    pathNodesVector = StructVector::getFieldVectorRaw(*pathVector, InternalKeyword::NODES);
    pathRelsVector = StructVector::getFieldVectorRaw(*pathVector, InternalKeyword::RELS);
    nodesDataVector = ListVector::getDataVector(pathNodesVector);
    relsDataVector = ListVector::getDataVector(pathRelsVector);
    pathNodeIDsDataVector = StructVector::getFieldVectorRaw(*nodesDataVector, InternalKeyword::ID);
    pathRelIDsDataVector = StructVector::getFieldVectorRaw(*relsDataVector, InternalKeyword::ID);
    pathRelSrcIDsDataVector =
        StructVector::getFieldVectorRaw(*relsDataVector, InternalKeyword::SRC);
    pathRelDstIDsDataVector =
        StructVector::getFieldVectorRaw(*relsDataVector, InternalKeyword::DST);
}

void PathPropertyRefreshInfo::refresh(ExecutionContext* context,
    const DirtyColumnTracker& dirtyColumns) const {
    if (dirtyColumns.empty()) {
        return;
    }
    bool hasDirtyNode = false;
    for (const auto& [tableID, fields] : nodeTableFields) {
        for (const auto& mapping : fields) {
            if (dirtyColumns.isDirty(tableID, mapping.columnID)) {
                hasDirtyNode = true;
                break;
            }
        }
        if (hasDirtyNode) {
            break;
        }
    }
    bool hasDirtyRel = false;
    for (const auto& [tableID, fields] : relTableFields) {
        for (const auto& mapping : fields) {
            if (dirtyColumns.isDirty(tableID, mapping.columnID)) {
                hasDirtyRel = true;
                break;
            }
        }
        if (hasDirtyRel) {
            break;
        }
    }
    if (!hasDirtyNode && !hasDirtyRel) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    auto* mm = storage::MemoryManager::Get(*context->clientContext);
    auto* sm = storage::StorageManager::Get(*context->clientContext);
    auto& pathSelVector = pathVector->state->getSelVector();
    for (auto i = 0u; i < pathSelVector.getSelSize(); ++i) {
        auto pos = pathSelVector[i];
        if (pathVector->isNull(pos)) {
            continue;
        }
        if (hasDirtyNode && !pathNodesVector->isNull(pos)) {
            auto nodesEntry = pathNodesVector->getValue<list_entry_t>(pos);
            for (auto elemIdx = nodesEntry.offset; elemIdx < nodesEntry.offset + nodesEntry.size;
                 ++elemIdx) {
                if (nodesDataVector->isNull(elemIdx) || pathNodeIDsDataVector->isNull(elemIdx)) {
                    continue;
                }
                auto nodeID = pathNodeIDsDataVector->getValue<internalID_t>(elemIdx);
                auto fieldsIt = nodeTableFields.find(nodeID.tableID);
                if (fieldsIt == nodeTableFields.end()) {
                    continue;
                }
                storage::NodeTable* table = nullptr;
                if (auto tIt = tableIDToNodeTable.find(nodeID.tableID);
                    tIt != tableIDToNodeTable.end()) {
                    table = tIt->second;
                } else {
                    table = storage::PartitionStorageRegistry::resolveNodeTableByID(
                        context->clientContext, nodeID.tableID);
                }
                if (table == nullptr) {
                    continue;
                }
                for (const auto& mapping : fieldsIt->second) {
                    if (!dirtyColumns.isDirty(nodeID.tableID, mapping.columnID)) {
                        continue;
                    }
                    auto* fieldVec =
                        StructVector::getFieldVector(nodesDataVector, mapping.fieldIdx).get();
                    lookupSingleNodeColumn(transaction, mm, table, nodeID, mapping.columnID,
                        fieldVec, elemIdx, false /* directWrite */);
                }
            }
        }
        if (hasDirtyRel && !pathRelsVector->isNull(pos)) {
            auto relsEntry = pathRelsVector->getValue<list_entry_t>(pos);
            for (auto elemIdx = relsEntry.offset; elemIdx < relsEntry.offset + relsEntry.size;
                 ++elemIdx) {
                if (relsDataVector->isNull(elemIdx) || pathRelIDsDataVector->isNull(elemIdx) ||
                    pathRelSrcIDsDataVector->isNull(elemIdx) ||
                    pathRelDstIDsDataVector->isNull(elemIdx)) {
                    continue;
                }
                auto relID = pathRelIDsDataVector->getValue<internalID_t>(elemIdx);
                auto fieldsIt = relTableFields.find(relID.tableID);
                if (fieldsIt == relTableFields.end()) {
                    continue;
                }
                storage::RelTable* table = nullptr;
                if (auto tIt = tableIDToRelTable.find(relID.tableID);
                    tIt != tableIDToRelTable.end()) {
                    table = tIt->second;
                } else {
                    table = sm->getTable(relID.tableID)->ptrCast<storage::RelTable>();
                }
                if (table == nullptr) {
                    continue;
                }
                auto srcID = pathRelSrcIDsDataVector->getValue<internalID_t>(elemIdx);
                auto dstID = pathRelDstIDsDataVector->getValue<internalID_t>(elemIdx);
                for (const auto& mapping : fieldsIt->second) {
                    if (!dirtyColumns.isDirty(relID.tableID, mapping.columnID)) {
                        continue;
                    }
                    auto* fieldVec =
                        StructVector::getFieldVector(relsDataVector, mapping.fieldIdx).get();
                    lookupSingleRelColumn(transaction, mm, table, srcID, dstID, relID,
                        mapping.columnID, fieldVec, elemIdx, false /* directWrite */);
                }
            }
        }
    }
}

void NodeSetInfo::init(const ResultSet& resultSet, main::ClientContext* context) {
    nodeIDVector = resultSet.getValueVector(nodeIDPos).get();
    if (columnVectorPos.isValid()) {
        columnVector = resultSet.getValueVector(columnVectorPos).get();
    }
    evaluator->init(resultSet, context);
    columnDataVector = evaluator->resultVector.get();
}

void NodeSetExecutor::init(ResultSet* resultSet, ExecutionContext* context) {
    info.init(*resultSet, context->clientContext);
}

static void writeColumnUpdateResult(ValueVector* idVector, ValueVector* columnVector,
    ValueVector* dataVector) {
    auto& idSelVector = idVector->state->getSelVector();
    auto& columnSelVector = columnVector->state->getSelVector();
    auto& dataSelVector = dataVector->state->getSelVector();
    DASSERT(idSelVector.getSelSize() == 1);
    if (idVector->isNull(idSelVector[0])) { // No update happened.
        return;
    }
    DASSERT(dataSelVector.getSelSize() == 1);
    if (dataVector->isNull(dataSelVector[0])) { // Update to NULL
        columnVector->setNull(columnSelVector[0], true);
        return;
    }
    columnVector->setNull(columnSelVector[0], false);
    columnVector->copyFromVectorData(columnSelVector[0], dataVector, dataSelVector[0]);
}

void SingleLabelNodeSetExecutor::set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns) {
    if (tableInfo.columnID == INVALID_COLUMN_ID) {
        // Not a valid column. Set projected column to null.
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto& nodeIDSelVector = info.nodeIDVector->state->getSelVector();
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    auto nodeIDPos = nodeIDSelVector[0];
    if (info.nodeIDVector->isNull(nodeIDPos)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto nodeID = info.nodeIDVector->getValue<internalID_t>(nodeIDPos);
    auto* table = tableInfo.table;
    if (!table) {
        table = storage::PartitionStorageRegistry::resolveNodeTableByID(context->clientContext,
            nodeID.tableID);
    }
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    info.evaluator->evaluate();
    auto updateState = std::make_unique<storage::NodeTableUpdateState>(tableInfo.columnID,
        *info.nodeIDVector, *info.columnDataVector);
    table->initUpdateState(context->clientContext, *updateState);
    if (!table->tryUpdate(transaction, *updateState)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    if (dirtyColumns != nullptr) {
        dirtyColumns->markDirty(nodeID.tableID, tableInfo.columnID);
    }
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.nodeIDVector, info.columnVector, info.columnDataVector);
    }
}

void MultiLabelNodeSetExecutor::set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns) {
    auto& nodeIDSelVector = info.nodeIDVector->state->getSelVector();
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    auto nodeIDPos = nodeIDSelVector[0];
    if (info.nodeIDVector->isNull(nodeIDPos)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto nodeID = info.nodeIDVector->getValue<internalID_t>(nodeIDPos);
    if (!tableInfos.contains(nodeID.tableID)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto& tableInfo = tableInfos.at(nodeID.tableID);
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    info.evaluator->evaluate();
    auto updateState = std::make_unique<storage::NodeTableUpdateState>(tableInfo.columnID,
        *info.nodeIDVector, *info.columnDataVector);
    tableInfo.table->initUpdateState(context->clientContext, *updateState);
    if (!tableInfo.table->tryUpdate(transaction, *updateState)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    if (dirtyColumns != nullptr) {
        dirtyColumns->markDirty(nodeID.tableID, tableInfo.columnID);
    }
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.nodeIDVector, info.columnVector, info.columnDataVector);
    }
}

void RelSetInfo::init(const ResultSet& resultSet, main::ClientContext* context) {
    srcNodeIDVector = resultSet.getValueVector(srcNodeIDPos).get();
    dstNodeIDVector = resultSet.getValueVector(dstNodeIDPos).get();
    relIDVector = resultSet.getValueVector(relIDPos).get();
    if (columnVectorPos.isValid()) {
        columnVector = resultSet.getValueVector(columnVectorPos).get();
    }
    evaluator->init(resultSet, context);
    columnDataVector = evaluator->resultVector.get();
}

void RelSetExecutor::init(ResultSet* resultSet, ExecutionContext* context) {
    info.init(*resultSet, context->clientContext);
}

void SingleLabelRelSetExecutor::set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns) {
    if (tableInfo.columnID == INVALID_COLUMN_ID) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto& idSelVector = info.relIDVector->state->getSelVector();
    DASSERT(idSelVector.getSelSize() == 1);
    auto relIDPos = idSelVector[0];
    if (info.relIDVector->isNull(relIDPos)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    info.evaluator->evaluate();
    auto updateState = std::make_unique<storage::RelTableUpdateState>(tableInfo.columnID,
        *info.srcNodeIDVector, *info.dstNodeIDVector, *info.relIDVector, *info.columnDataVector);
    if (!tableInfo.table->tryUpdate(transaction::Transaction::Get(*context->clientContext),
            *updateState)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto relID = info.relIDVector->getValue<internalID_t>(relIDPos);
    if (dirtyColumns != nullptr) {
        dirtyColumns->markDirty(relID.tableID, tableInfo.columnID);
    }
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.relIDVector, info.columnVector, info.columnDataVector);
    }
}

void MultiLabelRelSetExecutor::set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns) {
    auto& idSelVector = info.relIDVector->state->getSelVector();
    DASSERT(idSelVector.getSelSize() == 1);
    auto relIDPos = idSelVector[0];
    if (info.relIDVector->isNull(relIDPos)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto relID = info.relIDVector->getValue<internalID_t>(relIDPos);
    if (!tableInfos.contains(relID.tableID)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    info.evaluator->evaluate();
    auto& tableInfo = tableInfos.at(relID.tableID);
    auto updateState = std::make_unique<storage::RelTableUpdateState>(tableInfo.columnID,
        *info.srcNodeIDVector, *info.dstNodeIDVector, *info.relIDVector, *info.columnDataVector);
    if (!tableInfo.table->tryUpdate(transaction::Transaction::Get(*context->clientContext),
            *updateState)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    if (dirtyColumns != nullptr) {
        dirtyColumns->markDirty(relID.tableID, tableInfo.columnID);
    }
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.relIDVector, info.columnVector, info.columnDataVector);
    }
}

} // namespace processor
} // namespace lbug
