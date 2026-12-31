#pragma once

#include <atomic>
#include <cstdint>

#include "common/uniq_lock.h"
#include "storage/enums/residency_state.h"
#include "storage/table/chunked_node_group.h"
#include "storage/table/group_collection.h"
#include "storage/table/version_record_handler.h"

namespace lbug {
namespace transaction {
class Transaction;
} // namespace transaction

namespace storage {
class MemoryManager;

class ColumnStats;
struct TableAddColumnState;
class NodeGroup;

struct NodeGroupScanState {
    // Index of committed but not yet checkpointed chunked group to scan.
    common::idx_t chunkedGroupIdx = 0;
    // Batches to scan without filtering on predicates first, after a batch where that kept too
    // many rows, and the length of the last such pause. Reset on entering a node group, not a
    // chunked group: an in-memory chunked group holds a single batch.
    uint8_t numBatchesWithoutEarlyFilter = 0;
    uint8_t earlyFilterBackoff = 0;
    common::row_idx_t nextRowToScan = 0;
    // State of each chunk in the checkpointed chunked group.
    std::vector<ChunkState> chunkStates;
    // Value of NodeGroup::numCheckpoints when chunkStates was initialized.
    uint64_t numCheckpoints = 0;

    explicit NodeGroupScanState() {}
    explicit NodeGroupScanState(common::idx_t numChunks) { chunkStates.resize(numChunks); }

    void resetEarlyFilterBackoff() {
        numBatchesWithoutEarlyFilter = 0;
        earlyFilterBackoff = 0;
    }

    virtual ~NodeGroupScanState() = default;
    DELETE_COPY_DEFAULT_MOVE(NodeGroupScanState);

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }
    template<class TARGET>
    const TARGET& constCast() {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }
};

struct NodeGroupCheckpointState {
    std::vector<common::column_id_t> columnIDs;
    std::vector<Column*> columns;
    PageAllocator& pageAllocator;
    MemoryManager* mm;

    const transaction::Transaction* transaction;
    // Snapshot-horizon floor for MVCC version retention (INVALID_TRANSACTION = none open:
    // checkpoint wipes version metadata as before). Ignored by CSR groups in this phase.

    common::transaction_t retentionHorizon = common::INVALID_TRANSACTION;
    // Open-reader start timestamps captured alongside the horizon.
    // CSR groups use the set to cover and prune retained pre-checkpoint snapshots;
    // regular groups ignore it.
    std::vector<common::transaction_t> openStartTSs;

    NodeGroupCheckpointState(std::vector<common::column_id_t> columnIDs,
        std::vector<Column*> columns, PageAllocator& pageAllocator, MemoryManager* mm,
        const transaction::Transaction* transaction = nullptr)
        : columnIDs{std::move(columnIDs)}, columns{std::move(columns)},
          pageAllocator{pageAllocator}, mm{mm}, transaction{transaction} {}
    virtual ~NodeGroupCheckpointState() = default;

    template<typename T>
    const T& cast() const {
        return common::dynamic_cast_checked<const T&>(*this);
    }
    template<typename T>
    T& cast() {
        return common::dynamic_cast_checked<T&>(*this);
    }
};

struct NodeGroupScanResult {

    common::row_idx_t startRow = common::INVALID_ROW_IDX;
    common::row_idx_t numRows = 0;

    constexpr NodeGroupScanResult() noexcept = default;
    constexpr NodeGroupScanResult(common::row_idx_t startRow, common::row_idx_t numRows) noexcept
        : startRow{startRow}, numRows{numRows} {}

