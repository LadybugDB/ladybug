#pragma once

#include <sys/types.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "aggregate_hash_table.h"
#include "common/cast.h"
#include "common/copy_constructors.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/in_mem_overflow_buffer.h"
#include "common/mpsc_queue.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "processor/operator/aggregate/aggregate_input.h"
#include "processor/operator/aggregate/base_aggregate.h"
#include "processor/operator/physical_operator.h"
#include "processor/result/factorized_table.h"
#include "processor/result/factorized_table_schema.h"

namespace lbug {
namespace processor {

struct HashAggregateInfo {
    std::vector<DataPos> flatKeysPos;
    std::vector<DataPos> unFlatKeysPos;
    std::vector<DataPos> dependentKeysPos;
    FactorizedTableSchema tableSchema;

    HashAggregateInfo(std::vector<DataPos> flatKeysPos, std::vector<DataPos> unFlatKeysPos,
        std::vector<DataPos> dependentKeysPos, FactorizedTableSchema tableSchema);
    EXPLICIT_COPY_DEFAULT_MOVE(HashAggregateInfo);

private:
    HashAggregateInfo(const HashAggregateInfo& other);
};

// NOLINTNEXTLINE(cppcoreguidelines-virtual-class-destructor): This is a final class.
class HashAggregateSharedState final : public BaseAggregateSharedState,
                                       public AggregatePartitioningData {

public:
    explicit HashAggregateSharedState(main::ClientContext* context, HashAggregateInfo hashAggInfo,
        const std::vector<function::AggregateFunction>& aggregateFunctions,
        std::span<AggregateInfo> aggregateInfos, std::vector<common::LogicalType> keyTypes,
        std::vector<common::LogicalType> payloadTypes);

    void appendTuples(const FactorizedTable& factorizedTable, ft_col_offset_t hashOffset) override {
        const auto numTuples = factorizedTable.getNumTuples();
        if (numTuples == 0) {
            return;
        }
        const auto numBytesPerTuple = factorizedTable.getTableSchema()->getNumBytesPerTuple();
        const auto numPartitions = globalPartitions.size();
        if (numPartitions == 1 || shiftForPartitioning >= 64) {
            if (numTuples <= 32) {
                for (ft_tuple_idx_t tupleIdx = 0; tupleIdx < numTuples; tupleIdx++) {
                    auto* tuple = factorizedTable.getTuple(tupleIdx);
                    globalPartitions[0].queue->appendTuple(std::span(tuple, numBytesPerTuple));
                }
                return;
            }
            std::vector<const uint8_t*> tuples;
            tuples.reserve(numTuples);
            for (ft_tuple_idx_t tupleIdx = 0; tupleIdx < numTuples; tupleIdx++) {
                tuples.push_back(factorizedTable.getTuple(tupleIdx));
            }
            globalPartitions[0].queue->appendTuples(tuples, numBytesPerTuple);
            return;
        }
        const bool isPow2 = (numPartitions & (numPartitions - 1)) == 0;
        const size_t mask = numPartitions - 1;
        // Avoid heap allocations for tiny flushes (e.g. low-cardinality queries on many cores).
        if (numTuples <= numPartitions * 2) {
            for (ft_tuple_idx_t tupleIdx = 0; tupleIdx < numTuples; tupleIdx++) {
                auto* tuple = factorizedTable.getTuple(tupleIdx);
                common::hash_t hash;
                memcpy(&hash, tuple + hashOffset, sizeof(common::hash_t));
                const auto shifted = hash >> shiftForPartitioning;
                const auto partitionIdx = isPow2 ? (shifted & mask) : (shifted % numPartitions);
                globalPartitions[partitionIdx].queue->appendTuple(
                    std::span(tuple, numBytesPerTuple));
            }
            return;
        }
        // Counting-sort scatter into a single contiguous buffer (O(1) allocations regardless of
        // numPartitions) so each partition queue is flushed in one batch.
        DASSERT(numTuples <= std::numeric_limits<uint32_t>::max());
        std::vector<uint32_t> counts(numPartitions, 0);
        std::vector<uint32_t> partIdx(numTuples);
        for (ft_tuple_idx_t tupleIdx = 0; tupleIdx < numTuples; tupleIdx++) {
            const auto* tuple = factorizedTable.getTuple(tupleIdx);
            common::hash_t hash;
            memcpy(&hash, tuple + hashOffset, sizeof(common::hash_t));
            const auto shifted = hash >> shiftForPartitioning;
            const auto p =
                static_cast<uint32_t>(isPow2 ? (shifted & mask) : (shifted % numPartitions));
            partIdx[tupleIdx] = p;
            counts[p]++;
        }
        std::vector<uint32_t> offsets(numPartitions);
        uint32_t running = 0;
        for (size_t p = 0; p < numPartitions; ++p) {
            offsets[p] = running;
            running += counts[p];
        }
        std::vector<uint32_t> writePos = offsets;
        std::vector<const uint8_t*> scattered(numTuples);
        for (ft_tuple_idx_t tupleIdx = 0; tupleIdx < numTuples; tupleIdx++) {
            scattered[writePos[partIdx[tupleIdx]]++] = factorizedTable.getTuple(tupleIdx);
        }
        for (size_t p = 0; p < numPartitions; ++p) {
            if (counts[p] > 0) {
                globalPartitions[p].queue->appendTuples(
                    std::span<const uint8_t* const>(scattered.data() + offsets[p], counts[p]),
                    numBytesPerTuple);
            }
        }
    }

    void appendDistinctTuple(size_t distinctFuncIndex, std::span<uint8_t> tuple,
        common::hash_t hash) override {
        const auto partitionIdx = shiftForPartitioning >= 64 ?
                                      0 :
                                      (hash >> shiftForPartitioning) % globalPartitions.size();
        auto& partition = globalPartitions[partitionIdx];
        partition.distinctTableQueues[distinctFuncIndex]->appendTuple(tuple);
    }

    void appendOverflow(common::InMemOverflowBuffer&& overflowBuffer) override {
        overflow.push(std::make_unique<common::InMemOverflowBuffer>(std::move(overflowBuffer)));
    }

    void finalizePartitions();

    std::pair<uint64_t, uint64_t> getNextRangeToRead() override;

    // Re-arm this shared state for another execution of the same cached physical plan: the
    // object is aliased across clones of that plan (copy() passes the shared_ptr through),
    // so per-execution state (scan cursor, accumulated partitions) must be reset before each
    // execution. Mirrors what a freshly mapped plan would start with.
    void resetForReuse();

    void scan(std::span<uint8_t*> entries, std::vector<common::ValueVector*>& keyVectors,
        common::offset_t startOffset, common::offset_t numRowsToScan,
        std::vector<uint32_t>& columnIndices);

    uint64_t getNumTuples() const;

    uint64_t getCurrentOffset() const { return currentOffset; }

    void setLimitNumber(uint64_t num) { limitNumber = num; }
    uint64_t getLimitNumber() const { return limitNumber; }

    const FactorizedTableSchema* getTableSchema() const {
        return globalPartitions[0].hashTable->getTableSchema();
    }

    const HashAggregateInfo& getAggregateInfo() const { return aggInfo; }

    void assertFinalized() const;

protected:
    std::tuple<const FactorizedTable*, common::offset_t> getPartitionForOffset(
        common::offset_t offset) const;

    struct Partition {
        // Always set for the first partition; for the others only once finalizing merges tuples.
        std::unique_ptr<AggregateHashTable> hashTable;
        std::mutex mtx;
        std::unique_ptr<HashTableQueue> queue;
        // The tables storing the distinct values for distinct aggregate functions all get merged in
        // the same way as the main table
        std::vector<std::unique_ptr<HashTableQueue>> distinctTableQueues;
        std::atomic<bool> finalized = false;
    };

public:
    HashAggregateInfo aggInfo;
    uint64_t limitNumber;
    std::vector<Partition> globalPartitions;
};

struct HashAggregateLocalState {
    std::vector<common::ValueVector*> keyVectors;
    std::vector<common::ValueVector*> dependentKeyVectors;
    common::DataChunkState* leadingState = nullptr;
    // Created by the first append(): every thread that joins the pipeline runs init(), and a
    // thread that gets no input should not allocate a table.
    std::unique_ptr<PartitioningAggregateHashTable> aggregateHashTable;

