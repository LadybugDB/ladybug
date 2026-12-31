#include "storage/table/node_group.h"

#include "common/assert.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/types/types.h"
#include "common/uniq_lock.h"
#include "common/vector/value_vector.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/enums/residency_state.h"
#include "storage/storage_utils.h"
#include "storage/table/chunked_node_group.h"
#include "storage/table/column.h"
#include "storage/table/column_chunk.h"
#include "storage/table/column_chunk_scanner.h"
#include "storage/table/columnar_node_table_base.h"
#include "storage/table/csr_chunked_node_group.h"
#include "storage/table/csr_node_group.h"
#include "storage/table/lazy_segment_scanner.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

row_idx_t NodeGroup::append(const Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, ChunkedNodeGroup& chunkedGroup,
    row_idx_t startRowIdx, row_idx_t numRowsToAppend) {
    DASSERT(numRowsToAppend <= chunkedGroup.getNumRows());
    std::vector<const ColumnChunk*> chunksToAppend(chunkedGroup.getNumColumns());
    for (auto i = 0u; i < chunkedGroup.getNumColumns(); i++) {
        chunksToAppend[i] = &chunkedGroup.getColumnChunk(i);
    }
    return append(transaction, columnIDs, chunksToAppend, startRowIdx, numRowsToAppend);
}

row_idx_t NodeGroup::append(const Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, InMemChunkedNodeGroup& chunkedGroup,
    row_idx_t startRowIdx, row_idx_t numRowsToAppend) {
    DASSERT(numRowsToAppend <= chunkedGroup.getNumRows());
    std::vector<const ColumnChunkData*> chunksToAppend(chunkedGroup.getNumColumns());
    for (auto i = 0u; i < chunkedGroup.getNumColumns(); i++) {
        chunksToAppend[i] = &chunkedGroup.getColumnChunk(i);
    }
    return append(transaction, columnIDs, chunksToAppend, startRowIdx, numRowsToAppend);
}

row_idx_t NodeGroup::append(const Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, std::span<const ColumnChunkData*> chunkedGroup,
    row_idx_t startRowIdx, row_idx_t numRowsToAppend) {
    const auto lock = chunkedGroups.lock();
    const auto numRowsBeforeAppend = getNumRows();
    if (chunkedGroups.isEmpty(lock)) {
        chunkedGroups.appendGroup(lock,
            std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                StorageConfig::CHUNKED_NODE_GROUP_CAPACITY, 0, ResidencyState::IN_MEMORY));
    }
    row_idx_t numRowsAppended = 0u;
    while (numRowsAppended < numRowsToAppend) {
        auto lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        if (!lastChunkedGroup || lastChunkedGroup->isFullOrOnDisk()) {
            chunkedGroups.appendGroup(lock,
                std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                    StorageConfig::CHUNKED_NODE_GROUP_CAPACITY,
                    numRowsBeforeAppend + numRowsAppended, ResidencyState::IN_MEMORY));
        }
        lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        DASSERT(StorageConfig::CHUNKED_NODE_GROUP_CAPACITY >= lastChunkedGroup->getNumRows());
        auto numToCopyIntoChunk =
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY - lastChunkedGroup->getNumRows();
        const auto numToAppendInChunk =
            std::min(numRowsToAppend - numRowsAppended, numToCopyIntoChunk);
        lastChunkedGroup->append(transaction, columnIDs, chunkedGroup,
            numRowsAppended + startRowIdx, numToAppendInChunk);
        numRowsAppended += numToAppendInChunk;
    }
    numRows += numRowsAppended;
    return numRowsBeforeAppend;
}

row_idx_t NodeGroup::append(const Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, std::span<const ColumnChunk*> chunkedGroup,
    row_idx_t startRowIdx, row_idx_t numRowsToAppend) {
    const auto lock = chunkedGroups.lock();
    const auto numRowsBeforeAppend = getNumRows();
    if (chunkedGroups.isEmpty(lock)) {
        chunkedGroups.appendGroup(lock,
            std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                StorageConfig::CHUNKED_NODE_GROUP_CAPACITY, 0, ResidencyState::IN_MEMORY));
    }
    row_idx_t numRowsAppended = 0u;
    while (numRowsAppended < numRowsToAppend) {
        auto lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        if (!lastChunkedGroup || lastChunkedGroup->isFullOrOnDisk()) {
            chunkedGroups.appendGroup(lock,
                std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                    StorageConfig::CHUNKED_NODE_GROUP_CAPACITY,
                    numRowsBeforeAppend + numRowsAppended, ResidencyState::IN_MEMORY));
        }
        lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        DASSERT(StorageConfig::CHUNKED_NODE_GROUP_CAPACITY >= lastChunkedGroup->getNumRows());
        auto numToCopyIntoChunk =
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY - lastChunkedGroup->getNumRows();
        const auto numToAppendInChunk =
            std::min(numRowsToAppend - numRowsAppended, numToCopyIntoChunk);
        lastChunkedGroup->append(transaction, columnIDs, chunkedGroup,
            numRowsAppended + startRowIdx, numToAppendInChunk);
        numRowsAppended += numToAppendInChunk;
    }
    numRows += numRowsAppended;
    return numRowsBeforeAppend;
}

void NodeGroup::append(const Transaction* transaction, const std::vector<ValueVector*>& vectors,
    const row_idx_t startRowIdx, const row_idx_t numRowsToAppend) {
    const auto lock = chunkedGroups.lock();
    const auto numRowsBeforeAppend = getNumRows();
    if (chunkedGroups.isEmpty(lock)) {
        chunkedGroups.appendGroup(lock,
            std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                StorageConfig::CHUNKED_NODE_GROUP_CAPACITY, 0 /*startOffset*/,
                ResidencyState::IN_MEMORY));
    }
    row_idx_t numRowsAppended = 0;
    while (numRowsAppended < numRowsToAppend) {
        auto lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        if (!lastChunkedGroup || lastChunkedGroup->isFullOrOnDisk()) {
            chunkedGroups.appendGroup(lock,
                std::make_unique<ChunkedNodeGroup>(mm, dataTypes, enableCompression,
                    StorageConfig::CHUNKED_NODE_GROUP_CAPACITY,
                    numRowsBeforeAppend + numRowsAppended, ResidencyState::IN_MEMORY));
        }
        lastChunkedGroup = chunkedGroups.getLastGroup(lock);
        const auto numRowsToAppendInGroup = std::min(numRowsToAppend - numRowsAppended,
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY - lastChunkedGroup->getNumRows());
        lastChunkedGroup->append(transaction, vectors, startRowIdx + numRowsAppended,
            numRowsToAppendInGroup);
        numRowsAppended += numRowsToAppendInGroup;
    }
    numRows += numRowsAppended;
}

void NodeGroup::merge(Transaction*, std::unique_ptr<ChunkedNodeGroup> chunkedGroup) {
    DASSERT(chunkedGroup->getNumColumns() == dataTypes.size());
    for (auto i = 0u; i < chunkedGroup->getNumColumns(); i++) {
        DASSERT(chunkedGroup->getColumnChunk(i).getDataType().getPhysicalType() ==
                dataTypes[i].getPhysicalType());
    }
    const auto lock = chunkedGroups.lock();
    numRows += chunkedGroup->getNumRows();
    chunkedGroups.appendGroup(lock, std::move(chunkedGroup));
}

void NodeGroup::initializeScanState(const Transaction* transaction, TableScanState& state) const {
    const auto lock = chunkedGroups.sharedLock();
    initializeScanState(transaction, lock, state);
}

static void initializeScanStateForChunkedGroup(const TableScanState& state,
    const ChunkedNodeGroup* chunkedGroup) {
    DASSERT(chunkedGroup);
    if (chunkedGroup->getResidencyState() != ResidencyState::ON_DISK) {
        return;
    }
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    for (auto i = 0u; i < state.columnIDs.size(); i++) {
        DASSERT(i < state.columnIDs.size());
        DASSERT(i < nodeGroupScanState.chunkStates.size());
        const auto columnID = state.columnIDs[i];
        if (columnID == INVALID_COLUMN_ID || columnID == ROW_IDX_COLUMN_ID) {
            continue;
        }
        auto& chunk = chunkedGroup->getColumnChunk(columnID);
        auto& chunkState = nodeGroupScanState.chunkStates[i];
        chunk.initializeScanState(chunkState, state.columns[i]);
    }
}

