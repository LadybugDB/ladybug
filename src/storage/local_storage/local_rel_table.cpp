#include "storage/local_storage/local_rel_table.h"

#include <algorithm>
#include <iterator>

#include "common/enums/rel_direction.h"
#include "common/exception/runtime.h"
#include "storage/storage_utils.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

static std::vector<LogicalType> getTypesForLocalRelTable(const RelTable& relTable) {
    const auto directions = relTable.getStorageDirections();
    DASSERT(!directions.empty());
    const auto refDirection = directions[0];
    const auto numStorageCols = relTable.getNumColumns();
    std::vector<LogicalType> types;
    types.reserve(numStorageCols + 1);
    // Prepend src and dst node ID columns; storage column c >= 1 maps to local column c + 1.
    types.push_back(LogicalType::INTERNAL_ID());
    types.push_back(LogicalType::INTERNAL_ID());
    for (column_id_t colID = 1; colID < numStorageCols; ++colID) {
        const auto* col = relTable.getColumn(colID, refDirection);
        types.push_back(col != nullptr ? col->getDataType().copy() : LogicalType::INT64());
    }
    return types;
}

LocalRelTable::LocalRelTable(const catalog::TableCatalogEntry* tableEntry, const Table& table,
    MemoryManager& mm)
    : LocalTable{table}, memoryManager{mm} {
    const auto& relTable = table.cast<RelTable>();
    auto types = getTypesForLocalRelTable(relTable);
    nullVectors.resize(types.size());
    for (auto col = LOCAL_REL_ID_COLUMN_ID; col < types.size(); ++col) {
        auto vec = std::make_unique<ValueVector>(types[col].copy(), &mm);
        vec->state = DataChunkState::getSingleValueDataChunkState();
        vec->setNull(0, true);
        nullVectors[col] = std::move(vec);
    }
    for (const auto& property : tableEntry->getProperties()) {
        liveColumnIDs.push_back(tableEntry->getColumnID(property.getName()));
    }
    localNodeGroup = std::make_unique<NodeGroup>(mm, 0, false, std::move(types), INVALID_ROW_IDX);
    for (auto relDirection : relTable.getStorageDirections()) {
        directedIndices.emplace_back(relDirection);
    }
}

bool LocalRelTable::insert(Transaction*, TableInsertState& state) {
    const auto& insertState = state.cast<RelTableInsertState>();
    const auto relIDVector = insertState.propertyVectors[0];
    DASSERT(relIDVector->dataType.getPhysicalType() == PhysicalTypeID::INTERNAL_ID);
    const auto numRowsToAppend = relIDVector->state->getSelVector().getSelSize();

    const auto getPosToRead = [](const ValueVector& vector, uint64_t i) -> sel_t {
        const auto& selVector = vector.state->getSelVector();
        if (vector.state->isFlat()) {
            return selVector[0];
        }
        return selVector[i];
    };

    for (auto i = 0u; i < numRowsToAppend; i++) {
        for (auto& directedIndex : directedIndices) {
            const auto& nodeIDVector = insertState.getBoundNodeIDVector(directedIndex.direction);
            const auto nodePos = getPosToRead(nodeIDVector, i);
            if (nodeIDVector.isNull(nodePos)) {
                return false;
            }
        }
    }

    // findMatchingRow and commit rely on each rel ID naming its row; findMatchingRow and delete_
    // also rely on the row lists staying ascending.
    const auto numRowsInLocalTable = localNodeGroup->getNumRows();
    for (auto i = 0u; i < numRowsToAppend; i++) {
        const auto relIDPos = getPosToRead(*relIDVector, i);
        const auto relOffset = StorageConstants::MAX_NUM_ROWS_IN_TABLE + numRowsInLocalTable + i;
        relIDVector->setValue<internalID_t>(relIDPos, internalID_t{relOffset, table.getTableID()});
        relIDVector->setNull(relIDPos, false);
    }

    if (insertState.propertyVectors.size() != liveColumnIDs.size()) {
        throw RuntimeException(std::format("Cannot insert into table {}: its columns changed in "
                                           "this transaction after rows were inserted into it.",
            table.getTableName()));
    }
    std::vector<ValueVector*> insertVectors(localNodeGroup->getDataTypes().size());
    insertVectors[LOCAL_BOUND_NODE_ID_COLUMN_ID] = &insertState.srcNodeIDVector;
    insertVectors[LOCAL_NBR_NODE_ID_COLUMN_ID] = &insertState.dstNodeIDVector;
    for (auto col = LOCAL_REL_ID_COLUMN_ID; col < insertVectors.size(); ++col) {
        insertVectors[col] = nullVectors[col].get();
    }
    for (auto i = 0u; i < liveColumnIDs.size(); i++) {
        const auto localColID = liveColumnIDs[i] + 1;
        DASSERT(localColID < insertVectors.size());
        insertVectors[localColID] = insertState.propertyVectors[i];
    }
    localNodeGroup->append(&DUMMY_TRANSACTION, insertVectors, 0, numRowsToAppend);

    for (auto i = 0u; i < numRowsToAppend; i++) {
        const auto rowToInsert = static_cast<row_idx_t>(numRowsInLocalTable + i);
        for (auto& directedIndex : directedIndices) {
            const auto& nodeIDVector = insertState.getBoundNodeIDVector(directedIndex.direction);
            const auto nodePos = getPosToRead(nodeIDVector, i);
            const auto nodeOffset = nodeIDVector.readNodeOffset(nodePos);
            auto& rows = directedIndex.index[nodeOffset].rows;
            DASSERT(rows.empty() || rows.back() < rowToInsert);
            rows.push_back(rowToInsert);
        }
    }

    return true;
}

