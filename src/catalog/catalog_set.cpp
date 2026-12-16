#include "catalog/catalog_set.h"

#include <mutex>

#include "binder/ddl/bound_alter_info.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/dummy_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/assert.h"
#include "common/exception/catalog.h"
#include "common/serializer/deserializer.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace catalog {

CatalogSet::CatalogSet(bool isInternal) {
    if (isInternal) {
        nextOID = INTERNAL_CATALOG_SET_START_OID;
    }
}

CatalogSet::CatalogSet(Catalog* catalog, bool isInternal) : catalog{catalog} {
    if (isInternal) {
        nextOID = INTERNAL_CATALOG_SET_START_OID;
    }
}

static bool checkWWConflict(const Transaction* transaction, const CatalogEntry* entry) {
    return (entry->getTimestamp() >= Transaction::START_TRANSACTION_ID &&
               entry->getTimestamp() != transaction->getID()) ||
           (entry->getTimestamp() < Transaction::START_TRANSACTION_ID &&
               entry->getTimestamp() > transaction->getStartTS());
}

bool CatalogSet::containsEntry(const Transaction* transaction, const std::string& name) {
    std::shared_lock lck{mtx};
    return containsEntryNoLock(transaction, name);
}

bool CatalogSet::containsEntryNoLock(const Transaction* transaction,
    const std::string& name) const {
    if (!entries.contains(name)) {
        return false;
    }
    // Check versions.
    const auto entry =
        traverseVersionChainsForTransactionNoLock(transaction, entries.at(name).get());
    return entry != nullptr && !entry->isDeleted();
}

CatalogEntry* CatalogSet::getEntry(const Transaction* transaction, const std::string& name) {
    std::shared_lock lck{mtx};
    return getEntryNoLock(transaction, name);
}

CatalogEntry* CatalogSet::getEntryNoLock(const Transaction* transaction,
    const std::string& name) const {
    // LCOV_EXCL_START
    validateExistNoLock(transaction, name);
    // LCOV_EXCL_STOP
    const auto entry =
        traverseVersionChainsForTransactionNoLock(transaction, entries.at(name).get());
    DASSERT(entry != nullptr && !entry->isDeleted());
    return entry;
}

oid_t CatalogSet::createEntry(Transaction* transaction, std::unique_ptr<CatalogEntry> entry,
    bool skipLoggingToWAL) {
    CatalogEntry* entryPtr = nullptr;
    oid_t oid = INVALID_OID;
    {
        std::unique_lock lck{mtx};
        oid = nextOID++;
        entry->setOID(oid);
        entryPtr = createEntryNoLock(transaction, std::move(entry));
    }
    DASSERT(entryPtr);
    if (transaction->shouldAppendToUndoBuffer()) {
        transaction->pushCreateDropCatalogEntry(*this, *entryPtr, isInternal(), skipLoggingToWAL);
    }
    return oid;
}

CatalogEntry* CatalogSet::createEntryNoLock(const Transaction* transaction,
    std::unique_ptr<CatalogEntry> entry) {
    // LCOV_EXCL_START
    validateNotExistNoLock(transaction, entry->getName());
    // LCOV_EXCL_STOP
    entry->setTimestamp(transaction->getID());
    if (entries.contains(entry->getName())) {
        const auto existingEntry = entries.at(entry->getName()).get();
        if (checkWWConflict(transaction, existingEntry)) {
            throw CatalogException(std::format(
                "Write-write conflict on creating catalog entry with name {}.", entry->getName()));
        }
        if (!existingEntry->isDeleted()) {
            throw CatalogException(
                std::format("Catalog entry with name {} already exists.", entry->getName()));
        }
    }
    auto dummyEntry = createDummyEntryNoLock(entry->getName(), entry->getOID());
    entries.emplace(entry->getName(), std::move(dummyEntry));
    const auto entryPtr = entry.get();
    emplaceNoLock(std::move(entry));
    return entryPtr->getPrev();
}

void CatalogSet::emplaceNoLock(std::unique_ptr<CatalogEntry> entry) {
    entry->setOwningCatalog(catalog);
    if (entries.contains(entry->getName())) {
        entry->setPrev(std::move(entries.at(entry->getName())));
        entries.erase(entry->getName());
    }
    entries.emplace(entry->getName(), std::move(entry));
}

