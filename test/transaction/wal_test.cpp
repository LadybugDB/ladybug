#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "api_test/api_test.h"
#include "binder/ddl/bound_alter_info.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/checksum.h"
#include "common/exception/buffer_manager.h"
#include "common/exception/io.h"
#include "common/exception/runtime.h"
#include "common/exception/storage.h"
#include "common/file_system/local_file_system.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "gmock/gmock.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/storage_utils.h"
#include "storage/wal/local_wal.h"
#include "storage/wal/record/alter_table_entry_record.h"
#include "storage/wal/wal.h"
#include "storage/wal/wal_record.h"
#include <format>

using namespace lbug::common;
using namespace lbug::testing;
using namespace lbug::transaction;

class WalTest : public ApiTest {
protected:
    void SetUp() override {
        ApiTest::SetUp();
        // Most of these tests are checking if partial recovery works correctly
        systemConfig->throwOnWalReplayFailure = false;
    }

    void testStrayWALFile(const std::function<void()>& setupNewDBFunc);
    void setupChecksumMismatchTest(std::function<void(std::ofstream&)> corruptFunc);
    void expectChecksumSettingError();
    void expectOpenFailsOnWALRead(const std::string& walPath, uint64_t failOffset);
};

class FailingSyncFileSystem final : public FileSystem, public DirectorySyncFileSystem {
public:
    explicit FailingSyncFileSystem(bool failSync, bool handleWALFiles = false)
        : failSync{failSync}, handleWALFiles{handleWALFiles} {}

    void setFailSync(bool fail) {
        std::unique_lock lck{mtx};
        failSync = fail;
    }

    void setFailRemove(bool fail) {
        std::unique_lock lck{mtx};
        failRemove = fail;
    }

    void setFailAfterRename(bool fail) {
        std::unique_lock lck{mtx};
        failAfterRename = fail;
    }

    void setFailDirectorySync(bool fail) {
        std::unique_lock lck{mtx};
        failDirectorySync = fail;
    }

    void setFailWrite(bool fail) {
        std::unique_lock lck{mtx};
        failWrite = fail;
    }

    // The next sync waits for releaseSync(), so a test can act while a commit is being synced.
    void blockNextSync() {
        std::unique_lock lck{mtx};
        blockSync = true;
    }

    void waitForBlockedSync() const {
        std::unique_lock lck{mtx};
        syncCV.wait(lck, [&] { return syncBlocked; });
    }

    void releaseSync() {
        std::unique_lock lck{mtx};
        blockSync = false;
        syncCV.notify_all();
    }

    uint64_t getSyncCount() const {
        std::unique_lock lck{mtx};
        return syncCount;
    }

    uint64_t getFileSize(const std::string& path) const {
        std::unique_lock lck{mtx};
        const auto file = files.find(path);
        return file == files.end() ? 0 : file->second.size();
    }

    bool canHandleFile(const std::string_view path) const override {
        return path.starts_with("failing-sync://") ||
               (handleWALFiles && path.find(".wal") != std::string_view::npos);
    }

    std::unique_ptr<FileInfo> openFile(const std::string& path, FileOpenFlags flags,
        lbug::main::ClientContext* /*context*/ = nullptr) override {
        std::unique_lock lck{mtx};
        if (flags.flags & FileFlags::CREATE_IF_NOT_EXISTS) {
            files.try_emplace(path);
        }
        return std::make_unique<FileInfo>(path, this);
    }

    std::vector<std::string> glob(lbug::main::ClientContext* /*context*/,
        const std::string& path) const override {
        std::unique_lock lck{mtx};
        return files.contains(path) ? std::vector<std::string>{path} : std::vector<std::string>{};
    }

    void renameFile(const std::string& from, const std::string& to) override {
        std::unique_lock lck{mtx};
        files[to] = std::move(files[from]);
        files.erase(from);
        if (failAfterRename) {
            throw IOException{"Injected failure after WAL rename."};
        }
    }

    void removeFileIfExists(const std::string& path,
        const lbug::main::ClientContext* /*context*/ = nullptr) override {
        std::unique_lock lck{mtx};
        removeAttemptPath = path;
        if (syncedAfterTruncatePath == path) {
            removalAttemptAfterSyncPath = path;
        }
        if (failRemove) {
            throw IOException{"Injected WAL removal failure."};
        }
        files.erase(path);
    }

    bool fileOrPathExists(const std::string& path,
        lbug::main::ClientContext* /*context*/ = nullptr) override {
        std::unique_lock lck{mtx};
        return files.contains(path);
    }

    std::string expandPath(lbug::main::ClientContext* /*context*/,
        const std::string& path) const override {
        return path;
    }

    void syncFile(const FileInfo& fileInfo) const override {
        std::unique_lock lck{mtx};
        syncCount++;
        if (blockSync) {
            syncBlocked = true;
            syncCV.notify_all();
            syncCV.wait(lck, [&] { return !blockSync; });
            syncBlocked = false;
        }
        if (failSync) {
            throw IOException{"Injected WAL sync failure."};
        }
        if (truncatedPath == fileInfo.path) {
            syncedAfterTruncatePath = fileInfo.path;
        }
    }

    void syncParentDirectory(const std::string& path) const override {
        std::unique_lock lck{mtx};
        parentDirectorySyncCount++;
        parentDirectorySyncPath = path;
        if (failDirectorySync) {
            throw IOException{"Injected parent-directory sync failure."};
        }
    }

    uint64_t getParentDirectorySyncCount() const {
        std::unique_lock lck{mtx};
        return parentDirectorySyncCount;
    }

    bool wasParentDirectorySynced(const std::string& path) const {
        std::unique_lock lck{mtx};
        return parentDirectorySyncPath == path;
    }

    bool wasSyncedAfterTruncate(const std::string& path) const {
        std::unique_lock lck{mtx};
        return truncatedPath == path && syncedAfterTruncatePath == path;
    }

    bool wasRemovalAttempted(const std::string& path) const {
        std::unique_lock lck{mtx};
        return removeAttemptPath == path && removalAttemptAfterSyncPath == path;
    }

protected:
    void readFromFile(FileInfo& fileInfo, void* buffer, uint64_t numBytes,
        uint64_t position) const override {
        std::unique_lock lck{mtx};
        const auto& file = files.at(fileInfo.path);
        memcpy(buffer, file.data() + position, numBytes);
    }

    int64_t readFile(FileInfo& /*fileInfo*/, void* /*buf*/, size_t /*numBytes*/) const override {
        UNREACHABLE_CODE;
    }

    void writeFile(FileInfo& fileInfo, const uint8_t* buffer, uint64_t numBytes,
        uint64_t offset) const override {
        std::unique_lock lck{mtx};
        if (failWrite) {
            throw IOException{"Injected WAL write failure."};
        }
        auto& file = files[fileInfo.path];
        if (file.size() < offset + numBytes) {
            file.resize(offset + numBytes);
        }
        memcpy(file.data() + offset, buffer, numBytes);
    }

    int64_t seek(FileInfo& /*fileInfo*/, uint64_t /*offset*/, int /*whence*/) const override {
        UNREACHABLE_CODE;
    }

    void truncate(FileInfo& fileInfo, uint64_t size) const override {
        std::unique_lock lck{mtx};
        files[fileInfo.path].resize(size);
        truncatedPath = fileInfo.path;
        syncedAfterTruncatePath.clear();
    }

    uint64_t getFileSize(const FileInfo& fileInfo) const override {
        std::unique_lock lck{mtx};
        const auto file = files.find(fileInfo.path);
        return file == files.end() ? 0 : file->second.size();
    }

private:
    bool failSync;
    const bool handleWALFiles;
    bool failRemove = false;
    bool failAfterRename = false;
    bool failDirectorySync = false;
    bool failWrite = false;
    bool blockSync = false;
    mutable bool syncBlocked = false;
    mutable uint64_t syncCount = 0;
    mutable std::condition_variable syncCV;
    mutable uint64_t parentDirectorySyncCount = 0;
    mutable std::string parentDirectorySyncPath;
    mutable std::string truncatedPath;
    mutable std::string syncedAfterTruncatePath;
    std::string removeAttemptPath;
    std::string removalAttemptAfterSyncPath;
    mutable std::mutex mtx;
    mutable std::unordered_map<std::string, std::vector<uint8_t>> files;
};

TEST_F(WalTest, WALSyncFailurePoisonsWALAndReturnsAllocatedCommitSequence) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(true /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();

    uint64_t walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 1);

    failingFSPtr->setFailSync(false);
    lbug::storage::LocalWAL secondLocalWAL(
        *lbug::storage::MemoryManager::Get(*conn->getClientContext()), false /* enableChecksums */);
    secondLocalWAL.logLoadExtension("" /* main */, "dummy2");
    secondLocalWAL.logCommit();

    walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(secondLocalWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 0);
}

#ifndef __SINGLE_THREADED__
static std::unique_ptr<lbug::storage::LocalWAL> committedLocalWAL(
    lbug::main::ClientContext* context, const std::string& extensionPath) {
    auto localWAL = std::make_unique<lbug::storage::LocalWAL>(
        *lbug::storage::MemoryManager::Get(*context), false /* enableChecksums */);
    localWAL->logLoadExtension("" /* main */, extensionPath);
    localWAL->logCommit();
    return localWAL;
}

static std::string commitError(lbug::storage::WAL& wal, lbug::storage::LocalWAL& localWAL,
    lbug::main::ClientContext* context, uint64_t* blockStart = nullptr) {
    uint64_t walCommitSequence = 0;
    try {
        wal.logCommittedWAL(localWAL, context, walCommitSequence, blockStart);
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

// The WAL's size counts buffered bytes; it takes the WAL lock, which a commit holds from its append
// until it waits for a group sync.
static bool waitForWALSize(lbug::storage::WAL& wal, uint64_t size) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (wal.getFileSize() < size) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// The thread syncing for the group also writes the commits appended while it synced its own. When
// that write fails, the waiting commit fails instead of waiting forever, and the syncing thread's
// own commit, durable already, succeeds.
TEST_F(WalTest, GroupSyncWriteFailureWakesTheWaitingCommit) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");

    failingFSPtr->blockNextSync();
    std::string firstError;
    std::thread firstCommit([&] { firstError = commitError(wal, *first, context); });
    failingFSPtr->waitForBlockedSync();
    const auto sizeBeforeSecond = wal.getFileSize();
    std::string secondError;
    std::thread secondCommit([&] { secondError = commitError(wal, *second, context); });
    EXPECT_TRUE(waitForWALSize(wal, sizeBeforeSecond + second->getSize()));
    failingFSPtr->setFailWrite(true);
    failingFSPtr->releaseSync();
    firstCommit.join();
    secondCommit.join();
    failingFSPtr->setFailWrite(false);

    EXPECT_EQ(firstError, "");
    EXPECT_NE(secondError.find("panic state"), std::string::npos) << secondError;
    EXPECT_THROW(wal.throwIfPoisoned(), RuntimeException);
}

// A commit appended while another one syncs waits for that sync. When the sync fails, the waiting
// commit fails too, so its buffered records must not reach the file later, when closing.
TEST_F(WalTest, FailedGroupSyncDropsTheRecordsOfTheWaitingCommit) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(true /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
        false /* enableChecksums */, &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");

    failingFSPtr->blockNextSync();
    std::string firstError;
    std::thread firstCommit([&] { firstError = commitError(*wal, *first, context); });
    failingFSPtr->waitForBlockedSync();
    const auto sizeBeforeSecond = wal->getFileSize();
    std::string secondError;
    std::thread secondCommit([&] { secondError = commitError(*wal, *second, context); });
    EXPECT_TRUE(waitForWALSize(*wal, sizeBeforeSecond + second->getSize()));
    failingFSPtr->releaseSync();
    firstCommit.join();
    secondCommit.join();

    EXPECT_NE(firstError.find("WAL sync failed"), std::string::npos) << firstError;
    EXPECT_NE(secondError.find("panic state"), std::string::npos) << secondError;
    wal.reset();
    EXPECT_EQ(
        failingFSPtr->getFileSize(lbug::storage::StorageUtils::getWALFilePath("failing-sync://db")),
        sizeBeforeSecond);
}

// An ABORT record appended while another commit's records wait in the buffer for a group sync can
// fill the buffer, so the append itself writes to the file. When that write fails, the waiting
// commit fails, although the sync in progress succeeds afterwards.
TEST_F(WalTest, FailedAbortWriteFailsTheCommitWaitingInTheBuffer) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto aborted = committedLocalWAL(context, "aborted");
    uint64_t abortedBlockStart = 0;
    ASSERT_EQ(commitError(wal, *aborted, context, &abortedBlockStart), "");
    auto first = committedLocalWAL(context, "first");
    // Leaves less room in the writer's buffer than the ABORT record needs.
    const auto baseSize = committedLocalWAL(context, "")->getSize();
    auto second = committedLocalWAL(context, std::string(LBUG_PAGE_SIZE - 1 - baseSize, 'x'));
    ASSERT_EQ(second->getSize(), LBUG_PAGE_SIZE - 1);

    failingFSPtr->blockNextSync();
    std::string firstError;
    std::thread firstCommit([&] { firstError = commitError(wal, *first, context); });
    failingFSPtr->waitForBlockedSync();
    const auto sizeBeforeSecond = wal.getFileSize();
    std::string secondError;
    std::thread secondCommit([&] { secondError = commitError(wal, *second, context); });
    EXPECT_TRUE(waitForWALSize(wal, sizeBeforeSecond + second->getSize()));
    failingFSPtr->setFailWrite(true);
    std::string abortError;
    try {
        wal.logAbort(abortedBlockStart);
    } catch (const std::exception& e) {
        abortError = e.what();
    }
    failingFSPtr->setFailWrite(false);
    failingFSPtr->releaseSync();
    firstCommit.join();
    secondCommit.join();

    EXPECT_NE(abortError.find("WAL write failed"), std::string::npos) << abortError;
    EXPECT_EQ(firstError, "");
    EXPECT_NE(secondError.find("panic state"), std::string::npos) << secondError;
    // The WAL was poisoned during the first commit's sync, so that sync is the last one.
    EXPECT_EQ(failingFSPtr->getSyncCount(), 2u);
}

