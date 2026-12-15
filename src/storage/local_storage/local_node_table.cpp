#include "storage/local_storage/local_node_table.h"

#include <algorithm>

#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/cast.h"
#include "common/exception/message.h"
#include "common/exception/runtime.h"
#include "common/types/types.h"
#include "common/types/value/value.h"
#include "storage/index/hash_index.h"
#include "storage/storage_utils.h"
#include "storage/table/node_table.h"
#include <format>

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

std::vector<LogicalType> LocalNodeTable::getNodeTableColumnTypes(const Table& table) {
    const auto& nodeTable = dynamic_cast_checked<const NodeTable&>(table);
    const auto numCols = nodeTable.getNumColumns();
    std::vector<LogicalType> types;
    types.reserve(numCols);
    for (column_id_t colID = 0; colID < numCols; ++colID) {
        types.push_back(nodeTable.getColumn(colID).getDataType().copy());
    }
    return types;
}

LocalNodeTable::LocalNodeTable(const catalog::TableCatalogEntry* tableEntry, Table& table,
    MemoryManager& mm)
    : LocalTable{table}, startOffset{StorageConstants::MAX_NUM_ROWS_IN_TABLE},
      overflowFileHandle(nullptr),
      nodeGroups{mm, getNodeTableColumnTypes(table), false /*enableCompression*/},
      memoryManager{mm} {
    const auto& nodeTable = dynamic_cast_checked<const NodeTable&>(table);
    const auto numStorageCols = nodeTable.getNumColumns();
    storageColumnIDs.reserve(numStorageCols);
    for (column_id_t colID = 0; colID < numStorageCols; ++colID) {
        storageColumnIDs.push_back(colID);
    }
    for (auto& property : tableEntry->getProperties()) {
        liveColumnIDs.push_back(tableEntry->getColumnID(property.getName()));
    }
    initNullVectors(table, mm);
    initLocalHashIndex(mm);
}

void LocalNodeTable::initNullVectors(const Table& table, MemoryManager& mm) {
    const auto& nodeTable = dynamic_cast_checked<const NodeTable&>(table);
    const auto numCols = nodeTable.getNumColumns();
    nullVectors.clear();
    nullVectors.reserve(numCols);
    for (column_id_t colID = 0; colID < numCols; ++colID) {
        auto vec =
            std::make_unique<ValueVector>(nodeTable.getColumn(colID).getDataType().copy(), &mm);
        vec->state = DataChunkState::getSingleValueDataChunkState();
        vec->setNull(0, true);
        nullVectors.push_back(std::move(vec));
    }
}

void LocalNodeTable::initLocalHashIndex(MemoryManager& mm) {
    auto& nodeTable = dynamic_cast_checked<const NodeTable&>(table);
    overflowFile = std::make_unique<InMemOverflowFile>(mm);
    overflowFileHandle = overflowFile->addHandle();
    hashIndex = std::make_unique<LocalHashIndex>(mm,
        nodeTable.getColumn(nodeTable.getPKColumnID()).getDataType().getPhysicalType(),
        overflowFileHandle);
}

bool LocalNodeTable::isVisible(const Transaction* transaction, offset_t offset) const {
    if (offset < startOffset) {
        throw RuntimeException(
            "Primary-key index contains an invalid local node offset. Please drop and rebuild "
            "the _PK index.");
    }
    auto [nodeGroupIdx, offsetInGroup] =
        StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset - startOffset);
    auto* nodeGroup = nodeGroups.getNodeGroup(nodeGroupIdx, true /*mayOutOfBound*/);
    if (nodeGroup == nullptr || offsetInGroup >= nodeGroup->getNumRows()) {
        throw RuntimeException(
            "Primary-key index contains an invalid local node offset. Please drop and rebuild "
            "the _PK index.");
    }
    if (nodeGroup->isDeleted(transaction, offsetInGroup)) {
        return false;
    }
    return nodeGroup->isInserted(transaction, offsetInGroup);
}

offset_t LocalNodeTable::validateUniquenessConstraint(const Transaction* transaction,
    const ValueVector& pkVector) const {
    DASSERT(pkVector.state->getSelVector().getSelSize() == 1);
    return hashIndex->lookup(pkVector,
        [&](offset_t offset_) { return isVisible(transaction, offset_); });
}

// The vectors follow the current table entry, the columns the entry this table was built from;
// they differ after a DROP later in the transaction.
void LocalNodeTable::checkPropertyVectors(const std::vector<ValueVector*>& propertyVectors) const {
    if (propertyVectors.size() != liveColumnIDs.size()) {
        throw RuntimeException(std::format("Cannot insert into table {}: its columns changed in "
                                           "this transaction after rows were inserted into it.",
            table.getTableName()));
    }
}

bool LocalNodeTable::insert(Transaction* transaction, TableInsertState& insertState) {
    auto& nodeInsertState = insertState.constCast<NodeTableInsertState>();
    checkPropertyVectors(insertState.propertyVectors);
    const auto nodeOffset = startOffset + nodeGroups.getNumTotalRows();
    DASSERT(nodeInsertState.pkVector.state->getSelVector().getSelSize() == 1);
    if (!hashIndex->insert(nodeInsertState.pkVector, nodeOffset,
            [&](offset_t offset) { return isVisible(transaction, offset); })) {
        const auto val =
            nodeInsertState.pkVector.getAsValue(nodeInsertState.pkVector.state->getSelVector()[0]);
        throw RuntimeException(ExceptionMessage::duplicatePKException(val->toString()));
    }
    const auto nodeIDPos =
        nodeInsertState.nodeIDVector.state->getSelVector().getSelectedPositions()[0];
    nodeInsertState.nodeIDVector.setValue(nodeIDPos, internalID_t{nodeOffset, table.getTableID()});
    std::vector<ValueVector*> fullVectors(storageColumnIDs.size());
    for (auto colID = 0u; colID < storageColumnIDs.size(); ++colID) {
        fullVectors[colID] = nullVectors[colID].get();
    }
    for (auto i = 0u; i < liveColumnIDs.size(); ++i) {
        DASSERT(liveColumnIDs[i] < fullVectors.size());
        fullVectors[liveColumnIDs[i]] = insertState.propertyVectors[i];
    }
    nodeGroups.append(&DUMMY_TRANSACTION, fullVectors);
    return true;
}

