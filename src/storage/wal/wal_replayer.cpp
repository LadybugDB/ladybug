#include "storage/wal/wal_replayer.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "catalog/catalog.h"
#include "common/checksum.h"
#include "common/constants.h"
#include "common/exception/buffer_manager.h"
#include "common/exception/checkpoint.h"
#include "common/exception/internal.h"
#include "common/exception/io.h"
#include "common/exception/runtime.h"
#include "common/file_system/file_info.h"
#include "common/file_system/file_system.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffered_file.h"
#include "common/string_utils.h"
#include "common/system_message.h"
#include "common/type_utils.h"
#include "common/types/types.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/checkpointer.h"
#include "storage/database_header.h"
#include "storage/file_db_id_utils.h"
#include "storage/local_storage/local_rel_table.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/wal/checksum_reader.h"
#include "storage/wal/wal.h"
#include "storage/wal/wal_record.h"
#include "transaction/transaction_context.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

static constexpr std::string_view checksumMismatchMessage =
    "Checksum verification failed, the WAL file is corrupted.";
static constexpr std::string_view readOnlyCheckpointInProgressMessage =
    "Cannot open database in read-only mode while checkpoint recovery is pending. If another "
    "process is checkpointing, retry after it finishes; otherwise reopen in read-write mode to "
    "complete recovery before reopening read-only.";

static std::string unsupportedCheckpointFormatMessage(uint64_t version) {
    return std::format("unsupported checkpoint format version {} (this release supports up to {}). "
                       "Reopen the database with the newer Ladybug release that wrote it and let "
                       "recovery finish. Do not delete the WAL or shadow files; they hold "
                       "committed pages.",
        version, WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION);
}

namespace {
class ReplayOwnerScope {
public:
    ReplayOwnerScope(main::DatabaseManager& dbManager, catalog::Catalog* ownerCatalog)
        : dbManager{dbManager}, previous{dbManager.getReplayOwnerCatalog()} {
        dbManager.setReplayOwnerCatalog(ownerCatalog);
    }
    ~ReplayOwnerScope() { dbManager.setReplayOwnerCatalog(previous); }

    ReplayOwnerScope(const ReplayOwnerScope&) = delete;
    ReplayOwnerScope& operator=(const ReplayOwnerScope&) = delete;

private:
    main::DatabaseManager& dbManager;
    catalog::Catalog* previous;
};
enum class PinnedCheckpointMarker : uint8_t { NONE, LEGACY, APPLIED };
} // namespace

static bool isInAbortedBlock(const std::vector<WALReplayer::AbortedBlock>& abortedBlocks,
    uint64_t offset) {
    const auto next = std::upper_bound(abortedBlocks.begin(), abortedBlocks.end(), offset,
        [](uint64_t value, const WALReplayer::AbortedBlock& block) { return value < block.start; });
    return next != abortedBlocks.begin() && offset < std::prev(next)->end;
}

// See StorageUtils::getPinnedCheckpointMarkerPath.
static PinnedCheckpointMarker readPinnedCheckpointMarker(main::ClientContext& clientContext) {
    auto* vfs = VirtualFileSystem::GetUnsafe(clientContext);
    const auto markerPath =
        StorageUtils::getPinnedCheckpointMarkerPath(clientContext.getDatabasePath());
    if (!vfs->fileOrPathExists(markerPath, &clientContext)) {
        return PinnedCheckpointMarker::NONE;
    }
    auto fileInfo = vfs->openFile(markerPath, FileOpenFlags(FileFlags::READ_ONLY), &clientContext);
    if (fileInfo->getFileSize() != 1) {
        return PinnedCheckpointMarker::NONE;
    }
    uint8_t content = 0;
    fileInfo->readFromFile(&content, 1, 0);
    switch (content) {
    case StorageUtils::PINNED_CHECKPOINT_MARKER_APPLIED:
        return PinnedCheckpointMarker::APPLIED;
    case StorageUtils::PINNED_CHECKPOINT_MARKER_LEGACY:
        return PinnedCheckpointMarker::LEGACY;
    default:
        return PinnedCheckpointMarker::NONE;
    }
}

// An empty WAL file counts as no WAL in prepareGraphCheckpoint, so it does here too.
static bool hasNonEmptyFile(VirtualFileSystem* vfs, const std::string& path,
    main::ClientContext& clientContext) {
    if (!vfs->fileOrPathExists(path, &clientContext)) {
        return false;
    }
    auto fileInfo = vfs->openFile(path, FileOpenFlags(FileFlags::READ_ONLY), &clientContext);
    return fileInfo->getFileSize() > 0;
}

// Whether a named graph has a WAL of its own; partition subgraphs share the main WAL. Both the
// active and frozen WALs count: prepareGraphCheckpoint inspects both. Keep in sync with the
// partition-subgraph filter in DatabaseManager::loadGraphsFromCatalog.
static bool anyGraphHasWAL(main::ClientContext& clientContext) {
    auto* catalog = clientContext.getDatabase()->getCatalog();
    auto* vfs = VirtualFileSystem::GetUnsafe(clientContext);
    for (auto* graphEntry : catalog->getGraphEntries(&DUMMY_CHECKPOINT_TRANSACTION)) {
        const auto& graphName = graphEntry->getName();
        if (catalog->containsTable(&DUMMY_CHECKPOINT_TRANSACTION, graphName)) {
            continue;
        }
        const auto graphPath =
            StorageUtils::getGraphPath(clientContext.getDatabasePath(), graphName);
        if (hasNonEmptyFile(vfs, StorageUtils::getWALFilePath(graphPath), clientContext) ||
            hasNonEmptyFile(vfs, StorageUtils::getCheckpointWALFilePath(graphPath),
                clientContext)) {
            return true;
        }
    }
    return false;
}

static void removePartitionChildShadowFiles(main::ClientContext& clientContext) {
    auto* dbManager = main::DatabaseManager::Get(clientContext);
    if (dbManager == nullptr) {
        return;
    }
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    std::string removedShadowPath;
    for (auto* sm : dbManager->getPartitionStorageRegistry()->getAllManagers()) {
        const auto path = StorageUtils::getShadowFilePath(sm->getDatabasePath());
        if (vfs->fileOrPathExists(path, &clientContext)) {
            if (clientContext.getDBConfig()->readOnly) {
                throw RuntimeException(std::format("{} Pending recovery file: {}.",
                    readOnlyCheckpointInProgressMessage, path));
            }
            vfs->removeFileIfExists(path, &clientContext);
            removedShadowPath = path;
        }
    }
    if (!removedShadowPath.empty()) {
        vfs->syncParentDirectory(removedShadowPath);
    }
}

static void recoverGraphCheckpoints(main::ClientContext& clientContext,
    bool mainCheckpointCommitted, bool checkpointBundle,
    std::optional<uuid> legacyCheckpointDatabaseID = std::nullopt) {
    auto* databaseManager = main::DatabaseManager::Get(clientContext);
    if (databaseManager != nullptr) {
        databaseManager->loadGraphsFromCatalog(MemoryManager::Get(clientContext), &clientContext,
            mainCheckpointCommitted, checkpointBundle, legacyCheckpointDatabaseID);
    }
}

static bool replayPendingGraphWALs(main::ClientContext& clientContext) {
    auto* databaseManager = main::DatabaseManager::Get(clientContext);
    if (databaseManager != nullptr) {
        return databaseManager->replayPendingGraphWALs(&clientContext);
    }
    return false;
}

static void removeGraphCheckpointShadows(main::ClientContext& clientContext) {
    auto* databaseManager = main::DatabaseManager::Get(clientContext);
    if (databaseManager == nullptr) {
        return;
    }
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    std::string removedShadowPath;
    for (auto* graph : databaseManager->getGraphs()) {
        auto* storageManager = graph->getStorageManager();
        if (storageManager->isReadOnly()) {
            continue;
        }
        const auto shadowFilePath =
            StorageUtils::getShadowFilePath(storageManager->getDatabasePath());
        if (vfs->fileOrPathExists(shadowFilePath, &clientContext)) {
            vfs->removeFileIfExists(shadowFilePath, &clientContext);
            removedShadowPath = shadowFilePath;
        }
    }
    if (!removedShadowPath.empty()) {
        vfs->syncParentDirectory(removedShadowPath);
    }
}

static uuid readPersistedDatabaseID(StorageManager& storageManager) {
    const auto header =
        DatabaseHeader::readDatabaseHeader(*storageManager.getDataFH()->getFileInfo());
    if (!header.has_value()) {
        throw InternalException(
            std::format("Found checkpoint recovery artifacts for database {} but no valid "
                        "database header. The database is corrupted, please recreate it.",
                storageManager.getDatabasePath()));
    }
    return header->databaseID;
}

WALReplayer::WALReplayer(main::ClientContext& clientContext) : clientContext{clientContext} {
    walPath = StorageUtils::getWALFilePath(clientContext.getDatabasePath());
    checkpointWalPath = StorageUtils::getCheckpointWALFilePath(clientContext.getDatabasePath());
    shadowFilePath = StorageUtils::getShadowFilePath(clientContext.getDatabasePath());
}

uuid WALReplayer::readShadowDatabaseID(const std::string& path) const {
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    auto fileInfo = vfs->openFile(path, FileOpenFlags(FileFlags::READ_ONLY), &clientContext);
    if (fileInfo->getFileSize() < sizeof(ShadowFileHeader)) {
        throw RuntimeException(
            std::format("Cannot replay shadow file {}: file is too small.", path));
    }
    ShadowFileHeader header;
    fileInfo->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    return header.databaseID;
}