#endif

// A commit whose WAL write fails must not leave the WAL waiting for that write (#1397).
TEST_F(WalTest, WALWriteFailurePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    failingFSPtr->setFailWrite(true);
    uint64_t walCommitSequence = 0;
    std::string error;
    try {
        wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence);
    } catch (const Exception& e) {
        error = e.what();
    }
    failingFSPtr->setFailWrite(false);
    ASSERT_NE(error.find("panic state"), std::string::npos) << error;
    // The flush failed after the commit took its sequence, as a failed sync does.
    EXPECT_EQ(walCommitSequence, 1);

    lbug::storage::LocalWAL secondLocalWAL(
        *lbug::storage::MemoryManager::Get(*conn->getClientContext()), false /* enableChecksums */);
    secondLocalWAL.logLoadExtension("" /* main */, "dummy2");
    secondLocalWAL.logCommit();
    EXPECT_THROW(wal.logCommittedWAL(secondLocalWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 0);
}

// A commit larger than the writer's buffer reaches the file while it is appended, before the
// flush that waits for durability.
TEST_F(WalTest, WALAppendFailurePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, true /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        true /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, std::string(3 * LBUG_PAGE_SIZE, 'x'));
    localWAL.logCommit();
    failingFSPtr->setFailWrite(true);
    uint64_t walCommitSequence = 0;
    std::string error;
    try {
        wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence);
    } catch (const Exception& e) {
        error = e.what();
    }
    failingFSPtr->setFailWrite(false);
    ASSERT_NE(error.find("panic state"), std::string::npos) << error;
    EXPECT_EQ(walCommitSequence, 0);

    lbug::storage::LocalWAL secondLocalWAL(
        *lbug::storage::MemoryManager::Get(*conn->getClientContext()), true /* enableChecksums */);
    secondLocalWAL.logLoadExtension("" /* main */, "dummy2");
    secondLocalWAL.logCommit();
    EXPECT_THROW(wal.logCommittedWAL(secondLocalWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
}

// The bytes of a commit whose WAL write failed must not reach the file later, when closing.
TEST_F(WalTest, FailedWALWriteIsNotWrittenOnClose) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
        false /* enableChecksums */, &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    failingFSPtr->setFailWrite(true);
    uint64_t walCommitSequence = 0;
    try {
        wal->logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence);
    } catch (const Exception&) {} // NOLINT(bugprone-empty-catch): the failure is expected.
    failingFSPtr->setFailWrite(false);
    wal.reset();
    EXPECT_EQ(
        failingFSPtr->getFileSize(lbug::storage::StorageUtils::getWALFilePath("failing-sync://db")),
        0);
}

TEST_F(WalTest, CheckpointRecordWriteFailurePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    failingFSPtr->setFailWrite(true);
    std::string error;
    try {
        wal.logAndFlushCheckpoint(conn->getClientContext());
    } catch (const Exception& e) {
        error = e.what();
    }
    failingFSPtr->setFailWrite(false);
    ASSERT_NE(error.find("panic state"), std::string::npos) << error;
    EXPECT_TRUE(wal.mayHaveCheckpointRecord());

    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
}

// A failed write of the CHECKPOINT record into the frozen WAL is reported as a write failure.
TEST_F(WalTest, FrozenCheckpointRecordWriteFailurePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    ASSERT_NO_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence));
    ASSERT_NO_THROW(wal.rotateForCheckpoint(conn->getClientContext()));

    failingFSPtr->setFailWrite(true);
    std::string error;
    try {
        wal.logAndFlushCheckpointToFrozen(conn->getClientContext());
    } catch (const Exception& e) {
        error = e.what();
    }
    failingFSPtr->setFailWrite(false);
    EXPECT_NE(error.find("WAL write failed"), std::string::npos) << error;
    EXPECT_THROW(wal.throwIfPoisoned(), RuntimeException);
}

TEST_F(WalTest, CheckpointSyncFailureReportsPossibleCommitRecord) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(true /* failSync */);
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    EXPECT_THROW(wal.logAndFlushCheckpoint(conn->getClientContext()), RuntimeException);
    EXPECT_TRUE(wal.mayHaveCheckpointRecord());
}

TEST_F(WalTest, CheckpointOnRegisteredFileSystemDoesNotTouchLocalNamespace) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    EXPECT_NO_THROW(wal.logAndFlushCheckpoint(conn->getClientContext()));
    EXPECT_TRUE(wal.mayHaveCheckpointRecord());
    EXPECT_EQ(failingFSPtr->getParentDirectorySyncCount(), 1);
    EXPECT_TRUE(failingFSPtr->wasParentDirectorySynced(
        lbug::storage::StorageUtils::getWALFilePath("failing-sync://db")));
}

TEST_F(WalTest, OrdinaryCommitSyncsRegisteredNamespace) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    ASSERT_NO_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence));
    EXPECT_EQ(walCommitSequence, 1);
    EXPECT_EQ(failingFSPtr->getParentDirectorySyncCount(), 1);
    EXPECT_TRUE(failingFSPtr->wasParentDirectorySynced(
        lbug::storage::StorageUtils::getWALFilePath("failing-sync://db")));
}

TEST_F(WalTest, AsynchronousCommitIntervalIsChecked) {
    const auto current = [&] {
        return conn->query("CALL current_setting('asynchronous_commit_interval_ms') RETURN *;")
            ->getNext()
            ->getValue(0)
            ->toString();
    };
    EXPECT_EQ(current(), "200");
    for (const auto* value : {"0", "-1", "300001"}) {
        auto result = conn->query(std::format("CALL asynchronous_commit_interval_ms={};", value));
        ASSERT_FALSE(result->isSuccess()) << value;
        EXPECT_NE(result->getErrorMessage().find("must be between 1 and 300000"), std::string::npos)
            << result->getErrorMessage();
    }
    EXPECT_EQ(current(), "200");
    ASSERT_TRUE(conn->query("CALL asynchronous_commit_interval_ms=300000;")->isSuccess());
    EXPECT_EQ(current(), "300000");
}

#ifndef __SINGLE_THREADED__
// With asynchronous_commit on, a commit returns once its records are in the file, while the sync is
// still running, and closing the file waits for that sync.
TEST_F(WalTest, AsynchronousCommitDoesNotWaitForTheSync) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");

    failingFSPtr->blockNextSync();
    EXPECT_EQ(commitError(wal, *first, context), "");
    failingFSPtr->waitForBlockedSync();
    EXPECT_EQ(commitError(wal, *second, context), "");
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath("failing-sync://db");
    EXPECT_EQ(failingFSPtr->getFileSize(walPath), wal.getFileSize());

    std::atomic<bool> rotated = false;
    std::thread rotation([&] {
        EXPECT_TRUE(wal.rotateForCheckpoint(context));
        rotated = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(rotated);
    failingFSPtr->releaseSync();
    rotation.join();
    EXPECT_FALSE(failingFSPtr->fileOrPathExists(walPath));
}

TEST_F(WalTest, ClosingSyncsAsynchronousCommits) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
        false /* enableChecksums */, &vfs);
    auto localWAL = committedLocalWAL(context, "first");
    EXPECT_EQ(commitError(*wal, *localWAL, context), "");
    wal.reset();
    EXPECT_EQ(failingFSPtr->getSyncCount(), 1);
}

// Commits that arrive during a background sync are synced too when the database closes meanwhile.
TEST_F(WalTest, ClosingDuringABackgroundSyncSyncsLaterCommits) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
        false /* enableChecksums */, &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");
    failingFSPtr->blockNextSync();
    EXPECT_EQ(commitError(*wal, *first, context), "");
    failingFSPtr->waitForBlockedSync();
    EXPECT_EQ(commitError(*wal, *second, context), "");
    std::thread close([&] { wal.reset(); });
    // Lets the close request reach the thread before its sync ends.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    failingFSPtr->releaseSync();
    close.join();
    EXPECT_EQ(failingFSPtr->getSyncCount(), 2);
}

TEST_F(WalTest, BackgroundSyncDoesNotStartBeforeTheInterval) {
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    for (const auto interval : {50, 200, 399}) {
        VirtualFileSystem vfs;
        auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
        auto* failingFSPtr = failingFS.get();
        vfs.registerFileSystem(std::move(failingFS));
        lbug::storage::WAL wal("failing-sync://db", false /* readOnly */,
            false /* enableChecksums */, &vfs);
        wal.setBackgroundSyncInterval(std::chrono::milliseconds(interval));
        auto localWAL = committedLocalWAL(context, "first");
        failingFSPtr->blockNextSync();
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(commitError(wal, *localWAL, context), "");
        failingFSPtr->waitForBlockedSync();
        EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(interval));
        failingFSPtr->releaseSync();
    }
}

TEST_F(WalTest, LongBackgroundSyncIntervalDelaysNothingElse) {
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    for (const std::string action : {"close", "syncCommits", "rotate", "shorten"}) {
        VirtualFileSystem vfs;
        auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
        auto* failingFSPtr = failingFS.get();
        vfs.registerFileSystem(std::move(failingFS));
        auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
            false /* enableChecksums */, &vfs);
        wal->setBackgroundSyncInterval(std::chrono::seconds(20));
        auto localWAL = committedLocalWAL(context, "first");
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(commitError(*wal, *localWAL, context), "");
        // Lets the background thread start its wait.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_EQ(failingFSPtr->getSyncCount(), 0) << action;
        if (action == "syncCommits") {
            wal->syncCommits();
        } else if (action == "rotate") {
            EXPECT_TRUE(wal->rotateForCheckpoint(context));
        } else if (action == "shorten") {
            failingFSPtr->blockNextSync();
            wal->setBackgroundSyncInterval(std::chrono::milliseconds(1));
            failingFSPtr->waitForBlockedSync();
            failingFSPtr->releaseSync();
        }
        wal.reset();
        EXPECT_GE(failingFSPtr->getSyncCount(), 1) << action;
        EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(15)) << action;
    }
}

TEST_F(WalTest, LongerIntervalAppliesToAWaitingSync) {
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto wal = std::make_unique<lbug::storage::WAL>("failing-sync://db", false /* readOnly */,
        false /* enableChecksums */, &vfs);
    wal->setBackgroundSyncInterval(std::chrono::seconds(1));
    auto localWAL = committedLocalWAL(context, "first");
    EXPECT_EQ(commitError(*wal, *localWAL, context), "");
    // Lets the background thread start its wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    wal->setBackgroundSyncInterval(std::chrono::seconds(20));
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    EXPECT_EQ(failingFSPtr->getSyncCount(), 0);
    wal.reset();
    EXPECT_EQ(failingFSPtr->getSyncCount(), 1);
}

TEST_F(WalTest, TurningAsynchronousCommitOffSyncsEarlierCommits) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    auto walFS =
        std::make_unique<FailingSyncFileSystem>(false /* failSync */, true /* handleWALFiles */);
    auto* walFSPtr = walFS.get();
    database->registerFileSystem(std::move(walFS));
    ASSERT_TRUE(conn->query("CALL asynchronous_commit_interval_ms=300000;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY);")->isSuccess());
    EXPECT_EQ(walFSPtr->getSyncCount(), 0);
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=false;")->isSuccess());
    EXPECT_EQ(walFSPtr->getSyncCount(), 1);
}

// A checkpoint that keeps the active WAL syncs the asynchronous commits this way before it starts.
TEST_F(WalTest, SyncCommitsWaitsForAsynchronousCommits) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto localWAL = committedLocalWAL(context, "first");
    failingFSPtr->blockNextSync();
    EXPECT_EQ(commitError(wal, *localWAL, context), "");
    std::atomic<bool> synced = false;
    std::thread sync([&] {
        wal.syncCommits();
        synced = true;
    });
    failingFSPtr->waitForBlockedSync();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(synced);
    failingFSPtr->releaseSync();
    sync.join();
    EXPECT_EQ(failingFSPtr->getSyncCount(), 1);
}

