#include "storage/local_storage/local_storage.h"

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/exception/catalog.h"
#include "common/exception/runtime.h"
#include "common/string_utils.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "storage/index/art_index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_rel_table.h"
#include "storage/local_storage/local_table.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"
#include "storage/table/table.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

namespace {
catalog::Catalog* getMainCatalog(main::ClientContext& clientContext) {
    return clientContext.getDatabase()->getCatalog();
}

// Staged rows are appended to storage by column ID, so two versions of a table have the same
// columns when the IDs and types match. A rename or a comment keeps them. ADD and DROP change
// them, and so does DROP followed by ADD of the same name, which keeps the column count.
bool hasSameColumns(const catalog::TableCatalogEntry& lhs, const catalog::TableCatalogEntry& rhs) {
    // getProperties(), not getProperty(i): property IDs skip dropped properties, so positional
    // getProperty(i) throws after a DROP.
    const auto lhsProps = lhs.getProperties();
    const auto rhsProps = rhs.getProperties();
    if (lhsProps.size() != rhsProps.size()) {
        return false;
    }
    for (auto i = 0u; i < lhsProps.size(); i++) {
        if (lhs.getColumnID(lhsProps[i].getName()) != rhs.getColumnID(rhsProps[i].getName()) ||
            lhsProps[i].getType() != rhsProps[i].getType()) {
            return false;
        }
    }
    return true;
}

// The newest catalog version of the table, committed or not, decides the columns its storage
// has; `tableEntry` is the version this transaction sees.
void throwIfColumnsChanged(const catalog::Catalog& ownerCatalog,
    const catalog::TableCatalogEntry& tableEntry, const std::string& tableName) {
    bool dropped = false;
    bool columnsChanged = false;
    ownerCatalog.readLatestTableEntry(tableEntry.getTableID(), [&](const auto* head) {
        const auto* headTable = (head != nullptr && !head->isDeleted()) ?
                                    dynamic_cast<const catalog::TableCatalogEntry*>(head) :
                                    nullptr;
        dropped = headTable == nullptr;
        columnsChanged = !dropped && !hasSameColumns(tableEntry, *headTable);
    });
    if (dropped) {
        throw common::CatalogException{std::format(
            "Write-write conflict on inserting into table {}: it was dropped by another "
            "transaction.",
            tableName)};
    }
    if (columnsChanged) {
        throw common::CatalogException{
            std::format("Write-write conflict on inserting into table {}: its columns were "
                        "changed by another transaction.",
                tableName)};
    }
}

void throwIfConstraintsChanged(const catalog::Catalog& ownerCatalog,
    const transaction::Transaction* transaction, common::table_id_t tableID,
    const std::string& tableName) {
    if (ownerCatalog.hasUnseenLatestConstraint(transaction, tableID)) {
        throw common::CatalogException{
            std::format("Write-write conflict on modifying table {}: a UNIQUE constraint was "
                        "created on it by another transaction.",
                tableName)};
    }
}

// Creates the LocalTable for `table` and registers `writer` with `transactionManager` if
// `alreadyRegistered` is false (see TransactionManager::addLocalWriter).
std::unique_ptr<LocalTable> makeLocalTable(catalog::Catalog* ownerCatalog,
    transaction::Transaction* transaction, const LocalTableKey& key, Table& table,
    MemoryManager& mm, transaction::TransactionManager& transactionManager,
    const LocalStorage* writer, bool alreadyRegistered) {
    std::unique_ptr<LocalTable> localTable;
    catalog::TableCatalogEntry* tableEntry = nullptr;
    std::string tableName;
    common::table_id_t constraintTargetTableID = common::INVALID_TABLE_ID;
    switch (table.getTableType()) {
    case TableType::NODE: {
        tableEntry = ownerCatalog->getTableCatalogEntry(transaction, table.getTableID());
        localTable = std::make_unique<LocalNodeTable>(tableEntry, table, mm);
        // A partition stages the inserts made into its partitioned table, which the user named.
        const auto* nodeEntry = tableEntry->ptrCast<catalog::NodeTableCatalogEntry>();
        tableName =
            nodeEntry->isPartitionChild() ?
                ownerCatalog->getTableCatalogEntry(transaction, nodeEntry->getParentTableID())
                    ->getName() :
                tableEntry->getName();
        constraintTargetTableID = nodeEntry->isPartitionChild() ? nodeEntry->getParentTableID() :
                                                                  tableEntry->getTableID();
    } break;
    case TableType::REL: {
        // A rel table's catalog entry is its rel group's, not its own table ID's.
        tableEntry =
            ownerCatalog->getTableCatalogEntry(transaction, table.cast<RelTable>().getRelGroupID());
        localTable = std::make_unique<LocalRelTable>(tableEntry, table, mm);
        tableName = tableEntry->getName();
        constraintTargetTableID = tableEntry->getTableID();
    } break;
    default:
        UNREACHABLE_CODE;
    }
    if (alreadyRegistered) {
        // Previously registered as an update/delete writer; still verify column layout before
        // staging new rows.
        throwIfColumnsChanged(*ownerCatalog, *tableEntry, tableName);
    } else {
        transactionManager.addLocalWriter(key.ownerCatalogName, key.tableID, writer, [&] {
            throwIfColumnsChanged(*ownerCatalog, *tableEntry, tableName);
            throwIfConstraintsChanged(*ownerCatalog, transaction, constraintTargetTableID,
                tableName);
        });
    }
    return localTable;
}
} // namespace

