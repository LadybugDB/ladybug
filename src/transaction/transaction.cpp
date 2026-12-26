#include "transaction/transaction.h"

#include "catalog/catalog.h"
#include "catalog/catalog_entry/sequence_catalog_entry.h"
#include "common/exception/runtime.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/index/in_mem_pk_hash_index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/storage_manager.h"
#include "storage/table/rel_row_lookup_cache.h"
#include "storage/undo_buffer.h"
#include "storage/wal/local_wal.h"
#include "transaction/transaction_context.h"
#include <format>

using namespace lbug::catalog;

namespace lbug {
namespace transaction {

bool LocalCacheManager::put(std::unique_ptr<LocalCacheObject> object) {
    std::unique_lock lck{mtx};
    const auto key = object->getKey();
    if (cachedObjects.contains(key)) {
        return false;
    }
    cachedObjects[object->getKey()] = std::move(object);
    return true;
}

Transaction::Transaction(main::ClientContext& clientContext, TransactionType transactionType,
    common::transaction_t transactionID, common::transaction_t startTS)
    : type{transactionType}, ID{transactionID}, startTS{startTS},
      catalogPlanVersion{clientContext.getDatabase()->getGlobalCatalogPlanVersion()},
      commitTS{common::INVALID_TRANSACTION}, forceCheckpoint{false} {
    this->clientContext = &clientContext;
    localStorage = std::make_unique<storage::LocalStorage>(clientContext);
    undoBuffer = std::make_unique<storage::UndoBuffer>(storage::MemoryManager::Get(clientContext));
    currentTS = common::Timestamp::getCurrentTimestamp().value;
    localWAL = std::make_unique<storage::LocalWAL>(*storage::MemoryManager::Get(clientContext),
        clientContext.getDBConfig()->enableChecksums);
}

Transaction::Transaction(TransactionType transactionType) noexcept
    : type{transactionType}, ID{DUMMY_TRANSACTION_ID}, startTS{DUMMY_START_TIMESTAMP},
      commitTS{common::INVALID_TRANSACTION}, clientContext{nullptr}, undoBuffer{nullptr},
      forceCheckpoint{false} {
    currentTS = common::Timestamp::getCurrentTimestamp().value;
}

Transaction::Transaction(TransactionType transactionType, common::transaction_t ID,
    common::transaction_t startTS) noexcept
    : Transaction(transactionType, ID, startTS, nullptr) {}

Transaction::Transaction(TransactionType transactionType, common::transaction_t ID,
    common::transaction_t startTS, main::ClientContext* clientContext) noexcept
    : type{transactionType}, ID{ID}, startTS{startTS}, commitTS{common::INVALID_TRANSACTION},
      clientContext{clientContext}, undoBuffer{nullptr}, forceCheckpoint{false} {
    currentTS = common::Timestamp::getCurrentTimestamp().value;
}

bool Transaction::shouldLogToWAL() const {
    return isWriteTransaction() && !clientContext->isInMemory();
}

bool Transaction::shouldForceCheckpoint() const {
    return !clientContext->isInMemory() && forceCheckpoint;
}

void Transaction::writeCommitToWAL(storage::WAL* wal, uint64_t& walCommitSequence,
    uint64_t& walBlockStart) {
    walCommitSequence = 0;
    if (!shouldLogToWAL()) {
        return;
    }
    DASSERT(localWAL && wal);
    localWAL->logCommit();
    wal->logCommittedWAL(*localWAL, clientContext, walCommitSequence, &walBlockStart);
    localWAL->clear();
}

void Transaction::publishCommit() {
    clearPrivateInMemPKIndexes();
    if (commitTS == common::INVALID_TRANSACTION) {
        throw common::RuntimeException{"Cannot publish commit with an invalid commit timestamp."};
    }
    localStorage->commit();
    undoBuffer->commit(clientContext, commitTS);
    clearUncommittedNodeCopyRanges();
    std::unordered_set<catalog::Catalog*> graphCatalogsToBump;
    catalog::Catalog* mainCatalogToBump = nullptr;
    {
        std::lock_guard lck{changedCatalogsMutex};
        if (!changedCatalogs.empty()) {
            auto* mainCatalog = clientContext->getDatabase()->getCatalog();
            for (auto* catalog : changedCatalogs) {
                if (catalog == mainCatalog) {
                    mainCatalogToBump = mainCatalog;
                } else {
                    graphCatalogsToBump.insert(catalog);
                }
            }
            changedCatalogs.clear();
        }
    }
    // Bump versions without holding changedCatalogsMutex: holding it while acquiring the
    // database-manager graphs lock inverts the lock order vs CatalogSet::alterTableEntry
    // (-> changedCatalogsMutex) vs withGraphCatalog (-> CatalogSet) and trips TSan
    // lock-order warnings.
    if (mainCatalogToBump != nullptr) {
        mainCatalogToBump->incrementVersion();
    }
    // A graph dropped after its change was recorded - in this or a concurrent
    // transaction - destroys its catalog. Route the graph bumps through the
    // database manager: under its registry lock, only catalogs it currently
    // owns are advanced, so a catalog being dropped concurrently is either
    // still owned (bumped before removal) or already gone (never touched).
    if (!graphCatalogsToBump.empty()) {
        auto* dbManager = main::DatabaseManager::Get(*clientContext);
        if (dbManager != nullptr) {
            dbManager->bumpGraphCatalogVersions(graphCatalogsToBump);
        }
    }
    runCallbacks(true /* committed */);
}

void Transaction::rollback(storage::WAL*) {
    clearPrivateInMemPKIndexes();
    // Rolling back the local storage will free + evict all optimistically-allocated pages
    // Since the undo buffer may do some scanning (e.g. to delete inserted keys from the hash index)
    // this must be rolled back first
    undoBuffer->rollback(clientContext);
    localStorage->rollback();
    clearUncommittedNodeCopyRanges();
    {
        std::lock_guard lck{changedCatalogsMutex};
        changedCatalogs.clear();
    }
    runCallbacks(false /* committed */);
}

void Transaction::pushCommitCallback(std::function<void(Transaction&)> callback) {
    std::lock_guard lck{callbacksMutex};
    commitCallbacks.push_back(std::move(callback));
}

void Transaction::pushRollbackCallback(std::function<void(Transaction&)> callback) {
    std::lock_guard lck{callbacksMutex};
    rollbackCallbacks.push_back(std::move(callback));
}

// The callbacks run outside the lock: they may take locks held while callbacks are pushed.
void Transaction::runCallbacks(bool committed) {
    std::vector<std::function<void(Transaction&)>> callbacks;
    {
        std::lock_guard lck{callbacksMutex};
        callbacks.swap(committed ? commitCallbacks : rollbackCallbacks);
    }
    if (committed) {
        for (auto& callback : callbacks) {
            callback(*this);
        }
    } else {
        for (auto it = callbacks.rbegin(); it != callbacks.rend(); ++it) {
            (*it)(*this);
        }
    }
    std::lock_guard lck{callbacksMutex};
    commitCallbacks.clear();
    rollbackCallbacks.clear();
}

bool Transaction::isUnCommitted(const storage::Table&, common::offset_t nodeOffset) const {
    return nodeOffset != common::INVALID_OFFSET &&
           nodeOffset >= common::StorageConstants::MAX_NUM_ROWS_IN_TABLE;
}

bool Transaction::isUnCommitted(common::table_id_t, common::offset_t nodeOffset) const {
    return nodeOffset != common::INVALID_OFFSET &&
           nodeOffset >= common::StorageConstants::MAX_NUM_ROWS_IN_TABLE;
}

std::optional<common::row_idx_t> Transaction::tryGetLocalRowIdx(const storage::Table& table,
    common::offset_t nodeOffset) const {
    if (nodeOffset == common::INVALID_OFFSET ||
        nodeOffset < common::StorageConstants::MAX_NUM_ROWS_IN_TABLE || !localStorage ||
        !localStorage->getLocalTable(table)) {
        return std::nullopt;
    }
    return nodeOffset - common::StorageConstants::MAX_NUM_ROWS_IN_TABLE;
}

void Transaction::pushCreateDropCatalogEntry(CatalogSet& catalogSet, CatalogEntry& catalogEntry,
    bool isInternal, bool skipLoggingToWAL) {
    undoBuffer->createCatalogEntry(catalogSet, catalogEntry);
    recordCatalogChange(catalogSet.getCatalog());
    if (!shouldLogToWAL() || skipLoggingToWAL) {
        return;
    }
    DASSERT(localWAL);
    const auto newCatalogEntry = catalogEntry.getNext();
    switch (newCatalogEntry->getType()) {
    case CatalogEntryType::INDEX_ENTRY:
    case CatalogEntryType::CONSTRAINT_ENTRY:
    case CatalogEntryType::NODE_TABLE_ENTRY:
    case CatalogEntryType::REL_GROUP_ENTRY: {
        if (catalogEntry.getType() == CatalogEntryType::DUMMY_ENTRY) {
            DASSERT(catalogEntry.isDeleted());
            localWAL->logCreateCatalogEntryRecord(catalogSet.getOwnerCatalogName(), newCatalogEntry,
                isInternal);
        } else {
            throw common::RuntimeException("This shouldn't happen. Alter table is not supported.");
        }
    } break;
    case CatalogEntryType::SEQUENCE_ENTRY: {
        DASSERT(
            catalogEntry.getType() == CatalogEntryType::DUMMY_ENTRY && catalogEntry.isDeleted());
        if (newCatalogEntry->hasParent()) {
            // We don't log SERIAL catalog entry creation as it is implicit
            return;
        }
        localWAL->logCreateCatalogEntryRecord(catalogSet.getOwnerCatalogName(), newCatalogEntry,
            isInternal);
    } break;
    case CatalogEntryType::SCALAR_MACRO_ENTRY:
    case CatalogEntryType::TYPE_ENTRY:
    case CatalogEntryType::GRAPH_ENTRY: {
        DASSERT(
            catalogEntry.getType() == CatalogEntryType::DUMMY_ENTRY && catalogEntry.isDeleted());
        localWAL->logCreateCatalogEntryRecord(catalogSet.getOwnerCatalogName(), newCatalogEntry,
            isInternal);
    } break;
    case CatalogEntryType::DUMMY_ENTRY: {
        DASSERT(newCatalogEntry->isDeleted());
        if (catalogEntry.hasParent()) {
            return;
        }
        switch (catalogEntry.getType()) {
        case CatalogEntryType::INDEX_ENTRY:
        case CatalogEntryType::CONSTRAINT_ENTRY:
        case CatalogEntryType::SCALAR_MACRO_ENTRY:
        case CatalogEntryType::NODE_TABLE_ENTRY:
        case CatalogEntryType::REL_GROUP_ENTRY:
        case CatalogEntryType::SEQUENCE_ENTRY:
        case CatalogEntryType::GRAPH_ENTRY: {
            localWAL->logDropCatalogEntryRecord(catalogSet.getOwnerCatalogName(),
                catalogEntry.getOID(), catalogEntry.getType());
        } break;
        case CatalogEntryType::SCALAR_FUNCTION_ENTRY:
        case CatalogEntryType::TABLE_FUNCTION_ENTRY:
        case CatalogEntryType::STANDALONE_TABLE_FUNCTION_ENTRY: {
            // DO NOTHING. We don't persist function entries.
        } break;
        case CatalogEntryType::TYPE_ENTRY:
        default: {
            throw common::RuntimeException(std::format("Not supported catalog entry type {} yet.",
                CatalogEntryTypeUtils::toString(catalogEntry.getType())));
        }
        }
    } break;
    case CatalogEntryType::SCALAR_FUNCTION_ENTRY:
    case CatalogEntryType::TABLE_FUNCTION_ENTRY:
    case CatalogEntryType::STANDALONE_TABLE_FUNCTION_ENTRY: {
        // DO NOTHING. We don't persist function entries.
    } break;
    default: {
        throw common::RuntimeException(std::format("Not supported catalog entry type {} yet.",
            CatalogEntryTypeUtils::toString(catalogEntry.getType())));
    }
    }
}

void Transaction::pushAlterCatalogEntry(CatalogSet& catalogSet, CatalogEntry& catalogEntry,
    const binder::BoundAlterInfo& alterInfo, bool skipLoggingToWAL,
    common::table_id_t addedRelTableOID) {
    undoBuffer->createCatalogEntry(catalogSet, catalogEntry);
    recordCatalogChange(catalogSet.getCatalog());
    if (shouldLogToWAL() && !skipLoggingToWAL) {
        DASSERT(localWAL);
        localWAL->logAlterCatalogEntryRecord(catalogSet.getOwnerCatalogName(), &alterInfo,
            addedRelTableOID);
    }
}

void Transaction::pushSequenceChange(SequenceCatalogEntry* sequenceEntry, int64_t kCount,
    const SequenceRollbackData& data) {
    undoBuffer->createSequenceChange(*sequenceEntry, data);
    recordCatalogChange(sequenceEntry->getOwningCatalog());
    if (shouldLogToWAL()) {
        DASSERT(localWAL);
        localWAL->logUpdateSequenceRecord(sequenceEntry->getOwningCatalogName(),
            sequenceEntry->getOID(), kCount, sequenceEntry->getName());
    }
}

void Transaction::retireGraphCatalog(std::unique_ptr<catalog::Catalog> catalog) {
    retiredGraphCatalogs.push_back(std::move(catalog));
}

void Transaction::pushInsertInfo(common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
    common::row_idx_t numRows, const storage::VersionRecordHandler* versionRecordHandler) const {
    undoBuffer->createInsertInfo(nodeGroupIdx, startRow, numRows, versionRecordHandler);
}

void Transaction::pushDeleteInfo(common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
    common::row_idx_t numRows, const storage::VersionRecordHandler* versionRecordHandler) const {
    undoBuffer->createDeleteInfo(nodeGroupIdx, startRow, numRows, versionRecordHandler);
}

void Transaction::pushVectorUpdateInfo(storage::UpdateInfo& updateInfo,
    const common::idx_t vectorIdx, storage::VectorUpdateInfo& vectorUpdateInfo,
    common::transaction_t version,
    const storage::VersionRecordHandler* versionRecordHandler) const {
    undoBuffer->createVectorUpdateInfo(&updateInfo, vectorIdx, &vectorUpdateInfo, version,
        versionRecordHandler);
}

Transaction::~Transaction() = default;

storage::RelRowLookupCache* Transaction::getRelRowLookupCache() {
    if (!isWriteTransaction() && !isRecovery()) {
        return nullptr;
    }
    if (!relRowLookupCache) {
        relRowLookupCache = std::make_unique<storage::RelRowLookupCache>();
    }
    return relRowLookupCache.get();
}

common::offset_t Transaction::getMinUncommittedNodeOffset(const storage::Table&) const {
    return common::StorageConstants::MAX_NUM_ROWS_IN_TABLE;
}

common::offset_t Transaction::getMinUncommittedNodeOffset(common::table_id_t) const {
    return common::StorageConstants::MAX_NUM_ROWS_IN_TABLE;
}

void Transaction::recordCatalogChange(catalog::Catalog* catalog) {
    if (catalog == nullptr) {
        return;
    }
    std::lock_guard lck{changedCatalogsMutex};
    changedCatalogs.insert(catalog);
}

Transaction* Transaction::Get(const main::ClientContext& context) {
    return TransactionContext::Get(context)->getActiveTransaction();
}

bool Transaction::hasCatalogChanges() const {
    std::lock_guard lck{changedCatalogsMutex};
    return !changedCatalogs.empty();
}

void Transaction::markUncommittedNodeCopy(const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    uncommittedCopyNodeTables.insert(table);
    privateInMemPKIndexes.erase(table);
    failedInMemPKBuildTables.erase(table);
}

bool Transaction::hasUncommittedNodeCopy(const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return false;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    return uncommittedCopyNodeTables.contains(table);
}

void Transaction::recordUncommittedNodeCopy(const storage::NodeTable* table,
    catalog::Catalog* ownerCatalog, common::offset_t startOffset, common::offset_t numRows) const {
    if (table == nullptr || numRows == 0 || isDummy()) {
        return;
    }
    std::lock_guard lck{uncommittedCopyRangesMtx};
    auto& entry = uncommittedCopyRanges[table];
    if (entry.ownerCatalog == nullptr) {
        entry.ownerCatalog = ownerCatalog;
    }
    if (!entry.ranges.empty() &&
        entry.ranges.back().startOffset + entry.ranges.back().numRows == startOffset) {
        entry.ranges.back().numRows += numRows;
    } else {
        entry.ranges.push_back(UncommittedNodeCopyRange{startOffset, numRows});
    }
}

bool Transaction::hasUncommittedNodeCopyRanges(const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return false;
    }
    std::lock_guard lck{uncommittedCopyRangesMtx};
    const auto it = uncommittedCopyRanges.find(table);
    return it != uncommittedCopyRanges.end() && !it->second.ranges.empty();
}

std::unordered_map<const storage::NodeTable*, UncommittedNodeCopyEntry>
Transaction::getUncommittedNodeCopyRanges() const {
    std::lock_guard lck{uncommittedCopyRangesMtx};
    return uncommittedCopyRanges;
}

void Transaction::clearUncommittedNodeCopyRanges() const {
    std::lock_guard lck{uncommittedCopyRangesMtx};
    uncommittedCopyRanges.clear();
}

void Transaction::markInMemPKBuildFailed(const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    failedInMemPKBuildTables.insert(table);
}

bool Transaction::hasInMemPKBuildFailed(const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return false;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    return failedInMemPKBuildTables.contains(table);
}

std::shared_ptr<storage::InMemPKHashIndex> Transaction::getPrivateInMemPKIndex(
    const storage::NodeTable* table) const {
    if (table == nullptr || isDummy()) {
        return nullptr;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    const auto it = privateInMemPKIndexes.find(table);
    if (it != privateInMemPKIndexes.end()) {
        return it->second;
    }
    return nullptr;
}

void Transaction::setPrivateInMemPKIndex(const storage::NodeTable* table,
    std::shared_ptr<storage::InMemPKHashIndex> index) const {
    if (table == nullptr || isDummy()) {
        return;
    }
    std::lock_guard lck{inMemPKCacheMtx};
    if (index == nullptr) {
        privateInMemPKIndexes.erase(table);
    } else {
        privateInMemPKIndexes[table] = std::move(index);
    }
}

void Transaction::clearPrivateInMemPKIndexes() const {
    std::lock_guard lck{inMemPKCacheMtx};
    privateInMemPKIndexes.clear();
    uncommittedCopyNodeTables.clear();
    failedInMemPKBuildTables.clear();
}

Transaction DUMMY_TRANSACTION = Transaction(TransactionType::DUMMY);
Transaction DUMMY_CHECKPOINT_TRANSACTION = Transaction(TransactionType::CHECKPOINT,
    Transaction::DUMMY_TRANSACTION_ID, Transaction::START_TRANSACTION_ID - 1);

} // namespace transaction
} // namespace lbug
