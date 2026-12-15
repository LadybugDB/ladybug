#include "processor/operator/ddl/create_table.h"

#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/exception/binder.h"
#include "main/attached_database.h"
#include "main/database_manager.h"
#include "processor/execution_context.h"
#include "storage/storage_manager.h"
#include "transaction/transaction_context.h"
#include <format>

using namespace lbug::catalog;
using namespace lbug::common;

namespace lbug {
namespace processor {

void CreateTable::executeInternal(ExecutionContext* context) {
    auto clientContext = context->clientContext;
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto memoryManager = storage::MemoryManager::Get(*clientContext);
    if (!info.dbName.empty()) {
        auto* attachedDB =
            main::DatabaseManager::Get(*clientContext)->getAttachedDatabase(info.dbName);
        auto* attachedCatalog = attachedDB->getCatalog();
        if (attachedCatalog->containsTable(transaction, info.tableName)) {
            switch (info.onConflict) {
            case ConflictAction::ON_CONFLICT_DO_NOTHING: {
                appendMessage(std::format("Table {} already exists.", info.tableName),
                    memoryManager);
                return;
            }
            case ConflictAction::ON_CONFLICT_THROW: {
                throw BinderException(info.tableName + " already exists in catalog.");
            }
            default:
                UNREACHABLE_CODE;
            }
        }
        auto& extTx = transaction::TransactionContext::Get(*clientContext)
                          ->getOrBeginAttachedTransaction(*attachedDB);
        attachedCatalog->createTable(*clientContext, extTx, info);
        appendMessage(std::format("Table {} has been created.", info.tableName), memoryManager);
        sharedState->tableCreated = true;
        return;
    }
    auto catalog = Catalog::Get(*clientContext);
    // Check conflict
    if (catalog->containsTable(transaction, info.tableName)) {
        switch (info.onConflict) {
        case ConflictAction::ON_CONFLICT_DO_NOTHING: {
            appendMessage(std::format("Table {} already exists.", info.tableName), memoryManager);
            return;
        }
        case ConflictAction::ON_CONFLICT_THROW: {
            throw BinderException(info.tableName + " already exists in catalog.");
        }
        default:
            UNREACHABLE_CODE;
        }
    }
    // Create the table.
    CatalogEntry* entry = nullptr;
    switch (info.type) {
    case CatalogEntryType::NODE_TABLE_ENTRY:
    case CatalogEntryType::REL_GROUP_ENTRY: {
        entry = catalog->createTableEntry(transaction, info);
    } break;
    default:
        UNREACHABLE_CODE;
    }
    storage::StorageManager::Get(*clientContext)
        ->createTable(entry->ptrCast<TableCatalogEntry>(), clientContext);
    appendMessage(std::format("Table {} has been created.", info.tableName), memoryManager);
    sharedState->tableCreated = true;
}

} // namespace processor
} // namespace lbug
