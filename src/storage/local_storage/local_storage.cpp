#include "storage/local_storage/local_storage.h"

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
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

LocalConstraintDelta::LocalConstraintDelta() = default;
LocalConstraintDelta::~LocalConstraintDelta() = default;
LocalConstraintDelta::LocalConstraintDelta(LocalConstraintDelta&&) noexcept = default;
LocalConstraintDelta& LocalConstraintDelta::operator=(LocalConstraintDelta&&) noexcept = default;

static std::string keyBytesToString(const std::vector<uint8_t>& key) {
    return std::string(reinterpret_cast<const char*>(key.data()), key.size());
}

static std::vector<uint8_t> stringToKeyBytes(const std::string& key) {
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(key.data()),
        reinterpret_cast<const uint8_t*>(key.data()) + key.size());
}

ArtPrimaryKeyIndex* LocalStorage::getEffectiveConstraintIndex(StorageManager* sm,
    common::oid_t constraintOID) const {
    {
        std::lock_guard lck{constraintMtx};
        const LocalConstraintKey mapKey{sm, constraintOID};
        if (pendingDroppedConstraints.contains(mapKey)) {
            return nullptr;
        }
        if (const auto it = pendingConstraintIndexes.find(mapKey);
            it != pendingConstraintIndexes.end()) {
            return it->second.get();
        }
    }
    return sm != nullptr ? sm->getConstraintIndex(constraintOID) : nullptr;
}

bool LocalStorage::constraintKeyExistsInDelta(StorageManager* sm, common::oid_t constraintOID,
    const std::vector<uint8_t>& key, bool& deletedInTxn) const {
    deletedInTxn = false;
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    const auto it = constraintDeltas.find(mapKey);
    if (it == constraintDeltas.end()) {
        return false;
    }
    const auto& delta = it->second;
    const auto keyStr = keyBytesToString(key);
    if (delta.insertedKeys.contains(keyStr)) {
        return true;
    }
    if (delta.bulkInsertedKeys && delta.bulkInsertedKeys->containsKey(key)) {
        return true;
    }
    deletedInTxn = delta.deletedCommittedKeys.contains(keyStr);
    return false;
}

bool LocalStorage::checkAndRecordConstraintKey(StorageManager* sm, common::oid_t constraintOID,
    const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key, bool isBulk) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    auto& delta = constraintDeltas[mapKey];
    if (delta.constraintName.empty()) {
        delta.constraintName = constraintName;
    }
    const auto keyStr = keyBytesToString(key);
    if (delta.insertedKeys.contains(keyStr)) {
        return false;
    }
    if (delta.bulkInsertedKeys && delta.bulkInsertedKeys->containsKey(key)) {
        return false;
    }
    if (!delta.deletedCommittedKeys.contains(keyStr) && committedIndex != nullptr) {
        // Capture the committed index's version BEFORE containsKey so any concurrent commit that
        // overlaps this lookup advances the version and triggers a full commit-time recheck.
        const auto observedVersion = committedIndex->getCommitVersion();
        if (committedIndex->containsKey(key)) {
            return false;
        }
        if (delta.insertedKeys.empty() && !delta.bulkInsertedKeys &&
            !delta.hasBaseCommittedVersion) {
            delta.baseCommittedVersion = observedVersion;
            delta.hasBaseCommittedVersion = true;
        } else if (delta.hasBaseCommittedVersion && delta.baseCommittedVersion != observedVersion) {
            delta.hasBaseCommittedVersion = false;
        }
    }
    if (isBulk) {
        if (!delta.bulkInsertedKeys) {
            delta.bulkInsertedKeys =
                ArtPrimaryKeyIndex::createUniqueConstraintIndex(constraintName, INVALID_TABLE_ID);
        }
        return delta.bulkInsertedKeys->insertUniqueKey(key);
    }
    delta.insertedKeys.insert(keyStr);
    return true;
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
    if (delta.constraintName.empty()) {
        delta.constraintName = constraintName;
    }
    // Separate check+record paths always re-verify insertedKeys at commit under the commit lock.
    delta.hasBaseCommittedVersion = false;
    auto keyStr = keyBytesToString(key);
    if (!endpointPatches.empty()) {
        delta.uncommittedEndpointPatches[keyStr] = std::move(endpointPatches);
    }
    delta.insertedKeys.insert(std::move(keyStr));
}

void LocalStorage::recordConstraintDelete(StorageManager* sm, common::oid_t constraintOID,
    const std::string& constraintName, const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    auto& delta = constraintDeltas[mapKey];
    if (delta.constraintName.empty()) {
        delta.constraintName = constraintName;
    }
    auto keyStr = keyBytesToString(key);
    if (delta.insertedKeys.erase(keyStr) > 0) {
        delta.uncommittedEndpointPatches.erase(keyStr);
        return;
    }
    if (delta.bulkInsertedKeys && delta.bulkInsertedKeys->eraseUniqueKey(key)) {
        return;
    }
    // Only record a committed-key delete when the key actually exists in the committed index;
    // never turn an unknown/unrecorded key into a delete of another row's committed key.
    if (committedIndex != nullptr && committedIndex->containsKey(key)) {
        delta.deletedCommittedKeys.insert(std::move(keyStr));
    }
}

