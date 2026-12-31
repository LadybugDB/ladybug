#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <vector>

#include "common/types/types.h"
#include "storage/index/hash_index.h"
#include "storage/index/in_mem_pk_hash_index.h"
#include "storage/predicate/column_predicate.h"
#include "storage/table/node_group_collection.h"
#include "storage/table/table.h"

namespace lbug {
namespace evaluator {
class ExpressionEvaluator;
} // namespace evaluator

namespace catalog {
class NodeTableCatalogEntry;
} // namespace catalog

namespace transaction {
class Transaction;
struct UncommittedNodeCopyRange;
} // namespace transaction

namespace storage {

class ArtKey;
class LocalNodeTable;

struct LBUG_API NodeTableScanState : TableScanState {
    NodeTableScanState(common::ValueVector* nodeIDVector,
        std::vector<common::ValueVector*> outputVectors,
        std::shared_ptr<common::DataChunkState> outChunkState)
        : TableScanState{nodeIDVector, std::move(outputVectors), std::move(outChunkState)} {
        nodeGroupScanState = std::make_unique<NodeGroupScanState>(this->columnIDs.size());
    }

    void setToTable(const transaction::Transaction* transaction, Table* table_,
        std::vector<common::column_id_t> columnIDs_,
        std::vector<ColumnPredicateSet> columnPredicateSets_ = {},
        common::RelDataDirection direction = common::RelDataDirection::INVALID) override;

    bool scanNext(transaction::Transaction* transaction) override;

    NodeGroupScanResult scanNext(transaction::Transaction* transaction,
        common::offset_t startOffset, common::offset_t numNodes);
};

// There is a vtable bug related to the Apple clang v15.0.0+. Adding the `FINAL` specifier to
// derived class causes casting failures in Apple platform.
struct LBUG_API NodeTableInsertState : TableInsertState {
    common::ValueVector& nodeIDVector;
    const common::ValueVector& pkVector;
    std::vector<std::unique_ptr<Index::InsertState>> indexInsertStates;
    std::vector<std::shared_ptr<IndexHolder>> indexHolders;

    NodeTableInsertState(common::ValueVector& nodeIDVector, const common::ValueVector& pkVector,
        std::vector<common::ValueVector*> propertyVectors)
        : TableInsertState{std::move(propertyVectors)}, nodeIDVector{nodeIDVector},
          pkVector{pkVector} {}

    NodeTableInsertState(const NodeTableInsertState&) = delete;
};

struct LBUG_API NodeTableUpdateState : TableUpdateState {
    common::ValueVector& nodeIDVector;
    std::vector<std::unique_ptr<Index::UpdateState>> indexUpdateState;
    std::vector<std::shared_ptr<IndexHolder>> indexHolders;

    NodeTableUpdateState(common::column_id_t columnID, common::ValueVector& nodeIDVector,
        common::ValueVector& propertyVector)
        : TableUpdateState{columnID, propertyVector}, nodeIDVector{nodeIDVector} {}

    NodeTableUpdateState(const NodeTableUpdateState&) = delete;

    bool needToUpdateIndex(common::idx_t idx) const {
        return idx < indexUpdateState.size() && indexUpdateState[idx] != nullptr;
    }
};

struct NodeDeleteConstraintHelper;

struct LBUG_API NodeTableDeleteState : TableDeleteState {
    common::ValueVector& nodeIDVector;
    common::ValueVector& pkVector;
    bool updateConstraintIndexes = true;
    NodeDeleteConstraintHelper* constraintHelper = nullptr;

    explicit NodeTableDeleteState(common::ValueVector& nodeIDVector, common::ValueVector& pkVector)
        : nodeIDVector{nodeIDVector}, pkVector{pkVector} {}
};

class NodeTable;
struct IndexScanHelper {
    explicit IndexScanHelper(NodeTable* table, Index* index) : table{table}, index(index) {}
    virtual ~IndexScanHelper() = default;

    virtual std::unique_ptr<NodeTableScanState> initScanState(
        const transaction::Transaction* transaction, common::DataChunk& dataChunk);
    virtual bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<common::ValueVector*>& scannedVectors) = 0;