void NodeGroup::initializeScanState(const Transaction*, const SharedMutexUniqLock& lock,
    TableScanState& state) const {
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    nodeGroupScanState.chunkedGroupIdx = 0;
    nodeGroupScanState.numCheckpoints = numCheckpoints;
    nodeGroupScanState.resetEarlyFilterBackoff();
    ChunkedNodeGroup* firstChunkedGroup = chunkedGroups.getFirstGroup(lock);
    // A concurrent rollback can clear a trailing group in place; scan() then reports it empty.
    if (firstChunkedGroup == nullptr) {
        return;
    }
    // A sub-node-group morsel may start after the first row of the group.
    nodeGroupScanState.nextRowToScan =
        std::max(firstChunkedGroup->getStartRowIdx(), state.scanStartRowInGroup);
    initializeScanStateForChunkedGroup(state, firstChunkedGroup);
}

void NodeGroup::initializeScanState(const Transaction*, const SharedLock& lock,
    TableScanState& state) const {
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    nodeGroupScanState.chunkedGroupIdx = 0;
    nodeGroupScanState.numCheckpoints = numCheckpoints;
    nodeGroupScanState.resetEarlyFilterBackoff();
    ChunkedNodeGroup* firstChunkedGroup = chunkedGroups.getFirstGroup(lock);
    // A concurrent rollback can clear a trailing group in place; scan() then reports it empty.
    if (firstChunkedGroup == nullptr) {
        return;
    }
    // A sub-node-group morsel may start after the first row of the group.
    nodeGroupScanState.nextRowToScan =
        std::max(firstChunkedGroup->getStartRowIdx(), state.scanStartRowInGroup);
    initializeScanStateForChunkedGroup(state, firstChunkedGroup);
}

// Read-only transactions keep running across a checkpoint, which merges all chunked groups into a
// single persistent one and rewrites its column chunk metadata. A scan state initialized before
// the checkpoint still holds the old chunked group index and the old metadata (page ranges,
// compression metadata, dictionary sizes), so re-initialize it against the checkpointed group.
// Row indices within the node group are stable across a checkpoint, so nextRowToScan is kept.
void NodeGroup::refreshScanStateIfCheckpointed(const SharedMutexUniqLock& lock,
    const TableScanState& state) const {
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    if (nodeGroupScanState.numCheckpoints == numCheckpoints) {
        return;
    }
    nodeGroupScanState.numCheckpoints = numCheckpoints;
    nodeGroupScanState.chunkedGroupIdx = 0;
    if (const auto* firstChunkedGroup = chunkedGroups.getFirstGroup(lock)) {
        initializeScanStateForChunkedGroup(state, firstChunkedGroup);
    }
}

void NodeGroup::refreshScanStateIfCheckpointed(const SharedLock& lock,
    const TableScanState& state) const {
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    if (nodeGroupScanState.numCheckpoints == numCheckpoints) {
        return;
    }
    nodeGroupScanState.numCheckpoints = numCheckpoints;
    nodeGroupScanState.chunkedGroupIdx = 0;
    if (const auto* firstChunkedGroup = chunkedGroups.getFirstGroup(lock)) {
        initializeScanStateForChunkedGroup(state, firstChunkedGroup);
    }
}

NodeGroupScanResult NodeGroup::scan(const Transaction* transaction, TableScanState& state) const {
    // Use a shared lock so multiple worker threads scanning sub-node-group morsels of the same
    // NodeGroup can read concurrently instead of serializing on chunkedGroups.
    const auto lock = chunkedGroups.sharedLock();
    refreshScanStateIfCheckpointed(lock, state);
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    if (nodeGroupScanState.chunkedGroupIdx >= chunkedGroups.getNumGroups(lock)) {
        // The group was cleared (rolled back) after the scan was initialized.
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    // A sub-node-group morsel may start several chunked groups past the beginning of the
    // node group, so keep advancing until the chunk containing nextRowToScan is reached.
    // (A plain sequential scan only ever advances a single chunk per call.)
    auto chunkedGroup = chunkedGroups.getGroup(lock, nodeGroupScanState.chunkedGroupIdx);
    while (nodeGroupScanState.nextRowToScan >=
           chunkedGroup->getNumRows() + chunkedGroup->getStartRowIdx()) {
        nodeGroupScanState.chunkedGroupIdx++;
        if (nodeGroupScanState.chunkedGroupIdx >= chunkedGroups.getNumGroups(lock)) {
            return NODE_GROUP_SCAN_EMPTY_RESULT;
        }
        chunkedGroup = chunkedGroups.getGroup(lock, nodeGroupScanState.chunkedGroupIdx);
        initializeScanStateForChunkedGroup(state, chunkedGroup);
    }
    const auto& chunkedGroupToScan =
        *chunkedGroups.getGroup(lock, nodeGroupScanState.chunkedGroupIdx);
    DASSERT(nodeGroupScanState.nextRowToScan >= chunkedGroupToScan.getStartRowIdx());
    const auto rowIdxInChunkToScan =
        nodeGroupScanState.nextRowToScan - chunkedGroupToScan.getStartRowIdx();
    auto numRowsToScan =
        std::min(chunkedGroupToScan.getNumRows() - rowIdxInChunkToScan, DEFAULT_VECTOR_CAPACITY);
    // Honor sub-node-group morsel boundaries (see ScanNodeTableSharedState::nextMorsel).
    // A morsel may end before the first live row of the group; stop the range once it is
    // past its end, before the subtraction below (row_idx_t is unsigned, so the
    // subtraction would otherwise wrap and the clamp would scan to end of group).
    if (nodeGroupScanState.nextRowToScan >= state.scanEndRowInGroup) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    numRowsToScan = std::min<row_idx_t>(numRowsToScan,
        state.scanEndRowInGroup - nodeGroupScanState.nextRowToScan);
    if (numRowsToScan == 0) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    bool enableSemiMask =
        state.source == TableScanSource::COMMITTED && state.semiMask && state.semiMask->isEnabled();
    const auto startNodeOffset = nodeGroupScanState.nextRowToScan +
                                 StorageUtils::getStartOffsetOfNodeGroup(state.nodeGroupIdx);
    if (enableSemiMask) {
        // Cheap chunk pre-check: skip column I/O entirely when the chunk holds no masked
        // row. Reset the selection first: it still holds the previous chunk's (possibly
        // filtered) state, which applySemiMaskFilter would otherwise intersect with.
        auto& selVector = state.outState->getSelVectorUnsafe();
        selVector.setToUnfiltered(numRowsToScan);
        NodeTable::applySemiMaskFilter(state, startNodeOffset, numRowsToScan, selVector);
        if (state.outState->getSelVector().getSelSize() == 0) {
            state.nodeGroupScanState->nextRowToScan += numRowsToScan;
            return NodeGroupScanResult{nodeGroupScanState.nextRowToScan, 0};
        }
    }
    chunkedGroupToScan.scan(transaction, state, nodeGroupScanState, rowIdxInChunkToScan,
        numRowsToScan);
    const auto startRow = nodeGroupScanState.nextRowToScan;
    nodeGroupScanState.nextRowToScan += numRowsToScan;
    // The chunk scan applied the mask to the visible rows. Like the pre-check above, report an
    // empty chunk as {nextRow, 0} (not EMPTY) so the caller keeps scanning the rest of the
    // node group.
    if (enableSemiMask && state.outState->getSelVector().getSelSize() == 0) {
        return NodeGroupScanResult{nodeGroupScanState.nextRowToScan, 0};
    }
    return NodeGroupScanResult{startRow, numRowsToScan};
}

NodeGroupScanResult NodeGroup::scan(Transaction* transaction, TableScanState& state,
    offset_t startOffsetInGroup, offset_t numRowsToScan) const {
    bool enableSemiMask =
        state.source == TableScanSource::COMMITTED && state.semiMask && state.semiMask->isEnabled();
    const auto startNodeOffset =
        startOffsetInGroup + StorageUtils::getStartOffsetOfNodeGroup(state.nodeGroupIdx);
    if (enableSemiMask) {
        // See the sequential overload above: reset the selection first so the chunk
        // pre-check does not intersect with a stale selection, then skip column I/O
        // when the range holds no masked row.
        auto& selVector = state.outState->getSelVectorUnsafe();
        selVector.setToUnfiltered(numRowsToScan);
        NodeTable::applySemiMaskFilter(state, startNodeOffset, numRowsToScan, selVector);
        if (state.outState->getSelVector().getSelSize() == 0) {
            state.nodeGroupScanState->nextRowToScan += numRowsToScan;
            return NodeGroupScanResult{state.nodeGroupScanState->nextRowToScan, 0};
        }
    }
    NodeGroupScanResult scanResult;
    if (state.outputVectors.size() == 0) {
        DASSERT(scanInternal(chunkedGroups.sharedLock(), transaction, state, startOffsetInGroup,
                    numRowsToScan) == NodeGroupScanResult(startOffsetInGroup, numRowsToScan));
        scanResult = NodeGroupScanResult{startOffsetInGroup, numRowsToScan};
    } else {
        scanResult = scanInternal(chunkedGroups.sharedLock(), transaction, state,
            startOffsetInGroup, numRowsToScan);
    }
    // The chunk scan applies the mask itself, but scanInternal can return before reaching it
    // (rows before the group's first row), leaving the pre-check's selection over the whole
    // requested range. Only the actually scanned prefix (scanResult.numRows) is valid: the
    // requested range may span chunked groups while a single call scans the first one.
    if (enableSemiMask) {
        NodeTable::applySemiMaskFilter(state, startNodeOffset, scanResult.numRows,
            state.outState->getSelVectorUnsafe());
        if (state.outState->getSelVector().getSelSize() == 0) {
            return NodeGroupScanResult{state.nodeGroupScanState->nextRowToScan, 0};
        }
    }
    return scanResult;
}

NodeGroupScanResult NodeGroup::scanInternal(const SharedLock& lock, Transaction* transaction,
    TableScanState& state, offset_t startOffsetInGroup, offset_t numRowsToScan) const {
    // Only meant for scanning once
    DASSERT(numRowsToScan <= DEFAULT_VECTOR_CAPACITY);

    if (chunkedGroups.getNumGroupsNoLock() == 0) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    auto startRowIdxInGroup = getStartRowIdxInGroupNoLock();
    if (startOffsetInGroup < startRowIdxInGroup) {
        numRowsToScan = std::min(numRowsToScan, startRowIdxInGroup - startOffsetInGroup);
        // If the scan starts before the first row in the group, skip the deleted part and return.
        return NodeGroupScanResult{startOffsetInGroup, numRowsToScan};
    }

    refreshScanStateIfCheckpointed(lock, state);
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    nodeGroupScanState.nextRowToScan = startOffsetInGroup;

    const auto newChunkedGroupIdx = findChunkedGroupIdxFromRowIdxNoLock(startOffsetInGroup).first;
    if (newChunkedGroupIdx == INVALID_CHUNKED_GROUP_IDX) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }

    const auto* chunkedGroupToScan = chunkedGroups.getGroup(lock, newChunkedGroupIdx);
    if (newChunkedGroupIdx != nodeGroupScanState.chunkedGroupIdx) {
        // If the chunked group matches the scan state, don't re-initialize it.
        // E.g., we may scan a group multiple times in parts
        initializeScanStateForChunkedGroup(state, chunkedGroupToScan);
        nodeGroupScanState.chunkedGroupIdx = newChunkedGroupIdx;
    }

    uint64_t numRowsScanned = 0;
    const auto rowIdxInChunkToScan =
        (startOffsetInGroup + numRowsScanned) - chunkedGroupToScan->getStartRowIdx();
    uint64_t numRowsToScanInChunk = std::min(numRowsToScan - numRowsScanned,
        chunkedGroupToScan->getNumRows() - rowIdxInChunkToScan);
    DASSERT(startOffsetInGroup + numRowsToScanInChunk <= numRows);
    chunkedGroupToScan->scan(transaction, state, nodeGroupScanState, rowIdxInChunkToScan,
        numRowsToScanInChunk);
    numRowsScanned += numRowsToScanInChunk;
    nodeGroupScanState.nextRowToScan += numRowsToScanInChunk;

    return NodeGroupScanResult{startOffsetInGroup, numRowsScanned};
}