void WALReplayer::throwIfShadowOwnedByAnotherDatabase() const {
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    if (!vfs->fileOrPathExists(shadowFilePath, &clientContext)) {
        return;
    }
    auto* mainStorageManager = clientContext.getDatabase()->getStorageManager();
    if (mainStorageManager->getDataFH() == nullptr) {
        // The data file is gone, so there is nothing of this database left to protect.
        return;
    }
    auto fileInfo =
        vfs->openFile(shadowFilePath, FileOpenFlags(FileFlags::READ_ONLY), &clientContext);
    if (fileInfo->getFileSize() < sizeof(ShadowFileHeader)) {
        return;
    }
    ShadowFileHeader header;
    fileInfo->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    if (header.databaseID.value != ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value) {
        // Pre-bundle-format shadows are never parent-owned, and their unstamped owner field is
        // indistinguishable from garbage.
        return;
    }
    const uuid nullID{0};
    if (header.ownerDatabaseID.value == nullID.value) {
        return;
    }
    const auto ownHeader =
        DatabaseHeader::readDatabaseHeader(*mainStorageManager->getDataFH()->getFileInfo());
    const auto ownDatabaseID = ownHeader.has_value() ? ownHeader->databaseID : nullID;
    if (header.ownerDatabaseID.value == ownDatabaseID.value) {
        return;
    }
    throw RuntimeException(std::format(
        "Cannot safely open database file {}: its shadow file {} holds a pending checkpoint "
        "bundle owned by another database. Removing or replaying that bundle here could destroy "
        "committed data, so the database and its WAL and shadow files are left untouched. Do "
        "not delete them. Reopen the database that owns the bundle so it can finish recovery, "
        "then open this database file again.",
        clientContext.getDatabasePath(), shadowFilePath));
}

static WALHeader readWALHeader(Deserializer& deserializer) {
    WALHeader header{};
    deserializer.deserializeValue(header.databaseID);

    // It is possible to read a value other than 0/1 when deserializing the flag
    // This causes some weird behaviours with some toolchains so we manually do the conversion here
    uint8_t enableChecksumsBytes = 0;
    deserializer.deserializeValue(enableChecksumsBytes);
    header.enableChecksums = enableChecksumsBytes != 0;

    return header;
}

static Deserializer initDeserializer(FileInfo& fileInfo, main::ClientContext& clientContext,
    bool enableChecksums) {
    if (enableChecksums) {
        return Deserializer{std::make_unique<ChecksumReader>(fileInfo,
            *MemoryManager::Get(clientContext), checksumMismatchMessage)};
    } else {
        return Deserializer{std::make_unique<BufferedFileReader>(fileInfo)};
    }
}

static void checkWALHeader(const WALHeader& walHeader, bool enableChecksums) {
    if (enableChecksums != walHeader.enableChecksums) {
        throw RuntimeException(std::format(
            "The database you are trying to open was serialized with enableChecksums={0} but you "
            "are trying to open it with enableChecksums={1}. Please open your database using the "
            "correct enableChecksums config. If you wish to change this for your database, please "
            "use the export/import functionality. If this database never used "
            "enableChecksums={0}, the WAL file is corrupted or belongs to another database.",
            TypeUtils::toString(walHeader.enableChecksums), TypeUtils::toString(enableChecksums)));
    }
}

// UUID::generateRandomUUID sets the version and variant bits, so no header the engine writes is
// all zeros. A zero header was never written, as a power loss before the WAL's first write
// reaches disk can leave it, or was wiped; either way recovery cannot replay past it.
static bool isZeroWALHeader(const WALHeader& walHeader) {
    const uuid nullID{0};
    return walHeader.databaseID.value == nullID.value && !walHeader.enableChecksums;
}

static uint64_t getReadOffset(Deserializer& deSer, bool enableChecksums) {
    if (enableChecksums) {
        return deSer.getReader()->cast<ChecksumReader>()->getReadOffset();
    } else {
        return deSer.getReader()->cast<BufferedFileReader>()->getReadOffset();
    }
}

// A failed read or allocation says nothing about the bytes being replayed, so lenient replay must
// not take it for damage or a torn tail.
static bool isReadOrAllocationFailure(const std::exception& e) {
    return dynamic_cast<const IOException*>(&e) != nullptr ||
           dynamic_cast<const BufferManagerException*>(&e) != nullptr ||
           dynamic_cast<const std::bad_alloc*>(&e) != nullptr;
}

// Reads the header with the plain reader whatever the checksum setting: ChecksumWriter writes an
// object's bytes before its checksum, so the WAL starts with the header in both modes. An
// attached-graph WAL may have been written by a different session (e.g. a standalone graph
// session) whose checksum setting differs from the recovering session's, so its checksum flag
// must come from here. A torn header holds no acknowledged commits: with throwOnWalReplayFailure
// the error is rethrown, otherwise nullopt lets non-strict recovery retire the WAL. A failed read
// or allocation is rethrown in both modes, since the header may be intact.
static std::optional<WALHeader> tryReadWALHeader(FileInfo& fileInfo,
    main::ClientContext& clientContext, bool throwOnWalReplayFailure) {
    try {
        auto deserializer = initDeserializer(fileInfo, clientContext, false);
        deserializer.getReader()->onObjectBegin();
        const auto walHeader = readWALHeader(deserializer);
        deserializer.getReader()->onObjectEnd();
        return walHeader;
    } catch (const std::exception& e) {
        if (throwOnWalReplayFailure || isReadOrAllocationFailure(e)) {
            throw;
        }
        return std::nullopt;
    } catch (...) {
        if (throwOnWalReplayFailure) {
            throw;
        }
        return std::nullopt;
    }
}

static std::unique_ptr<FileInfo> tryAcquireReadOnlyCheckpointLock(
    main::ClientContext& clientContext, const std::string& lockPath) {
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    if (!vfs->fileOrPathExists(lockPath, &clientContext)) {
        return nullptr;
    }
    try {
        return vfs->openFile(lockPath, FileOpenFlags(FileFlags::READ_ONLY, FileLockType::READ_LOCK),
            &clientContext);
    } catch (const IOException&) {
        throw RuntimeException(std::string(readOnlyCheckpointInProgressMessage));
    }
}

static std::unique_ptr<FileInfo> acquireReadOnlyCheckpointApplyLock(
    main::ClientContext& clientContext) {
    if (!StorageManager::Get(clientContext)->isReadOnly()) {
        return nullptr;
    }
    const auto databasePath = clientContext.getDatabasePath();
    auto intentLock = tryAcquireReadOnlyCheckpointLock(clientContext,
        StorageUtils::getCheckpointIntentLockFilePath(databasePath));
    auto applyLock = tryAcquireReadOnlyCheckpointLock(clientContext,
        StorageUtils::getCheckpointApplyLockFilePath(databasePath));
    return applyLock;
}

static void throwIfReadOnlyCheckpointState(main::ClientContext& clientContext, bool hasFrozenWAL,
    const std::string& shadowFilePath) {
    if (!StorageManager::Get(clientContext)->isReadOnly()) {
        return;
    }
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    if (hasFrozenWAL || vfs->fileOrPathExists(shadowFilePath, &clientContext)) {
        throw RuntimeException(std::string(readOnlyCheckpointInProgressMessage));
    }
}

void WALReplayer::replay(bool throwOnWalReplayFailure, bool enableChecksums) const {
    cachedOwnerName.clear();
    cachedOwnerCatalog = nullptr;
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    auto* mainStorageManager = clientContext.getDatabase()->getStorageManager();
    if (!mainStorageManager->isReadOnly() &&
        vfs->fileOrPathExists(clientContext.getDatabasePath(), &clientContext)) {
        mainStorageManager->initDataFileHandle(vfs, &clientContext);
    }
    [[maybe_unused]] auto readOnlyCheckpointApplyLock =
        acquireReadOnlyCheckpointApplyLock(clientContext);
    Checkpointer checkpointer(clientContext);
    bool hasFrozenWAL = vfs->fileOrPathExists(checkpointWalPath, &clientContext);
    bool hasActiveWAL = vfs->fileOrPathExists(walPath, &clientContext);
    throwIfReadOnlyCheckpointState(clientContext, hasFrozenWAL, shadowFilePath);
    throwIfShadowOwnedByAnotherDatabase();

    if (!hasFrozenWAL && !hasActiveWAL) {
        removeFileAndSyncParentDirectory(shadowFilePath);
        checkpointer.readCheckpoint();
        removePartitionChildShadowFiles(clientContext);
        recoverGraphCheckpoints(clientContext, false, false);
        return;
    }

    if (hasFrozenWAL) {
        replayFrozenWAL(checkpointer, throwOnWalReplayFailure, enableChecksums);
    }
    if (hasActiveWAL) {
        replayActiveWAL(checkpointer, throwOnWalReplayFailure, enableChecksums,
            hasFrozenWAL /* checkpointRead */);
    }
}

