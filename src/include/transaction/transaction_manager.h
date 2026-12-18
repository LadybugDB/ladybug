#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/constants.h"
#include "common/uniq_lock.h"
#include "storage/checkpointer.h"
#include "storage/wal/wal.h"
#include "transaction/transaction.h"

namespace lbug {
namespace main {
class ClientContext;
} // namespace main

namespace testing {
class DBTest;
class FlakyBufferManager;
class FlakyCheckpointer;
class TransactionRegistryGuardTest;
} // namespace testing

namespace transaction {

class TransactionManager {
    friend class testing::DBTest;
    friend class testing::FlakyBufferManager;
    friend class testing::FlakyCheckpointer;
    friend class testing::TransactionRegistryGuardTest;

    using init_checkpointer_func_t =
        std::function<std::unique_ptr<storage::Checkpointer>(main::ClientContext&)>;
    static std::unique_ptr<storage::Checkpointer> initCheckpointer(
        main::ClientContext& clientContext);

public:
    // Timestamp starts from 1. 0 is reserved for the dummy system transaction.
    explicit TransactionManager(storage::WAL& wal)
        : wal{wal}, lastTransactionID{Transaction::START_TRANSACTION_ID}, lastTimestamp{1} {
        initCheckpointerFunc = initCheckpointer;
    }

    Transaction* beginTransaction(main::ClientContext& clientContext, TransactionType type);

    void commit(main::ClientContext& clientContext, Transaction* transaction);
    void rollback(main::ClientContext& clientContext, common::transaction_t transactionID);

    void checkpoint(main::ClientContext& clientContext);

    // Minimum start timestamp over all currently open transactions (the snapshot horizon
    // that checkpoint retention must preserve). Returns INVALID_TRANSACTION when no
    // transaction is open. Brief lock acquisition.
    common::transaction_t snapshotHorizon();
    common::transaction_t getLastTimestamp() const {
        return lastTimestamp.load(std::memory_order_acquire);
    }
    // Start timestamps of all currently open transactions. Brief lock acquisition.
    std::vector<common::transaction_t> snapshotOpenStartTSs();
    // Pin behind the snapshot horizon: the minimum open start timestamp, the transaction
    // holding it, and the open-transaction count (which transaction pins WAL growth).
    // INVALID_TRANSACTION/0 when no transaction is open. Brief lock acquisition.
    struct HorizonPinInfo {
        common::transaction_t horizon = common::INVALID_TRANSACTION;
        common::transaction_t pinningTxnID = common::INVALID_TRANSACTION;
        size_t openTxnCount = 0;
    };
    HorizonPinInfo snapshotHorizonInfo();

    static TransactionManager* Get(const main::ClientContext& context);

    // Rollback holds the public-function mutex through undo replay. BEGIN registers a writer
    // under the same mutex. The count includes the rolling-back writer until replay finishes.
    // A count of one does not prove tail ownership: another writer may already have committed.
    bool hasMultipleActiveWriteTransactions() const {
        return activeWriteTransactionCount.load(std::memory_order_acquire) > 1;
    }

    // A transaction stages its inserts in its LocalStorage, with the columns of its catalog
    // snapshot, and appends them to the table's storage at commit. Another transaction's ADD
    // COLUMN, DROP COLUMN, or DROP TABLE therefore conflicts with them, and the second of the
    // two fails at statement time, before anything reaches the WAL: registering as a writer
    // fails in `checkTableUnchanged` if the table's columns changed or it was dropped after the
    // writer's snapshot, and the
    // DDL fails while another writer is registered. The DDL changes the catalog before it
    // checks, and both checks run under localWritersMtx, so one of them sees the other. Tables
    // are keyed by owner catalog name and table ID, as LocalStorage keys them.
    void addLocalWriter(const std::string& ownerCatalogName, common::table_id_t tableID,
        const storage::LocalStorage* writer, const std::function<void()>& checkTableUnchanged);
    void removeLocalWriter(const std::string& ownerCatalogName, common::table_id_t tableID,
        const storage::LocalStorage* writer);
    bool hasLocalWriterOtherThan(const std::string& ownerCatalogName, common::table_id_t tableID,
        const storage::LocalStorage* writer);

private:
    void commitAndCheckpoint(main::ClientContext& clientContext, Transaction* transaction);
    // COPY FROM and CREATE INDEX on a large ART skip the WAL and are durable only once the
    // checkpoint after their commit runs, which needs every other write transaction gone. So
    // they wait for the others to leave before committing, and are rolled back if one stays
    // open past the checkpoint wait timeout, or at once if another such commit is already
    // waiting. New write transactions wait from then until endForcedCheckpoint, so none can
    // block the checkpoint after the commit.
    void waitForOtherWritersBeforeForcedCheckpoint();
    void endForcedCheckpoint();
    bool hasNoActiveTransactions() const;
    void checkpointNoLock(main::ClientContext& clientContext,
        std::unique_lock<std::mutex> writeGate = {});
    void logAbortOfDurableCommit(uint64_t walBlockStart, const std::string& publishError);
    // An automatic checkpoint normally defers to active writers. Sustained deferral or WAL
    // growth makes one committing thread take the normal checkpoint drain path.
    void tryCheckpoint(main::ClientContext& clientContext, uint64_t checkpointThreshold);