TEST_F(WalTest, SynchronousCommitSyncsEarlierAsynchronousCommits) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");

    failingFSPtr->blockNextSync();
    EXPECT_EQ(commitError(wal, *first, context), "");
    failingFSPtr->waitForBlockedSync();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=false;")->isSuccess());
    std::atomic<bool> committed = false;
    std::thread secondCommit([&] {
        EXPECT_EQ(commitError(wal, *second, context), "");
        committed = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(committed);
    failingFSPtr->releaseSync();
    secondCommit.join();
    EXPECT_EQ(failingFSPtr->getSyncCount(), 2);
}

// A failed background sync has no commit to fail, so the next write reports it.
TEST_F(WalTest, FailedBackgroundSyncFailsTheNextCommit) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(true /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");

    failingFSPtr->blockNextSync();
    EXPECT_EQ(commitError(wal, *first, context), "");
    failingFSPtr->waitForBlockedSync();
    failingFSPtr->releaseSync();
    while (!wal.isPoisoned()) {
        std::this_thread::yield();
    }
    const auto error = commitError(wal, *second, context);
    EXPECT_NE(error.find("panic state"), std::string::npos) << error;
}

// The synchronous commit syncs everything appended so far, so it covers this one too.
TEST_F(WalTest, AsynchronousCommitDuringASynchronousOneIsSynced) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    auto first = committedLocalWAL(context, "first");
    auto second = committedLocalWAL(context, "second");
    failingFSPtr->blockNextSync();
    std::string firstError;
    std::thread firstCommit([&] { firstError = commitError(wal, *first, context); });
    failingFSPtr->waitForBlockedSync();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    EXPECT_EQ(commitError(wal, *second, context), "");
    failingFSPtr->releaseSync();
    firstCommit.join();
    EXPECT_EQ(firstError, "");
    EXPECT_EQ(failingFSPtr->getSyncCount(), 2);
}

#else
TEST_F(WalTest, SingleThreadedCommitsStaySynchronous) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));
    auto* context = conn->getClientContext();
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*context),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t commitSequence = 0;
    ASSERT_NO_THROW(wal.logCommittedWAL(localWAL, context, commitSequence));
    EXPECT_EQ(failingFSPtr->getSyncCount(), 1);
}
#endif

// The ABORT record of a transaction that failed after its COMMIT record became durable must be
// synced too; when that fails, the WAL refuses writes instead.
TEST_F(WalTest, AbortSyncFailurePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    uint64_t blockStart = 0;
    ASSERT_NO_THROW(
        wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence, &blockStart));
    EXPECT_GT(blockStart, 0);

    failingFSPtr->setFailSync(true);
    EXPECT_THROW(wal.logAbort(blockStart), RuntimeException);
    EXPECT_THROW(wal.throwIfPoisoned(), RuntimeException);
}

// Recovery matches an ABORT record only within the file of its COMMIT, so one whose COMMIT is not
// in the open WAL file is refused, and the failed commit's caller poisons the WAL.
TEST_F(WalTest, AbortOutsideTheOpenWALFileIsRefused) {
    VirtualFileSystem vfs;
    vfs.registerFileSystem(std::make_unique<FailingSyncFileSystem>(false /* failSync */));
    lbug::storage::WAL wal("failing-sync://db", false /* readOnly */, false /* enableChecksums */,
        &vfs);
    EXPECT_THROW(wal.logAbort(0), RuntimeException);

    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    uint64_t blockStart = 0;
    ASSERT_NO_THROW(
        wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence, &blockStart));
    EXPECT_THROW(wal.logAbort(blockStart + localWAL.getSize()), RuntimeException);
    EXPECT_NO_THROW(wal.logAbort(blockStart));
}

TEST_F(WalTest, FailureAfterCheckpointRenamePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    const std::string databasePath = "failing-sync://db";
    lbug::storage::WAL wal(databasePath, false /* readOnly */, false /* enableChecksums */, &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    ASSERT_NO_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence));

    failingFSPtr->setFailAfterRename(true);
    EXPECT_THROW(wal.rotateForCheckpoint(conn->getClientContext()), RuntimeException);
    EXPECT_FALSE(vfs.fileOrPathExists(lbug::storage::StorageUtils::getWALFilePath(databasePath)));
    EXPECT_TRUE(
        vfs.fileOrPathExists(lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath)));

    lbug::storage::LocalWAL laterWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    laterWAL.logLoadExtension("" /* main */, "later");
    laterWAL.logCommit();
    walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(laterWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 0);
}

TEST_F(WalTest, DirectorySyncFailureAfterCheckpointRenamePoisonsWAL) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    const std::string databasePath = "failing-sync://db";
    lbug::storage::WAL wal(databasePath, false /* readOnly */, false /* enableChecksums */, &vfs);
    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    ASSERT_NO_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence));

    failingFSPtr->setFailDirectorySync(true);
    EXPECT_THROW(wal.rotateForCheckpoint(conn->getClientContext()), RuntimeException);
    EXPECT_FALSE(vfs.fileOrPathExists(lbug::storage::StorageUtils::getWALFilePath(databasePath)));
    EXPECT_TRUE(
        vfs.fileOrPathExists(lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath)));

    lbug::storage::LocalWAL laterWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    laterWAL.logLoadExtension("" /* main */, "later");
    laterWAL.logCommit();
    walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(laterWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 0);
}

TEST_F(WalTest, FrozenWALRemovalFailurePoisonsWALAfterDurableTruncate) {
    VirtualFileSystem vfs;
    auto failingFS = std::make_unique<FailingSyncFileSystem>(false /* failSync */);
    auto* failingFSPtr = failingFS.get();
    vfs.registerFileSystem(std::move(failingFS));

    const std::string databasePath = "failing-sync://db";
    lbug::storage::WAL wal(databasePath, false /* readOnly */, false /* enableChecksums */, &vfs);
    const auto frozenWALPath = lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath);
    auto frozenFile = vfs.openFile(frozenWALPath,
        FileOpenFlags(FileFlags::CREATE_IF_NOT_EXISTS | FileFlags::READ_ONLY | FileFlags::WRITE));
    const uint8_t marker = 1;
    frozenFile->writeFile(&marker, sizeof(marker), 0);
    frozenFile.reset();
    failingFSPtr->setFailRemove(true);

    EXPECT_THROW(wal.retireFrozenWAL(), RuntimeException);
    EXPECT_TRUE(failingFSPtr->wasSyncedAfterTruncate(frozenWALPath));
    EXPECT_TRUE(failingFSPtr->wasRemovalAttempted(frozenWALPath));
    auto retiredFile = vfs.openFile(frozenWALPath, FileOpenFlags(FileFlags::READ_ONLY));
    EXPECT_EQ(retiredFile->getFileSize(), 0);

    lbug::storage::LocalWAL localWAL(*lbug::storage::MemoryManager::Get(*conn->getClientContext()),
        false /* enableChecksums */);
    localWAL.logLoadExtension("" /* main */, "dummy");
    localWAL.logCommit();
    uint64_t walCommitSequence = 0;
    EXPECT_THROW(wal.logCommittedWAL(localWAL, conn->getClientContext(), walCommitSequence),
        RuntimeException);
    EXPECT_EQ(walCommitSequence, 0);
}

// A record that ends exactly at its body (pre-owner-format writer) decodes with an empty
// owner name. Unknown bytes trailing the body are indistinguishable from a torn owner
// trailer, so they must be rejected instead of being absorbed into a garbage name.
TEST_F(WalTest, WALRecordDeserializeRejectsUnknownTrailingBytes) {
    {
        auto recordBuffer = std::make_shared<BufferWriter>();
        Serializer recordSerializer{recordBuffer};
        lbug::storage::CopyTableRecord record{123};
        record.serialize(recordSerializer);

        auto walBuffer = std::make_shared<BufferWriter>();
        Serializer walSerializer{walBuffer};
        walSerializer.write(recordBuffer->getSize());
        walSerializer.write(recordBuffer->getBlobData(), recordBuffer->getSize());

        auto walData = walBuffer->getData();
        Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
        auto deserialized =
            lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());

        ASSERT_EQ(deserialized->type, lbug::storage::WALRecordType::COPY_TABLE_RECORD);
        EXPECT_EQ(deserialized->constCast<lbug::storage::CopyTableRecord>().tableID, 123);
        EXPECT_EQ(deserialized->ownerCatalogName, "");
        EXPECT_TRUE(deserializer.finished());
    }
    {
        auto recordBuffer = std::make_shared<BufferWriter>();
        Serializer recordSerializer{recordBuffer};
        lbug::storage::CopyTableRecord record{123};
        record.serialize(recordSerializer);
        recordSerializer.write<uint64_t>(456);

        auto walBuffer = std::make_shared<BufferWriter>();
        Serializer walSerializer{walBuffer};
        walSerializer.write(recordBuffer->getSize());
        walSerializer.write(recordBuffer->getBlobData(), recordBuffer->getSize());

        auto walData = walBuffer->getData();
        Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
        EXPECT_THROW(lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext()),
            lbug::common::RuntimeException);
    }
}

// Hand-crafted owner trailers pin the strict validation: a torn trailer must never
// decode into a name the replayer would route, while complete trailers — including
// empty ones — must keep decoding.
TEST_F(WalTest, WALRecordDeserializeValidatesOwnerTrailer) {
    const auto deserializeWithTrailer = [&](const std::function<void(Serializer&)>& appendTrailer) {
        auto recordBuffer = std::make_shared<BufferWriter>();
        Serializer recordSerializer{recordBuffer};
        lbug::storage::CopyTableRecord record{123};
        record.serialize(recordSerializer);
        appendTrailer(recordSerializer);

        auto walBuffer = std::make_shared<BufferWriter>();
        Serializer walSerializer{walBuffer};
        walSerializer.write(recordBuffer->getSize());
        walSerializer.write(recordBuffer->getBlobData(), recordBuffer->getSize());

        auto walData = walBuffer->getData();
        Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
        return lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());
    };

    {
        auto deserialized = deserializeWithTrailer(
            [](Serializer& serializer) { serializer.write<std::string>("craft"); });
        EXPECT_EQ(deserialized->ownerCatalogName, "craft");
    }
    {
        auto deserialized =
            deserializeWithTrailer([](Serializer& serializer) { serializer.write<uint64_t>(0); });
        EXPECT_EQ(deserialized->ownerCatalogName, "");
    }
    {
        EXPECT_THROW(deserializeWithTrailer([](Serializer& serializer) {
            serializer.write<uint64_t>(std::numeric_limits<uint64_t>::max());
            const std::string name = "ABCD";
            serializer.write((const uint8_t*)name.data(), name.size());
        }),
            lbug::common::RuntimeException);
    }
    {
        EXPECT_THROW(deserializeWithTrailer([](Serializer& serializer) {
            serializer.write<uint64_t>(0);
            const uint8_t garbage[8] = {0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE};
            serializer.write(garbage, sizeof(garbage));
        }),
            lbug::common::RuntimeException);
    }
    {
        EXPECT_THROW(deserializeWithTrailer([](Serializer& serializer) {
            serializer.write<std::string>(std::string("AB\0D", 4));
        }),
            lbug::common::RuntimeException);
    }
    {
        EXPECT_THROW(deserializeWithTrailer([](Serializer& serializer) {
            const uint8_t tornZeros[3] = {0x00, 0x00, 0x00};
            serializer.write(tornZeros, sizeof(tornZeros));
        }),
            lbug::common::RuntimeException);
    }
}

// A WAL written by the pre-extension revision carries ALTER records as
// [body][owner trailer] with no addedRelTableOID field. Short owners keep decoding
// exactly, with the field left at its INVALID_TABLE_ID default; an owner of eight or
// more bytes is indistinguishable from the extension, so the record is rejected and
// replay truncates at the last commit instead of replaying with a misread field.
TEST_F(WalTest, WALRecordDeserializeDecodesHeadFormatAlterTableEntry) {
    const auto deserializeHeadFormat = [&](const std::string& ownerName) {
        lbug::binder::BoundAlterInfo alterInfo(AlterType::ADD_FROM_TO_CONNECTION, "Knows",
            std::make_unique<lbug::binder::BoundExtraAlterFromToConnection>(200, 100));
        lbug::storage::AlterTableEntryRecord record(&alterInfo);
        record.ownerCatalogName = ownerName;

        auto walBuffer = std::make_shared<BufferWriter>();
        Serializer walSerializer{walBuffer};
        lbug::storage::WALRecord::serializeWithLength(walSerializer, record);
        auto walData = walBuffer->getData();

        uint64_t recordLength = 0;
        std::memcpy(&recordLength, walData.data.get(), sizeof(recordLength));
        const auto bodyEnd =
            recordLength - sizeof(uint64_t) * 2 - static_cast<uint64_t>(ownerName.size());
        auto headBuffer = std::make_shared<BufferWriter>();
        Serializer headSerializer{headBuffer};
        headSerializer.write<uint64_t>(recordLength - sizeof(uint64_t));
        headSerializer.write(walData.data.get() + sizeof(recordLength), bodyEnd);
        headSerializer.write(walData.data.get() + sizeof(recordLength) + bodyEnd + sizeof(uint64_t),
            recordLength - bodyEnd - sizeof(uint64_t));

        auto headData = headBuffer->getData();
        Deserializer deserializer{
            std::make_unique<BufferReader>(headData.data.get(), headData.size)};
        return lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());
    };

    {
        auto deserialized = deserializeHeadFormat("");
        const auto& alterRecord = deserialized->constCast<lbug::storage::AlterTableEntryRecord>();
        EXPECT_EQ(alterRecord.addedRelTableOID, lbug::common::INVALID_TABLE_ID);
        EXPECT_EQ(deserialized->ownerCatalogName, "");
    }
    {
        auto deserialized = deserializeHeadFormat("graph");
        const auto& alterRecord = deserialized->constCast<lbug::storage::AlterTableEntryRecord>();
        EXPECT_EQ(alterRecord.addedRelTableOID, lbug::common::INVALID_TABLE_ID);
        EXPECT_EQ(deserialized->ownerCatalogName, "graph");
    }
    { EXPECT_THROW(deserializeHeadFormat("12345678"), lbug::common::RuntimeException); }
}