    NodeTable* table;
    Index* index;
    common::node_group_idx_t currentNodeGroupIdx = common::INVALID_NODE_GROUP_IDX;
};

class NodeTableVersionRecordHandler final : public VersionRecordHandler {
public:
    NodeTableVersionRecordHandler(NodeTable* table, catalog::Catalog* ownerCatalog);

    void applyFuncToChunkedGroups(version_record_handler_op_t func,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, common::transaction_t commitTS) const override;
    void rollbackInsert(main::ClientContext* context, common::node_group_idx_t nodeGroupIdx,
        common::row_idx_t startRow, common::row_idx_t numRows) const override;
    void onCommittedChange() const override;

private:
    NodeTable* table;
};

class ShadowFile;
class StorageManager;

class LBUG_API NodeTable : public Table {
public:
    NodeTable(const StorageManager* storageManager,
        const catalog::NodeTableCatalogEntry* nodeTableEntry, MemoryManager* mm);
    ~NodeTable() override;

    common::row_idx_t getNumTotalRows(const transaction::Transaction* transaction) override;

    void initScanState(transaction::Transaction* transaction, TableScanState& scanState,
        bool resetCachedBoundNodeIDs = true) const override;
    void initScanState(transaction::Transaction* transaction, TableScanState& scanState,
        [[maybe_unused]] common::table_id_t tableID, common::offset_t startOffset) const;

    // Virtual method for operator-level scan coordination initialization
    // Called once per scan operation (not per scan state)
    virtual void initializeScanCoordination(
        [[maybe_unused]] const transaction::Transaction* transaction) {}

    bool scanInternal(transaction::Transaction* transaction, TableScanState& scanState) override;
    // `lock` is kept for source compatibility with extensions. Both variants take the node
    // group's lock: callers do not hold it, and a concurrent CHECKPOINT frees the chunked groups
    // a lookup reads.
    template<bool lock = true>
    bool lookup(const transaction::Transaction* transaction, const TableScanState& scanState) const;
    // TODO(Guodong): This should be merged together with `lookup`.
    template<bool lock = true>
    bool lookupMultiple(transaction::Transaction* transaction, TableScanState& scanState) const;

    // Return the max node offset during insertions.
    common::offset_t validateUniquenessConstraint(const transaction::Transaction* transaction,
        const std::vector<common::ValueVector*>& propertyVectors) const;

    void initInsertState(main::ClientContext* context, TableInsertState& insertState) override;
    void insert(transaction::Transaction* transaction, TableInsertState& insertState) override;
    void initUpdateState(main::ClientContext* context, TableUpdateState& updateState) const;
    void update(transaction::Transaction* transaction, TableUpdateState& updateState) override;
    virtual bool tryUpdate(transaction::Transaction* transaction, TableUpdateState& updateState);
    bool delete_(transaction::Transaction* transaction, TableDeleteState& deleteState) override;

    void addColumn(transaction::Transaction* transaction, TableAddColumnState& addColumnState,
        PageAllocator& pageAllocator) override;
    // False for offsets the table does not hold.
    virtual bool isVisible(const transaction::Transaction* transaction,
        common::offset_t offset) const;
    // Visibility check for an offset an index returned: like isVisible, but an offset the table
    // does not hold means a corrupt index and throws. Despite its historical name, it no longer
    // requires (or assumes) any lock: read-only transactions call it while a CHECKPOINT or a
    // writer runs, so it takes the locks internally. The order is the node-group collection lock
    // first, then (inside NodeGroup::isVisible) the group's chunked-groups lock.
    // NodeGroupCollection::getRowVisibility deliberately holds the collection lock across the
    // group check, so a concurrent rollback cannot free a trailing group in between. The name is
    // kept because extensions override and call it. Callers must hold neither lock for this
    // table; they may hold index locks (applyMtx, hash-index local storage, ART), which always
    // come first.
    virtual bool isVisibleNoLock(const transaction::Transaction* transaction,
        common::offset_t offset) const;

