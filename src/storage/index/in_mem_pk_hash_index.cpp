#include "storage/index/in_mem_pk_hash_index.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <mutex>
#include <string_view>

#include <bit>
#ifndef __SINGLE_THREADED__
#include <thread>
#endif
#include <vector>

#include "common/assert.h"
#include "common/constants.h"
#include "common/data_chunk/data_chunk.h"
#include "common/type_utils.h"
#include "common/types/string_t.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/hash_index_utils.h"
#include "storage/storage_utils.h"
#include "storage/table/node_group.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

namespace {

static constexpr uint64_t PARTITION_SHIFT = 64 - InMemPKHashIndex::LOG2_PARTITIONS;
static constexpr row_idx_t BUILD_MORSEL_SIZE = 16384;

struct BuildMorsel {
    node_group_idx_t nodeGroupIdx;
    row_idx_t startRow;
    row_idx_t endRow; // INVALID_ROW_IDX means scan to end of node group.
};

struct BuildContext {
    const NodeTable& nodeTable;
    MemoryManager& mm;
    Transaction readTrx;
    std::vector<std::shared_ptr<NodeGroup>> pinnedGroups;
    std::vector<BuildMorsel> morsels;
    std::atomic<uint64_t> nextMorsel{0};
    std::atomic<uint64_t> nextWorkerIdx{0};
    std::atomic<uint64_t> nextPartition{0};

    BuildContext(const NodeTable& nodeTable, MemoryManager& mm, transaction_t snapshotTS)
        : nodeTable{nodeTable}, mm{mm},
          readTrx{TransactionType::READ_ONLY, Transaction::DUMMY_TRANSACTION_ID, snapshotTS} {}
};

template<typename Fn>
void runParallel(uint64_t numWorkers, main::ClientContext* /*clientContext*/, Fn&& fn) {
#ifdef __SINGLE_THREADED__
    (void)numWorkers;
    fn();
#else
    if (numWorkers <= 1) {
        fn();
        return;
    }
    std::mutex errMtx;
    std::exception_ptr firstErr;
    auto runGuarded = [&]() {
        try {
            fn();
        } catch (...) {
            std::lock_guard lck{errMtx};
            if (!firstErr) {
                firstErr = std::current_exception();
            }
        }
    };
    std::vector<std::thread> workers;
    workers.reserve(numWorkers - 1);
    for (uint64_t i = 1; i < numWorkers; ++i) {
        workers.emplace_back(runGuarded);
    }
    runGuarded();
    for (auto& t : workers) {
        t.join();
    }
    if (firstErr) {
        std::rethrow_exception(firstErr);
    }
#endif
}

// Fixed-width primitive key hash table (int8/16/32/64/128, uint8/16/32/64/128, float, double).
template<typename T>
class PrimitiveInMemPKHashImpl final : public InMemPKHashIndex::Impl {
public:
    struct Entry {
        T key{};
        offset_t offset = INVALID_OFFSET;
    };

    struct BuildEntry {
        T key;
        offset_t offset;
        hash_t hash;
    };

    struct Partition {
        std::vector<Entry> entries;
        uint64_t mask = 0;
    };

