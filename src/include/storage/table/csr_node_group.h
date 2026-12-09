#pragma once

#include <array>
#include <bitset>
#include <memory>
#include <vector>

#include "common/constants.h"
#include "common/system_config.h"
#include "storage/enums/csr_node_group_scan_source.h"
#include "storage/table/csr_chunked_node_group.h"
#include "storage/table/node_group.h"
#include "storage/table/page_reclaim_deferral.h"

namespace lbug {
namespace transaction {
class Transaction;
}
namespace storage {
class MemoryManager;

using row_idx_vec_t = std::vector<common::row_idx_t>;

struct csr_list_t {
    common::row_idx_t startRow = common::INVALID_ROW_IDX;
    common::length_t length = 0;
};

// Store rows of a CSR list.
// If rows of the CSR list are stored in a sequential order, then `isSequential` is set to true.
// rowIndices consists of startRowIdx and length.
// Otherwise, rowIndices records the row indices of each row in the CSR list.
struct NodeCSRIndex {
    // TODO(Guodong): Should seperate `isSequential` and `rowIndices` to two different data
    // structures. so the struct can be more space efficient.
    bool isSequential = false;
    row_idx_vec_t rowIndices; // TODO(Guodong): Should optimze the vector to a more space-efficient
                              // data structure.

    bool isEmpty() const { return getNumRows() == 0; }
    common::row_idx_t getNumRows() const {
        if (isSequential) {
            return rowIndices[1];
        }
        return rowIndices.size();
    }
    row_idx_vec_t getRows() const {
        if (isSequential) {
            row_idx_vec_t result;
            result.reserve(rowIndices[1]);
            for (common::row_idx_t i = 0u; i < rowIndices[1]; ++i) {
                result.push_back(i + rowIndices[0]);
            }
            return result;
        }
        return rowIndices;
    }

    void clear() {
        isSequential = false;
        rowIndices.clear();
    }

    void turnToNonSequential() {
        if (isSequential) {
            row_idx_vec_t newIndices;
            newIndices.reserve(rowIndices[1]);
            for (common::row_idx_t i = 0u; i < rowIndices[1]; ++i) {
                newIndices.push_back(i + rowIndices[0]);
            }
            rowIndices = std::move(newIndices);
            isSequential = false;
        }
    }
    void setInvalid(common::idx_t idx) {
        DASSERT(!isSequential);
        DASSERT(idx < rowIndices.size());
        rowIndices[idx] = common::INVALID_ROW_IDX;
    }
};

// TODO(Guodong): Split CSRIndex into two levels: one level per csr leaf region, another per node
// under the leaf region. This should be more space efficient.
struct CSRIndex {
    std::array<NodeCSRIndex, common::StorageConfig::NODE_GROUP_SIZE> indices;

    common::row_idx_t getNumRows(common::offset_t offset) const {
        return indices[offset].getNumRows();
    }

    common::offset_t getMaxOffsetWithRels() const {
        common::offset_t maxOffset = 0;
        for (auto i = 0u; i < indices.size(); i++) {
            if (!indices[i].isEmpty()) {
                maxOffset = i;
            }
        }
        return maxOffset;
    }
};

// TODO(Guodong): Serialize the info to disk. This should be a config per node group.
struct PackedCSRInfo {
    static_assert(common::StorageConfig::NODE_GROUP_SIZE_LOG2 >
                  common::StorageConfig::CSR_LEAF_REGION_SIZE_LOG2);
    uint64_t calibratorTreeHeight = common::StorageConfig::NODE_GROUP_SIZE_LOG2 -
                                    common::StorageConfig::CSR_LEAF_REGION_SIZE_LOG2;
    double highDensityStep = (common::StorageConstants::LEAF_HIGH_CSR_DENSITY -
                                 common::StorageConstants::PACKED_CSR_DENSITY) /
                             static_cast<double>(calibratorTreeHeight);

