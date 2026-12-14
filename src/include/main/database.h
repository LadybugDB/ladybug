#pragma once

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#include "common/api.h"
#include "common/database_lifecycle_manager.h"
#include "common/types/types.h"
#include "common/types/value/value.h"
#include "lbug_fwd.h"

namespace lbug {
namespace catalog {
class TableCatalogEntry;
} // namespace catalog

namespace common {
class FileSystem;
} // namespace common

namespace extension {
class ExtensionManager;
class TransformerExtension;
class BinderExtension;
class PlannerExtension;
class MapperExtension;
} // namespace extension

namespace storage {
class StorageExtension;
} // namespace storage

namespace main {
struct DBConfig;
class DatabaseManager;
/**
 * @brief Stores runtime configuration for creating or opening a Database
 */
struct LBUG_API SystemConfig {
    /**
     * @brief Creates a SystemConfig object.
     * @param bufferPoolSize Max size of the buffer pool in bytes.
     *        The larger the buffer pool, the more data from the database files is kept in memory,
     *        reducing the amount of File I/O
     * @param maxNumThreads The maximum number of threads to use during query execution
     * @param enableCompression Whether or not to compress data on-disk for supported types
     * @param readOnly If true, the database is opened read-only. No write transaction is
     * allowed on the `Database` object. Multiple read-only `Database` objects can be created with
     * the same database path. If false, the database is opened read-write. Under this mode,
     * there must not be multiple `Database` objects created with the same database path.
     * @param maxDBSize The maximum size of the database in bytes. Note that this is introduced
     * temporarily for now to get around with the default 8TB mmap address space limit some
     * environment. This will be removed once we implemente a better solution later. The value is
     * default to 1 << 43 (8TB) under 64-bit environment and 1GB under 32-bit one (see
     * `DEFAULT_VM_REGION_MAX_SIZE`).
     * @param autoCheckpoint If true, the database will automatically checkpoint when the size of
     * the WAL file exceeds the checkpoint threshold.
     * @param checkpointThreshold The threshold of the WAL file size in bytes. When the size of the
     * WAL file exceeds this threshold, the database will checkpoint if autoCheckpoint is true.
     * @param forceCheckpointOnClose If true, the database will force checkpoint when closing.
     * @param throwOnWalReplayFailure If true, any failure to replay the WAL fails the open.
     * Otherwise recovery drops what looks like a torn tail of the WAL, the last writes a crash or a
     * power loss cut short, and replays the commits before it; other damage fails the open and
     * leaves the WAL untouched. docs/checkpoint_recovery.md gives the rule. Default is false.
     * @param enableChecksums If true, the database will use checksums to detect corruption in the
     * WAL file. It must match the setting the database's WAL was written with: a mismatch fails
     * the open whatever throwOnWalReplayFailure says.
     * @param enableMultiWrites If true, multiple concurrent write transactions are allowed.
     * Default to true.
     * @param enableDefaultHashIndex If true, node tables create the default primary-key hash
     * index.
     * @param physicalPlanPoolPerThread How many reusable cloned physical plans each thread
     * retains per cached prepared statement (pooled-plan fast path). 0 disables pooling.
     */
    explicit SystemConfig(uint64_t bufferPoolSize = -1u, uint64_t maxNumThreads = 0,
        bool enableCompression = true, bool readOnly = false, uint64_t maxDBSize = -1u,
        bool autoCheckpoint = true, uint64_t checkpointThreshold = 16777216 /* 16MB */,
        bool forceCheckpointOnClose = true, bool throwOnWalReplayFailure = false,
        bool enableChecksums = true, bool enableMultiWrites = true,
        bool enableDefaultHashIndex = true, uint64_t physicalPlanPoolPerThread = 5
#if defined(__APPLE__)
        ,
        uint32_t threadQos = QOS_CLASS_DEFAULT
#endif
    );

    uint64_t bufferPoolSize;
    uint64_t maxNumThreads;
    bool enableCompression;
    bool readOnly;
    uint64_t maxDBSize;
    bool autoCheckpoint;
    uint64_t checkpointThreshold;
    bool forceCheckpointOnClose;
    bool throwOnWalReplayFailure;
    bool enableChecksums;
    bool enableMultiWrites;
    bool enableDefaultHashIndex;
    uint64_t physicalPlanPoolPerThread;
#if defined(__APPLE__)
    uint32_t threadQos;
#endif
};

/**
 * @brief Database class is the main class of Lbug. It manages all database components.
 */
class Database {
    friend class EmbeddedShell;
    friend class ClientContext;
    friend class Connection;
    friend class testing::BaseGraphTest;

public:
    /**
     * @brief Creates a database object.
     * @param databasePath Database path. If left empty, or :memory: is specified, this will create
     *        an in-memory database.
     * @param systemConfig System configurations (buffer pool size and max num threads).
     */
    LBUG_API explicit Database(std::string_view databasePath,
        SystemConfig systemConfig = SystemConfig());
    /**
     * @brief Destructs the database object.
     */
    LBUG_API ~Database();

    LBUG_API void registerFileSystem(std::unique_ptr<common::FileSystem> fs);

    LBUG_API void registerStorageExtension(std::string name,
        std::unique_ptr<storage::StorageExtension> storageExtension);

    LBUG_API void addExtensionOption(std::string name, common::LogicalTypeID type,
        common::Value defaultValue, bool isConfidential = false);

    LBUG_API void addTransformerExtension(
        std::unique_ptr<extension::TransformerExtension> transformerExtension);

    std::vector<extension::TransformerExtension*> getTransformerExtensions();

    LBUG_API void addBinderExtension(
        std::unique_ptr<extension::BinderExtension> transformerExtension);