TEST_F(WalTest, GraphNameContainingNullByteIsRejected) {
    const std::string query = "CREATE GRAPH `" + std::string(1, '\0') + "`;";
    auto result = conn->query(query);
    EXPECT_FALSE(result->isSuccess());
    EXPECT_THAT(result->getErrorMessage(), testing::HasSubstr("null byte"));
}

// A pre-named-format binary wrote UPDATE_SEQUENCE records as [sequenceID][kCount]
// followed by the ownerCatalogName trailer that every record carries. The current
// reader must keep decoding that layout: the fields survive and the owner trailer is
// still routed as ownerCatalogName, never misread as a sequence name.
TEST_F(WalTest, WALRecordDeserializeKeepsLegacyUpdateSequenceOwnerIntact) {
    auto recordBuffer = std::make_shared<BufferWriter>();
    Serializer recordSerializer{recordBuffer};
    // Hand-write the pre-named-format payload instead of delegating to the current writer, so a
    // matching incompatible change to both writer and reader cannot still pass as legacy
    // decoding.
    recordSerializer.writeDebuggingInfo("type");
    recordSerializer.write(lbug::storage::WALRecordType::UPDATE_SEQUENCE_RECORD);
    recordSerializer.write<sequence_id_t>(7);
    recordSerializer.write<uint64_t>(42);
    recordSerializer.writeDebuggingInfo("ownerCatalogName");
    recordSerializer.write<std::string>("mygraph");

    auto walBuffer = std::make_shared<BufferWriter>();
    Serializer walSerializer{walBuffer};
    walSerializer.write(recordBuffer->getSize());
    walSerializer.write(recordBuffer->getBlobData(), recordBuffer->getSize());

    auto walData = walBuffer->getData();
    Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
    auto deserialized =
        lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());

    ASSERT_EQ(deserialized->type, lbug::storage::WALRecordType::UPDATE_SEQUENCE_RECORD);
    const auto& sequenceRecord = deserialized->constCast<lbug::storage::UpdateSequenceRecord>();
    EXPECT_EQ(sequenceRecord.sequenceID, 7);
    EXPECT_EQ(sequenceRecord.kCount, 42);
    EXPECT_EQ(deserialized->ownerCatalogName, "mygraph");
    EXPECT_TRUE(deserializer.finished());
}

// The named variant travels under its own record type, so its sequenceName field can
// never be confused with the legacy layout, and the owner trailer stays last.
TEST_F(WalTest, WALRecordDeserializeRoundTripsNamedUpdateSequenceRecord) {
    lbug::storage::UpdateSequenceNamedRecord record{5, 3, "person_id_serial"};
    record.ownerCatalogName = "mygraph";

    auto walBuffer = std::make_shared<BufferWriter>();
    Serializer walSerializer{walBuffer};
    lbug::storage::WALRecord::serializeWithLength(walSerializer, record);

    auto walData = walBuffer->getData();
    Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
    auto deserialized =
        lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());

    ASSERT_EQ(deserialized->type, lbug::storage::WALRecordType::UPDATE_SEQUENCE_NAMED_RECORD);
    const auto& sequenceRecord =
        deserialized->constCast<lbug::storage::UpdateSequenceNamedRecord>();
    EXPECT_EQ(sequenceRecord.sequenceID, 5);
    EXPECT_EQ(sequenceRecord.kCount, 3);
    EXPECT_EQ(sequenceRecord.sequenceName, "person_id_serial");
    EXPECT_EQ(deserialized->ownerCatalogName, "mygraph");
    EXPECT_TRUE(deserializer.finished());
}

// Simulates the scenario where the declared record length is smaller than the actual serialized
// record. This happens when an older writer (e.g. v42) wrote a WAL record with fewer fields than
// the current reader (e.g. v43) expects. The deserializer must gracefully handle the size mismatch
// by truncating reads at the declared record boundary and zero-filling any remaining bytes in the
// new field. This allows silent forward-compatible migration without corrupting the next record.
// Declared lengths that reach past the body into a partial owner trailer are torn frames and are
// rejected by the strict trailer validation instead.
TEST_F(WalTest, WALRecordDeserializeHandlesSizeMismatch) {
    auto recordBuffer = std::make_shared<BufferWriter>();
    Serializer recordSerializer{recordBuffer};
    lbug::storage::CopyTableRecord record{123};
    record.serialize(recordSerializer);

    // Declare a record length 4 bytes shorter than the actual serialized size, simulating
    // an older version that wrote a smaller struct. The high 4 bytes of tableID fall past
    // the declared boundary and must be zero-filled.
    const auto realRecordSize = recordBuffer->getSize();
    ASSERT_GT(realRecordSize, 4u);
    const auto truncatedLength = realRecordSize - 4;

    auto walBuffer = std::make_shared<BufferWriter>();
    Serializer walSerializer{walBuffer};
    walSerializer.write(truncatedLength);
    walSerializer.write(recordBuffer->getBlobData(), realRecordSize);

    auto walData = walBuffer->getData();
    Deserializer deserializer{std::make_unique<BufferReader>(walData.data.get(), walData.size)};
    // Should NOT throw: the deserializer truncates reads at the declared record boundary
    // and zero-fills the rest, so the next record in the stream starts at the correct offset.
    auto deserialized =
        lbug::storage::WALRecord::deserialize(deserializer, *conn->getClientContext());
    ASSERT_EQ(deserialized->type, lbug::storage::WALRecordType::COPY_TABLE_RECORD);
    // tableID 123 fits entirely in its low 4 bytes, so zero-filling preserves its value.
    EXPECT_EQ(deserialized->constCast<lbug::storage::CopyTableRecord>().tableID, 123);
    EXPECT_EQ(deserialized->ownerCatalogName, "");
    // The stream should be positioned at the declared record boundary, not past it.
    EXPECT_EQ(deserializer.getReadOffset(), 8u + truncatedLength);
    EXPECT_FALSE(deserializer.finished());
}

TEST_F(WalTest, NoWALFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);
    std::filesystem::remove(walFilePath);
    // No WAL file, so no replay.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

TEST_F(WalTest, EmptyWALFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);
    std::filesystem::resize_file(walFilePath, 0);
    // Empty WAL file, so no replay.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

TEST_F(WalTest, NoWALAfterCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);
    // Checkpoint should remove the WAL file.
    conn->query("checkpoint;");
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
}

TEST_F(WalTest, EmptyWriteTransactionDoesNotCreateWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
    auto result = conn->query("CALL THREADS=1");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
}

TEST_F(WalTest, ShadowFileExistsWithoutWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto shadowFilePath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);
    // Create a shadow file that is corrupted.
    std::ofstream file(shadowFilePath);
    file << "This is not a valid Lbug database file.";
    file.close();
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);
    std::filesystem::remove(walFilePath);
    // No WAL file, but the shadow file exists. Should not replay the shadow file, and remove wal
    // and shadow files.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
    ASSERT_FALSE(std::filesystem::exists(shadowFilePath));
}

TEST_F(WalTest, ShadowFileExistsWithEmptyWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto shadowFilePath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);
    // Create a shadow file that is corrupted.
    std::ofstream file(shadowFilePath);
    file << "This is not a valid Lbug database file.";
    file.close();
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);
    std::filesystem::resize_file(walFilePath, 0);
    // Empty WAL file, but the shadow file exists. Should not replay the shadow file, and remove wal
    // and shadow files.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
    ASSERT_FALSE(std::filesystem::exists(shadowFilePath));
}

void WalTest::setupChecksumMismatchTest(std::function<void(std::ofstream&)> corruptFunc) {
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    // rewrite part of the wal
    std::ofstream file(walFilePath, std::ios_base::in | std::ios_base::out | std::ios_base::ate);
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 13);
    corruptFunc(file);
    file.close();
}

// Simulation of a corrupted WAL tail by changing some data, this should trigger a checksum failure
TEST_F(WalTest, CorruptedWALChecksumMismatchInHeader) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    systemConfig->throwOnWalReplayFailure = true;
    createDBAndConn();
    setupChecksumMismatchTest([](std::ofstream& walFileToCorrupt) {
        walFileToCorrupt.seekp(10);
        // Byte 10 is inside the database ID.
        walFileToCorrupt << "abc";
    });
    EXPECT_THROW(createDBAndConn();, lbug::common::StorageException);
}

// A damaged header with intact records after it is not a torn tail, so lenient replay refuses too.
TEST_F(WalTest, CorruptedWALChecksumMismatchInHeaderNoThrow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    setupChecksumMismatchTest([](std::ofstream& walFileToCorrupt) {
        walFileToCorrupt.seekp(10);
        // Byte 10 is inside the database ID.
        walFileToCorrupt << "abc";
    });
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(),
                    testing::HasSubstr("the WAL header is damaged and intact records follow"));
                EXPECT_THAT(e.what(), testing::HasSubstr("truncate the WAL to 0 bytes"));
                throw;
            }
        },
        lbug::common::Exception);
}

TEST_F(WalTest, CorruptedWALChecksumMismatchInBody) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    systemConfig->throwOnWalReplayFailure = true;
    createDBAndConn();
    setupChecksumMismatchTest([](std::ofstream& walFileToCorrupt) {
        walFileToCorrupt.seekp(30);
        walFileToCorrupt << "abc";
    });
    EXPECT_THROW(createDBAndConn();, lbug::common::StorageException);
}

TEST_F(WalTest, WALChecksumConfigMismatch) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("call force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("call auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test1(id int64 primary key)")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test2(id int64 primary key)")->isSuccess());
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    systemConfig->throwOnWalReplayFailure = true;
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(),
                    testing::AnyOf(testing::StartsWith(
                                       "Runtime exception: The database you are trying to open "
                                       "was serialized with enableChecksums=True but you are "
                                       "trying to open it with enableChecksums=False."),
                        testing::StartsWith(
                            "Runtime exception: The database you are trying to open "
                            "was serialized with enableChecksums=False but you are "
                            "trying to open it with enableChecksums=True.")));
                throw;
            }
        },
        lbug::common::RuntimeException);
}

static std::vector<uint8_t> readFileBytes(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

void WalTest::expectChecksumSettingError() {
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(),
                    testing::HasSubstr(
                        "Please open your database using the correct enableChecksums config."));
                throw;
            }
        },
        lbug::common::RuntimeException);
}

TEST_F(WalTest, WALChecksumConfigMismatchNoThrow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("call force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("call auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test1(id int64 primary key)")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test2(id int64 primary key)")->isSuccess());
    database.reset();
    const auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto walBytes = readFileBytes(walFilePath);
    ASSERT_FALSE(walBytes.empty());
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    systemConfig->throwOnWalReplayFailure = false;
    systemConfig->readOnly = true;
    expectChecksumSettingError();
    systemConfig->readOnly = false;
    expectChecksumSettingError();
    EXPECT_EQ(readFileBytes(walFilePath), walBytes);
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 2);
}

// A header too short to hold the checksum flag holds no commits, so non-strict recovery still
// drops the WAL whatever the configured flag.
TEST_F(WalTest, TornWALHeaderNoThrow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("call force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("call auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test1(id int64 primary key)")->isSuccess());
    database.reset();
    const auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    // Shorter than the 16-byte database ID that starts the header.
    std::filesystem::resize_file(walFilePath, 10);
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

// A power loss before the WAL's first write reaches disk can leave the file zero-filled. Its
// header was never written, so recovery treats the WAL as torn instead of reporting a checksum
// setting the database never had.
TEST_F(WalTest, ZeroFilledWALIsTorn) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("call force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("call auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test1(id int64 primary key)")->isSuccess());
    database.reset();
    const auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    {
        const std::vector<char> zeros(std::filesystem::file_size(walFilePath), 0);
        std::ofstream wal{walFilePath, std::ios::binary | std::ios::in | std::ios::out};
        wal.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    // A zeroed header reads as checksums off, so only this setting reaches the mismatch check.
    systemConfig->enableChecksums = true;
    systemConfig->throwOnWalReplayFailure = true;
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("Checksum verification failed"));
                throw;
            }
        },
        lbug::common::Exception);
    systemConfig->throwOnWalReplayFailure = false;
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

