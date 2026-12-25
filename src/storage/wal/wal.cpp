#include "storage/wal/wal.h"

#include <chrono>
#include <iostream>

#include "common/exception/runtime.h"
#include "common/file_system/file_info.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffered_file.h"
#include "common/serializer/in_mem_file_writer.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/db_config.h"
#include "storage/file_db_id_utils.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/wal/checksum_writer.h"
#include "storage/wal/local_wal.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace storage {

WAL::FrozenWALAdoptionGuard::FrozenWALAdoptionGuard(WAL& wal) : wal{wal} {
    std::unique_lock lck{wal.mtx};
    wal.adoptFrozenWAL = true;
}

WAL::FrozenWALAdoptionGuard::~FrozenWALAdoptionGuard() {
    std::unique_lock lck{wal.mtx};
    wal.adoptFrozenWAL = false;
}

WAL::WAL(const std::string& dbPath, bool readOnly, bool enableChecksums, VirtualFileSystem* vfs,
    StorageManager* storageManager)
    : walPath{StorageUtils::getWALFilePath(dbPath)},
      checkpointWalPath{StorageUtils::getCheckpointWALFilePath(dbPath)},
      pinnedCheckpointMarkerPath{StorageUtils::getPinnedCheckpointMarkerPath(dbPath)},
      inMemory{main::DBConfig::isDBPathInMemory(dbPath)}, readOnly{readOnly}, vfs{vfs},
      storageManager{storageManager}, enableChecksums(enableChecksums) {}

WAL::~WAL() {
    stopBackgroundSync();
}

void WAL::logCommittedWAL(LocalWAL& localWAL, main::ClientContext* context,
    uint64_t& commitSequence, uint64_t* blockStart) {
    DASSERT(!readOnly);
    commitSequence = 0;
    if (inMemory || localWAL.getSize() == 0) {
        return; // No need to log empty WAL.
    }
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    initWriter(context);
#ifdef __SINGLE_THREADED__
    const auto syncInBackground = false;
#else
    const auto syncInBackground = context->getDBConfig()->asynchronousCommit;
#endif
    if (syncInBackground) {
        // Starting the thread can fail, which must fail the commit before its records are written.
        startBackgroundSyncNoLock();
    }
    if (blockStart != nullptr) {
        // No checksum entry is open between records, so the writer's size is the file offset of
        // the block's first record, the offset WALReplayer::dryReplay reads back for it.
        *blockStart = serializer->getWriter()->getSize();
    }
    writeOrFailNoLock([&] { localWAL.inMemWriter->flush(*serializer->getWriter()); });
    DASSERT(blockStart == nullptr ||
            serializer->getWriter()->getSize() == *blockStart + localWAL.getSize());
    commitSequence = ++appendedCommitSequence;
    if (syncInBackground) {
        writeOrFailNoLock([&] { serializer->getWriter()->flush(); });
        // The thread waits for work only while every commit is synced, so only the first commit
        // after that has to wake it.
        if (appendedCommitSequence == durableCommitSequence + 1) {
            backgroundSyncCV.notify_one();
        }
        return;
    }
    waitForDurabilityNoLock(commitSequence, lck);
}

// Holds the WAL lock across the sync, like the CHECKPOINT record: this runs only after a failure.
void WAL::logAbort(uint64_t abortedBlockStart) {
    DASSERT(!readOnly);
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    // The aborted transaction counts as an active writer until it is rolled back, and a
    // checkpoint rotates or retires the WAL only once no writer is active, so the file holding its
    // COMMIT is still the open one: dryReplay matches an ABORT only within one file.
    if (serializer == nullptr || abortedBlockStart >= serializer->getWriter()->getSize()) {
        throw RuntimeException(
            "Cannot log an ABORT record: the WAL file holding its COMMIT is no longer open.");
    }
    addNewWALRecordNoLock(AbortRecord{abortedBlockStart});
    flushAndSyncNoLock();
}

void WAL::syncCommits() {
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    waitForDurabilityNoLock(appendedCommitSequence, lck);
}

void WAL::setBackgroundSyncInterval(std::chrono::milliseconds interval) {
    std::unique_lock lck{mtx};
    backgroundSyncInterval = interval;
    backgroundSyncCV.notify_one();
}

std::chrono::milliseconds WAL::getBackgroundSyncInterval() {
    std::unique_lock lck{mtx};
    return backgroundSyncInterval;
}