// Until commit rewrites them, local rel IDs are MAX_NUM_ROWS_IN_TABLE + local row, and local rows
// never move. A row is bound to the given nodes in every stored direction iff it is in those nodes'
// (ascending) row lists; it is live iff it is also not marked deleted.
static row_idx_t findMatchingRow(const std::vector<const LocalRelRows*>& rowIndicesToCheck,
    offset_t relOffset) {
    if (rowIndicesToCheck.empty() || relOffset < StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
        return INVALID_ROW_IDX;
    }
    const row_idx_t row = relOffset - StorageConstants::MAX_NUM_ROWS_IN_TABLE;
    for (const auto* rowIndex : rowIndicesToCheck) {
        if (!std::binary_search(rowIndex->rows.begin(), rowIndex->rows.end(), row)) {
            return INVALID_ROW_IDX;
        }
    }
    return row;
}

bool LocalRelTable::update(Transaction* transaction, TableUpdateState& state) {
    DASSERT(transaction->isDummy());
    const auto& updateState = state.cast<RelTableUpdateState>();

    std::vector<const LocalRelRows*> rowIndicesToUpdate;
    for (auto& directedIndex : directedIndices) {
        const auto& nodeIDVector = updateState.getBoundNodeIDVector(directedIndex.direction);
        DASSERT(nodeIDVector.state->getSelVector().getSelSize() == 1);
        auto nodePos = nodeIDVector.state->getSelVector()[0];
        if (nodeIDVector.isNull(nodePos)) {
            return false;
        }
        auto nodeOffset = nodeIDVector.readNodeOffset(nodePos);
        auto it = directedIndex.index.find(nodeOffset);
        if (it == directedIndex.index.end()) {
            return false;
        }
        rowIndicesToUpdate.push_back(&it->second);
    }

    const auto relIDPos = updateState.relIDVector.state->getSelVector()[0];
    if (updateState.relIDVector.isNull(relIDPos)) {
        return false;
    }
    const auto relOffset = updateState.relIDVector.readNodeOffset(relIDPos);
    const auto matchedRow = findMatchingRow(rowIndicesToUpdate, relOffset);
    if (matchedRow == INVALID_ROW_IDX || isDeleted(matchedRow)) {
        return false;
    }
    DASSERT(updateState.columnID != NBR_ID_COLUMN_ID);
    localNodeGroup->update(transaction, matchedRow,
        rewriteLocalColumnID(RelDataDirection::FWD /* This is a dummy direction */,
            updateState.columnID),
        updateState.propertyVector, nullptr);
    return true;
}

// Shifting a short list is cheaper than keeping a deleted row in it.
static constexpr row_idx_t MAX_ROWS_TO_ERASE_IN_PLACE = 64;