// A written header whose checksum flag byte is damaged still refuses the open and keeps the WAL;
// the error says the WAL may be corrupted rather than only blaming the setting.
TEST_F(WalTest, CorruptedWALChecksumFlagKeepsWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("call force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("call auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("create node table test1(id int64 primary key)")->isSuccess());
    database.reset();
    const auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    {
        // The flag follows the 16-byte database ID.
        std::fstream wal{walFilePath, std::ios::binary | std::ios::in | std::ios::out};
        wal.seekp(16);
        wal.put('\0');
    }
    const auto walBytes = readFileBytes(walFilePath);
    systemConfig->throwOnWalReplayFailure = false;
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("the WAL file is corrupted"));
                throw;
            }
        },
        lbug::common::RuntimeException);
    EXPECT_EQ(readFileBytes(walFilePath), walBytes);
}

// Simulation of a corrupted WAL tail by truncating the WAL file. Note that in this case, there
// would only be a single write transaction. This would cause the last wal record to be corrupted
// and the database should ignore the last record when recovering.
TEST_F(WalTest, CorruptedWALTailTruncated) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 10);
    // Truncate the last 10 bytes of the WAL file.
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

// Simulation of a corrupted WAL tail by truncating the WAL file, but then continuing to write to
// the WAL, and recover from the same WAL file again. This should recover the tables that were
// created after the database's first recovering from the corrupted WAL.
TEST_F(WalTest, CorruptedWALTailTruncatedAndRecoverTwice) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("BEGIN TRANSACTION;");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 10);
    // Truncate the last 10 bytes of the WAL file.
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);
    // Restart to recover from the corrupted WAL file.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
    // Continue with some more writes to the WAL.
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    // Recover again from the same WAL file.
    createDBAndConn();
    res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 2);
}

// Similar to CorruptedWALTailTruncated, but with multiple transactions.
TEST_F(WalTest, CorruptedWALTailTruncated2) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 10);
    // Truncate the last 10 bytes of the WAL file.
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 3);
}

// A torn WAL tail inside a multi-page string record (ENOSPC/power loss mid-commit) must not
// crash the replayer: BufferedFileReader reads cross a page boundary with a short final page.
// Non-strict recovery drops the torn transaction; strict recovery throws a catchable error.
TEST_F(WalTest, TornWALTailInsideLargeStringRecord) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Blob(id INT64 PRIMARY KEY, s STRING);")->isSuccess());
    // Enough string data to span several 4KiB WAL pages, so the torn record's reads cross a
    // page boundary into a short final page.
    {
        // Destroy the result before tearing down the DB below.
        auto insertRes = conn->query("UNWIND range(0, 7) AS i CREATE (:Blob {id: i, s: "
                                     "repeat(CAST(i AS STRING) + '-', 1500)});");
        ASSERT_TRUE(insertRes->isSuccess()) << insertRes->getErrorMessage();
    }
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    const auto walSize = std::filesystem::file_size(walFilePath);
    ASSERT_GT(walSize, 8192);
    conn.reset();
    database.reset();
    // Cut into the last transaction's records so the WAL ends mid-string.
    std::filesystem::resize_file(walFilePath, walSize - 200);
    // Strict recovery throws instead of crashing the process.
    systemConfig->throwOnWalReplayFailure = true;
    EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
    // Non-strict recovery drops the torn transaction instead of crashing.
    systemConfig->throwOnWalReplayFailure = false;
    createDBAndConn();
    auto res = conn->query("MATCH (b:Blob) RETURN count(*);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

// A corrupted length prefix inside a record must be reported before anything is allocated for
// it: the record's checksum is only verified after the whole record has been read.
TEST_F(WalTest, CorruptedWALHugeLengthIsRejectedBeforeAllocating) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const std::string tableName = "TableWithAnEasilyFoundNameInTheWAL";
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query(std::format("CREATE NODE TABLE {}(id INT64 PRIMARY KEY);", tableName))
                    ->isSuccess());
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    conn.reset();
    database.reset();

    std::string wal;
    {
        std::ifstream walFile(walFilePath, std::ios::binary);
        wal.assign(std::istreambuf_iterator<char>(walFile), std::istreambuf_iterator<char>());
    }
    // The table name is serialized as a 64-bit length followed by its bytes.
    const auto nameLength = static_cast<uint64_t>(tableName.size());
    const auto nameWithLength =
        std::string(reinterpret_cast<const char*>(&nameLength), sizeof(nameLength)) + tableName;
    const auto lengthOffset = wal.find(nameWithLength);
    ASSERT_NE(lengthOffset, std::string::npos);
    const uint64_t hugeLength = 1ull << 40;
    {
        std::fstream walFile(walFilePath, std::ios::binary | std::ios::in | std::ios::out);
        walFile.seekp(static_cast<std::streamoff>(lengthOffset));
        walFile.write(reinterpret_cast<const char*>(&hugeLength), sizeof(hugeLength));
    }

    // Strict recovery reports the damage as a database error, not as std::bad_alloc.
    systemConfig->throwOnWalReplayFailure = true;
    EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
    // Non-strict recovery refuses too: the transaction's COMMIT record follows the damaged record
    // intact, so the damage is not a torn tail. The WAL is kept.
    systemConfig->throwOnWalReplayFailure = false;
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("intact records follow"));
                throw;
            }
        },
        lbug::common::Exception);
    {
        std::fstream walFile(walFilePath, std::ios::binary | std::ios::in | std::ios::out);
        walFile.seekp(static_cast<std::streamoff>(lengthOffset));
        walFile.write(reinterpret_cast<const char*>(&nameLength), sizeof(nameLength));
    }
    createDBAndConn();
    auto res =
        conn->query(std::format("CALL show_tables() WHERE name = '{}' RETURN *;", tableName));
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNumTuples(), 1);
}

// The offsets of the record frames in a WAL: after the header, each frame is its length, that many
// bytes and, with checksums on, their checksum.
static std::vector<uint64_t> walRecordOffsets(const std::string& walPath, bool enableChecksums) {
    std::ifstream wal{walPath, std::ios::binary};
    const std::vector<char> bytes{std::istreambuf_iterator<char>{wal}, {}};
    const uint64_t checksumSize = enableChecksums ? sizeof(uint64_t) : 0;
    std::vector<uint64_t> offsets;
    uint64_t offset = lbug::storage::WALHeader::SERIALIZED_SIZE + checksumSize;
    while (offset + sizeof(uint64_t) <= bytes.size()) {
        uint64_t length = 0;
        std::memcpy(&length, bytes.data() + offset, sizeof(length));
        offsets.push_back(offset);
        offset += sizeof(uint64_t) + length + checksumSize;
    }
    return offsets;
}

static std::vector<char> readWALBytes(const std::string& walPath) {
    std::ifstream wal{walPath, std::ios::binary};
    return {std::istreambuf_iterator<char>{wal}, {}};
}

static void flipWALByte(const std::string& walPath, uint64_t offset) {
    std::fstream wal{walPath, std::ios::binary | std::ios::in | std::ios::out};
    wal.seekg(static_cast<std::streamoff>(offset));
    char byte = 0;
    wal.read(&byte, 1);
    byte = static_cast<char>(byte ^ 0x5a);
    wal.seekp(static_cast<std::streamoff>(offset));
    wal.write(&byte, 1);
}

static void appendWALRecord(const std::string& walPath, const lbug::storage::WALRecord& record,
    bool enableChecksums) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    lbug::storage::WALRecord::serializeWithLength(serializer, record);
    auto data = writer->getData();
    std::ofstream wal{walPath, std::ios::binary | std::ios::app};
    wal.write(reinterpret_cast<const char*>(data.data.get()),
        static_cast<std::streamsize>(data.size));
    if (enableChecksums) {
        const auto recordChecksum = lbug::common::checksum(data.data.get(), data.size);
        wal.write(reinterpret_cast<const char*>(&recordChecksum), sizeof(recordChecksum));
    }
}

// A record of a type no build writes.
struct UnknownTypeWALRecord final : lbug::storage::WALRecord {
    UnknownTypeWALRecord() : WALRecord{static_cast<lbug::storage::WALRecordType>(200)} {}
};

// Three auto-commit transactions, then a crash.
static void commitTornTailTables(lbug::main::Connection& connection) {
    ASSERT_TRUE(connection.query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(connection.query("CALL auto_checkpoint=false")->isSuccess());
    for (auto i = 1; i <= 3; i++) {
        ASSERT_TRUE(
            connection.query(std::format("CREATE NODE TABLE torn{}(id INT64 PRIMARY KEY)", i))
                ->isSuccess());
    }
}

static uint64_t tornTailTableCount(lbug::main::Connection& connection) {
    auto res = connection.query("CALL show_tables() WHERE name STARTS WITH 'torn' RETURN *;");
    EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
    return res->getNumTuples();
}

// Zeroes an aligned 4 KiB block inside the largest record frame, which must not be the last, as a
// power loss can leave a hole in data written after the last sync.
static void zeroBlockInLargestRecord(const std::string& walPath) {
    const auto offsets = walRecordOffsets(walPath, true);
    const auto walSize = std::filesystem::file_size(walPath);
    uint64_t largestStart = 0;
    uint64_t largestEnd = 0;
    for (auto i = 0u; i < offsets.size(); i++) {
        const auto end = i + 1 < offsets.size() ? offsets[i + 1] : walSize;
        if (end - offsets[i] > largestEnd - largestStart) {
            largestStart = offsets[i];
            largestEnd = end;
        }
    }
    const uint64_t blockSize = 4096;
    const auto blockStart =
        (largestStart + 2 * sizeof(uint64_t) + blockSize - 1) / blockSize * blockSize;
    ASSERT_LT(blockStart + blockSize, largestEnd);
    ASSERT_LT(largestEnd, walSize);
    const std::vector<char> zeros(blockSize, 0);
    std::fstream wal{walPath, std::ios::binary | std::ios::in | std::ios::out};
    wal.seekp(static_cast<std::streamoff>(blockStart));
    wal.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
}

static void commitLargeTornTailRecord(lbug::main::Connection& connection) {
    ASSERT_TRUE(
        connection.query("CREATE NODE TABLE tornbig(id INT64 PRIMARY KEY, s STRING)")->isSuccess());
    ASSERT_TRUE(
        connection
            .query(std::format("CREATE (:tornbig {{id: 1, s: '{}'}})", std::string(32768, 'x')))
            ->isSuccess());
}

TEST_F(WalTest, AsynchronousCommitsAroundPinnedCheckpointRecover) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL asynchronous_commit=true;")->isSuccess());
    commitTornTailTables(*conn);
    auto reader = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn4(id INT64 PRIMARY KEY)")->isSuccess());
    reader.reset();
    conn.reset();
    database.reset();
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 4u);
}

// A damaged record with intact records after it is not a torn tail: lenient replay refuses to open
// instead of dropping those records, and the WAL is kept.
TEST_F(WalTest, DamagedRecordBeforeIntactRecordsRefusesToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto offsets = walRecordOffsets(walPath, true);
    ASSERT_GT(offsets.size(), 3u);
    const auto damagedByte = offsets[1] + sizeof(uint64_t) + 1;
    flipWALByte(walPath, damagedByte);
    const auto damagedWAL = readWALBytes(walPath);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("intact records follow"));
                throw;
            }
        },
        lbug::common::Exception);
    EXPECT_EQ(readWALBytes(walPath), damagedWAL);
    flipWALByte(walPath, damagedByte);
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 3u);
}

// Truncating the WAL to the size the refusal gives opens the database with the commits before the
// damaged record.
TEST_F(WalTest, TruncatingToTheGivenSizeOpensWithEarlierCommits) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn1(id INT64 PRIMARY KEY)")->isSuccess());
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto firstCommitEnd = std::filesystem::file_size(walPath);
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn2(id INT64 PRIMARY KEY)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn3(id INT64 PRIMARY KEY)")->isSuccess());
    conn.reset();
    database.reset();
    flipWALByte(walPath, firstCommitEnd + sizeof(uint64_t) + 1);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr(std::format("truncate the WAL to {} bytes",
                                          firstCommitEnd)));
                throw;
            }
        },
        lbug::common::Exception);
    std::filesystem::resize_file(walPath, firstCommitEnd);
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 1u);
}

// Damage in the last record, with nothing intact after it, is what a power loss can leave: lenient
// replay drops that transaction and keeps the others.
TEST_F(WalTest, DamagedLastRecordIsATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto offsets = walRecordOffsets(walPath, true);
    ASSERT_FALSE(offsets.empty());
    flipWALByte(walPath, offsets.back() + sizeof(uint64_t));
    systemConfig->throwOnWalReplayFailure = true;
    EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
    systemConfig->throwOnWalReplayFailure = false;
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 2u);
}

