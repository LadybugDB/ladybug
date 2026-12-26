#include "storage/storage_manager.h"

#include <algorithm>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/arrow/arrow.h"
#include "common/constants.h"
#include "common/enums/storage_format.h"
#include "common/file_system/virtual_file_system.h"
#include "common/partition_routing_hook.h"
#include "common/random_engine.h"
#include "common/serializer/in_mem_file_writer.h"
#include "common/string_utils.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/checkpointer.h"
#include "storage/index/art_index.h"
#include "storage/page_manager.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_utils.h"
#include "storage/storage_version_info.h"
#include "storage/table/arrow_node_table.h"
#include "storage/table/arrow_rel_table.h"
#include "storage/table/arrow_table_support.h"
#include "storage/table/external_table_hooks.h"
#include "storage/table/foreign_rel_table.h"
#include "storage/table/ice_disk_node_table.h"
#include "storage/table/ice_disk_rel_table.h"
#include "storage/table/node_table.h"
#include "storage/table/page_reclaim_deferral.h"
#include "storage/table/rel_table.h"
#include "storage/unique_constraint_checker.h"
#include "storage/wal/wal_replayer.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

namespace {
Table* resolvePartitionTable(main::ClientContext* context, table_id_t tableID) {
    auto* sm = PartitionStorageRegistry::Get(context)->tryGet(tableID);
    if (sm == nullptr || !sm->containsTable(tableID)) {
        throw RuntimeException(std::format(
            "Checkpoint failed: partition table with id {} not found.", std::to_string(tableID)));
    }
    return sm->getTable(tableID);
}

bool isDropped(const Table& table, const Catalog& catalog) {
    switch (table.getTableType()) {
    case TableType::NODE:
        return !catalog.containsTable(&DUMMY_CHECKPOINT_TRANSACTION, table.getTableID(), true);
    case TableType::REL: {
        const auto& relTable = table.cast<RelTable>();
        const auto relGroupID = relTable.getRelGroupID();
        if (!catalog.containsTable(&DUMMY_CHECKPOINT_TRANSACTION, relGroupID, true)) {
            return true;
        }
        const auto relGroupEntry =
            catalog.getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, relGroupID);
        // A pair dropped and added back is a new table with another oid.
        const auto* info = relGroupEntry->cast<RelGroupCatalogEntry>().getRelEntryInfo(
            relTable.getFromNodeTableID(), relTable.getToNodeTableID());
        return info == nullptr || info->oid != relTable.getTableID();
    }
    case TableType::UNKNOWN:
    case TableType::FOREIGN:
        return false;
    }
    UNREACHABLE_CODE;
}
} // namespace

// A partitioned parent is a logical table: it owns no physical storage, its partition subgraphs
// do. Storage iteration (checkpoint / serialize / rollback) must skip the parents and touch the
// partitions, which are ordinary node-table entries in the same catalog set.
static void erasePartitionedParents(std::vector<NodeTableCatalogEntry*>& entries) {
    std::erase_if(entries, [](const auto* e) { return e->isPartitioned(); });
}

StorageManager::StorageManager(const std::string& databasePath, bool readOnly, bool enableChecksums,
    MemoryManager& memoryManager, bool enableCompression, bool enableDefaultHashIndex,
    VirtualFileSystem* vfs, bool enableInMemoryHashIndex)
    : databasePath{databasePath}, readOnly{readOnly}, dataFH{nullptr}, memoryManager{memoryManager},
      enableCompression{enableCompression}, enableDefaultHashIndex{enableDefaultHashIndex},
      vfs_{vfs}, enableInMemoryHashIndex{enableInMemoryHashIndex} {
    wal = std::make_unique<WAL>(databasePath, readOnly, enableChecksums, vfs, this);
    shadowFile =
        std::make_unique<ShadowFile>(*memoryManager.getBufferManager(), vfs, this->databasePath);
    inMemory = main::DBConfig::isDBPathInMemory(databasePath);
    if (auto* bm = memoryManager.getBufferManager(); bm != nullptr) {
        bmEvictCallbackID = bm->registerEvictCallback([this]() { return evictInMemPKIndexes(); });
    }
    // Checkpoint intent/apply lock files (*.checkpoint.intent.lock and
    // *.checkpoint.apply.lock) are NOT created here.  All access, including subgraph
    // access, goes through the main database path returned by
    // clientContext.getDatabasePath().  The Checkpointer creates these files on demand
    // (with CREATE_IF_NOT_EXISTS) when a checkpoint starts via acquireCheckpointLocks().
    registerIndexType(PrimaryKeyIndex::getIndexType());
    registerIndexType(ArtPrimaryKeyIndex::getIndexType());
    registerIndexType(ArtPrimaryKeyIndex::getUniqueIndexType());
}

StorageManager::~StorageManager() {
    if (bmEvictCallbackID != 0) {
        if (auto* bm = memoryManager.getBufferManager(); bm != nullptr) {
            bm->unregisterEvictCallback(bmEvictCallbackID);
        }
    }
    ColumnarTableHookRegistry::unbindStorageManagerTables(this);
}

void StorageManager::setInMemoryHashIndexEnabled(bool enabled) {
    enableInMemoryHashIndex.store(enabled, std::memory_order_release);
    if (!enabled) {
        std::shared_lock lck{mtx};
        for (auto& [_, table] : tables) {
            if (table && table->getTableType() == TableType::NODE) {
                table->ptrCast<NodeTable>()->invalidateInMemPKIndex();
            }
        }
    }
}

bool StorageManager::evictInMemPKIndexes() {
    std::shared_lock lck{mtx, std::try_to_lock};
    if (!lck.owns_lock()) {
        return false;
    }
    bool evictedAny = false;
    for (auto& [_, table] : tables) {
        if (table && table->getTableType() == TableType::NODE) {
            if (table->ptrCast<NodeTable>()->tryEvictInMemPKIndex()) {
                evictedAny = true;
            }
        }
    }
    return evictedAny;
}

void StorageManager::initDataFileHandle(VirtualFileSystem* vfs, main::ClientContext* context) {
    if (dataFH != nullptr && dataFH->getFileInfo() != nullptr) {
        return;
    }
    if (inMemory) {
        dataFH = memoryManager.getBufferManager()->getFileHandle(databasePath,
            FileHandle::O_PERSISTENT_FILE_IN_MEM, vfs, context);
    } else {
        auto flag = readOnly ? FileHandle::O_PERSISTENT_FILE_READ_ONLY :
                               FileHandle::O_PERSISTENT_FILE_CREATE_NOT_EXISTS;
        if (!readOnly) {
            flag |= FileHandle::O_LOCKED_PERSISTENT_FILE;
        }
        dataFH = memoryManager.getBufferManager()->getFileHandle(databasePath, flag, vfs, context);
        if (dataFH->getNumPages() == 0) {
            if (!readOnly) {
                // Reserve the first page for the database header.
                dataFH->getPageManager()->allocatePage();
                // Write a dummy database header page.
                const auto* initialHeader = getOrInitDatabaseHeader(*context);
                auto headerWriter =
                    std::make_shared<InMemFileWriter>(*MemoryManager::Get(*context));
                Serializer headerSerializer(headerWriter);
                initialHeader->serialize(headerSerializer);
                dataFH->getFileInfo()->writeFile(headerWriter->getPage(0).data(), LBUG_PAGE_SIZE,
                    StorageConstants::DB_HEADER_PAGE_IDX);
                dataFH->getFileInfo()->syncFile();
                vfs->syncParentDirectory(databasePath);
            }
        }
    }
}