LocalStorage::LocalStorage(main::ClientContext& clientContext) : clientContext{clientContext} {}

LocalStorage::~LocalStorage() {
    for (const auto& key : modifiedTables) {
        transactionManager->removeLocalWriter(key.ownerCatalogName, key.tableID, this);
    }
}

LocalTable* LocalStorage::getOrCreateLocalTable(Table& table) {
    const auto tableID = table.getTableID();
    const auto key = LocalTableKey{table.getOwnerCatalogName(), tableID};
    auto transaction = transaction::Transaction::Get(clientContext);
    auto& mm = *MemoryManager::Get(clientContext);
    if (!tables.contains(key)) {
        transactionManager = transaction::TransactionManager::Get(clientContext);
        const bool alreadyRegistered = modifiedTables.contains(key);
        // The owner catalog must stay alive while the local table reads its entry, so a
        // graph owner is resolved under the registry's shared lock (withGraphCatalog) —
        // a concurrent DROP GRAPH can destroy the catalog the moment a plain
        // getGraphCatalog lookup releases it.
        if (key.ownerCatalogName.empty()) {
            tables[key] = makeLocalTable(getMainCatalog(clientContext), transaction, key, table, mm,
                *transactionManager, this, alreadyRegistered);
        } else {
            main::DatabaseManager::Get(clientContext)
                ->withGraphCatalog(key.ownerCatalogName, [&](catalog::Catalog* ownerCatalog) {
                    tables[key] = makeLocalTable(ownerCatalog, transaction, key, table, mm,
                        *transactionManager, this, alreadyRegistered);
                    tableOwnerCatalogs[key] = ownerCatalog;
                });
        }
        modifiedTables.insert(key);
    }
    return tables.at(key).get();
}

void LocalStorage::registerTableWriter(Table& table) {
    const auto key = LocalTableKey{table.getOwnerCatalogName(), table.getTableID()};
    if (modifiedTables.contains(key)) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(clientContext);
    transactionManager = transaction::TransactionManager::Get(clientContext);
    const auto registerWithCatalog = [&](catalog::Catalog* ownerCatalog) {
        common::table_id_t targetID = table.getTableID();
        std::string tableName = table.getTableName();
        if (table.getTableType() == TableType::NODE) {
            auto* entry = ownerCatalog->getTableCatalogEntry(transaction, table.getTableID())
                              ->ptrCast<catalog::NodeTableCatalogEntry>();
            if (entry->isPartitionChild()) {
                targetID = entry->getParentTableID();
                tableName = ownerCatalog->getTableCatalogEntry(transaction, targetID)->getName();
            }
        } else if (table.getTableType() == TableType::REL) {
            targetID = table.cast<RelTable>().getRelGroupID();
            tableName = ownerCatalog->getTableCatalogEntry(transaction, targetID)->getName();
        }
        transactionManager->addLocalWriter(key.ownerCatalogName, key.tableID, this,
            [&] { throwIfConstraintsChanged(*ownerCatalog, transaction, targetID, tableName); });
    };
    if (key.ownerCatalogName.empty()) {
        registerWithCatalog(getMainCatalog(clientContext));
    } else {
        main::DatabaseManager::Get(clientContext)
            ->withGraphCatalog(key.ownerCatalogName, registerWithCatalog);
    }
    modifiedTables.insert(key);
}

LocalTable* LocalStorage::getLocalTable(const Table& table) const {
    const auto key = LocalTableKey{table.getOwnerCatalogName(), table.getTableID()};
    if (tables.contains(key)) {
        return tables.at(key).get();
    }
    return nullptr;
}