// A frame larger than the torn-tail check's 1 MiB window is checksummed in chunks and decoded from
// the file. As the only intact frame after a damaged record, it alone makes lenient replay refuse.
TEST_F(WalTest, IntactFrameLargerThanWindowAfterDamageRefusesToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE big(id INT64 PRIMARY KEY, s STRING)")->isSuccess());
    {
        auto res = conn->query("CREATE (:big {id: 1, s: repeat('x', 3 * 1024 * 1024)})");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto offsets = walRecordOffsets(walPath, true);
    const auto walSize = std::filesystem::file_size(walPath);
    auto largest = 0u;
    for (auto i = 1u; i < offsets.size(); i++) {
        const auto end = i + 1 < offsets.size() ? offsets[i + 1] : walSize;
        const auto largestEnd = largest + 1 < offsets.size() ? offsets[largest + 1] : walSize;
        if (end - offsets[i] > largestEnd - offsets[largest]) {
            largest = i;
        }
    }
    ASSERT_GT(largest, 0u);
    ASSERT_LT(largest + 1, offsets.size());
    ASSERT_GT(offsets[largest + 1] - offsets[largest], 1u << 20);
    flipWALByte(walPath, offsets[largest - 1] + sizeof(uint64_t));
    std::filesystem::resize_file(walPath, offsets[largest + 1]);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("intact records follow"));
                throw;
            }
        },
        lbug::common::Exception);
}

// Running out of buffer pool while replaying says nothing about the WAL: the open fails with that
// error instead of calling the record damaged and advising to truncate the WAL, and a larger buffer
// pool then recovers the commit.
TEST_F(WalTest, BufferPoolExhaustedDuringReplayKeepsWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const uint64_t stringSize = 48ull << 20;
    systemConfig->bufferPoolSize = 1ull << 30;
    createDBAndConn();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE big(id INT64 PRIMARY KEY, s STRING)")->isSuccess());
    {
        auto res =
            conn->query(std::format("CREATE (:big {{id: 1, s: repeat('x', {})}})", stringSize));
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }
    conn.reset();
    database.reset();
    systemConfig->bufferPoolSize = 16ull << 20;
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::Not(testing::HasSubstr("truncate")));
                throw;
            }
        },
        lbug::common::BufferManagerException);
    systemConfig->bufferPoolSize = 1ull << 30;
    createDBAndConn();
    auto res = conn->query("MATCH (b:big) RETURN size(b.s)");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), stringSize);
}

// Serves the WAL from the local file system and fails the first read that reaches failOffset, as a
// disk error would.
class FailingWALReadFileSystem final : public FileSystem {
public:
    // databasePath limits which files the local file system removes, as in the database's own.
    FailingWALReadFileSystem(std::string databasePath, std::string walPath, uint64_t failOffset,
        bool* readFailed)
        : local{std::move(databasePath)}, walPath{std::move(walPath)}, failOffset{failOffset},
          readFailed{readFailed} {}

    bool canHandleFile(const std::string_view path) const override { return path == walPath; }

    std::unique_ptr<FileInfo> openFile(const std::string& path, FileOpenFlags flags,
        lbug::main::ClientContext* context = nullptr) override {
        return std::make_unique<WALFileInfo>(path, this, local.openFile(path, flags, context));
    }

    bool fileOrPathExists(const std::string& path,
        lbug::main::ClientContext* context = nullptr) override {
        return local.fileOrPathExists(path, context);
    }

    void removeFileIfExists(const std::string& path,
        const lbug::main::ClientContext* context = nullptr) override {
        local.removeFileIfExists(path, context);
    }

    void syncFile(const FileInfo& fileInfo) const override { localInfo(fileInfo).syncFile(); }

protected:
    void readFromFile(FileInfo& fileInfo, void* buffer, uint64_t numBytes,
        uint64_t position) const override {
        if (!*readFailed && position + numBytes > failOffset) {
            *readFailed = true;
            throw IOException{"Injected WAL read failure."};
        }
        localInfo(fileInfo).readFromFile(buffer, numBytes, position);
    }

    int64_t readFile(FileInfo& fileInfo, void* buf, size_t numBytes) const override {
        return localInfo(fileInfo).readFile(buf, numBytes);
    }

    void writeFile(FileInfo& fileInfo, const uint8_t* buffer, uint64_t numBytes,
        uint64_t offset) const override {
        localInfo(fileInfo).writeFile(buffer, numBytes, offset);
    }

    int64_t seek(FileInfo& fileInfo, uint64_t offset, int whence) const override {
        return localInfo(fileInfo).seek(offset, whence);
    }

    void truncate(FileInfo& fileInfo, uint64_t size) const override {
        localInfo(fileInfo).truncate(size);
    }

    uint64_t getFileSize(const FileInfo& fileInfo) const override {
        return localInfo(fileInfo).getFileSize();
    }

private:
    struct WALFileInfo final : FileInfo {
        WALFileInfo(std::string path, FileSystem* fileSystem, std::unique_ptr<FileInfo> localInfo)
            : FileInfo{std::move(path), fileSystem}, localInfo{std::move(localInfo)} {}

        std::unique_ptr<FileInfo> localInfo;
    };

    static FileInfo& localInfo(const FileInfo& fileInfo) {
        return *fileInfo.constCast<WALFileInfo>().localInfo;
    }

    LocalFileSystem local;
    std::string walPath;
    uint64_t failOffset;
    bool* readFailed;
};

// Opens the database with the first read of walPath that reaches failOffset failing: the open must
// fail with that IOException, without advice to truncate.
void WalTest::expectOpenFailsOnWALRead(const std::string& walPath, uint64_t failOffset) {
    bool readFailed = false;
    auto constructBM = [&](const lbug::main::Database& db) {
        getFileSystem(db)->registerFileSystem(std::make_unique<FailingWALReadFileSystem>(
            databasePath, walPath, failOffset, &readFailed));
        return std::make_unique<lbug::storage::BufferManager>(databasePath, databasePath + ".tmp",
            systemConfig->bufferPoolSize, systemConfig->maxDBSize, getFileSystem(db),
            systemConfig->readOnly);
    };
    EXPECT_THROW(
        {
            try {
                database = constructDB(databasePath, *systemConfig, constructBM);
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::Not(testing::HasSubstr("truncate")));
                throw;
            }
        },
        IOException);
    EXPECT_TRUE(readFailed);
}

// A failed read while replaying says nothing about the WAL either: the open fails with that error,
// and the next open recovers the commit.
TEST_F(WalTest, ReadFailureDuringReplayKeepsWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const uint64_t stringSize = 64 * 1024;
    createDBAndConn();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE big(id INT64 PRIMARY KEY, s STRING)")->isSuccess());
    {
        auto res =
            conn->query(std::format("CREATE (:big {{id: 1, s: repeat('x', {})}})", stringSize));
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto walSize = std::filesystem::file_size(walPath);
    ASSERT_GT(walSize, stringSize);
    // Inside the string, past the reader's first page of the WAL.
    expectOpenFailsOnWALRead(walPath, walSize - stringSize / 2);
    createDBAndConn();
    auto res = conn->query("MATCH (b:big) RETURN size(b.s)");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), stringSize);
}

// A failed read of an attached graph's WAL header does not make the header torn, so the graph's WAL
// is kept instead of retired. Graph commits go to the main WAL, so the graph WAL's commit comes
// from a standalone session on the graph's file, which leaves the row's label and columns null.
TEST_F(WalTest, GraphWALHeaderReadFailureKeepsGraphWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH g ANY")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH g")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'})")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    conn.reset();
    database.reset();
    const auto graphPath = lbug::storage::StorageUtils::getGraphPath(databasePath, "g");
    const auto graphWALPath = lbug::storage::StorageUtils::getWALFilePath(graphPath);
    {
        auto graphConfig = *systemConfig;
        graphConfig.autoCheckpoint = false;
        graphConfig.forceCheckpointOnClose = false;
        lbug::main::Database graphDatabase{graphPath, graphConfig};
        lbug::main::Connection graphConnection{&graphDatabase};
        ASSERT_TRUE(graphConnection.query("CREATE (:User {name: 'Bob'})")->isSuccess());
    }
    ASSERT_GT(std::filesystem::file_size(graphWALPath), 0u);
    expectOpenFailsOnWALRead(graphWALPath, 0 /* failOffset */);
    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH g")->isSuccess());
    auto res = conn->query("MATCH (n) RETURN COUNT(n)");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

// A zero-filled end after the last record, which a power loss can also leave, is a torn tail.
TEST_F(WalTest, ZeroFilledEndIsATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    {
        const std::vector<char> zeros(1 << 20, 0);
        std::ofstream wal{walPath, std::ios::binary | std::ios::app};
        wal.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 3u);
}

// A power loss can leave a hole of zeros in data written after the last sync while later frames of
// that unsynced commit survive. A damaged record that overlaps an aligned block of zeros is such a
// hole, so lenient replay drops the commit as a torn tail rather than refusing to open.
TEST_F(WalTest, ZeroBlockInsideLastCommitIsATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    commitLargeTornTailRecord(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_NO_FATAL_FAILURE(zeroBlockInLargestRecord(walPath));
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 4u);
    auto res = conn->query("MATCH (b:tornbig) RETURN count(*)");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

static constexpr uint64_t WAL_BLOCK_SIZE = 4096;
static constexpr uint64_t EMPTY_FRAME_SIZE = 2 * sizeof(uint64_t);

static uint64_t walBlockEnd(const std::string& walPath) {
    return (std::filesystem::file_size(walPath) / WAL_BLOCK_SIZE + 1) * WAL_BLOCK_SIZE;
}

static void appendZerosAndRecord(const std::string& walPath, uint64_t numZeros,
    const lbug::storage::WALRecord& record) {
    {
        const std::vector<char> zeros(numZeros, 0);
        std::ofstream wal{walPath, std::ios::binary | std::ios::app};
        wal.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    }
    appendWALRecord(walPath, record, true);
}

// Zeros to the end of the block at least, in whole empty frames, so that the frame chain reaches
// the record after them.
static uint64_t emptyFramesToBlockEnd(const std::string& walPath) {
    const auto size = walBlockEnd(walPath) - std::filesystem::file_size(walPath);
    return (size + EMPTY_FRAME_SIZE - 1) / EMPTY_FRAME_SIZE * EMPTY_FRAME_SIZE;
}

// Zeros to the end of the block exactly, not a whole number of empty frames.
static uint64_t unevenZerosToBlockEnd(const std::string& walPath) {
    if ((walBlockEnd(walPath) - std::filesystem::file_size(walPath)) % EMPTY_FRAME_SIZE == 0) {
        appendWALRecord(walPath, lbug::storage::BeginTransactionRecord{}, true);
    }
    return walBlockEnd(walPath) - std::filesystem::file_size(walPath);
}

// The block that held the end of the last sync can lose the bytes written to it afterwards while
// later blocks survive. The zeros then start where a record would and end with the block.
TEST_F(WalTest, ZerosFromTheLastSyncToTheBlockEndAreATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    appendZerosAndRecord(walPath, emptyFramesToBlockEnd(walPath),
        lbug::storage::BeginTransactionRecord{});
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 3u);
}

TEST_F(WalTest, UnevenZerosToTheBlockEndAreATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto numZeros = unevenZerosToBlockEnd(walPath);
    ASSERT_NE(numZeros % EMPTY_FRAME_SIZE, 0u);
    appendZerosAndRecord(walPath, numZeros, lbug::storage::BeginTransactionRecord{});
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 3u);
}

TEST_F(WalTest, ZerosToTheBlockEndBeforeCheckpointRecordRefuseToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    appendZerosAndRecord(walPath, emptyFramesToBlockEnd(walPath),
        lbug::storage::CheckpointRecord{lbug::storage::WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION});
    const auto damagedWAL = readWALBytes(walPath);
    EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
    EXPECT_EQ(readWALBytes(walPath), damagedWAL);
}

// The hole can span several blocks.
TEST_F(WalTest, UnevenZerosBeforeCheckpointRecordRefuseToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto numZeros = unevenZerosToBlockEnd(walPath);
    ASSERT_NE(numZeros % EMPTY_FRAME_SIZE, 0u);
    const auto size = std::filesystem::file_size(walPath);
    for (const auto numBlocks : {0, 2}) {
        std::filesystem::resize_file(walPath, size);
        appendZerosAndRecord(walPath, numZeros + numBlocks * WAL_BLOCK_SIZE,
            lbug::storage::CheckpointRecord{lbug::storage::WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION});
        const auto damagedWAL = readWALBytes(walPath);
        EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
        EXPECT_EQ(readWALBytes(walPath), damagedWAL);
    }
}