void StorageManager::closeFileHandle() {
    if (dataFH != nullptr) {
        dataFH->resetFileInfo();
    }
}

Table* StorageManager::getTable(table_id_t tableID) {
    std::shared_lock lck{mtx};
    DASSERT(tables.contains(tableID));
    return tables.at(tableID).get();
}

bool StorageManager::containsTable(table_id_t tableID) const {
    std::shared_lock lck{mtx};
    return tables.contains(tableID);
}

NodeTable* StorageManager::tryGetNativeNodeTable(const main::ClientContext& context,
    const catalog::TableCatalogEntry& entry) {
    if (entry.getType() != catalog::CatalogEntryType::NODE_TABLE_ENTRY) {
        return nullptr;
    }
    const auto tableID = entry.getTableID();
    auto transaction = transaction::Transaction::Get(context);
    auto catalog = catalog::Catalog::Get(context);
    if (!catalog->containsTable(transaction, tableID) ||
        catalog->getTableCatalogEntry(transaction, tableID) != &entry) {
        return nullptr;
    }
    auto& nodeEntry = entry.constCast<catalog::NodeTableCatalogEntry>();
    if (nodeEntry.isPartitioned() || nodeEntry.isPartitionChild() ||
        nodeEntry.getScanFunction().has_value() || nodeEntry.getReferencedEntry() != nullptr ||
        !nodeEntry.getForeignDatabaseName().empty() || !nodeEntry.getStorage().empty() ||
        nodeEntry.getStorageFormat() != StorageFormat::NONE) {
        return nullptr;
    }
    auto storageManager = Get(context);
    if (!storageManager->containsTable(tableID)) {
        return nullptr;
    }
    return dynamic_cast<NodeTable*>(storageManager->getTable(tableID));
}

std::optional<PlannerTableStats> StorageManager::getCachedPlannerTableStats(
    table_id_t tableID) const {
    std::shared_lock lck{plannerStatsMtx};
    if (!plannerStatsCache.contains(tableID)) {
        return {};
    }
    return plannerStatsCache.at(tableID).copy();
}

void StorageManager::setCachedPlannerTableStats(PlannerTableStats stats) {
    std::unique_lock lck{plannerStatsMtx};
    plannerStatsCache.insert_or_assign(stats.tableID, std::move(stats));
}

void StorageManager::clearCachedPlannerTableStats(std::optional<table_id_t> tableID) {
    std::unique_lock lck{plannerStatsMtx};
    if (tableID.has_value()) {
        plannerStatsCache.erase(tableID.value());
    } else {
        plannerStatsCache.clear();
    }
}

void StorageManager::setDatabasePath(const std::string& newPath) {
    databasePath = newPath;
    if (shadowFile != nullptr) {
        shadowFile->setDatabasePath(newPath);
    }
}

void StorageManager::recover(main::ClientContext& clientContext, bool throwOnWalReplayFailure,
    bool enableChecksums) {
    const auto walReplayer = std::make_unique<WALReplayer>(clientContext);
    walReplayer->replay(throwOnWalReplayFailure, enableChecksums);
    // Rebuild any missing UNIQUE constraint ART indexes once at open (after WAL replay and
    // before user transactions start) from committed storage only, e.g. for v52/v53 databases.
    UniqueConstraintChecker::buildMissingConstraintIndexesOnOpen(clientContext);
}

namespace {

// True if the entry is a partition subgraph whose storage is routed elsewhere by
// an installed PartitionRoutingHooks. Such partitions keep full catalog metadata
// but own no local table/WAL/checkpoint state.
bool isRemotelyRoutedPartition(const catalog::TableCatalogEntry* entry) {
    if (entry->getType() != CatalogEntryType::NODE_TABLE_ENTRY) {
        return false;
    }
    auto* nodeEntry = entry->constPtrCast<catalog::NodeTableCatalogEntry>();
    if (!nodeEntry->isPartitionChild()) {
        return false;
    }
    const auto* hooks = common::getPartitionRoutingHooks();
    if (hooks == nullptr || hooks->locate == nullptr) {
        return false;
    }
    common::PartitionHandle handle = nullptr;
    return hooks->locate(hooks->context,
        common::PartitionRef{nodeEntry->getParentTableID(), nodeEntry->getPartitionIndex()},
        &handle);
}

} // namespace

void StorageManager::createNodeTable(NodeTableCatalogEntry* entry, main::ClientContext* context) {
    // A partition subgraph claimed by the routing wrapper owns no local storage:
    // no table object, no WAL records, no checkpoint work.
    if (isRemotelyRoutedPartition(entry)) {
        return;
    }

    if (entry->getStorageFormat() != StorageFormat::NONE) {
        if (entry->getStorageFormat() == StorageFormat::ICEBUG_DISK) {
            // Create icebug-disk-backed node table
            tables[entry->getTableID()] =
                std::make_unique<IceDiskNodeTable>(this, entry, &memoryManager, context);
        } else if (auto hooks = ColumnarTableHookRegistry::getFormatHooks(entry->getStorageFormat(),
                       entry->getStorageFormatName())) {
            // Create extension-backed columnar node table. The extension must be
            // loaded before the table is created.
            if (!hooks->createNodeTable) {
                throw common::RuntimeException(
                    "Loaded extension does not provide node table storage for format: " +
                    StorageFormatUtils::displayName(entry->getStorageFormat(),
                        entry->getStorageFormatName()));
            }
            tables[entry->getTableID()] =
                hooks->createNodeTable(this, entry, &memoryManager, context);
            ColumnarTableHookRegistry::bindTableHooks(this, entry->getTableID(), hooks);
        } else {
            throw common::RuntimeException(
                "Unsupported storage format option for node table: " +
                StorageFormatUtils::displayName(entry->getStorageFormat(),
                    entry->getStorageFormatName()) +
                ". If this format is provided by a Ladybug extension, load the extension "
                "and try again.");
        }
    } else if (!entry->getStorage().empty()) {
        // Check if storage is Arrow backed
        if (entry->getStorage().substr(0, 8) == "arrow://") {
            // Extract Arrow ID from storage string
            std::string arrowId = entry->getStorage().substr(8);

            // Retrieve Arrow data from registry. The returned shared_ptr pins
            // the entry's lifetime past the registry lock, so a concurrent
            // DROP TABLE / unregister cannot free the buffers while we build
            // the table's shallow views below (issue #933).
            auto arrowData = ArrowTableSupport::getArrowData(arrowId);
            if (!arrowData) {
                throw common::RuntimeException("Failed to retrieve Arrow data for ID: " + arrowId);
            }

            // Create Arrow-backed node table (it keeps its own pin plus
            // shallow non-owning views into the pinned data).
            tables[entry->getTableID()] = std::make_unique<ArrowNodeTable>(this, entry,
                &memoryManager, std::move(arrowData), arrowId);
        } else {
            throw common::RuntimeException(
                "Unsupported storage option for node table: " + entry->getStorage());
        }
    } else {
        // Create regular node table
        tables[entry->getTableID()] = std::make_unique<NodeTable>(this, entry, &memoryManager);
    }
}