bool NodeGroup::lookup(const SharedMutexUniqLock& lock, const Transaction* transaction,
    const TableScanState& state, sel_t posInSel) const {
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    const auto pos = state.rowIdxVector->state->getSelVector().getSelectedPositions()[posInSel];
    DASSERT(!state.rowIdxVector->isNull(pos));
    const auto rowIdx = state.rowIdxVector->getValue<row_idx_t>(pos);
    const ChunkedNodeGroup* chunkedGroupToScan = findChunkedGroupFromRowIdx(lock, rowIdx);
    DASSERT(chunkedGroupToScan);
    const auto rowIdxInChunkedGroup = rowIdx - chunkedGroupToScan->getStartRowIdx();
    return chunkedGroupToScan->lookup(transaction, state, nodeGroupScanState, rowIdxInChunkedGroup,
        posInSel);
}

bool NodeGroup::lookupMultiple(const SharedMutexUniqLock& lock, const Transaction* transaction,
    const TableScanState& state) const {
    refreshScanStateIfCheckpointed(lock, state);
    idx_t numTuplesFound = 0;
    for (auto i = 0u; i < state.rowIdxVector->state->getSelVector().getSelSize(); i++) {
        auto& nodeGroupScanState = *state.nodeGroupScanState;
        const auto pos = state.rowIdxVector->state->getSelVector().getSelectedPositions()[i];
        DASSERT(!state.rowIdxVector->isNull(pos));
        const auto rowIdx = state.rowIdxVector->getValue<row_idx_t>(pos);
        const ChunkedNodeGroup* chunkedGroupToScan = findChunkedGroupFromRowIdx(lock, rowIdx);
        DASSERT(chunkedGroupToScan);
        const auto rowIdxInChunkedGroup = rowIdx - chunkedGroupToScan->getStartRowIdx();
        numTuplesFound += chunkedGroupToScan->lookup(transaction, state, nodeGroupScanState,
            rowIdxInChunkedGroup, i);
    }
    return numTuplesFound == state.rowIdxVector->state->getSelVector().getSelSize();
}

bool NodeGroup::lookup(const Transaction* transaction, const TableScanState& state,
    sel_t posInSel) const {
    const auto lock = chunkedGroups.sharedLock();
    refreshScanStateIfCheckpointed(lock, state);
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    const auto pos = state.rowIdxVector->state->getSelVector().getSelectedPositions()[posInSel];
    DASSERT(!state.rowIdxVector->isNull(pos));
    const auto rowIdx = state.rowIdxVector->getValue<row_idx_t>(pos);
    const ChunkedNodeGroup* chunkedGroupToScan = findChunkedGroupFromRowIdx(lock, rowIdx);
    DASSERT(chunkedGroupToScan);
    const auto rowIdxInChunkedGroup = rowIdx - chunkedGroupToScan->getStartRowIdx();
    return chunkedGroupToScan->lookup(transaction, state, nodeGroupScanState, rowIdxInChunkedGroup,
        posInSel);
}

bool NodeGroup::lookupMultiple(const Transaction* transaction, const TableScanState& state) const {
    const auto numRows = state.rowIdxVector->state->getSelVector().getSelSize();
    return lookupRange(transaction, state, 0, numRows) == numRows;
}

