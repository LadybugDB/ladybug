#pragma once

#include <memory>
#include <mutex>

#include "storage_transaction.h"
#include "transaction.h"

namespace lbug {

namespace main {
class AttachedDatabase;
class ClientContext;
} // namespace main

namespace transaction {

/**
 * If the connection is in AUTO_COMMIT mode, any query over the connection will be wrapped around
 * a transaction and committed (even if the query is READ_ONLY).
 * If the connection is in MANUAL transaction mode, which happens only if an application
 * manually begins a transaction (see below), then an application has to manually commit or
 * rollback the transaction by calling commit() or rollback().
 *
 * AUTO_COMMIT is the default mode when a Connection is created. If an application calls
 * begin[ReadOnly/Write]Transaction at any point and the begin succeeds, the mode switches to
 * MANUAL; a refused begin leaves the connection in AUTO_COMMIT. This creates
 * an "active transaction" in the connection. When a connection is in MANUAL mode and the
 * active transaction is rolled back or committed, then the active transaction is removed (so
 * the connection no longer has an active transaction), and the mode automatically switches
 * back to AUTO_COMMIT.
 * Note: When a Connection object is deconstructed, if the connection has an active (manual)
 * transaction, then the active transaction is rolled back.
 */
enum class TransactionMode : uint8_t { AUTO = 0, MANUAL = 1 };

class LBUG_API TransactionContext {
public:
    explicit TransactionContext(main::ClientContext& clientContext);
    ~TransactionContext();

    bool isAutoTransaction() const { return mode == TransactionMode::AUTO; }

    void beginReadTransaction();
    void beginWriteTransaction();
    void beginAutoTransaction(bool readOnlyStatement);
    void beginRecoveryTransaction();
    void validateManualTransaction(bool readOnlyStatement) const;

    void commit();
    void rollback();

    TransactionMode getTransactionMode() const { return mode; }
    bool hasActiveTransaction() const { return activeTransaction != nullptr; }
    Transaction* getActiveTransaction() const { return activeTransaction; }

    void clearTransaction();

    // Multi-database transaction coordination (DuckDB MetaTransaction-style):
    // Lazily begins (or returns) the StorageTransaction for `db` in the active transaction.
    StorageTransaction& getOrBeginAttachedTransaction(main::AttachedDatabase& db);
    // Returns the active StorageTransaction for `db`, or nullptr if none has been started.
    StorageTransaction* tryGetAttachedTransaction(main::AttachedDatabase& db) const;
    // Returns true if the active transaction has an open StorageTransaction for `db`.
    bool hasActiveAttachedTransaction(const main::AttachedDatabase& db) const;
    // Marks the native database as modified in the active transaction, enforcing that
    // a single transaction writes to at most one database.
    void registerNativeDatabaseModify();
    // Marks `db` as modified in the active transaction, validating write eligibility and
    // single-modified-database semantics, lazily starting its StorageTransaction, and
    // promoting it to read-write.
    StorageTransaction& registerAttachedDatabaseModify(main::AttachedDatabase& db,
        DatabaseModificationType modification);

    bool isNativeDatabaseModified() const;
    main::AttachedDatabase* getModifiedAttachedDatabase() const;

    static TransactionContext* Get(const main::ClientContext& context);

private:
    void beginTransactionInternal(TransactionType transactionType);
    void beginManualTransaction(TransactionType transactionType);

private:
    struct AttachedTransactionState;

    std::mutex mtx;
    main::ClientContext& clientContext;
    // MANUAL implies activeTransaction != nullptr: beginManualTransaction sets the mode only after
    // the begin succeeded and clearTransaction resets both. Only beginManualTransaction takes mtx;
    // the invariant relies on a connection being used by one thread at a time.
    TransactionMode mode;
    Transaction* activeTransaction;
    std::unique_ptr<AttachedTransactionState> attachedState;
};

} // namespace transaction
} // namespace lbug