    constexpr PackedCSRInfo() noexcept = default;
};

class CSRNodeGroup;
struct RelTableScanState;

// What one rel scan started with. Checkpoint may replace the live CSR node group;
// the scan keeps reading these objects until it moves to another node group, releases
// the pin, or the scan state is destroyed.
struct CSRNodeGroupScanPin {
    std::shared_ptr<ChunkedNodeGroup> persistent;
    std::shared_ptr<CSRIndex> index;
    std::vector<std::shared_ptr<ChunkedNodeGroup>> inMemGroups;
    std::shared_ptr<PageReclaimDeferral> pages;

    // Set by every capture, including one of an empty node group.
    bool isHeld() const { return pages != nullptr; }
    void release() {
        persistent.reset();
        index.reset();
        inMemGroups.clear();
        pages.reset();
    }
};

struct CSRNodeGroupScanState final : NodeGroupScanState {
    // Cached offsets and lengths for a sequence of CSR lists within the current vector of
    // boundNodes.
    std::unique_ptr<InMemChunkedCSRHeader> header;

    std::optional<std::bitset<common::DEFAULT_VECTOR_CAPACITY>> cachedScannedVectorsSelBitset;
    // The total number of rows (i.e., rels) in the current node group.
    common::row_idx_t numTotalRows;
    // The number of rows (i.e., rels) that have been scanned so far in current node group.
    common::row_idx_t numCachedRows;
    common::row_idx_t nextCachedRowToScan;
    // Entries decoded and partial decodes (spans or cluster sets) so far for the current node
    // group's header.
    common::offset_t numHeaderEntriesDecoded = 0;
    common::idx_t numHeaderSpansDecoded = 0;

    // States at the csr list level. Cached during scan over a single csr list.
    NodeCSRIndex inMemCSRList;

    CSRNodeGroupScanSource source;
    CSRNodeGroupScanPin pin;

    // This is for local scan state where we don't need `header`.
    explicit CSRNodeGroupScanState()
        : header{nullptr}, numTotalRows{0}, numCachedRows{0}, nextCachedRowToScan{0},
          source{CSRNodeGroupScanSource::COMMITTED_PERSISTENT} {}
    explicit CSRNodeGroupScanState(common::idx_t numChunks)
        : NodeGroupScanState{numChunks}, header{nullptr}, numTotalRows{0}, numCachedRows{0},
          nextCachedRowToScan{0}, source{CSRNodeGroupScanSource::COMMITTED_PERSISTENT} {}
    explicit CSRNodeGroupScanState(MemoryManager& mm, bool randomLookup = false)
        : numTotalRows{0}, numCachedRows{0}, nextCachedRowToScan{0},
          source{CSRNodeGroupScanSource::COMMITTED_PERSISTENT} {
        header = std::make_unique<InMemChunkedCSRHeader>(mm, false,
            randomLookup ? 1 : common::StorageConfig::NODE_GROUP_SIZE);
    }

    bool tryScanCachedTuples(RelTableScanState& tableScanState);

    // Multi-parent variant of tryScanCachedTuples (packedMultiParentScan): serves the children
    // of as many consecutive parents as fit into one output batch. On success the batch is
    // described by the output chunk's (filtered) selection vector plus
    // RelTableScanState::packedChildOffsets (prefix sum over the served parents) and the bound
    // node vector's chunk state, which holds the served parents in its selection vector. See
    // docs/multi_parent_lifetime.md.
    bool tryScanCachedTuplesPacked(RelTableScanState& tableScanState);

    // Copies rows into the cache starting in the current bound node's list and running through
    // the next lists up to a gap (see refillEnd), or moves past that node when its list is empty
    // or already scanned. False once the batch has no rows left.
    bool refillCache(const transaction::Transaction* transaction,
        RelTableScanState& tableScanState);
};

struct CSRNodeGroupCheckpointState final : NodeGroupCheckpointState {
    Column* csrOffsetColumn;
    Column* csrLengthColumn;

