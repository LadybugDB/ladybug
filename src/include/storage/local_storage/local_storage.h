#pragma once

#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/copy_constructors.h"
#include "storage/local_storage/local_table.h"
#include "storage/optimistic_allocator.h"

namespace lbug {
namespace main {
class ClientContext;
} // namespace main
namespace transaction {
class TransactionManager;
} // namespace transaction
namespace storage {
class ArtPrimaryKeyIndex;
class NodeGroup;
class StorageManager;
// Local tables are keyed by their owning catalog as well as their table ID: table IDs are
// per-catalog, so a transaction touching several graphs can hold uncommitted state for
// same-ID tables in different catalogs.
struct LocalTableKey {
    std::string ownerCatalogName;
    common::table_id_t tableID;
    bool operator==(const LocalTableKey&) const = default;
};

struct LocalTableKeyHash {
    std::size_t operator()(const LocalTableKey& key) const {
        return std::hash<std::string>{}(key.ownerCatalogName) ^
               (std::hash<common::table_id_t>{}(key.tableID) << 1);
    }
};

struct LocalConstraintKey {
    StorageManager* storageManager = nullptr;
    common::oid_t constraintOID = common::INVALID_OID;
    bool operator==(const LocalConstraintKey&) const = default;
};

struct LocalConstraintKeyHash {
    std::size_t operator()(const LocalConstraintKey& key) const {
        return std::hash<const void*>{}(key.storageManager) ^
               (std::hash<common::oid_t>{}(key.constraintOID) << 1);
    }
};

struct LocalConstraintDelta {
    std::string constraintName;
    std::unordered_set<std::string> insertedKeys;
    std::unordered_set<std::string> deletedCommittedKeys;
    std::unique_ptr<ArtPrimaryKeyIndex> bulkInsertedKeys;
    uint64_t baseCommittedVersion = 0;
    bool hasBaseCommittedVersion = false;

    LocalConstraintDelta();
    ~LocalConstraintDelta();
    LocalConstraintDelta(LocalConstraintDelta&&) noexcept;
    LocalConstraintDelta& operator=(LocalConstraintDelta&&) noexcept;
};

// Data structures in LocalStorage are not thread-safe.
// For now, we only support single thread insertions and updates. Once we optimize them with
// multiple threads, LocalStorage and its related data structures should be reworked to be
// thread-safe.
class LocalStorage {
public:
    explicit LocalStorage(main::ClientContext& clientContext);
    DELETE_COPY_AND_MOVE(LocalStorage);
    ~LocalStorage();

    // Do nothing if the table already exists, otherwise create a new local table and register
    // this transaction as a writer of `table` (see TransactionManager::addLocalWriter). Throws
    // a write-write conflict when another transaction changed the table's columns, dropped it,
    // or created a new UNIQUE constraint on it after this one's snapshot.
    LocalTable* getOrCreateLocalTable(Table& table);
    // Registers this transaction as a writer of `table` without creating a LocalTable (used by
    // deletes on committed rows so concurrent CREATE CONSTRAINT sees this writer and vice versa).
    void registerTableWriter(Table& table);
    // Return nullptr if no local table exists.
    LocalTable* getLocalTable(const Table& table) const;
    // Return nullptr if no local table exists, or several owners hold the same table ID.
    LocalTable* getLocalTable(common::table_id_t tableID) const;

    // Optimistic page allocation is scoped to one storage manager (each partition child has
    // its own data file and page manager). `sm == nullptr` selects the main database file.
    // Allocators are cached per StorageManager so repeated calls for the same file (e.g. one
    // call per batch-insert target) share a single allocator, and commit/rollback covers each
    // file exactly once.
    PageAllocator* addOptimisticAllocator(StorageManager* sm = nullptr);
    void retainOptimisticAllocations(StorageManager* sm, const NodeGroup& nodeGroup);

    void commit();
    void rollback();

    // Transactional UNIQUE constraint delta & staged DDL overlay (keyed by constraint OID).
    // Shared StorageManager::constraintIndexes is never mutated until commit.
    ArtPrimaryKeyIndex* getEffectiveConstraintIndex(StorageManager* sm,
        common::oid_t constraintOID) const;
    bool constraintKeyExistsInDelta(StorageManager* sm, common::oid_t constraintOID,
        const std::vector<uint8_t>& key, bool& deletedInTxn) const;
    bool checkAndRecordConstraintKey(StorageManager* sm, common::oid_t constraintOID,
        const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
        const std::vector<uint8_t>& key, bool isBulk);
    void recordConstraintInsert(StorageManager* sm, common::oid_t constraintOID,
        const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
        const std::vector<uint8_t>& key);
    void recordConstraintDelete(StorageManager* sm, common::oid_t constraintOID,
        const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
        const std::vector<uint8_t>& key);
    void stageCreatedConstraintIndex(StorageManager* sm, common::oid_t constraintOID,
        std::unique_ptr<ArtPrimaryKeyIndex> index);
    void stageDroppedConstraintIndex(StorageManager* sm, common::oid_t constraintOID);
    void stageReplacedConstraintIndex(StorageManager* sm, common::oid_t constraintOID,
        std::unique_ptr<ArtPrimaryKeyIndex> newIndex);

private:
    void validateConstraintDeltasBeforeCommit() const;
    void applyConstraintDeltasOnCommit();
    void rollbackConstraintChanges();

private:
    main::ClientContext& clientContext;
    std::unordered_map<LocalTableKey, std::unique_ptr<LocalTable>, LocalTableKeyHash> tables;
    // Extra writer registrations for delete-only tables not present in `tables`.
    std::unordered_set<LocalTableKey, LocalTableKeyHash> extraWriterTables;
    // Set with the first local table or extra writer; every registered table is unregistered in
    // ~LocalStorage().
    transaction::TransactionManager* transactionManager = nullptr;

    // The mutex is only needed when working with the optimistic allocators
    std::mutex mtx;
    std::vector<std::unique_ptr<OptimisticAllocator>> optimisticAllocators;
    std::unordered_map<StorageManager*, OptimisticAllocator*> allocatorsByStorageManager;

    // Transactional overlay and staged DDL changes for ART-backed UNIQUE constraints.
    mutable std::mutex constraintMtx;
    std::unordered_map<LocalConstraintKey, LocalConstraintDelta, LocalConstraintKeyHash>
        constraintDeltas;
    std::unordered_map<LocalConstraintKey, std::unique_ptr<ArtPrimaryKeyIndex>,
        LocalConstraintKeyHash>
        pendingConstraintIndexes;
    std::unordered_set<LocalConstraintKey, LocalConstraintKeyHash> pendingDroppedConstraints;
};

} // namespace storage
} // namespace lbug
