# Writable Storage Extensions

Ladybug supports DuckDB-style pluggable writable storage extensions. Instead of plugging individual
format-backed tables into Ladybug's native catalog, WAL, and MVCC, a storage extension attaches a
whole database that owns its own catalog, transactions, DDL, scans, and DML operators.

Core retains query processing, cross-database read-only joins (between native and attached
databases, or across multiple attached databases), and transaction coordination enforcing that a
single transaction writes to at most one database. Durability, isolation, and snapshot management
are the extension's responsibility; native `LocalStorage`, WAL, and MVCC remain untouched.

## Architecture Overview

A writable storage extension integrates through four interfaces:

1. **`storage::StorageExtension`** (`src/include/storage/storage_extension.h`)
   Registers a database type (`DBTYPE`) and constructs an `AttachedDatabase` using either:
   - the DuckDB-style split factories (`attach_catalog_function_t` +
     `create_transaction_manager_t`, with optional shared `StorageExtensionInfo`), or
   - a custom `attach_function_t` returning a subclass of `main::AttachedDatabase`.

2. **`main::AttachedDatabase`** (`src/include/main/attached_database.h`)
   Owns the extension's `catalog::Catalog` and `transaction::StorageTransactionManager`, tracks
   `isReadOnly()`, declares `ownsCatalog()` (defaults to `true` whenever a
   `StorageTransactionManager` is attached), and exposes `initialize(ClientContext&)` and
   `onDetach(ClientContext&)` lifecycle hooks. On destruction, the transaction manager is destroyed
   before the catalog.

3. **`transaction::StorageTransactionManager` & `transaction::StorageTransaction`**
   (`src/include/transaction/storage_transaction.h`)
   Manages extension-side transactions:
   - `startTransaction(ClientContext&)` — lazily invoked on the first read or write touching the
     attached database inside a Ladybug transaction (e.g., pin a snapshot).
   - `StorageTransaction::setReadWrite()` / `setModification(DatabaseModificationType)` — invoked
     before executing a write against the attached database.
   - `commitTransaction(ClientContext&, StorageTransaction&)` — atomically publish changes (e.g.,
     atomic HEAD/manifest swap). Throwing an exception aborts the transaction cleanly.
   - `rollbackTransaction(StorageTransaction&)` — discard uncommitted changes.
   - `checkpoint(ClientContext&, bool force)` — optional compaction/checkpoint hook invoked by
     `CHECKPOINT`.

4. **`catalog::Catalog` Virtual Hooks** (`src/include/catalog/catalog.h`)
   Extension catalogs subclass `catalog::Catalog` and override:
   - **Transaction-aware catalog lookups:** `containsTable`, `getTableCatalogEntry`,
     `getNodeTableEntries`, `getRelGroupEntries`, `getTableEntries`. Use
     `getStorageTransaction(transaction)` / `tryGetStorageTransaction(transaction)` to resolve the
     current transaction's view (including uncommitted DDL).
   - **DDL hooks:** `createTable`, `dropTable`, `alterTable`.
   - **Scan & extend planning hooks:** `planScanNodeTable`, `planExtend` (and/or
     `TableCatalogEntry::getBoundScanInfo` for table-function scans).
   - **DML planning hooks:** `planInsert`, `planSetProperty`, `planDelete`, `planMerge`,
     `planCopyFrom`.

## Transaction Coordination & Single-Writer Rule

