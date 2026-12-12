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

class NodeTable;

// Ephemeral, lock-free-on-read in-memory hash index for primary key lookups, built on the fly
// using vectorized multi-core radix partitioning when a node table has no persistent PK index.
class LBUG_API InMemPKHashIndex {
public:
    static constexpr uint64_t LOG2_PARTITIONS = 8;
    static constexpr uint64_t NUM_PARTITIONS = 1ull << LOG2_PARTITIONS;

    struct Impl {
        virtual ~Impl() = default;
        virtual bool lookup(const common::ValueVector* keyVector, uint64_t vectorPos,
            common::offset_t& result, const visible_func& isVisible) const = 0;
        virtual bool lookupNoVisibility(const common::ValueVector* keyVector, uint64_t vectorPos,
            common::offset_t& result) const = 0;
        virtual uint64_t getNumEntries() const = 0;
    };

    InMemPKHashIndex(std::unique_ptr<Impl> impl, uint64_t mutationVersion,
        common::transaction_t snapshotTS)
        : impl{std::move(impl)}, mutationVersion{mutationVersion}, snapshotTS{snapshotTS} {}

    static std::shared_ptr<InMemPKHashIndex> build(const NodeTable& nodeTable, MemoryManager* mm,
        const transaction::Transaction* transaction, main::ClientContext* clientContext,
        uint64_t mutationVersion, common::transaction_t snapshotTS);

    bool lookup(const common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result,
        const visible_func& isVisible) const {
        return impl->lookup(keyVector, vectorPos, result, isVisible);
    }

    bool lookupNoVisibility(const common::ValueVector* keyVector, uint64_t vectorPos,
        common::offset_t& result) const {
        return impl->lookupNoVisibility(keyVector, vectorPos, result);
    }

    uint64_t getMutationVersion() const { return mutationVersion; }
    common::transaction_t getSnapshotTS() const { return snapshotTS; }
    uint64_t getNumEntries() const { return impl->getNumEntries(); }

private:
    std::unique_ptr<Impl> impl;
    uint64_t mutationVersion;
    common::transaction_t snapshotTS;
};

} // namespace storage
} // namespace lbug