bool LocalRelTable::delete_(Transaction*, TableDeleteState& state) {
    const auto& deleteState = state.cast<RelTableDeleteState>();

    std::vector<LocalRelRows*> rowIndicesToDeleteFrom;
    std::vector<std::pair<DirectedCSRIndex&, ValueVector&>> directedIndicesAndNodeIDVectors;
    // A forward-only table has only the FWD index, so the BWD position is past the end.
    auto directedIndexPos =
        RelDirectionUtils::relDirectionToKeyIdx(deleteState.detachDeleteDirection);
    if (directedIndexPos < directedIndices.size()) {
        directedIndicesAndNodeIDVectors.emplace_back(directedIndices[directedIndexPos],
            deleteState.srcNodeIDVector);
    }
    auto reverseDirectedIndexPos = RelDirectionUtils::relDirectionToKeyIdx(
        RelDirectionUtils::getOppositeDirection(deleteState.detachDeleteDirection));
    if (reverseDirectedIndexPos < directedIndices.size()) {
        directedIndicesAndNodeIDVectors.emplace_back(directedIndices[reverseDirectedIndexPos],
            deleteState.dstNodeIDVector);
    }
    for (auto& [csrIndex, nodeIDVector] : directedIndicesAndNodeIDVectors) {
        DASSERT(nodeIDVector.state->getSelVector().getSelSize() == 1);
        auto nodePos = nodeIDVector.state->getSelVector()[0];
        if (nodeIDVector.isNull(nodePos)) {
            return false;
        }
        auto nodeOffset = nodeIDVector.readNodeOffset(nodePos);
        DASSERT(csrIndex.index.contains(nodeOffset));
        rowIndicesToDeleteFrom.push_back(&csrIndex.index[nodeOffset]);
    }

    const auto relIDPos = deleteState.relIDVector.state->getSelVector()[0];
    if (deleteState.relIDVector.isNull(relIDPos)) {
        return false;
    }
    const auto relOffset = deleteState.relIDVector.readNodeOffset(relIDPos);
    std::vector<const LocalRelRows*> constRowIndices(rowIndicesToDeleteFrom.begin(),
        rowIndicesToDeleteFrom.end());
    const auto matchedRow = findMatchingRow(constRowIndices, relOffset);
    if (matchedRow == INVALID_ROW_IDX || isDeleted(matchedRow)) {
        return false;
    }

    // A long list keeps the deleted row and needs it marked; a short one erases it in place.
    const auto keepsRow = [](const LocalRelRows* list) {
        return list->rows.size() > MAX_ROWS_TO_ERASE_IN_PLACE;
    };
    if (std::any_of(rowIndicesToDeleteFrom.begin(), rowIndicesToDeleteFrom.end(), keepsRow)) {
        if (matchedRow >= deletedRows.size()) {
            deletedRows.resize(localNodeGroup->getNumRows());
        }
        deletedRows[matchedRow] = true;
    }
    for (auto* rowIndexToDeleteFrom : rowIndicesToDeleteFrom) {
        auto& rows = rowIndexToDeleteFrom->rows;
        if (!keepsRow(rowIndexToDeleteFrom)) {
            DASSERT(rowIndexToDeleteFrom->numDeleted == 0);
            const auto it = std::lower_bound(rows.begin(), rows.end(), matchedRow);
            DASSERT(it != rows.end() && *it == matchedRow);
            rows.erase(it);
        } else if (++rowIndexToDeleteFrom->numDeleted * 2 > rows.size()) {
            removeDeletedRows(*rowIndexToDeleteFrom);
        }
    }
    return true;
}

void LocalRelTable::removeDeletedRows(LocalRelRows& list) const {
    std::erase_if(list.rows, [this](row_idx_t row) { return isDeleted(row); });
    list.numDeleted = 0;
}

void LocalRelTable::removeDeletedRows() {
    if (deletedRows.empty()) {
        return;
    }
    for (auto& directedIndex : directedIndices) {
        for (auto& [_, list] : directedIndex.index) {
            if (list.numDeleted > 0) {
                removeDeletedRows(list);
            }
        }
    }
    deletedRows.clear();
}

