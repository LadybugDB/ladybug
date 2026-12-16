#pragma once

#include <cstdint>
#include <memory>

#include "common/api.h"
#include "common/cast.h"

namespace lbug {
namespace main {
class AttachedDatabase;
class ClientContext;
} // namespace main

namespace transaction {

// WIN32 defines DELETE as a macro (0x00010000L) in winnt.h, which would break
// compilation of the enum below. Push/pop to keep the fix local.
#pragma push_macro("DELETE")
#undef DELETE

enum class DatabaseModificationType : uint8_t {
    NONE = 0,
    INSERT = 1,
    DELETE = 2,
    UPDATE = 3,
    MERGE = 4,
    COPY_FROM = 5,
    CREATE_TABLE = 6,
    DROP_TABLE = 7,
    ALTER_TABLE = 8,
};

#pragma pop_macro("DELETE")

class StorageTransactionManager;

// Base class for transactions owned by a storage extension's AttachedDatabase.
// Analogous to DuckDB's Transaction base class: each attached database manages
// its own isolation, snapshot pinning, staging of uncommitted writes, and commit/rollback.
// Extension callbacks (e.g. StorageTransactionManager::startTransaction/commitTransaction/
// rollbackTransaction and StorageTransaction hooks) run without the coordinator's internal
// mutex held and must not assume that lock is held; re-entering the
// TransactionContext/StorageTransaction::get/tryGet APIs is allowed.
class LBUG_API StorageTransaction {
public:
    StorageTransaction(StorageTransactionManager& manager, main::ClientContext& clientContext)
        : manager{manager}, clientContext{&clientContext} {}
    virtual ~StorageTransaction() = default;

    StorageTransactionManager& getManager() const { return manager; }
    main::ClientContext* getClientContext() const { return clientContext; }

    bool isReadOnly() const { return readOnly; }
    // Called when the transaction performs its first write against this attached database.
    virtual void setReadWrite() { readOnly = false; }
    // Called before a write operation is executed against this attached database.
    virtual void setModification(DatabaseModificationType /*modification*/) {}

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }

    template<class TARGET>
    const TARGET& constCast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }

    // Lazily begins (or retrieves) the active StorageTransaction for `db` in `context`.
    static StorageTransaction& get(main::ClientContext& context, main::AttachedDatabase& db);
    // Returns the active StorageTransaction for `db` in `context`, or nullptr if none started.
    static StorageTransaction* tryGet(main::ClientContext& context, main::AttachedDatabase& db);

protected:
    StorageTransactionManager& manager;
    main::ClientContext* clientContext;
    bool readOnly = true;
};

// Base class for transaction managers owned by a storage extension's AttachedDatabase.
// Analogous to DuckDB's TransactionManager base class. Callbacks are invoked without the
// coordinator's internal mutex held and may re-enter StorageTransaction::get/tryGet.
class LBUG_API StorageTransactionManager {
public:
    explicit StorageTransactionManager(main::AttachedDatabase& db) : db{db} {}
    virtual ~StorageTransactionManager() = default;

    // Begin a transaction on this attached database (e.g., pin a snapshot).
    virtual std::unique_ptr<StorageTransaction> startTransaction(main::ClientContext& context) = 0;

    // Atomically publish/commit the transaction's changes. Throw on conflict or failure.
    virtual void commitTransaction(main::ClientContext& context,
        StorageTransaction& transaction) = 0;

    // Discard any uncommitted changes made by this transaction.
    virtual void rollbackTransaction(StorageTransaction& transaction) = 0;

    // Optional checkpoint/compaction hook.
    virtual void checkpoint(main::ClientContext& /*context*/, bool /*force*/ = false) {}

    main::AttachedDatabase& getDB() const { return db; }

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }

    template<class TARGET>
    const TARGET& constCast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }

protected:
    main::AttachedDatabase& db;
};

} // namespace transaction
} // namespace lbug