LocalTable* LocalStorage::getLocalTable(common::table_id_t tableID) const {
    LocalTable* result = nullptr;
    for (const auto& [key, table] : tables) {
        if (key.tableID != tableID) {
            continue;
        }
        if (result != nullptr) {
            return nullptr;
        }
        result = table.get();
    }
    return result;
}

PageAllocator* LocalStorage::addOptimisticAllocator(StorageManager* sm) {
    auto* effectiveSM = sm != nullptr ? sm : StorageManager::Get(clientContext);
    auto* dataFH = effectiveSM->getDataFH();
    if (dataFH->isInMemoryMode()) {
        return dataFH->getPageManager();
    }
    UniqLock lck{mtx};
    if (const auto it = allocatorsByStorageManager.find(effectiveSM);
        it != allocatorsByStorageManager.end()) {
        return it->second;
    }
    optimisticAllocators.emplace_back(
        std::make_unique<OptimisticAllocator>(*dataFH->getPageManager()));
    auto* allocator = optimisticAllocators.back().get();
    allocatorsByStorageManager[effectiveSM] = allocator;
    return allocator;
}

void LocalStorage::retainOptimisticAllocations(StorageManager* sm, const NodeGroup& nodeGroup) {
    auto* effectiveSM = sm != nullptr ? sm : StorageManager::Get(clientContext);
    const auto it = allocatorsByStorageManager.find(effectiveSM);
    if (it == allocatorsByStorageManager.end()) {
        // In-memory databases and transactions that allocated no pages in this file have
        // nothing in the optimistic rollback list.
        return;
    }
    // Reuse the column hierarchy's page traversal without freeing the retained pages.
    struct PageRetainer final : PageAllocator {
        explicit PageRetainer(OptimisticAllocator& allocator)
            : PageAllocator{allocator.getDataFH()}, allocator{allocator} {}
        PageRange allocatePageRange(common::page_idx_t) override { UNREACHABLE_CODE; }
        void freePageRange(PageRange block) override { allocator.retainPageRange(block); }
        OptimisticAllocator& allocator;
    } retainer{*it->second};
    nodeGroup.reclaimStorage(retainer);
}

LocalIndexLookupState LocalStorage::lookupConstraintDelta(StorageManager* sm,
    common::oid_t constraintOID, const std::vector<uint8_t>& key) const {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    const auto it = constraintDeltas.find(mapKey);
    if (it == constraintDeltas.end()) {
        return LocalIndexLookupState::KEY_NOT_EXIST;
    }
    return it->second.lookup(key);
}

bool LocalStorage::checkAndRecordConstraintKey(StorageManager* sm, common::oid_t constraintOID,
    const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key, bool isBulk) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    auto& delta = constraintDeltas[mapKey];
    delta.setName(constraintName);
    return delta.checkAndRecord(committedIndex, key, isBulk);
}

void LocalStorage::recordCommittedNodeStartOffset(const std::string& ownerCatalogName,
    common::table_id_t tableID, common::offset_t startOffset) {
    committedNodeStartOffsets[LocalTableKey{ownerCatalogName, tableID}] = startOffset;
}

common::offset_t LocalStorage::remapCommittedNodeOffset(const std::string& ownerCatalogName,
    common::table_id_t tableID, common::offset_t nodeOffset) const {
    if (nodeOffset == INVALID_OFFSET || nodeOffset < StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
        return nodeOffset;
    }
    const auto it = committedNodeStartOffsets.find(LocalTableKey{ownerCatalogName, tableID});
    DASSERT(it != committedNodeStartOffsets.end());
    if (it == committedNodeStartOffsets.end()) {
        return nodeOffset;
    }
    return it->second + (nodeOffset - StorageConstants::MAX_NUM_ROWS_IN_TABLE);
}

void LocalStorage::recordConstraintInsert(StorageManager* sm, common::oid_t constraintOID,
    const std::string& constraintName, const ArtPrimaryKeyIndex*, const std::vector<uint8_t>& key,
    std::vector<LocalConstraintDelta::EndpointRemapPatch> endpointPatches) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    auto& delta = constraintDeltas[mapKey];
    delta.setName(constraintName);
    delta.recordInsert(key, std::move(endpointPatches));
}

void LocalStorage::recordConstraintDelete(StorageManager* sm, common::oid_t constraintOID,
    const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    auto& delta = constraintDeltas[mapKey];
    delta.setName(constraintName);
    delta.recordDelete(committedIndex, key);
}

void LocalStorage::clearConstraintDelta(StorageManager* sm, common::oid_t constraintOID) {
    std::lock_guard lck{constraintMtx};
    constraintDeltas.erase(LocalConstraintKey{sm, constraintOID});
}