// TODO(Guodong): This API is added since storageManager doesn't provide an API to add a single
// rel table. We may have to refactor the existing StorageManager::createTable(TableCatalogEntry*
// entry).
void StorageManager::addRelTable(RelGroupCatalogEntry* entry, const RelTableCatalogInfo& info,
    main::ClientContext* context) {
    if (entry->getScanFunction().has_value()) {
        // Create foreign-backed rel table
        tables[info.oid] = std::make_unique<ForeignRelTable>(entry, info.nodePair.srcTableID,
            info.nodePair.dstTableID, this, &memoryManager, *entry->getScanFunction(),
            std::move(entry->getScanBindData().value()));
    } else if (entry->getStorageFormat() != StorageFormat::NONE) {
        if (entry->getStorageFormat() == StorageFormat::ICEBUG_DISK) {
            // Create icebug-disk-backed rel table
            tables[info.oid] = std::make_unique<IceDiskRelTable>(entry, info.nodePair.srcTableID,
                info.nodePair.dstTableID, this, &memoryManager, context);
        } else if (auto hooks = ColumnarTableHookRegistry::getFormatHooks(entry->getStorageFormat(),
                       entry->getStorageFormatName())) {
            // Create extension-backed columnar rel table. The extension must be
            // loaded before the table is created.
            if (!hooks->createRelTable) {
                throw common::RuntimeException(
                    "Loaded extension does not provide rel table storage for format: " +
                    StorageFormatUtils::displayName(entry->getStorageFormat(),
                        entry->getStorageFormatName()));
            }
            tables[info.oid] = hooks->createRelTable(entry, info.nodePair.srcTableID,
                info.nodePair.dstTableID, this, &memoryManager, context);
            ColumnarTableHookRegistry::bindTableHooks(this, info.oid, hooks);
        } else {
            throw common::RuntimeException(
                "Unsupported storage format option for rel table: " +
                StorageFormatUtils::displayName(entry->getStorageFormat(),
                    entry->getStorageFormatName()) +
                ". If this format is provided by a Ladybug extension, load the extension "
                "and try again.");
        }
    } else if (!entry->getStorage().empty()) {
        if (entry->getStorage().substr(0, 8) == "arrow://") {
            std::string arrowId = entry->getStorage().substr(8);
            auto relData = ArrowTableSupport::getArrowRelData(arrowId);
            if (!relData) {
                throw common::RuntimeException("Failed to retrieve Arrow data for ID: " + arrowId);
            }
            if (!tables.contains(info.nodePair.srcTableID) ||
                !tables.contains(info.nodePair.dstTableID)) {
                throw common::RuntimeException(
                    "Source or destination node table is not initialized for Arrow rel table");
            }
            auto* fromNodeTable = tables.at(info.nodePair.srcTableID)->ptrCast<NodeTable>();
            auto* toNodeTable = tables.at(info.nodePair.dstTableID)->ptrCast<NodeTable>();
            if (!fromNodeTable || !toNodeTable) {
                throw common::RuntimeException(
                    "Arrow rel table currently supports only regular node tables");
            }
            tables[info.oid] = std::make_unique<ArrowRelTable>(entry, info.nodePair.srcTableID,
                info.nodePair.dstTableID, this, &memoryManager, fromNodeTable, toNodeTable,
                std::move(relData), arrowId);
        } else {
            throw common::RuntimeException(
                "Unsupported storage option for rel table: " + entry->getStorage());
        }
    } else {
        // Create regular rel table
        tables[info.oid] = std::make_unique<RelTable>(entry, info.nodePair.srcTableID,
            info.nodePair.dstTableID, this, &memoryManager);
    }
}

void StorageManager::createRelTableGroup(RelGroupCatalogEntry* entry,
    main::ClientContext* context) {
    for (auto& info : entry->getRelEntryInfos()) {
        addRelTable(entry, info, context);
    }
}

void StorageManager::createTable(TableCatalogEntry* entry, main::ClientContext* context) {
    std::unique_lock lck{mtx};
    switch (entry->getType()) {
    case CatalogEntryType::NODE_TABLE_ENTRY: {
        auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
        if (nodeEntry->isPartitioned()) {
            // A partitioned parent is a logical table: it has no physical storage of its own.
            // Each partition gets its own StorageManager and data file
            // (<base>.<childName>.db); see docs/partitioning.md 6b. Partitions claimed by a
            // partition-routing wrapper own no local storage (see below).
            auto* catalog = Catalog::Get(*context);
            auto* registry = PartitionStorageRegistry::Get(context);
            for (auto childTableID : nodeEntry->getChildTableIDs()) {
                auto* child = catalog->getTableCatalogEntry(transaction::Transaction::Get(*context),
                    childTableID);
                // Children claimed by a routing wrapper own no local state: no file, no table
                // object, no WAL/checkpoint work. The wrapper is notified via its hooks.
                auto* childNode = child->ptrCast<NodeTableCatalogEntry>();
                if (registry->isRemotelyRouted(childNode->getParentTableID(),
                        childNode->getPartitionIndex())) {
                    continue;
                }
                auto& childSM = registry->getOrCreate(context, childTableID, child->getName());
                // Child entries are ordinary node tables -> takes the createNodeTable branch.
                childSM.createTable(child, context);
            }
        } else {
            createNodeTable(nodeEntry, context);
        }
    } break;
    case CatalogEntryType::REL_GROUP_ENTRY: {
        createRelTableGroup(entry->ptrCast<RelGroupCatalogEntry>(), context);
    } break;
    default: {
        UNREACHABLE_CODE;
    }
    }
}

WAL& StorageManager::getWAL() const {
    DASSERT(wal);
    return *wal;
}

ShadowFile& StorageManager::getShadowFile() const {
    DASSERT(shadowFile);
    return *shadowFile;
}

bool StorageManager::reclaimDroppedIndexes(transaction_t retentionHorizon) {
    bool reclaimed = false;
    auto* pageAllocator = dataFH->getPageManager();
    {
        std::shared_lock lck{mtx};
        for (const auto& [tableID, table] : tables) {
            if (table->getTableType() != TableType::NODE) {
                continue;
            }
            if (table->cast<NodeTable>().reclaimDroppedIndexes(*pageAllocator, retentionHorizon)) {
                reclaimed = true;
            }
        }
    }
    if (indexRegistry.reclaimRetiredTableIndexes(retentionHorizon, pageAllocator)) {
        reclaimed = true;
    }
    return reclaimed;
}