sel_t NodeGroup::lookupRange(const Transaction* transaction, const TableScanState& state,
    sel_t startInSel, sel_t endInSel) const {
    const auto lock = chunkedGroups.sharedLock();
    refreshScanStateIfCheckpointed(lock, state);
    auto& nodeGroupScanState = *state.nodeGroupScanState;
    const auto& selVec = state.rowIdxVector->state->getSelVector();
    sel_t numTuplesFound = 0;
    sel_t i = startInSel;
    while (i < endInSel) {
        const auto firstPos = selVec[i];
        DASSERT(!state.rowIdxVector->isNull(firstPos));
        const auto firstRowIdx = state.rowIdxVector->getValue<row_idx_t>(firstPos);
        const ChunkedNodeGroup* chunkedGroup = findChunkedGroupFromRowIdx(lock, firstRowIdx);
        DASSERT(chunkedGroup);
        const auto chunkStart = chunkedGroup->getStartRowIdx();
        const auto chunkEnd = chunkStart + chunkedGroup->getNumRows();
        sel_t runEnd = i + 1;
        while (runEnd < endInSel) {
            const auto pos = selVec[runEnd];
            DASSERT(!state.rowIdxVector->isNull(pos));
            const auto rowIdx = state.rowIdxVector->getValue<row_idx_t>(pos);
            if (rowIdx < chunkStart || rowIdx >= chunkEnd) {
                break;
            }
            ++runEnd;
        }
        numTuplesFound +=
            chunkedGroup->lookupRange(transaction, state, nodeGroupScanState, i, runEnd);
        i = runEnd;
    }
    return numTuplesFound;
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void NodeGroup::update(const Transaction* transaction, row_idx_t rowIdxInGroup,
    column_id_t columnID, const ValueVector& propertyVector,
    const VersionRecordHandler* versionRecordHandler) {
    DASSERT(propertyVector.state->getSelVector().getSelSize() == 1);
    ChunkedNodeGroup* chunkedGroupToUpdate = nullptr;
    {
        const auto lock = chunkedGroups.lock();
        chunkedGroupToUpdate = findChunkedGroupFromRowIdx(lock, rowIdxInGroup);
    }
    DASSERT(chunkedGroupToUpdate);
    const auto rowIdxInChunkedGroup = rowIdxInGroup - chunkedGroupToUpdate->getStartRowIdx();
    chunkedGroupToUpdate->update(transaction, rowIdxInChunkedGroup, columnID, propertyVector,
        versionRecordHandler);
}

bool NodeGroup::hasUpdateConflict(const Transaction* transaction, row_idx_t rowIdxInGroup,
    column_id_t columnID) const {
    const auto lock = chunkedGroups.lock();
    const auto* chunkedGroup = findChunkedGroupFromRowIdx(lock, rowIdxInGroup);
    if (!chunkedGroup) {
        return false;
    }
    const auto rowIdxInChunkedGroup = rowIdxInGroup - chunkedGroup->getStartRowIdx();
    return chunkedGroup->hasUpdateConflict(transaction, rowIdxInChunkedGroup, columnID);
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
bool NodeGroup::delete_(const Transaction* transaction, row_idx_t rowIdxInGroup) {
    // Hold the chunked-groups lock for the whole delete, as scans, commit and rollback do. The
    // delete may create the chunked group's version info and allocates a vector's deletion
    // versions after publishing its deletion status; a scan must not observe either halfway.
    const auto lock = chunkedGroups.lock();
    auto* groupToDelete = findChunkedGroupFromRowIdx(lock, rowIdxInGroup);
    DASSERT(groupToDelete);
    const auto rowIdxInChunkedGroup = rowIdxInGroup - groupToDelete->getStartRowIdx();
    return groupToDelete->delete_(transaction, rowIdxInChunkedGroup);
}

bool NodeGroup::hasDeletions(const Transaction* transaction) const {
    const auto lock = chunkedGroups.lock();
    for (auto i = 0u; i < chunkedGroups.getNumGroups(lock); i++) {
        const auto chunkedGroup = chunkedGroups.getGroup(lock, i);
        if (chunkedGroup->hasDeletions(transaction)) {
            return true;
        }
    }
    return false;
}

bool NodeGroup::hasRetainedHorizon() const {
    const auto lock = chunkedGroups.lock();
    for (auto i = 0u; i < chunkedGroups.getNumGroups(lock); i++) {
        if (chunkedGroups.getGroup(lock, i)->getRetentionHorizon() != INVALID_TRANSACTION) {
            return true;
        }
    }
    return false;
}

bool NodeGroup::vacuumInMemoryUpdates(transaction_t horizon) {
    const auto lock = chunkedGroups.lock();
    bool didWork = false;
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (chunkedGroup->vacuumInMemoryUpdates(horizon)) {
            didWork = true;
        }
    }
    return didWork;
}

void NodeGroup::addColumn(TableAddColumnState& addColumnState, PageAllocator* pageAllocator,
    ColumnStats* newColumnStats) {
    dataTypes.push_back(addColumnState.propertyDefinition.getType().copy());
    const auto lock = chunkedGroups.lock();
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        chunkedGroup->addColumn(mm, addColumnState, enableCompression, pageAllocator,
            newColumnStats);
    }
}

void NodeGroup::rollbackInsert(row_idx_t startRow) {
    const auto lock = chunkedGroups.lock();
    // The collection calls this only for an owned suffix with no concurrent writer.
    for (auto& group : chunkedGroups.getAllGroups(lock)) {
        const auto groupStart = group->getStartRowIdx();
        if (groupStart >= startRow) {
            group->truncate(0);
        } else if (groupStart + group->getNumRows() > startRow) {
            group->truncate(startRow - groupStart);
        }
    }
    nextRowToAppend = startRow;
    if (startRow == 0) {
        chunkedGroups.clear(lock);
        numRows = 0;
        return;
    }
    // This also removes a chunk starting exactly at startRow, now truncated to zero.
    const auto numEmptyTrailingGroups = chunkedGroups.getNumEmptyTrailingGroups(lock);
    chunkedGroups.removeTrailingGroups(lock, numEmptyTrailingGroups);
    numRows = startRow;
}

void NodeGroup::reclaimStorage(PageAllocator& pageAllocator) const {
    reclaimStorage(pageAllocator, chunkedGroups.lock());
}

void NodeGroup::reclaimStorage(PageAllocator& pageAllocator,
    const SharedMutexUniqLock& lock) const {
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        chunkedGroup->reclaimStorage(pageAllocator);
    }
}

void NodeGroup::checkpoint(MemoryManager& memoryManager, NodeGroupCheckpointState& state) {
    const auto lock = chunkedGroups.lock();
    DASSERT(chunkedGroups.getNumGroups(lock) >= 1);
    const auto firstGroup = chunkedGroups.getFirstGroup(lock);
    const auto hasPersistentData = firstGroup->getResidencyState() == ResidencyState::ON_DISK;
    const auto* txn = state.transaction ? state.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    // Snapshot-horizon floor for open readers (INVALID_TRANSACTION when none are open, in
    // which case every path below behaves exactly as before).
    const auto horizon = state.retentionHorizon;
    // Re-populate version info here first.
    auto checkpointedVersionInfo = checkpointVersionInfo(lock, txn, horizon);
    const auto allDeleted = checkpointedVersionInfo->getNumDeletions(txn, 0, numRows) ==
                            numRows - firstGroup->getStartRowIdx();
    // A group whose rows are all deleted may only be flushed empty when no open reader
    // needs any of them: rows deleted at/after the horizon stay visible to older readers
    // and must be physically retained with their markers.
    auto useEmpty = allDeleted;
    if (useEmpty && horizon != INVALID_TRANSACTION) {
        useEmpty = !checkpointedVersionInfo->hasRetainedEntries(horizon) &&
                   !hasRetainedUpdateNodes(lock, horizon);
    }
    // Capture persistent retention state before the page-rewrite phase below observes
    // rewritten pages. In-memory sources stay intact until the group swap at the end, so
    // their transplants read live state afterwards.
    std::vector<UpdateRetentionCapture> persistentCaptures;
    const auto numPersistentRows = firstGroup->getNumRows();
    if (!useEmpty && horizon != INVALID_TRANSACTION && hasPersistentData) {
        persistentCaptures = capturePersistentUpdateRetention(lock, memoryManager, state, horizon);
    }
    std::unique_ptr<ChunkedNodeGroup> checkpointedChunkedGroup;
    if (useEmpty) {
        reclaimStorage(state.pageAllocator, lock);
        std::vector<LogicalType> checkpointedTypes;
        for (const auto columnID : state.columnIDs) {
            checkpointedTypes.push_back(dataTypes[columnID].copy());
        }
        checkpointedChunkedGroup =
            ChunkedNodeGroup::flushEmpty(memoryManager, checkpointedTypes, enableCompression,
                StorageConfig::CHUNKED_NODE_GROUP_CAPACITY, numRows, state.pageAllocator);
    } else {
        if (hasPersistentData) {
            checkpointedChunkedGroup = checkpointInMemAndOnDisk(memoryManager, lock, state);
        } else {
            checkpointedChunkedGroup = checkpointInMemOnly(memoryManager, lock, state);
        }
        checkpointedChunkedGroup->setVersionInfo(std::move(checkpointedVersionInfo));
        if (horizon != INVALID_TRANSACTION) {
            applyRetainedUpdates(lock, *checkpointedChunkedGroup, state, horizon,
                std::move(persistentCaptures), hasPersistentData, numPersistentRows);
            checkpointedChunkedGroup->setRetentionHorizon(horizon);
        }
    }
    chunkedGroups.clear(lock);
    chunkedGroups.appendGroup(lock, std::move(checkpointedChunkedGroup));
    numCheckpoints++;
    checkpointDataTypesNoLock(state);
}

void NodeGroup::checkpointDataTypesNoLock(const NodeGroupCheckpointState& state) {
    std::vector<LogicalType> checkpointedTypes;
    for (auto i = 0u; i < state.columnIDs.size(); i++) {
        auto columnID = state.columnIDs[i];
        DASSERT(columnID < dataTypes.size());
        checkpointedTypes.push_back(dataTypes[columnID].copy());
    }
    dataTypes = std::move(checkpointedTypes);
}