    std::vector<extension::BinderExtension*> getBinderExtensions();

    LBUG_API void addPlannerExtension(
        std::unique_ptr<extension::PlannerExtension> plannerExtension);

    std::vector<extension::PlannerExtension*> getPlannerExtensions();

    LBUG_API void addMapperExtension(std::unique_ptr<extension::MapperExtension> mapperExtension);

    std::vector<extension::MapperExtension*> getMapperExtensions();

    catalog::Catalog* getCatalog() { return catalog.get(); }

    LBUG_API bool isReadOnly() const;
    LBUG_API bool isMultiWritesEnabled() const;

    std::vector<storage::StorageExtension*> getStorageExtensions();

    uint64_t getNextQueryID();

    storage::StorageManager* getStorageManager() { return storageManager.get(); }

    transaction::TransactionManager* getTransactionManager() { return transactionManager.get(); }

    DatabaseManager* getDatabaseManager() { return databaseManager.get(); }

    storage::MemoryManager* getMemoryManager() { return memoryManager.get(); }

    processor::QueryProcessor* getQueryProcessor() { return queryProcessor.get(); }

    extension::ExtensionManager* getExtensionManager() { return extensionManager.get(); }

    common::VirtualFileSystem* getVFS() { return vfs.get(); }

    uint64_t getGlobalCatalogPlanVersion() const {
        return globalCatalogPlanVersion.load(std::memory_order_acquire);
    }
    void bumpGlobalCatalogPlanVersion() {
        globalCatalogPlanVersion.fetch_add(1, std::memory_order_release);
    }
    catalog::TableCatalogEntry* retainPartitionedScanEntry(
        std::unique_ptr<catalog::TableCatalogEntry> entry, const void* scanFunctionIdentity);
    size_t getRetiredScanEntryCount() const;

private:
    using construct_bm_func_t =
        std::function<std::unique_ptr<storage::BufferManager>(const Database&)>;

    struct QueryIDGenerator {
        uint64_t queryID = 0;
        std::mutex queryIDLock;
    };

    static std::unique_ptr<storage::BufferManager> initBufferManager(const Database& db);
    void initMembers(std::string_view dbPath, construct_bm_func_t initBmFunc);

    // factory method only to be used for tests
    Database(std::string_view databasePath, SystemConfig systemConfig,
        construct_bm_func_t constructBMFunc);

    void validatePathInReadOnly() const;
    void releaseMembersBeforeOpenPathClaim();

private:
    // EXTENSION ABI: extensions ship once per minor version and must keep working with
    // patch-release CLIs, while inline accessors (getCatalog/getQueryProcessor/...) bake
    // member offsets into extension binaries. NEVER reorder/remove data members; ALWAYS append
    // new members at the END (see #971).
    std::string databasePath;
    std::unique_ptr<DBConfig> dbConfig;
    std::unique_ptr<common::VirtualFileSystem> vfs;
    std::unique_ptr<storage::BufferManager> bufferManager;
    // After bufferManager, so it is destroyed first: ~MemoryManager returns kept buffers to it.
    std::unique_ptr<storage::MemoryManager> memoryManager;
    std::unique_ptr<processor::QueryProcessor> queryProcessor;
    std::unique_ptr<catalog::Catalog> catalog;
    std::unique_ptr<storage::StorageManager> storageManager;
    std::unique_ptr<transaction::TransactionManager> transactionManager;
    std::unique_ptr<common::FileInfo> lockFile;
    std::unique_ptr<DatabaseManager> databaseManager;
    std::unique_ptr<extension::ExtensionManager> extensionManager;
    QueryIDGenerator queryIDGenerator;
    std::shared_ptr<common::DatabaseLifeCycleManager> dbLifeCycleManager;
    std::vector<std::unique_ptr<extension::TransformerExtension>> transformerExtensions;
    std::vector<std::unique_ptr<extension::BinderExtension>> binderExtensions;
    std::vector<std::unique_ptr<extension::PlannerExtension>> plannerExtensions;
    std::vector<std::unique_ptr<extension::MapperExtension>> mapperExtensions;
    // In-process guard for nodejs#29: tracks file-backed read-write opens so a second
    // Database on the same path in the same process is rejected (fcntl locks are
    // per-process on POSIX and would otherwise allow it, letting close-time
    // checkpoint steal the new DB's WAL). Appended at END per ABI rule above.
    bool ownsOpenPathClaim = false;
    // DB-wide monotonic plan version bumped on main, graph, and attached-DB catalog DDL commits,
    // checkpoint column renumberings, graph create/drop, and attached-DB attach/detach/invalidate.
    // Appended at END per ABI rule above.
    std::atomic<uint64_t> globalCatalogPlanVersion{0};
    // Per-Database cache of remotely routed partition scan-substitute entries, invalidated when
    // globalCatalogPlanVersion advances. Retired entries are reclaimed once the transaction
    // snapshot horizon passes their retirement timestamp (with a hard cap to bound memory under
    // long-lived readers). Appended at END per ABI rule above.
    struct RetiredScanEntry {
        common::transaction_t retiredAtTS = 0;
        std::unique_ptr<catalog::TableCatalogEntry> entry;
    };
    static constexpr size_t MAX_RETIRED_SCAN_ENTRIES = 256;
    mutable std::mutex scanEntryCacheMtx;
    uint64_t scanEntryCacheVersion = 0;
    std::unordered_map<const void*, std::unique_ptr<catalog::TableCatalogEntry>> scanEntryCache;
    std::deque<RetiredScanEntry> retiredScanEntries;
};

} // namespace main
} // namespace lbug