void CatalogSet::eraseNoLock(const std::string& name) {
    entries.erase(name);
}

std::unique_ptr<CatalogEntry> CatalogSet::createDummyEntryNoLock(std::string name, oid_t oid) {
    return std::make_unique<DummyCatalogEntry>(std::move(name), oid);
}

CatalogEntry* CatalogSet::traverseVersionChainsForTransactionNoLock(const Transaction* transaction,
    CatalogEntry* currentEntry) {
    while (currentEntry) {
        if (currentEntry->getTimestamp() == transaction->getID()) {
            // This entry is created by the current transaction.
            break;
        }
        if (currentEntry->getTimestamp() <= transaction->getStartTS()) {
            // This entry was committed before the current transaction starts.
            break;
        }
        currentEntry = currentEntry->getPrevUnsafe();
    }
    return currentEntry;
}

CatalogEntry* CatalogSet::getCommittedEntryNoLock(CatalogEntry* entry) {
    while (entry) {
        if (entry->getTimestamp() < Transaction::START_TRANSACTION_ID) {
            break;
        }
        entry = entry->getPrevUnsafe();
    }
    return entry;
}

void CatalogSet::dropEntry(Transaction* transaction, const std::string& name, oid_t oid) {
    CatalogEntry* entryPtr = nullptr;
    {
        std::unique_lock lck{mtx};
        entryPtr = dropEntryNoLock(transaction, name, oid);
    }
    DASSERT(entryPtr);
    if (transaction->shouldAppendToUndoBuffer()) {
        transaction->pushCreateDropCatalogEntry(*this, *entryPtr, isInternal());
    }
}

CatalogEntry* CatalogSet::dropEntryNoLock(const Transaction* transaction, const std::string& name,
    oid_t oid) {
    // LCOV_EXCL_START
    validateExistNoLock(transaction, name);
    // LCOV_EXCL_STOP
    if (checkWWConflict(transaction, entries.at(name).get())) {
        throw CatalogException(
            std::format("Write-write conflict on dropping catalog entry with name {}.", name));
    }
    auto tombstone = createDummyEntryNoLock(name, oid);
    tombstone->setTimestamp(transaction->getID());
    const auto tombstonePtr = tombstone.get();
    emplaceNoLock(std::move(tombstone));
    return tombstonePtr->getPrev();
}

void CatalogSet::alterTableEntry(Transaction* transaction, const binder::BoundAlterInfo& alterInfo,
    bool skipLoggingToWAL) {
    // Record the work that needs undo-buffer pushes after releasing mtx. Holding mtx while
    // acquiring the transaction's changedCatalogsMutex (inside pushAlterCatalogEntry) inverts
    // the lock order vs Transaction::publishCommit (-> graphs) vs withGraphCatalog (-> mtx)
    // and trips TSan lock-order warnings, so never push while holding mtx.
    CatalogEntry* alterOldEntry = nullptr;
    CatalogEntry* renameCreatedEntry = nullptr;
    bool isRename = false;
    auto addedRelTableOID = common::INVALID_TABLE_ID;
    {
        std::unique_lock lck{mtx};
        // LCOV_EXCL_START
        validateExistNoLock(transaction, alterInfo.tableName);
        // LCOV_EXCL_STOP
        // Concurrent ALTERs fork from the same visible version and would silently drop
        // each other's columns without this check (see #1471). Match createEntryNoLock
        // and copyTableEntryForWrite: first writer wins, concurrent writers abort.
        if (checkWWConflict(transaction, entries.at(alterInfo.tableName).get())) {
            throw CatalogException(
                std::format("Write-write conflict on altering catalog entry with name {}.",
                    alterInfo.tableName));
        }
        auto entry = getEntryNoLock(transaction, alterInfo.tableName);
        DASSERT(entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY ||
                entry->getType() == CatalogEntryType::REL_GROUP_ENTRY);
        const auto tableEntry = entry->ptrCast<TableCatalogEntry>();
        auto newEntry = tableEntry->alter(transaction->getID(), alterInfo, this);
        switch (alterInfo.alterType) {
        case AlterType::RENAME: {
            // We treat rename table as drop and create.
            dropEntryNoLock(transaction, alterInfo.tableName, entry->getOID());
            auto createdEntry = createEntryNoLock(transaction, std::move(newEntry));
            isRename = true;
            alterOldEntry = entry;
            renameCreatedEntry = createdEntry;
        } break;
        case AlterType::COMMENT:
        case AlterType::ADD_PROPERTY:
        case AlterType::DROP_PROPERTY:
        case AlterType::RENAME_PROPERTY:
        case AlterType::SET_SORTED_BY:
        case AlterType::ADD_FROM_TO_CONNECTION:
        case AlterType::DROP_FROM_TO_CONNECTION: {
            if (alterInfo.alterType == AlterType::ADD_FROM_TO_CONNECTION) {
                addedRelTableOID =
                    newEntry->ptrCast<RelGroupCatalogEntry>()->getRelEntryInfos().back().oid;
            }
            emplaceNoLock(std::move(newEntry));
            alterOldEntry = entry;
        } break;
        default: {
            UNREACHABLE_CODE;
        }
        }
    }
    if (transaction->shouldAppendToUndoBuffer()) {
        if (isRename) {
            transaction->pushAlterCatalogEntry(*this, *alterOldEntry, alterInfo, skipLoggingToWAL);
            transaction->pushCreateDropCatalogEntry(*this, *renameCreatedEntry, isInternal(),
                true /* skipLoggingToWAL */);
        } else {
            transaction->pushAlterCatalogEntry(*this, *alterOldEntry, alterInfo, false,
                addedRelTableOID);
        }
    }
}