void NodeGroup::scanCommittedUpdatesForColumn(
    std::vector<ChunkCheckpointState>& chunkCheckpointStates, MemoryManager& memoryManager,
    const SharedMutexUniqLock& lock, column_id_t columnID, const Column* column,
    const Transaction* transaction) const {
    auto updateSegmentScanner =
        LazySegmentScanner(memoryManager, column->getDataType().copy(), enableCompression);
    ChunkState chunkState;
    auto& firstColumnChunk = chunkedGroups.getFirstGroup(lock)->getColumnChunk(columnID);
    const auto numPersistentRows = firstColumnChunk.getNumValues();
    firstColumnChunk.initializeScanState(chunkState, column);
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        chunkedGroup->getColumnChunk(columnID).scanCommitted<ResidencyState::ON_DISK>(transaction,
            chunkState, updateSegmentScanner);
    }
    DASSERT(updateSegmentScanner.getNumValues() == numPersistentRows);
    updateSegmentScanner.rangeSegments(updateSegmentScanner.begin(), numPersistentRows,
        [&chunkCheckpointStates](auto& segment, auto, auto segmentLength, auto offsetInChunk) {
            if (segment.segmentData) {
                chunkCheckpointStates.emplace_back(std::move(segment.segmentData), offsetInChunk,
                    segmentLength);
            }
        });
}

std::unique_ptr<ChunkedNodeGroup> NodeGroup::checkpointInMemAndOnDisk(MemoryManager& memoryManager,
    const SharedMutexUniqLock& lock, NodeGroupCheckpointState& state) const {
    const auto* txn = state.transaction ? state.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    const auto firstGroup = chunkedGroups.getFirstGroup(lock);
    // Bounded pure-append path (gh-1678): appends beyond existing data with no
    // overwrites are flushed per in-mem group (split to the max segment size) and
    // appended as new ON_DISK segments instead of rewriting the whole last
    // segment out of place (which needs pool memory proportional to one node
    // group's data). Only taken when the legacy rewrite would exceed
    // kCheckpointExactRewriteMaxBytes; smaller appends use the legacy exact path
    // below (in-place updates through the shadow file, merged segments),
    // preserving shadow-page and segmentation behavior bit-for-bit.
    // Originals are only read (never mutated) until every flush succeeds, so a
    // failed checkpoint leaves everything readable and retryable.
    bool useBoundedAppend = (state.retentionHorizon == INVALID_TRANSACTION) &&
                            firstGroup != nullptr &&
                            firstGroup->getResidencyState() == ResidencyState::ON_DISK;
    uint64_t appendBytes = 0;
    if (useBoundedAppend) {
        const auto& allGroups = chunkedGroups.getAllGroups(lock);
        if (allGroups.empty() || allGroups[0].get() != firstGroup) {
            useBoundedAppend = false;
        } else {
            for (auto columnID : state.columnIDs) {
                if (columnID >= firstGroup->getNumColumns() ||
                    firstGroup->hasAnyUpdates(txn, columnID, 0, firstGroup->getNumRows())) {
                    useBoundedAppend = false;
                    break;
                }
            }
        }
        row_idx_t totalInsertRows = 0;
        if (useBoundedAppend) {
            for (size_t gi = 1; gi < allGroups.size() && useBoundedAppend; gi++) {
                const auto& grp = allGroups[gi];
                if (grp->getResidencyState() != ResidencyState::IN_MEMORY || grp->hasUpdates() ||
                    grp->hasDeletions(txn)) {
                    useBoundedAppend = false;
                    break;
                }
                if (grp->hasVersionInfo() &&
                    (grp->getNumVisibleRows(txn) != grp->getNumRows() ||
                        grp->getNumDeletions(txn, 0, grp->getNumRows()) != 0)) {
                    useBoundedAppend = false;
                    break;
                }
                totalInsertRows += grp->getNumRows();
                for (auto columnID : state.columnIDs) {
                    if (columnID >= grp->getNumColumns() ||
                        grp->getColumnChunk(columnID).getNumValues() != grp->getNumRows()) {
                        // Dropped-column (or otherwise short) chunks need the legacy
                        // scan path's null-filling; fall back to the exact path.
                        useBoundedAppend = false;
                        break;
                    }
                    appendBytes += grp->getColumnChunk(columnID).getEstimatedMemoryUsage();
                }
            }
            if (totalInsertRows == 0) {
                useBoundedAppend = false;
            }
        }
        if (useBoundedAppend) {
            for (auto columnID : state.columnIDs) {
                const auto& segments = firstGroup->getColumnChunk(columnID).getSegments();
                if (!segments.empty()) {
                    appendBytes += GetOnDiskSegmentBytes(*segments.back());
                }
                if (appendBytes > kCheckpointExactRewriteMaxBytes) {
                    break;
                }
            }
            if (appendBytes <= kCheckpointExactRewriteMaxBytes) {
                useBoundedAppend = false;
            }
        }
        if (useBoundedAppend) {
            const auto& allGroups = chunkedGroups.getAllGroups(lock);
            std::vector<std::vector<std::unique_ptr<ColumnChunkData>>> flushedPerColumn(
                state.columnIDs.size());
            try {
                // Stream group by group (no merged copy): peak stays O(batch).
                for (size_t gi = 1; gi < allGroups.size(); gi++) {
                    const auto& grp = allGroups[gi];
                    if (grp->getNumRows() == 0) {
                        continue;
                    }
                    for (size_t i = 0; i < state.columnIDs.size(); i++) {
                        for (const auto* seg :
                            grp->getColumnChunk(state.columnIDs[i]).getSegments()) {
                            if (seg->getNumValues() == 0) {
                                continue;
                            }
                            if (seg->shouldSplit()) {
                                auto pieces = seg->split(true /*targetMaxSize*/);
                                for (auto& piece : pieces) {
                                    piece->finalize();
                                    flushedPerColumn[i].push_back(
                                        Column::flushChunkData(*piece, state.pageAllocator));
                                    piece.reset();
                                }
                            } else {
                                flushedPerColumn[i].push_back(
                                    Column::flushChunkData(*seg, state.pageAllocator));
                            }
                        }
                    }
                }
            } catch (...) {
                for (auto& colVec : flushedPerColumn) {
                    for (auto& seg : colVec) {
                        seg->reclaimStorage(state.pageAllocator);
                    }
                }
                throw;
            }
            for (size_t i = 0; i < state.columnIDs.size(); i++) {
                if (!flushedPerColumn[i].empty()) {
                    firstGroup->getColumnChunk(state.columnIDs[i])
                        .appendSegments(std::move(flushedPerColumn[i]));
                }
            }
            auto checkpointedChunkedGroup = std::make_unique<ChunkedNodeGroup>(
                *chunkedGroups.getGroup(lock, 0), state.columnIDs);
            DASSERT(checkpointedChunkedGroup->getResidencyState() == ResidencyState::ON_DISK);
            checkpointedChunkedGroup->resetNumRowsFromChunks();
            checkpointedChunkedGroup->resetVersionAndUpdateInfo();
            firstGroup->reclaimStorage(state.pageAllocator);
            return checkpointedChunkedGroup;
        }
    }
    const auto numPersistentRows = firstGroup->getNumRows();
    std::vector<const Column*> columnPtrs;
    columnPtrs.reserve(state.columns.size());
    for (auto* column : state.columns) {
        columnPtrs.push_back(column);
    }
    const auto insertChunkedGroup = scanAllInsertedAndVersions<ResidencyState::IN_MEMORY>(
        memoryManager, lock, state.columnIDs, columnPtrs, txn);
    const auto numInsertedRows = insertChunkedGroup->getNumRows();
    // state.columns and the insert group are positional; the persistent group is indexed by
    // column ID.
    for (auto i = 0u; i < state.columnIDs.size(); i++) {
        const auto columnID = state.columnIDs[i];
        // Scan updates from the persistent chunked group when persistent data exists.
        DASSERT(firstGroup && firstGroup->getResidencyState() == ResidencyState::ON_DISK);
        const auto columnHasUpdates =
            firstGroup->hasAnyUpdates(txn, columnID, 0, firstGroup->getNumRows());
        if (numInsertedRows == 0 && !columnHasUpdates) {
            continue;
        }
        std::vector<ChunkCheckpointState> chunkCheckpointStates;
        if (columnHasUpdates) {
            scanCommittedUpdatesForColumn(chunkCheckpointStates, memoryManager, lock, columnID,
                state.columns[i], txn);
        }
        if (numInsertedRows > 0) {
            chunkCheckpointStates.emplace_back(insertChunkedGroup->moveColumnChunk(i),
                numPersistentRows, numInsertedRows);
        }
        firstGroup->getColumnChunk(columnID).checkpoint(*state.columns[i],
            std::move(chunkCheckpointStates), state.pageAllocator);
    }
    auto checkpointedChunkedGroup =
        std::make_unique<ChunkedNodeGroup>(*chunkedGroups.getGroup(lock, 0), state.columnIDs);
    DASSERT(checkpointedChunkedGroup->getResidencyState() == ResidencyState::ON_DISK);
    checkpointedChunkedGroup->resetNumRowsFromChunks();
    if (state.retentionHorizon == INVALID_TRANSACTION) {
        checkpointedChunkedGroup->resetVersionAndUpdateInfo();
    } else {
        // Retention path: the moved version info is discarded (the caller installs a
        // horizon-aware fresh build), but the moved update chains are kept for the
        // retention filter/transplant that runs after the page rewrite.
        checkpointedChunkedGroup->setVersionInfo(nullptr);
    }
    // The first chunked group is the only persistent one
    // The checkpointed columns have been moved to the checkpointedChunkedGroup, the
    // remaining must have been dropped
    firstGroup->reclaimStorage(state.pageAllocator);
    return checkpointedChunkedGroup;
}