WALReplayer::GraphRecoveryState WALReplayer::prepareGraphCheckpoint(StorageManager& storageManager,
    bool checkpointBundle, std::optional<uuid> checkpointDatabaseID) const {
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    const auto& databasePath = storageManager.getDatabasePath();
    const auto activeWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(databasePath);
    const bool hasActiveWAL = vfs->fileOrPathExists(activeWALPath, &clientContext);
    const bool hasFrozenWAL = vfs->fileOrPathExists(frozenWALPath, &clientContext);
    const bool hasShadow = vfs->fileOrPathExists(graphShadowPath, &clientContext);
    GraphRecoveryState recoveryState;
    if (checkpointBundle && !hasShadow) {
        throw RuntimeException(
            std::format("Cannot recover committed checkpoint: graph shadow file {} is missing.",
                graphShadowPath));
    }
    if (!hasActiveWAL && !hasFrozenWAL && !hasShadow) {
        return recoveryState;
    }

    const auto inspectWAL = [&](const std::string& path,
                                bool exists) -> std::optional<WALReplayInfo> {
        if (!exists) {
            return std::nullopt;
        }
        auto flags = FileFlags::READ_ONLY;
        if (!storageManager.isReadOnly()) {
            flags |= FileFlags::WRITE;
        }
        auto fileInfo = vfs->openFile(path, FileOpenFlags(flags), &clientContext);
        if (fileInfo->getFileSize() == 0) {
            return std::nullopt;
        }
        if (!storageManager.isReadOnly()) {
            syncWALFile(*fileInfo);
        }
        const auto persistedHeader = tryReadWALHeader(*fileInfo, clientContext,
            clientContext.getDBConfig()->throwOnWalReplayFailure);
        if (!persistedHeader.has_value()) {
            // The header is torn, so the WAL holds no acknowledged commits.
            return std::nullopt;
        }
        auto replayInfo = dryReplay(*fileInfo, clientContext.getDBConfig()->throwOnWalReplayFailure,
            persistedHeader->enableChecksums);
        if (!replayInfo.isLastRecordCheckpoint && replayInfo.offsetDeserialized == 0) {
            return std::nullopt;
        }
        if (replayInfo.checkpointFormatVersion > WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION) {
            throw RuntimeException(std::format("Cannot recover graph WAL {}: {}", path,
                unsupportedCheckpointFormatMessage(replayInfo.checkpointFormatVersion)));
        }
        const bool legacyCheckpointMarker =
            replayInfo.isLastRecordCheckpoint && replayInfo.checkpointFormatVersion == 0;
        if (!legacyCheckpointMarker) {
            const auto graphDatabaseID = readPersistedDatabaseID(storageManager);
            if (replayInfo.isLastRecordCheckpoint) {
                // The version 1 marker decides whether the sentinel-stamped shadow holds
                // committed pages, so the mismatch must not suggest deleting recovery files.
                if (replayInfo.walDatabaseID.value != graphDatabaseID.value) {
                    throw RuntimeException(std::format(
                        "Cannot recover committed graph checkpoint: WAL {} does not match the "
                        "Database ID of {}. Do not delete the WAL or shadow files; they hold "
                        "committed pages. Restore the database file they were written for.",
                        path, databasePath));
                }
            } else {
                FileDBIDUtils::verifyDatabaseID(*fileInfo, graphDatabaseID,
                    replayInfo.walDatabaseID);
            }
        }
        return replayInfo;
    };

    const auto frozenWAL = inspectWAL(frozenWALPath, hasFrozenWAL);
    const auto activeWAL = inspectWAL(activeWALPath, hasActiveWAL);
    const auto numCheckpointMarkers =
        static_cast<uint8_t>(frozenWAL.has_value() && frozenWAL->isLastRecordCheckpoint) +
        static_cast<uint8_t>(activeWAL.has_value() && activeWAL->isLastRecordCheckpoint);
    if (numCheckpointMarkers > 1) {
        throw RuntimeException(std::format(
            "Cannot recover graph {}: both active and frozen WALs contain checkpoint markers.",
            databasePath));
    }
    if (storageManager.isReadOnly() && (hasShadow || numCheckpointMarkers > 0)) {
        throw RuntimeException(
            std::format("{} Pending recovery file: {}.", readOnlyCheckpointInProgressMessage,
                hasShadow                                                  ? graphShadowPath :
                frozenWAL.has_value() && frozenWAL->isLastRecordCheckpoint ? frozenWALPath :
                                                                             activeWALPath));
    }

    recoveryState.retireFrozenWAL = hasFrozenWAL && (checkpointBundle || !frozenWAL.has_value() ||
                                                        frozenWAL->isLastRecordCheckpoint);
    recoveryState.retireActiveWAL = hasActiveWAL && (checkpointBundle || !activeWAL.has_value() ||
                                                        activeWAL->isLastRecordCheckpoint);

    if (checkpointBundle) {
        ShadowFile::replayShadowPageRecordsForStorageManager(clientContext, storageManager,
            checkpointDatabaseID);
        return recoveryState;
    }

    const bool graphCheckpointCommitted = numCheckpointMarkers == 1;
    if (graphCheckpointCommitted) {
        const auto& graphMarker =
            frozenWAL.has_value() && frozenWAL->isLastRecordCheckpoint ? *frozenWAL : *activeWAL;
        if (!hasShadow) {
            throw RuntimeException(
                std::format("Cannot recover committed graph checkpoint: shadow file {} is missing.",
                    graphShadowPath));
        }
        auto shadowDatabaseID = checkpointDatabaseID;
        if (graphMarker.checkpointFormatVersion == 0) {
            shadowDatabaseID = readShadowDatabaseID(graphShadowPath);
            if (shadowDatabaseID->value == ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value) {
                throw RuntimeException(std::format(
                    "Cannot recover graph checkpoint {}: shadow file {} belongs to a checkpoint "
                    "bundle that was never committed.",
                    databasePath, graphShadowPath));
            }
        } else {
            const auto bundleShadowDatabaseID = readShadowDatabaseID(graphShadowPath);
            if (bundleShadowDatabaseID.value != ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value) {
                throw RuntimeException(
                    std::format("Cannot recover graph checkpoint {}: shadow file {} is missing its "
                                "checkpoint-bundle compatibility guard.",
                        databasePath, graphShadowPath));
            }
            shadowDatabaseID = bundleShadowDatabaseID;
        }
        ShadowFile::replayShadowPageRecordsForStorageManager(clientContext, storageManager,
            shadowDatabaseID);
        if (frozenWAL.has_value() && frozenWAL->isLastRecordCheckpoint && activeWAL.has_value() &&
            !activeWAL->isLastRecordCheckpoint) {
            recoveryState.walReplayRanges.push_back(
                {activeWALPath, activeWAL->offsetDeserialized, activeWAL->abortedBlocks});
        } else if (activeWAL.has_value() && activeWAL->isLastRecordCheckpoint &&
                   frozenWAL.has_value() && !frozenWAL->isLastRecordCheckpoint) {
            throw RuntimeException(std::format(
                "Cannot recover graph {}: an active-WAL checkpoint marker conflicts with a "
                "non-checkpoint frozen WAL.",
                databasePath));
        }
    } else {
        removeFileAndSyncParentDirectory(graphShadowPath);
        if (frozenWAL.has_value()) {
            recoveryState.walReplayRanges.push_back(
                {frozenWALPath, frozenWAL->offsetDeserialized, frozenWAL->abortedBlocks});
        }
        if (activeWAL.has_value()) {
            recoveryState.walReplayRanges.push_back(
                {activeWALPath, activeWAL->offsetDeserialized, activeWAL->abortedBlocks});
        }
    }
    return recoveryState;
}

void WALReplayer::replayGraphWAL(StorageManager& storageManager,
    const GraphRecoveryState& recoveryState) const {
    // One replayer may drain several pending graph WALs in turn, so no pass may
    // carry replay state into the next.
    replayedEntryIDs.clear();
    failedOwnerNames.clear();
    cachedOwnerName.clear();
    cachedOwnerCatalog = nullptr;
    // A graph's own WAL pass may run after the main pass has already inserted
    // entries into its catalog, so the floor cannot be captured lazily here:
    // it must be the persisted ID counter captured when the catalog loaded.
    graphOIDReplayFloor = recoveryState.persistedGraphOIDFloor;
    graphOIDReplayFloorValid = true;
    try {
        for (const auto& range : recoveryState.walReplayRanges) {
            auto flags = FileFlags::READ_ONLY;
            if (!storageManager.isReadOnly()) {
                flags |= FileFlags::WRITE;
            }
            auto fileInfo = VirtualFileSystem::GetUnsafe(clientContext)
                                ->openFile(range.path, FileOpenFlags(flags), &clientContext);
            const auto persistedHeader = tryReadWALHeader(*fileInfo, clientContext, true);
            if (!persistedHeader.has_value()) {
                throw RuntimeException(std::format(
                    "Cannot replay graph WAL {}: the WAL header could not be read.", range.path));
            }
            auto deserializer =
                initDeserializer(*fileInfo, clientContext, persistedHeader->enableChecksums);
            deserializer.getReader()->onObjectBegin();
            const auto walHeader = readWALHeader(deserializer);
            checkWALHeader(walHeader, persistedHeader->enableChecksums);
            FileDBIDUtils::verifyDatabaseID(*fileInfo,
                storageManager.getOrInitDatabaseID(clientContext), walHeader.databaseID);
            deserializer.getReader()->onObjectEnd();
            while (
                getReadOffset(deserializer, persistedHeader->enableChecksums) < range.endOffset) {
                const auto recordStart =
                    getReadOffset(deserializer, persistedHeader->enableChecksums);
                auto walRecord = WALRecord::deserialize(deserializer, clientContext);
                if (isInAbortedBlock(range.abortedBlocks, recordStart)) {
                    continue;
                }
                replayWALRecord(*walRecord);
            }
            truncateWALFile(*fileInfo, range.endOffset);
        }
    } catch (...) {
        auto transactionContext = TransactionContext::Get(clientContext);
        if (transactionContext->hasActiveTransaction()) {
            transactionContext->rollback();
        }
        throw;
    }
}

void WALReplayer::recordReplayedEntryID(catalog::CatalogEntryType entryType,
    common::oid_t recordedEntryID, common::oid_t replayedEntryID) const {
    replayedEntryIDs[catalog::Catalog::Get(clientContext)][entryType][recordedEntryID] =
        replayedEntryID;
}

