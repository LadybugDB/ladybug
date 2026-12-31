#include "storage/checkpointer.h"

#include <chrono>
#include <cstdio>
#include <string_view>
#include <thread>
#include <vector>

#include "catalog/catalog.h"
#include "common/constants.h"
#include "common/exception/io.h"
#include "common/exception/runtime.h"
#include "common/file_system/file_info.h"
#include "common/file_system/file_system.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffered_file.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/in_mem_file_writer.h"
#include "extension/extension_manager.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/database_header.h"
#include "storage/partition_storage_registry.h"
#include "storage/shadow_utils.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/storage_version_info.h"
#include "storage/wal/local_wal.h"
#include "transaction/transaction.h"
#include <format>

namespace lbug {
namespace storage {

namespace {

void writeDatabaseHeaderToStorage(main::ClientContext& clientContext, const DatabaseHeader& header,
    StorageManager& storageManager) {
    auto headerWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer headerSerializer(headerWriter);
    header.serialize(headerSerializer);
    auto headerPage = headerWriter->getPage(0);

    auto dataFH = storageManager.getDataFH();
    auto& shadowFile = storageManager.getShadowFile();
    auto shadowHeader = ShadowUtils::createShadowVersionIfNecessaryAndPinPage(
        common::StorageConstants::DB_HEADER_PAGE_IDX, true /* skipReadingOriginalPage */, *dataFH,
        shadowFile);
    memcpy(shadowHeader.frame, headerPage.data(), common::LBUG_PAGE_SIZE);
    shadowFile.getShadowingFH().unpinPage(shadowHeader.shadowPage);

    storageManager.setDatabaseHeader(std::make_unique<DatabaseHeader>(header));
}

bool isLockContention(const common::IOException& exception) {
    return std::string(exception.what()).find("Could not set lock") != std::string::npos;
}

std::unique_ptr<common::FileInfo> acquireCheckpointWriteLock(main::ClientContext& clientContext,
    const std::string& lockPath) {
    auto vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    while (true) {
        try {
            return vfs->openFile(lockPath,
                common::FileOpenFlags(common::FileFlags::READ_ONLY | common::FileFlags::WRITE |
                                          common::FileFlags::CREATE_IF_NOT_EXISTS,
                    common::FileLockType::WRITE_LOCK),
                &clientContext);
        } catch (const common::IOException& exception) {
            if (!isLockContention(exception)) {
                throw;
            }
            std::this_thread::sleep_for(
                std::chrono::microseconds(common::THREAD_SLEEP_TIME_WHEN_WAITING_IN_MICROS));
        }
    }
}

bool isValidCheckpointPageRange(PageRange range, common::page_idx_t numPages) {
    if (range.startPageIdx == common::INVALID_PAGE_IDX) {
        return range.numPages == 0;
    }
    if (range.numPages == 0 || range.startPageIdx >= numPages) {
        return false;
    }
    return range.numPages <= numPages - range.startPageIdx;
}

void validateCheckpointPageRange(PageRange range, common::page_idx_t numPages,
    std::string_view name) {
    if (isValidCheckpointPageRange(range, numPages)) {
        return;
    }
    throw common::RuntimeException(std::format(
        "Cannot read checkpoint: {} page range starts at {} and spans {} pages, outside the "
        "database file with {} pages. The database may be checkpointing; please retry later.",
        std::string{name}, range.startPageIdx, range.numPages, numPages));
}

} // namespace

Checkpointer::Checkpointer(main::ClientContext& clientContext)
    : clientContext{clientContext},
      isInMemory{main::DBConfig::isDBPathInMemory(clientContext.getDatabasePath())},
      mainStorageManager{clientContext.getDatabase()->getStorageManager()} {}

Checkpointer::~Checkpointer() = default;

void Checkpointer::acquireCheckpointLocks() {
    if (isInMemory || checkpointIntentLockFile || checkpointApplyLockFile) {
        return;
    }
    const auto databasePath = clientContext.getDatabasePath();
    checkpointIntentLockFile = acquireCheckpointWriteLock(clientContext,
        StorageUtils::getCheckpointIntentLockFilePath(databasePath));
    checkpointApplyLockFile = acquireCheckpointWriteLock(clientContext,
        StorageUtils::getCheckpointApplyLockFilePath(databasePath));
}

void Checkpointer::releaseCheckpointLocks() noexcept {
    checkpointApplyLockFile.reset();
    checkpointIntentLockFile.reset();
    auto vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    const auto databasePath = clientContext.getDatabasePath();
    try {
        vfs->removeFileIfExists(StorageUtils::getCheckpointIntentLockFilePath(databasePath),
            &clientContext);
    } catch (...) { // NOLINT: An unlocked stale lock path carries no checkpoint state.
    }
    try {
        vfs->removeFileIfExists(StorageUtils::getCheckpointApplyLockFilePath(databasePath),
            &clientContext);
    } catch (...) { // NOLINT: An unlocked stale lock path carries no checkpoint state.
    }
}

std::vector<Checkpointer::CheckpointTarget> Checkpointer::collectCheckpointTargets() const {
    std::vector<CheckpointTarget> result;
    result.push_back({clientContext.getDatabase()->getCatalog(), mainStorageManager});
    for (auto* graphCatalog : clientContext.getDatabase()->getDatabaseManager()->getGraphs()) {
        if (auto* graphStorageManager = graphCatalog->getStorageManager()) {
            result.push_back({graphCatalog, graphStorageManager});
        }
    }
    return result;
}

PageRange Checkpointer::serializeCatalog(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto catalogWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer catalogSerializer(catalogWriter);
    catalog.serialize(catalogSerializer);
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    return catalogWriter->flush(*pageAllocator, storageManager.getShadowFile());
}

PageRange Checkpointer::serializeCatalogSnapshot(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto catalogWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer catalogSerializer(catalogWriter);
    catalog.serializeSnapshot(catalogSerializer, snapshotTS);
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    return catalogWriter->flush(*pageAllocator, storageManager.getShadowFile());
}

PageRange Checkpointer::serializeMetadataSnapshot(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto metadataWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer metadataSerializer(metadataWriter);
    const transaction::Transaction snapshotTxn(transaction::TransactionType::CHECKPOINT,
        transaction::Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
    storageManager.serialize(catalog, snapshotTxn, &clientContext, metadataSerializer);

    auto& pageManager = *storageManager.getDataFH()->getPageManager();
    const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    const auto allocatedPages = pageAllocator->allocatePageRange(
        metadataWriter->getNumPagesToFlush() + pagesForPageManager);
    pageManager.serialize(metadataSerializer);

    metadataWriter->flush(allocatedPages, pageAllocator->getDataFH(),
        storageManager.getShadowFile());
    return allocatedPages;
}

PageRange Checkpointer::serializeMetadata(const catalog::Catalog& catalog,
    StorageManager& storageManager) {
    auto metadataWriter =
        std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
    common::Serializer metadataSerializer(metadataWriter);
    storageManager.serialize(catalog, &clientContext, metadataSerializer);

    // We need to preallocate the pages for the page manager before we actually serialize it,
    // this is because the page manager needs to track the pages used for itself.
    // The number of pages needed for the page manager should only decrease after making an
    // additional allocation, so we just calculate the number of pages needed to serialize the
    // current state of the page manager.
    // Thus, it is possible that we allocate an extra page that we won't end up writing to when we
    // flush the metadata writer. This may cause a discrepancy between the number of tracked pages
    // and the number of physical pages in the file but shouldn't cause any actual incorrect
    // behavior in the database.
    auto& pageManager = *storageManager.getDataFH()->getPageManager();
    const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
    auto pageAllocator = storageManager.getDataFH()->getPageManager();
    const auto allocatedPages = pageAllocator->allocatePageRange(
        metadataWriter->getNumPagesToFlush() + pagesForPageManager);
    pageManager.serialize(metadataSerializer);

    metadataWriter->flush(allocatedPages, pageAllocator->getDataFH(),
        storageManager.getShadowFile());
    return allocatedPages;
}

void Checkpointer::writeCheckpoint() {
    if (isInMemory) {
        return;
    }

    acquireCheckpointLocks();
    checkpointTargets = collectCheckpointTargets();

    for (const auto& target : checkpointTargets) {
        const auto rotated = target.storageManager == mainStorageManager &&
                             target.storageManager->getWAL().rotateForCheckpoint(&clientContext);
        walRotatedByManager[target.storageManager] = rotated;
        walRotated = walRotated || rotated;
    }

    auto databaseHeader = *mainStorageManager->getOrInitDatabaseHeader(clientContext);
    const auto oldStorageVersion = databaseHeader.storageVersion;
    databaseHeader.storageVersion = StorageVersionInfo::getStorageVersion();
    hasStorageVersionUpgrade = oldStorageVersion != databaseHeader.storageVersion;
    bool localHasStorageChanges = checkpointStorage();
    serializeCatalogAndMetadata(databaseHeader, localHasStorageChanges);
    // Durable-before-commit ordering for partition child files (see persistPartitionChildFiles).
    persistPartitionChildFiles();
    databaseHeader.dataFileNumPages = mainStorageManager->getDataFH()->getNumPages();
    writeDatabaseHeader(databaseHeader);
    flushGraphShadowFiles();
    logCheckpointAndApplyShadowPages(walRotatedByManager.at(mainStorageManager));
    applyGraphShadowPages();

    // Snapshot versions while the write gate is still held.
    for (const auto& target : checkpointTargets) {
        catalogVersionAtCheckpointByCatalog[target.catalog] = target.catalog->getVersion();
        pageManagerVersionAtCheckpointByManager[target.storageManager] =
            target.storageManager->getDataFH()->getPageManager()->getVersion();
    }
    catalogVersionAtCheckpoint =
        catalogVersionAtCheckpointByCatalog[clientContext.getDatabase()->getCatalog()];
    pageManagerVersionAtCheckpoint = pageManagerVersionAtCheckpointByManager[mainStorageManager];

    postCheckpointCleanup();
}

void Checkpointer::beginCheckpoint(common::transaction_t snapshotTimestamp,
    common::transaction_t retentionHorizon_, std::vector<common::transaction_t> openStartTSs_,
    common::transaction_t pinningTxnID_) {
    if (isInMemory) {
        return;
    }

    acquireCheckpointLocks();
    snapshotTS = snapshotTimestamp;
    retentionHorizon = retentionHorizon_;
    openStartTSs = std::move(openStartTSs_);
    pinningTxnID = pinningTxnID_;
    checkpointTargets = collectCheckpointTargets();

    // A held-open reader pins the WAL: rotating now would orphan the frozen records its
    // snapshot may still need, and the next checkpoint refuses to overwrite a leftover
    // frozen WAL. The checkpoint proceeds without rotation; the CHECKPOINT record lands in
    // the active WAL and retirement below is skipped the same way.
    // Independently, an active WAL holding a CHECKPOINT record this process logged (left by
    // an earlier pinned checkpoint) is not rotated either: the record stays in the active
    // WAL, whose recovery replays only the suffix after the last CHECKPOINT. The flag does
    // not survive a restart, after which such a WAL can be rotated; frozen recovery then
    // skips through its last CHECKPOINT the same way (see replayFrozenWAL).
    const bool pinWAL = retentionHorizon != common::INVALID_TRANSACTION;
    const bool activeWALHasCheckpoint = mainStorageManager->getWAL().mayHaveCheckpointRecord();
    for (const auto& target : checkpointTargets) {
        const auto rotated = !pinWAL && !activeWALHasCheckpoint &&
                             target.storageManager == mainStorageManager &&
                             target.storageManager->getWAL().rotateForCheckpoint(&clientContext);
        walRotatedByManager[target.storageManager] = rotated;
        walRotated = walRotated || rotated;
    }

    checkpointHeader = *mainStorageManager->getOrInitDatabaseHeader(clientContext);
    const auto oldStorageVersion = checkpointHeader.storageVersion;
    checkpointHeader.storageVersion = StorageVersionInfo::getStorageVersion();
    hasStorageVersionUpgrade = oldStorageVersion != checkpointHeader.storageVersion;

    // Capture versions while the write gate is still held.
    for (const auto& target : checkpointTargets) {
        catalogVersionAtCheckpointByCatalog[target.catalog] = target.catalog->getVersion();
        pageManagerVersionAtCheckpointByManager[target.storageManager] =
            target.storageManager->getDataFH()->getPageManager()->getVersion();
        tableEpochWatermarksByManager[target.storageManager] =
            target.storageManager->captureChangeEpochs();
    }
    // Partition children are checkpointed through the main storage manager; their epoch
    // watermarks must be captured under the write gate too so snapshot isolation covers
    // writes routed to per-partition files.
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        auto& mainWatermarks = tableEpochWatermarksByManager[mainStorageManager];
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            for (const auto& [tableID, epoch] : sm->captureChangeEpochs()) {
                mainWatermarks.emplace(tableID, epoch);
            }
        }
    }
    catalogVersionAtCheckpoint =
        catalogVersionAtCheckpointByCatalog[clientContext.getDatabase()->getCatalog()];
    pageManagerVersionAtCheckpoint = pageManagerVersionAtCheckpointByManager[mainStorageManager];
    tableEpochWatermarks = tableEpochWatermarksByManager[mainStorageManager];
}

void Checkpointer::checkpointStoragePhase() {
    if (isInMemory) {
        return;
    }
    hasStorageChanges = checkpointStorage();
}

void Checkpointer::persistPartitionChildFiles() {
    if (isInMemory) {
        return;
    }
    auto* dbManager = main::DatabaseManager::Get(clientContext);
    if (dbManager == nullptr) {
        return;
    }
    for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
        auto* dataFH = sm->getDataFH();
        auto& pageManager = *dataFH->getPageManager();
        // Serialize the child's page manager into its own file through its shadow file,
        // mirroring how the main file persists its metadata. The child's table metadata
        // itself is serialized through the main file's stream; only the free-space state
        // lives here.
        auto writer = std::make_shared<common::InMemFileWriter>(*MemoryManager::Get(clientContext));
        common::Serializer ser(writer);
        const auto pagesForPageManager = pageManager.estimatePagesNeededForSerialize();
        const auto allocatedPages =
            pageManager.allocatePageRange(writer->getNumPagesToFlush() + pagesForPageManager);
        pageManager.serialize(ser);
        writer->flush(allocatedPages, pageManager.getDataFH(), sm->getShadowFile());

        auto header = *sm->getOrInitDatabaseHeader(clientContext);
        header.freeMetadataPageRange(pageManager);
        header.metadataPageRange = allocatedPages;
        header.dataFileNumPages = dataFH->getNumPages();
        writeDatabaseHeaderToStorage(clientContext, header, *sm);
        // Durable BEFORE the main database's commit point (see comment in checkpointer.h).
        sm->getShadowFile().flushAll(mainStorageManager->getOrInitDatabaseID(clientContext));
        dataFH->getFileInfo()->syncFile();
    }
}