std::unique_ptr<ChunkedNodeGroup> NodeGroup::checkpointInMemOnly(MemoryManager& memoryManager,
    const SharedMutexUniqLock& lock, const NodeGroupCheckpointState& state) const {
    const auto* txn = state.transaction ? state.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    // Flush insertChunkedGroup to persistent one.
    std::vector<const Column*> columnPtrs;
    columnPtrs.reserve(state.columns.size());
    for (auto& column : state.columns) {
        columnPtrs.push_back(column);
    }
    // Bounded pure-append path (gh-1678): flush each in-mem group split into
    // max-size segments and combine them, skipping the scanAllInsertedAndVersions
    // merged copy (original+merged) and its bit_ceil doubling transient. Only
    // taken when the inserts exceed kCheckpointExactRewriteMaxBytes; smaller
    // checkpoints use the legacy exact scan-merge-split-flush below, preserving
    // segmentation behavior bit-for-bit. Originals are only read, never mutated,
    // so a failed checkpoint leaves everything readable and retryable.
    bool useBoundedPath = (state.retentionHorizon == INVALID_TRANSACTION);
    uint64_t insertBytes = 0;
    row_idx_t totalInsertRows = 0;
    if (useBoundedPath) {
        for (auto& grp : chunkedGroups.getAllGroups(lock)) {
            if (grp->getResidencyState() != ResidencyState::IN_MEMORY || grp->hasUpdates() ||
                grp->hasDeletions(txn)) {
                useBoundedPath = false;
                break;
            }
            if (grp->hasVersionInfo() &&
                (grp->getNumVisibleRows(txn) != grp->getNumRows() ||
                    grp->getNumDeletions(txn, 0, grp->getNumRows()) != 0)) {
                useBoundedPath = false;
                break;
            }
            totalInsertRows += grp->getNumRows();
            for (auto columnID : state.columnIDs) {
                if (columnID >= grp->getNumColumns() ||
                    grp->getColumnChunk(columnID).getNumValues() != grp->getNumRows()) {
                    // Dropped-column (or otherwise short) chunks need the legacy
                    // scan path's null-filling; fall back to the exact path.
                    useBoundedPath = false;
                    break;
                }
                insertBytes += grp->getColumnChunk(columnID).getEstimatedMemoryUsage();
            }
            if (!useBoundedPath) {
                break;
            }
        }
        if (totalInsertRows == 0) {
            useBoundedPath = false;
        }
    }
    if (useBoundedPath && insertBytes > kCheckpointExactRewriteMaxBytes) {
        std::vector<std::vector<std::unique_ptr<ColumnChunkData>>> flushedPerColumn(
            state.columnIDs.size());
        try {
            for (size_t i = 0; i < state.columnIDs.size(); i++) {
                const auto columnID = state.columnIDs[i];
                for (auto& grp : chunkedGroups.getAllGroups(lock)) {
                    if (grp->getNumRows() == 0) {
                        continue;
                    }
                    const auto& colChunk = grp->getColumnChunk(columnID);
                    for (const auto* seg : colChunk.getSegments()) {
                        if (seg->getNumValues() == 0) {
                            continue;
                        }
                        if (seg->shouldSplit()) {
                            auto pieces = seg->split(true /*targetMaxSize*/);
                            for (auto& piece : pieces) {
                                piece->finalize();
                                flushedPerColumn[i].push_back(
                                    Column::flushChunkData(*piece, state.pageAllocator));
                                piece.reset();
                            }
                        } else {
                            flushedPerColumn[i].push_back(
                                Column::flushChunkData(*seg, state.pageAllocator));
                        }
                    }
                }
                DASSERT(!flushedPerColumn[i].empty());
            }
        } catch (...) {
            for (auto& colVec : flushedPerColumn) {
                for (auto& seg : colVec) {
                    seg->reclaimStorage(state.pageAllocator);
                }
            }
            throw;
        }
        std::vector<std::unique_ptr<ColumnChunk>> flushedChunks;
        flushedChunks.reserve(state.columnIDs.size());
        for (auto& colVec : flushedPerColumn) {
            const auto enableCompression = colVec.front()->isCompressionEnabled();
            flushedChunks.push_back(
                std::make_unique<ColumnChunk>(enableCompression, std::move(colVec)));
        }
        auto flushedGroup =
            std::make_unique<ChunkedNodeGroup>(std::move(flushedChunks), 0 /*startRowIdx*/);
        auto vinfo = std::make_shared<VersionInfo>();
        vinfo->append(txn->getID(), 0, flushedGroup->getNumRows());
        flushedGroup->setVersionInfo(std::move(vinfo));
        return flushedGroup;
    }
    auto insertChunkedGroup = scanAllInsertedAndVersions<ResidencyState::IN_MEMORY>(memoryManager,
        lock, state.columnIDs, columnPtrs, txn);
    return insertChunkedGroup->flush(txn, state.pageAllocator);
}

std::unique_ptr<VersionInfo> NodeGroup::checkpointVersionInfo(const SharedMutexUniqLock& lock,
    const Transaction* transaction, transaction_t retentionHorizon) const {
    auto checkpointVersionInfo = std::make_unique<VersionInfo>();
    // The merge below keeps every source row (identity-concat in group order), so source
    // row currRow + i lands at the same merged index the checkpointed group observes.
    const bool retain = retentionHorizon != INVALID_TRANSACTION;
    row_idx_t currRow = 0;
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (chunkedGroup->hasVersionInfo()) {
            // TODO(Guodong): Optimize the for loop here to directly acess the version info.
            for (auto i = 0u; i < chunkedGroup->getNumRows(); i++) {
                if (chunkedGroup->isDeleted(transaction, i)) {
                    checkpointVersionInfo->delete_(transaction->getID(), currRow + i);
                    if (retain) {
                        const auto deleteTS = chunkedGroup->getDeleteCommitTS(i);
                        if (deleteTS != INVALID_TRANSACTION && deleteTS >= retentionHorizon) {
                            checkpointVersionInfo->stampDeleteCommitTS(currRow + i, deleteTS);
                        }
                    }
                }
                if (retain) {
                    const auto insertTS = chunkedGroup->getInsertCommitTS(i);
                    // INVALID_TRANSACTION (UINT64_MAX): a row an earlier checkpoint made visible
                    // to every reader; stamping it would hide it.
                    if (insertTS != INVALID_TRANSACTION && insertTS >= retentionHorizon) {
                        // Deleted rows too: delete_ marks a fresh vector ALWAYS_INSERTED, and an
                        // earlier stamp in this vector 0-fills every other slot.
                        checkpointVersionInfo->stampInsertCommitTS(currRow + i, insertTS);
                    }
                }
            }
        }
        currRow += chunkedGroup->getNumRows();
    }
    return checkpointVersionInfo;
}

bool NodeGroup::hasRetainedUpdateNodes(const SharedMutexUniqLock& lock,
    transaction_t horizon) const {
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        for (auto columnID = 0u; columnID < chunkedGroup->getNumColumns(); columnID++) {
            if (chunkedGroup->getColumnChunk(columnID).hasRetainedUpdates(horizon)) {
                return true;
            }
        }
    }
    return false;
}