    void init(HashAggregateSharedState* sharedState, ResultSet& resultSet,
        main::ClientContext* context, std::vector<function::AggregateFunction>& aggregateFunctions,
        std::vector<common::LogicalType> types);
    uint64_t append(const std::vector<AggregateInput>& aggregateInputs, uint64_t multiplicity);

private:
    void createHashTable();

    HashAggregateSharedState* sharedState = nullptr;
    storage::MemoryManager* memoryManager = nullptr;
    const std::vector<function::AggregateFunction>* aggregateFunctions = nullptr;
    std::vector<common::LogicalType> distinctKeyTypes;
};

struct HashAggregatePrintInfo final : OPPrintInfo {
    binder::expression_vector keys;
    binder::expression_vector aggregates;
    uint64_t limitNum;

    HashAggregatePrintInfo(binder::expression_vector keys, binder::expression_vector aggregates)
        : keys{std::move(keys)}, aggregates{std::move(aggregates)}, limitNum{UINT64_MAX} {}

    std::string toString() const override;

    std::unique_ptr<OPPrintInfo> copy() const override {
        return std::unique_ptr<HashAggregatePrintInfo>(new HashAggregatePrintInfo(*this));
    }

private:
    HashAggregatePrintInfo(const HashAggregatePrintInfo& other)
        : OPPrintInfo{other}, keys{other.keys}, aggregates{other.aggregates},
          limitNum{other.limitNum} {}
};

class HashAggregate final : public BaseAggregate {
public:
    HashAggregate(std::shared_ptr<BaseAggregateSharedState> sharedState,
        std::vector<function::AggregateFunction> aggregateFunctions,
        std::vector<AggregateInfo> aggInfos, std::unique_ptr<PhysicalOperator> child, uint32_t id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : BaseAggregate{std::move(sharedState), std::move(aggregateFunctions), std::move(aggInfos),
              std::move(child), id, std::move(printInfo)} {}

    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) override;