    explicit PrimitiveInMemPKHashImpl(BuildContext& ctx, uint64_t numWorkers,
        main::ClientContext* clientContext) {
        const auto pkColID = ctx.nodeTable.getPKColumnID();
        const auto& pkType = ctx.nodeTable.getColumn(pkColID).getDataType();
        using WorkerPartitions =
            std::array<std::vector<BuildEntry>, InMemPKHashIndex::NUM_PARTITIONS>;
        std::vector<WorkerPartitions> workerBuffers(numWorkers);

        // Phase 1: Parallel vectorized scan + hash + radix partition.
        runParallel(numWorkers, clientContext, [&]() {
            const auto workerIdx = ctx.nextWorkerIdx.fetch_add(1, std::memory_order_relaxed);
            if (workerIdx >= numWorkers) {
                return;
            }
            auto& localParts = workerBuffers[workerIdx];
            std::vector<LogicalType> dataTypes;
            dataTypes.push_back(pkType.copy());
            auto dataChunk = Table::constructDataChunk(&ctx.mm, std::move(dataTypes));
            std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
            auto scanState = std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors),
                dataChunk.state);
            scanState->source = TableScanSource::COMMITTED;
            scanState->setToTable(&ctx.readTrx, const_cast<NodeTable*>(&ctx.nodeTable), {pkColID},
                {});

            hash_t hashes[DEFAULT_VECTOR_CAPACITY];
            while (true) {
                const auto morselIdx = ctx.nextMorsel.fetch_add(1, std::memory_order_relaxed);
                if (morselIdx >= ctx.morsels.size()) {
                    break;
                }
                const auto& morsel = ctx.morsels[morselIdx];
                auto* nodeGroup = ctx.pinnedGroups[morsel.nodeGroupIdx].get();
                scanState->nodeGroup = nodeGroup;
                scanState->nodeGroupIdx = morsel.nodeGroupIdx;
                scanState->scanStartRowInGroup = morsel.startRow;
                scanState->scanEndRowInGroup = morsel.endRow;
                nodeGroup->initializeScanState(&ctx.readTrx, *scanState);
                const auto ngStartOffset =
                    StorageUtils::getStartOffsetOfNodeGroup(morsel.nodeGroupIdx);

                while (true) {
                    const auto scanResult = nodeGroup->scan(&ctx.readTrx, *scanState);
                    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                        break;
                    }
                    auto* pkVec = scanState->outputVectors[0];
                    const auto& selVec = pkVec->state->getSelVector();
                    const auto selSize = selVec.getSelSize();
                    if (selSize == 0) {
                        continue;
                    }
                    const auto* keys = reinterpret_cast<const T*>(pkVec->getData());
                    const auto baseOffset = ngStartOffset + scanResult.startRow;
                    if (selVec.isUnfiltered() && pkVec->hasNoNullsGuarantee()) {
                        for (idx_t i = 0; i < selSize; ++i) {
                            hashes[i] = HashIndexUtils::hash(keys[i]);
                        }
                        for (idx_t i = 0; i < selSize; ++i) {
                            const auto partIdx = hashes[i] >> PARTITION_SHIFT;
                            localParts[partIdx].push_back({keys[i], baseOffset + i, hashes[i]});
                        }
                    } else {
                        for (idx_t i = 0; i < selSize; ++i) {
                            const auto pos = selVec[i];
                            if (pkVec->isNull(pos)) {
                                continue;
                            }
                            const auto key = keys[pos];
                            const auto h = HashIndexUtils::hash(key);
                            localParts[h >> PARTITION_SHIFT].push_back({key, baseOffset + pos, h});
                        }
                    }
                }
            }
        });

        // Phase 2: Parallel partition scatter into flat open-addressing tables.
        std::atomic<uint64_t> totalEntries{0};
        const auto phase2Workers = std::min<uint64_t>(numWorkers, InMemPKHashIndex::NUM_PARTITIONS);
        runParallel(phase2Workers, clientContext, [&]() {
            uint64_t localCount = 0;
            while (true) {
                const auto p = ctx.nextPartition.fetch_add(1, std::memory_order_relaxed);
                if (p >= InMemPKHashIndex::NUM_PARTITIONS) {
                    break;
                }
                size_t count = 0;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    count += workerBuffers[w][p].size();
                }
                if (count == 0) {
                    continue;
                }
                localCount += count;
                const auto capacity = std::bit_ceil(std::max<size_t>(count * 2, 8));
                auto& part = partitions[p];
                part.entries.resize(capacity);
                part.mask = capacity - 1;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    auto& buf = workerBuffers[w][p];
                    for (const auto& e : buf) {
                        auto idx = e.hash & part.mask;
                        while (part.entries[idx].offset != INVALID_OFFSET) {
                            idx = (idx + 1) & part.mask;
                        }
                        part.entries[idx].key = e.key;
                        part.entries[idx].offset = e.offset;
                    }
                    std::vector<BuildEntry>().swap(buf);
                }
            }
            totalEntries.fetch_add(localCount, std::memory_order_relaxed);
        });
        numEntries = totalEntries.load(std::memory_order_relaxed);
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        const auto key = keyVector->getValue<T>(vectorPos);
        const auto h = HashIndexUtils::hash(key);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries.empty()) {
            return false;
        }
        auto idx = h & part.mask;
        while (true) {
            const auto& e = part.entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (HashIndexUtils::keysEqual(key, e.key) && isVisible(e.offset)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & part.mask;
        }
    }

    bool lookupNoVisibility(const ValueVector* keyVector, uint64_t vectorPos,
        offset_t& result) const override {
        const auto key = keyVector->getValue<T>(vectorPos);
        const auto h = HashIndexUtils::hash(key);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries.empty()) {
            return false;
        }
        auto idx = h & part.mask;
        while (true) {
            const auto& e = part.entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (HashIndexUtils::keysEqual(key, e.key)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & part.mask;
        }
    }

    uint64_t getNumEntries() const override { return numEntries; }