std::vector<UpdateRetentionCapture> NodeGroup::capturePersistentUpdateRetention(
    const SharedMutexUniqLock& lock, MemoryManager& memoryManager,
    const NodeGroupCheckpointState& state, transaction_t horizon) const {
    // Captures are indexed by column ID so the apply phase can address moved chunks, which
    // hold only the checkpointed column subset.
    const auto* firstGroup = chunkedGroups.getFirstGroup(lock);
    std::vector<UpdateRetentionCapture> byColumn(firstGroup->getNumColumns());
    for (auto i = 0u; i < state.columnIDs.size(); i++) {
        const auto columnID = state.columnIDs[i];
        const auto& chunk = firstGroup->getColumnChunk(columnID);
        UpdateRetentionCapture capture;
        capture.horizon = horizon;
        capture.plans = chunk.planUpdateRetention(horizon);
        for (const auto& plan : capture.plans) {
            if (!plan.hasKept()) {
                capture.baseStaging.push_back(nullptr);
                continue;
            }
            const auto synthetic = plan.keptRows & ~plan.belowRows;
            if (synthetic.none()) {
                capture.baseStaging.push_back(nullptr);
                continue;
            }
            auto staging = ColumnChunkFactory::createColumnChunkData(memoryManager,
                chunk.getDataType().copy(), false /*enableCompression*/, DEFAULT_VECTOR_CAPACITY,
                ResidencyState::IN_MEMORY);
            ChunkState chunkState;
            chunk.initializeScanState(chunkState, state.columns[i]);
            ValueVector baseValue{chunk.getDataType().copy(), &memoryManager};
            baseValue.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
            for (auto r = 0u; r < DEFAULT_VECTOR_CAPACITY; r++) {
                if (!synthetic.test(r)) {
                    continue;
                }
                state.columns[i]->lookupValue(chunkState,
                    plan.vectorIdx * DEFAULT_VECTOR_CAPACITY + r, &baseValue, 0);
                staging->write(&baseValue, 0, r);
            }
            capture.baseStaging.push_back(std::move(staging));
        }
        byColumn[columnID] = std::move(capture);
    }
    return byColumn;
}

void NodeGroup::applyRetainedUpdates(const SharedMutexUniqLock& lock,
    ChunkedNodeGroup& checkpointedGroup, const NodeGroupCheckpointState& state,
    transaction_t horizon, std::vector<UpdateRetentionCapture>&& persistentCaptures,
    bool hadPersistentData, row_idx_t numPersistentRows) const {
    if (hadPersistentData) {
        for (auto i = 0u; i < state.columnIDs.size(); i++) {
            const auto columnID = state.columnIDs[i];
            checkpointedGroup.getColumnChunk(i).applyUpdateRetention(
                std::move(persistentCaptures[columnID]));
        }
    }
    // Transplant chains from in-memory sources, whose rows the merge appended in group
    // order starting at numPersistentRows (zero when nothing was persistent).
    row_idx_t mergedOffset = hadPersistentData ? numPersistentRows : 0;
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (chunkedGroup->getResidencyState() != ResidencyState::IN_MEMORY) {
            continue;
        }
        for (auto i = 0u; i < state.columnIDs.size(); i++) {
            const auto columnID = state.columnIDs[i];
            checkpointedGroup.getColumnChunk(i).transplantRetainedUpdates(
                chunkedGroup->getColumnChunk(columnID), mergedOffset, horizon);
        }
        mergedOffset += chunkedGroup->getNumRows();
    }
}

uint64_t NodeGroup::getEstimatedMemoryUsage() const {
    uint64_t memUsage = 0;
    const auto lock = chunkedGroups.lock();
    for (const auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        memUsage += chunkedGroup->getEstimatedMemoryUsage();
    }
    return memUsage;
}

void NodeGroup::serialize(Serializer& serializer) {
    // Serialize checkpointed chunks.
    serializer.writeDebuggingInfo("node_group_idx");
    serializer.write<node_group_idx_t>(nodeGroupIdx);
    serializer.writeDebuggingInfo("enable_compression");
    serializer.write<bool>(enableCompression);
    serializer.writeDebuggingInfo("format");
    serializer.write<NodeGroupDataFormat>(format);
    const auto lock = chunkedGroups.lock();
    DASSERT(chunkedGroups.getNumGroups(lock) == 1);
    const auto chunkedGroup = chunkedGroups.getFirstGroup(lock);
    serializer.writeDebuggingInfo("has_checkpointed_data");
    serializer.write<bool>(chunkedGroup->getResidencyState() == ResidencyState::ON_DISK);
    if (chunkedGroup->getResidencyState() == ResidencyState::ON_DISK) {
        serializer.writeDebuggingInfo("checkpointed_data");
        chunkedGroup->serialize(serializer);
    }
}