    bool operator==(const NodeGroupScanResult& other) const {
        return startRow == other.startRow && numRows == other.numRows;
    }
};

static auto NODE_GROUP_SCAN_EMPTY_RESULT = NodeGroupScanResult{};

struct TableScanState;
class NodeGroup {
public:
    NodeGroup(MemoryManager& mm, const common::node_group_idx_t nodeGroupIdx,
        const bool enableCompression, std::vector<common::LogicalType> dataTypes,
        common::row_idx_t capacity = common::StorageConfig::NODE_GROUP_SIZE,
        NodeGroupDataFormat format = NodeGroupDataFormat::REGULAR)
        : mm{mm}, nodeGroupIdx{nodeGroupIdx}, format{format}, enableCompression{enableCompression},
          numRows{0}, nextRowToAppend{0}, capacity{capacity}, dataTypes{std::move(dataTypes)} {}
    NodeGroup(MemoryManager& mm, const common::node_group_idx_t nodeGroupIdx,
        const bool enableCompression, std::unique_ptr<ChunkedNodeGroup> chunkedNodeGroup,
        common::row_idx_t capacity = common::StorageConfig::NODE_GROUP_SIZE,
        NodeGroupDataFormat format = NodeGroupDataFormat::REGULAR)
        : mm{mm}, nodeGroupIdx{nodeGroupIdx}, format{format}, enableCompression{enableCompression},
          numRows{chunkedNodeGroup->getStartRowIdx() + chunkedNodeGroup->getNumRows()},
          nextRowToAppend{numRows}, capacity{capacity} {
        for (auto i = 0u; i < chunkedNodeGroup->getNumColumns(); i++) {
            dataTypes.push_back(chunkedNodeGroup->getColumnChunk(i).getDataType().copy());
        }
        const auto lock = chunkedGroups.lock();
        chunkedGroups.appendGroup(lock, std::move(chunkedNodeGroup));
    }
    NodeGroup(MemoryManager& mm, const common::node_group_idx_t nodeGroupIdx,
        const bool enableCompression, common::row_idx_t capacity, NodeGroupDataFormat format)
        : mm{mm}, nodeGroupIdx{nodeGroupIdx}, format{format}, enableCompression{enableCompression},
          numRows{0}, nextRowToAppend{0}, capacity{capacity} {}
    virtual ~NodeGroup() = default;