    // The primary-key lookup state a batch of probes shares, so the index is resolved once per
    // batch instead of once per key. `pkIndexHolder` pins the physical IndexHolder via shared_ptr
    // so concurrent DROP INDEX + CHECKPOINT cannot free `pkIndex` mid-batch.
    struct PKLookupTarget {
        // nullptr falls back to inMemPKIndex or scanning the primary-key column.
        Index* pkIndex = nullptr;
        std::shared_ptr<InMemPKHashIndex> inMemPKIndex;
        // Set only for a HASH primary-key index and a non-CHECKPOINT transaction. A caller
        // probing a batch holds one ShadowFile::PairedReadScope on it around the probes (see
        // QueryPrimaryKeyLookup); the hash index re-enters it per key.
        const ShadowFile* pairedReadShadowFile = nullptr;
        // The node group of the last row a probe of this batch found visible, so later probes
        // into it skip the node-group collection lock. A group holding a row some snapshot sees
        // is never removed (a rollback drops only trailing groups it empties), so the pointer
        // stays valid for the batch. Private to the thread that owns the target.
        mutable common::node_group_idx_t visibleNodeGroupIdx = common::INVALID_NODE_GROUP_IDX;
        mutable const NodeGroup* visibleNodeGroup = nullptr;
        std::shared_ptr<IndexHolder> pkIndexHolder;
    };
    PKLookupTarget getPKLookupTarget(const transaction::Transaction* transaction,
        bool allowPublishInMemPKIndex = true) const;
    // Non-native tables (Arrow, IceDisk, and out-of-tree ones such as Lance) override this
    // four-argument form; it resolves the target per call. Batch callers on native tables use
    // lookupPKWithTarget instead.
    virtual bool lookupPK(const transaction::Transaction* transaction,
        common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result) const;
    // Non-virtual: always the native NodeTable lookup, with a caller-resolved target.
    bool lookupPKWithTarget(const transaction::Transaction* transaction,
        const PKLookupTarget& target, common::ValueVector* keyVector, uint64_t vectorPos,
        common::offset_t& result) const;
    // The range and index lookups append the visible matching offsets to results, including the
    // transaction's uncommitted rows for an ART index, and return whether results is non-empty.
    bool lookupPKRange(const transaction::Transaction* transaction,
        common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
        common::ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    bool lookupIndexRange(const transaction::Transaction* transaction, const std::string& indexName,
        common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
        common::ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    bool lookupIndex(const transaction::Transaction* transaction, const std::string& indexName,
        common::ValueVector* keyVector, uint64_t keyPos,
        std::vector<common::offset_t>& results) const;

    void addIndex(std::unique_ptr<Index> index);
    void addIndex(transaction::Transaction* transaction, common::oid_t indexOID,
        std::unique_ptr<Index> index);
    void buildIndex(main::ClientContext* context, Index& index,
        std::optional<uint64_t> queryID = std::nullopt);
    void buildIndexAndAdd(main::ClientContext* context, std::unique_ptr<Index> index,
        std::optional<uint64_t> queryID = std::nullopt);
    void buildIndexAndAdd(main::ClientContext* context, transaction::Transaction* transaction,
        common::oid_t indexOID, std::unique_ptr<Index> index,
        std::optional<uint64_t> queryID = std::nullopt);
    void dropIndex(const std::string& name);
    void dropIndex(transaction::Transaction* transaction, const std::string& name);
    // Reclaim dropped index entries whose dropCommitTS < retentionHorizon (or all when
    // retentionHorizon == INVALID_TRANSACTION). Physical page reclamation for registered
    // indexes is owned by StorageManager::indexRegistry.
    bool reclaimDroppedIndexes(PageAllocator& pageAllocator,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION);
    bool reclaimDroppedIndexesInMemory(common::transaction_t retentionHorizon);

    common::column_id_t getPKColumnID() const { return pkColumnID; }
    Index* tryGetPrimaryKeyIndex() const { return tryGetPrimaryKeyIndex(nullptr); }
    Index* tryGetPrimaryKeyIndex(const transaction::Transaction* transaction) const;
    PrimaryKeyIndex* tryGetPKIndex() const { return tryGetPKIndex(nullptr); }
    PrimaryKeyIndex* tryGetPKIndex(const transaction::Transaction* transaction) const;
    bool canUseInMemPKIndex() const;
    bool hasUsablePrimaryKeyIndex() const;
    std::shared_ptr<InMemPKHashIndex> getOrBuildInMemPKIndex(
        const transaction::Transaction* transaction, main::ClientContext* clientContext = nullptr,
        bool allowPublish = true) const;
    void invalidateInMemPKIndex(common::transaction_t commitTS = common::INVALID_TRANSACTION) const;
    void onCommittedVersionChange(common::transaction_t commitTS) const;
    bool tryEvictInMemPKIndex() const;
    PrimaryKeyIndex* getPKIndex() const {
        auto* index = tryGetPKIndex();
        DASSERT(index);
        return index;
    }
    std::optional<std::reference_wrapper<IndexHolder>> getIndexHolder(const std::string& name) {
        return getIndexHolder(nullptr, name);
    }
    std::optional<std::reference_wrapper<IndexHolder>> getIndexHolder(
        const transaction::Transaction* transaction, const std::string& name);
    std::shared_ptr<IndexHolder> getIndexHolderShared(const transaction::Transaction* transaction,
        const std::string& name) const;
    std::optional<Index*> getIndex(const std::string& name) const {
        return getIndex(nullptr, name);
    }
    std::optional<Index*> getIndex(const transaction::Transaction* transaction,
        const std::string& name) const;
    std::vector<std::shared_ptr<IndexHolder>> getVisibleIndexHolders(
        const transaction::Transaction* transaction = nullptr) const;
    bool hasLoadedDirectInsertIndex(const transaction::Transaction* transaction = nullptr) const;

    common::column_id_t getNumColumns() const {
        std::shared_lock lck{schemaMtx};
        return columns.size();
    }
    Column& getColumn(common::column_id_t columnID) {
        std::shared_lock lck{schemaMtx};
        DASSERT(columnID < columns.size());
        return *columns[columnID];
    }
    const Column& getColumn(common::column_id_t columnID) const {
        std::shared_lock lck{schemaMtx};
        DASSERT(columnID < columns.size());
        return *columns[columnID];
    }

    std::pair<common::offset_t, common::offset_t> appendToLastNodeGroup(
        transaction::Transaction* transaction, const std::vector<common::column_id_t>& columnIDs,
        InMemChunkedNodeGroup& chunkedGroup, PageAllocator& pageAllocator);

    void commit(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        LocalTable* localTable) override;
    // Re-check this transaction's staged primary keys (from LocalNodeTable and/or uncommitted
    // COPY appends) against the latest committed state before publication, so a key committed
    // by a concurrent writer after this transaction's snapshot cannot be inserted twice.
    void validatePrimaryKeysBeforeCommit(const transaction::Transaction& transaction,
        LocalNodeTable* localNodeTable,
        std::vector<transaction::UncommittedNodeCopyRange> uncommittedCopyRanges = {}) const;
    bool checkpoint(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        PageAllocator& pageAllocator, const transaction::Transaction* snapshotTxn = nullptr,
        uint64_t epochWatermark = 0,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {}) override;
    void rollbackCheckpoint() override;
    void finalizeCheckpoint(main::ClientContext& context) override;
    void reclaimStorage(PageAllocator& pageAllocator) const override;
    bool vacuumInMemoryUpdates(common::transaction_t horizon) override;

    void rollbackPKIndexInsert(main::ClientContext* context, common::row_idx_t startRow,
        common::row_idx_t numRows_, common::node_group_idx_t nodeGroupIdx_);
    bool rollbackGroupCollectionInsert(common::node_group_idx_t nodeGroupIdx,
        common::row_idx_t startRow, common::row_idx_t numRows);

    common::node_group_idx_t getNumCommittedNodeGroups() const {
        return nodeGroups->getNumNodeGroups();
    }

    common::node_group_idx_t getNumNodeGroups() const { return nodeGroups->getNumNodeGroups(); }
    // True while any group carries a retention horizon from a pinned checkpoint; a later
    // unpinned checkpoint reclaims it (see NodeTable::checkpoint).
    bool hasRetainedHorizon() const { return nodeGroups->hasRetainedHorizon(); }
    common::offset_t getNumTuplesInNodeGroup(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroup(nodeGroupIdx)->getNumRows();
    }
    NodeGroup* getNodeGroup(common::node_group_idx_t nodeGroupIdx,
        bool mayOutOfBound = false) const {
        return nodeGroups->getNodeGroup(nodeGroupIdx, mayOutOfBound);
    }
    // Pins the group: a shared_ptr copy taken under the collection lock, so a concurrent
    // rollback cannot free it while the caller scans it. nullptr when the index is out of range.
    // Prefer this over getNodeGroup for scans that run concurrently with writers.
    std::shared_ptr<NodeGroup> getNodeGroupShared(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroupShared(nodeGroupIdx);
    }
    // Under the collection lock, so a concurrent rollback cannot free the group meanwhile.
    common::row_idx_t getNumLeadingVisibleRows(const transaction::Transaction* transaction,
        common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNumLeadingVisibleRows(transaction, nodeGroupIdx);
    }
    // Reads the collection without its lock. Only for the writer that is appending or rolling
    // back (commit, rollback, index build); readers use getNodeGroup.
    NodeGroup* getNodeGroupNoLock(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroupNoLock(nodeGroupIdx);
    }

    virtual TableStats getStats(const transaction::Transaction* transaction) const;
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
    void mergeStats(const std::vector<common::column_id_t>& columnIDs, const TableStats& stats) {
        nodeGroups->mergeStats(columnIDs, stats);
    }

    void serialize(common::Serializer& serializer) const override;
    void deserialize(main::ClientContext* context, StorageManager* storageManager,
        common::Deserializer& deSer) override;

    // Apply semi-mask filter to selection vector
    // startOffset: startOffset of the morsel in the table
    // numRowsToScan: number of rows being scanned
    static void applySemiMaskFilter(const TableScanState& state, common::row_idx_t startOffset,
        common::row_idx_t numRowsToScan, common::SelectionVector& selVector);
    // Intersects the selection with masked node offsets, as returned by SemiMask::range for the
    // rows starting at startOffset.
    static void applySemiMaskFilter(const common::offset_vec_t& maskedOffsets,
        common::row_idx_t startOffset, common::SelectionVector& selVector);

private:
    bool isNoOpUpdate(transaction::Transaction* transaction, common::offset_t nodeOffset,
        common::column_id_t columnID, const common::ValueVector& propertyVector) const;
    // isVisible (missingRowIsCorruptIndex false) or isVisibleNoLock (true). A non-null
    // target lends its node group to the check and keeps the group of a visible row.
    bool isRowVisible(const transaction::Transaction* transaction, common::offset_t offset,
        const PKLookupTarget* target, bool missingRowIsCorruptIndex) const;
    // Visibility check strictly against shared committed nodeGroups (never consulting
    // LocalNodeTable and never throwing on rolled-back/truncated offsets). Used when probing
    // shared append-only ART indexes whose entries cover committed/COPY rows only.
    bool isCommittedRowVisible(const transaction::Transaction* transaction,
        common::offset_t offset) const;
    void pruneArtIndexesForCheckpoint(const transaction::Transaction* checkpointTxn,
        common::transaction_t retentionHorizon);
    // A null target is resolved lazily, only when the lookup reaches the index.
    bool lookupPKImpl(const transaction::Transaction* transaction, const PKLookupTarget* target,
        common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result) const;
    void validatePkNotExists(const transaction::Transaction* transaction,
        common::ValueVector* pkVector) const;

    visible_func getVisibleFunc(const transaction::Transaction* transaction) const;
    common::DataChunk constructDataChunkForColumns(
        const std::vector<common::column_id_t>& columnIDs) const;
    bool scanPKColumn(const transaction::Transaction* transaction, const common::Value& keyToLookup,
        std::vector<ColumnPredicateSet> columnPredicateSets, common::offset_t& result) const;
    bool lookupRange(const transaction::Transaction* transaction, Index& index,
        common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
        common::ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    // The transaction's local rows if the index is an ART index, which takes them only at commit;
    // otherwise nullptr.
    LocalNodeTable* getUncommittedRowsForArtIndex(const transaction::Transaction* transaction,
        const Index& index) const;
    // Appends the visible local rows whose ART-encoded key satisfies matches(const ArtKey&) until
    // results holds maxResults offsets.
    template<typename MATCHES>
    void filterSecondaryArtCandidates(const transaction::Transaction* transaction,
        const Index& index, std::vector<common::offset_t>& candidates, MATCHES&& matches) const;
    template<typename MATCHES>
    void lookupUncommittedRows(const transaction::Transaction* transaction,
        LocalNodeTable& localNodeTable, const Index& index, MATCHES&& matches,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    void scanIndexColumns(main::ClientContext* context, IndexScanHelper& scanHelper,
        const NodeGroupCollection& nodeGroups_,
        std::optional<uint64_t> queryID = std::nullopt) const;

    struct ManagedIndex {
        common::oid_t oid = common::INVALID_OID;
        std::shared_ptr<IndexHolder> holder;
        common::transaction_t createdByTxnID = 0;
        common::transaction_t createCommitTS = 0;
        common::transaction_t droppedByTxnID = common::INVALID_TRANSACTION;
        common::transaction_t dropCommitTS = common::INVALID_TRANSACTION;
    };

    static bool isManagedIndexVisible(const ManagedIndex& m,
        const transaction::Transaction* transaction);
    std::shared_ptr<IndexHolder> tryGetPrimaryKeyIndexHolder(
        const transaction::Transaction* transaction) const;

private:
    // Guards the `columns` vector: checkpoint's column vacuum swaps it and ALTER TABLE ADD grows
    // it under a unique lock; readers take a shared lock.
    mutable std::shared_mutex schemaMtx;
    std::vector<std::unique_ptr<Column>> columns;
    std::unique_ptr<NodeGroupCollection> nodeGroups;
    common::column_id_t pkColumnID;
    mutable std::shared_mutex indexesMtx;
    std::vector<ManagedIndex> indexes;
    NodeTableVersionRecordHandler versionRecordHandler;
    mutable std::shared_mutex inMemPKIndexMtx;
    mutable std::mutex inMemPKBuildMtx;
    mutable std::shared_ptr<InMemPKHashIndex> inMemPKIndex;
    mutable std::atomic<uint64_t> inMemPKMutationVersion{0};
    mutable std::atomic<common::transaction_t> inMemPKLastMutationCommitTS{0};
};

// Answers NodeTable::isVisible for one transaction on one thread. For each node group it asks
// once, under the group's lock, how many leading rows the transaction sees, and answers offsets in
// that run without a lock. The count stays right while the transaction deletes no row of the
// table, so callers make one cache per scan that does not: neighbour scans and the source loops
// of recursive joins. Tables that keep their rows outside node groups have none, so every check
// goes to isVisible.
class LBUG_API NodeVisibilityCache {
public:
    NodeVisibilityCache(const NodeTable& table, const transaction::Transaction* transaction);

    bool isVisible(common::offset_t offset);

private:
    common::row_idx_t& getCount(common::node_group_idx_t nodeGroupIdx);

    // Counts for the first node groups are kept inline, so a scan of a smaller table allocates
    // nothing.
    static constexpr common::node_group_idx_t NUM_INLINE_COUNTS = 16;

    const NodeTable& table;
    const transaction::Transaction* transaction;
    // The transaction's own inserts start here.
    common::offset_t minUncommittedOffset;
    // The node groups that existed when the cache was made. Their counts are INVALID_ROW_IDX until
    // asked.
    common::node_group_idx_t numNodeGroups;
    std::array<common::row_idx_t, NUM_INLINE_COUNTS> inlineCounts{};
    std::vector<common::row_idx_t> otherCounts;
};

} // namespace storage
} // namespace lbug