void WAL::logAndFlushCheckpoint(main::ClientContext* context) {
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    removePinnedCheckpointMarkerNoLock(context);
    initWriter(context);
    CheckpointRecord walRecord{CHECKPOINT_BUNDLE_FORMAT_VERSION};
    checkpointRecordMayExist = true;
    addNewWALRecordNoLock(walRecord);
    flushAndSyncNoLock();
}

bool WAL::rotateForCheckpoint(main::ClientContext* /*context*/) {
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    if (inMemory) {
        return false;
    }
    if (adoptFrozenWAL) {
        // The frozen WAL on disk becomes this checkpoint's frozen WAL. The active WAL, if any,
        // holds later records that recovery replays after this checkpoint, so it is left alone.
        // The adopted file normally holds no CHECKPOINT record yet (it may inherit mid-file
        // ones from pinned checkpoints; recovery replays the suffix after the last one), so any
        // state tracking whether the frozen WAL holds one must read "no" here, as it does
        // after a fresh rotation.
        adoptFrozenWAL = false;
        return true;
    }
    if (vfs->fileOrPathExists(checkpointWalPath)) {
        throw RuntimeException(
            "Cannot checkpoint: the frozen WAL of an earlier checkpoint is still "
            "pending. Reopen the database to recover it.");
    }
    if (!serializer && !vfs->fileOrPathExists(walPath)) {
        return false;
    }
    waitForSyncInProgressNoLock(lck);
    throwIfPoisonedNoLock();
    if (serializer) {
        flushAndSyncNoLock();
        durableCommitSequence = appendedCommitSequence;
        groupCommitCV.notify_all();
        fileInfo.reset();
        serializer.reset();
    }
    bool renamed = false;
    try {
        vfs->renameFile(walPath, checkpointWalPath);
        renamed = true;
        activeWALDirectorySynced = false;
        frozenWALHasCheckpointRecord = false;
        checkpointRecordMayExist = false;
        vfs->syncParentDirectory(checkpointWalPath);
    } catch (const std::exception& e) {
        if (!renamed) {
            try {
                renamed =
                    vfs->fileOrPathExists(checkpointWalPath) || !vfs->fileOrPathExists(walPath);
            } catch (...) {
                renamed = true;
            }
        }
        if (renamed) {
            activeWALDirectorySynced = false;
            frozenWALHasCheckpointRecord = false;
            checkpointRecordMayExist = false;
            poisonNoLock(std::string{"WAL rotation failed: "} + e.what());
            throw RuntimeException(
                "WAL rotation may have reached storage; database is in a panic state and refuses "
                "further writes until restart. Original error: " +
                std::string{e.what()});
        }
        throw;
    } catch (...) {
        activeWALDirectorySynced = false;
        frozenWALHasCheckpointRecord = false;
        checkpointRecordMayExist = false;
        poisonNoLock("WAL rotation failed: unknown exception");
        throw RuntimeException(
            "WAL rotation may have reached storage; database is in a panic state and refuses "
            "further writes until restart. Original error: unknown exception");
    }
    return true;
}

void WAL::undoRotationForCheckpoint() noexcept {
    std::unique_lock lck{mtx};
    if (inMemory || frozenWALHasCheckpointRecord || serializer) {
        return;
    }
    // The checkpoint holds the write gate from rotation until rollback, so nothing can have
    // written a new active WAL in the meantime. If the rename is not possible, keep the frozen
    // WAL: recovery replays it, and rotateForCheckpoint() refuses to overwrite it.
    try {
        if (vfs->fileOrPathExists(walPath) || !vfs->fileOrPathExists(checkpointWalPath)) {
            return;
        }
        vfs->renameFile(checkpointWalPath, walPath);
        activeWALDirectorySynced = false;
        vfs->syncParentDirectory(walPath);
    } catch (const std::exception& e) {
        poisonNoLock(
            std::string{"WAL rotation rollback failed; frozen WAL left for recovery: "} + e.what());
    } catch (...) {
        poisonNoLock(
            "WAL rotation rollback failed; frozen WAL left for recovery: unknown exception");
    }
}