std::vector<PageRange> StorageManager::reclaimDroppedTables(const Catalog& catalog,
    transaction_t snapshotTS, transaction_t retentionHorizon) {
    // A deferral would keep a pointer to the stack-local collector.
    PageReclaimDeferralScope noDeferral{nullptr};
    struct PageCollector final : PageAllocator {
        explicit PageCollector(FileHandle* fileHandle) : PageAllocator{fileHandle} {}
        PageRange allocatePageRange(page_idx_t) override { UNREACHABLE_CODE; }
        void freePageRange(PageRange block) override { pages.push_back(block); }
        std::vector<PageRange> pages;
    } retained{dataFH};
    auto& pageManager = *dataFH->getPageManager();
    std::vector<table_id_t> droppedTables;
    {
        // Shared is enough: the write gate keeps DDL out until the checkpoint ends, so only this
        // thread changes `tables` and `droppedTableSeenTS`. Readers only look up tables, and none
        // can reach one freed here.
        std::shared_lock lck{mtx};
        for (const auto& [tableID, table] : tables) {
            if (!isDropped(*table, catalog)) {
                continue;
            }
            const auto seenSnapshotTS =
                droppedTableSeenTS.try_emplace(tableID, snapshotTS).first->second;
            if (mayReadDroppedStorage(retentionHorizon, seenSnapshotTS)) {
                table->reclaimStorage(retained);
            } else {
                table->reclaimStorage(pageManager);
                droppedTables.push_back(tableID);
            }
        }
    }
    // Dropped indexes that reclaimDroppedIndexes kept for older transactions.
    indexRegistry.reclaimAllRetiredTableIndexesStorage(retained);
    std::unique_lock lck{mtx};
    for (auto tableID : droppedTables) {
        tables.erase(tableID);
        droppedTableSeenTS.erase(tableID);
        ColumnarTableHookRegistry::unbindTableHooks(this, tableID);
        clearCachedPlannerTableStats(tableID);
    }
    return std::move(retained.pages);
}

bool StorageManager::checkpoint(main::ClientContext* context, const Catalog& catalog,
    PageAllocator& pageAllocator) {
    bool hasChanges = false;
    auto nodeTableEntries = catalog.getNodeTableEntries(&DUMMY_CHECKPOINT_TRANSACTION);
    const auto relGroupEntries = catalog.getRelGroupEntries(&DUMMY_CHECKPOINT_TRANSACTION);
    // Partitioned parents hold no physical storage; only their partition subgraphs do.
    erasePartitionedParents(nodeTableEntries);

    std::shared_lock lck{mtx};
    for (const auto entry : nodeTableEntries) {
        const auto tableID = entry->getTableID();
        if (!tables.contains(tableID)) {
            // Partition children live in their own StorageManagers (phase-B per-partition
            // files); checkpoint them against their own page manager. Entries absent from the
            // registry were never created locally (e.g. remote-claimed via routing hooks).
            auto* registry = PartitionStorageRegistry::Get(context);
            auto* childSM = registry->tryGet(tableID);
            if (childSM == nullptr || !childSM->containsTable(tableID)) {
                continue;
            }
            hasChanges = childSM->getTable(tableID)->checkpoint(context, entry,
                             *childSM->getDataFH()->getPageManager()) ||
                         hasChanges;
            continue;
        }
        hasChanges = tables.at(tableID)->checkpoint(context, entry, pageAllocator) || hasChanges;
    }
    for (const auto entry : relGroupEntries) {
        for (auto& info : entry->getRelEntryInfos()) {
            if (!tables.contains(info.oid)) {
                throw RuntimeException(std::format(
                    "Checkpoint failed: table {} not found in storage manager.", entry->getName()));
            }
            hasChanges =
                tables.at(info.oid)->checkpoint(context, entry, pageAllocator) || hasChanges;
        }
        if (entry->vacuumColumnIDs(1)) {
            context->getDatabase()->getCatalog()->incrementColumnIDsVersion();
        }
    }
    lck.unlock();
    hasChanges =
        checkpointConstraintIndexes(context, catalog, pageAllocator, INVALID_TRANSACTION) ||
        hasChanges;
    hasChanges = reclaimDroppedIndexes(INVALID_TRANSACTION) || hasChanges;
    dataFH->getPageManager()->setRetainedFreePages(
        reclaimDroppedTables(catalog, INVALID_TRANSACTION, INVALID_TRANSACTION));
    // Remove partition children (and their files) whose catalog entry is gone. Only the main
    // storage manager may sweep the registry: attached/graph catalogs don't contain the
    // partition table IDs and would treat every live partition as orphaned.
    if (this == context->getDatabase()->getStorageManager()) {
        PartitionStorageRegistry::Get(context)->dropAllNotInCatalog(context, catalog,
            INVALID_TRANSACTION, INVALID_TRANSACTION);
        PartitionStorageRegistry::Get(context)->reconcilePaths(context, catalog);
    }
    return hasChanges;
}

bool StorageManager::checkpoint(main::ClientContext* context, const Catalog& catalog,
    const Transaction& snapshotTxn, PageAllocator& pageAllocator,
    const std::unordered_map<table_id_t, uint64_t>& epochWatermarks, transaction_t retentionHorizon,
    const std::vector<transaction_t>& openStartTSs) {
    bool hasChanges = false;
    auto nodeTableEntries = catalog.getNodeTableEntries(&snapshotTxn);
    const auto relGroupEntries = catalog.getRelGroupEntries(&snapshotTxn);
    // Partitioned parents hold no physical storage; only their partition subgraphs do.
    erasePartitionedParents(nodeTableEntries);

    std::shared_lock lck{mtx};
    for (const auto entry : nodeTableEntries) {
        const auto tableID = entry->getTableID();
        if (!tables.contains(tableID)) {
            // See overload above: partition children checkpoint against their own file.
            auto* registry = PartitionStorageRegistry::Get(context);
            auto* childSM = registry->tryGet(tableID);
            if (childSM == nullptr || !childSM->containsTable(tableID)) {
                continue;
            }
            const auto watermarkIt = epochWatermarks.find(tableID);
            const uint64_t watermark =
                watermarkIt != epochWatermarks.end() ? watermarkIt->second : 0;
            hasChanges = childSM->getTable(tableID)->checkpoint(context, entry,
                             *childSM->getDataFH()->getPageManager(), &snapshotTxn, watermark,
                             retentionHorizon, openStartTSs) ||
                         hasChanges;
            continue;
        }
        const auto watermarkIt = epochWatermarks.find(tableID);
        const uint64_t watermark = watermarkIt != epochWatermarks.end() ? watermarkIt->second : 0;
        hasChanges = tables.at(tableID)->checkpoint(context, entry, pageAllocator, &snapshotTxn,
                         watermark, retentionHorizon, openStartTSs) ||
                     hasChanges;
    }
    for (const auto entry : relGroupEntries) {
        for (auto& info : entry->getRelEntryInfos()) {
            if (!tables.contains(info.oid)) {
                throw RuntimeException(std::format(
                    "Checkpoint failed: table {} not found in storage manager.", entry->getName()));
            }
            const auto watermarkIt = epochWatermarks.find(info.oid);
            const uint64_t watermark =
                watermarkIt != epochWatermarks.end() ? watermarkIt->second : 0;
            hasChanges = tables.at(info.oid)->checkpoint(context, entry, pageAllocator,
                             &snapshotTxn, watermark, retentionHorizon, openStartTSs) ||
                         hasChanges;
        }
        if (entry->vacuumColumnIDs(1)) {
            context->getDatabase()->getCatalog()->incrementColumnIDsVersion();
        }
    }
    lck.unlock();
    hasChanges = checkpointConstraintIndexes(context, catalog, pageAllocator, retentionHorizon) ||
                 hasChanges;
    hasChanges = reclaimDroppedIndexes(retentionHorizon) || hasChanges;
    // A dropped table or index stays in memory while a transaction that began before the drop may
    // still scan it. Its pages go to the free list on disk now, so a crash does not leak them.
    dataFH->getPageManager()->setRetainedFreePages(
        reclaimDroppedTables(catalog, snapshotTxn.getStartTS(), retentionHorizon));
    // See the other overload: registry sweeps are main-storage-manager only.
    if (this == context->getDatabase()->getStorageManager()) {
        PartitionStorageRegistry::Get(context)->dropAllNotInCatalog(context, catalog,
            snapshotTxn.getStartTS(), retentionHorizon);
        PartitionStorageRegistry::Get(context)->reconcilePaths(context, catalog);
    }
    return hasChanges;
}

