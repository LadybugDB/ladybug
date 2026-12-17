#include "transaction/storage_transaction.h"

#include "main/client_context.h"
#include "transaction/transaction_context.h"

namespace lbug {
namespace transaction {

StorageTransaction& StorageTransaction::get(main::ClientContext& context,
    main::AttachedDatabase& db) {
    return TransactionContext::Get(context)->getOrBeginAttachedTransaction(db);
}

StorageTransaction* StorageTransaction::tryGet(main::ClientContext& context,
    main::AttachedDatabase& db) {
    return TransactionContext::Get(context)->tryGetAttachedTransaction(db);
}

} // namespace transaction
} // namespace lbug