    virtual bool isEmpty() const { return numRows.load() == 0; }
    // In memory or, for a CSR node group, in its persistent chunked group.
    virtual bool hasRows() const { return numRows.load() != 0; }
    virtual common::row_idx_t getNumRows() const { return numRows.load(); }
    void moveNextRowToAppend(common::row_idx_t numRowsToAppend) {
        nextRowToAppend += numRowsToAppend;
    }
    common::row_idx_t getNumRowsLeftToAppend() const { return capacity - nextRowToAppend; }
    bool isFull() const { return numRows.load() == capacity; }
    const std::vector<common::LogicalType>& getDataTypes() const { return dataTypes; }
    NodeGroupDataFormat getFormat() const { return format; }
    common::row_idx_t append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, ChunkedNodeGroup& chunkedGroup,
        common::row_idx_t startRowIdx, common::row_idx_t numRowsToAppend);
    common::row_idx_t append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, InMemChunkedNodeGroup& chunkedGroup,
        common::row_idx_t startRowIdx, common::row_idx_t numRowsToAppend);
    common::row_idx_t append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs,
        std::span<const ColumnChunkData*> chunkedGroup, common::row_idx_t startRowIdx,
        common::row_idx_t numRowsToAppend);
    common::row_idx_t append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs,
        std::span<const ColumnChunk*> chunkedGroup, common::row_idx_t startRowIdx,
        common::row_idx_t numRowsToAppend);
    void append(const transaction::Transaction* transaction,
        const std::vector<common::ValueVector*>& vectors, common::row_idx_t startRowIdx,
        common::row_idx_t numRowsToAppend);

    void merge(transaction::Transaction* transaction,
        std::unique_ptr<ChunkedNodeGroup> chunkedGroup);

    virtual void initializeScanState(const transaction::Transaction* transaction,
        TableScanState& state) const;
    void initializeScanState(const transaction::Transaction* transaction,
        const common::SharedMutexUniqLock& lock, TableScanState& state) const;
    void initializeScanState(const transaction::Transaction* transaction,
        const common::SharedLock& lock, TableScanState& state) const;
    virtual NodeGroupScanResult scan(const transaction::Transaction* transaction,
        TableScanState& state) const;

    virtual NodeGroupScanResult scan(transaction::Transaction* transaction, TableScanState& state,
        common::offset_t startOffsetInGroup, common::offset_t numRowsToScan) const;

    bool lookup(const transaction::Transaction* transaction, const TableScanState& state,
        common::sel_t posInSel = 0) const;
    // TODO(Guodong): These should be merged together with `lookup`.
    bool lookupMultiple(const common::SharedMutexUniqLock& lock,
        const transaction::Transaction* transaction, const TableScanState& state) const;
    bool lookupMultiple(const transaction::Transaction* transaction,
        const TableScanState& state) const;
    common::sel_t lookupRange(const transaction::Transaction* transaction,
        const TableScanState& state, common::sel_t startInSel, common::sel_t endInSel) const;

    void update(const transaction::Transaction* transaction, common::row_idx_t rowIdxInGroup,
        common::column_id_t columnID, const common::ValueVector& propertyVector,
        const VersionRecordHandler* versionRecordHandler);
    bool hasUpdateConflict(const transaction::Transaction* transaction,
        common::row_idx_t rowIdxInGroup, common::column_id_t columnID) const;
    bool delete_(const transaction::Transaction* transaction, common::row_idx_t rowIdxInGroup);

    bool hasDeletions(const transaction::Transaction* transaction) const;
    virtual void addColumn(TableAddColumnState& addColumnState, PageAllocator* pageAllocator,
        ColumnStats* newColumnStats);

    void swapColumns(common::column_id_t lhs, common::column_id_t rhs) {
        DASSERT(lhs < dataTypes.size() && rhs < dataTypes.size());
        std::swap(dataTypes[lhs], dataTypes[rhs]);
        const auto lock = chunkedGroups.lock();
        for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
            chunkedGroup->swapColumns(lhs, rhs);
        }
    }

    void applyFuncToChunkedGroups(version_record_handler_op_t func, common::row_idx_t startRow,
        common::row_idx_t numRows, common::transaction_t commitTS) const;
    virtual void rollbackInsert(common::row_idx_t startRow);
    void reclaimStorage(PageAllocator& pageAllocator) const;
    virtual void reclaimStorage(PageAllocator& pageAllocator,
        const common::SharedMutexUniqLock& lock) const;

    virtual void checkpoint(MemoryManager& memoryManager, NodeGroupCheckpointState& state);

    uint64_t getEstimatedMemoryUsage() const;

    virtual void serialize(common::Serializer& serializer);
    static std::unique_ptr<NodeGroup> deserialize(MemoryManager& mm, common::Deserializer& deSer,
        const std::vector<common::LogicalType>& columnTypes);

    common::node_group_idx_t getNumChunkedGroups() const {
        const auto lock = chunkedGroups.lock();
        return chunkedGroups.getNumGroups(lock);
    }
    ChunkedNodeGroup* getChunkedNodeGroup(common::node_group_idx_t groupIdx) const {
        const auto lock = chunkedGroups.lock();
        return chunkedGroups.getGroup(lock, groupIdx);
    }
    // True when any chunked group still carries a retention horizon from an earlier
    // pinned checkpoint. Used to force a reclaiming checkpoint after the readers drain,
    // even when the table epoch is unchanged.
    bool hasRetainedHorizon() const;
    // Folds committed update chains below `horizon` into in-memory bases (see
    // ColumnChunk::vacuumInMemoryUpdates). Returns true when any chain data was reclaimed.
    virtual bool vacuumInMemoryUpdates(common::transaction_t horizon);

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }
    template<class TARGET>
    const TARGET& cast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }

    // Holds the chunked-groups lock while it reads the chunked group and its version info: a
    // checkpoint replaces and frees them, and a concurrent delete may create the version info.
    bool isVisible(const transaction::Transaction* transaction,
        common::row_idx_t rowIdxInGroup) const;
    // Rows from the start of the group that isVisible accepts, counted in whole vectors. A vector
    // without version info costs one check; one with deletions is read row by row.
    common::row_idx_t getNumLeadingVisibleRows(const transaction::Transaction* transaction) const;
    bool isDeleted(const transaction::Transaction* transaction,
        common::offset_t offsetInGroup) const;
    bool isInserted(const transaction::Transaction* transaction,
        common::offset_t offsetInGroup) const;
    common::transaction_t getDeleteCommitTS(common::row_idx_t rowIdxInGroup) const;
    bool hasRetainedUpdatesForColumn(common::column_id_t columnID,
        common::transaction_t horizon) const;

    common::node_group_idx_t getNodeGroupIdx() const { return nodeGroupIdx; }

protected:
    static constexpr auto INVALID_CHUNKED_GROUP_IDX = UINT32_MAX;
    static constexpr auto INVALID_START_ROW_IDX = UINT64_MAX;

protected:
    void checkpointDataTypesNoLock(const NodeGroupCheckpointState& state);

