#include "processor/operator/aggregate/base_aggregate.h"

#include "main/client_context.h"
#include "processor/operator/aggregate/aggregate_hash_table.h"
#include <bit>

using namespace lbug::function;

namespace lbug {
namespace processor {

size_t getNumPartitionsForParallelism(main::ClientContext* context) {
    return context->getMaxNumThreadForExec();
}

BaseAggregateSharedState::BaseAggregateSharedState(
    const std::vector<AggregateFunction>& aggregateFunctions, size_t numPartitions)
    : currentOffset{0}, aggregateFunctions{copyVector(aggregateFunctions)}, numThreads{0},
      // numPartitions - 1 since we want the bit width of the largest value that
      // could be used to index the partitions
      shiftForPartitioning{
          static_cast<uint8_t>(sizeof(common::hash_t) * 8 - std::bit_width(numPartitions - 1))},
      readyForFinalization{false} {}

void BaseAggregate::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* /*context*/) {
    aggInputs.clear();
    for (auto& info : aggInfos) {
        auto aggregateInput = AggregateInput();
        if (info.aggVectorPos.dataChunkPos == INVALID_DATA_CHUNK_POS) {
            aggregateInput.aggregateVector = nullptr;
        } else {
            aggregateInput.aggregateVector = resultSet->getValueVector(info.aggVectorPos).get();
        }
        for (auto dataChunkPos : info.multiplicityChunksPos) {
            aggregateInput.multiplicityChunks.push_back(
                resultSet->getDataChunk(dataChunkPos).get());
        }
        aggInputs.push_back(std::move(aggregateInput));
    }
}

void BaseAggregateSharedState::HashTableQueue::clear() {
    delete headBlock.exchange(nullptr);
    TupleBlock* block = nullptr;
    while (queuedTuples.pop(block)) {
        delete block;
    }
}

void BaseAggregateSharedState::HashTableQueue::appendTuple(std::span<uint8_t> tuple) {
    DASSERT(tuple.size() == tableSchema.getNumBytesPerTuple());
    while (true) {
        auto* block = headBlock.load();
        if (block == nullptr) {
            std::lock_guard lock{firstBlockMtx};
            if (headBlock.load() == nullptr) {
                headBlock.store(new TupleBlock(memoryManager, tableSchema.copy()));
            }
            continue;
        }
        auto posToWrite = block->numTuplesReserved++;
        if (posToWrite < block->table.getNumTuplesPerBlock()) {
            memcpy(block->table.getTuple(posToWrite), tuple.data(), tuple.size());
            block->numTuplesWritten++;
            return;
        }
        // No more space in the block, allocate and replace it
        auto* newBlock = new TupleBlock(memoryManager, tableSchema.copy());
        if (headBlock.compare_exchange_strong(block, newBlock)) {
            // TODO(bmwinger): if the queuedTuples has at least a certain size (benchmark to see
            // if there's a benefit to waiting for multiple blocks) then cycle through the queue
            // and flush any blocks which have been fully written
            queuedTuples.push(block);
        } else {
            // If the block was replaced by another thread, discard the block we created and try
            // again with the block allocated by the other thread
            delete newBlock;
        }
    }
}

void BaseAggregateSharedState::HashTableQueue::appendTuples(std::span<const uint8_t* const> tuples,
    uint32_t numBytesPerTuple) {
    DASSERT(numBytesPerTuple == tableSchema.getNumBytesPerTuple());
    size_t offset = 0;
    const size_t totalTuples = tuples.size();
    while (offset < totalTuples) {
        const size_t remaining = totalTuples - offset;
        auto* block = headBlock.load();
        if (block == nullptr) {
            std::lock_guard lock{firstBlockMtx};
            if (headBlock.load() == nullptr) {
                headBlock.store(new TupleBlock(memoryManager, tableSchema.copy()));
            }
            continue;
        }
        const uint64_t capacity = block->table.getNumTuplesPerBlock();
        // Fast path: if we have at least a full block of tuples, fill a dedicated TupleBlock
        // with zero contention and push it directly to queuedTuples.
        if (remaining >= capacity) {
            auto* fullBlock = new TupleBlock(memoryManager, tableSchema.copy());
            for (uint64_t i = 0; i < capacity; ++i) {
                memcpy(fullBlock->table.getTuple(i), tuples[offset + i], numBytesPerTuple);
            }
            fullBlock->numTuplesReserved.store(capacity, std::memory_order_relaxed);
            fullBlock->numTuplesWritten.store(capacity, std::memory_order_release);
            queuedTuples.push(fullBlock);
            offset += capacity;
            continue;
        }
        const uint64_t startPos = block->numTuplesReserved.fetch_add(remaining);
        if (startPos < capacity) {
            const uint64_t toWrite = std::min<uint64_t>(remaining, capacity - startPos);
            for (uint64_t i = 0; i < toWrite; ++i) {
                memcpy(block->table.getTuple(startPos + i), tuples[offset + i], numBytesPerTuple);
            }
            block->numTuplesWritten.fetch_add(toWrite);
            offset += toWrite;
            continue;
        }
        // No more space in the block, allocate and replace it.
        auto* newBlock = new TupleBlock(memoryManager, tableSchema.copy());
        if (headBlock.compare_exchange_strong(block, newBlock)) {
            queuedTuples.push(block);
        } else {
            delete newBlock;
        }
    }
}

void BaseAggregateSharedState::HashTableQueue::mergeInto(AggregateHashTable& hashTable) {
    TupleBlock* partitionToMerge = nullptr;
    auto headBlock = this->headBlock.load();
    while (queuedTuples.pop(partitionToMerge)) {
        DASSERT(
            partitionToMerge->numTuplesWritten == partitionToMerge->table.getNumTuplesPerBlock());
        hashTable.merge(std::move(partitionToMerge->table));
        delete partitionToMerge;
    }
    if (headBlock != nullptr && headBlock->numTuplesWritten > 0) {
        headBlock->table.resize(headBlock->numTuplesWritten);
        hashTable.merge(std::move(headBlock->table));
    }
    delete headBlock;
    this->headBlock = nullptr;
}

} // namespace processor
} // namespace lbug