common::oid_t WALReplayer::getReplayedEntryID(catalog::CatalogEntryType entryType,
    common::oid_t recordedEntryID) const {
    common::oid_t replayedEntryID;
    if (!tryGetReplayedEntryID(entryType, recordedEntryID, replayedEntryID)) {
        return recordedEntryID;
    }
    return replayedEntryID;
}

bool WALReplayer::tryGetReplayedEntryID(catalog::CatalogEntryType entryType,
    common::oid_t recordedEntryID, common::oid_t& replayedEntryID) const {
    const auto catalogIt = replayedEntryIDs.find(catalog::Catalog::Get(clientContext));
    if (catalogIt == replayedEntryIDs.end()) {
        return false;
    }
    const auto typeIt = catalogIt->second.find(entryType);
    if (typeIt == catalogIt->second.end()) {
        return false;
    }
    const auto idIt = typeIt->second.find(recordedEntryID);
    if (idIt == typeIt->second.end()) {
        return false;
    }
    replayedEntryID = idIt->second;
    return true;
}

void WALReplayer::retireGraphCheckpointWALs(StorageManager& storageManager,
    const GraphRecoveryState& recoveryState) const {
    if (storageManager.isReadOnly()) {
        return;
    }
    if (recoveryState.retireFrozenWAL) {
        storageManager.getWAL().retireFrozenWAL();
    }
    if (recoveryState.retireActiveWAL) {
        storageManager.getWAL().retireActiveWAL();
    }
}

void WALReplayer::removeGraphCheckpointShadow(StorageManager& storageManager) const {
    if (storageManager.isReadOnly()) {
        return;
    }
    removeFileAndSyncParentDirectory(
        StorageUtils::getShadowFilePath(storageManager.getDatabasePath()));
}

// Replays the records dryReplay found committed, then the graph WALs they queued. With
// skipThroughLastCheckpoint, only the records after the last CHECKPOINT replay; otherwise only
// those before the first. Both bounds exclude every CHECKPOINT record structurally, so none ever
// reaches replayWALRecord, which rejects them. The records of a transaction an ABORT names are
// skipped. Returns the offset where replay stopped.
uint64_t WALReplayer::replayCommittedRecords(FileInfo& fileInfo, const WALReplayInfo& replayInfo,
    bool skipThroughLastCheckpoint, bool enableChecksums) const {
    Deserializer deserializer = initDeserializer(fileInfo, clientContext, enableChecksums);
    if (replayInfo.offsetDeserialized > 0) {
        deserializer.getReader()->onObjectBegin();
        const auto walHeader = readWALHeader(deserializer);
        FileDBIDUtils::verifyDatabaseID(fileInfo,
            StorageManager::Get(clientContext)->getOrInitDatabaseID(clientContext),
            walHeader.databaseID);
        deserializer.getReader()->onObjectEnd();
    }
    const auto replayEnd = !skipThroughLastCheckpoint && replayInfo.lastCheckpointOffset != 0 ?
                               replayInfo.offsetBeforeFirstCheckpoint :
                               replayInfo.offsetDeserialized;
    const auto skipBefore = skipThroughLastCheckpoint ? replayInfo.lastCheckpointOffset : 0;
    while (getReadOffset(deserializer, enableChecksums) < replayEnd) {
        DASSERT(!deserializer.finished());
        const auto recordStart = getReadOffset(deserializer, enableChecksums);
        auto walRecord = WALRecord::deserialize(deserializer, clientContext);
        if (getReadOffset(deserializer, enableChecksums) <= skipBefore ||
            isInAbortedBlock(replayInfo.abortedBlocks, recordStart)) {
            continue;
        }
        replayWALRecord(*walRecord);
    }
    replayPendingGraphWALs(clientContext);
    // Graph checkpoint recovery replays loaded graphs' WALs inline through their own replayers,
    // whose records can change graph registry membership, so the cached owner and the
    // failed-owner set must be dropped here even when no drain ran above.
    failedOwnerNames.clear();
    cachedOwnerName.clear();
    cachedOwnerCatalog = nullptr;
    recoverGraphCheckpoints(clientContext, false, false);
    return replayEnd;
}

void WALReplayer::replayFrozenWAL(Checkpointer& checkpointer, bool throwOnWalReplayFailure,
    bool enableChecksums) const {
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    auto fileInfo =
        vfs->openFile(checkpointWalPath, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE));
    if (fileInfo->getFileSize() == 0) {
        fileInfo.reset();
        removeWALAndShadowFiles(checkpointWalPath);
        checkpointer.readCheckpoint();
        removePartitionChildShadowFiles(clientContext);
        recoverGraphCheckpoints(clientContext, false, false);
        return;
    }
    syncWALFile(*fileInfo);

    try {
        const auto replayInfo = dryReplay(*fileInfo, throwOnWalReplayFailure, enableChecksums);
        const auto offsetDeserialized = replayInfo.offsetDeserialized;
        if (replayInfo.isLastRecordCheckpoint) {
            throwIfReadOnlyCheckpointState(clientContext, true /* hasFrozenWAL */, shadowFilePath);
            replayCommittedCheckpoint(checkpointer, fileInfo, checkpointWalPath, replayInfo);
        } else {
            // See replayActiveWAL. A record after a CHECKPOINT reaches a frozen WAL only when the
            // active WAL rotated with records of pinned checkpoints in it; nothing is appended
            // after the frozen WAL's own CHECKPOINT. Check before deleting below.
            const bool skipThroughLastCheckpoint =
                !VirtualFileSystem::GetUnsafe(clientContext)
                     ->fileOrPathExists(shadowFilePath, &clientContext) ||
                replayInfo.hasTransactionAfterLastCheckpoint;
            removeFileAndSyncParentDirectory(shadowFilePath);
            checkpointer.readCheckpoint();
            removePartitionChildShadowFiles(clientContext);
            recoverGraphCheckpoints(clientContext, false, false);
            const auto replayEnd = replayCommittedRecords(*fileInfo, replayInfo,
                skipThroughLastCheckpoint, enableChecksums);
            if (offsetDeserialized == 0) {
                // Nothing was committed, so the frozen WAL holds nothing to keep.
                fileInfo.reset();
                removeFileAndSyncParentDirectory(checkpointWalPath);
                return;
            }
            // The replayed records now live only in memory and in the frozen WAL, so the frozen
            // WAL must stay until a checkpoint commits them to the data file. Finish the
            // interrupted checkpoint now, before the active WAL is replayed: its CHECKPOINT record
            // goes to the frozen WAL, so a crash at any point either replays the frozen WAL again
            // or applies the checkpoint, and the active WAL is replayed on top in both cases.
            // Drop any torn tail first, so the CHECKPOINT record directly follows the last commit.
            // When replay stopped at the first CHECKPOINT record, this also drops it onward.
            truncateWALFile(*fileInfo, replayEnd);
            fileInfo.reset();
            completeInterruptedCheckpoint();
        }
    } catch (const std::exception&) {
        auto transactionContext = TransactionContext::Get(clientContext);
        if (transactionContext->hasActiveTransaction()) {
            transactionContext->rollback();
        }
        throw;
    }
}

void WALReplayer::completeInterruptedCheckpoint() const {
    // Only the main WAL adopts its frozen file; attached-graph WALs rotate normally.
    WAL::FrozenWALAdoptionGuard adoption{*WAL::Get(clientContext)};
    try {
        TransactionManager::Get(clientContext)->checkpoint(clientContext);
    } catch (const std::exception& e) {
        throw CheckpointException(std::format(
            "Failed while completing an interrupted checkpoint during recovery: {}", e.what()));
    }
}