void WAL::logAndFlushCheckpointToFrozen(main::ClientContext* context) {
    {
        std::unique_lock lck{mtx};
        throwIfPoisonedNoLock();
    }
    auto frozenFileInfo = vfs->openFile(checkpointWalPath,
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    {
        // From here on, the CHECKPOINT record may reach the frozen WAL.
        std::unique_lock lck{mtx};
        frozenWALHasCheckpointRecord = true;
        checkpointRecordMayExist = true;
    }

    std::shared_ptr<Writer> writer = std::make_shared<BufferedFileWriter>(*frozenFileInfo);
    auto& bufferedWriter = writer->cast<BufferedFileWriter>();
    if (enableChecksums) {
        writer = std::make_shared<ChecksumWriter>(std::move(writer), *MemoryManager::Get(*context));
    }
    auto frozenSerializer = std::make_unique<Serializer>(std::move(writer));
    bufferedWriter.setFileOffset(frozenFileInfo->getFileSize());

    // The frozen WAL has its own writer, written without holding the lock.
    try {
        CheckpointRecord walRecord{CHECKPOINT_BUNDLE_FORMAT_VERSION};
        frozenSerializer->getWriter()->onObjectBegin();
        WALRecord::serializeWithLength(*frozenSerializer, walRecord);
        frozenSerializer->getWriter()->onObjectEnd();
        frozenSerializer->getWriter()->flush();
    } catch (...) {
        std::unique_lock lck{mtx};
        failNoLock("write");
    }
    try {
        frozenSerializer->getWriter()->sync();
    } catch (...) {
        std::unique_lock lck{mtx};
        failNoLock("sync");
    }
}

void WAL::clearFrozenWAL() {
    std::unique_lock lck{mtx};
    vfs->removeFileIfExists(checkpointWalPath);
    frozenWALHasCheckpointRecord = false;
    checkpointRecordMayExist = false;
}

void WAL::retireFrozenWAL() {
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
    retireFileNoLock(checkpointWalPath, "Frozen");
    frozenWALHasCheckpointRecord = false;
    checkpointRecordMayExist = false;
}

void WAL::retireActiveWAL() {
    std::unique_lock lck{mtx};
    waitForSyncInProgressNoLock(lck);
    throwIfPoisonedNoLock();
    fileInfo.reset();
    serializer.reset();
    retireFileNoLock(walPath, "Active");
    activeWALDirectorySynced = false;
    checkpointRecordMayExist = false;
    durableCommitSequence = appendedCommitSequence;
    syncInProgress = false;
    groupCommitCV.notify_all();
}

void WAL::retireFileNoLock(const std::string& path, const char* walName) {
    try {
        if (vfs->fileOrPathExists(path)) {
            auto retiredFileInfo =
                vfs->openFile(path, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE));
            retiredFileInfo->truncate(0);
            retiredFileInfo->syncFile();
            retiredFileInfo.reset();
            vfs->removeFileIfExists(path);
            vfs->syncParentDirectory(path);
        }
    } catch (const std::exception& e) {
        poisonNoLock(std::string{walName} + " WAL retirement failed: " + e.what());
        throw RuntimeException(std::string{walName} +
                               " WAL retirement failed; database is in a panic state and refuses "
                               "further writes until restart. Correct persistent filesystem "
                               "errors before reopening. Original error: " +
                               e.what());
    } catch (...) {
        poisonNoLock(std::string{walName} + " WAL retirement failed: unknown exception");
        throw RuntimeException(std::string{walName} +
                               " WAL retirement failed; database is in a panic state and refuses "
                               "further writes until restart. Correct persistent filesystem "
                               "errors before reopening. Original error: unknown exception");
    }
}

void WAL::reset() {
    std::unique_lock lck{mtx};
    waitForSyncInProgressNoLock(lck);
    durableCommitSequence = appendedCommitSequence;
    syncInProgress = false;
    groupCommitCV.notify_all();
    fileInfo.reset();
    serializer.reset();
    vfs->removeFileIfExists(walPath);
    activeWALDirectorySynced = false;
    checkpointRecordMayExist = false;
}

void WAL::waitForDurabilityNoLock(uint64_t commitSequence, std::unique_lock<std::mutex>& lck) {
    while (durableCommitSequence < commitSequence) {
        throwIfPoisonedNoLock();
        if (syncInProgress) {
            groupCommitCV.wait(lck);
            continue;
        }
        syncInProgress = true;
        try {
            // Another thread can poison the WAL while this one syncs unlocked (a failed ABORT
            // record write, for one), which discards the buffered records; they must not count as
            // durable.
            while (!poisoned && durableCommitSequence < appendedCommitSequence) {
                syncOnceNoLock(lck);
            }
        } catch (...) {
            // Syncing for the group, this thread also writes the commits appended after its own.
            // When that fails, its own commit is durable already, so it still succeeds. Every
            // failure here has poisoned the WAL, which reset syncInProgress and woke the waiters.
            if (durableCommitSequence >= commitSequence) {
                return;
            }
            throw;
        }
        syncInProgress = false;
        groupCommitCV.notify_all();
    }
}

