#pragma once

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "storage/wal/wal_record.h"

namespace lbug {
namespace common {
class BufferedFileWriter;
class VirtualFileSystem;
} // namespace common

namespace storage {
class LocalWAL;
class StorageManager;
class WAL {
public:
    static constexpr uint64_t CHECKPOINT_BUNDLE_FORMAT_VERSION = 2;

    // Recovery only: adopt the frozen WAL for one checkpoint, clearing the request on exit even
    // if the checkpoint fails before rotation.
    class FrozenWALAdoptionGuard {
    public:
        explicit FrozenWALAdoptionGuard(WAL& wal);
        ~FrozenWALAdoptionGuard();

        FrozenWALAdoptionGuard(const FrozenWALAdoptionGuard&) = delete;
        FrozenWALAdoptionGuard& operator=(const FrozenWALAdoptionGuard&) = delete;

    private:
        WAL& wal;
    };

    WAL(const std::string& dbPath, bool readOnly, bool enableChecksums,
        common::VirtualFileSystem* vfs, StorageManager* storageManager = nullptr);
    ~WAL();

    // blockStart, if given, receives the WAL offset where the transaction's records begin.
    void logCommittedWAL(LocalWAL& localWAL, main::ClientContext* context, uint64_t& commitSequence,
        uint64_t* blockStart = nullptr);
    // Logs and syncs that the transaction whose records begin at abortedBlockStart was not
    // applied after its COMMIT record became durable, so recovery skips it. Throws when no WAL
    // file is open or the offset lies past its end: recovery matches an ABORT only within the
    // file of its COMMIT.
    void logAbort(uint64_t abortedBlockStart);
    // Waits until every commit appended so far is synced, also the asynchronous ones.
    void syncCommits();
    // Also applies to a background sync that is already waiting.
    void setBackgroundSyncInterval(std::chrono::milliseconds interval);
    std::chrono::milliseconds getBackgroundSyncInterval();
    // Removes the pinned-checkpoint marker first, so it never vouches for a record whose shadow is
    // not applied yet.
    void logAndFlushCheckpoint(main::ClientContext* context);

    // Renames the active WAL to the frozen checkpoint WAL. Returns false if there is nothing to
    // rotate. Throws if a frozen WAL from an earlier checkpoint is still on disk, since
    // overwriting it would drop records that recovery still needs.
    bool rotateForCheckpoint(main::ClientContext* context);
    void logAndFlushCheckpointToFrozen(main::ClientContext* context);
    // Undoes rotateForCheckpoint() for a checkpoint that failed before its CHECKPOINT record was
    // written, so the records it froze become part of the active WAL again. Never throws; on
    // failure the frozen WAL is left for recovery and the WAL is poisoned.
    void undoRotationForCheckpoint() noexcept;
    void clearFrozenWAL();
    void retireFrozenWAL();
    void retireActiveWAL();

    // Reset the WAL writer to nullptr, and remove the WAL file if it exists.
    void reset();

    uint64_t getFileSize();
    // On-disk size of the frozen checkpoint WAL, or 0 when absent/in-memory. Pinned-byte
    // source for WAL pin observability alongside getFileSize() (active).
    uint64_t getFrozenWALFileSize();
    bool mayHaveCheckpointRecord();
    bool isPoisoned();
    // See StorageUtils::getPinnedCheckpointMarkerPath.
    void writePinnedCheckpointMarker(main::ClientContext* context);
    void removePinnedCheckpointMarker(main::ClientContext* context);
    void throwIfPoisoned();
    void poison(const std::string& reason);

    static WAL* Get(const main::ClientContext& context);

private:
    void initWriter(main::ClientContext* context);
    void addNewWALRecordNoLock(const WALRecord& walRecord);
    void retireFileNoLock(const std::string& path, const char* walName);
    void throwIfPoisonedNoLock() const;
    void poisonNoLock(const std::string& reason);
    // Poisons the WAL and throws; call only from a catch block. A failed write can leave the WAL
    // ending in part of a record, which later appends would follow, so writes are refused until a
    // restart, whose recovery drops that tail.
    [[noreturn]] void failNoLock(std::string_view operation);
    // Every record append and flush goes through here, so none can fail without poisoning the WAL.
    template<typename Fn>
    void writeOrFailNoLock(Fn&& write) {
        try {
            write();
        } catch (...) {
            failNoLock("write");
        }
    }
    void waitForDurabilityNoLock(uint64_t commitSequence, std::unique_lock<std::mutex>& lck);
    // Syncs the commits appended so far; releases the lock during the sync.
    void syncOnceNoLock(std::unique_lock<std::mutex>& lck);
    // The background thread syncs without being an active writer, so whoever closes the WAL file
    // must first wait for that sync.
    void waitForSyncInProgressNoLock(std::unique_lock<std::mutex>& lck);
    void startBackgroundSyncNoLock();
    void waitForSyncIntervalNoLock(std::unique_lock<std::mutex>& lck);
    void runBackgroundSync();
    void stopBackgroundSync();
    void flushAndSyncNoLock();
    void writeHeader(main::ClientContext& context);
    void removePinnedCheckpointMarkerNoLock(main::ClientContext* context);

private:
    std::mutex mtx;
    std::string walPath;
    std::string checkpointWalPath;
    std::string pinnedCheckpointMarkerPath;
    bool inMemory;
    [[maybe_unused]] bool readOnly;
    common::VirtualFileSystem* vfs;
    StorageManager* storageManager;
    std::unique_ptr<common::FileInfo> fileInfo;
    std::condition_variable groupCommitCV;
    uint64_t appendedCommitSequence = 0;
    uint64_t durableCommitSequence = 0;
    bool adoptFrozenWAL = false;
    bool syncInProgress = false;
    bool activeWALDirectorySynced = false;
    bool poisoned = false;
    std::string poisonReason;
    // Set before serializing a CHECKPOINT record because a failed sync has an ambiguous outcome.
    bool frozenWALHasCheckpointRecord = false;
    bool checkpointRecordMayExist = false;

    // Since most writes to the shared WAL will be flushing local WAL (which has its own checksums),
    // these writes can go through the normal writer. We do still need a checksum writer though for
    // writing COMMIT/CHECKPOINT records
    std::unique_ptr<common::Serializer> serializer;
    // The file writer under serializer (the checksum writer wraps it when checksums are on).
    std::weak_ptr<common::BufferedFileWriter> fileWriter;
    bool enableChecksums;

    std::condition_variable backgroundSyncCV;
    std::thread backgroundSyncThread;
    std::chrono::milliseconds backgroundSyncInterval{200};
    bool stopBackgroundSyncRequested = false;
};

} // namespace storage
} // namespace lbug