private:
    std::array<Partition, InMemPKHashIndex::NUM_PARTITIONS> partitions;
    uint64_t numEntries = 0;
};

// String key hash table backed by per-partition contiguous byte arenas (zero per-string mallocs).
class StringInMemPKHashImpl final : public InMemPKHashIndex::Impl {
public:
    struct Entry {
        uint32_t hash32 = 0;
        uint32_t len = 0;
        uint64_t dataOffset = 0;
        offset_t offset = INVALID_OFFSET;
    };

    struct BuildEntry {
        uint64_t hash;
        uint64_t dataOffset;
        uint32_t len;
        offset_t offset;
    };

    struct WorkerPartBuffer {
        std::vector<BuildEntry> entries;
        std::vector<char> stringData;
    };

    struct Partition {
        std::vector<Entry> entries;
        std::vector<char> stringData;
        uint64_t mask = 0;
    };

    explicit StringInMemPKHashImpl(BuildContext& ctx, uint64_t numWorkers,
        main::ClientContext* clientContext) {
        const auto pkColID = ctx.nodeTable.getPKColumnID();
        const auto& pkType = ctx.nodeTable.getColumn(pkColID).getDataType();
        using WorkerPartitions = std::array<WorkerPartBuffer, InMemPKHashIndex::NUM_PARTITIONS>;
        std::vector<WorkerPartitions> workerBuffers(numWorkers);

        // Phase 1: Parallel vectorized scan + hash + radix partition.
        runParallel(numWorkers, clientContext, [&]() {
            const auto workerIdx = ctx.nextWorkerIdx.fetch_add(1, std::memory_order_relaxed);
            if (workerIdx >= numWorkers) {
                return;
            }
            auto& localParts = workerBuffers[workerIdx];
            std::vector<LogicalType> dataTypes;
            dataTypes.push_back(pkType.copy());
            auto dataChunk = Table::constructDataChunk(&ctx.mm, std::move(dataTypes));
            std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
            auto scanState = std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors),
                dataChunk.state);
            scanState->source = TableScanSource::COMMITTED;
            scanState->setToTable(&ctx.readTrx, const_cast<NodeTable*>(&ctx.nodeTable), {pkColID},
                {});

            while (true) {
                const auto morselIdx = ctx.nextMorsel.fetch_add(1, std::memory_order_relaxed);
                if (morselIdx >= ctx.morsels.size()) {
                    break;
                }
                const auto& morsel = ctx.morsels[morselIdx];
                auto* nodeGroup = ctx.pinnedGroups[morsel.nodeGroupIdx].get();
                scanState->nodeGroup = nodeGroup;
                scanState->nodeGroupIdx = morsel.nodeGroupIdx;
                scanState->scanStartRowInGroup = morsel.startRow;
                scanState->scanEndRowInGroup = morsel.endRow;
                nodeGroup->initializeScanState(&ctx.readTrx, *scanState);
                const auto ngStartOffset =
                    StorageUtils::getStartOffsetOfNodeGroup(morsel.nodeGroupIdx);

                while (true) {
                    const auto scanResult = nodeGroup->scan(&ctx.readTrx, *scanState);
                    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                        break;
                    }
                    auto* pkVec = scanState->outputVectors[0];
                    const auto& selVec = pkVec->state->getSelVector();
                    const auto selSize = selVec.getSelSize();
                    if (selSize == 0) {
                        continue;
                    }
                    const auto* keys = reinterpret_cast<const string_t*>(pkVec->getData());
                    const auto baseOffset = ngStartOffset + scanResult.startRow;
                    for (idx_t i = 0; i < selSize; ++i) {
                        const auto pos = selVec[i];
                        if (pkVec->isNull(pos)) {
                            continue;
                        }
                        const auto sv = keys[pos].getAsStringView();
                        const auto h = HashIndexUtils::hash(sv);
                        auto& buf = localParts[h >> PARTITION_SHIFT];
                        const auto dataOffset = buf.stringData.size();
                        if (!sv.empty()) {
                            buf.stringData.insert(buf.stringData.end(), sv.data(),
                                sv.data() + sv.size());
                        }
                        buf.entries.push_back(
                            {h, dataOffset, static_cast<uint32_t>(sv.size()), baseOffset + pos});
                    }
                }
            }
        });

        // Phase 2: Parallel partition scatter into flat open-addressing tables.
        std::atomic<uint64_t> totalEntries{0};
        const auto phase2Workers = std::min<uint64_t>(numWorkers, InMemPKHashIndex::NUM_PARTITIONS);
        runParallel(phase2Workers, clientContext, [&]() {
            uint64_t localCount = 0;
            while (true) {
                const auto p = ctx.nextPartition.fetch_add(1, std::memory_order_relaxed);
                if (p >= InMemPKHashIndex::NUM_PARTITIONS) {
                    break;
                }
                size_t count = 0;
                size_t totalBytes = 0;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    count += workerBuffers[w][p].entries.size();
                    totalBytes += workerBuffers[w][p].stringData.size();
                }
                if (count == 0) {
                    continue;
                }
                localCount += count;
                const auto capacity = std::bit_ceil(std::max<size_t>(count * 2, 8));
                auto& part = partitions[p];
                part.entries.resize(capacity);
                part.stringData.reserve(totalBytes);
                part.mask = capacity - 1;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    auto& buf = workerBuffers[w][p];
                    const auto baseDataOffset = part.stringData.size();
                    if (!buf.stringData.empty()) {
                        part.stringData.insert(part.stringData.end(), buf.stringData.begin(),
                            buf.stringData.end());
                    }
                    std::vector<char>().swap(buf.stringData);
                    for (const auto& e : buf.entries) {
                        auto idx = e.hash & part.mask;
                        while (part.entries[idx].offset != INVALID_OFFSET) {
                            idx = (idx + 1) & part.mask;
                        }
                        part.entries[idx] = {static_cast<uint32_t>(e.hash), e.len,
                            baseDataOffset + e.dataOffset, e.offset};
                    }
                    std::vector<BuildEntry>().swap(buf.entries);
                }
            }
            totalEntries.fetch_add(localCount, std::memory_order_relaxed);
        });
        numEntries = totalEntries.load(std::memory_order_relaxed);
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        const auto keyView = keyVector->getValue<string_t>(vectorPos).getAsStringView();
        const auto h = HashIndexUtils::hash(keyView);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries.empty()) {
            return false;
        }
        const auto h32 = static_cast<uint32_t>(h);
        const auto keyLen = static_cast<uint32_t>(keyView.size());
        auto idx = h & part.mask;
        while (true) {
            const auto& e = part.entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (e.hash32 == h32 && e.len == keyLen &&
                (keyLen == 0 || std::memcmp(part.stringData.data() + e.dataOffset, keyView.data(),
                                    keyLen) == 0) &&
                isVisible(e.offset)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & part.mask;
        }
    }

    bool lookupNoVisibility(const ValueVector* keyVector, uint64_t vectorPos,
        offset_t& result) const override {
        const auto keyView = keyVector->getValue<string_t>(vectorPos).getAsStringView();
        const auto h = HashIndexUtils::hash(keyView);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries.empty()) {
            return false;
        }
        const auto h32 = static_cast<uint32_t>(h);
        const auto keyLen = static_cast<uint32_t>(keyView.size());
        auto idx = h & part.mask;
        while (true) {
            const auto& e = part.entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (e.hash32 == h32 && e.len == keyLen &&
                (keyLen == 0 || std::memcmp(part.stringData.data() + e.dataOffset, keyView.data(),
                                    keyLen) == 0)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & part.mask;
        }
    }

    uint64_t getNumEntries() const override { return numEntries; }