// Zeros of any length end where the next record starts, also when they stop inside a later block.
TEST_F(WalTest, RecordAfterZerosOfAnyLengthIsFound) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto syncedWAL = readWALBytes(walPath);
    const auto toBlockEnd = walBlockEnd(walPath) - syncedWAL.size();
    ASSERT_GT(toBlockEnd, 64u);
    const lbug::storage::BeginTransactionRecord ordinary;
    const lbug::storage::CheckpointRecord checkpoint{
        lbug::storage::WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION};
    const auto refusesToOpen = [&](uint64_t numZeros, const lbug::storage::WALRecord& record) {
        std::filesystem::resize_file(walPath, syncedWAL.size());
        appendZerosAndRecord(walPath, numZeros, record);
        const auto damagedWAL = readWALBytes(walPath);
        try {
            createDBAndConn();
        } catch (const Exception&) {
            return readWALBytes(walPath) == damagedWAL;
        }
        EXPECT_EQ(tornTailTableCount(*conn), 3u);
        EXPECT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
        conn.reset();
        database.reset();
        return false;
    };
    for (const uint64_t numZeros : {8, 12, 16, 20, 31}) {
        EXPECT_TRUE(refusesToOpen(numZeros, ordinary)) << numZeros;
        EXPECT_TRUE(refusesToOpen(numZeros, checkpoint)) << numZeros;
    }
    for (const uint64_t intoNextBlock : {1, 16, 100}) {
        EXPECT_FALSE(refusesToOpen(toBlockEnd + intoNextBlock, ordinary)) << intoNextBlock;
        EXPECT_TRUE(refusesToOpen(toBlockEnd + intoNextBlock, checkpoint)) << intoNextBlock;
    }
}

// Zeros that stop inside the block are not what a lost block leaves.
TEST_F(WalTest, ZerosEndingInsideABlockRefuseToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto blockEnd = walBlockEnd(walPath);
    ASSERT_GT(blockEnd - std::filesystem::file_size(walPath), 64u);
    const lbug::storage::BeginTransactionRecord record;
    appendZerosAndRecord(walPath, 2 * EMPTY_FRAME_SIZE, record);
    while (std::filesystem::file_size(walPath) <= blockEnd) {
        appendWALRecord(walPath, record, true);
    }
    const auto damagedWAL = readWALBytes(walPath);
    EXPECT_THROW(createDBAndConn(), lbug::common::Exception);
    EXPECT_EQ(readWALBytes(walPath), damagedWAL);
}

// A damaged record whose own data holds an aligned block of zeros is taken for a hole, so lenient
// replay drops it and the commits after it: group commit can leave later commits of the same sync
// intact after a real hole, so the rule cannot tell the two apart.
TEST_F(WalTest, ZeroBlockInsideEarlierCommitDropsLaterCommits) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    commitLargeTornTailRecord(*conn);
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn4(id INT64 PRIMARY KEY)")->isSuccess());
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_NO_FATAL_FAILURE(zeroBlockInLargestRecord(walPath));
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 4u);
}

// A checkpoint starts only after every earlier commit was synced, so damage before a CHECKPOINT
// record is not a torn tail, even a block of zeros. Truncating the WAL there would apply
// transactions twice, so the refusal says not to.
TEST_F(WalTest, DamageBeforeCheckpointRecordRefusesToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    commitLargeTornTailRecord(*conn);
    // A reader open during CHECKPOINT keeps the CHECKPOINT record in the active WAL.
    auto reader = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE torn4(id INT64 PRIMARY KEY)")->isSuccess());
    reader.reset();
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_NO_FATAL_FAILURE(zeroBlockInLargestRecord(walPath));
    const auto damagedWAL = readWALBytes(walPath);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(),
                    testing::HasSubstr("Do not truncate it: a CHECKPOINT record follows"));
                throw;
            }
        },
        lbug::common::Exception);
    EXPECT_EQ(readWALBytes(walPath), damagedWAL);
}

// An intact record that cannot be read, such as one of a type this build does not know, is not a
// torn tail either, even as the last record.
TEST_F(WalTest, IntactRecordOfUnknownTypeRefusesToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || !systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    // Larger than the 1 MiB read window, so its checksum is verified in chunks.
    UnknownTypeWALRecord record;
    record.ownerCatalogName = std::string((2 << 20) + 1, 'x');
    appendWALRecord(walPath, record, true);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(),
                    testing::HasSubstr("matches its checksum but cannot be replayed"));
                throw;
            }
        },
        lbug::common::Exception);
}

// Without checksums a record that does not decode cannot be told from damage, so as the last
// record it is dropped as a torn tail.
TEST_F(WalTest, UndecodableLastRecordWithoutChecksumsIsATornTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    systemConfig->enableChecksums = false;
    createDBAndConn();
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    appendWALRecord(walPath, UnknownTypeWALRecord{}, false);
    createDBAndConn();
    EXPECT_EQ(tornTailTableCount(*conn), 3u);
}

// Followed by a record that decodes, it is not a torn tail.
TEST_F(WalTest, UndecodableRecordBeforeDecodableRecordWithoutChecksumsRefusesToOpen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    systemConfig->enableChecksums = false;
    createDBAndConn();
    commitTornTailTables(*conn);
    conn.reset();
    database.reset();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    appendWALRecord(walPath, UnknownTypeWALRecord{}, false);
    appendWALRecord(walPath, lbug::storage::CommitRecord{}, false);
    EXPECT_THROW(
        {
            try {
                createDBAndConn();
            } catch (std::exception& e) {
                EXPECT_THAT(e.what(), testing::HasSubstr("intact records follow"));
                throw;
            }
        },
        lbug::common::Exception);
}

TEST_F(WalTest, WALFileLeftoverFromPreviousDBNewReadOnlyDB) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");

    // Delete the DB file but keep the WAL
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::exists(databasePath));
    std::filesystem::remove(databasePath);

    // Recreate the DB then close it
    ASSERT_FALSE(std::filesystem::exists(databasePath));
    auto createEmptyDB = [&]() {
        database = std::make_unique<lbug::main::Database>(databasePath, *systemConfig);
    };
    // When opening an empty read-only DB we don't write the header
    // This shouldn't cause any crashes when deserializing
    systemConfig->readOnly = true;
    // Creating a new empty DB file bypasses the empty read-only DB check
    std::ofstream ofs(databasePath);
    ofs.close();

    // When loading the DB, replaying should fail
    EXPECT_THROW(createEmptyDB(), RuntimeException);
}

void WalTest::testStrayWALFile(const std::function<void()>& setupNewDBFunc) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }

    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");

    // Delete the DB file but keep the WAL
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::exists(databasePath));
    std::filesystem::remove(databasePath);

    // temporarily rename the WAL file so that replay doesn't immediately trigger
    auto tmpWALPath = walFilePath + "__";
    std::filesystem::rename(walFilePath, tmpWALPath);

    // Recreate the DB then close it
    createDBAndConn();
    setupNewDBFunc();
    conn.reset();
    database.reset();

    // Rename the WAL to the original
    ASSERT_FALSE(std::filesystem::exists(walFilePath));
    std::filesystem::rename(tmpWALPath, walFilePath);

    // When loading the DB, replaying should fail
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

TEST_F(WalTest, WALFileLeftoverFromPreviousDBExistingDB) {
    testStrayWALFile([]() {});
}

TEST_F(WalTest, WALFileLeftoverFromPreviousDBNewDBCOPYWithoutCheckpoint) {
    testStrayWALFile([this]() {
        conn->query("CALL force_checkpoint_on_close=false");
        conn->query("create node table Comment (id int64, creationDate INT64, locationIP STRING, "
                    "browserUsed STRING, content STRING, length INT32, PRIMARY KEY (id));");
        conn->query(std::format("COPY Comment FROM '{}/dataset/ldbc-sf01/Comment.csv'",
            LBUG_ROOT_DIRECTORY));
    });
}

TEST_F(WalTest, WALFileLeftoverFromPreviousDBNewDBCOPYWithoutCheckpointReadOnly) {
    testStrayWALFile([this]() {
        conn->query("CALL force_checkpoint_on_close=false");
        conn->query("create node table Comment (id int64, creationDate INT64, locationIP STRING, "
                    "browserUsed STRING, content STRING, length INT32, PRIMARY KEY (id));");
        conn->query(std::format("COPY Comment FROM '{}/dataset/ldbc-sf01/Comment.csv'",
            LBUG_ROOT_DIRECTORY));
        systemConfig->readOnly = true;
    });
}

// Similar to CorruptedWALTailTruncated2, but with multiple transactions and then recovering from
// the WAL file again. This should recover the tables that were created after the database's first
// recovering from the corrupted WAL.
TEST_F(WalTest, CorruptedWALTailTruncated2RecoverTwice) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test3(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test4(id INT64 PRIMARY KEY, name STRING);");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 10);
    // Truncate the last 10 bytes of the WAL file.
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);
    // Restart to recover from the corrupted WAL file.
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 3);
    // Continue with some more writes to the WAL.
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test5(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE test6(id INT64 PRIMARY KEY, name STRING);");
    // Recover again from the same WAL file.
    createDBAndConn();
    res = conn->query("CALL show_tables() WHERE name STARTS WITH 'test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 5);
}

TEST_F(WalTest, ReadOnlyRecoveryFromExistingWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE (:test {id: 1, name: 'Alice'});");
    conn->query("CREATE (:test {id: 2, name: 'Bob'});");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);

    // Restart in read-only mode
    systemConfig->readOnly = true;
    createDBAndConn();
    auto res = conn->query("MATCH (n:test) RETURN n.id ORDER BY n.id;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 2);
    // WAL file should still exist in read-only mode
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
}

TEST_F(WalTest, ReadOnlyRecoveryFromCorruptedWALTail) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE (:test {id: 1, name: 'Alice'});");
    conn->query("CREATE (:test {id: 2, name: 'Bob'});");
    conn->query("CREATE (:test {id: 3, name: 'Charlie'});");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 10);

    // Truncate the last 10 bytes of the WAL file to simulate corruption
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);

    // Restart in read-only mode
    systemConfig->readOnly = true;
    createDBAndConn();
    auto res = conn->query("MATCH (n:test) RETURN n.id ORDER BY n.id;");
    ASSERT_TRUE(res->isSuccess());
    // Should still recover up to the last valid record
    ASSERT_GE(res->getNumTuples(), 0);
    // WAL file should remain unchanged in read-only mode
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
}

TEST_F(WalTest, ReadOnlyRecoveryWithShadowFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE (:test {id: 1, name: 'Alice'});");
    conn->query("COMMIT;");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    auto shadowFilePath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);

    // Create a shadow file (simulating checkpoint in progress)
    std::ofstream file(shadowFilePath);
    file << "shadow file content";
    file.close();
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::exists(shadowFilePath));

    // Restart in read-only mode
    systemConfig->readOnly = true;
    EXPECT_THROW(createDBAndConn(), RuntimeException);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::exists(shadowFilePath));
}

TEST_F(WalTest, ReadOnlyRecoveryWithCheckpointWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    auto checkpointWalFilePath =
        lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath);

    std::ofstream file(checkpointWalFilePath);
    file.close();
    ASSERT_TRUE(std::filesystem::exists(checkpointWalFilePath));

    systemConfig->readOnly = true;
    EXPECT_THROW(createDBAndConn(), RuntimeException);
    ASSERT_TRUE(std::filesystem::exists(checkpointWalFilePath));
}

TEST_F(WalTest, ReadOnlyRecoveryEmptyWALFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);

    // Make WAL file empty
    std::filesystem::resize_file(walFilePath, 0);

    // Restart in read-only mode
    systemConfig->readOnly = true;
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
    // Empty WAL file should still exist in read-only mode
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
}

TEST_F(WalTest, ReadOnlyRecoveryNoWALFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    auto walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walFilePath));
    ASSERT_TRUE(std::filesystem::file_size(walFilePath) > 0);

    // Remove WAL file
    std::filesystem::remove(walFilePath);
    ASSERT_FALSE(std::filesystem::exists(walFilePath));

    // Restart in read-only mode
    systemConfig->readOnly = true;
    createDBAndConn();
    auto res = conn->query("CALL show_tables() WHERE name='test' RETURN *;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 0);
}

// Regression test for https://github.com/LadybugDB/ladybug/issues/771.
// A single WAL record larger than the 4KB checksum entry buffer must survive
// WAL replay. ChecksumWriter/ChecksumReader used to discard the already
// buffered bytes when growing the entry buffer, corrupting the record framing
// (writer) and failing checksum verification (reader).
TEST_F(WalTest, LargeWALRecordReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    systemConfig->throwOnWalReplayFailure = true;
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, content STRING);");
    const std::string big(5000, 'x');
    {
        // Destroy the result before tearing down the DB below.
        auto insertRes = conn->query(std::format("CREATE (:test {{id: 1, content: '{}'}});", big));
        ASSERT_TRUE(insertRes->isSuccess()) << insertRes->getErrorMessage();
    }
    conn.reset();
    database.reset();

    createDBAndConn();
    auto res = conn->query("MATCH (n:test) RETURN n.content;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNumTuples(), 1);
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), big);
}

