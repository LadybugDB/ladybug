#include "transaction/transaction_context.h"

#include <exception>
#include <unordered_map>
#include <vector>

#include "common/exception/checkpoint.h"
#include "common/exception/runtime.h"
#include "common/exception/transaction_manager.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace transaction {

namespace {

enum class ModifiedDatabaseKind : uint8_t { NONE = 0, NATIVE = 1, ATTACHED = 2 };

struct AttachedTransactionEntry {
    main::AttachedDatabase* db = nullptr;
    std::unique_ptr<StorageTransaction> transaction;
    bool finalized = false;
};

} // namespace

struct TransactionContext::AttachedTransactionState {
    mutable std::mutex mtx;
    std::unordered_map<main::AttachedDatabase*, size_t> dbToIndex;
    std::vector<AttachedTransactionEntry> entries;
    ModifiedDatabaseKind modifiedKind = ModifiedDatabaseKind::NONE;
    main::AttachedDatabase* modifiedAttachedDB = nullptr;

    ~AttachedTransactionState() { releaseEntries(); }

    void releaseEntriesNoLock() {
        for (auto& entry : entries) {
            if (entry.db != nullptr) {
                entry.db->releaseActiveTransaction();
                entry.db = nullptr;
            }
        }
    }

    void releaseEntries() {
        std::lock_guard lck{mtx};
        releaseEntriesNoLock();
    }

    void clear() {
        std::lock_guard lck{mtx};
        releaseEntriesNoLock();
        entries.clear();
        dbToIndex.clear();
        modifiedKind = ModifiedDatabaseKind::NONE;
        modifiedAttachedDB = nullptr;
    }

    StorageTransaction* findNoLock(main::AttachedDatabase* db) {
        auto it = dbToIndex.find(db);
        if (it == dbToIndex.end()) {
            return nullptr;
        }
        return entries[it->second].transaction.get();
    }

    void insertNoLock(main::AttachedDatabase& db, std::unique_ptr<StorageTransaction> tx) {
        auto idx = entries.size();
        entries.push_back(AttachedTransactionEntry{&db, std::move(tx), false /* finalized */});
        dbToIndex.emplace(&db, idx);
        db.acquireActiveTransaction();
    }

    std::exception_ptr rollbackAllUnfinalized() {
        std::exception_ptr firstError;
        // Roll back in reverse invocation order (mirrors DuckDB MetaTransaction::Rollback).
        for (size_t i = entries.size(); i > 0; --i) {
            auto& entry = entries[i - 1];
            if (entry.finalized) {
                continue;
            }
            entry.finalized = true;
            try {
                entry.db->getStorageTransactionManager()->rollbackTransaction(*entry.transaction);
            } catch (...) {
                if (!firstError) {
                    firstError = std::current_exception();
                }
            }
        }
        return firstError;
    }

    std::exception_ptr commitRemainingReverse(main::ClientContext& context) {
        std::exception_ptr firstError;
        // Commit in reverse invocation order; on first error roll back the rest.
        for (size_t i = entries.size(); i > 0; --i) {
            auto& entry = entries[i - 1];
            if (entry.finalized) {
                continue;
            }
            entry.finalized = true;
            try {
                if (!firstError) {
                    entry.db->getStorageTransactionManager()->commitTransaction(context,
                        *entry.transaction);
                } else {
                    entry.db->getStorageTransactionManager()->rollbackTransaction(
                        *entry.transaction);
                }
            } catch (...) {
                if (!firstError) {
                    firstError = std::current_exception();
                }
            }
        }
        return firstError;
    }
};

TransactionContext::TransactionContext(main::ClientContext& clientContext)
    : clientContext{clientContext}, mode{TransactionMode::AUTO}, activeTransaction{nullptr},
      attachedState{std::make_unique<AttachedTransactionState>()} {}

TransactionContext::~TransactionContext() = default;

void TransactionContext::beginReadTransaction() {
    beginManualTransaction(TransactionType::READ_ONLY);
}

void TransactionContext::beginWriteTransaction() {
    beginManualTransaction(TransactionType::WRITE);
}

void TransactionContext::beginAutoTransaction(bool readOnlyStatement) {
    // LCOV_EXCL_START
    if (hasActiveTransaction()) {
        throw TransactionManagerException(
            "Cannot start a new transaction while there is an active transaction.");
    }
    // LCOV_EXCL_STOP
    beginTransactionInternal(
        readOnlyStatement ? TransactionType::READ_ONLY : TransactionType::WRITE);
}

void TransactionContext::beginRecoveryTransaction() {
    beginManualTransaction(TransactionType::RECOVERY);
}

