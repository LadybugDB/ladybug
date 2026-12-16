#pragma once

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types/types.h"
#include "storage/index/art_index.h"
#include "storage/index/index.h"
#include "storage/page_range.h"

namespace lbug {
namespace storage {

class PageAllocator;

// Unified shared_mutex-guarded OID-keyed physical index registry owned by StorageManager.
// Governs both NodeTable indexes (PK/secondary/extension) and UNIQUE constraint ART indexes
// under CatalogSet MVCC:
// - CREATE inserts a shared_ptr under the new OID (invisible to other snapshots via CatalogEntry
//   timestamp = txnID) and registers a rollback callback to erase it on abort.
// - DROP marks the CatalogEntry deleted while keeping the shared_ptr alive so active readers
//   continue reading safely; retired indexes are reclaimed once TransactionManager::snapshotHorizon
//   advances past their drop commit timestamp.
class IndexRegistry {
public:
    static constexpr common::oid_t SYNTHETIC_TABLE_INDEX_OID_START = 1ULL << 62;

    common::oid_t allocateSyntheticTableIndexOID() {
        return nextSyntheticOID.fetch_add(1, std::memory_order_relaxed);
    }

    // --- Table index registry (NodeTable PK, secondary, and extension indexes) ---

    void registerTableIndex(common::oid_t oid, std::shared_ptr<IndexHolder> holder) {
        std::unique_lock lck{mtx};
        tableIndexes[oid] = std::move(holder);
    }

    std::shared_ptr<IndexHolder> getTableIndex(common::oid_t oid) const {
        std::shared_lock lck{mtx};
        const auto it = tableIndexes.find(oid);
        return it == tableIndexes.end() ? nullptr : it->second;
    }

    void removeTableIndex(common::oid_t oid) {
        std::unique_lock lck{mtx};
        tableIndexes.erase(oid);
    }

    void retireTableIndex(common::oid_t oid, std::shared_ptr<IndexHolder> holder,
        common::transaction_t dropCommitTS) {
        std::unique_lock lck{mtx};
        if (oid != common::INVALID_OID) {
            tableIndexes.erase(oid);
        }
        if (holder != nullptr) {
            retiredTableIndexes.push_back(RetiredTableIndex{dropCommitTS, std::move(holder)});
        }
    }

    bool reclaimRetiredTableIndexes(common::transaction_t retentionHorizon,
        PageAllocator* pageAllocator) {
        std::vector<std::shared_ptr<IndexHolder>> toReclaim;
        {
            std::unique_lock lck{mtx};
            std::vector<RetiredTableIndex> remaining;
            remaining.reserve(retiredTableIndexes.size());
            for (auto& entry : retiredTableIndexes) {
                if (retentionHorizon == common::INVALID_TRANSACTION ||
                    entry.dropCommitTS < retentionHorizon) {
                    toReclaim.push_back(std::move(entry.holder));
                } else {
                    remaining.push_back(std::move(entry));
                }
            }
            retiredTableIndexes = std::move(remaining);
        }
        if (pageAllocator != nullptr) {
            for (const auto& holder : toReclaim) {
                if (holder != nullptr) {
                    holder->reclaimStorage(*pageAllocator);
                }
            }
        }
        return !toReclaim.empty();
    }

    void reclaimAllRetiredTableIndexesStorage(PageAllocator& pageAllocator) const {
        std::shared_lock lck{mtx};
        for (const auto& entry : retiredTableIndexes) {
            if (entry.holder != nullptr) {
                entry.holder->reclaimStorage(pageAllocator);
            }
        }
    }

    // --- UNIQUE constraint index registry (keyed by ConstraintCatalogEntry OID) ---

    std::shared_ptr<ArtPrimaryKeyIndex> getConstraintIndex(common::oid_t constraintOID) const {
        std::shared_lock lck{mtx};
        const auto it = constraintIndexes.find(constraintOID);
        return it == constraintIndexes.end() ? nullptr : it->second.index;
    }

    // Returns the constraint index only if it has not been committed-dropped (used by commit-time
    // constraint delta validation to detect concurrent DROP CONSTRAINT W-W conflicts while keeping
    // retired indexes alive for older snapshots).
    std::shared_ptr<ArtPrimaryKeyIndex> getLiveConstraintIndex(common::oid_t constraintOID) const {
        std::shared_lock lck{mtx};
        const auto it = constraintIndexes.find(constraintOID);
        if (it == constraintIndexes.end() ||
            it->second.dropCommitTS != common::INVALID_TRANSACTION) {
            return nullptr;
        }
        return it->second.index;
    }