void WAL::syncOnceNoLock(std::unique_lock<std::mutex>& lck) {
    const auto targetSequence = appendedCommitSequence;
    const auto syncParentDirectory = !activeWALDirectorySynced;
    writeOrFailNoLock([&] { serializer->getWriter()->flush(); });
    auto* fileToSync = fileInfo.get();
    lck.unlock();
    try {
        fileToSync->syncFile();
        if (syncParentDirectory) {
            vfs->syncParentDirectory(walPath);
        }
    } catch (...) {
        lck.lock();
        failNoLock("sync");
    }
    lck.lock();
    if (syncParentDirectory) {
        activeWALDirectorySynced = true;
    }
    durableCommitSequence = targetSequence;
    groupCommitCV.notify_all();
}

void WAL::waitForSyncInProgressNoLock(std::unique_lock<std::mutex>& lck) {
    groupCommitCV.wait(lck, [&]() { return !syncInProgress; });
}

void WAL::startBackgroundSyncNoLock() {
    if (!backgroundSyncThread.joinable()) {
        backgroundSyncThread = std::thread([this] { runBackgroundSync(); });
    }
}

// Lets later commits join the sync.
void WAL::waitForSyncIntervalNoLock(std::unique_lock<std::mutex>& lck) {
    const auto start = std::chrono::steady_clock::now();
    while (!stopBackgroundSyncRequested &&
           std::chrono::steady_clock::now() < start + backgroundSyncInterval) {
        backgroundSyncCV.wait_until(lck, start + backgroundSyncInterval);
    }
}

void WAL::runBackgroundSync() {
    std::unique_lock lck{mtx};
    const auto hasWork = [&]() {
        return !poisoned && durableCommitSequence < appendedCommitSequence;
    };
    while (true) {
        backgroundSyncCV.wait(lck, [&]() { return stopBackgroundSyncRequested || hasWork(); });
        waitForSyncIntervalNoLock(lck);
        waitForSyncInProgressNoLock(lck);
        if (hasWork()) {
            syncInProgress = true;
            try {
                syncOnceNoLock(lck);
            } catch (const std::exception& e) {
                // The WAL is poisoned, so the next write reports it; closing has no next write.
                std::cerr << "Warning: syncing asynchronous commits failed, a power loss can lose "
                             "the last ones: "
                          << e.what() << std::endl;
            }
            syncInProgress = false;
            groupCommitCV.notify_all();
        }
        // Commits that arrived during the sync still need one before closing.
        if (stopBackgroundSyncRequested && !hasWork()) {
            return;
        }
    }
}