private:
    std::array<Partition, InMemPKHashIndex::NUM_PARTITIONS> partitions;
    uint64_t numEntries = 0;
};

} // namespace

std::shared_ptr<InMemPKHashIndex> InMemPKHashIndex::build(const NodeTable& nodeTable,
    MemoryManager* mm, const Transaction* transaction, main::ClientContext* clientContext,
    uint64_t mutationVersion, transaction_t snapshotTS) {
    auto* effectiveMM =
        mm != nullptr ? mm :
                        (clientContext != nullptr ? MemoryManager::Get(*clientContext) : nullptr);
    DASSERT(effectiveMM != nullptr);
    const auto effectiveSnapshotTS = snapshotTS != INVALID_TRANSACTION ? snapshotTS :
                                     transaction != nullptr            ? transaction->getStartTS() :
                                                                         INVALID_TRANSACTION;
    BuildContext ctx{nodeTable, *effectiveMM, effectiveSnapshotTS};

    const auto numNodeGroups = nodeTable.getNumNodeGroups();
    ctx.pinnedGroups.reserve(numNodeGroups);
    for (node_group_idx_t ng = 0; ng < numNodeGroups; ++ng) {
        auto group = nodeTable.getNodeGroupShared(ng);
        if (group == nullptr) {
            break;
        }
        const auto ngRows = group->getNumRows();
        const auto hasChunks = group->getNumChunkedGroups() > 0;
        ctx.pinnedGroups.push_back(std::move(group));
        if (!hasChunks || ngRows == 0) {
            continue;
        }
        for (row_idx_t start = 0; start < ngRows; start += BUILD_MORSEL_SIZE) {
            const auto end =
                (start + BUILD_MORSEL_SIZE >= ngRows) ? INVALID_ROW_IDX : start + BUILD_MORSEL_SIZE;
            ctx.morsels.push_back({ng, start, end});
        }
    }

    uint64_t maxThreads = 1;
    if (clientContext != nullptr) {
        maxThreads = std::max<uint64_t>(1, clientContext->getMaxNumThreadForExec());
    }
    const auto numWorkers =
        ctx.morsels.size() <= 1 ? 1 : std::min<uint64_t>(maxThreads, ctx.morsels.size());

    const auto pkPhysType =
        nodeTable.getColumn(nodeTable.getPKColumnID()).getDataType().getPhysicalType();
    std::unique_ptr<Impl> impl;
    TypeUtils::visit(
        pkPhysType,
        [&](string_t) {
            impl = std::make_unique<StringInMemPKHashImpl>(ctx, numWorkers, clientContext);
        },
        [&]<HashablePrimitive T>(T) {
            impl = std::make_unique<PrimitiveInMemPKHashImpl<T>>(ctx, numWorkers, clientContext);
        },
        [&](auto) { UNREACHABLE_CODE; });
    return std::make_shared<InMemPKHashIndex>(std::move(impl), mutationVersion,
        effectiveSnapshotTS);
}

} // namespace storage
} // namespace lbug