TableCatalogEntry* CatalogSet::copyTableEntryForWrite(Transaction* transaction,
    const std::string& name) {
    TableCatalogEntry* oldEntry;
    TableCatalogEntry* newEntry;
    {
        std::unique_lock lck{mtx};
        oldEntry = getEntryNoLock(transaction, name)->ptrCast<TableCatalogEntry>();
        if (checkWWConflict(transaction, entries.at(name).get())) {
            throw CatalogException(
                std::format("Write-write conflict on updating partitioned table {}.", name));
        }
        if (oldEntry->getTimestamp() == transaction->getID()) {
            return oldEntry;
        }
        auto copy = oldEntry->copy();
        copy->setTimestamp(transaction->getID());
        newEntry = copy.get();
        emplaceNoLock(std::move(copy));
    }
    if (transaction->shouldAppendToUndoBuffer()) {
        transaction->pushCreateDropCatalogEntry(*this, *oldEntry, isInternal(),
            true /* skipLoggingToWAL */);
    }
    return newEntry;
}

void CatalogSet::updateConstraintTableName(Transaction* transaction, const std::string& name,
    const std::string& newTableName) {
    CatalogEntry* oldEntry = nullptr;
    {
        std::unique_lock lck{mtx};
        auto* entry = getEntryNoLock(transaction, name)->ptrCast<ConstraintCatalogEntry>();
        if (checkWWConflict(transaction, entries.at(name).get())) {
            throw CatalogException(
                std::format("Write-write conflict on updating constraint {}.", name));
        }
        if (entry->getTimestamp() == transaction->getID()) {
            entry->setTableName(newTableName);
            return;
        }
        auto copy = entry->copy();
        copy->setTableName(newTableName);
        copy->setTimestamp(transaction->getID());
        oldEntry = entry;
        emplaceNoLock(std::move(copy));
    }
    if (transaction->shouldAppendToUndoBuffer()) {
        transaction->pushCreateDropCatalogEntry(*this, *oldEntry, isInternal(),
            true /* skipLoggingToWAL */);
    }
}

CatalogEntrySet CatalogSet::getEntries(const Transaction* transaction) {
    CatalogEntrySet result;
    std::shared_lock lck{mtx};
    for (auto& [name, entry] : entries) {
        auto currentEntry = traverseVersionChainsForTransactionNoLock(transaction, entry.get());
        if (currentEntry == nullptr || currentEntry->isDeleted()) {
            continue;
        }
        result.emplace(name, currentEntry);
    }
    return result;
}

