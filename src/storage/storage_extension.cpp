#include "storage/storage_extension.h"

#include "binder/bound_attach_info.h"
#include "common/exception/binder.h"
#include "common/exception/runtime.h"
#include "common/types/types.h"
#include "transaction/storage_transaction.h"
#include <format>

namespace lbug {
namespace storage {

namespace {

bool parseReadOnlyOption(const binder::AttachOption& attachOption) {
    for (const auto* key : {"read_only", "readonly"}) {
        auto it = attachOption.options.find(key);
        if (it == attachOption.options.end()) {
            continue;
        }
        const auto& val = it->second;
        if (val.getDataType().getLogicalTypeID() != common::LogicalTypeID::BOOL) {
            throw common::BinderException(
                std::format("Attach option '{}' must be a BOOLEAN.", key));
        }
        return val.getValue<bool>();
    }
    return false;
}

} // namespace

std::unique_ptr<main::AttachedDatabase> StorageExtension::attach(std::string dbName,
    std::string dbPath, main::ClientContext* clientContext,
    const binder::AttachOption& attachOption) const {
    return attach(std::move(dbName), std::move(dbPath), "" /* dbType */, clientContext,
        attachOption);
}

std::unique_ptr<main::AttachedDatabase> StorageExtension::attach(std::string dbName,
    std::string dbPath, std::string dbType, main::ClientContext* clientContext,
    const binder::AttachOption& attachOption) const {
    if (attachFunction != nullptr) {
        return attachFunction(std::move(dbName), std::move(dbPath), clientContext, attachOption);
    }
    if (attachCatalogFunction == nullptr || createTransactionManagerFunction == nullptr) {
        throw common::RuntimeException(
            std::format("Storage extension for '{}' does not provide attach callbacks.", dbType));
    }
    const bool readOnly = parseReadOnlyOption(attachOption);
    auto db = std::make_unique<main::AttachedDatabase>(dbName, dbType, readOnly);
    auto catalog =
        attachCatalogFunction(storageInfo.get(), *clientContext, *db, dbName, dbPath, attachOption);
    if (catalog == nullptr) {
        throw common::RuntimeException(std::format(
            "Storage extension attach callback for '{}' returned a null catalog.", dbType));
    }
    db->setCatalog(std::move(catalog));
    auto txnManager = createTransactionManagerFunction(storageInfo.get(), *db, *db->getCatalog());
    if (txnManager == nullptr) {
        throw common::RuntimeException(std::format(
            "Storage extension transaction manager callback for '{}' returned null.", dbType));
    }
    db->setStorageTransactionManager(std::move(txnManager));
    return db;
}

} // namespace storage
} // namespace lbug