    std::unique_ptr<InMemChunkedCSRHeader> oldHeader;
    std::unique_ptr<InMemChunkedCSRHeader> newHeader;

    CSRNodeGroupCheckpointState(std::vector<common::column_id_t> columnIDs,
        std::vector<Column*> columns, PageAllocator& pageAllocator, MemoryManager* mm,
        Column* csrOffsetCol, Column* csrLengthCol)
        : NodeGroupCheckpointState{std::move(columnIDs), std::move(columns), pageAllocator, mm},
          csrOffsetColumn{csrOffsetCol}, csrLengthColumn{csrLengthCol} {}
};

static constexpr common::column_id_t NBR_ID_COLUMN_ID = 0;
static constexpr common::column_id_t REL_ID_COLUMN_ID = 1;

// A pre-checkpoint CSR snapshot retained for parked readers. Covers readers whose start
// timestamp falls in [floorTS, snapshotTS]: the group objects carry full version history,
// so snapshot resolution at any startTS in the interval is exact. Entries are pruned once
// no open reader falls in their interval, and are never serialized (reopen starts empty).
struct RetainedCSRSnapshot {
    common::transaction_t snapshotTS = 0;
    common::transaction_t floorTS = 0;
    std::shared_ptr<ChunkedNodeGroup> persistent;
    std::shared_ptr<CSRIndex> index;
    std::vector<std::shared_ptr<ChunkedNodeGroup>> inMemGroups;
    std::shared_ptr<PageReclaimDeferral> pages;
};

// Data in a CSRNodeGroup is organized as follows:
// - persistent data: checkpointed data or flushed data from batch insert. `persistentChunkGroup`.
// - transient data: data that is being committed but kept in memory. `chunkedGroups`.
// Persistent data are organized in CSR format.
// Transient data are organized similar to normal node groups. Tuples are always appended to the end
// of `chunkedGroups`. We keep an extra csrIndex to track the vector of row indices for each bound
// node.
class CSRNodeGroup final : public NodeGroup {
public:
    static constexpr PackedCSRInfo DEFAULT_PACKED_CSR_INFO{};

    CSRNodeGroup(MemoryManager& mm, const common::node_group_idx_t nodeGroupIdx,
        const bool enableCompression, std::vector<common::LogicalType> dataTypes)
        : NodeGroup{mm, nodeGroupIdx, enableCompression, std::move(dataTypes),
              common::INVALID_OFFSET, NodeGroupDataFormat::CSR} {}
    CSRNodeGroup(MemoryManager& mm, const common::node_group_idx_t nodeGroupIdx,
        const bool enableCompression, std::unique_ptr<ChunkedNodeGroup> chunkedNodeGroup)
        : NodeGroup{mm, nodeGroupIdx, enableCompression, common::INVALID_OFFSET,
              NodeGroupDataFormat::CSR},
          persistentChunkGroup{std::move(chunkedNodeGroup)} {
        for (auto i = 0u; i < persistentChunkGroup->getNumColumns(); i++) {
            dataTypes.push_back(persistentChunkGroup->getColumnChunk(i).getDataType().copy());
        }
    }

    void initializeScanState(const transaction::Transaction* transaction,
        TableScanState& state) const override;
    NodeGroupScanResult scan(const transaction::Transaction* transaction,
        TableScanState& state) const override;

    void appendChunkedCSRGroup(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, InMemChunkedCSRNodeGroup& chunkedGroup);
    void append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, common::offset_t boundOffsetInGroup,
        std::span<const ColumnChunk*> chunks, common::row_idx_t startRowInChunks,
        common::row_idx_t numRows);