private:
    // The caller holds the chunked-groups lock (the "NoLock" means it takes none itself).
    std::pair<common::idx_t, common::row_idx_t> findChunkedGroupIdxFromRowIdxNoLock(
        common::row_idx_t rowIdx) const;
    ChunkedNodeGroup* findChunkedGroupFromRowIdx(const common::SharedMutexUniqLock& lock,
        common::row_idx_t rowIdx) const;
    ChunkedNodeGroup* findChunkedGroupFromRowIdx(const common::SharedLock& lock,
        common::row_idx_t rowIdx) const;
    bool lookup(const common::SharedMutexUniqLock& lock,
        const transaction::Transaction* transaction, const TableScanState& state,
        common::sel_t posInSel) const;

    std::unique_ptr<ChunkedNodeGroup> checkpointInMemOnly(MemoryManager& memoryManager,
        const common::SharedMutexUniqLock& lock, const NodeGroupCheckpointState& state) const;
    std::unique_ptr<ChunkedNodeGroup> checkpointInMemAndOnDisk(MemoryManager& memoryManager,
        const common::SharedMutexUniqLock& lock, NodeGroupCheckpointState& state) const;
    std::unique_ptr<VersionInfo> checkpointVersionInfo(const common::SharedMutexUniqLock& lock,
        const transaction::Transaction* transaction,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION) const;
    // Retention helpers (all under the group lock; writers are drained by the gate).
    // True when any update chain still filters readers at the horizon.
    bool hasRetainedUpdateNodes(const common::SharedMutexUniqLock& lock,
        common::transaction_t horizon) const;
    // Captures retention state (plans + pre-rewrite base values) for the persistent
    // group's chunks, indexed by column. Must run before the page-rewrite phase. Base
    // values are read through the columns (page path): on-disk chunk buffers and null
    // masks are not positionally readable.
    std::vector<UpdateRetentionCapture> capturePersistentUpdateRetention(
        const common::SharedMutexUniqLock& lock, MemoryManager& memoryManager,
        const NodeGroupCheckpointState& state, common::transaction_t horizon) const;
    // Retains update chains on the checkpointed group: in-place filtering for the
    // persistent region plus transplants from in-memory sources for appended rows.
    void applyRetainedUpdates(const common::SharedMutexUniqLock& lock,
        ChunkedNodeGroup& checkpointedGroup, const NodeGroupCheckpointState& state,
        common::transaction_t horizon, std::vector<UpdateRetentionCapture>&& persistentCaptures,
        bool hadPersistentData, common::row_idx_t numPersistentRows) const;

    template<ResidencyState SCAN_RESIDENCY_STATE>
    common::row_idx_t getNumResidentRows(const common::SharedMutexUniqLock& lock) const;
    template<ResidencyState SCAN_RESIDENCY_STATE>
    std::unique_ptr<InMemChunkedNodeGroup> scanAllInsertedAndVersions(MemoryManager& memoryManager,
        const common::SharedMutexUniqLock& lock, const std::vector<common::column_id_t>& columnIDs,
        const std::vector<const Column*>& columns,
        const transaction::Transaction* transaction) const;

    virtual NodeGroupScanResult scanInternal(const common::SharedLock& lock,
        transaction::Transaction* transaction, TableScanState& state,
        common::offset_t startOffsetInGroup, common::offset_t numRowsToScan) const;

    common::row_idx_t getStartRowIdxInGroupNoLock() const;
    common::row_idx_t getStartRowIdxInGroup(const common::SharedMutexUniqLock& lock) const;

    void refreshScanStateIfCheckpointed(const common::SharedMutexUniqLock& lock,
        const TableScanState& state) const;
    void refreshScanStateIfCheckpointed(const common::SharedLock& lock,
        const TableScanState& state) const;

    void scanCommittedUpdatesForColumn(std::vector<ChunkCheckpointState>& chunkCheckpointStates,
        MemoryManager& memoryManager, const common::SharedMutexUniqLock& lock,
        common::column_id_t columnID, const Column* column,
        const transaction::Transaction* transaction) const;

protected:
    MemoryManager& mm;
    common::node_group_idx_t nodeGroupIdx;
    NodeGroupDataFormat format;
    bool enableCompression;
    std::atomic<common::row_idx_t> numRows;
    // `nextRowToAppend` is a cursor to allow us to pre-reserve a set of rows to append before
    // acutally appending data. This is an optimization to reduce lock-contention when appending in
    // parallel.
    // TODO(Guodong): Remove this field.
    common::row_idx_t nextRowToAppend;
    common::row_idx_t capacity;
    std::vector<common::LogicalType> dataTypes;
    GroupCollection<ChunkedNodeGroup> chunkedGroups;
    // Number of times this node group has been checkpointed. A checkpoint replaces the chunked
    // groups and rewrites their on-disk metadata, so scan states initialized before it are stale.
    // Protected by the chunkedGroups lock.
    uint64_t numCheckpoints = 0;
};

} // namespace storage
} // namespace lbug