CatalogEntry* CatalogSet::getEntryOfOID(const Transaction* transaction, oid_t oid) {
    std::shared_lock lck{mtx};
    for (auto& [_, entry] : entries) {
        if (entry->getOID() != oid) {
            continue;
        }
        const auto currentEntry =
            traverseVersionChainsForTransactionNoLock(transaction, entry.get());
        if (currentEntry == nullptr || currentEntry->isDeleted()) {
            continue;
        }
        return currentEntry;
    }
    return nullptr;
}

void CatalogSet::readHeadEntryOfOID(oid_t oid,
    const std::function<void(const CatalogEntry*)>& read) const {
    std::shared_lock lck{mtx};
    // A rename leaves a deleted head under the old name with the same OID, so a live head
    // under the new name wins whatever the map's iteration order.
    const CatalogEntry* head = nullptr;
    for (auto& [_, entry] : entries) {
        if (entry->getOID() != oid) {
            continue;
        }
        head = entry.get();
        if (!entry->isDeleted()) {
            break;
        }
    }
    read(head);
}

bool CatalogSet::hasUnseenLiveHeadEntry(const Transaction* transaction,
    const std::function<bool(const CatalogEntry&)>& predicate) const {
    if (transaction == nullptr || transaction->isRecovery()) {
        return false;
    }
    std::shared_lock lck{mtx};
    for (const auto& [_, entry] : entries) {
        if (entry->isDeleted()) {
            continue;
        }
        if (checkWWConflict(transaction, entry.get()) && predicate(*entry)) {
            return true;
        }
    }
    return false;
}

void CatalogSet::serialize(Serializer serializer) const {
    std::vector<CatalogEntry*> entriesToSerialize;
    for (auto& [_, entry] : entries) {
        switch (entry->getType()) {
        case CatalogEntryType::SCALAR_FUNCTION_ENTRY:
        case CatalogEntryType::REWRITE_FUNCTION_ENTRY:
        case CatalogEntryType::AGGREGATE_FUNCTION_ENTRY:
        case CatalogEntryType::COPY_FUNCTION_ENTRY:
        case CatalogEntryType::TABLE_FUNCTION_ENTRY:
        case CatalogEntryType::STANDALONE_TABLE_FUNCTION_ENTRY:
        case CatalogEntryType::FOREIGN_TABLE_ENTRY:
            continue;
        default: {
            auto committedEntry = getCommittedEntryNoLock(entry.get());
            if (committedEntry && !committedEntry->isDeleted()) {
                entriesToSerialize.push_back(committedEntry);
            }
        }
        }
    }
    serializer.writeDebuggingInfo("nextOID");
    serializer.serializeValue<oid_t>(nextOID);
    serializer.writeDebuggingInfo("numEntries");
    const uint64_t numEntriesToSerialize = entriesToSerialize.size();
    serializer.serializeValue<uint64_t>(numEntriesToSerialize);
    for (const auto entry : entriesToSerialize) {
        entry->serialize(serializer);
    }
}

void CatalogSet::serializeSnapshot(Serializer serializer, const Transaction* snapshotTxn) const {
    std::shared_lock lck{mtx};
    std::vector<CatalogEntry*> entriesToSerialize;
    for (auto& [_, entry] : entries) {
        switch (entry->getType()) {
        case CatalogEntryType::SCALAR_FUNCTION_ENTRY:
        case CatalogEntryType::REWRITE_FUNCTION_ENTRY:
        case CatalogEntryType::AGGREGATE_FUNCTION_ENTRY:
        case CatalogEntryType::COPY_FUNCTION_ENTRY:
        case CatalogEntryType::TABLE_FUNCTION_ENTRY:
        case CatalogEntryType::STANDALONE_TABLE_FUNCTION_ENTRY:
        case CatalogEntryType::FOREIGN_TABLE_ENTRY:
            continue;
        default: {
            auto visibleEntry = traverseVersionChainsForTransactionNoLock(snapshotTxn, entry.get());
            if (visibleEntry && !visibleEntry->isDeleted()) {
                entriesToSerialize.push_back(visibleEntry);
            }
        }
        }
    }
    serializer.writeDebuggingInfo("nextOID");
    serializer.serializeValue<oid_t>(nextOID);
    serializer.writeDebuggingInfo("numEntries");
    const uint64_t numEntriesToSerialize = entriesToSerialize.size();
    serializer.serializeValue<uint64_t>(numEntriesToSerialize);
    for (const auto entry : entriesToSerialize) {
        entry->serialize(serializer);
    }
}