std::unordered_map<table_id_t, uint64_t> StorageManager::captureChangeEpochs() const {
    std::shared_lock lck{mtx};
    std::unordered_map<table_id_t, uint64_t> epochs;
    for (const auto& [id, table] : tables) {
        epochs[id] = table->getChangeEpoch();
    }
    return epochs;
}

bool StorageManager::vacuumInMemoryUpdates(transaction_t horizon) {
    bool didWork = false;
    {
        std::shared_lock lck{mtx};
        for (const auto& [id, table] : tables) {
            if (table->vacuumInMemoryUpdates(horizon)) {
                didWork = true;
            }
            if (table->getTableType() == TableType::NODE &&
                table->cast<NodeTable>().reclaimDroppedIndexesInMemory(horizon)) {
                didWork = true;
            }
        }
    }
    if (indexRegistry.reclaimRetiredTableIndexes(horizon, nullptr)) {
        didWork = true;
    }
    if (indexRegistry.reclaimRetiredConstraintIndexesInMemory(horizon)) {
        didWork = true;
    }
    return didWork;
}

void StorageManager::applyShadowPagesAndPublish(main::ClientContext& context) {
    // Collect the tables first so applyMtx (held while publishing) never nests inside mtx.
    std::vector<Table*> tablesToPublish;
    {
        std::shared_lock lck{mtx};
        tablesToPublish.reserve(tables.size());
        for (auto& [id, table] : tables) {
            tablesToPublish.push_back(table.get());
        }
    }
    // Publishing at finalizeCheckpoint() instead would leave a window in which readers resolve
    // primary keys through the old index headers over the new slot pages (#1052).
    shadowFile->applyShadowPages(*this, context, [&]() {
        for (auto* table : tablesToPublish) {
            table->finalizeCheckpoint(context);
        }
    });
}

void StorageManager::finalizeCheckpoint(main::ClientContext& context) {
    dataFH->getPageManager()->finalizeCheckpoint();
    // Publish staged per-table state (e.g. PK index read headers) now that the checkpoint
    // committed. Must run post-commit: publishing earlier would expose half-checkpointed
    // state to a rollback that cannot restore it. Storage managers whose shadow pages went
    // through applyShadowPagesAndPublish() have already published, so this is a no-op for them.
    std::unique_lock lck{mtx};
    for (auto& [id, table] : tables) {
        table->finalizeCheckpoint(context);
    }
    std::unique_lock cLck{indexRegistry.getMutex()};
    for (auto& [_, managed] : indexRegistry.getConstraintIndexesUnsafe()) {
        if (managed.index != nullptr) {
            managed.index->finalizeCheckpoint();
        }
    }
    indexRegistry.getCheckpointedConstraintOIDsUnsafe().clear();
    indexRegistry.getDroppedConstraintPageRangesUnsafe().clear();
    indexRegistry.hasConstraintIndexChangesUnsafe() = false;
}

void StorageManager::rollbackCheckpoint(const Catalog& catalog, main::ClientContext* context) {
    std::unique_lock lck{mtx};
    // Only node tables are partitioned, so every rel table is in this storage manager's tables.
    for (const auto entry : catalog.getRelGroupEntries(&DUMMY_CHECKPOINT_TRANSACTION)) {
        for (auto& info : entry->getRelEntryInfos()) {
            if (tables.contains(info.oid)) {
                tables.at(info.oid)->rollbackCheckpoint();
            }
        }
    }
    const auto nodeTableEntries = catalog.getNodeTableEntries(&DUMMY_CHECKPOINT_TRANSACTION);
    for (const auto tableEntry : nodeTableEntries) {
        // Partitioned parents hold no physical storage; only their partition subgraphs do.
        if (tableEntry->getType() == CatalogEntryType::NODE_TABLE_ENTRY &&
            tableEntry->ptrCast<NodeTableCatalogEntry>()->isPartitioned()) {
            continue;
        }
        if (!tables.contains(tableEntry->getTableID())) {
            // Partition children roll back against their own file's page manager.
            auto* childSM =
                PartitionStorageRegistry::Get(context)->tryGet(tableEntry->getTableID());
            if (childSM != nullptr && childSM->containsTable(tableEntry->getTableID())) {
                childSM->getTable(tableEntry->getTableID())->rollbackCheckpoint();
                childSM->getDataFH()->getPageManager()->rollbackCheckpoint();
            }
            continue;
        }
        tables.at(tableEntry->getTableID())->rollbackCheckpoint();
    }
    {
        std::unique_lock cLck{indexRegistry.getMutex()};
        auto& constraintIndexes = indexRegistry.getConstraintIndexesUnsafe();
        auto& checkpointedOIDs = indexRegistry.getCheckpointedConstraintOIDsUnsafe();
        for (const auto oid : checkpointedOIDs) {
            if (const auto it = constraintIndexes.find(oid);
                it != constraintIndexes.end() && it->second.index != nullptr) {
                it->second.index->rollbackCheckpoint();
            }
        }
        checkpointedOIDs.clear();
        if (!indexRegistry.getDroppedConstraintPageRangesUnsafe().empty()) {
            indexRegistry.hasConstraintIndexChangesUnsafe() = true;
        }
    }
    dataFH->getPageManager()->rollbackCheckpoint();
}

ArtPrimaryKeyIndex* StorageManager::getConstraintIndex(common::oid_t constraintOID) const {
    return indexRegistry.getConstraintIndex(constraintOID).get();
}

std::shared_ptr<ArtPrimaryKeyIndex> StorageManager::getConstraintIndexShared(
    common::oid_t constraintOID) const {
    return indexRegistry.getLiveConstraintIndex(constraintOID);
}