void Checkpointer::finishCheckpoint() {
    if (isInMemory) {
        return;
    }
    // NOTE: The write gate is held from beginCheckpoint() until the checkpoint completes or is
    // rolled back (see TransactionManager::checkpointNoLock()), so no write transaction commits
    // in between. serializeCatalogAndMetadata() still uses snapshotTS > 0 to choose
    // serializeCatalogSnapshot(), which serializes only catalog entries whose commit timestamp is
    // <= snapshotTS.
    serializeCatalogAndMetadata(checkpointHeader, hasStorageChanges);
    // Durable-before-commit ordering for partition child files (see persistPartitionChildFiles).
    persistPartitionChildFiles();
    checkpointHeader.dataFileNumPages = mainStorageManager->getDataFH()->getNumPages();
    writeDatabaseHeader(checkpointHeader);
    flushGraphShadowFiles();
    logCheckpointAndApplyShadowPages(walRotatedByManager.at(mainStorageManager));
    applyGraphShadowPages();
}

void Checkpointer::postCheckpointCleanup(bool canResetPageManagerToCurrent) try {
    if (isInMemory) {
        return;
    }
    mainStorageManager->finalizeCheckpoint(clientContext);
    for (const auto& target : checkpointTargets) {
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        target.storageManager->finalizeCheckpoint(clientContext);
    }
    // Finalize partition children: their allocations were committed when the main header was
    // written and their shadow pages applied. This also publishes the staged state of children
    // whose shadow pages were not applied above (no shadow file); for the others it is already
    // published.
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            sm->finalizeCheckpoint(clientContext);
        }
    }
    auto bufferManager = MemoryManager::Get(clientContext)->getBufferManager();

    for (const auto& target : checkpointTargets) {
        if (catalogVersionAtCheckpointByCatalog.contains(target.catalog)) {
            target.catalog->resetVersion(catalogVersionAtCheckpointByCatalog[target.catalog]);
        }
        target.catalog->pruneObsoleteVersions(retentionHorizon);
        const auto walRotated = walRotatedByManager.at(target.storageManager);
        const auto hasPostCheckpointWAL =
            walRotated && target.storageManager->getWAL().getFileSize() > 0;
        if (pageManagerVersionAtCheckpointByManager.contains(target.storageManager)) {
            auto* pageManager = target.storageManager->getDataFH()->getPageManager();
            if (hasPostCheckpointWAL || !canResetPageManagerToCurrent) {
                pageManager->resetVersion(
                    pageManagerVersionAtCheckpointByManager[target.storageManager]);
            } else {
                pageManager->resetVersion();
            }
        }
    }
    // The snapshot horizon pins the WAL alongside the version chains: retirement is
    // skipped while a reader is open and resumes at the next unpinned checkpoint. With no
    // transaction open every path below is exactly as before.
    const bool pinWALRetirement = retentionHorizon != common::INVALID_TRANSACTION;
    // Graph WALs are retired even while pinned, but only for checkpoint targets (loaded graphs):
    // a named graph's commits go to the main WAL, and a graph WAL holds only records of a session
    // that opened the graph's file on its own, which this checkpoint has applied. Kept, they would
    // replay again after a crash. Standalone sessions must not be open concurrently with the
    // checkpoint; their unapplied records would be retired here before they are applied.
    for (const auto& target : checkpointTargets) {
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        target.storageManager->getWAL().retireFrozenWAL();
        target.storageManager->getWAL().retireActiveWAL();
    }
    const auto mainWALRotated = walRotatedByManager.at(mainStorageManager);
    beforeWALRetirement(mainWALRotated);
    if (!pinWALRetirement) {
        if (mainWALRotated) {
            mainStorageManager->getWAL().retireFrozenWAL();
        } else {
            mainStorageManager->getWAL().retireActiveWAL();
        }
        onWALRetired(mainWALRotated);
    }
    // A pinned checkpoint keeps its CHECKPOINT record in the active WAL. The marker must be
    // durable before any shadow is removed: recovery then discards the shadows instead of
    // replaying a half-removed one.
    if (pinWALRetirement) {
        mainStorageManager->getWAL().writePinnedCheckpointMarker(&clientContext);
    }
    beforeShadowRemoval();
    for (const auto& target : checkpointTargets) {
        target.storageManager->getShadowFile().clear(*bufferManager, false);
        target.storageManager->getShadowFile().reset();
    }
    if (auto* dbManager = main::DatabaseManager::Get(clientContext)) {
        for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
            if (sm->getShadowFile().hasShadowingFH()) {
                sm->getShadowFile().clear(*bufferManager, false);
                sm->getShadowFile().reset();
            }
        }
    }
    common::VirtualFileSystem::GetUnsafe(clientContext)
        ->syncParentDirectory(
            StorageUtils::getShadowFilePath(mainStorageManager->getDatabasePath()));
    // An unpinned checkpoint retired the WAL above, so no CHECKPOINT record is left to vouch for.
    if (!pinWALRetirement) {
        mainStorageManager->getWAL().removePinnedCheckpointMarker(&clientContext);
    }
    bufferManager->removeEvictedCandidates();
    releaseCheckpointLocks();
} catch (const std::exception& e) {
    mainStorageManager->getWAL().poison(std::format("Checkpoint cleanup failed: {}", e.what()));
    throw common::RuntimeException(std::format(
        "Checkpoint cleanup failed; the database refuses further writes until restart. Original "
        "error: {}",
        e.what()));
} catch (...) {
    mainStorageManager->getWAL().poison("Checkpoint cleanup failed: unknown exception");
    throw common::RuntimeException(
        "Checkpoint cleanup failed; the database refuses further writes until restart. Original "
        "error: unknown exception");
}

