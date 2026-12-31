#pragma once

#include <atomic>
#include <optional>

#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/enums/rel_direction.h"
#include "common/mask.h"
#include "storage/predicate/column_predicate.h"
#include "storage/table/column.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/node_group.h"

namespace lbug {
namespace evaluator {
class ExpressionEvaluator;
} // namespace evaluator
namespace storage {
class MemoryManager;
class Table;

enum class TableScanSource : uint8_t { COMMITTED = 0, UNCOMMITTED = 1, NONE = UINT8_MAX };

struct LBUG_API TableScanState {
    Table* table;
    std::unique_ptr<common::ValueVector> rowIdxVector;
    // Node/Rel ID vector. We assume all output vectors are within the same DataChunk as this one.
    common::ValueVector* nodeIDVector;
    std::vector<common::ValueVector*> outputVectors;
    std::shared_ptr<common::DataChunkState> outState;
    std::vector<common::column_id_t> columnIDs;
    common::SemiMask* semiMask;

    // Only used when scan from persistent data.
    std::vector<const Column*> columns;

    TableScanSource source;
    common::node_group_idx_t nodeGroupIdx;
    NodeGroup* nodeGroup = nullptr;
    std::unique_ptr<NodeGroupScanState> nodeGroupScanState;
    // Optional row-range restriction on the scan of `nodeGroup`, expressed as row indexes
    // within the node group (start inclusive, end exclusive). Used to split a node group
    // into sub-morsels when the source table has fewer node groups than worker threads
    // (see ScanNodeTableSharedState::nextMorsel). Default values scan the whole group.
    common::row_idx_t scanStartRowInGroup = 0;
    common::row_idx_t scanEndRowInGroup = common::INVALID_ROW_IDX;

    std::vector<ColumnPredicateSet> columnPredicateSets;

    TableScanState(common::ValueVector* nodeIDVector,
        std::vector<common::ValueVector*> outputVectors,
        std::shared_ptr<common::DataChunkState> outChunkState)
        : table{nullptr}, nodeIDVector(nodeIDVector), outputVectors{std::move(outputVectors)},
          outState{std::move(outChunkState)}, semiMask{nullptr}, source{TableScanSource::NONE},
          nodeGroupIdx{common::INVALID_NODE_GROUP_IDX} {
        rowIdxVector = std::make_unique<common::ValueVector>(common::LogicalType::INT64());
        rowIdxVector->state = outState;
    }

    TableScanState(std::vector<common::column_id_t> columnIDs, std::vector<const Column*> columns)
        : table{nullptr}, nodeIDVector(nullptr), outState{nullptr}, columnIDs{std::move(columnIDs)},
          semiMask{nullptr}, columns{std::move(columns)}, source{TableScanSource::NONE},
          nodeGroupIdx{common::INVALID_NODE_GROUP_IDX} {}

    virtual ~TableScanState();
    DELETE_COPY_DEFAULT_MOVE(TableScanState);

    virtual void setToTable(const transaction::Transaction* transaction, Table* table_,
        std::vector<common::column_id_t> columnIDs_,
        std::vector<ColumnPredicateSet> columnPredicateSets_,
        common::RelDataDirection direction = common::RelDataDirection::INVALID);

    // Note that `resetCachedBoundNodeSelVec` is only applicable to RelTable for now.
    virtual void initState(transaction::Transaction* transaction, NodeGroup* nodeGroup,
        bool /*resetCachedBoundNodeSelVev*/ = true) {
        DASSERT(nodeGroup);
        this->nodeGroup = nodeGroup;
        this->nodeGroup->initializeScanState(transaction, *this);
    }

    virtual bool scanNext(transaction::Transaction*) { UNREACHABLE_CODE; }

    void resetOutVectors();

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }
    template<class TARGET>
    const TARGET& cast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }
};