void TransactionContext::validateManualTransaction(bool readOnlyStatement) const {
    DASSERT(hasActiveTransaction());
    if (activeTransaction->isReadOnly() && !readOnlyStatement) {
        throw TransactionManagerException(
            "Can not execute a write query inside a read-only transaction.");
    }
}

StorageTransaction& TransactionContext::getOrBeginAttachedTransaction(main::AttachedDatabase& db) {
    if (!hasActiveTransaction()) {
        throw TransactionManagerException("No active transaction.");
    }
    if (auto* existing = tryGetAttachedTransaction(db)) {
        return *existing;
    }
    auto* txnManager = db.getStorageTransactionManager();
    if (txnManager == nullptr) {
        throw RuntimeException(std::format(
            "Attached database '{}' does not provide a transaction manager.", db.getDBName()));
    }
    // Invoke extension code outside attachedState->mtx: startTransaction may re-enter the
    // transaction context (e.g. StorageTransaction::get/tryGet), which would deadlock.
    auto tx = txnManager->startTransaction(clientContext);
    if (tx == nullptr) {
        throw RuntimeException(std::format(
            "Transaction manager for attached database '{}' returned a null transaction.",
            db.getDBName()));
    }
    std::unique_ptr<StorageTransaction> duplicate;
    {
        std::unique_lock lck{attachedState->mtx};
        if (auto* existing = attachedState->findNoLock(&db)) {
            // Another thread won the race while we were starting the transaction; discard
            // the duplicate (RAII cleanup) after releasing the lock.
            duplicate = std::move(tx);
            return *existing;
        }
        attachedState->insertNoLock(db, std::move(tx));
        return *attachedState->entries.back().transaction;
    }
}

StorageTransaction* TransactionContext::tryGetAttachedTransaction(
    main::AttachedDatabase& db) const {
    std::lock_guard lck{attachedState->mtx};
    return attachedState->findNoLock(&db);
}

bool TransactionContext::hasActiveAttachedTransaction(const main::AttachedDatabase& db) const {
    std::lock_guard lck{attachedState->mtx};
    return attachedState->dbToIndex.contains(const_cast<main::AttachedDatabase*>(&db));
}

void TransactionContext::registerNativeDatabaseModify() {
    if (!hasActiveTransaction()) {
        return;
    }
    if (activeTransaction->isReadOnly()) {
        throw TransactionManagerException(
            "Can not execute a write query inside a read-only transaction.");
    }
    std::lock_guard lck{attachedState->mtx};
    if (attachedState->modifiedKind == ModifiedDatabaseKind::ATTACHED) {
        throw TransactionManagerException(std::format(
            "Attempting to write to the native database in a transaction that has already "
            "modified attached database '{}'. A single transaction can only write to a single "
            "database.",
            attachedState->modifiedAttachedDB->getDBName()));
    }
    attachedState->modifiedKind = ModifiedDatabaseKind::NATIVE;
}

StorageTransaction& TransactionContext::registerAttachedDatabaseModify(main::AttachedDatabase& db,
    DatabaseModificationType modification) {
    if (!hasActiveTransaction()) {
        throw TransactionManagerException("No active transaction.");
    }
    if (activeTransaction->isReadOnly()) {
        throw TransactionManagerException(
            "Can not execute a write query inside a read-only transaction.");
    }
    if (db.isReadOnly()) {
        throw RuntimeException(
            std::format("Cannot execute write operations on read-only attached database '{}'.",
                db.getDBName()));
    }
    if (!db.hasStorageTransactionManager()) {
        throw RuntimeException(std::format(
            "Attached database '{}' does not support write transactions.", db.getDBName()));
    }
    {
        std::lock_guard lck{attachedState->mtx};
        if (attachedState->modifiedKind == ModifiedDatabaseKind::NATIVE) {
            throw TransactionManagerException(std::format(
                "Attempting to write to attached database '{}' in a transaction that has "
                "already modified the native database. A single transaction can only write to "
                "a single database.",
                db.getDBName()));
        }
        if (attachedState->modifiedKind == ModifiedDatabaseKind::ATTACHED &&
            attachedState->modifiedAttachedDB != &db) {
            throw TransactionManagerException(std::format(
                "Attempting to write to attached database '{}' in a transaction that has "
                "already modified attached database '{}'. A single transaction can only write "
                "to a single database.",
                db.getDBName(), attachedState->modifiedAttachedDB->getDBName()));
        }
    }
    auto& tx = getOrBeginAttachedTransaction(db);
    // Extension hooks run without attachedState->mtx held (they may re-enter the coordinator).
    if (tx.isReadOnly()) {
        tx.setReadWrite();
    }
    tx.setModification(modification);
    {
        std::lock_guard lck{attachedState->mtx};
        if (attachedState->modifiedKind == ModifiedDatabaseKind::NATIVE) {
            throw TransactionManagerException(std::format(
                "Attempting to write to attached database '{}' in a transaction that has "
                "already modified the native database. A single transaction can only write to "
                "a single database.",
                db.getDBName()));
        }
        if (attachedState->modifiedKind == ModifiedDatabaseKind::ATTACHED &&
            attachedState->modifiedAttachedDB != &db) {
            throw TransactionManagerException(std::format(
                "Attempting to write to attached database '{}' in a transaction that has "
                "already modified attached database '{}'. A single transaction can only write "
                "to a single database.",
                db.getDBName(), attachedState->modifiedAttachedDB->getDBName()));
        }
        attachedState->modifiedKind = ModifiedDatabaseKind::ATTACHED;
        attachedState->modifiedAttachedDB = &db;
    }
    return tx;
}

