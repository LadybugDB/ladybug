#pragma once

#include <memory>
#include <string>

#include "common/api.h"
#include "main/attached_database.h"

namespace lbug {
namespace binder {
struct AttachOption;
}
namespace catalog {
class Catalog;
}
namespace transaction {
class StorageTransactionManager;
}

namespace storage {

// Extension-defined state shared across attachments created by a StorageExtension
// (mirrors DuckDB's StorageExtensionInfo).
struct LBUG_API StorageExtensionInfo {
    virtual ~StorageExtensionInfo() = default;
};

// Legacy attach callback returning a fully constructed AttachedDatabase.
using attach_function_t = std::unique_ptr<main::AttachedDatabase> (*)(std::string dbPath,
    std::string dbName, main::ClientContext* clientContext,
    const binder::AttachOption& attachOption);

// DuckDB-style split attach callbacks: create the extension-owned Catalog first,
// then construct its matching StorageTransactionManager with a reference to the
// AttachedDatabase and Catalog.
using attach_catalog_function_t = std::unique_ptr<catalog::Catalog> (*)(
    StorageExtensionInfo* storageInfo, main::ClientContext& clientContext,
    main::AttachedDatabase& db, const std::string& dbName, const std::string& dbPath,
    const binder::AttachOption& attachOption);

using create_transaction_manager_t = std::unique_ptr<transaction::StorageTransactionManager> (*)(
    StorageExtensionInfo* storageInfo, main::AttachedDatabase& db, catalog::Catalog& catalog);

class LBUG_API StorageExtension {
public:
    explicit StorageExtension(attach_function_t attachFunction) : attachFunction{attachFunction} {}

    StorageExtension(attach_catalog_function_t attachCatalogFunction,
        create_transaction_manager_t createTransactionManagerFunction,
        std::shared_ptr<StorageExtensionInfo> storageInfo = nullptr)
        : attachFunction{nullptr}, attachCatalogFunction{attachCatalogFunction},
          createTransactionManagerFunction{createTransactionManagerFunction},
          storageInfo{std::move(storageInfo)} {}

    virtual bool canHandleDB(std::string /*dbType*/) const { return false; }

    std::unique_ptr<main::AttachedDatabase> attach(std::string dbName, std::string dbPath,
        main::ClientContext* clientContext, const binder::AttachOption& attachOption) const;

    std::unique_ptr<main::AttachedDatabase> attach(std::string dbName, std::string dbPath,
        std::string dbType, main::ClientContext* clientContext,
        const binder::AttachOption& attachOption) const;

    StorageExtensionInfo* getStorageInfo() const { return storageInfo.get(); }

    virtual ~StorageExtension() = default;

private:
    attach_function_t attachFunction = nullptr;
    attach_catalog_function_t attachCatalogFunction = nullptr;
    create_transaction_manager_t createTransactionManagerFunction = nullptr;
    std::shared_ptr<StorageExtensionInfo> storageInfo;
};

} // namespace storage
} // namespace lbug
