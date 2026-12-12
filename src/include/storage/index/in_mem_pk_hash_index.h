#pragma once

#include <cstdint>
#include <memory>

#include "common/api.h"
#include "common/types/types.h"
#include "storage/index/in_mem_hash_index.h"

namespace lbug {
namespace common {
class ValueVector;
} // namespace common

namespace main {
class ClientContext;
} // namespace main

namespace transaction {
class Transaction;
} // namespace transaction

namespace storage {

class LocalNodeTable;
class MemoryManager;
class NodeTable;

// Ephemeral, buffer-pool-managed, lock-free-on-read in-memory hash index for primary key lookups,
// built on the fly using vectorized multi-core radix partitioning when a node table has no
// persistent PK index. Supports copy-on-write incremental deltas for small commits so single-row
// inserts/MERGEs do not trigger full rebuilds.
class LBUG_API InMemPKHashIndex {
public:
    static constexpr uint64_t LOG2_PARTITIONS = 8;
    static constexpr uint64_t NUM_PARTITIONS = 1ull << LOG2_PARTITIONS;
    static constexpr uint64_t MAX_DELTA_ENTRIES = 8192;

    struct Impl {
        virtual ~Impl() = default;
        virtual bool lookup(const common::ValueVector* keyVector, uint64_t vectorPos,
            common::offset_t& result, const visible_func& isVisible) const = 0;
        virtual bool lookupNoVisibility(const common::ValueVector* keyVector, uint64_t vectorPos,
            common::offset_t& result) const = 0;
        virtual uint64_t getNumEntries() const = 0;
        virtual uint64_t getMemoryUsageBytes() const = 0;
    };

    InMemPKHashIndex(std::shared_ptr<Impl> base, std::shared_ptr<Impl> delta,
        uint64_t mutationVersion, common::transaction_t snapshotTS)
        : base{std::move(base)}, delta{std::move(delta)}, mutationVersion{mutationVersion},
          snapshotTS{snapshotTS} {}

    // Returns nullptr if the index cannot fit within the buffer pool.
    // Throws InterruptException if clientContext is interrupted or timed out.
    static std::shared_ptr<InMemPKHashIndex> build(const NodeTable& nodeTable, MemoryManager* mm,
        const transaction::Transaction* transaction, main::ClientContext* clientContext,
        uint64_t mutationVersion, common::transaction_t snapshotTS, bool useCallerTrx = false);

    // Returns a new InMemPKHashIndex sharing `base` with newly committed local rows folded into a
    // copy-on-write delta, or nullptr if the delta would exceed MAX_DELTA_ENTRIES or the buffer
    // pool cannot accommodate it.
    std::shared_ptr<InMemPKHashIndex> withAppendedLocalTable(const NodeTable& nodeTable,
        MemoryManager* mm, LocalNodeTable& localNodeTable, common::offset_t startNodeOffset,
        uint64_t newMutationVersion, common::transaction_t newSnapshotTS) const;

    bool lookup(const common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result,
        const visible_func& isVisible) const {
        if (delta != nullptr && delta->lookup(keyVector, vectorPos, result, isVisible)) {
            return true;
        }
        return base->lookup(keyVector, vectorPos, result, isVisible);
    }

    bool lookupNoVisibility(const common::ValueVector* keyVector, uint64_t vectorPos,
        common::offset_t& result) const {
        if (delta != nullptr && delta->lookupNoVisibility(keyVector, vectorPos, result)) {
            return true;
        }
        return base->lookupNoVisibility(keyVector, vectorPos, result);
    }

    uint64_t getMutationVersion() const { return mutationVersion; }
    common::transaction_t getSnapshotTS() const { return snapshotTS; }
    uint64_t getNumEntries() const {
        return base->getNumEntries() + (delta != nullptr ? delta->getNumEntries() : 0);
    }
    uint64_t getDeltaSize() const { return delta != nullptr ? delta->getNumEntries() : 0; }
    uint64_t getMemoryUsageBytes() const {
        return base->getMemoryUsageBytes() + (delta != nullptr ? delta->getMemoryUsageBytes() : 0);
    }

private:
    std::shared_ptr<Impl> base;
    std::shared_ptr<Impl> delta;
    uint64_t mutationVersion;
    common::transaction_t snapshotTS;
};

} // namespace storage
} // namespace lbug