    void update(const transaction::Transaction* transaction, CSRNodeGroupScanSource source,
        common::row_idx_t rowIdxInGroup, common::column_id_t columnID,
        const common::ValueVector& propertyVector,
        const VersionRecordHandler* versionRecordHandler);
    bool lookupRow(const transaction::Transaction* transaction, CSRNodeGroupScanSource source,
        common::row_idx_t rowIdxInGroup, const TableScanState& state,
        NodeGroupScanState& nodeGroupScanState, common::sel_t posInOutput) const;
    bool delete_(const transaction::Transaction* transaction, CSRNodeGroupScanSource source,
        common::row_idx_t rowIdxInGroup);
    bool isCommittedRowDeleted(const transaction::Transaction* transaction,
        CSRNodeGroupScanSource source, common::row_idx_t rowIdxInGroup) const;

    void addColumn(TableAddColumnState& addColumnState, PageAllocator* pageAllocator,
        ColumnStats* newColumnStats) override;

    void checkpoint(MemoryManager& memoryManager, NodeGroupCheckpointState& state) override;
    void reclaimStorage(PageAllocator& pageAllocator,
        const common::SharedMutexUniqLock& lock) const override;
    bool vacuumInMemoryUpdates(common::transaction_t horizon) override;

    bool isEmpty() const override { return !persistentChunkGroup && NodeGroup::isEmpty(); }
    bool hasRows() const override {
        return NodeGroup::hasRows() ||
               (persistentChunkGroup && persistentChunkGroup->getNumRows() != 0);
    }
    void rollbackInsert(common::row_idx_t startRow) override;

    ChunkedNodeGroup* getPersistentChunkedGroup() const { return persistentChunkGroup.get(); }
    const CSRIndex* getCSRIndex() const { return csrIndex.get(); }
    // The groups a scan by the transaction reads, as initializeScanState pins them.
    CSRNodeGroupScanPin captureScanPin(const transaction::Transaction* transaction) const;
    // Number of retained pre-checkpoint snapshots (observability and test hook).
    size_t getNumRetainedSnapshots() const;
    void setPersistentChunkedGroup(std::unique_ptr<ChunkedNodeGroup> chunkedNodeGroup) {
        DASSERT(chunkedNodeGroup->getFormat() == NodeGroupDataFormat::CSR);
        // A scan copies this pointer under the group lock when it starts (captureLiveScanPin).
        const auto lock = chunkedGroups.lock();
        persistentChunkGroup = std::move(chunkedNodeGroup);
    }

    void serialize(common::Serializer& serializer) override;

private:
    void initScanForCommittedPersistent(const transaction::Transaction* transaction,
        RelTableScanState& relScanState, CSRNodeGroupScanState& nodeGroupScanState) const;
    static void initScanForCommittedInMem(RelTableScanState& relScanState,
        CSRNodeGroupScanState& nodeGroupScanState);

    static void updateCSRIndex(CSRIndex& index, common::offset_t boundNodeOffsetInGroup,
        common::row_idx_t startRow, common::length_t length);

