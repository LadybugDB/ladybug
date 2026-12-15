#pragma once

#include <functional>
#include <mutex>
#include <shared_mutex>

#include "catalog_entry/catalog_entry.h"
#include "common/case_insensitive_map.h"

namespace lbug {
namespace binder {
struct BoundAlterInfo;
} // namespace binder

namespace storage {
class UndoBuffer;
} // namespace storage

namespace transaction {
class Transaction;
} // namespace transaction

using CatalogEntrySet = common::case_insensitive_map_t<catalog::CatalogEntry*>;

namespace catalog {
class Catalog;
class TableCatalogEntry;

class LBUG_API CatalogSet {
    friend class storage::UndoBuffer;

public:
    CatalogSet() = default;
    explicit CatalogSet(bool isInternal);
    explicit CatalogSet(Catalog* catalog, bool isInternal = false);
    bool containsEntry(const transaction::Transaction* transaction, const std::string& name);
    CatalogEntry* getEntry(const transaction::Transaction* transaction, const std::string& name);
    common::oid_t createEntry(transaction::Transaction* transaction,
        std::unique_ptr<CatalogEntry> entry, bool skipLoggingToWAL = false);
    void dropEntry(transaction::Transaction* transaction, const std::string& name,
        common::oid_t oid);

    void alterTableEntry(transaction::Transaction* transaction,
        const binder::BoundAlterInfo& alterInfo, bool skipLoggingToWAL = false);
    // The caller supplies the WAL representation. Dynamic partition membership is
    // reconstructed from child creation records; this copy supplies MVCC and undo.
    TableCatalogEntry* copyTableEntryForWrite(transaction::Transaction* transaction,
        const std::string& name);
    // Versioned update of a constraint entry's cached tableName (used by ALTER TABLE RENAME).
    void updateConstraintTableName(transaction::Transaction* transaction, const std::string& name,
        const std::string& newTableName);

    CatalogEntrySet getEntries(const transaction::Transaction* transaction);
    CatalogEntry* getEntryOfOID(const transaction::Transaction* transaction, common::oid_t oid);
    // Calls `read` with the newest version-chain head for an OID, bypassing transaction
    // visibility, to detect DDL that committed after the caller's snapshot or is still
    // uncommitted. The head is a deleted tombstone only when no live head carries the OID,
    // and null when no head does. `read` runs under this set's lock, which rollback also
    // takes, so the head cannot be freed while it is read.
    void readHeadEntryOfOID(common::oid_t oid,
        const std::function<void(const CatalogEntry*)>& read) const;
    // Returns true if any non-deleted head entry matching `predicate` was created by another
    // transaction after `transaction`'s snapshot (committed or uncommitted).
    bool hasUnseenLiveHeadEntry(const transaction::Transaction* transaction,
        const std::function<bool(const CatalogEntry&)>& predicate) const;

    void serialize(common::Serializer serializer) const;
    void serializeSnapshot(common::Serializer serializer,
        const transaction::Transaction* snapshotTxn) const;
    static std::unique_ptr<CatalogSet> deserialize(common::Deserializer& deserializer);
    static std::unique_ptr<CatalogSet> deserialize(Catalog* catalog,
        common::Deserializer& deserializer);

    Catalog* getCatalog() const { return catalog; }
    std::string getOwnerCatalogName() const;

    common::oid_t getNextOID() {
        std::unique_lock lck{mtx};
        return nextOID++;
    }

    common::oid_t getNextOIDNoLock() { return nextOID++; }

    common::oid_t peekNextOID() const {
        std::shared_lock lck{mtx};
        return nextOID;
    }

    // Reclaims obsolete committed version-chain nodes strictly older than `horizon` (or all
    // superseded versions when `horizon == INVALID_TRANSACTION`), and erases fully obsolete
    // deleted chains. Never touches uncommitted entries or their immediate prev pointers.
    size_t pruneObsoleteVersions(common::transaction_t horizon);
    size_t getTotalVersionChainNodes() const;

private:
    bool containsEntryNoLock(const transaction::Transaction* transaction,
        const std::string& name) const;
    CatalogEntry* getEntryNoLock(const transaction::Transaction* transaction,
        const std::string& name) const;
    CatalogEntry* createEntryNoLock(const transaction::Transaction* transaction,
        std::unique_ptr<CatalogEntry> entry);
    CatalogEntry* dropEntryNoLock(const transaction::Transaction* transaction,
        const std::string& name, common::oid_t oid);

    void validateExistNoLock(const transaction::Transaction* transaction,
        const std::string& name) const;
    void validateNotExistNoLock(const transaction::Transaction* transaction,
        const std::string& name) const;

    void emplaceNoLock(std::unique_ptr<CatalogEntry> entry);
    void eraseNoLock(const std::string& name);

    static std::unique_ptr<CatalogEntry> createDummyEntryNoLock(std::string name,
        common::oid_t oid);

    static CatalogEntry* traverseVersionChainsForTransactionNoLock(
        const transaction::Transaction* transaction, CatalogEntry* currentEntry);
    static CatalogEntry* getCommittedEntryNoLock(CatalogEntry* entry);
    bool isInternal() const { return nextOID >= INTERNAL_CATALOG_SET_START_OID; }

public:
    // To ensure the uniqueness of the OID and avoid conflict with user tables/sequence, we make the
    // start OID of the internal catalog set to be 2^63.
    static constexpr common::oid_t INTERNAL_CATALOG_SET_START_OID = 1LL << 63;

private:
    mutable std::shared_mutex mtx;
    Catalog* catalog = nullptr;
    common::oid_t nextOID = 0;
    common::case_insensitive_map_t<std::unique_ptr<CatalogEntry>> entries;
};

} // namespace catalog
} // namespace lbug