void LocalRelTable::remapNodeOffsets(const std::function<offset_t(offset_t)>& remapSrc,
    const std::function<offset_t(offset_t)>& remapDst) {
    if (localNodeGroup != nullptr) {
        for (auto i = 0u; i < localNodeGroup->getNumChunkedGroups(); ++i) {
            auto* chunkedGroup = localNodeGroup->getChunkedNodeGroup(i);
            DASSERT(chunkedGroup != nullptr);
            auto& srcChunk = chunkedGroup->getColumnChunk(LOCAL_BOUND_NODE_ID_COLUMN_ID);
            for (auto rowIdx = 0u; rowIdx < srcChunk.getNumValues(); ++rowIdx) {
                const auto srcOffset = srcChunk.getValue<offset_t>(rowIdx);
                if (srcOffset != INVALID_OFFSET &&
                    srcOffset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                    srcChunk.setValue<offset_t>(remapSrc(srcOffset), rowIdx);
                }
            }
            auto& dstChunk = chunkedGroup->getColumnChunk(LOCAL_NBR_NODE_ID_COLUMN_ID);
            for (auto rowIdx = 0u; rowIdx < dstChunk.getNumValues(); ++rowIdx) {
                const auto dstOffset = dstChunk.getValue<offset_t>(rowIdx);
                if (dstOffset != INVALID_OFFSET &&
                    dstOffset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                    dstChunk.setValue<offset_t>(remapDst(dstOffset), rowIdx);
                }
            }
        }
    }
    for (auto& directedIndex : directedIndices) {
        auto& indexMap = directedIndex.index;
        if (indexMap.empty() ||
            indexMap.rbegin()->first < StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
            continue;
        }
        const auto& remapFn =
            directedIndex.direction == RelDataDirection::FWD ? remapSrc : remapDst;
        std::vector<std::pair<offset_t, LocalRelRows>> remapped;
        auto firstUncommitted = indexMap.lower_bound(StorageConstants::MAX_NUM_ROWS_IN_TABLE);
        for (auto it = firstUncommitted; it != indexMap.end(); ++it) {
            remapped.emplace_back(remapFn(it->first), std::move(it->second));
        }
        indexMap.erase(firstUncommitted, indexMap.end());
        for (auto& [committedOffset, list] : remapped) {
            auto [it, inserted] = indexMap.emplace(committedOffset, std::move(list));
            if (!inserted) {
                auto& existing = it->second;
                existing.rows.insert(existing.rows.end(), list.rows.begin(), list.rows.end());
                existing.numDeleted += list.numDeleted;
                std::sort(existing.rows.begin(), existing.rows.end());
            }
        }
    }
}

bool LocalRelTable::addColumn(TableAddColumnState& addColumnState) {
    liveColumnIDs.push_back(addColumnState.columnID);
    auto vec = std::make_unique<ValueVector>(addColumnState.propertyDefinition.getType().copy(),
        &memoryManager);
    vec->state = DataChunkState::getSingleValueDataChunkState();
    vec->setNull(0, true);
    nullVectors.push_back(std::move(vec));
    localNodeGroup->addColumn(addColumnState, nullptr /* FileHandle */,
        nullptr /* newColumnStats */);
    return true;
}

bool LocalRelTable::checkIfNodeHasRels(ValueVector* srcNodeIDVector,
    RelDataDirection direction) const {
    DASSERT(srcNodeIDVector->state->isFlat());
    const auto nodeIDPos = srcNodeIDVector->state->getSelVector()[0];
    const auto nodeOffset = srcNodeIDVector->getValue<nodeID_t>(nodeIDPos).offset;
    // RelTable::checkIfNodeHasRels throws for BWD on a forward-only table before asking here.
    const auto& directedIndex =
        directedIndices.at(RelDirectionUtils::relDirectionToKeyIdx(direction)).index;
    return (directedIndex.contains(nodeOffset) && !directedIndex.at(nodeOffset).empty());
}

void LocalRelTable::initializeScan(TableScanState& state) {
    auto& relScanState = state.cast<RelTableScanState>();
    DASSERT(relScanState.source == TableScanSource::UNCOMMITTED);
    DASSERT(relScanState.localTableScanState);
    auto& localScanState = *relScanState.localTableScanState;
    localScanState.rowIndices.clear();
    localScanState.nextRowToScan = 0;
}

std::vector<column_id_t> LocalRelTable::rewriteLocalColumnIDs(RelDataDirection direction,
    const std::vector<column_id_t>& columnIDs) {
    std::vector<column_id_t> localColumnIDs;
    localColumnIDs.reserve(columnIDs.size());
    for (auto i = 0u; i < columnIDs.size(); i++) {
        const auto columnID = columnIDs[i];
        localColumnIDs.push_back(rewriteLocalColumnID(direction, columnID));
    }
    return localColumnIDs;
}

column_id_t LocalRelTable::rewriteLocalColumnID(RelDataDirection direction, column_id_t columnID) {
    return columnID == NBR_ID_COLUMN_ID ? direction == RelDataDirection::FWD ?
                                          LOCAL_NBR_NODE_ID_COLUMN_ID :
                                          LOCAL_BOUND_NODE_ID_COLUMN_ID :
                                          columnID + 1;
}