void WALReplayer::replayActiveWAL(Checkpointer& checkpointer, bool throwOnWalReplayFailure,
    bool enableChecksums, bool checkpointRead) const {
    auto fileInfo = openWALFile();
    if (fileInfo->getFileSize() == 0) {
        fileInfo.reset();
        removeWALAndShadowFiles(walPath);
        if (!checkpointRead) {
            checkpointer.readCheckpoint();
        }
        removePartitionChildShadowFiles(clientContext);
        recoverGraphCheckpoints(clientContext, false, false);
        return;
    }
    syncWALFile(*fileInfo);

    try {
        const auto replayInfo = dryReplay(*fileInfo, throwOnWalReplayFailure, enableChecksums);
        const auto offsetDeserialized = replayInfo.offsetDeserialized;
        // Records after the last CHECKPOINT that no COMMIT ends are a torn tail. Treating such a
        // WAL as ending in that record retires it below instead of keeping it, so a later
        // checkpoint never rotates a WAL that ends in an applied CHECKPOINT into the frozen WAL.
        const bool endsInCheckpoint = replayInfo.lastCheckpointOffset != 0 &&
                                      offsetDeserialized == replayInfo.lastCheckpointOffset;
        if (endsInCheckpoint) {
            throwIfReadOnlyCheckpointState(clientContext, true /* hasFrozenWAL */, shadowFilePath);
            auto* vfs = VirtualFileSystem::GetUnsafe(clientContext);
            // With the marker the trailing CHECKPOINT is applied, so a remaining shadow belongs
            // to a later checkpoint that never logged its record, or to an interrupted cleanup.
            if (!vfs->fileOrPathExists(shadowFilePath, &clientContext) ||
                readPinnedCheckpointMarker(clientContext) == PinnedCheckpointMarker::APPLIED) {
                replayPinnedActiveCheckpoint(checkpointer, fileInfo, replayInfo);
            } else {
                replayCommittedCheckpoint(checkpointer, fileInfo, walPath, replayInfo);
            }
        } else {
            // A transaction committed after a CHECKPOINT record proves that checkpoint completed:
            // it holds the write gate until its cleanup is done, and a failure after logging the
            // record poisons the WAL before anything else can be appended. So does a missing
            // shadow, which cleanup removes only after applying it. Then the records up to the
            // last CHECKPOINT are in the data file and only the suffix replays; a remaining
            // shadow belongs to a later checkpoint that never logged its record. A COMMIT after a
            // CHECKPOINT without its BEGIN is not one the engine writes (it logs a COMMIT only
            // after a BEGIN), so the checkpoint may not have completed: replay the prefix before
            // the first CHECKPOINT record and discard everything from it onward. Records that end
            // in no COMMIT do not get here: they are a torn tail of the last CHECKPOINT, above.
            // Cleanup writes the pinned-checkpoint marker before removing the shadow, so with
            // neither of them the shadow was lost out of band: throw instead of silently deleting
            // committed records. Check before deleting below.
            auto* vfs = VirtualFileSystem::GetUnsafe(clientContext);
            const bool shadowExists = vfs->fileOrPathExists(shadowFilePath, &clientContext);
            const bool skipThroughLastCheckpoint =
                !shadowExists || replayInfo.hasTransactionAfterLastCheckpoint;
            const auto marker = replayInfo.lastCheckpointOffset != 0 ?
                                    readPinnedCheckpointMarker(clientContext) :
                                    PinnedCheckpointMarker::NONE;
            if (replayInfo.lastCheckpointOffset != 0 && !shadowExists &&
                marker == PinnedCheckpointMarker::NONE) {
                throw RuntimeException(
                    std::format("Cannot recover WAL {}: it holds CHECKPOINT records but its "
                                "shadow file {} is missing "
                                "with no valid pinned-checkpoint marker. Do not delete the WAL or "
                                "shadow files; they hold "
                                "committed pages. Restore both files they were written for.",
                        walPath, shadowFilePath));
            }
            // The CHECKPOINT records stay in the WAL. When the transaction after the last one is
            // the only proof that they were applied, the marker records it before the shadow goes:
            // a later crash would otherwise find neither. A shadow is present here, so this is a
            // read-write open (a read-only one refuses a shadow earlier), and the WAL must belong
            // to this database before anything vouches for it.
            if (replayInfo.lastCheckpointOffset != 0 && skipThroughLastCheckpoint &&
                marker == PinnedCheckpointMarker::NONE) {
                auto* mainStorageManager = clientContext.getDatabase()->getStorageManager();
                if (mainStorageManager->getDataFH() == nullptr) {
                    throw RuntimeException(
                        std::format("Cannot recover committed checkpoint: database file {} is "
                                    "missing.",
                            clientContext.getDatabasePath()));
                }
                if (replayInfo.walDatabaseID.value !=
                    readPersistedDatabaseID(*mainStorageManager).value) {
                    throw RuntimeException(std::format(
                        "Cannot recover committed checkpoint: WAL {} does not match the Database "
                        "ID of {}. Do not delete the WAL or shadow files; they hold committed "
                        "pages. Restore the database file they were written for.",
                        walPath, clientContext.getDatabasePath()));
                }
                WAL::Get(clientContext)->writePinnedCheckpointMarker(&clientContext);
            }
            removeFileAndSyncParentDirectory(shadowFilePath);
            if (!checkpointRead) {
                checkpointer.readCheckpoint();
            }
            removePartitionChildShadowFiles(clientContext);
            recoverGraphCheckpoints(clientContext, false, false);
            const auto replayEnd = replayCommittedRecords(*fileInfo, replayInfo,
                skipThroughLastCheckpoint, enableChecksums);
            // Drops a torn tail, and the CHECKPOINT record onward when replay stopped before it.
            truncateWALFile(*fileInfo, replayEnd);
        }
    } catch (const std::exception&) {
        auto transactionContext = TransactionContext::Get(clientContext);
        if (transactionContext->hasActiveTransaction()) {
            transactionContext->rollback();
        }
        throw;
    }
}

void WALReplayer::replayPinnedActiveCheckpoint(Checkpointer& checkpointer,
    std::unique_ptr<FileInfo>& fileInfo, const WALReplayInfo& replayInfo) const {
    // A checkpoint taken while a reader pins the WAL skips rotation, so its CHECKPOINT record
    // lands in the active WAL and its cleanup writes the pinned-checkpoint marker before removing
    // the applied shadows. The trailing CHECKPOINT is therefore applied, and the shadows left
    // (main, partition children and named graphs) are discarded. Without the marker the shadow
    // was lost out of band and the prefix may not be durable, so throw instead of silently
    // deleting the WAL. Only the active-WAL path uses this; a frozen WAL with no shadow keeps
    // throwing in replayCommittedCheckpoint.
    if (replayInfo.checkpointFormatVersion > WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION) {
        throw RuntimeException(std::format("Cannot recover checkpoint WAL {}: {}", walPath,
            unsupportedCheckpointFormatMessage(replayInfo.checkpointFormatVersion)));
    }
    const auto marker = readPinnedCheckpointMarker(clientContext);
    if (marker == PinnedCheckpointMarker::NONE) {
        throw RuntimeException(std::format("Cannot recover checkpoint WAL {}: shadow file {} "
                                           "is missing with no valid pinned-checkpoint "
                                           "marker. Do not delete the WAL or shadow files; "
                                           "they hold committed pages. Restore the "
                                           "database file they were written for.",
            walPath, shadowFilePath));
    }
    auto* mainStorageManager = clientContext.getDatabase()->getStorageManager();
    if (mainStorageManager->getDataFH() == nullptr) {
        throw RuntimeException(
            std::format("Cannot recover committed checkpoint: database file {} is missing.",
                clientContext.getDatabasePath()));
    }
    const auto mainDatabaseID = readPersistedDatabaseID(*mainStorageManager);
    const bool checkpointBundle =
        replayInfo.checkpointFormatVersion >= 1 &&
        replayInfo.checkpointFormatVersion <= WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION;
    if (checkpointBundle && replayInfo.walDatabaseID.value != mainDatabaseID.value) {
        throw RuntimeException(std::format(
            "Cannot recover committed checkpoint: WAL {} does not match the Database ID of {}. Do "
            "not delete the WAL or shadow files; they hold committed pages. Restore the database "
            "file they were written for.",
            walPath, clientContext.getDatabasePath()));
    }
    checkpointer.readCheckpoint();
    // Graph shadows were applied too, so graphs load as after a completed checkpoint, and a graph
    // WAL is newer than it: this build's cleanup retires graph WALs. Older builds kept the graph
    // WALs their checkpoint applied, so under their marker a graph WAL may replay a second time;
    // graphs then recover through their own shadows instead, which refuses once those are gone.
    switch (marker) {
    case PinnedCheckpointMarker::APPLIED: {
        recoverGraphCheckpoints(clientContext, false, false);
    } break;
    case PinnedCheckpointMarker::LEGACY: {
        if (!anyGraphHasWAL(clientContext)) {
            recoverGraphCheckpoints(clientContext, false, false);
            break;
        }
        std::optional<uuid> checkpointDatabaseID = std::nullopt;
        if (checkpointBundle) {
            checkpointDatabaseID = ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID;
        }
        recoverGraphCheckpoints(clientContext, true, checkpointBundle, checkpointDatabaseID);
    } break;
    case PinnedCheckpointMarker::NONE:
        // The marker was valid above; reaching here means it changed concurrently. Throw like
        // the missing-marker case instead of aborting: the shadow may not be durable.
        throw RuntimeException(std::format("Cannot recover checkpoint WAL {}: shadow file {} "
                                           "is missing with no valid pinned-checkpoint "
                                           "marker. Do not delete the WAL or shadow files; "
                                           "they hold committed pages. Restore the "
                                           "database file they were written for.",
            walPath, shadowFilePath));
    }

    truncateWALFile(*fileInfo, 0);
    fileInfo.reset();
    removeWALAndShadowFiles(walPath);
    removeFileAndSyncParentDirectory(
        StorageUtils::getPinnedCheckpointMarkerPath(clientContext.getDatabasePath()));
    removePartitionChildShadowFiles(clientContext);
    removeGraphCheckpointShadows(clientContext);
}

void WALReplayer::replayCommittedCheckpoint(Checkpointer& checkpointer,
    std::unique_ptr<FileInfo>& fileInfo, const std::string& checkpointWALPath,
    const WALReplayInfo& replayInfo) const {
    if (replayInfo.checkpointFormatVersion > WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION) {
        throw RuntimeException(
            std::format("Cannot recover checkpoint WAL {}: {}", checkpointWALPath,
                unsupportedCheckpointFormatMessage(replayInfo.checkpointFormatVersion)));
    }
    auto* mainStorageManager = clientContext.getDatabase()->getStorageManager();
    if (mainStorageManager->getDataFH() == nullptr) {
        throw RuntimeException(
            std::format("Cannot recover committed checkpoint: database file {} is missing.",
                clientContext.getDatabasePath()));
    }
    const auto mainDatabaseID = readPersistedDatabaseID(*mainStorageManager);
    const bool checkpointBundle =
        replayInfo.checkpointFormatVersion >= 1 &&
        replayInfo.checkpointFormatVersion <= WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION;
    if (checkpointBundle && replayInfo.walDatabaseID.value != mainDatabaseID.value) {
        throw RuntimeException(std::format(
            "Cannot recover committed checkpoint: WAL {} does not match the Database ID of {}. Do "
            "not delete the WAL or shadow files; they hold committed pages. Restore the database "
            "file they were written for.",
            checkpointWALPath, clientContext.getDatabasePath()));
    }
    if (!VirtualFileSystem::GetUnsafe(clientContext)
             ->fileOrPathExists(shadowFilePath, &clientContext)) {
        throw RuntimeException(std::format(
            "Cannot recover committed checkpoint: shadow file {} is missing.", shadowFilePath));
    }
    const auto mainShadowDatabaseID = readShadowDatabaseID(shadowFilePath);
    std::optional<uuid> checkpointDatabaseID = mainShadowDatabaseID;
    if (checkpointBundle &&
        mainShadowDatabaseID.value != ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value) {
        throw RuntimeException(std::format(
            "Cannot recover checkpoint WAL {}: shadow file {} is missing its checkpoint-bundle "
            "compatibility guard.",
            checkpointWALPath, shadowFilePath));
    }
    ShadowFile::replayShadowPageRecordsForStorageManager(clientContext, *mainStorageManager,
        checkpointDatabaseID);
    checkpointer.readCheckpoint(true, checkpointDatabaseID, checkpointBundle);
    recoverGraphCheckpoints(clientContext, true, checkpointBundle, checkpointDatabaseID);

    truncateWALFile(*fileInfo, 0);
    fileInfo.reset();
    removeWALAndShadowFiles(checkpointWALPath);
    removePartitionChildShadowFiles(clientContext);
    removeGraphCheckpointShadows(clientContext);
}