    // This function locks the mutex to stop new transactions and waits until all transactions
    // (both read and write) leave the system. Used as a fallback.
    common::UniqLock stopNewTransactionsAndWaitUntilAllTransactionsLeave();

    // This function locks the mutex to stop new write transactions and waits until all active
    // write transactions leave the system. Read transactions are allowed to continue.
    std::unique_lock<std::mutex> stopNewWriteTransactionsAndWaitUntilAllWriteTransactionsLeave();

    // Reclaims superseded in-memory MVCC versions (see StorageManager::vacuumInMemoryUpdates).
    // Used by in-memory commits and checkpoints, which otherwise never prune version chains.
    void vacuumInMemoryUpdates(main::ClientContext& clientContext);

    bool hasActiveWriteTransactionNoLock() const {
        return activeWriteTransactionCount.load(std::memory_order_acquire) > 0;
    }

    // Note: Used by DBTest::createDB only.
    void setCheckPointWaitTimeoutForTransactionsToLeaveInMicros(uint64_t waitTimeInMicros) {
        checkpointWaitTimeoutInMicros = waitTimeInMicros;
    }

    void clearTransactionNoLock(common::transaction_t transactionID);

    // Registry maintenance, all under mtxForSerializingPublicFunctionCalls. The registry
    // pins retention only for the lifetime of each transaction; it imposes no timeout,
    // deadline, or eviction — a long-open reader pins the horizon until it closes.
    Transaction* registerTransactionNoLock(std::unique_ptr<Transaction> transaction);

private:
    storage::WAL& wal;
    // Declared before activeTransactions so it outlives the transactions destroyed with this
    // manager, whose LocalStorage deregisters from it.
    std::mutex localWritersMtx;
    std::map<std::pair<std::string, common::table_id_t>,
        std::unordered_set<const storage::LocalStorage*>>
        localWriters;
    // BEGINs are serialized and start timestamps never decrease, so the first open
    // transaction pins the snapshot horizon. Removing a transaction leaves the others
    // ordered, advancing the horizon without rescanning transactions that are still open.
    using transaction_list_t = std::list<std::unique_ptr<Transaction>>;
    transaction_list_t activeTransactions;
    // Stable list iterators allow arbitrary commit/rollback order with average O(1) lookup
    // and O(1) removal, including when many readers share the same start timestamp.
    std::unordered_map<common::transaction_t, transaction_list_t::iterator> activeTransactionIndex;
    common::transaction_t lastTransactionID;
    // Atomic so checkpointNoLock() can read and bump it before taking
    // mtxForSerializingPublicFunctionCalls.
    std::atomic<common::transaction_t> lastTimestamp{1};
    uint64_t nextWALCommitSequenceToPublish = 1;
    std::condition_variable cvForPublishingCommit;
    std::condition_variable cvForCommittingWriteTransaction;
    // Set while a forced-checkpoint commit waits for other writers and then commits and
    // checkpoints; cleared on timeout or by endForcedCheckpoint. Guarded by
    // mtxForSerializingPublicFunctionCalls; changes notify cvForCommittingWriteTransaction.
    bool forcedCheckpointPending = false;
    // This mutex serializes begin/commit/rollback calls to protect activeTransactions.
    std::mutex mtxForSerializingPublicFunctionCalls;
    // Held by a checkpoint for as long as it waits for write transactions to leave and then runs.
    // Those transactions need mtxForSerializingPublicFunctionCalls to leave, so nothing may block
    // on this mutex while holding that one: take this one first.
    std::mutex mtxForStartingNewTransactions;
    // Prevents concurrent checkpoints. Separate from mtxForSerializingPublicFunctionCalls so
    // that active writers can commit/rollback while the checkpoint is draining them.
    std::mutex mtxForCheckpoint;
    // Protected by mtxForCheckpoint. A failed drain starts a fresh deferral window, so the
    // same oversized WAL cannot make every subsequent commit wait for the same writer.
    uint64_t autoCheckpointSkips = 0;
    std::chrono::steady_clock::time_point firstAutoCheckpointSkip;
    uint64_t walBytesAtLastDrainAttempt = 0;
    // Atomic counter tracking active write/recovery transactions so the checkpoint drain loop
    // can poll without holding mtxForSerializingPublicFunctionCalls.
    std::atomic<uint32_t> activeWriteTransactionCount{0};
    std::atomic<uint32_t> committingWriteTransactionCount{0};
    uint64_t checkpointWaitTimeoutInMicros = common::DEFAULT_CHECKPOINT_WAIT_TIMEOUT_IN_MICROS;

    init_checkpointer_func_t initCheckpointerFunc;
    // Test seam: runs once, at the start of the next beginTransaction, before any lock is taken.
    // Set it only while no other transaction begins.
    std::function<void()> beforeNextBegin;
};
} // namespace transaction
} // namespace lbug