    NodeGroupScanResult scanCommittedPersistent(const transaction::Transaction* transaction,
        RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const;
    NodeGroupScanResult scanCommittedPersistentWithCache(
        const transaction::Transaction* transaction, RelTableScanState& tableState,
        CSRNodeGroupScanState& nodeGroupScanState) const;
    NodeGroupScanResult scanCommittedPersistentWithoutCache(
        const transaction::Transaction* transaction, RelTableScanState& tableState,
        CSRNodeGroupScanState& nodeGroupScanState) const;

    NodeGroupScanResult scanCommittedInMem(const transaction::Transaction* transaction,
        RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const;
    NodeGroupScanResult scanCommittedInMemSequential(const transaction::Transaction* transaction,
        const RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const;
    NodeGroupScanResult scanCommittedInMemRandom(const transaction::Transaction* transaction,
        const RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const;

    void captureLiveScanPin(const common::SharedMutexUniqLock& lock,
        CSRNodeGroupScanPin& pin) const;
    // Fill the scan pin from the oldest retained snapshot covering the transaction, or from
    // the live group when none does (including a null transaction). Parked readers thus
    // re-resolve their exact pre-checkpoint state after checkpoints they sat out.
    void captureRoutedScanPin(const common::SharedMutexUniqLock& lock,
        const transaction::Transaction* transaction, CSRNodeGroupScanPin& pin) const;
    void pruneRetainedSnapshotsNoLock(const std::vector<common::transaction_t>& openStartTSs);
    bool needsRetainedSnapshotNoLock(const std::vector<common::transaction_t>& openStartTSs) const;
    CSRIndex& getCSRIndexForAppend(const common::SharedMutexUniqLock& lock);

    void checkpointInMemOnly(const common::SharedMutexUniqLock& lock,
        NodeGroupCheckpointState& state);
    void checkpointInMemAndOnDisk(const common::SharedMutexUniqLock& lock,
        NodeGroupCheckpointState& state);

    void populateCSRLengthInMemOnly(const common::SharedMutexUniqLock& lock,
        common::offset_t numNodes, const CSRNodeGroupCheckpointState& csrState);

    void collectRegionChangesAndUpdateHeaderLength(const common::SharedMutexUniqLock& lock,
        CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const;
    void collectInMemRegionChangesAndUpdateHeaderLength(const common::SharedMutexUniqLock& lock,
        CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const;
    void collectOnDiskRegionChangesAndUpdateHeaderLength(const common::SharedMutexUniqLock& lock,
        CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const;

    std::vector<CSRRegion> collectLeafRegionsAndCSRLength(const common::SharedMutexUniqLock& lock,
        const CSRNodeGroupCheckpointState& csrState) const;
    void collectPersistentUpdatesInRegion(CSRRegion& region,
        const CSRNodeGroupCheckpointState& csrState) const;

    common::row_idx_t getNumDeletionsForNodeInPersistentData(common::offset_t nodeOffset,
        const CSRNodeGroupCheckpointState& csrState) const;

    static void redistributeCSRRegions(const CSRNodeGroupCheckpointState& csrState,
        const std::vector<CSRRegion>& leafRegions);
    static std::vector<CSRRegion> mergeRegionsToCheckpoint(
        const CSRNodeGroupCheckpointState& csrState, const std::vector<CSRRegion>& leafRegions);
    static bool isWithinDensityBound(const InMemChunkedCSRHeader& header,
        const std::vector<CSRRegion>& leafRegions, const CSRRegion& region);

    void checkpointColumn(const common::SharedMutexUniqLock& lock, common::idx_t columnIdx,
        const CSRNodeGroupCheckpointState& csrState, const std::vector<CSRRegion>& regions) const;
    std::vector<ChunkCheckpointState> checkpointColumnInRegion(
        const common::SharedMutexUniqLock& lock, common::column_id_t columnID, Column* column,
        const CSRNodeGroupCheckpointState& csrState, const CSRRegion& region) const;
    void checkpointCSRHeaderColumns(const CSRNodeGroupCheckpointState& csrState) const;
    void finalizeCheckpoint(const common::SharedMutexUniqLock& lock);

private:
    std::shared_ptr<ChunkedNodeGroup> persistentChunkGroup;
    std::shared_ptr<CSRIndex> csrIndex;
    // Retained pre-checkpoint snapshots for parked readers, in creation order, guarded by
    // the chunkedGroups lock (checkpoint holds it; scan capture takes it; no new lock).
    mutable std::vector<RetainedCSRSnapshot> retainedSnapshots;
    // Snapshot timestamp of the last checkpoint that reset this group: the coverage floor
    // for the next retained snapshot. Stale is safe (over-covers); never the horizon.
    mutable common::transaction_t lastCollapseTS = 0;
    // Copied into a scan pin when a scan starts on this node group. use_count > 1 means a
    // scan still names the pages this checkpoint would reclaim or overwrite.
    mutable std::shared_ptr<PageReclaimDeferral> scanPagePin;
};

} // namespace storage
} // namespace lbug