void LocalStorage::validateConstraintDeltasBeforeCommit() const {
    auto* transaction = transaction::Transaction::Get(clientContext);
    if (transaction != nullptr && transaction->isRecovery()) {
        return;
    }
    std::lock_guard lck{constraintMtx};
    for (const auto& [key, delta] : constraintDeltas) {
        auto targetIndex = key.storageManager->getConstraintIndexShared(key.constraintOID);
        if (targetIndex == nullptr) {
            throw common::CatalogException(
                std::format("Write-write conflict on constraint {}: it was dropped by another "
                            "transaction.",
                    delta.getName()));
        }
        delta.validateAgainst(*targetIndex);
    }
}

void LocalStorage::applyConstraintDeltasOnCommit() {
    std::lock_guard lck{constraintMtx};
    auto remapFn = [this](const std::string& ownerCatalogName, common::table_id_t tableID,
                       common::offset_t localOffset) {
        return remapCommittedNodeOffset(ownerCatalogName, tableID, localOffset);
    };
    for (auto& [key, delta] : constraintDeltas) {
        auto committedIndex = key.storageManager->getConstraintIndexShared(key.constraintOID);
        if (committedIndex == nullptr) {
            continue;
        }
        delta.applyTo(*committedIndex, remapFn);
    }
    constraintDeltas.clear();
}

void LocalStorage::rollbackConstraintChanges() {
    std::lock_guard lck{constraintMtx};
    constraintDeltas.clear();
}