namespace {
// Reads the WAL after a frame that failed to replay, to tell a torn tail from damage with intact
// records after it. Each record frame is its length, that many bytes and, with checksums on, a
// checksum of both; reads go through one window, so walking a long tail costs few syscalls.
class WALTailReader {
public:
    struct FramesAfter {
        bool intactRecord = false;
        bool checkpointRecord = false;
    };

    WALTailReader(FileInfo& fileInfo, main::ClientContext& clientContext, bool enableChecksums)
        : fileInfo{fileInfo}, clientContext{clientContext}, fileSize{fileInfo.getFileSize()},
          checksumSize{enableChecksums ? sizeof(uint64_t) : 0}, enableChecksums{enableChecksums} {}

    uint64_t getFileSize() const { return fileSize; }
    uint64_t getChecksumSize() const { return checksumSize; }

    // The size of the record frame at `offset`, or nullopt when it runs past the end of the file.
    std::optional<uint64_t> recordFrameSize(uint64_t offset) {
        const auto overhead = sizeof(uint64_t) + checksumSize;
        if (offset > fileSize || fileSize - offset < overhead) {
            return std::nullopt;
        }
        uint64_t length = 0;
        read(&length, sizeof(length), offset);
        if (length > fileSize - offset - overhead) {
            return std::nullopt;
        }
        return overhead + length;
    }

    bool checksumMatches(uint64_t offset, uint64_t payloadSize) {
        // checksum() XORs a hash of each 8-byte word into that of an empty buffer, so chunks whose
        // sizes are multiples of 8 combine into the checksum of the whole payload.
        const auto emptyChecksum = checksum(nullptr, 0);
        auto result = emptyChecksum;
        // checksum() loads 8-byte words, so it reads an aligned copy, not a pointer into the
        // window.
        chunk.resize(std::min(payloadSize, WINDOW_SIZE));
        for (uint64_t done = 0; done < payloadSize;) {
            const auto size = std::min(WINDOW_SIZE, payloadSize - done);
            read(chunk.data(), size, offset + done);
            result ^= checksum(chunk.data(), size) ^ emptyChecksum;
            done += size;
        }
        uint64_t storedChecksum = 0;
        read(&storedChecksum, sizeof(storedChecksum), offset + payloadSize);
        return result == storedChecksum;
    }

    // Whether the record frames after `offset` hold an intact record, and a CHECKPOINT record.
    // Frames are chained by their lengths; a run of zeros, as a zero-filled tail leaves, is a run
    // of empty frames and is skipped at once. A record right after the first run is found also when
    // the run is not a whole number of empty frames; trying that at every run could take quadratic
    // time.
    FramesAfter scanFramesAfter(uint64_t offset) {
        FramesAfter result;
        bool isFirstZeroRun = true;
        const auto emptyFrameSize = sizeof(uint64_t) + checksumSize;
        while (offset < fileSize && !result.checkpointRecord) {
            const auto frameSize = recordFrameSize(offset);
            if (!frameSize.has_value()) {
                break;
            }
            if (*frameSize == emptyFrameSize) {
                const auto nonZero = firstNonZeroByte(offset);
                if (!nonZero.has_value()) {
                    break;
                }
                const auto record =
                    isFirstZeroRun ? intactRecordAfterZeros(offset, *nonZero) : std::nullopt;
                isFirstZeroRun = false;
                offset = record.value_or(
                    offset +
                    std::max<uint64_t>(1, (*nonZero - offset) / emptyFrameSize) * emptyFrameSize);
                continue;
            }
            const auto type = intactRecordType(offset, *frameSize);
            if (type.has_value()) {
                result.intactRecord = true;
                result.checkpointRecord = *type == WALRecordType::CHECKPOINT_RECORD;
            }
            offset += *frameSize;
        }
        return result;
    }

    // Whether [offset, offset + size) overlaps a file-system-block-aligned run of zeros: a hole
    // that a power loss left in data written after the last sync, not damage to synced data.
    bool overlapsZeroBlock(uint64_t offset, uint64_t size) {
        for (auto blockStart = offset / ZERO_BLOCK_SIZE * ZERO_BLOCK_SIZE;
             blockStart < offset + size && fileSize >= ZERO_BLOCK_SIZE &&
             blockStart <= fileSize - ZERO_BLOCK_SIZE;
             blockStart += ZERO_BLOCK_SIZE) {
            const auto* block = windowAt(blockStart, ZERO_BLOCK_SIZE);
            if (std::all_of(block, block + ZERO_BLOCK_SIZE,
                    [](uint8_t byte) { return byte == 0; })) {
                return true;
            }
        }
        return false;
    }

    // Whether zeros run from the record frame at `offset`, over its whole length field, to the end
    // of the block. No record is empty, so nothing synced starts here: the last synced commit ended
    // here, and a power loss kept only the older version of the block.
    bool isBlockTailHole(uint64_t offset) {
        const auto blockEnd = (offset / ZERO_BLOCK_SIZE + 1) * ZERO_BLOCK_SIZE;
        return blockEnd - offset >= sizeof(uint64_t) && blockEnd <= fileSize &&
               firstNonZeroByte(offset).value_or(fileSize) >= blockEnd;
    }

private:
    static constexpr uint64_t WINDOW_SIZE = 1 << 20;
    static_assert(WINDOW_SIZE % sizeof(uint64_t) == 0,
        "checksumMatches combines chunks of whole 8-byte words");
    // The block size of common file systems such as ext4 and XFS, the unit in which a power loss
    // leaves data written after the last sync unwritten.
    static constexpr uint64_t ZERO_BLOCK_SIZE = 4096;

    // The type of the intact record frame at `offset`, or nullopt when the frame is damaged. A
    // frame is intact when its checksum matches or, without checksums, when it decodes; an intact
    // frame that does not decode, such as one of a type a newer version wrote, gives
    // INVALID_RECORD. No record is empty, so a frame of length 0 is never intact.
    std::optional<WALRecordType> intactRecordType(uint64_t offset, uint64_t frameSize) {
        if (frameSize == sizeof(uint64_t) + checksumSize) {
            return std::nullopt;
        }
        if (enableChecksums && !checksumMatches(offset, frameSize - checksumSize)) {
            return std::nullopt;
        }
        const auto type = decodeRecordType(offset, frameSize - checksumSize);
        if (enableChecksums) {
            return type.value_or(WALRecordType::INVALID_RECORD);
        }
        return type;
    }

    // The start of an intact record right after zeros from `offset` to `nonZero`. The lowest bytes
    // of its length can be zero too, so it starts up to 7 bytes before `nonZero`.
    std::optional<uint64_t> intactRecordAfterZeros(uint64_t offset, uint64_t nonZero) {
        const auto first = std::max(offset + 1, nonZero - std::min<uint64_t>(nonZero, 7));
        for (auto start = first; start <= nonZero; start++) {
            const auto frameSize = recordFrameSize(start);
            if (frameSize.has_value() && intactRecordType(start, *frameSize).has_value()) {
                return start;
            }
        }
        return std::nullopt;
    }

    // The type of the record at `offset`, whose length prefix and payload take `recordSize` bytes,
    // or nullopt when it does not decode. A record that fits in the window is decoded from it; the
    // window does not change until the decode returns. A larger one is read from the file.
    std::optional<WALRecordType> decodeRecordType(uint64_t offset, uint64_t recordSize) {
        std::unique_ptr<Reader> reader;
        if (recordSize <= WINDOW_SIZE) {
            reader = std::make_unique<BufferReader>(windowAt(offset, recordSize),
                static_cast<size_t>(recordSize));
        } else {
            auto fileReader = std::make_unique<BufferedFileReader>(fileInfo);
            fileReader->resetReadOffset(offset);
            reader = std::move(fileReader);
        }
        Deserializer deserializer{std::move(reader)};
        try {
            return WALRecord::deserialize(deserializer, clientContext)->type;
        } catch (const std::exception& e) {
            if (isReadOrAllocationFailure(e)) {
                throw;
            }
            return std::nullopt;
        }
    }

    // Makes the window cover [offset, offset + size), reading it from `offset` when it does not.
    void loadWindow(uint64_t offset, uint64_t size) {
        if (offset >= windowStart && offset + size <= windowStart + window.size()) {
            return;
        }
        window.resize(std::min(WINDOW_SIZE, fileSize - offset));
        fileInfo.readFromFile(window.data(), window.size(), offset);
        windowStart = offset;
    }

    // The bytes [offset, offset + size) of the file, in the window.
    uint8_t* windowAt(uint64_t offset, uint64_t size) {
        if (size > WINDOW_SIZE) {
            throw InternalException(std::format(
                "Read of {} bytes exceeds the {}-byte WAL tail window.", size, WINDOW_SIZE));
        }
        if (offset > fileSize || size > fileSize - offset) {
            throw InternalException(
                std::format("Read of {} bytes at byte {} runs past the end of WAL {}.", size,
                    offset, fileInfo.path));
        }
        loadWindow(offset, size);
        return window.data() + (offset - windowStart);
    }