bool LocalNodeTable::update(Transaction* transaction, TableUpdateState& updateState) {
    DASSERT(transaction->isDummy());
    const auto& nodeUpdateState = updateState.cast<NodeTableUpdateState>();
    DASSERT(nodeUpdateState.nodeIDVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeUpdateState.nodeIDVector.state->getSelVector()[0];
    const auto offset = nodeUpdateState.nodeIDVector.readNodeOffset(pos);
    DASSERT(nodeUpdateState.columnID != table.cast<NodeTable>().getPKColumnID());
    DASSERT(offset >= startOffset);
    const auto [nodeGroupIdx, rowIdxInGroup] =
        StorageUtils::getQuotientRemainder(offset - startOffset, StorageConfig::NODE_GROUP_SIZE);
    const auto nodeGroup = nodeGroups.getNodeGroup(nodeGroupIdx);
    if (nodeGroup->isDeleted(transaction, rowIdxInGroup)) {
        return false;
    }
    DASSERT(nodeUpdateState.columnID < storageColumnIDs.size());
    nodeGroup->update(transaction, rowIdxInGroup, nodeUpdateState.columnID,
        nodeUpdateState.propertyVector, nullptr);
    return true;
}

bool LocalNodeTable::delete_(Transaction* transaction, TableDeleteState& deleteState) {
    DASSERT(transaction->isDummy());
    const auto& nodeDeleteState = deleteState.cast<NodeTableDeleteState>();
    DASSERT(nodeDeleteState.nodeIDVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeDeleteState.nodeIDVector.state->getSelVector()[0];
    const auto offset = nodeDeleteState.nodeIDVector.readNodeOffset(pos);
    DASSERT(offset >= startOffset);
    hashIndex->delete_(nodeDeleteState.pkVector);
    const auto [nodeGroupIdx, rowIdxInGroup] =
        StorageUtils::getQuotientRemainder(offset - startOffset, StorageConfig::NODE_GROUP_SIZE);
    const auto nodeGroup = nodeGroups.getNodeGroup(nodeGroupIdx);
    return nodeGroup->delete_(transaction, rowIdxInGroup);
}

column_id_t LocalNodeTable::getPropertyVectorIdx(column_id_t storageColumnID) const {
    const auto it = std::find(liveColumnIDs.begin(), liveColumnIDs.end(), storageColumnID);
    if (it == liveColumnIDs.end()) {
        throw RuntimeException(
            std::format("An index on table {} refers to column {}, which the "
                        "table no longer has. Please drop and rebuild the index.",
                table.getTableName(), storageColumnID));
    }
    return static_cast<column_id_t>(std::distance(liveColumnIDs.begin(), it));
}

void LocalNodeTable::checkColumns(const std::vector<column_id_t>& storageColIDs) const {
    for (const auto columnID : storageColIDs) {
        getPropertyVectorIdx(columnID);
    }
}

bool LocalNodeTable::addColumn(TableAddColumnState& addColumnState) {
    const auto newColID = static_cast<column_id_t>(storageColumnIDs.size());
    storageColumnIDs.push_back(newColID);
    liveColumnIDs.push_back(addColumnState.columnID);
    auto vec = std::make_unique<ValueVector>(addColumnState.propertyDefinition.getType().copy(),
        &memoryManager);
    vec->state = DataChunkState::getSingleValueDataChunkState();
    vec->setNull(0, true);
    nullVectors.push_back(std::move(vec));
    nodeGroups.addColumn(addColumnState);
    if (addColumnState.columnID < newColID) {
        // A prior rolled-back ADD left an inactive storage column behind at
        // addColumnState.columnID; move the freshly populated default column into that slot so
        // reads, updates, stats, and commits for this property all see the new column.
        nodeGroups.swapColumns(addColumnState.columnID, newColID);
        std::swap(nullVectors[addColumnState.columnID], nullVectors[newColID]);
    }
    return true;
}

void LocalNodeTable::clear(MemoryManager& mm) {
    auto& nodeTable = dynamic_cast_checked<const NodeTable&>(table);
    hashIndex = std::make_unique<LocalHashIndex>(mm,
        nodeTable.getColumn(nodeTable.getPKColumnID()).getDataType().getPhysicalType(),
        overflowFileHandle);
    nodeGroups.clear();
    // Keep the ID mapping parallel to the local columns: an emptied table has no columns.
    liveColumnIDs.clear();
    storageColumnIDs.clear();
    nullVectors.clear();
}

bool LocalNodeTable::lookupPK(const Transaction* transaction, const ValueVector* keyVector,
    sel_t pos, offset_t& result) const {
    result = hashIndex->lookup(*keyVector, pos,
        [&](offset_t offset) { return isVisible(transaction, offset); });
    return result != INVALID_OFFSET;
}

} // namespace storage
} // namespace lbug