    void addConstraintIndex(common::oid_t constraintOID, std::shared_ptr<ArtPrimaryKeyIndex> index,
        bool inMemory) {
        std::unique_lock lck{mtx};
        if (auto it = constraintIndexes.find(constraintOID); it != constraintIndexes.end()) {
            if (!inMemory && it->second.index != nullptr) {
                recordDroppedConstraintPagesLocked(*it->second.index);
            }
            constraintIndexes.erase(it);
        }
        constraintIndexes.emplace(constraintOID,
            ManagedConstraintIndex{std::move(index), common::INVALID_TRANSACTION});
        hasConstraintIndexChanges = true;
    }

    // Replaces an existing constraint index (used by ALTER TABLE rebuilds) and returns the
    // previous shared_ptr so the caller can restore on rollback or retire on commit.
    std::shared_ptr<ArtPrimaryKeyIndex> replaceConstraintIndex(common::oid_t constraintOID,
        std::shared_ptr<ArtPrimaryKeyIndex> newIndex) {
        std::unique_lock lck{mtx};
        std::shared_ptr<ArtPrimaryKeyIndex> previous;
        if (auto it = constraintIndexes.find(constraintOID); it != constraintIndexes.end()) {
            previous = std::move(it->second.index);
            it->second.index = std::move(newIndex);
            it->second.dropCommitTS = common::INVALID_TRANSACTION;
        } else {
            constraintIndexes.emplace(constraintOID,
                ManagedConstraintIndex{std::move(newIndex), common::INVALID_TRANSACTION});
        }
        hasConstraintIndexChanges = true;
        return previous;
    }

    void restoreConstraintIndexOnRollback(common::oid_t constraintOID,
        std::shared_ptr<ArtPrimaryKeyIndex> previousIndex) {
        std::unique_lock lck{mtx};
        if (previousIndex != nullptr) {
            constraintIndexes[constraintOID] =
                ManagedConstraintIndex{std::move(previousIndex), common::INVALID_TRANSACTION};
        } else {
            constraintIndexes.erase(constraintOID);
        }
    }

    void removeConstraintIndexOnRollback(common::oid_t constraintOID) {
        std::unique_lock lck{mtx};
        constraintIndexes.erase(constraintOID);
    }

    // Marks a constraint index as dropped upon commit; keeps it lookup-able in constraintIndexes
    // until retentionHorizon advances past dropCommitTS so older active snapshots keep reading it.
    void retireConstraintIndexByOID(common::oid_t constraintOID,
        common::transaction_t dropCommitTS) {
        std::unique_lock lck{mtx};
        auto it = constraintIndexes.find(constraintOID);
        if (it == constraintIndexes.end()) {
            return;
        }
        it->second.dropCommitTS = dropCommitTS;
        hasConstraintIndexChanges = true;
    }

    void retireConstraintIndex(std::shared_ptr<ArtPrimaryKeyIndex> oldIndex,
        common::transaction_t dropCommitTS) {
        if (oldIndex == nullptr) {
            return;
        }
        std::unique_lock lck{mtx};
        retiredConstraintIndexes.push_back(
            RetiredConstraintIndex{dropCommitTS, std::move(oldIndex)});
        hasConstraintIndexChanges = true;
    }

    // Immediately removes a constraint index (used by recovery/single-threaded paths) and records
    // its on-disk pages for checkpoint reclamation.
    void removeConstraintIndexImmediate(common::oid_t constraintOID, bool inMemory) {
        std::unique_lock lck{mtx};
        auto it = constraintIndexes.find(constraintOID);
        if (it == constraintIndexes.end()) {
            return;
        }
        if (!inMemory && it->second.index != nullptr) {
            recordDroppedConstraintPagesLocked(*it->second.index);
        }
        constraintIndexes.erase(it);
        hasConstraintIndexChanges = true;
    }

    bool reclaimRetiredConstraintIndexesInMemory(common::transaction_t retentionHorizon) {
        std::unique_lock lck{mtx};
        bool reclaimed = false;
        for (auto it = constraintIndexes.begin(); it != constraintIndexes.end();) {
            if (it->second.dropCommitTS != common::INVALID_TRANSACTION &&
                (retentionHorizon == common::INVALID_TRANSACTION ||
                    it->second.dropCommitTS < retentionHorizon)) {
                it = constraintIndexes.erase(it);
                reclaimed = true;
            } else {
                ++it;
            }
        }
        std::vector<RetiredConstraintIndex> remaining;
        remaining.reserve(retiredConstraintIndexes.size());
        for (auto& entry : retiredConstraintIndexes) {
            if (retentionHorizon == common::INVALID_TRANSACTION ||
                entry.dropCommitTS < retentionHorizon) {
                reclaimed = true;
            } else {
                remaining.push_back(std::move(entry));
            }
        }
        retiredConstraintIndexes = std::move(remaining);
        return reclaimed;
    }