// Same as above, but the original Database is still alive when the second one
// replays the WAL (e.g. undisposed handles keeping the first instance around).
TEST_F(WalTest, LargeWALRecordReplayWithPreviousDBAlive) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, content STRING);");
    const std::string big(5000, 'x');
    {
        auto insertRes = conn->query(std::format("CREATE (:test {{id: 1, content: '{}'}});", big));
        ASSERT_TRUE(insertRes->isSuccess()) << insertRes->getErrorMessage();
    }

    lbug::main::SystemConfig roConfig = *systemConfig;
    roConfig.readOnly = true;
    roConfig.throwOnWalReplayFailure = true;
    auto db2 = std::make_unique<lbug::main::Database>(databasePath, roConfig);
    auto conn2 = std::make_unique<lbug::main::Connection>(db2.get());
    auto res = conn2->query("MATCH (n:test) RETURN n.content;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNumTuples(), 1);
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), big);
}

class FrozenWALRecoveryTest : public WalTest {
protected:
    void SetUp() override {
        WalTest::SetUp();
        if (inMemMode || systemConfig->checkpointThreshold == 0) {
            GTEST_SKIP();
        }
        walFilePath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
        frozenWALFilePath = lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath);
        ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        // From here on nothing is checkpointed unless a test (or recovery) asks for it, so the
        // WAL files are the only durable copy of the writes below.
        systemConfig->autoCheckpoint = false;
        systemConfig->forceCheckpointOnClose = false;
        createDBAndConn();
    }

    void closeDB() {
        conn.reset();
        database.reset();
    }

    void insertRange(int64_t start, int64_t end) const {
        auto res = conn->query(
            std::format("UNWIND range({}, {}) AS i CREATE (:test {{id: i}});", start, end - 1));
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }

    int64_t countTestNodes() const {
        auto res = conn->query("MATCH (n:test) RETURN COUNT(n);");
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        if (!res->isSuccess() || !res->hasNext()) {
            return -1;
        }
        return res->getNext()->getValue(0)->getValue<int64_t>();
    }

    int64_t queryCount(const std::string& query) const {
        auto res = conn->query(query);
        EXPECT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
        if (!res->isSuccess() || !res->hasNext()) {
            return -1;
        }
        return res->getNext()->getValue(0)->getValue<int64_t>();
    }

    void runQuery(const std::string& query) const {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    }

    std::string walFilePath;
    std::string frozenWALFilePath;
};

// A crash after a checkpoint rotated the WAL but before it wrote its CHECKPOINT record leaves a
// frozen WAL without a CHECKPOINT record. Recovery replays it; its records must stay durable
// until a checkpoint commits them, even if the recovered database is closed without one.
TEST_F(FrozenWALRecoveryTest, FrozenWALWithoutCheckpointRecordSurvivesSecondRecovery) {
    systemConfig->throwOnWalReplayFailure = true;
    insertRange(0, 100);
    closeDB();
    ASSERT_FALSE(std::filesystem::exists(frozenWALFilePath));
    std::filesystem::rename(walFilePath, frozenWALFilePath);

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 100);
    EXPECT_FALSE(std::filesystem::exists(frozenWALFilePath));
    closeDB();

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 100);
    insertRange(100, 150);
    closeDB();

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 150);
}

// A frozen WAL written with the other checksum setting is kept as well, also with
// throwOnWalReplayFailure false (the fixture's setting). The WAL is written with the setting
// flipped, the other direction from WALChecksumConfigMismatchNoThrow.
TEST_F(FrozenWALRecoveryTest, FrozenWALWithOtherChecksumSettingIsKept) {
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    createDBAndConn();
    insertRange(0, 100);
    closeDB();
    std::filesystem::rename(walFilePath, frozenWALFilePath);
    const auto walBytes = readFileBytes(frozenWALFilePath);
    ASSERT_FALSE(walBytes.empty());
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    expectChecksumSettingError();
    EXPECT_EQ(readFileBytes(frozenWALFilePath), walBytes);
    systemConfig->enableChecksums = !systemConfig->enableChecksums;
    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 100);
}

// Same as above, but writes committed after the interrupted checkpoint are in an active WAL next
// to the frozen one. Recovery must apply the frozen WAL first and keep both durable.
TEST_F(FrozenWALRecoveryTest, FrozenAndActiveWALSurviveSecondRecovery) {
    systemConfig->throwOnWalReplayFailure = true;
    const auto dataFileCopy = databasePath + ".before_frozen";
    const auto frozenWALCopy = databasePath + ".frozen_wal";
    insertRange(0, 100);
    closeDB();
    // The data file as of the interrupted checkpoint, and the WAL that checkpoint froze.
    std::filesystem::copy_file(databasePath, dataFileCopy);
    std::filesystem::copy_file(walFilePath, frozenWALCopy);

    // Produce an active WAL that holds only writes made after the frozen WAL's records.
    createDBAndConn();
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    insertRange(100, 150);
    closeDB();
    ASSERT_TRUE(std::filesystem::exists(walFilePath));

    std::filesystem::copy_file(dataFileCopy, databasePath,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(frozenWALCopy, frozenWALFilePath);

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 150);
    EXPECT_FALSE(std::filesystem::exists(frozenWALFilePath));
    closeDB();

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 150);
    insertRange(150, 160);
    closeDB();

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 160);
}

// A frozen WAL without a CHECKPOINT record whose last transaction is torn. Only the committed
// prefix is recovered, and it must recover the same way on every later open.
TEST_F(FrozenWALRecoveryTest, FrozenWALWithTornTailRecoversConsistently) {
    systemConfig->throwOnWalReplayFailure = false;
    insertRange(0, 100);
    insertRange(100, 200);
    closeDB();
    ASSERT_GT(std::filesystem::file_size(walFilePath), 10u);
    std::filesystem::resize_file(walFilePath, std::filesystem::file_size(walFilePath) - 10);
    std::filesystem::rename(walFilePath, frozenWALFilePath);

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 100);
    closeDB();

    systemConfig->throwOnWalReplayFailure = true;
    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 100);
    insertRange(100, 200);
    closeDB();

    createDBAndConn();
    EXPECT_EQ(countTestNodes(), 200);
}

// The frozen WAL creates tables and data that the active WAL then deletes, updates and links to.
// Replaying the active WAL without the frozen WAL's records does not just lose rows: it refers to
// tables that do not exist. A stale shadow file models the interrupted checkpoint's pages.
TEST_F(FrozenWALRecoveryTest, FrozenWALWithDDLAndDependentActiveWALSurvivesRecoveries) {
    systemConfig->throwOnWalReplayFailure = true;
    const auto dataFileCopy = databasePath + ".before_frozen";
    const auto frozenWALCopy = databasePath + ".frozen_wal";
    const auto shadowFilePath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);

    runQuery("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);");
    runQuery("CREATE REL TABLE K(FROM P TO P);");
    runQuery("UNWIND range(0, 2999) AS i CREATE (:P {id: i, v: 0});");
    runQuery("UNWIND range(0, 2998) AS i MATCH (a:P {id: i}), (b:P {id: i + 1}) "
             "CREATE (a)-[:K]->(b);");
    closeDB();
    std::filesystem::copy_file(databasePath, dataFileCopy);
    std::filesystem::copy_file(walFilePath, frozenWALCopy);

    createDBAndConn();
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    runQuery("MATCH (p:P {id: 0}) DETACH DELETE p;");
    runQuery("MATCH (p:P) WHERE p.id >= 1 AND p.id <= 100 SET p.v = 7;");
    runQuery("CREATE (:P {id: 3000, v: 1});");
    runQuery("MATCH (a:P {id: 3000}), (b:P {id: 5}) CREATE (a)-[:K]->(b);");
    runQuery("UNWIND range(3001, 3099) AS i CREATE (:P {id: i, v: 2});");
    closeDB();
    ASSERT_TRUE(std::filesystem::exists(walFilePath));

    std::filesystem::copy_file(dataFileCopy, databasePath,
        std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(frozenWALCopy, frozenWALFilePath);
    {
        std::ofstream shadow(shadowFilePath, std::ios::binary);
        const std::string garbage(2 * LBUG_PAGE_SIZE, '\xAB');
        shadow.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    }

    const auto checkState = [&]() {
        EXPECT_EQ(queryCount("MATCH (p:P) RETURN COUNT(p);"), 3099);
        EXPECT_EQ(queryCount("MATCH (:P)-[k:K]->(:P) RETURN COUNT(k);"), 2999);
        EXPECT_EQ(queryCount("MATCH (p:P) WHERE p.v = 7 RETURN COUNT(p);"), 100);
        EXPECT_EQ(queryCount("MATCH (p:P) WHERE p.v = 2 RETURN COUNT(p);"), 99);
        EXPECT_EQ(queryCount("MATCH (p:P {id: 0}) RETURN COUNT(p);"), 0);
        EXPECT_EQ(queryCount("MATCH (:P {id: 3000})-[:K]->(b:P {id: 5}) RETURN COUNT(b);"), 1);
        EXPECT_EQ(queryCount("MATCH (a:P {id: 0})-[:K]->() RETURN COUNT(a);"), 0);
    };
    for (auto reopen = 0; reopen < 3; reopen++) {
        createDBAndConn();
        checkState();
        EXPECT_FALSE(std::filesystem::exists(frozenWALFilePath));
        EXPECT_FALSE(std::filesystem::exists(shadowFilePath));
        closeDB();
    }

    createDBAndConn();
    runQuery("CREATE (:P {id: 0, v: 3});");
    EXPECT_FALSE(conn->query("CREATE (:P {id: 1, v: 3});")->isSuccess());
    closeDB();
    createDBAndConn();
    EXPECT_EQ(queryCount("MATCH (p:P) RETURN COUNT(p);"), 3100);
    EXPECT_EQ(queryCount("MATCH (p:P {id: 0}) WHERE p.v = 3 RETURN COUNT(p);"), 1);
}

// A rel property dropped right before a crash lives only in the WAL. After the reopen
// replays the DROP, an explicit CHECKPOINT followed by re-adding the property must fill
// the re-added column with its default, not resurrect the dropped values. The replayed
// DROP has to mark the rel table changed exactly like the normal DROP path does;
// otherwise the post-reopen checkpoint skips the rel table while the catalog column IDs
// are still vacuumed, and the re-added property aliases the stale column slot.
// NOTE: the endpoints are labeled (a:P)/(b:P) on purpose. Anonymous () endpoints bind
// every node table in the fixture database (including the tinysnb tables loaded by
// ApiTest, whose UPPERCASE ID primary key collides case-insensitively with P's id),
// which trips an unrelated pre-existing crash in CountRelTableOptimizer on the mixed-case
// primary-key property. Labeling keeps this test focused on the WAL-replay scenario.
TEST_F(FrozenWALRecoveryTest, RelDropPropertyReplayedFromWALThenCheckpointThenAdd) {
    runQuery("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    runQuery("CREATE REL TABLE K(FROM P TO P, w INT64);");
    runQuery("UNWIND range(1, 3) AS i CREATE (:P {id: i});");
    runQuery("MATCH (a:P), (b:P) WHERE b.id = a.id % 3 + 1 CREATE (a)-[:K {w: -5}]->(b);");
    runQuery("CHECKPOINT;");
    runQuery("ALTER TABLE K DROP w;");
    closeDB();

    createDBAndConn();
    runQuery("CHECKPOINT;");
    runQuery("ALTER TABLE K ADD w INT64 DEFAULT 1;");
    {
        auto res = conn->query("MATCH (a:P)-[k:K]->(b:P) RETURN k.w, count(*);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_TRUE(res->hasNext());
        auto tuple = res->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 3);
        EXPECT_FALSE(res->hasNext());
    }
    closeDB();

    createDBAndConn();
    EXPECT_EQ(queryCount("MATCH (a:P)-[k:K]->(b:P) WHERE k.w = 1 RETURN COUNT(k);"), 3);
}

struct ExtensionIndexAuxInfo final : lbug::catalog::IndexAuxInfo {
    std::unique_ptr<lbug::catalog::IndexAuxInfo> copy() override {
        return std::make_unique<ExtensionIndexAuxInfo>();
    }
    std::string toCypher(const lbug::catalog::IndexCatalogEntry&,
        const lbug::catalog::ToCypherInfo&) const override {
        return "";
    }
};

// An index entry of an extension index type is replayed with its auxiliary info still serialized.
TEST_F(WalTest, ReplayIndexEntryOfUnloadedExtension) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    auto* catalog = lbug::catalog::Catalog::Get(*getClientContext(*conn));
    auto* transaction = Transaction::Get(*getClientContext(*conn));
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, "test");
    catalog->createIndex(transaction,
        std::make_unique<lbug::catalog::IndexCatalogEntry>("EXT", tableEntry->getTableID(), "idx",
            std::vector{tableEntry->getPropertyID("name")},
            std::make_unique<ExtensionIndexAuxInfo>()));
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    createDBAndConn();
    auto res = conn->query("CALL show_indexes() WHERE table_name = 'test' RETURN table_name, "
                           "index_name, index_type, extension_loaded ORDER BY index_name;");
    ASSERT_TRUE(res->isSuccess()) << res->toString();
    ASSERT_EQ(res->getNumTuples(), 2);
    ASSERT_EQ(res->getNext()->toString(), "test|_PK|HASH|True\n");
    ASSERT_EQ(res->getNext()->toString(), "test|idx|EXT|False\n");
}