bool Checkpointer::checkpointStorage() {
    bool hasChanges = false;
    for (const auto& target : checkpointTargets) {
        auto pageAllocator = target.storageManager->getDataFH()->getPageManager();
        bool targetHasChanges;
        if (snapshotTS > 0) {
            const transaction::Transaction snapshotTxn(transaction::TransactionType::CHECKPOINT,
                transaction::Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
            targetHasChanges =
                target.storageManager->checkpoint(&clientContext, *target.catalog, snapshotTxn,
                    *pageAllocator, tableEpochWatermarksByManager.at(target.storageManager),
                    retentionHorizon, openStartTSs);
        } else {
            targetHasChanges =
                target.storageManager->checkpoint(&clientContext, *target.catalog, *pageAllocator);
        }
        storageChangesByManager[target.storageManager] = targetHasChanges;
        hasChanges = targetHasChanges || hasChanges;
    }
    return hasChanges;
}

void Checkpointer::serializeCatalogAndMetadata(DatabaseHeader& databaseHeader,
    bool storageChanges) {
    // IMPORTANT: Always use the main database's catalog, not Catalog::Get()
    // which might return a graph's catalog if a default graph is set!
    const auto catalog = clientContext.getDatabase()->getCatalog();
    auto* dataFH = mainStorageManager->getDataFH();
    const bool useSnapshot = snapshotTS > 0;

    if (databaseHeader.catalogPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
        catalog->changedSinceLastCheckpoint() || hasStorageVersionUpgrade) {
        databaseHeader.updateCatalogPageRange(*dataFH->getPageManager(),
            useSnapshot ? serializeCatalogSnapshot(*catalog, *mainStorageManager) :
                          serializeCatalog(*catalog, *mainStorageManager));
    }
    if (databaseHeader.metadataPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
        storageChanges || catalog->changedSinceLastCheckpoint() ||
        dataFH->getPageManager()->changedSinceLastCheckpoint()) {
        databaseHeader.freeMetadataPageRange(*dataFH->getPageManager());
        databaseHeader.metadataPageRange =
            useSnapshot ? serializeMetadataSnapshot(*catalog, *mainStorageManager) :
                          serializeMetadata(*catalog, *mainStorageManager);
    }

    for (const auto& target : checkpointTargets) {
        if (target.storageManager == mainStorageManager) {
            continue;
        }
        auto graphHeader = *target.storageManager->getOrInitDatabaseHeader(clientContext);
        auto* graphDataFH = target.storageManager->getDataFH();
        const auto graphStorageChanges = storageChangesByManager.at(target.storageManager);
        if (graphHeader.catalogPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
            target.catalog->changedSinceLastCheckpoint() || hasStorageVersionUpgrade) {
            graphHeader.updateCatalogPageRange(*graphDataFH->getPageManager(),
                useSnapshot ? serializeCatalogSnapshot(*target.catalog, *target.storageManager) :
                              serializeCatalog(*target.catalog, *target.storageManager));
        }
        if (graphHeader.metadataPageRange.startPageIdx == common::INVALID_PAGE_IDX ||
            graphStorageChanges || target.catalog->changedSinceLastCheckpoint() ||
            graphDataFH->getPageManager()->changedSinceLastCheckpoint()) {
            graphHeader.freeMetadataPageRange(*graphDataFH->getPageManager());
            graphHeader.metadataPageRange =
                useSnapshot ? serializeMetadataSnapshot(*target.catalog, *target.storageManager) :
                              serializeMetadata(*target.catalog, *target.storageManager);
        }
        graphHeader.dataFileNumPages = graphDataFH->getNumPages();
        writeDatabaseHeaderToStorage(clientContext, graphHeader, *target.storageManager);
    }
}

void Checkpointer::writeDatabaseHeader(const DatabaseHeader& header) {
    writeDatabaseHeaderToStorage(clientContext, header, *mainStorageManager);
}

void Checkpointer::beforeWALRetirement(bool) {}

void Checkpointer::onWALRetired(bool) {}

void Checkpointer::beforeShadowRemoval() {}

void Checkpointer::beforeGraphShadowApply(StorageManager&) {}

void Checkpointer::beforeRollback() {}

void Checkpointer::logCheckpointAndApplyShadowPages(bool walRotated_) {
    auto& shadowFile = mainStorageManager->getShadowFile();
    shadowFile.flushAll(mainStorageManager->getOrInitDatabaseID(clientContext));
    // Newly allocated pages are written straight into the data file, not through the shadow file.
    // They must be durable before the CHECKPOINT record, since recovery then drops the WAL.
    mainStorageManager->getDataFH()->getFileInfo()->syncFile();
    auto* vfs = common::VirtualFileSystem::GetUnsafe(clientContext);
    vfs->syncParentDirectory(
        StorageUtils::getShadowFilePath(mainStorageManager->getDatabasePath()));
    auto& wal = mainStorageManager->getWAL();
    if (walRotated_) {
        wal.logAndFlushCheckpointToFrozen(&clientContext);
    } else {
        wal.logAndFlushCheckpoint(&clientContext);
    }
    mainStorageManager->applyShadowPagesAndPublish(clientContext);
    applyShadowPagesForPartitionChildren();
}

void Checkpointer::flushGraphShadowFiles() {
    const auto ownerDatabaseID = mainStorageManager->getOrInitDatabaseID(clientContext);
    for (const auto& target : checkpointTargets) {
        if (target.storageManager != mainStorageManager) {
            target.storageManager->getShadowFile().flushAll(ownerDatabaseID);
            target.storageManager->getDataFH()->getFileInfo()->syncFile();
        }
    }
}

void Checkpointer::applyGraphShadowPages() {
    for (const auto& target : checkpointTargets) {
        if (target.storageManager != mainStorageManager) {
            beforeGraphShadowApply(*target.storageManager);
            target.storageManager->applyShadowPagesAndPublish(clientContext);
        }
    }
}

// Partition children keep their own data files and shadow files but no WAL (the main database
// WAL stays the single logical WAL); their shadow pages are applied directly here.
void Checkpointer::applyShadowPagesForPartitionChildren() {
    if (isInMemory) {
        return;
    }
    auto* dbManager = main::DatabaseManager::Get(clientContext);
    if (dbManager == nullptr) {
        return;
    }
    for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
        auto& shadowFile = sm->getShadowFile();
        if (!shadowFile.hasShadowingFH()) {
            continue;
        }
        // Publish the child's staged primary-key index state together with its pages, as for
        // the main database (#1052).
        sm->applyShadowPagesAndPublish(clientContext);
        sm->getDataFH()->flushAllDirtyPagesInFrames();
    }
}

