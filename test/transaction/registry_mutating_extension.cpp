#include "catalog/catalog.h"
#include "common/exception/runtime.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "transaction/transaction.h"

namespace {
constexpr auto DROP_GRAPH_NAME = "extension_drop_target";
constexpr auto LOADED_TOO_LATE_TABLE_NAME = "extension_loaded_too_late";
} // namespace

extern "C" {
// The extension loads live on the standalone graph session before its record is replayed
// on the main database, so init must no-op when the graph is not loaded there.
#if defined(_WIN32)
#define INIT_EXPORT __declspec(dllexport)
#else
#define INIT_EXPORT __attribute__((visibility("default")))
#endif
INIT_EXPORT void init(lbug::main::ClientContext* context) {
    // Lets a test tell whether recovery loaded the extension before or after it replayed the
    // statement that created this table.
    if (lbug::catalog::Catalog::Get(*context)->containsTable(
            lbug::transaction::Transaction::Get(*context), LOADED_TOO_LATE_TABLE_NAME)) {
        throw lbug::common::RuntimeException("The extension was loaded after the table");
    }
    auto databaseManager = lbug::main::DatabaseManager::Get(*context);
    if (databaseManager->hasGraph(DROP_GRAPH_NAME)) {
        databaseManager->dropGraph(DROP_GRAPH_NAME, context);
    }
}

INIT_EXPORT const char* name() {
    return "registry_mutator";
}
}