`transaction::TransactionContext` acts as the multi-database transaction coordinator (analogous to
DuckDB's `MetaTransaction`):

- **Lazy begin:** Starting a Ladybug transaction (`BEGIN TRANSACTION` or auto-commit) does not
  start sub-transactions in attached databases. An extension's `startTransaction()` is called only
  when a statement actually reads or writes that attached database.
- **Single-modified-database rule:** A single transaction may read from the native database and any
  number of attached databases simultaneously, but it may write to **at most one** database (either
  the native database or one writable attached database). Attempting to write to a second database
  in the same transaction throws `TransactionManagerException` and rolls back the transaction.
- **Read-only enforcement:**
  - `ATTACH 'path' AS alias (DBTYPE myext, read_only = true)` (or `readonly = true`) marks the
    attached database read-only and rejects all DDL/DML writes to it.
  - `BEGIN TRANSACTION READ ONLY` rejects all writes to attached databases.
- **Commit ordering:**
  - When an attached database was modified (native is unmodified), core commits that attached
    database first. If its `commitTransaction()` throws (for example, an optimistic concurrency
    conflict on a snapshot swap), remaining read-only sub-transactions and the native transaction
    are rolled back and the error is returned to the caller.
  - When the native database was modified (attached databases are read-only), core commits the
    native transaction first and then closes read-only attached sub-transactions in reverse
    invocation order.
- **Rollback ordering:** All unfinalized attached sub-transactions are rolled back in reverse
  invocation order before rolling back the native transaction.
- **Detach safety:** `DETACH <alias>` refuses to detach a database that has an active transaction
  in the current connection, and invokes `AttachedDatabase::onDetach(ClientContext&)` before
  tearing down the attachment.

## Cypher Usage

### Attaching, Selecting, and Detaching

```cypher
-- Attach a writable storage extension database
ATTACH '/path/to/store' AS ext (DBTYPE myext);

-- Attach read-only
ATTACH '/path/to/store' AS ro_ext (DBTYPE myext, read_only = true);

-- Qualify tables with <alias>.<Table>
CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING);
CREATE REL TABLE ext.Knows (FROM ext.Person TO ext.Person, weight INT64);

-- Or switch the default database with USE
USE ext;
CREATE (:Person {id: 1, name: 'Alice'});
MATCH (p:Person) RETURN p.id, p.name;

-- Inspect tables across native and attached databases
CALL show_tables() RETURN *;
CALL table_info('ext.Person') RETURN *;

-- Detach when done
DETACH ext;
```

### Transactions, Read-Your-Own-Writes, and Cross-Database Queries

```cypher
-- Atomic multi-statement transaction on an attached database
BEGIN TRANSACTION;
CREATE (:ext.Person {id: 1, name: 'Alice'});
CREATE (:ext.Person {id: 2, name: 'Bob'});
MATCH (a:ext.Person {id: 1}), (b:ext.Person {id: 2})
CREATE (a)-[:Knows {weight: 5}]->(b);
-- Scans inside the same transaction see uncommitted writes
MATCH (a:ext.Person)-[r:Knows]->(b:ext.Person) RETURN a.name, r.weight, b.name;
COMMIT;

-- Read-only join across native and attached databases
MATCH (n:NativePerson), (e:ext.Person)
WHERE n.id = e.id
RETURN n.name, e.name;

-- Copy from a native query into an attached database
COPY ext.Person FROM (MATCH (n:NativePerson) RETURN n.id, n.name);
```

## Implementing a Writable Storage Extension

### 1. Define `StorageTransaction` and `StorageTransactionManager`

```cpp
class MyTransaction final : public lbug::transaction::StorageTransaction {
public:
    MyTransaction(lbug::transaction::StorageTransactionManager& manager,
        lbug::main::ClientContext& context, std::shared_ptr<const MySnapshot> baseSnapshot)
        : StorageTransaction{manager, context}, baseSnapshot{std::move(baseSnapshot)} {}

    void setReadWrite() override {
        StorageTransaction::setReadWrite();
        if (!workingSnapshot) {
            workingSnapshot = std::make_shared<MySnapshot>(*baseSnapshot);
        }
    }

    const MySnapshot& getActiveSnapshot() const {
        return workingSnapshot ? *workingSnapshot : *baseSnapshot;
    }
    MySnapshot& getMutableSnapshot() { return *workingSnapshot; }

private:
    std::shared_ptr<const MySnapshot> baseSnapshot;
    std::shared_ptr<MySnapshot> workingSnapshot;
};

class MyTransactionManager final : public lbug::transaction::StorageTransactionManager {
public:
    MyTransactionManager(lbug::main::AttachedDatabase& db, MyStore& store)
        : StorageTransactionManager{db}, store{store} {}

    std::unique_ptr<lbug::transaction::StorageTransaction> startTransaction(
        lbug::main::ClientContext& context) override {
        return std::make_unique<MyTransaction>(*this, context, store.currentSnapshot());
    }

    void commitTransaction(lbug::main::ClientContext& /*context*/,
        lbug::transaction::StorageTransaction& tx) override {
        auto& myTx = tx.cast<MyTransaction>();
        if (!myTx.isReadOnly()) {
            store.publishAtomicSwap(myTx); // throws on conflict
        }
    }

    void rollbackTransaction(lbug::transaction::StorageTransaction& /*tx*/) override {
        // Discard workingSnapshot when tx is destroyed.
    }

private:
    MyStore& store;
};
```

### 2. Implement `Catalog` Subclass

Subclass `lbug::catalog::Catalog`:

- Override the table lookup virtuals (`containsTable`, `getTableCatalogEntry`,
  `getNodeTableEntries`, `getRelGroupEntries`, `getTableEntries`), fetching the active
  `MyTransaction` via `getStorageTransaction(transaction).cast<MyTransaction>()`.
- Set `entry->setOwningCatalog(const_cast<Catalog*>(this))` on every `NodeTableCatalogEntry` and
  `RelGroupCatalogEntry` returned by your catalog so the binder, optimizer, and mapper always know
  which attached database owns the entry.
- Override any DDL hooks your format supports (`createTable`, `dropTable`, `alterTable`). Unridden
  hooks throw a clear runtime error.
- Override scan and DML planning hooks (`planScanNodeTable`, `planExtend`, `planInsert`,
  `planSetProperty`, `planDelete`, `planMerge`, `planCopyFrom`). Inside each `PhysicalOperator` at
  execution time, obtain the current transaction via:

```cpp
auto& tx = lbug::transaction::StorageTransaction::get(*context->clientContext, *attachedDB)
               .cast<MyTransaction>();
```

Because `StorageTransaction::get(...)` resolves the active transaction at execution time, plans do
not hold stale transaction references.

### 3. Register the `StorageExtension`

```cpp
class MyStorageExtension final : public lbug::storage::StorageExtension {
public:
    explicit MyStorageExtension(std::shared_ptr<MyExtensionInfo> info)
        : StorageExtension{attachCatalog, createTransactionManager, std::move(info)} {}

    bool canHandleDB(std::string dbType) const override {
        return lbug::common::StringUtils::caseInsensitiveEquals(dbType, "myext");
    }

    static std::unique_ptr<lbug::catalog::Catalog> attachCatalog(
        lbug::storage::StorageExtensionInfo* storageInfo, lbug::main::ClientContext& context,
        lbug::main::AttachedDatabase& db, const std::string& dbName, const std::string& dbPath,
        const lbug::binder::AttachOption& options);

    static std::unique_ptr<lbug::transaction::StorageTransactionManager> createTransactionManager(
        lbug::storage::StorageExtensionInfo* storageInfo, lbug::main::AttachedDatabase& db,
        lbug::catalog::Catalog& catalog);
};

// Inside Extension::load(ClientContext* context):
context->getDatabase()->registerStorageExtension("myext",
    std::make_unique<MyStorageExtension>(std::move(info)));
```

## Notes for Extension Authors

- **Scans & Rel Extend:** Core emits standard flat-bound `LogicalExtend` for extension-owned
  attached databases (skipping native packed-extend, count-rel-table fast paths, and native PK/ART
  index rewrites), while still forwarding zone-map `propertyPredicates` on `LogicalScanNodeTable`.
- **`COPY FROM` on Rel Tables:** Core skips native primary-key index lookup and CSR partitioning
  for extension-owned rel tables. `BoundCopyFromInfo::columnExprs` contains
  `[srcKey, dstKey, prop1, ...]` directly evaluable against `LogicalCopyFrom::getSchema()` via
  `processor::ExpressionMapper`.
- **Backwards Compatibility:** Existing read-only storage extensions (`duckdb`, `sqlite`,
  `postgres`, `pg_client`, `adbc`, `iceberg`, `ducklake`, `unity_catalog`) continue to use the
  legacy `StorageExtension(attach_function_t)` constructor and `CatalogExtension` with
  `ownsCatalog() == false` and `isReadOnly() == true`, requiring no changes.

See `test/storage/writable_storage_extension_test.cpp` for a complete working reference
implementation of an in-memory snapshot-versioned graph storage extension supporting full DDL,
scans, extends, DML (`CREATE`, `SET`, `DELETE`, `DETACH DELETE`, `MERGE`, `COPY FROM`), snapshot
isolation, optimistic commit conflicts, and cross-database joins.