struct LBUG_API TableInsertState {
    std::vector<common::ValueVector*> propertyVectors;
    // TODO(Guodong): Remove this when we have a better way to skip WAL logging for FTS.
    bool logToWAL;

    explicit TableInsertState(std::vector<common::ValueVector*> propertyVectors);
    virtual ~TableInsertState();

    template<typename T>
    const T& constCast() const {
        return common::dynamic_cast_checked<const T&>(*this);
    }
    template<typename T>
    T& cast() {
        return common::dynamic_cast_checked<T&>(*this);
    }
};

struct LBUG_API TableUpdateState {
    common::column_id_t columnID;
    common::ValueVector& propertyVector;
    // TODO(Guodong): Remove this when we have a better way to skip WAL logging for FTS.
    bool logToWAL;

    TableUpdateState(common::column_id_t columnID, common::ValueVector& propertyVector);
    virtual ~TableUpdateState();

    template<typename T>
    const T& constCast() const {
        return common::dynamic_cast_checked<const T&>(*this);
    }
    template<typename T>
    T& cast() {
        return common::dynamic_cast_checked<T&>(*this);
    }
};

struct LBUG_API TableDeleteState {
    bool logToWAL;

    TableDeleteState();

    virtual ~TableDeleteState();

    template<typename T>
    const T& constCast() const {
        return common::dynamic_cast_checked<const T&>(*this);
    }
    template<typename T>
    T& cast() {
        return common::dynamic_cast_checked<T&>(*this);
    }
};

struct TableAddColumnState final {
    const binder::PropertyDefinition& propertyDefinition;
    evaluator::ExpressionEvaluator& defaultEvaluator;
    // The catalog's column ID for the property. After a rolled-back ADD this is not the position
    // of the storage column being appended.
    // Currently consumed only by LocalNodeTable's uncommitted-stats merge; storage placement
    // still appends positionally (see #1221), and all REL-table consumers ignore this field.
    common::column_id_t columnID;

    TableAddColumnState(const binder::PropertyDefinition& propertyDefinition,
        evaluator::ExpressionEvaluator& defaultEvaluator, common::column_id_t columnID)
        : propertyDefinition{propertyDefinition}, defaultEvaluator{defaultEvaluator},
          columnID{columnID} {}
    ~TableAddColumnState() = default;
};

class LocalTable;
class StorageManager;
class LBUG_API Table {
public:
    Table(const catalog::TableCatalogEntry* tableEntry, const StorageManager* storageManager,
        MemoryManager* memoryManager);
    virtual ~Table();

    common::TableType getTableType() const { return tableType; }
    common::table_id_t getTableID() const { return tableID; }
    std::string getTableName() const { return tableName; }
    const std::string& getOwnerCatalogName() const { return ownerCatalogName; }
    // The StorageManager that owns this table's data file. Partition children report their
    // own per-partition manager, not the main database's.
    StorageManager* getStorageManager() const { return storageManager; }

    // Note that `resetCachedBoundNodeIDs` is only applicable to RelTable for now.
    virtual void initScanState(transaction::Transaction* transaction, TableScanState& readState,
        bool resetCachedBoundNodeSelVec = true) const = 0;
    bool scan(transaction::Transaction* transaction, TableScanState& scanState);

    virtual void initInsertState(main::ClientContext* context, TableInsertState& insertState) = 0;
    virtual void insert(transaction::Transaction* transaction, TableInsertState& insertState) = 0;
    virtual void update(transaction::Transaction* transaction, TableUpdateState& updateState) = 0;
    virtual bool delete_(transaction::Transaction* transaction, TableDeleteState& deleteState) = 0;

    virtual void addColumn(transaction::Transaction* transaction,
        TableAddColumnState& addColumnState, PageAllocator& pageAllocator) = 0;
    void dropColumn() { setHasChanges(); }

