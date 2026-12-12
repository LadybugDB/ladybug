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
#include "common/exception/buffer_manager.h"
#include "common/exception/interrupt.h"
#include "common/type_utils.h"
#include "common/types/string_t.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/hash_index_utils.h"
#include "storage/local_storage/local_node_table.h"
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

// Global budget for extra worker threads spawned by concurrent InMemPKHashIndex builds so
// multiple concurrent builds do not oversubscribe CPU cores.
static std::atomic<uint64_t> activeBuildExtraWorkers{0};

void checkInterrupted(main::ClientContext* clientContext) {
    if (clientContext == nullptr) {
        return;
    }
    if (clientContext->interrupted()) {
        throw InterruptException{};
    }
    if (clientContext->hasTimeout() && clientContext->getTimeoutRemainingInMS() == 0) {
        clientContext->interrupt();
        throw InterruptException{};
    }
}

struct BuildMorsel {
    node_group_idx_t nodeGroupIdx;
    row_idx_t startRow;
    row_idx_t endRow; // INVALID_ROW_IDX means scan to end of node group.
};

struct BuildContext {
    const NodeTable& nodeTable;
    MemoryManager& mm;
    main::ClientContext* clientContext;
    Transaction ownedReadTrx;
    const Transaction* scanTrx;
    std::vector<std::shared_ptr<NodeGroup>> pinnedGroups;
    std::vector<BuildMorsel> morsels;
    std::atomic<uint64_t> nextMorsel{0};
    std::atomic<uint64_t> nextWorkerIdx{0};
    std::atomic<uint64_t> nextPartition{0};

    BuildContext(const NodeTable& nodeTable, MemoryManager& mm, main::ClientContext* clientContext,
        const Transaction* callerTrx, transaction_t snapshotTS, bool useCallerTrx)
        : nodeTable{nodeTable}, mm{mm}, clientContext{clientContext},
          ownedReadTrx{TransactionType::READ_ONLY, Transaction::DUMMY_TRANSACTION_ID, snapshotTS},
          scanTrx{useCallerTrx && callerTrx != nullptr ? callerTrx : &ownedReadTrx} {}
};

