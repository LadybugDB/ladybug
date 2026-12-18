#pragma once

#include <mutex>
#include <shared_mutex>
#include <vector>

#include "shadow_file.h"
#include "storage/index/index.h"
#include "storage/index/index_registry.h"
#include "storage/stats/planner_stats.h"
#include "storage/wal/wal.h"

namespace lbug {
namespace main {
class Database;
} // namespace main

namespace common {
class VirtualFileSystem;
} // namespace common

namespace catalog {
class CatalogEntry;
class Catalog;
class TableCatalogEntry;
class NodeTableCatalogEntry;
class RelGroupCatalogEntry;
struct RelTableCatalogInfo;
} // namespace catalog

namespace storage {
class ArtPrimaryKeyIndex;
class Table;
class NodeTable;
class RelTable;
class DiskArrayCollection;
struct DatabaseHeader;

class LBUG_API StorageManager {
public:
    StorageManager(const std::string& databasePath, bool readOnly, bool enableChecksums,
        MemoryManager& memoryManager, bool enableCompression, bool enableDefaultHashIndex,
        common::VirtualFileSystem* vfs, bool enableInMemoryHashIndex = true);
    ~StorageManager();

    Table* getTable(common::table_id_t tableID);
    bool containsTable(common::table_id_t tableID) const;
    // The node table behind an entry of the active catalog, or nullptr. Table IDs repeat across
    // attached databases, and partition children, Icebug-disk, Arrow and foreign tables keep other
    // storage behind their entries, so only an entry whose data the active storage manager keeps
    // in its own node groups qualifies. Needs an active transaction.
    static NodeTable* tryGetNativeNodeTable(const main::ClientContext& context,
        const catalog::TableCatalogEntry& entry);

    static void recover(main::ClientContext& clientContext, bool throwOnWalReplayFailure,
        bool enableChecksums);

    void createTable(catalog::TableCatalogEntry* entry, main::ClientContext* context = nullptr);
    void addRelTable(catalog::RelGroupCatalogEntry* entry, const catalog::RelTableCatalogInfo& info,
        main::ClientContext* context = nullptr);

    bool checkpoint(main::ClientContext* context, const catalog::Catalog& catalog,
        PageAllocator& pageAllocator);
    bool checkpoint(main::ClientContext* context, const catalog::Catalog& catalog,
        const transaction::Transaction& snapshotTxn, PageAllocator& pageAllocator,
        const std::unordered_map<common::table_id_t, uint64_t>& epochWatermarks,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {});

    // Capture the current changeEpoch for every table. Must be called under the
    // write gate so that no active writers can bump epochs concurrently.
    std::unordered_map<common::table_id_t, uint64_t> captureChangeEpochs() const;
    // Folds committed MVCC update chains below `horizon` into in-memory bases.
    // In-memory databases never checkpoint, so this is their only version reclamation.
    bool vacuumInMemoryUpdates(common::transaction_t horizon);
    void finalizeCheckpoint(main::ClientContext& context);
    // Applies this storage manager's shadow pages and publishes the staged per-table checkpoint
    // state (primary-key index read headers) in the same step for concurrent readers (#1052).
    // Only call after the checkpoint's commit record is durable.
    void applyShadowPagesAndPublish(main::ClientContext& context);
    void rollbackCheckpoint(const catalog::Catalog& catalog, main::ClientContext* context);

    WAL& getWAL() const;
    ShadowFile& getShadowFile() const;
    FileHandle* getDataFH() const { return dataFH; }
    std::string getDatabasePath() const { return databasePath; }
    // Phase-B per-partition files: retarget this manager (and its shadow file) after the
    // owning partition child is renamed. Caller must have closed the file handle.
    void setDatabasePath(const std::string& newPath);
    bool isReadOnly() const { return readOnly; }
    bool compressionEnabled() const { return enableCompression; }
    bool isInMemory() const { return inMemory; }
    bool defaultHashIndexEnabled() const { return enableDefaultHashIndex; }
    void setDefaultHashIndexEnabled(bool enabled) { enableDefaultHashIndex = enabled; }
    bool inMemoryHashIndexEnabled() const {
        return enableInMemoryHashIndex.load(std::memory_order_acquire);
    }
    void setInMemoryHashIndexEnabled(bool enabled);
    bool evictInMemPKIndexes();

    std::optional<PlannerTableStats> getCachedPlannerTableStats(common::table_id_t tableID) const;
    void setCachedPlannerTableStats(PlannerTableStats stats);
    void clearCachedPlannerTableStats(std::optional<common::table_id_t> tableID = {});

    common::VirtualFileSystem* getVFS() const { return vfs_; }

    void registerIndexType(IndexType indexType) {
        registeredIndexTypes.push_back(std::move(indexType));
    }
    std::optional<std::reference_wrapper<const IndexType>> getIndexType(
        const std::string& typeName) const;

    // Unified OID-keyed physical index registry (table indexes + UNIQUE constraint ART indexes).
    IndexRegistry& getIndexRegistry() { return indexRegistry; }
    const IndexRegistry& getIndexRegistry() const { return indexRegistry; }