    size_t getConstraintIndexCount() const {
        std::shared_lock lck{mtx};
        return constraintIndexes.size();
    }

    size_t getRetiredConstraintIndexCount() const {
        std::shared_lock lck{mtx};
        size_t count = retiredConstraintIndexes.size();
        for (const auto& [_, entry] : constraintIndexes) {
            if (entry.dropCommitTS != common::INVALID_TRANSACTION) {
                ++count;
            }
        }
        return count;
    }

    size_t getTableIndexCount() const {
        std::shared_lock lck{mtx};
        return tableIndexes.size();
    }

    size_t getRetiredTableIndexCount() const {
        std::shared_lock lck{mtx};
        return retiredTableIndexes.size();
    }

    struct ManagedConstraintIndex {
        std::shared_ptr<ArtPrimaryKeyIndex> index;
        common::transaction_t dropCommitTS = common::INVALID_TRANSACTION;
    };

    // Friends / internal accessors for StorageManager checkpoint/serialize/deserialize.
    std::shared_mutex& getMutex() const { return mtx; }
    std::unordered_map<common::oid_t, ManagedConstraintIndex>& getConstraintIndexesUnsafe() {
        return constraintIndexes;
    }
    const std::unordered_map<common::oid_t, ManagedConstraintIndex>&
    getConstraintIndexesUnsafe() const {
        return constraintIndexes;
    }
    std::vector<PageRange>& getDroppedConstraintPageRangesUnsafe() {
        return droppedConstraintIndexPageRanges;
    }
    std::vector<common::oid_t>& getCheckpointedConstraintOIDsUnsafe() {
        return checkpointedConstraintIndexes;
    }
    bool& hasConstraintIndexChangesUnsafe() { return hasConstraintIndexChanges; }

    bool drainReclaimableRetiredConstraintsLocked(common::transaction_t retentionHorizon,
        bool inMemory) {
        bool reclaimed = false;
        for (auto it = constraintIndexes.begin(); it != constraintIndexes.end();) {
            if (it->second.dropCommitTS != common::INVALID_TRANSACTION &&
                (retentionHorizon == common::INVALID_TRANSACTION ||
                    it->second.dropCommitTS < retentionHorizon)) {
                if (!inMemory && it->second.index != nullptr) {
                    recordDroppedConstraintPagesLocked(*it->second.index);
                }
                it = constraintIndexes.erase(it);
                hasConstraintIndexChanges = true;
                reclaimed = true;
            } else {
                ++it;
            }
        }
        std::vector<RetiredConstraintIndex> remaining;
        remaining.reserve(retiredConstraintIndexes.size());
        for (auto& entry : retiredConstraintIndexes) {
            if (retentionHorizon == common::INVALID_TRANSACTION ||
                entry.dropCommitTS < retentionHorizon) {
                if (!inMemory && entry.index != nullptr) {
                    recordDroppedConstraintPagesLocked(*entry.index);
                }
                hasConstraintIndexChanges = true;
                reclaimed = true;
            } else {
                remaining.push_back(std::move(entry));
            }
        }
        retiredConstraintIndexes = std::move(remaining);
        return reclaimed;
    }

    void recordDroppedConstraintPagesLocked(const ArtPrimaryKeyIndex& index) {
        const auto range = index.getTreePageRange();
        if (range.startPageIdx != common::INVALID_PAGE_IDX && range.numPages > 0) {
            droppedConstraintIndexPageRanges.push_back(range);
        }
    }

private:
    struct RetiredTableIndex {
        common::transaction_t dropCommitTS = 0;
        std::shared_ptr<IndexHolder> holder;
    };

    struct RetiredConstraintIndex {
        common::transaction_t dropCommitTS = 0;
        std::shared_ptr<ArtPrimaryKeyIndex> index;
    };

    mutable std::shared_mutex mtx;
    std::atomic<common::oid_t> nextSyntheticOID{SYNTHETIC_TABLE_INDEX_OID_START};
    std::unordered_map<common::oid_t, std::shared_ptr<IndexHolder>> tableIndexes;
    std::vector<RetiredTableIndex> retiredTableIndexes;

    std::unordered_map<common::oid_t, ManagedConstraintIndex> constraintIndexes;
    std::vector<RetiredConstraintIndex> retiredConstraintIndexes;
    std::vector<PageRange> droppedConstraintIndexPageRanges;
    std::vector<common::oid_t> checkpointedConstraintIndexes;
    bool hasConstraintIndexChanges = false;
};

} // namespace storage
} // namespace lbug