std::unique_ptr<NodeGroup> NodeGroup::deserialize(MemoryManager& mm, Deserializer& deSer,
    const std::vector<LogicalType>& columnTypes) {
    std::string key;
    node_group_idx_t nodeGroupIdx = INVALID_NODE_GROUP_IDX;
    bool enableCompression = false;
    auto format = NodeGroupDataFormat::REGULAR;
    bool hasCheckpointedData = false;
    deSer.validateDebuggingInfo(key, "node_group_idx");
    deSer.deserializeValue<node_group_idx_t>(nodeGroupIdx);
    deSer.validateDebuggingInfo(key, "enable_compression");
    deSer.deserializeValue<bool>(enableCompression);
    deSer.validateDebuggingInfo(key, "format");
    deSer.deserializeValue<NodeGroupDataFormat>(format);
    deSer.validateDebuggingInfo(key, "has_checkpointed_data");
    deSer.deserializeValue<bool>(hasCheckpointedData);
    if (hasCheckpointedData) {
        deSer.validateDebuggingInfo(key, "checkpointed_data");
    }
    std::unique_ptr<ChunkedNodeGroup> chunkedNodeGroup;
    switch (format) {
    case NodeGroupDataFormat::REGULAR: {
        if (hasCheckpointedData) {
            chunkedNodeGroup = ChunkedNodeGroup::deserialize(mm, deSer);
        } else {
            chunkedNodeGroup = std::make_unique<ChunkedNodeGroup>(mm, columnTypes,
                enableCompression, 0, 0, ResidencyState::IN_MEMORY);
        }
        return std::make_unique<NodeGroup>(mm, nodeGroupIdx, enableCompression,
            std::move(chunkedNodeGroup));
    }
    case NodeGroupDataFormat::CSR: {
        if (hasCheckpointedData) {
            chunkedNodeGroup = ChunkedCSRNodeGroup::deserialize(mm, deSer);
            return std::make_unique<CSRNodeGroup>(mm, nodeGroupIdx, enableCompression,
                std::move(chunkedNodeGroup));
        } else {
            return std::make_unique<CSRNodeGroup>(mm, nodeGroupIdx, enableCompression,
                copyVector(columnTypes));
        }
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

std::pair<idx_t, row_idx_t> NodeGroup::findChunkedGroupIdxFromRowIdxNoLock(row_idx_t rowIdx) const {
    if (chunkedGroups.getNumGroupsNoLock() == 0 || rowIdx < getStartRowIdxInGroupNoLock()) {
        return {INVALID_CHUNKED_GROUP_IDX, INVALID_START_ROW_IDX};
    }
    rowIdx -= getStartRowIdxInGroupNoLock();
    const auto numRowsInFirstGroup = chunkedGroups.getFirstGroupNoLock()->getNumRows();
    if (rowIdx < numRowsInFirstGroup) {
        return {0, rowIdx};
    }
    rowIdx -= numRowsInFirstGroup;
    const auto chunkedGroupIdx = rowIdx / StorageConfig::CHUNKED_NODE_GROUP_CAPACITY + 1;
    const auto rowIdxInChunk = rowIdx % StorageConfig::CHUNKED_NODE_GROUP_CAPACITY;
    if (chunkedGroupIdx >= chunkedGroups.getNumGroupsNoLock() ||
        rowIdxInChunk >= chunkedGroups.getGroupNoLock(chunkedGroupIdx)->getNumRows()) {
        return {INVALID_CHUNKED_GROUP_IDX, INVALID_START_ROW_IDX};
    }
    return {chunkedGroupIdx, rowIdxInChunk};
}

ChunkedNodeGroup* NodeGroup::findChunkedGroupFromRowIdx(const SharedMutexUniqLock& lock,
    row_idx_t rowIdx) const {
    const auto chunkedGroupIdx = findChunkedGroupIdxFromRowIdxNoLock(rowIdx).first;
    if (chunkedGroupIdx == INVALID_CHUNKED_GROUP_IDX) {
        return nullptr;
    }
    return chunkedGroups.getGroup(lock, chunkedGroupIdx);
}

ChunkedNodeGroup* NodeGroup::findChunkedGroupFromRowIdx(const SharedLock& lock,
    row_idx_t rowIdx) const {
    const auto chunkedGroupIdx = findChunkedGroupIdxFromRowIdxNoLock(rowIdx).first;
    if (chunkedGroupIdx == INVALID_CHUNKED_GROUP_IDX) {
        return nullptr;
    }
    return chunkedGroups.getGroup(lock, chunkedGroupIdx);
}

template<ResidencyState RESIDENCY_STATE>
row_idx_t NodeGroup::getNumResidentRows(const SharedMutexUniqLock& lock) const {
    row_idx_t numResidentRows = 0u;
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (chunkedGroup->getResidencyState() == RESIDENCY_STATE) {
            numResidentRows += chunkedGroup->getNumRows();
        }
    }
    return numResidentRows;
}

template<ResidencyState RESIDENCY_STATE>
std::unique_ptr<InMemChunkedNodeGroup> NodeGroup::scanAllInsertedAndVersions(
    MemoryManager& memoryManager, const SharedMutexUniqLock& lock,
    const std::vector<column_id_t>& columnIDs, const std::vector<const Column*>& columns,
    const Transaction* transaction) const {
    auto numResidentRows = getNumResidentRows<RESIDENCY_STATE>(lock);
    std::vector<LogicalType> columnTypes;
    for (const auto* column : columns) {
        columnTypes.push_back(column->getDataType().copy());
    }
    auto mergedInMemGroup = std::make_unique<InMemChunkedNodeGroup>(memoryManager, columnTypes,
        enableCompression, numResidentRows, chunkedGroups.getFirstGroup(lock)->getStartRowIdx());
    auto scanState = std::make_unique<TableScanState>(columnIDs, columns);
    scanState->nodeGroupScanState = std::make_unique<NodeGroupScanState>(columnIDs.size());
    initializeScanState(transaction, lock, *scanState);
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        chunkedGroup->scanCommitted<RESIDENCY_STATE>(transaction, *scanState, *mergedInMemGroup);
    }
    for (auto i = 0u; i < columnIDs.size(); i++) {
        if (columnIDs[i] != 0) {
            DASSERT(numResidentRows == mergedInMemGroup->getColumnChunk(i).getNumValues());
        }
    }
    mergedInMemGroup->setNumRows(numResidentRows);
    return mergedInMemGroup;
}

template std::unique_ptr<InMemChunkedNodeGroup>
NodeGroup::scanAllInsertedAndVersions<ResidencyState::ON_DISK>(MemoryManager& memoryManager,
    const SharedMutexUniqLock& lock, const std::vector<column_id_t>& columnIDs,
    const std::vector<const Column*>& columns, const Transaction* transaction) const;
template std::unique_ptr<InMemChunkedNodeGroup>
NodeGroup::scanAllInsertedAndVersions<ResidencyState::IN_MEMORY>(MemoryManager& memoryManager,
    const SharedMutexUniqLock& lock, const std::vector<column_id_t>& columnIDs,
    const std::vector<const Column*>& columns, const Transaction* transaction) const;

bool NodeGroup::isVisible(const Transaction* transaction, row_idx_t rowIdxInGroup) const {
    // Read-only transactions run concurrently with CHECKPOINT, which frees the chunked groups
    // (and their version info) it replaces, and with writers, which may create version info. Keep
    // the lock until the last dereference.
    const auto lock = chunkedGroups.lock();
    const auto* chunkedGroup = findChunkedGroupFromRowIdx(lock, rowIdxInGroup);
    if (!chunkedGroup) {
        return false;
    }
    const auto rowIdxInChunkedGroup = rowIdxInGroup - chunkedGroup->getStartRowIdx();
    // Version info treats rows it has no vector for as inserted, so bound the row explicitly
    // (lookup joins pass node IDs without an index probe).
    if (rowIdxInChunkedGroup >= chunkedGroup->getNumRows()) {
        return false;
    }
    return !chunkedGroup->isDeleted(transaction, rowIdxInChunkedGroup) &&
           chunkedGroup->isInserted(transaction, rowIdxInChunkedGroup);
}

row_idx_t NodeGroup::getNumLeadingVisibleRows(const Transaction* transaction) const {
    const auto lock = chunkedGroups.lock();
    row_idx_t numVisible = 0;
    for (const auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (chunkedGroup->getStartRowIdx() != numVisible) {
            break;
        }
        const auto numLeading = chunkedGroup->getNumLeadingVisibleRows(transaction);
        numVisible += numLeading;
        if (numLeading < chunkedGroup->getNumRows()) {
            break;
        }
    }
    return numVisible;
}

bool NodeGroup::isDeleted(const Transaction* transaction, offset_t offsetInGroup) const {
    const auto lock = chunkedGroups.lock();
    const auto* chunkedGroup = findChunkedGroupFromRowIdx(lock, offsetInGroup);
    DASSERT(chunkedGroup);
    return chunkedGroup->isDeleted(transaction, offsetInGroup - chunkedGroup->getStartRowIdx());
}

bool NodeGroup::isInserted(const Transaction* transaction, offset_t offsetInGroup) const {
    const auto lock = chunkedGroups.lock();
    const auto* chunkedGroup = findChunkedGroupFromRowIdx(lock, offsetInGroup);
    DASSERT(chunkedGroup);
    return chunkedGroup->isInserted(transaction, offsetInGroup - chunkedGroup->getStartRowIdx());
}

transaction_t NodeGroup::getDeleteCommitTS(row_idx_t rowIdxInGroup) const {
    const auto lock = chunkedGroups.lock();
    const auto* chunkedGroup = findChunkedGroupFromRowIdx(lock, rowIdxInGroup);
    if (!chunkedGroup) {
        return INVALID_TRANSACTION;
    }
    const auto rowIdxInChunkedGroup = rowIdxInGroup - chunkedGroup->getStartRowIdx();
    if (rowIdxInChunkedGroup >= chunkedGroup->getNumRows()) {
        return INVALID_TRANSACTION;
    }
    return chunkedGroup->getDeleteCommitTS(rowIdxInChunkedGroup);
}

bool NodeGroup::hasRetainedUpdatesForColumn(column_id_t columnID, transaction_t horizon) const {
    const auto lock = chunkedGroups.lock();
    for (const auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        if (columnID < chunkedGroup->getNumColumns() &&
            chunkedGroup->getColumnChunk(columnID).hasRetainedUpdates(horizon)) {
            return true;
        }
    }
    return false;
}

void NodeGroup::applyFuncToChunkedGroups(version_record_handler_op_t func, row_idx_t startRow,
    row_idx_t numRows, transaction_t commitTS) const {
    DASSERT(startRow <= getNumRows());

    auto lock = chunkedGroups.lock();
    const auto [chunkedGroupIdx, startRowInChunkedGroup] =
        findChunkedGroupIdxFromRowIdxNoLock(startRow);
    if (chunkedGroupIdx != INVALID_CHUNKED_GROUP_IDX) {
        auto curChunkedGroupIdx = chunkedGroupIdx;
        auto curStartRowIdxInChunk = startRowInChunkedGroup;

        auto numRowsLeft = numRows;
        while (numRowsLeft > 0 && curChunkedGroupIdx < chunkedGroups.getNumGroups(lock)) {
            auto* chunkedGroup = chunkedGroups.getGroup(lock, curChunkedGroupIdx);
            const auto numRowsForGroup =
                std::min(numRowsLeft, chunkedGroup->getNumRows() - curStartRowIdxInChunk);
            std::invoke(func, *chunkedGroup, curStartRowIdxInChunk, numRowsForGroup, commitTS);

            ++curChunkedGroupIdx;
            numRowsLeft -= numRowsForGroup;
            curStartRowIdxInChunk = 0;
        }
    }
}

row_idx_t NodeGroup::getStartRowIdxInGroupNoLock() const {
    return chunkedGroups.getFirstGroupNoLock()->getStartRowIdx();
}

row_idx_t NodeGroup::getStartRowIdxInGroup(const common::SharedMutexUniqLock& lock) const {
    return chunkedGroups.getFirstGroup(lock)->getStartRowIdx();
}

} // namespace storage
} // namespace lbug