    void read(void* data, uint64_t size, uint64_t offset) {
        std::memcpy(data, windowAt(offset, size), size);
    }

    std::optional<uint64_t> firstNonZeroByte(uint64_t offset) {
        while (offset < fileSize) {
            const auto size = std::min(WINDOW_SIZE, fileSize - offset);
            loadWindow(offset, size);
            const auto* begin = window.data() + (offset - windowStart);
            const auto* found =
                std::find_if(begin, begin + size, [](uint8_t byte) { return byte != 0; });
            if (found != begin + size) {
                return offset + (found - begin);
            }
            offset += size;
        }
        return std::nullopt;
    }

    FileInfo& fileInfo;
    main::ClientContext& clientContext;
    uint64_t fileSize;
    uint64_t checksumSize;
    bool enableChecksums;
    std::vector<uint8_t> window;
    uint64_t windowStart = 0;
    std::vector<uint8_t> chunk;
};

enum class WALFailureKind : uint8_t { TORN_TAIL, UNREPLAYABLE_RECORD, DAMAGED_RECORD };

struct WALFailure {
    WALFailureKind kind = WALFailureKind::TORN_TAIL;
    uint64_t frameStart = 0;
    bool checkpointFollows = false;
};

// Lenient replay drops only a torn tail, what a crash or a power loss can leave of data written
// after the last sync: a frame that runs past the end of the file, or a complete one that is
// damaged with no intact record after it or with a hole in it. A checkpoint starts only after
// every earlier commit was synced, so damage before an intact CHECKPOINT record that the frame
// chain reaches is never a torn tail. `recordStart` is unset when the header failed.
WALFailure classifyWALFailure(FileInfo& fileInfo, main::ClientContext& clientContext,
    std::optional<uint64_t> recordStart, bool enableChecksums) {
    WALTailReader tail{fileInfo, clientContext, enableChecksums};
    WALFailure failure;
    uint64_t frameSize = 0;
    if (recordStart.has_value()) {
        const auto recordFrameSize = tail.recordFrameSize(*recordStart);
        if (!recordFrameSize.has_value()) {
            return failure;
        }
        failure.frameStart = *recordStart;
        frameSize = *recordFrameSize;
    } else {
        frameSize = WALHeader::SERIALIZED_SIZE + tail.getChecksumSize();
        if (tail.getFileSize() < frameSize) {
            return failure;
        }
    }
    // An empty frame is part of a run of zeros, which the scan has to see from its start.
    const bool isEmptyFrame = frameSize == sizeof(uint64_t) + tail.getChecksumSize();
    const auto after = tail.scanFramesAfter(failure.frameStart + (isEmptyFrame ? 0 : frameSize));
    failure.checkpointFollows = after.checkpointRecord;
    if (enableChecksums &&
        tail.checksumMatches(failure.frameStart, frameSize - tail.getChecksumSize())) {
        failure.kind = WALFailureKind::UNREPLAYABLE_RECORD;
    } else if (after.checkpointRecord ||
               (after.intactRecord && !tail.overlapsZeroBlock(failure.frameStart, frameSize) &&
                   !tail.isBlockTailHole(failure.frameStart))) {
        failure.kind = WALFailureKind::DAMAGED_RECORD;
    }
    return failure;
}
} // namespace

// Dropping anything but a torn tail could lose committed transactions, so the open refuses
// instead and the WAL is kept.
static void throwUnlessTornWALTail(FileInfo& fileInfo, main::ClientContext& clientContext,
    std::optional<uint64_t> recordStart, bool enableChecksums, const std::string& error) {
    WALFailure failure;
    try {
        failure = classifyWALFailure(fileInfo, clientContext, recordStart, enableChecksums);
    } catch (const std::exception& e) {
        throw RuntimeException(std::format(
            "Cannot replay WAL {}: reading it to tell a torn tail from damage failed, so the WAL "
            "is kept. Error: {} Replay error: {}",
            fileInfo.path, e.what(), error));
    }
    if (failure.kind == WALFailureKind::TORN_TAIL) {
        return;
    }
    const auto what = recordStart.has_value() ?
                          std::format("the record at byte {}", failure.frameStart) :
                          std::string{"the WAL header"};
    const auto remedy =
        failure.checkpointFollows ?
            std::string{"The WAL is kept. Do not truncate it: a CHECKPOINT record follows, and "
                        "recovering without that record could apply transactions twice."} :
            std::format("The WAL is kept. To open the database without the transactions from that "
                        "point on, truncate the WAL to {} bytes.",
                failure.frameStart);
    if (failure.kind == WALFailureKind::UNREPLAYABLE_RECORD) {
        throw RuntimeException(std::format(
            "Cannot replay WAL {}: {} matches its checksum but cannot be replayed, so it is not a "
            "torn tail. A newer version may have written it, or a read failed, in which case "
            "opening again can succeed. {} Error: {}",
            fileInfo.path, what, remedy, error));
    }
    throw RuntimeException(std::format(
        "Cannot replay WAL {}: {} is damaged and intact records follow it, so it is not a torn "
        "tail, and dropping the rest of the WAL could lose committed transactions. {} Error: {}",
        fileInfo.path, what, remedy, error));
}

WALReplayer::WALReplayInfo WALReplayer::dryReplay(FileInfo& fileInfo, bool throwOnWalReplayFailure,
    bool enableChecksums) const {
    // A header with the other checksum setting is a configuration error, not a torn tail: the
    // non-strict path below would drop every commit in the WAL, so it throws in both modes. A
    // header too short to read, or all zeros, is left to the path below.
    const auto persistedHeader = tryReadWALHeader(fileInfo, clientContext, false);
    if (persistedHeader.has_value() && !isZeroWALHeader(*persistedHeader)) {
        checkWALHeader(*persistedHeader, enableChecksums);
    }
    WALReplayInfo replayInfo;
    std::optional<uint64_t> openBlockStart;
    std::unordered_map<uint64_t, uint64_t> committedBlockEnds;
    std::optional<uint64_t> recordStart;
    try {
        Deserializer deserializer = initDeserializer(fileInfo, clientContext, enableChecksums);

        deserializer.getReader()->onObjectBegin();
        const auto walHeader = readWALHeader(deserializer);
        replayInfo.walDatabaseID = walHeader.databaseID;
        deserializer.getReader()->onObjectEnd();

        bool beganAfterLastCheckpoint = false;
        bool finishedDeserializing = deserializer.finished();
        while (!finishedDeserializing) {
            recordStart = getReadOffset(deserializer, enableChecksums);
            auto walRecord = WALRecord::deserialize(deserializer, clientContext);
            finishedDeserializing = deserializer.finished();
            switch (walRecord->type) {
            case WALRecordType::ABORT_RECORD: {
                // A failed commit logs its ABORT in the file of its COMMIT, and no CHECKPOINT
                // record comes between them: a checkpoint waits for the rollback. An ABORT naming
                // no block committed after the last CHECKPOINT before it is ignored and ends
                // nothing, so a WAL ending in a CHECKPOINT still does. A valid one ends a durable
                // unit like a COMMIT, so a torn-tail truncation keeps it.
                const auto start = walRecord->constCast<AbortRecord>().abortedBlockStart;
                const auto block = committedBlockEnds.find(start);
                if (block == committedBlockEnds.end() || start < replayInfo.lastCheckpointOffset) {
                    break;
                }
                replayInfo.offsetDeserialized = getReadOffset(deserializer, enableChecksums);
                replayInfo.abortedBlocks.push_back({start, block->second});
            } break;
            case WALRecordType::CHECKPOINT_RECORD: {
                // A CHECKPOINT record need not be final: a pinned checkpoint skips WAL
                // rotation, so its record lands mid-file in the active WAL (and
                // consecutive pins leave several). Records up to and including the last one
                // are usually durable and only the suffix after it replays; a frozen WAL may
                // instead replay the prefix before the first one (see the replay loops).
                // Remember the offsets and keep scanning instead of failing; any later record
                // except an ABORT clears the last-record flag below.
                replayInfo.isLastRecordCheckpoint = true;
                replayInfo.checkpointFormatVersion =
                    walRecord->constCast<CheckpointRecord>().bundleFormatVersion;
                if (replayInfo.lastCheckpointOffset == 0) {
                    replayInfo.offsetBeforeFirstCheckpoint = replayInfo.offsetDeserialized;
                }
                replayInfo.lastCheckpointOffset = getReadOffset(deserializer, enableChecksums);
                replayInfo.offsetDeserialized = replayInfo.lastCheckpointOffset;
                replayInfo.hasTransactionAfterLastCheckpoint = false;
                beganAfterLastCheckpoint = false;
            } break;
            case WALRecordType::BEGIN_TRANSACTION_RECORD: {
                replayInfo.isLastRecordCheckpoint = false;
                beganAfterLastCheckpoint = true;
                openBlockStart = recordStart;
            } break;
            case WALRecordType::COMMIT_RECORD: {
                // Update the offset to the end of the last commit record.
                replayInfo.isLastRecordCheckpoint = false;
                replayInfo.offsetDeserialized = getReadOffset(deserializer, enableChecksums);
                if (beganAfterLastCheckpoint && replayInfo.lastCheckpointOffset != 0) {
                    replayInfo.hasTransactionAfterLastCheckpoint = true;
                }
                if (openBlockStart.has_value()) {
                    committedBlockEnds[*openBlockStart] = replayInfo.offsetDeserialized;
                    openBlockStart.reset();
                }
            } break;
            default: {
                // Any other record after a checkpoint also ends the checkpoint suffix.
                replayInfo.isLastRecordCheckpoint = false;
            }
            }
        }
    } catch (const std::exception& e) {
        if (throwOnWalReplayFailure || isReadOrAllocationFailure(e)) {
            throw;
        }
        throwUnlessTornWALTail(fileInfo, clientContext, recordStart, enableChecksums, e.what());
    } catch (...) {
        if (throwOnWalReplayFailure) {
            throw;
        }
        throwUnlessTornWALTail(fileInfo, clientContext, recordStart, enableChecksums,
            "unknown exception");
    }
    std::sort(replayInfo.abortedBlocks.begin(), replayInfo.abortedBlocks.end(),
        [](const AbortedBlock& a, const AbortedBlock& b) { return a.start < b.start; });
    return replayInfo;
}