void Checkpointer::rollback() try {
    if (isInMemory) {
        return;
    }
    // A failed savepoint restore can leave a failed node group's bytes in a shadow page that
    // completed groups also own (see ShadowFile::recordSavepointRollbackFailure). Partition
    // children are not checkpoint targets; their shadow files are cleared below.
    std::string savepointRollbackFailures;
    for (const auto& target : checkpointTargets) {
        if (const auto& failure =
                target.storageManager->getShadowFile().getSavepointRollbackFailure()) {
            savepointRollbackFailures += (savepointRollbackFailures.empty() ? "" : "; ") + *failure;
        }
    }
    beforeRollback();
    // Any pages freed during the checkpoint are no longer freed
    for (const auto& target : checkpointTargets) {
        target.storageManager->rollbackCheckpoint(*target.catalog, &clientContext);
    }
    // Discard children's in-progress shadow pages so a later open cannot replay them.
    if (!isInMemory) {
        auto bufferManager = MemoryManager::Get(clientContext)->getBufferManager();
        for (auto* sm : main::DatabaseManager::Get(clientContext)
                            ->getPartitionStorageRegistry()
                            ->getAllManagers()) {
            if (sm->getShadowFile().hasShadowingFH()) {
                sm->getShadowFile().clear(*bufferManager);
            }
        }
    }
    // Move frozen records back into the active WAL. Otherwise a retry either leaves the frozen WAL
    // behind (to be replayed again over the retry's checkpoint) or overwrites it with a newer WAL.
    // This never throws: if the rename fails, the frozen WAL stays for recovery to replay.
    for (const auto& [storageManager, rotated] : walRotatedByManager) {
        if (rotated) {
            storageManager->getWAL().undoRotationForCheckpoint();
        }
    }
    if (!savepointRollbackFailures.empty()) {
        // Poisoned by the handler below: a retried checkpoint would apply those pages.
        throw common::RuntimeException(std::format(
            "a node group could not restore its shadow pages after a failed checkpoint: {}",
            savepointRollbackFailures));
    }
    releaseCheckpointLocks();
} catch (const std::exception& e) {
    // A half-undone checkpoint leaves page and WAL state that later writes must not build on.
    releaseCheckpointLocks();
    mainStorageManager->getWAL().poison(std::format("Checkpoint rollback failed: {}", e.what()));
    throw common::RuntimeException(std::format(
        "Checkpoint rollback failed; the database refuses further writes until restart. Original "
        "error: {}",
        e.what()));
} catch (...) {
    releaseCheckpointLocks();
    mainStorageManager->getWAL().poison("Checkpoint rollback failed: unknown exception");
    throw common::RuntimeException(
        "Checkpoint rollback failed; the database refuses further writes until restart. Original "
        "error: unknown exception");
}

