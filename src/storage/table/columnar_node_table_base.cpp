#include "storage/table/columnar_node_table_base.h"

#include "common/data_chunk/sel_vector.h"
#include "common/exception/runtime.h"
#include "main/client_context.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

common::row_idx_t ColumnarNodeTableBase::getNumTotalRows(const Transaction* transaction) {
    return getTotalRowCount(transaction);
}

TableStats ColumnarNodeTableBase::getStats(const Transaction* transaction) const {
    auto stats = NodeTable::getStats(transaction);
    stats.incrementCardinality(getTotalRowCount(transaction));
    return stats;
}

} // namespace storage
} // namespace lbug
