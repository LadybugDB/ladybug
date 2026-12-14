#include "processor/operator/base_partitioner_shared_state.h"

#include "storage/table/node_table.h"
#include "transaction/transaction.h"

namespace lbug::processor {
void PartitionerSharedState::initialize(const common::logical_type_vec_t&,
    common::idx_t numPartitioners, const main::ClientContext* clientContext) {
    DASSERT(numPartitioners >= 1 && numPartitioners <= DIRECTIONS);
    // Partition buffers cover committed node groups only; rels referencing uncommitted local nodes
    // (>= MAX_NUM_ROWS_IN_TABLE) are routed through LocalRelTable in Partitioner::executeInternal.
    numNodes[0] = srcNodeTable->getNumTotalRows(&transaction::DUMMY_TRANSACTION);
    if (numPartitioners > 1) {
        numNodes[1] = dstNodeTable->getNumTotalRows(&transaction::DUMMY_TRANSACTION);
    }
    numPartitions[0] = getNumPartitionsFromRows(numNodes[0]);
    if (numPartitioners > 1) {
        numPartitions[1] = getNumPartitionsFromRows(numNodes[1]);
    }
}

common::partition_idx_t PartitionerSharedState::getNextPartition(common::idx_t partitioningIdx) {
    DASSERT(partitioningIdx < DIRECTIONS);
    auto nextPartitionIdxToReturn = nextPartitionIdx[partitioningIdx]++;
    if (nextPartitionIdxToReturn >= numPartitions[partitioningIdx]) {
        return common::INVALID_PARTITION_IDX;
    }
    return nextPartitionIdxToReturn;
}

common::partition_idx_t PartitionerSharedState::getNumPartitionsFromRows(common::offset_t numRows) {
    return (numRows + common::StorageConfig::NODE_GROUP_SIZE - 1) /
           common::StorageConfig::NODE_GROUP_SIZE;
}

void PartitionerSharedState::resetState(common::idx_t partitioningIdx) {
    DASSERT(partitioningIdx < DIRECTIONS);
    nextPartitionIdx[partitioningIdx] = 0;
}
} // namespace lbug::processor