    // ART indexes backing UNIQUE constraints (for both node tables and rel groups), keyed by
    // ConstraintCatalogEntry OID.
    ArtPrimaryKeyIndex* getConstraintIndex(common::oid_t constraintOID) const;
    std::shared_ptr<ArtPrimaryKeyIndex> getConstraintIndexShared(common::oid_t constraintOID) const;
    void addConstraintIndex(common::oid_t constraintOID, std::unique_ptr<ArtPrimaryKeyIndex> index);
    void removeConstraintIndex(common::oid_t constraintOID);
    void removeConstraintIndexOnRollback(common::oid_t constraintOID);
    void retireConstraintIndexByOID(common::oid_t constraintOID,
        common::transaction_t dropCommitTS);
    std::shared_ptr<ArtPrimaryKeyIndex> replaceConstraintIndex(common::oid_t constraintOID,
        std::unique_ptr<ArtPrimaryKeyIndex> newIndex);
    void restoreConstraintIndexOnRollback(common::oid_t constraintOID,
        std::shared_ptr<ArtPrimaryKeyIndex> previousIndex);
    void retireConstraintIndex(std::shared_ptr<ArtPrimaryKeyIndex> oldIndex,
        common::transaction_t dropCommitTS);
    void deserializeConstraintIndexes(main::ClientContext* context, common::Deserializer& deSer);

    void serialize(const catalog::Catalog& catalog, main::ClientContext* context,
        common::Serializer& ser);
    void serialize(const catalog::Catalog& catalog, const transaction::Transaction& snapshotTxn,
        main::ClientContext* context, common::Serializer& ser);
    // We need to pass in the catalog and storageManager explicitly as they can be from
    // attachedDatabase.
    void deserialize(main::ClientContext* context, const catalog::Catalog* catalog,
        common::Deserializer& deSer);

    void initDataFileHandle(common::VirtualFileSystem* vfs, main::ClientContext* context);

    void closeFileHandle();

    // If the database header hasn't been created yet, calling these methods will create + return
    // the header
    common::uuid getOrInitDatabaseID(const main::ClientContext& clientContext);
    const storage::DatabaseHeader* getOrInitDatabaseHeader(
        const main::ClientContext& clientContext);

    void setDatabaseHeader(std::unique_ptr<storage::DatabaseHeader> header);

    static StorageManager* Get(const main::ClientContext& context);

    // Whether a transaction open at a checkpoint may still read storage that the checkpoint with
    // snapshot seenSnapshotTS first saw dropped. Every transaction that began after that snapshot
    // sees the drop.
    static bool mayReadDroppedStorage(common::transaction_t retentionHorizon,
        common::transaction_t seenSnapshotTS) {
        return retentionHorizon != common::INVALID_TRANSACTION &&
               retentionHorizon <= seenSnapshotTS;
    }

private:
    void createNodeTable(catalog::NodeTableCatalogEntry* entry,
        main::ClientContext* context = nullptr);

    void createRelTableGroup(catalog::RelGroupCatalogEntry* entry,
        main::ClientContext* context = nullptr);

    // Frees the storage of dropped tables that no open transaction can still read, and returns the
    // pages of the rest and of the dropped table indexes still kept.
    std::vector<PageRange> reclaimDroppedTables(const catalog::Catalog& catalog,
        common::transaction_t snapshotTS, common::transaction_t retentionHorizon);
    // Reclaim on-disk pages of indexes dropped via DROP INDEX whose dropCommitTS < horizon.
    bool reclaimDroppedIndexes(common::transaction_t retentionHorizon);
    bool checkpointConstraintIndexes(main::ClientContext* context, const catalog::Catalog& catalog,
        PageAllocator& pageAllocator, common::transaction_t retentionHorizon);
    void serializeConstraintIndexes(const catalog::Catalog& catalog,
        const transaction::Transaction* transaction, common::Serializer& ser) const;

private:
    mutable std::shared_mutex mtx;
    std::string databasePath;
    std::unique_ptr<storage::DatabaseHeader> databaseHeader;
    bool readOnly;
    FileHandle* dataFH;
    // Declared before `tables` so NodeTable destructors can safely unregister from indexRegistry.
    IndexRegistry indexRegistry;
    std::unordered_map<common::table_id_t, std::unique_ptr<Table>> tables;
    // For each dropped table still in `tables`: the snapshot of the first checkpoint that saw it
    // dropped. Only the checkpoint thread reads or writes it.
    std::unordered_map<common::table_id_t, common::transaction_t> droppedTableSeenTS;
    MemoryManager& memoryManager;
    std::unique_ptr<WAL> wal;
    std::unique_ptr<ShadowFile> shadowFile;
    bool enableCompression;
    bool enableDefaultHashIndex;
    bool inMemory;
    std::vector<IndexType> registeredIndexTypes;
    mutable std::shared_mutex plannerStatsMtx;
    std::unordered_map<common::table_id_t, PlannerTableStats> plannerStatsCache;
    common::VirtualFileSystem* vfs_; // non-owning, owned by Database
    std::atomic<bool> enableInMemoryHashIndex{true};
    uint64_t bmEvictCallbackID = 0;
};

} // namespace storage
} // namespace lbug