bool Checkpointer::canAutoCheckpoint(const main::ClientContext& clientContext,
    const transaction::Transaction& transaction) {
    if (clientContext.isInMemory()) {
        return false;
    }
    if (!clientContext.getDBConfig()->autoCheckpoint) {
        return false;
    }
    if (transaction.isRecovery()) {
        // Recovery transactions are not allowed to trigger auto checkpoint.
        return false;
    }
    auto wal = &clientContext.getDatabase()->getStorageManager()->getWAL();
    const auto expectedSize = transaction.getLocalWAL().getSize() + wal->getFileSize();
    return expectedSize > clientContext.getDBConfig()->checkpointThreshold;
}

void Checkpointer::readCheckpoint(bool applyPartitionCheckpointShadows,
    std::optional<common::uuid> legacyCheckpointDatabaseID, bool checkpointBundle) {
    // IMPORTANT: Use the main database's storage manager, NOT StorageManager::Get() which
    // returns the graph's storage manager if a default graph exists!
    auto storageManager = clientContext.getDatabase()->getStorageManager();
    storageManager->initDataFileHandle(common::VirtualFileSystem::GetUnsafe(clientContext),
        &clientContext);
    if (!isInMemory && storageManager->getDataFH()->getNumPages() > 0) {
        readCheckpoint(&clientContext, clientContext.getDatabase()->getCatalog(), storageManager,
            applyPartitionCheckpointShadows, legacyCheckpointDatabaseID, checkpointBundle);
    }
    extension::ExtensionManager::Get(clientContext)->autoLoadLinkedExtensions(&clientContext);
}