bool TransactionContext::isNativeDatabaseModified() const {
    std::lock_guard lck{attachedState->mtx};
    return attachedState->modifiedKind == ModifiedDatabaseKind::NATIVE;
}

main::AttachedDatabase* TransactionContext::getModifiedAttachedDatabase() const {
    std::lock_guard lck{attachedState->mtx};
    return attachedState->modifiedAttachedDB;
}

void TransactionContext::commit() {
    if (!hasActiveTransaction()) {
        return;
    }
    auto* nativeTM = clientContext.getDatabase()->getTransactionManager();
    if (attachedState->modifiedKind == ModifiedDatabaseKind::ATTACHED) {
        // The attached database is the single writer in this transaction; native is unmodified.
        // Commit the modified attached database first so any conflict aborts cleanly before
        // closing read-only transactions.
        auto it = attachedState->dbToIndex.find(attachedState->modifiedAttachedDB);
        DASSERT(it != attachedState->dbToIndex.end());
        auto& modifiedEntry = attachedState->entries[it->second];
        modifiedEntry.finalized = true;
        try {
            modifiedEntry.db->getStorageTransactionManager()->commitTransaction(clientContext,
                *modifiedEntry.transaction);
        } catch (...) {
            auto commitError = std::current_exception();
            attachedState->rollbackAllUnfinalized();
            try {
                nativeTM->rollback(clientContext, activeTransaction->getID());
            } catch (...) {
                // Keep the original commit exception.
            }
            clearTransaction();
            std::rethrow_exception(commitError);
        }
        auto attachedError = attachedState->commitRemainingReverse(clientContext);
        try {
            nativeTM->commit(clientContext, activeTransaction);
        } catch (const CheckpointException&) {
            clearTransaction();
            throw;
        }
        clearTransaction();
        if (attachedError) {
            std::rethrow_exception(attachedError);
        }
        return;
    }

    try {
        nativeTM->commit(clientContext, activeTransaction);
    } catch (const CheckpointException&) {
        // TransactionManager has already released the transaction before running the
        // post-commit checkpoint. Close read-only attached sub-transactions best-effort.
        attachedState->commitRemainingReverse(clientContext);
        clearTransaction();
        throw;
    } catch (...) {
        attachedState->rollbackAllUnfinalized();
        throw;
    }
    auto attachedError = attachedState->commitRemainingReverse(clientContext);
    clearTransaction();
    if (attachedError) {
        std::rethrow_exception(attachedError);
    }
}

void TransactionContext::rollback() {
    if (!hasActiveTransaction()) {
        return;
    }
    auto attachedError = attachedState->rollbackAllUnfinalized();
    clientContext.getDatabase()->getTransactionManager()->rollback(clientContext,
        activeTransaction->getID());
    clearTransaction();
    if (attachedError) {
        std::rethrow_exception(attachedError);
    }
}

void TransactionContext::clearTransaction() {
    attachedState->clear();
    activeTransaction = nullptr;
    mode = TransactionMode::AUTO;
}

TransactionContext* TransactionContext::Get(const main::ClientContext& context) {
    return context.transactionContext.get();
}

void TransactionContext::beginManualTransaction(TransactionType transactionType) {
    std::unique_lock lck{mtx};
    beginTransactionInternal(transactionType);
    // Only once the begin succeeded: a refused BEGIN leaves the connection in auto-commit mode.
    mode = TransactionMode::MANUAL;
}

void TransactionContext::beginTransactionInternal(TransactionType transactionType) {
    DASSERT(!activeTransaction);
    attachedState->clear();
    activeTransaction = clientContext.getDatabase()->getTransactionManager()->beginTransaction(
        clientContext, transactionType);
}

} // namespace transaction
} // namespace lbug