    void executeInternal(ExecutionContext* context) override;

    std::unique_ptr<PhysicalOperator> copy() override {
        return make_unique<HashAggregate>(sharedState, copyVector(aggregateFunctions),
            copyVector(aggInfos), children[0]->copy(), id, printInfo->copy());
    }

    const HashAggregateSharedState& getSharedStateReference() const {
        return common::dynamic_cast_checked<const HashAggregateSharedState&>(*sharedState);
    }
    std::shared_ptr<HashAggregateSharedState> getSharedState() const {
        return std::reinterpret_pointer_cast<HashAggregateSharedState>(sharedState);
    }

private:
    HashAggregateLocalState localState;
};

class HashAggregateFinalize final : public Sink {
    static constexpr PhysicalOperatorType type_ = PhysicalOperatorType::AGGREGATE_FINALIZE;

public:
    HashAggregateFinalize(std::shared_ptr<HashAggregateSharedState> sharedState, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : Sink{type_, id, std::move(printInfo)}, sharedState{std::move(sharedState)} {}

    HashAggregateFinalize(std::shared_ptr<HashAggregateSharedState> sharedState,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : Sink{type_, std::move(child), id, std::move(printInfo)},
          sharedState{std::move(sharedState)} {}

    bool isSource() const override { return true; }

    void executeInternal(ExecutionContext* /*context*/) override {
        DASSERT(sharedState->isReadyForFinalization());
        sharedState->finalizePartitions();
    }
    void finalizeInternal(ExecutionContext* /*context*/) override {
        sharedState->assertFinalized();
    }

    void prepareForReuse(storage::MemoryManager* memoryManager) override {
        sharedState->resetForReuse();
        PhysicalOperator::prepareForReuse(memoryManager);
    }

    // Note: The child must be preserved. PlanMapper attaches the aggregate pipeline below this
    // operator, and physical-plan caching relies on copy() producing a complete tree; dropping
    // the child here would silently remove whole pipelines from cloned plans.
    std::unique_ptr<PhysicalOperator> copy() override {
        return make_unique<HashAggregateFinalize>(sharedState, children[0]->copy(), id,
            printInfo->copy());
    }

private:
    std::shared_ptr<HashAggregateSharedState> sharedState;
};

} // namespace processor
} // namespace lbug