void WAL::stopBackgroundSync() {
    {
        std::unique_lock lck{mtx};
        stopBackgroundSyncRequested = true;
    }
    backgroundSyncCV.notify_one();
    if (backgroundSyncThread.joinable()) {
        backgroundSyncThread.join();
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): semantically non-const function.
void WAL::flushAndSyncNoLock() {
    writeOrFailNoLock([&] { serializer->getWriter()->flush(); });
    try {
        serializer->getWriter()->sync();
        if (!activeWALDirectorySynced) {
            vfs->syncParentDirectory(walPath);
            activeWALDirectorySynced = true;
        }
    } catch (...) {
        failNoLock("sync");
    }
}

void WAL::failNoLock(std::string_view operation) {
    std::string error = "unknown exception";
    try {
        throw;
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) { // NOLINT(bugprone-empty-catch): the message stays "unknown exception".
    }
    poisonNoLock(std::format("WAL {} failed: {}", operation, error));
    throw RuntimeException(std::format("WAL {} failed; database is in a panic state and refuses "
                                       "further writes until restart. Original error: {}",
        operation, error));
}

uint64_t WAL::getFileSize() {
    std::unique_lock lck{mtx};
    if (!serializer) {
        if (inMemory || !vfs->fileOrPathExists(walPath)) {
            return 0;
        }
        return vfs->openFile(walPath, FileOpenFlags(FileFlags::READ_ONLY))->getFileSize();
    }
    return serializer->getWriter()->getSize();
}

uint64_t WAL::getFrozenWALFileSize() {
    std::unique_lock lck{mtx};
    if (inMemory || !vfs->fileOrPathExists(checkpointWalPath)) {
        return 0;
    }
    return vfs->openFile(checkpointWalPath, FileOpenFlags(FileFlags::READ_ONLY))->getFileSize();
}

bool WAL::mayHaveCheckpointRecord() {
    std::unique_lock lck{mtx};
    return checkpointRecordMayExist;
}

bool WAL::isPoisoned() {
    std::unique_lock lck{mtx};
    return poisoned;
}

void WAL::writePinnedCheckpointMarker(main::ClientContext* context) {
    std::unique_lock lck{mtx};
    auto markerFile = vfs->openFile(pinnedCheckpointMarkerPath,
        FileOpenFlags(FileFlags::WRITE | FileFlags::CREATE_IF_NOT_EXISTS), context);
    const uint8_t applied = StorageUtils::PINNED_CHECKPOINT_MARKER_APPLIED;
    markerFile->writeFile(&applied, 1, 0);
    markerFile->truncate(1);
    markerFile->syncFile();
    markerFile.reset();
    vfs->syncParentDirectory(pinnedCheckpointMarkerPath);
}

void WAL::removePinnedCheckpointMarker(main::ClientContext* context) {
    std::unique_lock lck{mtx};
    removePinnedCheckpointMarkerNoLock(context);
}

void WAL::removePinnedCheckpointMarkerNoLock(main::ClientContext* context) {
    if (!vfs->fileOrPathExists(pinnedCheckpointMarkerPath, context)) {
        return;
    }
    vfs->removeFileIfExists(pinnedCheckpointMarkerPath, context);
    vfs->syncParentDirectory(pinnedCheckpointMarkerPath);
}

void WAL::throwIfPoisoned() {
    std::unique_lock lck{mtx};
    throwIfPoisonedNoLock();
}

void WAL::poison(const std::string& reason) {
    std::unique_lock lck{mtx};
    poisonNoLock(reason);
}

void WAL::throwIfPoisonedNoLock() const {
    if (!poisoned) {
        return;
    }
    throw RuntimeException("WAL is in a panic state and refuses further writes until restart. "
                           "Original error: " +
                           poisonReason);
}

void WAL::poisonNoLock(const std::string& reason) {
    if (poisoned) {
        return;
    }
    poisoned = true;
    poisonReason = reason;
    // The records still buffered belong to commits that now fail (each waiting commit throws once
    // the WAL is poisoned), so they must not reach the file later, e.g. when the WAL is closed.
    if (const auto writer = fileWriter.lock()) {
        writer->discardBuffer();
    }
    syncInProgress = false;
    groupCommitCV.notify_all();
}

void WAL::writeHeader(main::ClientContext& context) {
    serializer->getWriter()->onObjectBegin();
    auto* owner =
        storageManager == nullptr ? context.getDatabase()->getStorageManager() : storageManager;
    FileDBIDUtils::writeDatabaseID(*serializer, owner->getOrInitDatabaseID(context));
    serializer->write(enableChecksums);
    serializer->getWriter()->onObjectEnd();
}

void WAL::initWriter(main::ClientContext* context) {
    if (serializer) {
        return;
    }
    fileInfo = vfs->openFile(walPath,
        FileOpenFlags(FileFlags::CREATE_IF_NOT_EXISTS | FileFlags::READ_ONLY | FileFlags::WRITE),
        context);

    auto bufferedWriter = std::make_shared<BufferedFileWriter>(*fileInfo);
    fileWriter = bufferedWriter;
    std::shared_ptr<Writer> writer = bufferedWriter;
    if (enableChecksums) {
        writer = std::make_shared<ChecksumWriter>(std::move(writer), *MemoryManager::Get(*context));
    }
    serializer = std::make_unique<Serializer>(std::move(writer));

    // Write the databaseID at the start of the WAL if needed
    // This is used to ensure that when replaying the WAL matches the database
    // The header fits in the new writer's empty buffer, so writing it cannot fail.
    if (fileInfo->getFileSize() == 0) {
        writeHeader(*context);
    }

    // WAL should always be APPEND only. We don't want to overwrite the file as it may still
    // contain records not replayed. This can happen if checkpoint is not triggered before the
    // Database is closed last time.
    bufferedWriter->setFileOffset(fileInfo->getFileSize());
}

// NOLINTNEXTLINE(readability-make-member-function-const): semantically non-const function.
void WAL::addNewWALRecordNoLock(const WALRecord& walRecord) {
    DASSERT(walRecord.type != WALRecordType::INVALID_RECORD);
    DASSERT(!inMemory);
    DASSERT(serializer != nullptr);
    // A record can reach the file before the flush: the writer flushes whenever its buffer fills.
    writeOrFailNoLock([&] {
        serializer->getWriter()->onObjectBegin();
        WALRecord::serializeWithLength(*serializer, walRecord);
        serializer->getWriter()->onObjectEnd();
    });
}

WAL* WAL::Get(const main::ClientContext& context) {
    DASSERT(context.getDatabase() && context.getDatabase()->getStorageManager());
    return &context.getDatabase()->getStorageManager()->getWAL();
}

} // namespace storage
} // namespace lbug