void StorageManager::addConstraintIndex(common::oid_t constraintOID,
    std::unique_ptr<ArtPrimaryKeyIndex> index) {
    indexRegistry.addConstraintIndex(constraintOID,
        std::shared_ptr<ArtPrimaryKeyIndex>(std::move(index)), inMemory);
}

void StorageManager::removeConstraintIndex(common::oid_t constraintOID) {
    indexRegistry.removeConstraintIndexImmediate(constraintOID, inMemory);
}

void StorageManager::removeConstraintIndexOnRollback(common::oid_t constraintOID) {
    indexRegistry.removeConstraintIndexOnRollback(constraintOID);
}

void StorageManager::retireConstraintIndexByOID(common::oid_t constraintOID,
    common::transaction_t dropCommitTS) {
    indexRegistry.retireConstraintIndexByOID(constraintOID, dropCommitTS);
}

std::shared_ptr<ArtPrimaryKeyIndex> StorageManager::replaceConstraintIndex(
    common::oid_t constraintOID, std::unique_ptr<ArtPrimaryKeyIndex> newIndex) {
    return indexRegistry.replaceConstraintIndex(constraintOID,
        std::shared_ptr<ArtPrimaryKeyIndex>(std::move(newIndex)));
}

void StorageManager::restoreConstraintIndexOnRollback(common::oid_t constraintOID,
    std::shared_ptr<ArtPrimaryKeyIndex> previousIndex) {
    indexRegistry.restoreConstraintIndexOnRollback(constraintOID, std::move(previousIndex));
}

void StorageManager::retireConstraintIndex(std::shared_ptr<ArtPrimaryKeyIndex> oldIndex,
    common::transaction_t dropCommitTS) {
    indexRegistry.retireConstraintIndex(std::move(oldIndex), dropCommitTS);
}

