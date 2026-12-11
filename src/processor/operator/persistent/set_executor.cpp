#include "processor/operator/persistent/set_executor.h"

#include "storage/partition_storage_registry.h"
#include "transaction/transaction.h"

using namespace lbug::common;

namespace lbug {
namespace processor {

void PropertyRefreshInfo::init(const ResultSet& resultSet) {
    idVector = resultSet.getValueVector(idPos).get();
    propertyVector = resultSet.getValueVector(propertyPos).get();
}

void PropertyRefreshInfo::refresh(const PendingSetValueMap& pendingValues) const {
    if (pendingValues.empty()) {
        return;
    }
    auto& idSelVector = idVector->state->getSelVector();
    auto& propSelVector = propertyVector->state->getSelVector();
    bool sameState = (idVector->state == propertyVector->state);
    auto count = sameState ? idSelVector.getSelSize() : 1u;
    for (auto i = 0u; i < count; ++i) {
        auto idPosVal = idSelVector[i];
        if (idVector->isNull(idPosVal)) {
            continue;
        }
        auto entityID = idVector->getValue<internalID_t>(idPosVal);
        auto columnID = singleColumnID;
        if (columnID == INVALID_COLUMN_ID) {
            auto it = tableIDToColumnID.find(entityID.tableID);
            if (it == tableIDToColumnID.end()) {
                continue;
            }
            columnID = it->second;
        }
        if (const auto* pendingVal = pendingValues.find(entityID, columnID)) {
            auto propPosVal = sameState ? idPosVal : propSelVector[0];
            propertyVector->copyFromValue(propPosVal, *pendingVal);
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

void NodeSetExecutor::setNodeID(nodeID_t nodeID) const {
    info.nodeIDVector->setValue(info.nodeIDVector->state->getSelVector()[0], nodeID);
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

static void recordPendingUpdate(ValueVector* idVector, ValueVector* dataVector,
    column_id_t columnID, PendingSetValueMap* pendingValues) {
    if (!pendingValues || columnID == INVALID_COLUMN_ID) {
        return;
    }
    auto& idSelVector = idVector->state->getSelVector();
    DASSERT(idSelVector.getSelSize() == 1);
    auto idPos = idSelVector[0];
    if (idVector->isNull(idPos)) {
        return;
    }
    auto& dataSelVector = dataVector->state->getSelVector();
    DASSERT(dataSelVector.getSelSize() == 1);
    auto entityID = idVector->getValue<internalID_t>(idPos);
    pendingValues->put(entityID, columnID, dataVector->getAsValue(dataSelVector[0]));
}

void SingleLabelNodeSetExecutor::set(ExecutionContext* context, PendingSetValueMap* pendingValues) {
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
    auto* table = tableInfo.table;
    if (!table) {
        auto tableID = info.nodeIDVector->getValue<internalID_t>(nodeIDPos).tableID;
        table = storage::PartitionStorageRegistry::resolveNodeTableByID(context->clientContext,
            tableID);
    }
    info.evaluator->evaluate();
    auto updateState = std::make_unique<storage::NodeTableUpdateState>(tableInfo.columnID,
        *info.nodeIDVector, *info.columnDataVector);
    table->initUpdateState(context->clientContext, *updateState);
    table->update(transaction::Transaction::Get(*context->clientContext), *updateState);
    recordPendingUpdate(info.nodeIDVector, info.columnDataVector, tableInfo.columnID,
        pendingValues);
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.nodeIDVector, info.columnVector, info.columnDataVector);
    }
}

void MultiLabelNodeSetExecutor::set(ExecutionContext* context, PendingSetValueMap* pendingValues) {
    info.evaluator->evaluate();
    auto& nodeIDSelVector = info.nodeIDVector->state->getSelVector();
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    auto nodeIDPos = nodeIDSelVector[0];
    if (info.nodeIDVector->isNull(nodeIDPos)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto& nodeID = info.nodeIDVector->getValue<internalID_t>(nodeIDPos);
    if (!tableInfos.contains(nodeID.tableID)) {
        if (info.columnVectorPos.isValid()) {
            info.columnVector->setNull(info.columnVector->state->getSelVector()[0], true);
        }
        return;
    }
    auto& tableInfo = tableInfos.at(nodeID.tableID);
    auto updateState = std::make_unique<storage::NodeTableUpdateState>(tableInfo.columnID,
        *info.nodeIDVector, *info.columnDataVector);
    tableInfo.table->initUpdateState(context->clientContext, *updateState);
    tableInfo.table->update(transaction::Transaction::Get(*context->clientContext), *updateState);
    recordPendingUpdate(info.nodeIDVector, info.columnDataVector, tableInfo.columnID,
        pendingValues);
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

void RelSetExecutor::setRelID(nodeID_t relID) const {
    info.relIDVector->setValue(info.relIDVector->state->getSelVector()[0], relID);
}

void SingleLabelRelSetExecutor::set(ExecutionContext* context, PendingSetValueMap* pendingValues) {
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
    tableInfo.table->update(transaction::Transaction::Get(*context->clientContext), *updateState);
    recordPendingUpdate(info.relIDVector, info.columnDataVector, tableInfo.columnID, pendingValues);
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.relIDVector, info.columnVector, info.columnDataVector);
    }
}

void MultiLabelRelSetExecutor::set(ExecutionContext* context, PendingSetValueMap* pendingValues) {
    info.evaluator->evaluate();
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
    auto& tableInfo = tableInfos.at(relID.tableID);
    auto updateState = std::make_unique<storage::RelTableUpdateState>(tableInfo.columnID,
        *info.srcNodeIDVector, *info.dstNodeIDVector, *info.relIDVector, *info.columnDataVector);
    tableInfo.table->update(transaction::Transaction::Get(*context->clientContext), *updateState);
    recordPendingUpdate(info.relIDVector, info.columnDataVector, tableInfo.columnID, pendingValues);
    if (info.columnVectorPos.isValid()) {
        writeColumnUpdateResult(info.relIDVector, info.columnVector, info.columnDataVector);
    }
}

} // namespace processor
} // namespace lbug