void WALReplayer::replayWALRecord(WALRecord& walRecord) const {
    if (!graphOIDReplayFloorValid) {
        // The main-WAL pass captures the floor before applying any record, when
        // its catalog is in the persisted state: every ID replay assigns is at
        // or above it, and persisted entries are below it. A graph pass seeds
        // the floor from its recovery state instead (see replayGraphWAL).
        graphOIDReplayFloor = catalog::Catalog::Get(clientContext)->peekNextGraphOID();
        graphOIDReplayFloorValid = true;
    }
    std::optional<ReplayOwnerScope> replayOwnerScope;
    if (!walRecord.ownerCatalogName.empty()) {
        auto dbManager = main::DatabaseManager::Get(clientContext);
        if (dbManager == nullptr) {
            return;
        }
        const auto upperOwnerName = StringUtils::getUpper(walRecord.ownerCatalogName);
        if (cachedOwnerCatalog == nullptr || upperOwnerName != cachedOwnerName) {
            if (!dbManager->hasGraph(walRecord.ownerCatalogName)) {
                if (!failedOwnerNames.contains(upperOwnerName)) {
                    // A graph created earlier in this same WAL is not registered yet: its
                    // create-graph record only adds the catalog entry. Materialize that one
                    // graph (not the full graph-recovery pass) before routing this record into
                    // its catalog. A name whose materialization failed is remembered so its
                    // remaining records skip this load instead of repeating it; replayed graph
                    // DDL clears that memory (see the catalog-entry cases). The graph's own
                    // WAL replay is deferred by the loader to the next transaction-free point,
                    // because its standalone-session transactions cannot nest inside this one.
                    dbManager->loadGraphFromCatalog(MemoryManager::Get(clientContext),
                        &clientContext, walRecord.ownerCatalogName);
                    if (!dbManager->hasGraph(walRecord.ownerCatalogName)) {
                        failedOwnerNames.insert(upperOwnerName);
                    }
                }
            }
            if (!dbManager->hasGraph(walRecord.ownerCatalogName)) {
                // DROP GRAPH reclaims the graph's files immediately, while records its
                // earlier committed transactions logged stay in the main WAL until the
                // next checkpoint. Such an owner cannot be materialized (no files to load)
                // and no catalog remains to apply the record to. Skip it, exactly as
                // loadGraphsFromCatalog skips graphs whose files are gone; throwing here
                // would wedge recovery permanently, because the committed prefix can
                // never replay past this record and the WAL can never be retired.
                return;
            }
            cachedOwnerName = upperOwnerName;
            cachedOwnerCatalog = dbManager->getGraphCatalog(walRecord.ownerCatalogName);
        }
        replayOwnerScope.emplace(*dbManager, cachedOwnerCatalog);
    }
    switch (walRecord.type) {
    case WALRecordType::BEGIN_TRANSACTION_RECORD: {
        TransactionContext::Get(clientContext)->beginRecoveryTransaction();
    } break;
    case WALRecordType::ABORT_RECORD: {
        // The replay loops skip the transaction it names (see dryReplay).
    } break;
    case WALRecordType::COMMIT_RECORD: {
        TransactionContext::Get(clientContext)->commit();
        // The enclosing recovery transaction just completed, so graph WALs queued by lazy
        // materialization inside it can now replay without nesting their transactions.
        // A drained pass runs its own replayer, whose records (e.g. extension init) can
        // change graph registry membership, so the cached owner and the failed-owner set
        // cannot survive it.
        if (replayPendingGraphWALs(clientContext)) {
            failedOwnerNames.clear();
            cachedOwnerName.clear();
            cachedOwnerCatalog = nullptr;
        }
    } break;
    case WALRecordType::CREATE_CATALOG_ENTRY_RECORD: {
        failedOwnerNames.clear();
        cachedOwnerName.clear();
        cachedOwnerCatalog = nullptr;
        replayCreateCatalogEntryRecord(walRecord);
    } break;
    case WALRecordType::CREATE_INDEX_RECORD: {
        replayCreateIndexRecord(walRecord);
    } break;
    case WALRecordType::DROP_CATALOG_ENTRY_RECORD: {
        failedOwnerNames.clear();
        cachedOwnerName.clear();
        cachedOwnerCatalog = nullptr;
        replayDropCatalogEntryRecord(walRecord);
    } break;
    case WALRecordType::ALTER_TABLE_ENTRY_RECORD: {
        replayAlterTableEntryRecord(walRecord);
    } break;
    case WALRecordType::TABLE_INSERTION_RECORD: {
        replayTableInsertionRecord(walRecord);
    } break;
    case WALRecordType::NODE_DELETION_RECORD: {
        replayNodeDeletionRecord(walRecord);
    } break;
    case WALRecordType::NODE_UPDATE_RECORD: {
        replayNodeUpdateRecord(walRecord);
    } break;
    case WALRecordType::REL_DELETION_RECORD: {
        replayRelDeletionRecord(walRecord);
    } break;
    case WALRecordType::REL_DETACH_DELETE_RECORD: {
        replayRelDetachDeletionRecord(walRecord);
    } break;
    case WALRecordType::REL_UPDATE_RECORD: {
        replayRelUpdateRecord(walRecord);
    } break;
    case WALRecordType::COPY_TABLE_RECORD: {
        replayCopyTableRecord(walRecord);
    } break;
    case WALRecordType::UPDATE_SEQUENCE_RECORD: {
        replayUpdateSequenceRecord(walRecord);
    } break;
    case WALRecordType::UPDATE_SEQUENCE_NAMED_RECORD: {
        replayUpdateSequenceNamedRecord(walRecord);
    } break;
    case WALRecordType::LOAD_EXTENSION_RECORD: {
        // Extension init runs arbitrary code against the database, so the cached
        // owner and the failed-owner set cannot be assumed to stay valid across this record.
        failedOwnerNames.clear();
        cachedOwnerName.clear();
        cachedOwnerCatalog = nullptr;
        replayLoadExtensionRecord(walRecord);
    } break;
    case WALRecordType::CHECKPOINT_RECORD: {
        // This record should not be replayed during individual record replay.
        // CHECKPOINT records are handled by the frozen/active WAL recovery path
        // that replays shadow pages as a batch. If we reach here, the WAL file has
        // been corrupted (or checksums are disabled and a torn write happened to
        // produce type byte 254). Throw instead of asserting, so the open fails with a message.
        throw common::RuntimeException(
            "WAL replay encountered a CHECKPOINT record outside the expected recovery path, so the "
            "WAL is damaged or a newer version wrote it. The WAL is kept.");
    }
    default:
        throw common::RuntimeException(std::format(
            "WAL replay encountered a record of an unknown type ({}), so the WAL is damaged or a "
            "newer version wrote it. The WAL is kept.",
            static_cast<int>(walRecord.type)));
    }
}

void WALReplayer::removeWALAndShadowFiles(const std::string& walFilePath) const {
    const bool walRemoved = removeFileIfExists(walFilePath);
    const bool shadowRemoved = removeFileIfExists(shadowFilePath);
    if (walRemoved || shadowRemoved) {
        VirtualFileSystem::GetUnsafe(clientContext)
            ->syncParentDirectory(walRemoved ? walFilePath : shadowFilePath);
    }
}

void WALReplayer::removeFileAndSyncParentDirectory(const std::string& path) const {
    if (removeFileIfExists(path)) {
        VirtualFileSystem::GetUnsafe(clientContext)->syncParentDirectory(path);
    }
}

bool WALReplayer::removeFileIfExists(const std::string& path) const {
    if (StorageManager::Get(clientContext)->isReadOnly()) {
        return false;
    }
    auto vfs = VirtualFileSystem::GetUnsafe(clientContext);
    if (vfs->fileOrPathExists(path, &clientContext)) {
        vfs->removeFileIfExists(path);
        return true;
    }
    return false;
}

std::unique_ptr<FileInfo> WALReplayer::openWALFile() const {
    auto flag = FileFlags::READ_ONLY;
    if (!StorageManager::Get(clientContext)->isReadOnly()) {
        flag |= FileFlags::WRITE; // The write flag here is to ensure the file is opened with O_RDWR
                                  // so that we can sync it.
    }
    return VirtualFileSystem::GetUnsafe(clientContext)->openFile(walPath, FileOpenFlags(flag));
}

void WALReplayer::syncWALFile(const FileInfo& fileInfo) const {
    if (StorageManager::Get(clientContext)->isReadOnly()) {
        return;
    }
    fileInfo.syncFile();
}

void WALReplayer::truncateWALFile(FileInfo& fileInfo, uint64_t size) const {
    if (StorageManager::Get(clientContext)->isReadOnly()) {
        return;
    }
    if (fileInfo.getFileSize() > size) {
        fileInfo.truncate(size);
        fileInfo.syncFile();
    }
}

} // namespace storage
} // namespace lbug