void LocalStorage::stageCreatedConstraintIndex(StorageManager* sm, common::oid_t constraintOID,
    std::unique_ptr<ArtPrimaryKeyIndex> index) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    pendingDroppedConstraints.erase(mapKey);
    pendingConstraintIndexes[mapKey] = std::move(index);
}

void LocalStorage::stageDroppedConstraintIndex(StorageManager* sm, common::oid_t constraintOID) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    constraintDeltas.erase(mapKey);
    const bool hadStaged = pendingConstraintIndexes.erase(mapKey) > 0;
    if (!hadStaged || (sm != nullptr && sm->getConstraintIndex(constraintOID) != nullptr)) {
        pendingDroppedConstraints.insert(mapKey);
    }
}

void LocalStorage::stageReplacedConstraintIndex(StorageManager* sm, common::oid_t constraintOID,
    std::unique_ptr<ArtPrimaryKeyIndex> newIndex) {
    std::lock_guard lck{constraintMtx};
    const LocalConstraintKey mapKey{sm, constraintOID};
    constraintDeltas.erase(mapKey);
    pendingDroppedConstraints.erase(mapKey);
    pendingConstraintIndexes[mapKey] = std::move(newIndex);
}

void LocalStorage::validateConstraintDeltasBeforeCommit() const {
    auto* transaction = transaction::Transaction::Get(clientContext);
    if (transaction != nullptr && transaction->isRecovery()) {
        return;
    }
    std::lock_guard lck{constraintMtx};
    for (const auto& [key, delta] : constraintDeltas) {
        if (pendingDroppedConstraints.contains(key)) {
            continue;
        }
        ArtPrimaryKeyIndex* targetIndex = nullptr;
        if (const auto it = pendingConstraintIndexes.find(key);
            it != pendingConstraintIndexes.end()) {
            targetIndex = it->second.get();
        } else {
            targetIndex = key.storageManager->getConstraintIndex(key.constraintOID);
        }
        if (targetIndex == nullptr) {
            throw common::CatalogException(
                std::format("Write-write conflict on constraint {}: it was dropped by another "
                            "transaction.",
                    delta.constraintName));
        }
        // Materialize touched disk-backed indexes during validation (before table data is
        // published) so applyConstraintDeltasOnCommit performs pure in-memory mutations with no
        // disk I/O.
        targetIndex->ensureMaterialized();
        if (delta.hasBaseCommittedVersion &&
            targetIndex->getCommitVersion() == delta.baseCommittedVersion) {
            continue;
        }
        for (const auto& kStr : delta.insertedKeys) {
            if (delta.deletedCommittedKeys.contains(kStr)) {
                continue;
            }
            if (targetIndex->containsKey(stringToKeyBytes(kStr))) {
                throw common::RuntimeException(std::format(
                    "Unique constraint {} violated: duplicate key.", delta.constraintName));
            }
        }
        if (delta.bulkInsertedKeys && !targetIndex->isEmpty()) {
            delta.bulkInsertedKeys->forEachKey([&](const std::vector<uint8_t>& kBytes) {
                if (delta.deletedCommittedKeys.contains(keyBytesToString(kBytes))) {
                    return;
                }
                if (targetIndex->containsKey(kBytes)) {
                    throw common::RuntimeException(std::format(
                        "Unique constraint {} violated: duplicate key.", delta.constraintName));
                }
            });
        }
    }
}