std::unique_ptr<CatalogSet> CatalogSet::deserialize(Deserializer& deserializer) {
    return deserialize(nullptr, deserializer);
}

std::unique_ptr<CatalogSet> CatalogSet::deserialize(Catalog* catalog, Deserializer& deserializer) {
    std::string debuggingInfo;
    auto catalogSet = std::make_unique<CatalogSet>();
    catalogSet->catalog = catalog;
    deserializer.validateDebuggingInfo(debuggingInfo, "nextOID");
    deserializer.deserializeValue<oid_t>(catalogSet->nextOID);
    uint64_t numEntries = 0;
    deserializer.validateDebuggingInfo(debuggingInfo, "numEntries");
    deserializer.deserializeValue<uint64_t>(numEntries);
    deserializer.validateLength(numEntries);
    for (uint64_t i = 0; i < numEntries; i++) {
        auto entry = CatalogEntry::deserialize(deserializer);
        if (entry != nullptr) {
            catalogSet->emplaceNoLock(std::move(entry));
        }
    }
    return catalogSet;
}

size_t CatalogSet::pruneObsoleteVersions(transaction_t horizon) {
    std::unique_lock lck{mtx};
    size_t pruned = 0;
    for (auto it = entries.begin(); it != entries.end();) {
        auto* head = it->second.get();
        auto* cur = head;
        // Skip uncommitted entries (UndoBuffer holds raw pointers to their immediate prev).
        while (cur != nullptr && cur->getTimestamp() >= Transaction::START_TRANSACTION_ID) {
            cur = cur->getPrevUnsafe();
        }
        if (cur == nullptr) {
            ++it;
            continue;
        }
        if (horizon != INVALID_TRANSACTION) {
            while (cur != nullptr && cur->getTimestamp() > horizon) {
                cur = cur->getPrevUnsafe();
            }
            if (cur == nullptr) {
                ++it;
                continue;
            }
        }
        // `cur` is the newest committed version visible at `horizon` (or latest committed if
        // horizon == INVALID_TRANSACTION). If `cur` is the head and is a committed tombstone
        // at or before `horizon`, erase the entire map entry; otherwise truncate strictly older
        // versions below `cur`.
        if (cur == head && cur->isDeleted() &&
            (horizon == INVALID_TRANSACTION || cur->getTimestamp() <= horizon)) {
            for (auto* p = head; p != nullptr; p = p->getPrevUnsafe()) {
                ++pruned;
            }
            it = entries.erase(it);
            continue;
        }
        if (cur->getPrevUnsafe() != nullptr) {
            for (auto* p = cur->getPrevUnsafe(); p != nullptr; p = p->getPrevUnsafe()) {
                ++pruned;
            }
            cur->setPrev(nullptr);
        }
        ++it;
    }
    return pruned;
}

size_t CatalogSet::getTotalVersionChainNodes() const {
    std::shared_lock lck{mtx};
    size_t total = 0;
    for (const auto& [_, entry] : entries) {
        for (const auto* cur = entry.get(); cur != nullptr; cur = cur->getPrevUnsafe()) {
            ++total;
        }
    }
    return total;
}

std::string CatalogSet::getOwnerCatalogName() const {
    return catalog ? catalog->getCatalogName() : "";
}

// Ideally we should not trigger the following check. Instead, we should throw more informative
// error message at catalog level.
void CatalogSet::validateExistNoLock(const Transaction* transaction,
    const std::string& name) const {
    if (!containsEntryNoLock(transaction, name)) {
        throw CatalogException(std::format("{} does not exist in catalog.", name));
    }
}

void CatalogSet::validateNotExistNoLock(const Transaction* transaction,
    const std::string& name) const {
    if (containsEntryNoLock(transaction, name)) {
        throw CatalogException(std::format("{} already exists in catalog.", name));
    }
}

} // namespace catalog
} // namespace lbug