    virtual void commit(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        LocalTable* localTable) = 0;
    virtual bool checkpoint(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        PageAllocator& pageAllocator, const transaction::Transaction* snapshotTxn = nullptr,
        uint64_t epochWatermark = 0,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {}) = 0;
    virtual void rollbackCheckpoint() = 0;
    // Runs after the checkpoint commit point (shadow pages applied). Used to publish
    // in-memory state that must not become visible if the checkpoint still fails.
    virtual void finalizeCheckpoint(main::ClientContext&) {};
    // Passes every page the table owns to pageAllocator.freePageRange and changes nothing a
    // transaction reads: a checkpoint also calls it with a recording allocator while transactions
    // still read the table.
    virtual void reclaimStorage(PageAllocator& pageAllocator) const = 0;
    // Folds committed update chains below `horizon` into in-memory bases. Used by
    // in-memory databases, which never checkpoint, to bound MVCC version memory.
    virtual bool vacuumInMemoryUpdates(common::transaction_t) { return false; }

    virtual common::row_idx_t getNumTotalRows(const transaction::Transaction* transaction) = 0;

    void setHasChanges() { changeEpoch.fetch_add(1, std::memory_order_relaxed); }
    uint64_t getChangeEpoch() const { return changeEpoch.load(std::memory_order_acquire); }
    void bumpCommittedChangeEpoch() {
        committedChangeEpoch.fetch_add(1, std::memory_order_release);
    }
    uint64_t getCommittedChangeEpoch() const {
        return committedChangeEpoch.load(std::memory_order_acquire);
    }

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }
    template<class TARGET>
    const TARGET& cast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }
    template<class TARGET>
    TARGET* ptrCast() {
        return common::dynamic_cast_checked<TARGET*>(this);
    }

    static common::DataChunk constructDataChunk(MemoryManager* mm,
        std::vector<common::LogicalType> types);

    virtual void serialize(common::Serializer& serializer) const = 0;
    virtual void deserialize(main::ClientContext* context, StorageManager* storageManager,
        common::Deserializer& deSer) = 0;

protected:
    virtual bool scanInternal(transaction::Transaction* transaction, TableScanState& scanState) = 0;

    // A checkpoint that rolls back restores the epoch it replaced, so the next checkpoint does not
    // skip the table as unchanged. finalizeCheckpoint drops the saved epoch (partition children
    // are not finalized, so they keep theirs).
    // A checkpoint of a table in the main storage is always finalized or rolled back, so no save is
    // pending when it stores. Partition children are never finalized (#1407): a child keeps the
    // epoch from before its first checkpoint since a rollback, and the next rollback restores it.
    void storeCheckpointedEpoch(uint64_t epoch) {
        if (!epochBeforeCheckpoint) {
            epochBeforeCheckpoint = lastCheckpointedEpoch;
        }
        lastCheckpointedEpoch = epoch;
    }
    void restoreCheckpointedEpoch() {
        if (epochBeforeCheckpoint) {
            lastCheckpointedEpoch = *epochBeforeCheckpoint;
            epochBeforeCheckpoint.reset();
        }
    }
    void commitCheckpointedEpoch() { epochBeforeCheckpoint.reset(); }

protected:
    common::TableType tableType;
    common::table_id_t tableID;
    std::string tableName;
    std::string ownerCatalogName;
    bool enableCompression;
    MemoryManager* memoryManager;
    StorageManager* storageManager;
    ShadowFile* shadowFile;
    std::atomic<uint64_t> changeEpoch;
    // Epoch watermark of the last successful checkpoint for this table.
    // Only written by the checkpoint thread.
    uint64_t lastCheckpointedEpoch = 0;
    std::optional<uint64_t> epochBeforeCheckpoint;
    // Bumped only when mutations to this table commit, so global caches (e.g. plannerStatsCache)
    // never invalidate on or cache uncommitted/rolled-back writes. Appended at END for ABI safety.
    std::atomic<uint64_t> committedChangeEpoch{0};
};

} // namespace storage
} // namespace lbug