bool StorageManager::checkpointConstraintIndexes(main::ClientContext* context,
    const Catalog& catalog, PageAllocator& pageAllocator, transaction_t retentionHorizon) {
    std::unordered_set<oid_t> liveOIDs;
    for (const auto* entry : catalog.getConstraintEntries(&DUMMY_CHECKPOINT_TRANSACTION)) {
        liveOIDs.insert(entry->getOID());
    }
    std::unique_lock lck{indexRegistry.getMutex()};
    auto& constraintIndexes = indexRegistry.getConstraintIndexesUnsafe();
    auto& droppedPages = indexRegistry.getDroppedConstraintPageRangesUnsafe();
    auto& checkpointedOIDs = indexRegistry.getCheckpointedConstraintOIDsUnsafe();
    auto& hasChanges = indexRegistry.hasConstraintIndexChangesUnsafe();
    checkpointedOIDs.clear();
    bool changed =
        indexRegistry.drainReclaimableRetiredConstraintsLocked(retentionHorizon, inMemory);
    changed = hasChanges || changed;
    if (retentionHorizon == INVALID_TRANSACTION) {
        for (auto it = constraintIndexes.begin(); it != constraintIndexes.end();) {
            if (!liveOIDs.contains(it->first)) {
                if (!inMemory && it->second.index != nullptr) {
                    indexRegistry.recordDroppedConstraintPagesLocked(*it->second.index);
                }
                it = constraintIndexes.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    for (const auto& range : droppedPages) {
        pageAllocator.freePageRange(range);
        changed = true;
    }
    for (auto& [oid, managed] : constraintIndexes) {
        if (managed.dropCommitTS != INVALID_TRANSACTION || managed.index == nullptr) {
            continue;
        }
        if (managed.index->isDirty()) {
            managed.index->checkpoint(context, pageAllocator, *shadowFile);
            checkpointedOIDs.push_back(oid);
            changed = true;
        }
    }
    return changed;
}

void StorageManager::serializeConstraintIndexes(const Catalog& catalog,
    const Transaction* transaction, Serializer& ser) const {
    auto constraintEntries = catalog.getConstraintEntries(transaction);
    std::sort(constraintEntries.begin(), constraintEntries.end(),
        [](const auto* a, const auto* b) { return a->getOID() < b->getOID(); });
    std::shared_lock lck{indexRegistry.getMutex()};
    const auto& constraintIndexes = indexRegistry.getConstraintIndexesUnsafe();
    std::vector<std::pair<oid_t, const ArtPrimaryKeyIndex*>> toSerialize;
    toSerialize.reserve(constraintEntries.size());
    for (const auto* entry : constraintEntries) {
        if (const auto it = constraintIndexes.find(entry->getOID());
            it != constraintIndexes.end() && it->second.index != nullptr) {
            toSerialize.emplace_back(entry->getOID(), it->second.index.get());
        }
    }
    ser.writeDebuggingInfo("num_constraint_indexes");
    ser.write<uint64_t>(toSerialize.size());
    for (const auto& [oid, index] : toSerialize) {
        ser.write<oid_t>(oid);
        index->serialize(ser);
    }
}

void StorageManager::deserializeConstraintIndexes(main::ClientContext* context,
    Deserializer& deSer) {
    static constexpr uint64_t MAX_CONSTRAINT_INDEXES = 1'000'000;
    static constexpr uint64_t MAX_CONSTRAINT_STORAGE_INFO_SIZE = 1024 * 1024;
    std::string key;
    deSer.validateDebuggingInfo(key, "num_constraint_indexes");
    uint64_t numConstraintIndexes = 0;
    deSer.deserializeValue<uint64_t>(numConstraintIndexes);
    if (numConstraintIndexes > MAX_CONSTRAINT_INDEXES) {
        throw RuntimeException("The database file may be corrupted.");
    }
    std::unordered_map<oid_t, IndexRegistry::ManagedConstraintIndex> loadedIndexes;
    loadedIndexes.reserve(numConstraintIndexes);
    for (uint64_t i = 0; i < numConstraintIndexes; ++i) {
        oid_t constraintOID = INVALID_OID;
        deSer.deserializeValue<oid_t>(constraintOID);
        auto indexInfo = IndexInfo::deserialize(deSer);
        if (indexInfo.indexType != ArtPrimaryKeyIndex::UNIQUE_INDEX_TYPE_NAME ||
            indexInfo.isPrimary || !indexInfo.isBuiltin) {
            throw RuntimeException("The database file may be corrupted.");
        }
        uint64_t storageInfoSize = 0;
        deSer.deserializeValue<uint64_t>(storageInfoSize);
        if (storageInfoSize == 0 || storageInfoSize > MAX_CONSTRAINT_STORAGE_INFO_SIZE) {
            throw RuntimeException("The database file may be corrupted.");
        }
        auto storageInfoBuffer = std::make_unique<uint8_t[]>(storageInfoSize);
        deSer.read(storageInfoBuffer.get(), storageInfoSize);
        if (loadedIndexes.contains(constraintOID)) {
            throw RuntimeException("The database file may be corrupted.");
        }
        auto loaded = ArtPrimaryKeyIndex::load(context, this, std::move(indexInfo),
            std::span<uint8_t>(storageInfoBuffer.get(), storageInfoSize));
        auto artIndex = std::shared_ptr<ArtPrimaryKeyIndex>(
            dynamic_cast_checked<ArtPrimaryKeyIndex*>(loaded.release()));
        artIndex->clearDirty();
        loadedIndexes.emplace(constraintOID,
            IndexRegistry::ManagedConstraintIndex{std::move(artIndex), INVALID_TRANSACTION});
    }
    std::unique_lock lck{indexRegistry.getMutex()};
    indexRegistry.getConstraintIndexesUnsafe() = std::move(loadedIndexes);
    indexRegistry.getCheckpointedConstraintOIDsUnsafe().clear();
    indexRegistry.getDroppedConstraintPageRangesUnsafe().clear();
    indexRegistry.hasConstraintIndexChangesUnsafe() = false;
}

std::optional<std::reference_wrapper<const IndexType>> StorageManager::getIndexType(
    const std::string& typeName) const {
    for (auto& indexType : registeredIndexTypes) {
        if (StringUtils::caseInsensitiveEquals(indexType.typeName, typeName)) {
            return indexType;
        }
    }
    return std::nullopt;
}

void StorageManager::serialize(const Catalog& catalog, main::ClientContext* context,
    Serializer& ser) {
    std::shared_lock lck{mtx};
    auto nodeTableEntries = catalog.getNodeTableEntries(&DUMMY_CHECKPOINT_TRANSACTION);
    auto relGroupEntries = catalog.getRelGroupEntries(&DUMMY_CHECKPOINT_TRANSACTION);
    std::sort(nodeTableEntries.begin(), nodeTableEntries.end(),
        [](const auto& a, const auto& b) { return a->getTableID() < b->getTableID(); });
    std::sort(relGroupEntries.begin(), relGroupEntries.end(),
        [](const auto& a, const auto& b) { return a->getTableID() < b->getTableID(); });
    // Partitioned parents own no physical storage; their partitions are serialized individually.
    erasePartitionedParents(nodeTableEntries);
    ser.writeDebuggingInfo("num_node_tables");
    ser.write<uint64_t>(nodeTableEntries.size());
    for (const auto tableEntry : nodeTableEntries) {
        // Partition subgraphs claimed by the routing wrapper hold no local state to serialize.
        if (isRemotelyRoutedPartition(tableEntry)) {
            continue;
        }
        const auto tableID = tableEntry->getTableID();
        ser.writeDebuggingInfo("table_id");
        ser.write<table_id_t>(tableID);
        // Partition children serialize from their own StorageManager (phase-B per-partition
        // files); the snapshot layout itself is unchanged.
        if (!tables.contains(tableID)) {
            resolvePartitionTable(context, tableID)->serialize(ser);
            continue;
        }
        tables.at(tableID)->serialize(ser);
    }
    ser.writeDebuggingInfo("num_rel_groups");
    ser.write<uint64_t>(relGroupEntries.size());
    for (const auto entry : relGroupEntries) {
        const auto& relGroupEntry = entry->cast<RelGroupCatalogEntry>();
        ser.writeDebuggingInfo("rel_group_id");
        ser.write<table_id_t>(relGroupEntry.getTableID());
        ser.writeDebuggingInfo("num_inner_rel_tables");
        ser.write<uint64_t>(relGroupEntry.getNumRelTables());
        for (auto& info : relGroupEntry.getRelEntryInfos()) {
            DASSERT(tables.contains(info.oid));
            info.serialize(ser);
            tables.at(info.oid)->serialize(ser);
        }
    }
    serializeConstraintIndexes(catalog, &DUMMY_CHECKPOINT_TRANSACTION, ser);
}

void StorageManager::serialize(const Catalog& catalog, const Transaction& snapshotTxn,
    main::ClientContext* context, Serializer& ser) {
    auto nodeTableEntries = catalog.getNodeTableEntries(&snapshotTxn);
    auto relGroupEntries = catalog.getRelGroupEntries(&snapshotTxn);
    std::sort(nodeTableEntries.begin(), nodeTableEntries.end(),
        [](const auto& a, const auto& b) { return a->getTableID() < b->getTableID(); });
    std::sort(relGroupEntries.begin(), relGroupEntries.end(),
        [](const auto& a, const auto& b) { return a->getTableID() < b->getTableID(); });
    // Partitioned parents own no physical storage; their partitions are serialized individually.
    erasePartitionedParents(nodeTableEntries);

    std::shared_lock lck{mtx};
    ser.writeDebuggingInfo("num_node_tables");
    ser.write<uint64_t>(nodeTableEntries.size());
    for (const auto tableEntry : nodeTableEntries) {
        // Partition subgraphs claimed by the routing wrapper hold no local state to serialize.
        if (isRemotelyRoutedPartition(tableEntry)) {
            continue;
        }
        const auto tableID = tableEntry->getTableID();
        ser.writeDebuggingInfo("table_id");
        ser.write<table_id_t>(tableID);
        // Partition children serialize from their own StorageManager (phase-B per-partition
        // files); the snapshot layout itself is unchanged.
        if (!tables.contains(tableID)) {
            resolvePartitionTable(context, tableID)->serialize(ser);
            continue;
        }
        tables.at(tableID)->serialize(ser);
    }
    ser.writeDebuggingInfo("num_rel_groups");
    ser.write<uint64_t>(relGroupEntries.size());
    for (const auto entry : relGroupEntries) {
        const auto& relGroupEntry = entry->cast<RelGroupCatalogEntry>();
        ser.writeDebuggingInfo("rel_group_id");
        ser.write<table_id_t>(relGroupEntry.getTableID());
        ser.writeDebuggingInfo("num_inner_rel_tables");
        ser.write<uint64_t>(relGroupEntry.getNumRelTables());
        for (auto& info : relGroupEntry.getRelEntryInfos()) {
            DASSERT(tables.contains(info.oid));
            info.serialize(ser);
            tables.at(info.oid)->serialize(ser);
        }
    }
    serializeConstraintIndexes(catalog, &snapshotTxn, ser);
}

void StorageManager::deserialize(main::ClientContext* context, const Catalog* catalog,
    Deserializer& deSer) {
    std::string key;
    deSer.validateDebuggingInfo(key, "num_node_tables");
    uint64_t numNodeTables = 0;
    deSer.deserializeValue<uint64_t>(numNodeTables);
    deSer.validateLength(numNodeTables, sizeof(table_id_t));
    for (auto i = 0u; i < numNodeTables; i++) {
        deSer.validateDebuggingInfo(key, "table_id");
        table_id_t tableID = INVALID_TABLE_ID;
        deSer.deserializeValue<table_id_t>(tableID);
        if (!catalog->containsTable(&DUMMY_TRANSACTION, tableID)) {
            throw RuntimeException(
                std::format("Load table failed: table {} doesn't exist in catalog.", tableID));
        }
        DASSERT(!tables.contains(tableID));
        auto tableEntry = catalog->getTableCatalogEntry(&DUMMY_TRANSACTION, tableID)
                              ->ptrCast<NodeTableCatalogEntry>();
        if (tableEntry->isPartitionChild()) {
            // Partition children are constructed into their own data files (phase-B).
            auto& sm = PartitionStorageRegistry::Get(context)->getOrCreate(context, tableID,
                tableEntry->getName());
            if (!sm.containsTable(tableID)) {
                sm.createTable(tableEntry, context);
            }
            sm.getTable(tableID)->deserialize(context, &sm, deSer);
            continue;
        }
        if (tableEntry->getStorageFormat() == StorageFormat::ICEBUG_DISK) {
            // Create icebug-disk-backed node table
            tables[tableID] =
                std::make_unique<IceDiskNodeTable>(this, tableEntry, &memoryManager, context);
        } else if (tableEntry->getStorageFormat() == StorageFormat::EXTERNAL) {
            // Recreate extension-backed columnar node tables (e.g. after a checkpoint or
            // reopen): the extension must be loaded before recovery. Mirrors createNodeTable.
            auto hooks = ColumnarTableHookRegistry::getFormatHooks(tableEntry->getStorageFormat(),
                tableEntry->getStorageFormatName());
            if (!hooks || !hooks->createNodeTable) {
                throw common::RuntimeException(
                    "Unsupported storage format option for node table: " +
                    StorageFormatUtils::displayName(tableEntry->getStorageFormat(),
                        tableEntry->getStorageFormatName()) +
                    ". If this format is provided by a Ladybug extension, load the extension "
                    "and try again.");
            }
            tables[tableID] = hooks->createNodeTable(this, tableEntry, &memoryManager, context);
            ColumnarTableHookRegistry::bindTableHooks(this, tableID, hooks);
        } else {
            // Create regular node table
            tables[tableID] = std::make_unique<NodeTable>(this, tableEntry, &memoryManager);
        }
        tables[tableID]->deserialize(context, this, deSer);
    }
    deSer.validateDebuggingInfo(key, "num_rel_groups");
    uint64_t numRelGroups = 0;
    deSer.deserializeValue<uint64_t>(numRelGroups);
    deSer.validateLength(numRelGroups, sizeof(table_id_t));
    for (auto i = 0u; i < numRelGroups; i++) {
        deSer.validateDebuggingInfo(key, "rel_group_id");
        table_id_t relGroupID = INVALID_TABLE_ID;
        deSer.deserializeValue<table_id_t>(relGroupID);
        if (!catalog->containsTable(&DUMMY_TRANSACTION, relGroupID)) {
            throw RuntimeException(
                std::format("Load table failed: table {} doesn't exist in catalog.", relGroupID));
        }
        deSer.validateDebuggingInfo(key, "num_inner_rel_tables");
        uint64_t numInnerRelTables = 0;
        deSer.deserializeValue<uint64_t>(numInnerRelTables);
        deSer.validateLength(numInnerRelTables);
        auto relGroupEntry = catalog->getTableCatalogEntry(&DUMMY_TRANSACTION, relGroupID)
                                 ->ptrCast<RelGroupCatalogEntry>();
        for (auto k = 0u; k < numInnerRelTables; k++) {
            RelTableCatalogInfo info = RelTableCatalogInfo::deserialize(deSer);
            DASSERT(!tables.contains(info.oid));
            if (relGroupEntry->getStorageFormat() == StorageFormat::ICEBUG_DISK) {
                // Create icebug-disk-backed rel table
                tables[info.oid] =
                    std::make_unique<IceDiskRelTable>(relGroupEntry, info.nodePair.srcTableID,
                        info.nodePair.dstTableID, this, &memoryManager, context);
            } else if (relGroupEntry->getStorageFormat() == StorageFormat::EXTERNAL) {
                // Recreate extension-backed columnar rel tables on recovery. Mirrors
                // addRelTable: the extension must be loaded before recovery.
                auto hooks = ColumnarTableHookRegistry::getFormatHooks(
                    relGroupEntry->getStorageFormat(), relGroupEntry->getStorageFormatName());
                if (!hooks || !hooks->createRelTable) {
                    throw common::RuntimeException(
                        "Unsupported storage format option for rel table: " +
                        StorageFormatUtils::displayName(relGroupEntry->getStorageFormat(),
                            relGroupEntry->getStorageFormatName()) +
                        ". If this format is provided by a Ladybug extension, load the extension "
                        "and try again.");
                }
                tables[info.oid] = hooks->createRelTable(relGroupEntry, info.nodePair.srcTableID,
                    info.nodePair.dstTableID, this, &memoryManager, context);
                ColumnarTableHookRegistry::bindTableHooks(this, info.oid, hooks);
            } else {
                // Create regular rel table
                tables[info.oid] = std::make_unique<RelTable>(relGroupEntry,
                    info.nodePair.srcTableID, info.nodePair.dstTableID, this, &memoryManager);
            }
            tables.at(info.oid)->deserialize(context, this, deSer);
        }
    }
    if (deSer.getStorageVersion() >= StorageVersionInfo::STORAGE_VERSION_54) {
        deserializeConstraintIndexes(context, deSer);
    } else {
        std::unique_lock lck{indexRegistry.getMutex()};
        indexRegistry.getConstraintIndexesUnsafe().clear();
        indexRegistry.getCheckpointedConstraintOIDsUnsafe().clear();
        indexRegistry.getDroppedConstraintPageRangesUnsafe().clear();
        indexRegistry.hasConstraintIndexChangesUnsafe() = false;
    }
}

common::uuid StorageManager::getOrInitDatabaseID(const main::ClientContext& clientContext) {
    return getOrInitDatabaseHeader(clientContext)->databaseID;
}

const storage::DatabaseHeader* StorageManager::getOrInitDatabaseHeader(
    const main::ClientContext& clientContext) {
    if (databaseHeader == nullptr) {
        // We should only create the database header if a persistent one doesn't exist
        DASSERT(std::nullopt == DatabaseHeader::readDatabaseHeader(*dataFH->getFileInfo()));
        databaseHeader = std::make_unique<DatabaseHeader>(
            DatabaseHeader::createInitialHeader(RandomEngine::Get(clientContext)));
    }
    return databaseHeader.get();
}

void StorageManager::setDatabaseHeader(std::unique_ptr<storage::DatabaseHeader> header) {
    DASSERT(!databaseHeader || header->databaseID.value == databaseHeader->databaseID.value);
    databaseHeader = std::move(header);
}

StorageManager* StorageManager::Get(const main::ClientContext& context) {
    if (context.getAttachedDatabase()) {
        return context.getAttachedDatabase()->getStorageManager();
    }
    auto dbManager = main::DatabaseManager::Get(context);
    if (auto* replayOwnerCatalog = dbManager->getReplayOwnerCatalog();
        replayOwnerCatalog != nullptr) {
        return replayOwnerCatalog->getStorageManager();
    }
    auto graphStorageManager = dbManager->getDefaultGraphStorageManager();
    if (graphStorageManager != nullptr) {
        return graphStorageManager;
    }
    return context.getDatabase()->getStorageManager();
}

} // namespace storage
} // namespace lbug