void LocalStorage::applyConstraintDeltasOnCommit() {
    std::lock_guard lck{constraintMtx};
    for (const auto& key : pendingDroppedConstraints) {
        key.storageManager->removeConstraintIndex(key.constraintOID);
    }
    for (auto& [key, index] : pendingConstraintIndexes) {
        if (index != nullptr) {
            key.storageManager->addConstraintIndex(key.constraintOID, std::move(index));
        }
    }
    for (auto& [key, delta] : constraintDeltas) {
        if (pendingDroppedConstraints.contains(key)) {
            continue;
        }
        auto* committedIndex = key.storageManager->getConstraintIndex(key.constraintOID);
        if (committedIndex == nullptr) {
            continue;
        }
        bool mutated = false;
        for (const auto& kStr : delta.deletedCommittedKeys) {
            committedIndex->eraseUniqueKey(stringToKeyBytes(kStr));
            mutated = true;
        }
        for (const auto& kStr : delta.insertedKeys) {
            auto keyBytes = stringToKeyBytes(kStr);
            if (const auto patchIt = delta.uncommittedEndpointPatches.find(kStr);
                patchIt != delta.uncommittedEndpointPatches.end()) {
                for (const auto& patch : patchIt->second) {
                    DASSERT(patch.offsetBytePos + sizeof(offset_t) <= keyBytes.size());
                    offset_t localOffset = 0;
                    for (size_t b = 0; b < sizeof(offset_t); ++b) {
                        localOffset = (localOffset << 8) | keyBytes[patch.offsetBytePos + b];
                    }
                    const auto committedOffset = remapCommittedNodeOffset(patch.ownerCatalogName,
                        patch.nodeTableID, localOffset);
                    for (size_t b = 0; b < sizeof(offset_t); ++b) {
                        keyBytes[patch.offsetBytePos + b] = static_cast<uint8_t>(
                            committedOffset >> ((sizeof(offset_t) - 1 - b) * 8));
                    }
                }
            }
            committedIndex->insertUniqueKey(keyBytes);
            mutated = true;
        }
        if (delta.bulkInsertedKeys) {
            if (committedIndex->isEmpty()) {
                committedIndex->stealTreeFrom(*delta.bulkInsertedKeys);
            } else {
                delta.bulkInsertedKeys->forEachKey([&](const std::vector<uint8_t>& kBytes) {
                    committedIndex->insertUniqueKey(kBytes);
                });
            }
            mutated = true;
        }
        if (mutated) {
            committedIndex->bumpCommitVersion();
        }
    }
    constraintDeltas.clear();
    pendingConstraintIndexes.clear();
    pendingDroppedConstraints.clear();
}

void LocalStorage::rollbackConstraintChanges() {
    std::lock_guard lck{constraintMtx};
    constraintDeltas.clear();
    pendingConstraintIndexes.clear();
    pendingDroppedConstraints.clear();
}

void LocalStorage::commit() {
    committedNodeStartOffsets.clear();
    // Re-check all staged UNIQUE constraint insertions against the latest committed ART indexes
    // under the commit publication lock before mutating committed table storage. A concurrent
    // writer conflict aborts cleanly with zero partial state applied.
    validateConstraintDeltasBeforeCommit();
    auto transaction = transaction::Transaction::Get(clientContext);
    const auto commitNodeKey = [&](const LocalTableKey& key) {
        auto* localTable = tables.at(key).get();
        if (localTable->getNumTotalRows() == 0) {
            return;
        }
        // Catalog read, table resolution, and the commit below must run under one
        // hold of the graph registry's shared lock: a concurrent DROP GRAPH must not
        // destroy the owner catalog while staged graph data is being committed.
        const auto commitInto = [&](catalog::Catalog* ownerCatalog) {
            const auto tableEntry = ownerCatalog->getTableCatalogEntry(transaction, key.tableID);
            const auto table = storage::PartitionStorageRegistry::resolveNodeTableByID(
                &clientContext, key.tableID, ownerCatalog);
            table->commit(&clientContext, tableEntry, localTable);
        };
        if (key.ownerCatalogName.empty()) {
            commitInto(getMainCatalog(clientContext));
        } else {
            main::DatabaseManager::Get(clientContext)
                ->withGraphCatalog(key.ownerCatalogName, commitInto);
        }
    };
    // Pass 1: Commit node tables carrying direct-maintenance indexes (e.g. FTSIndex) first.
    // Their commit-time index maintenance writes into internal node/rel tables in this
    // LocalStorage, so committing them first guarantees internal tables are committed once in
    // Pass 2 with all final rows and a single startNodeOffset.
    std::vector<LocalTableKey> directIndexNodeKeys;
    std::unordered_set<LocalTableKey, LocalTableKeyHash> committedNodeKeys;
    for (auto& [key, localTable] : tables) {
        if (localTable->getTableType() == TableType::NODE && localTable->getNumTotalRows() > 0 &&
            dynamic_cast_checked<const NodeTable&>(localTable->getTable())
                .hasLoadedDirectInsertIndex()) {
            directIndexNodeKeys.push_back(key);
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
        const auto commitInto = [&](catalog::Catalog* ownerCatalog) {
            const auto table =
                PartitionStorageRegistry::resolveOwnerStorageManager(&clientContext, ownerCatalog)
                    ->getTable(key.tableID);
            const auto tableEntry = ownerCatalog->getTableCatalogEntry(transaction,
                table->cast<RelTable>().getRelGroupID());
            table->commit(&clientContext, tableEntry, localTable);
        };
        if (key.ownerCatalogName.empty()) {
            commitInto(getMainCatalog(clientContext));
        } else {
            main::DatabaseManager::Get(clientContext)
                ->withGraphCatalog(key.ownerCatalogName, commitInto);
        }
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
