#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>

#include "common/api.h"
#include "extension/catalog_extension.h"
#include "storage/storage_manager.h"
#include "transaction/storage_transaction.h"
#include "transaction/transaction_manager.h"

namespace duckdb {
class QueryResult;
}

namespace lbug {
namespace main {

class LBUG_API AttachedDatabase {
public:
    AttachedDatabase(std::string dbName, std::string dbType,
        std::unique_ptr<extension::CatalogExtension> catalog);

    // Construct an attached database with an extension-owned catalog and optional
    // transaction manager (DuckDB-style writable storage extension).
    AttachedDatabase(std::string dbName, std::string dbType,
        std::unique_ptr<catalog::Catalog> catalog,
        std::unique_ptr<transaction::StorageTransactionManager> storageTransactionManager,
        bool readOnly = false);

    // Construct an empty attached database shell to be populated by StorageExtension's
    // attachCatalog + createTransactionManager factories.
    AttachedDatabase(std::string dbName, std::string dbType, bool readOnly);

    virtual ~AttachedDatabase();

    std::string getDBName() const { return dbName; }

    std::string getDBType() const { return dbType; }

    catalog::Catalog* getCatalog() { return catalog.get(); }
    const catalog::Catalog* getCatalog() const { return catalog.get(); }
    void setCatalog(std::unique_ptr<catalog::Catalog> catalog_);

    transaction::StorageTransactionManager* getStorageTransactionManager() {
        return storageTransactionManager.get();
    }
    const transaction::StorageTransactionManager* getStorageTransactionManager() const {
        return storageTransactionManager.get();
    }
    bool hasStorageTransactionManager() const { return storageTransactionManager != nullptr; }
    void setStorageTransactionManager(
        std::unique_ptr<transaction::StorageTransactionManager> manager) {
        storageTransactionManager = std::move(manager);
    }

    bool isReadOnly() const { return readOnly; }
    void setReadOnly(bool readOnly_) { readOnly = readOnly_; }

    // Tracks open StorageTransactions held by any connection's TransactionContext so that
    // DETACH cannot destroy this database while another connection can still reach it.
    void acquireActiveTransaction() {
        activeTransactionCount.fetch_add(1, std::memory_order_acq_rel);
    }
    void releaseActiveTransaction() {
        activeTransactionCount.fetch_sub(1, std::memory_order_acq_rel);
    }
    bool hasActiveTransactions() const {
        return activeTransactionCount.load(std::memory_order_acquire) > 0;
    }

    // True when this attached database owns its own graph catalog (node/rel tables,
    // transactions, and/or DML) directly instead of injecting shadow entries into the
    // main catalog. Defaults to true when a StorageTransactionManager is attached.
    virtual bool ownsCatalog() const { return storageTransactionManager != nullptr; }

    // Lifecycle hooks invoked on ATTACH (after construction) and DETACH (before teardown).
    virtual void initialize(ClientContext& /*context*/) {}
    virtual void onDetach(ClientContext& /*context*/) {}

    virtual std::unique_ptr<duckdb::QueryResult> executeQuery(const std::string& query) const;

    // Get column names for a table in the attached database
    // Returns empty vector if table doesn't exist or on error
    virtual std::vector<std::string> getTableColumnNames(const std::string& tableName) const;

    void invalidateCache();

    template<class TARGET>
    const TARGET& constCast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }

protected:
    std::string dbName;
    std::string dbType;
    std::unique_ptr<catalog::Catalog> catalog;
    // Appended at the end for extension ABI safety.
    std::unique_ptr<transaction::StorageTransactionManager> storageTransactionManager;
    bool readOnly = true;
    std::atomic<size_t> activeTransactionCount{0};
};

class AttachedLbugDatabase final : public AttachedDatabase {
public:
    AttachedLbugDatabase(std::string dbPath, std::string dbName, std::string dbType,
        ClientContext* clientContext);

    bool ownsCatalog() const override { return true; }

    storage::StorageManager* getStorageManager() { return storageManager.get(); }

    transaction::TransactionManager* getTransactionManager() { return transactionManager.get(); }

private:
    std::unique_ptr<storage::StorageManager> storageManager;
    std::unique_ptr<transaction::TransactionManager> transactionManager;
};

} // namespace main
} // namespace lbug