bool LocalRelTable::scan(const Transaction* transaction, TableScanState& state) const {
    auto& relScanState = state.cast<RelTableScanState>();
    DASSERT(relScanState.localTableScanState);
    auto& localScanState = *relScanState.localTableScanState;
    while (true) {
        if (relScanState.currBoundNodeIdx >= relScanState.cachedBoundNodeSelVector.getSelSize()) {
            return false;
        }
        const auto boundNodePos =
            relScanState.cachedBoundNodeSelVector[relScanState.currBoundNodeIdx];
        const auto boundNodeOffset = relScanState.nodeIDVector->readNodeOffset(boundNodePos);
        auto& localCSRIndex =
            directedIndices[RelDirectionUtils::relDirectionToKeyIdx(relScanState.direction)].index;
        if (localScanState.rowIndices.empty() && localCSRIndex.contains(boundNodeOffset)) {
            const auto& list = localCSRIndex.at(boundNodeOffset);
            if (list.numDeleted == 0) {
                localScanState.rowIndices = list.rows;
            } else {
                localScanState.rowIndices.reserve(list.size());
                std::copy_if(list.rows.begin(), list.rows.end(),
                    std::back_inserter(localScanState.rowIndices),
                    [this](row_idx_t row) { return !isDeleted(row); });
            }
            localScanState.nextRowToScan = 0;
            DASSERT(
                std::is_sorted(localScanState.rowIndices.begin(), localScanState.rowIndices.end()));
        }
        DASSERT(localScanState.rowIndices.size() >= localScanState.nextRowToScan);
        const auto numToScan =
            std::min(localScanState.rowIndices.size() - localScanState.nextRowToScan,
                DEFAULT_VECTOR_CAPACITY);
        if (numToScan == 0) {
            relScanState.currBoundNodeIdx++;
            localScanState.nextRowToScan = 0;
            localScanState.rowIndices.clear();
            continue;
        }
        for (auto i = 0u; i < numToScan; i++) {
            localScanState.rowIdxVector->setValue<row_idx_t>(i,
                localScanState.rowIndices[localScanState.nextRowToScan + i]);
        }
        localScanState.outState->setToUnflat();
        localScanState.rowIdxVector->state->getSelVectorUnsafe().setToUnfiltered(numToScan);
        [[maybe_unused]] auto lookupRes =
            localNodeGroup->lookupMultiple(transaction, localScanState);
        localScanState.nextRowToScan += numToScan;
        relScanState.setNodeIDVectorToFlat(
            relScanState.cachedBoundNodeSelVector[relScanState.currBoundNodeIdx]);
        return true;
    }
}

bool LocalRelTable::lookup(const ValueVector& srcNodeIDVector, const ValueVector& dstNodeIDVector,
    const ValueVector& relIDVector, const std::vector<column_id_t>& columnIDs,
    const std::vector<ValueVector*>& outputVectors, sel_t posInOutput) const {
    DASSERT(columnIDs.size() == outputVectors.size());
    DASSERT(relIDVector.state->getSelVector().getSelSize() == 1);
    const auto relIDPos = relIDVector.state->getSelVector()[0];
    if (relIDVector.isNull(relIDPos)) {
        return false;
    }
    std::vector<const LocalRelRows*> rowIndicesToCheck;
    for (const auto& directedIndex : directedIndices) {
        const auto& nodeIDVector =
            directedIndex.direction == RelDataDirection::FWD ? srcNodeIDVector : dstNodeIDVector;
        DASSERT(nodeIDVector.state->getSelVector().getSelSize() == 1);
        const auto nodePos = nodeIDVector.state->getSelVector()[0];
        if (nodeIDVector.isNull(nodePos)) {
            return false;
        }
        const auto nodeOffset = nodeIDVector.readNodeOffset(nodePos);
        const auto it = directedIndex.index.find(nodeOffset);
        if (it == directedIndex.index.end()) {
            return false;
        }
        rowIndicesToCheck.push_back(&it->second);
    }
    const auto relOffset = relIDVector.readNodeOffset(relIDPos);
    const auto matchedRow = findMatchingRow(rowIndicesToCheck, relOffset);
    if (matchedRow == INVALID_ROW_IDX || isDeleted(matchedRow)) {
        return false;
    }
    auto [chunkedGroupIdx, rowInChunkedGroup] =
        StorageUtils::getQuotientRemainder(matchedRow, StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
    auto localColumnIDs = rewriteLocalColumnIDs(RelDataDirection::FWD, columnIDs);
    TableScanState scanState(std::move(localColumnIDs), {});
    scanState.outputVectors = outputVectors;
    scanState.nodeGroupScanState = std::make_unique<NodeGroupScanState>(columnIDs.size());
    const auto* chunkedGroup = localNodeGroup->getChunkedNodeGroup(chunkedGroupIdx);
    DASSERT(chunkedGroup != nullptr);
    return chunkedGroup->lookup(&DUMMY_TRANSACTION, scanState, *scanState.nodeGroupScanState,
        rowInChunkedGroup, posInOutput);
}

} // namespace storage
} // namespace lbug