void Checkpointer::readCheckpoint(main::ClientContext* context, catalog::Catalog* catalog,
    StorageManager* storageManager, bool applyPartitionCheckpointShadows,
    std::optional<common::uuid> legacyCheckpointDatabaseID, bool checkpointBundle) {
    auto fileInfo = storageManager->getDataFH()->getFileInfo();
    auto reader = std::make_unique<common::BufferedFileReader>(*fileInfo);
    common::Deserializer deSer(std::move(reader));
    auto currentHeader = std::make_unique<DatabaseHeader>(DatabaseHeader::deserialize(deSer));
    const auto numPages = storageManager->getDataFH()->getNumPages();
    validateCheckpointPageRange(currentHeader->catalogPageRange, numPages, "catalog");
    validateCheckpointPageRange(currentHeader->metadataPageRange, numPages, "metadata");
    if (currentHeader->dataFileNumPages != 0 && currentHeader->dataFileNumPages > numPages) {
        throw common::RuntimeException(std::format(
            "Cannot read checkpoint: header expects {} database pages, but the file has {} pages. "
            "The database may be checkpointing; please retry later.",
            currentHeader->dataFileNumPages, numPages));
    }
    // If the catalog page range is invalid, it means there is no catalog to read; thus, the
    // database is empty.
    if (currentHeader->catalogPageRange.startPageIdx != common::INVALID_PAGE_IDX) {
        deSer.getReader()->cast<common::BufferedFileReader>()->resetReadOffset(
            currentHeader->catalogPageRange.startPageIdx * common::LBUG_PAGE_SIZE);
        catalog->deserialize(deSer, currentHeader->hasGraphCatalogSet());
        auto* partitionRegistry = PartitionStorageRegistry::Get(context);
        partitionRegistry->openAllChildren(context, *catalog, applyPartitionCheckpointShadows);
        if (applyPartitionCheckpointShadows) {
            partitionRegistry->replayCheckpointShadows(context, legacyCheckpointDatabaseID,
                checkpointBundle);
        }
        deSer.getReader()->cast<common::BufferedFileReader>()->resetReadOffset(
            currentHeader->metadataPageRange.startPageIdx * common::LBUG_PAGE_SIZE);
        storageManager->deserialize(context, catalog, deSer);
        storageManager->getDataFH()->getPageManager()->deserialize(deSer);
        storageManager->getDataFH()->getPageManager()->reclaimTailPagesIfNeeded(
            currentHeader->dataFileNumPages);
    }
    storageManager->setDatabaseHeader(std::move(currentHeader));
}

} // namespace storage
} // namespace lbug