void LocalStorage::commit() {
    committedNodeStartOffsets.clear();
    auto transaction = transaction::Transaction::Get(clientContext);
    // Catalog read, table resolution, validation, and commit for graph-owned tables must run
    // under one hold of the graph registry's shared lock so a concurrent DROP GRAPH cannot
    // destroy the owner catalog (or recreate a different graph under the same name) mid-commit.
    const auto runWithOwnerCatalog = [&](const LocalTableKey& key,
                                         const std::function<void(catalog::Catalog*)>& action) {
        if (key.ownerCatalogName.empty()) {
            action(getMainCatalog(clientContext));
            return;
        }
        auto* dbManager = main::DatabaseManager::Get(clientContext);
        if (const auto it = tableOwnerCatalogs.find(key); it != tableOwnerCatalogs.end()) {
            if (dbManager == nullptr ||
                !dbManager->withGraphCatalogIfAlive(it->second, [&]() { action(it->second); })) {
                throw common::BinderException{
                    std::format("No graph named {}.", key.ownerCatalogName)};
            }
            return;
        }
        dbManager->withGraphCatalog(key.ownerCatalogName, action);
    };
    // Re-check staged primary keys against the latest committed state before mutating committed
    // table storage, so a concurrent writer that committed the same key after this transaction's
    // snapshot causes a clean commit-time abort with zero partial state applied.
    if (transaction != nullptr && !transaction->isRecovery()) {
        auto copyRangesByTable = transaction->getUncommittedNodeCopyRanges();
        for (auto& [key, localTable] : tables) {
            if (localTable->getTableType() == TableType::NODE &&
                localTable->getNumTotalRows() > 0) {
                runWithOwnerCatalog(key, [&](catalog::Catalog* ownerCatalog) {
                    if (!ownerCatalog->containsTable(transaction, key.tableID)) {
                        if (!key.ownerCatalogName.empty()) {
                            throw common::BinderException{
                                std::format("No graph named {}.", key.ownerCatalogName)};
                        }
                        return;
                    }
                    const auto* nodeTable = storage::PartitionStorageRegistry::resolveNodeTableByID(
                        &clientContext, key.tableID, ownerCatalog);
                    if (nodeTable == nullptr) {
                        return;
                    }
                    std::vector<transaction::UncommittedNodeCopyRange> copyRanges;
                    if (auto it = copyRangesByTable.find(nodeTable);
                        it != copyRangesByTable.end()) {
                        copyRanges = std::move(it->second.ranges);
                        copyRangesByTable.erase(it);
                    }
                    nodeTable->validatePrimaryKeysBeforeCommit(*transaction,
                        &localTable->cast<LocalNodeTable>(), std::move(copyRanges));
                });
            }
        }
        for (auto& [nodeTable, copyEntry] : copyRangesByTable) {
            if (copyEntry.ranges.empty()) {
                continue;
            }
            const auto validateCopy = [&]() {
                nodeTable->validatePrimaryKeysBeforeCommit(*transaction,
                    nullptr /* localNodeTable */, std::move(copyEntry.ranges));
            };
            if (copyEntry.ownerCatalog == nullptr) {
                validateCopy();
            } else if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
                dbManager->withGraphCatalogIfAlive(copyEntry.ownerCatalog, validateCopy);
            }
        }
    }
    // Re-check all staged UNIQUE constraint insertions against the latest committed ART indexes
    // under the commit publication lock before mutating committed table storage. A concurrent
    // writer conflict aborts cleanly with zero partial state applied.
    validateConstraintDeltasBeforeCommit();
    const auto commitNodeKey = [&](const LocalTableKey& key) {
        auto* localTable = tables.at(key).get();
        if (localTable->getNumTotalRows() == 0) {
            return;
        }
        runWithOwnerCatalog(key, [&](catalog::Catalog* ownerCatalog) {
            const auto tableEntry = ownerCatalog->getTableCatalogEntry(transaction, key.tableID);
            const auto table = storage::PartitionStorageRegistry::resolveNodeTableByID(
                &clientContext, key.tableID, ownerCatalog);
            table->commit(&clientContext, tableEntry, localTable);
        });
    };
    // Pass 1: Commit node tables carrying direct-maintenance indexes (e.g. FTSIndex) first.
    // Their commit-time index maintenance writes into internal node/rel tables in this
    // LocalStorage, so committing them first guarantees internal tables are committed once in
    // Pass 2 with all final rows and a single startNodeOffset.
    std::vector<LocalTableKey> directIndexNodeKeys;
    std::unordered_set<LocalTableKey, LocalTableKeyHash> committedNodeKeys;
    for (auto& [key, localTable] : tables) {
        if (localTable->getTableType() == TableType::NODE && localTable->getNumTotalRows() > 0) {
            bool hasDirectIndex = false;
            runWithOwnerCatalog(key, [&](catalog::Catalog* ownerCatalog) {
                const auto* nodeTable = storage::PartitionStorageRegistry::resolveNodeTableByID(
                    &clientContext, key.tableID, ownerCatalog);
                hasDirectIndex =
                    nodeTable != nullptr && nodeTable->hasLoadedDirectInsertIndex(transaction);
            });
            if (hasDirectIndex) {
                directIndexNodeKeys.push_back(key);
            }
        }
    }
    for (const auto& key : directIndexNodeKeys) {
        commitNodeKey(key);
        committedNodeKeys.insert(key);
    }
    // Pass 2: Commit all remaining node tables (including internal tables populated in Pass 1).
    std::vector<LocalTableKey> remainingNodeKeys;
    for (auto& [key, localTable] : tables) {
        if (localTable->getTableType() == TableType::NODE && !committedNodeKeys.contains(key) &&
            localTable->getNumTotalRows() > 0) {
            remainingNodeKeys.push_back(key);
        }
    }
    for (const auto& key : remainingNodeKeys) {
        commitNodeKey(key);
    }
    // Pass 3: Commit all rel tables (including internal rel tables populated in Pass 1).
    std::vector<LocalTableKey> relKeys;
    for (auto& [key, localTable] : tables) {
        if (localTable->getTableType() == TableType::REL) {
            relKeys.push_back(key);
        }
    }
    for (const auto& key : relKeys) {
        auto* localTable = tables.at(key).get();
        runWithOwnerCatalog(key, [&](catalog::Catalog* ownerCatalog) {
            const auto table =
                PartitionStorageRegistry::resolveOwnerStorageManager(&clientContext, ownerCatalog)
                    ->getTable(key.tableID);
            const auto tableEntry = ownerCatalog->getTableCatalogEntry(transaction,
                table->cast<RelTable>().getRelGroupID());
            table->commit(&clientContext, tableEntry, localTable);
        });
    }
    for (auto& optimisticAllocator : optimisticAllocators) {
        optimisticAllocator->commit();
    }
    applyConstraintDeltasOnCommit();
}

void LocalStorage::rollback() {
    committedNodeStartOffsets.clear();
    rollbackConstraintChanges();
    auto mm = MemoryManager::Get(clientContext);
    for (auto& [_, localTable] : tables) {
        localTable->clear(*mm);
    }
    for (auto& optimisticAllocator : optimisticAllocators) {
        optimisticAllocator->rollback();
    }
    auto& pageManager = *PageManager::Get(clientContext);
    pageManager.mergeFreePages(pageManager.getDataFH());
    pageManager.clearEvictedBMEntriesIfNeeded(mm->getBufferManager());
}

} // namespace storage
} // namespace lbug