template<typename Fn>
void runParallel(uint64_t numWorkers, uint64_t maxGlobalExtraWorkers, Fn&& fn) {
#ifdef __SINGLE_THREADED__
    (void)numWorkers;
    (void)maxGlobalExtraWorkers;
    fn();
#else
    uint64_t extraThreads = 0;
    if (numWorkers > 1 && maxGlobalExtraWorkers > 0) {
        const auto desired = numWorkers - 1;
        auto cur = activeBuildExtraWorkers.load(std::memory_order_relaxed);
        while (cur < maxGlobalExtraWorkers) {
            const auto grant = std::min(desired, maxGlobalExtraWorkers - cur);
            if (activeBuildExtraWorkers.compare_exchange_weak(cur, cur + grant,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                extraThreads = grant;
                break;
            }
        }
    }
    if (extraThreads == 0) {
        fn();
        return;
    }
    struct WorkerBudgetGuard {
        uint64_t count;
        ~WorkerBudgetGuard() {
            activeBuildExtraWorkers.fetch_sub(count, std::memory_order_release);
        }
    } guard{extraThreads};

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
    workers.reserve(extraThreads);
    for (uint64_t i = 0; i < extraThreads; ++i) {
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

// Growable, trivially-copyable buffer backed directly by MemoryManager (buffer pool).
// Uses reallocateBuffer() so power-of-two growth reserves only the delta instead of old + new.
template<typename T>
class MMAppendBuffer {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    explicit MMAppendBuffer(MemoryManager* mm = nullptr) : mm{mm} {}
    MMAppendBuffer(const MMAppendBuffer&) = delete;
    MMAppendBuffer& operator=(const MMAppendBuffer&) = delete;
    MMAppendBuffer(MMAppendBuffer&&) noexcept = default;
    MMAppendBuffer& operator=(MMAppendBuffer&&) noexcept = default;

    void push_back(const T& val) {
        if (count == cap) {
            grow(count + 1);
        }
        data()[count++] = val;
    }

    void appendBytes(const T* src, size_t n) {
        if (n == 0) {
            return;
        }
        if (count + n > cap) {
            grow(count + n);
        }
        std::memcpy(data() + count, src, n * sizeof(T));
        count += n;
    }

    void release() {
        buf.reset();
        count = 0;
        cap = 0;
    }

    size_t size() const { return count; }
    bool empty() const { return count == 0; }
    T* data() { return buf ? reinterpret_cast<T*>(buf->getData()) : nullptr; }
    const T* data() const { return buf ? reinterpret_cast<const T*>(buf->getData()) : nullptr; }
    const T* begin() const { return data(); }
    const T* end() const { return data() + count; }

private:
    void grow(size_t minCap) {
        const auto newCap = std::bit_ceil(std::max<size_t>(minCap, 16));
        const auto newBytes = newCap * sizeof(T);
        if (!buf) {
            buf = mm->allocateBuffer(false, newBytes);
        } else {
            mm->reallocateBuffer(buf, false, newBytes);
        }
        cap = newCap;
    }

    MemoryManager* mm = nullptr;
    std::unique_ptr<MemoryBuffer> buf;
    size_t count = 0;
    size_t cap = 0;
};

// Fixed-width primitive key hash table backed by MemoryManager (buffer pool).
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
        std::unique_ptr<MemoryBuffer> entriesBuf;
        Entry* entries = nullptr;
        uint64_t mask = 0;
        uint64_t capacity = 0;
    };

    explicit PrimitiveInMemPKHashImpl(BuildContext& ctx, uint64_t numWorkers,
        uint64_t maxGlobalExtraWorkers) {
        const auto pkColID = ctx.nodeTable.getPKColumnID();
        const auto& pkType = ctx.nodeTable.getColumn(pkColID).getDataType();

        std::vector<std::vector<MMAppendBuffer<BuildEntry>>> workerBuffers;
        workerBuffers.reserve(numWorkers);
        for (uint64_t w = 0; w < numWorkers; ++w) {
            std::vector<MMAppendBuffer<BuildEntry>> parts;
            parts.reserve(InMemPKHashIndex::NUM_PARTITIONS);
            for (uint64_t p = 0; p < InMemPKHashIndex::NUM_PARTITIONS; ++p) {
                parts.emplace_back(&ctx.mm);
            }
            workerBuffers.push_back(std::move(parts));
        }

        // Phase 1: Parallel vectorized scan + hash + radix partition.
        runParallel(numWorkers, maxGlobalExtraWorkers, [&]() {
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
            scanState->setToTable(ctx.scanTrx, const_cast<NodeTable*>(&ctx.nodeTable), {pkColID},
                {});

            hash_t hashes[DEFAULT_VECTOR_CAPACITY];
            while (true) {
                checkInterrupted(ctx.clientContext);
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
                nodeGroup->initializeScanState(ctx.scanTrx, *scanState);
                const auto ngStartOffset =
                    StorageUtils::getStartOffsetOfNodeGroup(morsel.nodeGroupIdx);

                while (true) {
                    checkInterrupted(ctx.clientContext);
                    const auto scanResult = nodeGroup->scan(ctx.scanTrx, *scanState);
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

        // Phase 2: Parallel partition scatter into buffer-pool-backed flat open-addressing tables.
        std::atomic<uint64_t> totalEntries{0};
        std::atomic<uint64_t> totalBytes{0};
        const auto phase2Workers = std::min<uint64_t>(numWorkers, InMemPKHashIndex::NUM_PARTITIONS);
        runParallel(phase2Workers, maxGlobalExtraWorkers, [&]() {
            uint64_t localCount = 0;
            uint64_t localBytes = 0;
            while (true) {
                checkInterrupted(ctx.clientContext);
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
                const auto allocBytes = capacity * sizeof(Entry);
                auto& part = partitions[p];
                part.entriesBuf = ctx.mm.allocateBuffer(false, allocBytes);
                part.entries = reinterpret_cast<Entry*>(part.entriesBuf->getData());
                part.capacity = capacity;
                part.mask = capacity - 1;
                for (size_t i = 0; i < capacity; ++i) {
                    part.entries[i].offset = INVALID_OFFSET;
                }
                localBytes += allocBytes;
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
                    buf.release();
                }
            }
            totalEntries.fetch_add(localCount, std::memory_order_relaxed);
            totalBytes.fetch_add(localBytes, std::memory_order_relaxed);
        });
        numEntries = totalEntries.load(std::memory_order_relaxed);
        memoryUsageBytes = totalBytes.load(std::memory_order_relaxed);
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        const auto key = keyVector->getValue<T>(vectorPos);
        const auto h = HashIndexUtils::hash(key);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries == nullptr) {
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
        if (part.entries == nullptr) {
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
    uint64_t getMemoryUsageBytes() const override { return memoryUsageBytes; }

private:
    std::array<Partition, InMemPKHashIndex::NUM_PARTITIONS> partitions;
    uint64_t numEntries = 0;
    uint64_t memoryUsageBytes = 0;
};

// Small flat open-addressing delta table for primitive keys (buffer-pool-backed).
template<typename T>
class PrimitiveDeltaImpl final : public InMemPKHashIndex::Impl {
public:
    struct Entry {
        T key{};
        offset_t offset = INVALID_OFFSET;
    };

    PrimitiveDeltaImpl(MemoryManager& mm, const std::vector<std::pair<T, offset_t>>& items)
        : numEntries{items.size()} {
        if (items.empty()) {
            return;
        }
        capacity = std::bit_ceil(std::max<size_t>(items.size() * 2, 8));
        memoryUsageBytes = capacity * sizeof(Entry);
        entriesBuf = mm.allocateBuffer(false, memoryUsageBytes);
        entries = reinterpret_cast<Entry*>(entriesBuf->getData());
        mask = capacity - 1;
        for (size_t i = 0; i < capacity; ++i) {
            entries[i].offset = INVALID_OFFSET;
        }
        for (const auto& [key, offset] : items) {
            auto idx = HashIndexUtils::hash(key) & mask;
            while (entries[idx].offset != INVALID_OFFSET) {
                idx = (idx + 1) & mask;
            }
            entries[idx].key = key;
            entries[idx].offset = offset;
        }
    }

    void collectEntries(std::vector<std::pair<T, offset_t>>& out) const {
        if (entries == nullptr) {
            return;
        }
        for (size_t i = 0; i < capacity; ++i) {
            if (entries[i].offset != INVALID_OFFSET) {
                out.emplace_back(entries[i].key, entries[i].offset);
            }
        }
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        if (entries == nullptr) {
            return false;
        }
        const auto key = keyVector->getValue<T>(vectorPos);
        auto idx = HashIndexUtils::hash(key) & mask;
        while (true) {
            const auto& e = entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (HashIndexUtils::keysEqual(key, e.key) && isVisible(e.offset)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & mask;
        }
    }

    bool lookupNoVisibility(const ValueVector* keyVector, uint64_t vectorPos,
        offset_t& result) const override {
        if (entries == nullptr) {
            return false;
        }
        const auto key = keyVector->getValue<T>(vectorPos);
        auto idx = HashIndexUtils::hash(key) & mask;
        while (true) {
            const auto& e = entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (HashIndexUtils::keysEqual(key, e.key)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & mask;
        }
    }

    uint64_t getNumEntries() const override { return numEntries; }
    uint64_t getMemoryUsageBytes() const override { return memoryUsageBytes; }

private:
    std::unique_ptr<MemoryBuffer> entriesBuf;
    Entry* entries = nullptr;
    uint64_t capacity = 0;
    uint64_t mask = 0;
    uint64_t numEntries = 0;
    uint64_t memoryUsageBytes = 0;
};

// String key hash table backed by per-partition MemoryManager buffers (zero per-string mallocs).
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
        MMAppendBuffer<BuildEntry> entries;
        MMAppendBuffer<char> stringData;
        explicit WorkerPartBuffer(MemoryManager* mm) : entries{mm}, stringData{mm} {}
    };

    struct Partition {
        std::unique_ptr<MemoryBuffer> entriesBuf;
        std::unique_ptr<MemoryBuffer> stringDataBuf;
        Entry* entries = nullptr;
        char* stringData = nullptr;
        uint64_t mask = 0;
        uint64_t capacity = 0;
    };

    explicit StringInMemPKHashImpl(BuildContext& ctx, uint64_t numWorkers,
        uint64_t maxGlobalExtraWorkers) {
        const auto pkColID = ctx.nodeTable.getPKColumnID();
        const auto& pkType = ctx.nodeTable.getColumn(pkColID).getDataType();

        std::vector<std::vector<WorkerPartBuffer>> workerBuffers;
        workerBuffers.reserve(numWorkers);
        for (uint64_t w = 0; w < numWorkers; ++w) {
            std::vector<WorkerPartBuffer> parts;
            parts.reserve(InMemPKHashIndex::NUM_PARTITIONS);
            for (uint64_t p = 0; p < InMemPKHashIndex::NUM_PARTITIONS; ++p) {
                parts.emplace_back(&ctx.mm);
            }
            workerBuffers.push_back(std::move(parts));
        }

        // Phase 1: Parallel vectorized scan + hash + radix partition.
        runParallel(numWorkers, maxGlobalExtraWorkers, [&]() {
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
            scanState->setToTable(ctx.scanTrx, const_cast<NodeTable*>(&ctx.nodeTable), {pkColID},
                {});

            while (true) {
                checkInterrupted(ctx.clientContext);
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
                nodeGroup->initializeScanState(ctx.scanTrx, *scanState);
                const auto ngStartOffset =
                    StorageUtils::getStartOffsetOfNodeGroup(morsel.nodeGroupIdx);

                while (true) {
                    checkInterrupted(ctx.clientContext);
                    const auto scanResult = nodeGroup->scan(ctx.scanTrx, *scanState);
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
                            buf.stringData.appendBytes(sv.data(), sv.size());
                        }
                        buf.entries.push_back(
                            {h, dataOffset, static_cast<uint32_t>(sv.size()), baseOffset + pos});
                    }
                }
            }
        });

        // Phase 2: Parallel partition scatter into buffer-pool-backed flat open-addressing tables.
        std::atomic<uint64_t> totalEntries{0};
        std::atomic<uint64_t> totalBytes{0};
        const auto phase2Workers = std::min<uint64_t>(numWorkers, InMemPKHashIndex::NUM_PARTITIONS);
        runParallel(phase2Workers, maxGlobalExtraWorkers, [&]() {
            uint64_t localCount = 0;
            uint64_t localBytes = 0;
            while (true) {
                checkInterrupted(ctx.clientContext);
                const auto p = ctx.nextPartition.fetch_add(1, std::memory_order_relaxed);
                if (p >= InMemPKHashIndex::NUM_PARTITIONS) {
                    break;
                }
                size_t count = 0;
                size_t totalStrBytes = 0;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    count += workerBuffers[w][p].entries.size();
                    totalStrBytes += workerBuffers[w][p].stringData.size();
                }
                if (count == 0) {
                    continue;
                }
                localCount += count;
                const auto capacity = std::bit_ceil(std::max<size_t>(count * 2, 8));
                const auto entryBytes = capacity * sizeof(Entry);
                auto& part = partitions[p];
                part.entriesBuf = ctx.mm.allocateBuffer(false, entryBytes);
                part.entries = reinterpret_cast<Entry*>(part.entriesBuf->getData());
                part.capacity = capacity;
                part.mask = capacity - 1;
                for (size_t i = 0; i < capacity; ++i) {
                    part.entries[i].offset = INVALID_OFFSET;
                }
                localBytes += entryBytes;
                if (totalStrBytes > 0) {
                    part.stringDataBuf = ctx.mm.allocateBuffer(false, totalStrBytes);
                    part.stringData = reinterpret_cast<char*>(part.stringDataBuf->getData());
                    localBytes += totalStrBytes;
                }
                uint64_t writeOffset = 0;
                for (uint64_t w = 0; w < numWorkers; ++w) {
                    auto& buf = workerBuffers[w][p];
                    const auto baseDataOffset = writeOffset;
                    if (!buf.stringData.empty()) {
                        std::memcpy(part.stringData + writeOffset, buf.stringData.data(),
                            buf.stringData.size());
                        writeOffset += buf.stringData.size();
                    }
                    buf.stringData.release();
                    for (const auto& e : buf.entries) {
                        auto idx = e.hash & part.mask;
                        while (part.entries[idx].offset != INVALID_OFFSET) {
                            idx = (idx + 1) & part.mask;
                        }
                        part.entries[idx] = {static_cast<uint32_t>(e.hash), e.len,
                            baseDataOffset + e.dataOffset, e.offset};
                    }
                    buf.entries.release();
                }
            }
            totalEntries.fetch_add(localCount, std::memory_order_relaxed);
            totalBytes.fetch_add(localBytes, std::memory_order_relaxed);
        });
        numEntries = totalEntries.load(std::memory_order_relaxed);
        memoryUsageBytes = totalBytes.load(std::memory_order_relaxed);
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        const auto keyView = keyVector->getValue<string_t>(vectorPos).getAsStringView();
        const auto h = HashIndexUtils::hash(keyView);
        const auto& part = partitions[h >> PARTITION_SHIFT];
        if (part.entries == nullptr) {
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
                (keyLen == 0 ||
                    std::memcmp(part.stringData + e.dataOffset, keyView.data(), keyLen) == 0) &&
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
        if (part.entries == nullptr) {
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
                (keyLen == 0 ||
                    std::memcmp(part.stringData + e.dataOffset, keyView.data(), keyLen) == 0)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & part.mask;
        }
    }

    uint64_t getNumEntries() const override { return numEntries; }
    uint64_t getMemoryUsageBytes() const override { return memoryUsageBytes; }

private:
    std::array<Partition, InMemPKHashIndex::NUM_PARTITIONS> partitions;
    uint64_t numEntries = 0;
    uint64_t memoryUsageBytes = 0;
};

// Small flat open-addressing delta table for string keys (buffer-pool-backed).
class StringDeltaImpl final : public InMemPKHashIndex::Impl {
public:
    struct Entry {
        uint32_t hash32 = 0;
        uint32_t len = 0;
        uint64_t dataOffset = 0;
        offset_t offset = INVALID_OFFSET;
    };

    StringDeltaImpl(MemoryManager& mm, const std::vector<std::pair<std::string, offset_t>>& items)
        : numEntries{items.size()} {
        if (items.empty()) {
            return;
        }
        capacity = std::bit_ceil(std::max<size_t>(items.size() * 2, 8));
        size_t totalStrBytes = 0;
        for (const auto& [s, _] : items) {
            totalStrBytes += s.size();
        }
        const auto entryBytes = capacity * sizeof(Entry);
        entriesBuf = mm.allocateBuffer(false, entryBytes);
        entries = reinterpret_cast<Entry*>(entriesBuf->getData());
        mask = capacity - 1;
        for (size_t i = 0; i < capacity; ++i) {
            entries[i].offset = INVALID_OFFSET;
        }
        memoryUsageBytes = entryBytes;
        if (totalStrBytes > 0) {
            stringDataBuf = mm.allocateBuffer(false, totalStrBytes);
            stringData = reinterpret_cast<char*>(stringDataBuf->getData());
            memoryUsageBytes += totalStrBytes;
        }
        uint64_t writeOffset = 0;
        for (const auto& [s, offset] : items) {
            const auto h = HashIndexUtils::hash(std::string_view{s});
            const auto dataOffset = writeOffset;
            if (!s.empty()) {
                std::memcpy(stringData + writeOffset, s.data(), s.size());
                writeOffset += s.size();
            }
            auto idx = h & mask;
            while (entries[idx].offset != INVALID_OFFSET) {
                idx = (idx + 1) & mask;
            }
            entries[idx] = {static_cast<uint32_t>(h), static_cast<uint32_t>(s.size()), dataOffset,
                offset};
        }
    }

    void collectEntries(std::vector<std::pair<std::string, offset_t>>& out) const {
        if (entries == nullptr) {
            return;
        }
        for (size_t i = 0; i < capacity; ++i) {
            const auto& e = entries[i];
            if (e.offset != INVALID_OFFSET) {
                out.emplace_back(e.len == 0 ? std::string{} :
                                              std::string(stringData + e.dataOffset, e.len),
                    e.offset);
            }
        }
    }

    bool lookup(const ValueVector* keyVector, uint64_t vectorPos, offset_t& result,
        const visible_func& isVisible) const override {
        if (entries == nullptr) {
            return false;
        }
        const auto keyView = keyVector->getValue<string_t>(vectorPos).getAsStringView();
        const auto h = HashIndexUtils::hash(keyView);
        const auto h32 = static_cast<uint32_t>(h);
        const auto keyLen = static_cast<uint32_t>(keyView.size());
        auto idx = h & mask;
        while (true) {
            const auto& e = entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (e.hash32 == h32 && e.len == keyLen &&
                (keyLen == 0 ||
                    std::memcmp(stringData + e.dataOffset, keyView.data(), keyLen) == 0) &&
                isVisible(e.offset)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & mask;
        }
    }

    bool lookupNoVisibility(const ValueVector* keyVector, uint64_t vectorPos,
        offset_t& result) const override {
        if (entries == nullptr) {
            return false;
        }
        const auto keyView = keyVector->getValue<string_t>(vectorPos).getAsStringView();
        const auto h = HashIndexUtils::hash(keyView);
        const auto h32 = static_cast<uint32_t>(h);
        const auto keyLen = static_cast<uint32_t>(keyView.size());
        auto idx = h & mask;
        while (true) {
            const auto& e = entries[idx];
            if (e.offset == INVALID_OFFSET) {
                return false;
            }
            if (e.hash32 == h32 && e.len == keyLen &&
                (keyLen == 0 ||
                    std::memcmp(stringData + e.dataOffset, keyView.data(), keyLen) == 0)) {
                result = e.offset;
                return true;
            }
            idx = (idx + 1) & mask;
        }
    }

    uint64_t getNumEntries() const override { return numEntries; }
    uint64_t getMemoryUsageBytes() const override { return memoryUsageBytes; }

private:
    std::unique_ptr<MemoryBuffer> entriesBuf;
    std::unique_ptr<MemoryBuffer> stringDataBuf;
    Entry* entries = nullptr;
    char* stringData = nullptr;
    uint64_t capacity = 0;
    uint64_t mask = 0;
    uint64_t numEntries = 0;
    uint64_t memoryUsageBytes = 0;
};

} // namespace

std::shared_ptr<InMemPKHashIndex> InMemPKHashIndex::build(const NodeTable& nodeTable,
    MemoryManager* mm, const Transaction* transaction, main::ClientContext* clientContext,
    uint64_t mutationVersion, transaction_t snapshotTS, bool useCallerTrx) {
    auto* effectiveMM = mm != nullptr            ? mm :
                        clientContext != nullptr ? MemoryManager::Get(*clientContext) :
                                                   nullptr;
    DASSERT(effectiveMM != nullptr);
    const auto effectiveSnapshotTS = snapshotTS != INVALID_TRANSACTION ? snapshotTS :
                                     transaction != nullptr            ? transaction->getStartTS() :
                                                                         INVALID_TRANSACTION;

    checkInterrupted(clientContext);

    BuildContext ctx{nodeTable, *effectiveMM, clientContext, transaction, effectiveSnapshotTS,
        useCallerTrx};

    const auto numNodeGroups = nodeTable.getNumNodeGroups();
    ctx.pinnedGroups.reserve(numNodeGroups);
    uint64_t totalRows = 0;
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
        totalRows += ngRows;
        for (row_idx_t start = 0; start < ngRows; start += BUILD_MORSEL_SIZE) {
            const auto end =
                (start + BUILD_MORSEL_SIZE >= ngRows) ? INVALID_ROW_IDX : start + BUILD_MORSEL_SIZE;
            ctx.morsels.push_back({ng, start, end});
        }
    }

    const auto pkPhysType =
        nodeTable.getColumn(nodeTable.getPKColumnID()).getDataType().getPhysicalType();

    // Fast pre-check against the buffer pool limit so obviously oversized tables fall back
    // immediately without thrashing the pool.
    if (auto* bm = effectiveMM->getBufferManager(); bm != nullptr && totalRows > 0) {
        const uint64_t perEntryEstimate = pkPhysType == PhysicalTypeID::STRING ? 32ull : 16ull;
        // Hash table uses load factor <= 0.5 (2x slots) plus ~1x temporary radix buffer.
        const uint64_t estimatedBytes = totalRows * perEntryEstimate * 3;
        if (estimatedBytes > (bm->getMemoryLimit() * 3) / 4) {
            return nullptr;
        }
    }

    uint64_t maxThreads = 1;
    if (clientContext != nullptr) {
        maxThreads = std::max<uint64_t>(1, clientContext->getMaxNumThreadForExec());
    }
    const auto numWorkers =
        ctx.morsels.size() <= 1 ? 1 : std::min<uint64_t>(maxThreads, ctx.morsels.size());
    const auto maxGlobalExtraWorkers = maxThreads > 1 ? maxThreads - 1 : 0;

    std::shared_ptr<Impl> baseImpl;
    try {
        TypeUtils::visit(
            pkPhysType,
            [&](string_t) {
                baseImpl =
                    std::make_shared<StringInMemPKHashImpl>(ctx, numWorkers, maxGlobalExtraWorkers);
            },
            [&]<HashablePrimitive T>(T) {
                baseImpl = std::make_shared<PrimitiveInMemPKHashImpl<T>>(ctx, numWorkers,
                    maxGlobalExtraWorkers);
            },
            [&](auto) { UNREACHABLE_CODE; });
    } catch (const BufferManagerException&) {
        return nullptr;
    }
    return std::make_shared<InMemPKHashIndex>(std::move(baseImpl), nullptr /* delta */,
        mutationVersion, effectiveSnapshotTS);
}

std::shared_ptr<InMemPKHashIndex> InMemPKHashIndex::withAppendedLocalTable(
    const NodeTable& nodeTable, MemoryManager* mm, LocalNodeTable& localNodeTable,
    offset_t startNodeOffset, uint64_t newMutationVersion, transaction_t newSnapshotTS) const {
    if (mm == nullptr) {
        return nullptr;
    }
    const auto numLocalRows = localNodeTable.getNumTotalRows();
    if (numLocalRows == 0) {
        return std::make_shared<InMemPKHashIndex>(base, delta, newMutationVersion, newSnapshotTS);
    }
    if (getDeltaSize() + numLocalRows > MAX_DELTA_ENTRIES) {
        return nullptr;
    }

    const auto pkColID = nodeTable.getPKColumnID();
    const auto localPKColID = localNodeTable.getLocalColumnID(pkColID);
    const auto& pkType = nodeTable.getColumn(pkColID).getDataType();
    const auto pkPhysType = pkType.getPhysicalType();

    try {
        std::vector<LogicalType> dataTypes;
        dataTypes.push_back(pkType.copy());
        auto dataChunk = Table::constructDataChunk(mm, std::move(dataTypes));
        std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
        auto scanState =
            std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors), dataChunk.state);
        scanState->source = TableScanSource::UNCOMMITTED;
        scanState->setToTable(&DUMMY_TRANSACTION, const_cast<NodeTable*>(&nodeTable), {pkColID},
            {});
        scanState->columnIDs = {localPKColID};

        std::shared_ptr<Impl> newDelta;
        TypeUtils::visit(
            pkPhysType,
            [&](string_t) {
                std::vector<std::pair<std::string, offset_t>> items;
                items.reserve(getDeltaSize() + numLocalRows);
                if (delta != nullptr) {
                    static_cast<const StringDeltaImpl*>(delta.get())->collectEntries(items);
                }
                row_idx_t groupOffset = 0;
                const auto& localGroups = localNodeTable.getNodeGroups();
                for (node_group_idx_t ng = 0; ng < localGroups.getNumNodeGroups(); ++ng) {
                    auto* nodeGroup = localGroups.getNodeGroupNoLock(ng);
                    if (nodeGroup->getNumChunkedGroups() == 0) {
                        continue;
                    }
                    scanState->nodeGroup = nodeGroup;
                    scanState->nodeGroupIdx = ng;
                    scanState->scanStartRowInGroup = 0;
                    scanState->scanEndRowInGroup = INVALID_ROW_IDX;
                    nodeGroup->initializeScanState(&DUMMY_TRANSACTION, *scanState);
                    while (true) {
                        const auto scanResult = nodeGroup->scan(&DUMMY_TRANSACTION, *scanState);
                        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                            break;
                        }
                        auto* pkVec = scanState->outputVectors[0];
                        const auto& selVec = pkVec->state->getSelVector();
                        const auto* keys = reinterpret_cast<const string_t*>(pkVec->getData());
                        for (idx_t i = 0; i < selVec.getSelSize(); ++i) {
                            const auto pos = selVec[i];
                            if (pkVec->isNull(pos)) {
                                continue;
                            }
                            const auto rowInGroup = scanResult.startRow + pos;
                            if (nodeGroup->isDeleted(&DUMMY_TRANSACTION, rowInGroup)) {
                                continue;
                            }
                            items.emplace_back(keys[pos].getAsString(),
                                startNodeOffset + groupOffset + rowInGroup);
                        }
                    }
                    groupOffset += nodeGroup->getNumRows();
                }
                newDelta = std::make_shared<StringDeltaImpl>(*mm, items);
            },
            [&]<HashablePrimitive T>(T) {
                std::vector<std::pair<T, offset_t>> items;
                items.reserve(getDeltaSize() + numLocalRows);
                if (delta != nullptr) {
                    static_cast<const PrimitiveDeltaImpl<T>*>(delta.get())->collectEntries(items);
                }
                row_idx_t groupOffset = 0;
                const auto& localGroups = localNodeTable.getNodeGroups();
                for (node_group_idx_t ng = 0; ng < localGroups.getNumNodeGroups(); ++ng) {
                    auto* nodeGroup = localGroups.getNodeGroupNoLock(ng);
                    if (nodeGroup->getNumChunkedGroups() == 0) {
                        continue;
                    }
                    scanState->nodeGroup = nodeGroup;
                    scanState->nodeGroupIdx = ng;
                    scanState->scanStartRowInGroup = 0;
                    scanState->scanEndRowInGroup = INVALID_ROW_IDX;
                    nodeGroup->initializeScanState(&DUMMY_TRANSACTION, *scanState);
                    while (true) {
                        const auto scanResult = nodeGroup->scan(&DUMMY_TRANSACTION, *scanState);
                        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                            break;
                        }
                        auto* pkVec = scanState->outputVectors[0];
                        const auto& selVec = pkVec->state->getSelVector();
                        const auto* keys = reinterpret_cast<const T*>(pkVec->getData());
                        for (idx_t i = 0; i < selVec.getSelSize(); ++i) {
                            const auto pos = selVec[i];
                            if (pkVec->isNull(pos)) {
                                continue;
                            }
                            const auto rowInGroup = scanResult.startRow + pos;
                            if (nodeGroup->isDeleted(&DUMMY_TRANSACTION, rowInGroup)) {
                                continue;
                            }
                            items.emplace_back(keys[pos],
                                startNodeOffset + groupOffset + rowInGroup);
                        }
                    }
                    groupOffset += nodeGroup->getNumRows();
                }
                newDelta = std::make_shared<PrimitiveDeltaImpl<T>>(*mm, items);
            },
            [&](auto) { UNREACHABLE_CODE; });

        return std::make_shared<InMemPKHashIndex>(base, std::move(newDelta), newMutationVersion,
            newSnapshotTS);
    } catch (const BufferManagerException&) {
        return nullptr;
    }
}

} // namespace storage
} // namespace lbug
