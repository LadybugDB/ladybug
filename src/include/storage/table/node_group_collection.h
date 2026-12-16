#pragma once

#include <atomic>

#include "storage/stats/table_stats.h"
#include "storage/table/group_collection.h"
#include "storage/table/node_group.h"

namespace lbug {
namespace transaction {
class Transaction;
}
namespace storage {
class MemoryManager;

class NodeGroupCollection {
public:
    NodeGroupCollection(MemoryManager& mm, const std::vector<common::LogicalType>& types,
        bool enableCompression, ResidencyState residency = ResidencyState::IN_MEMORY,
        const VersionRecordHandler* versionRecordHandler = nullptr);

    void append(const transaction::Transaction* transaction,
        const std::vector<common::ValueVector*>& vectors);
    void append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, const NodeGroupCollection& other);
    void append(const transaction::Transaction* transaction,
        const std::vector<common::column_id_t>& columnIDs, const NodeGroup& nodeGroup);

    // This function only tries to append data into the last node group, and if the last node group
    // is not enough to hold all the data, it will append partially and return the number of rows
    // appended.
    // The returned values are the startOffset and numValuesAppended.
    // NOTE: This is specially coded to only be used by NodeBatchInsert for now.
    std::pair<common::offset_t, common::offset_t> appendToLastNodeGroupAndFlushWhenFull(
        transaction::Transaction* transaction, const std::vector<common::column_id_t>& columnIDs,
        InMemChunkedNodeGroup& chunkedGroup, PageAllocator& pageAllocator);

    common::row_idx_t getNumTotalRows() const;
    common::node_group_idx_t getNumNodeGroups() const {
        const auto lock = nodeGroups.lock();
        return nodeGroups.getNumGroups(lock);
    }
    common::node_group_idx_t getNumNodeGroupsNoLock() const {
        return nodeGroups.getNumGroupsNoLock();
    }
    NodeGroup* getNodeGroupNoLock(const common::node_group_idx_t groupIdx) const {
        DASSERT(nodeGroups.getGroupNoLock(groupIdx)->getNodeGroupIdx() == groupIdx);
        return nodeGroups.getGroupNoLock(groupIdx);
    }
    NodeGroup* getNodeGroup(const common::node_group_idx_t groupIdx,
        bool mayOutOfBound = false) const {
        const auto lock = nodeGroups.lock();
        if (mayOutOfBound && groupIdx >= nodeGroups.getNumGroups(lock)) {
            return nullptr;
        }
        DASSERT(nodeGroups.getGroupNoLock(groupIdx)->getNodeGroupIdx() == groupIdx);
        return nodeGroups.getGroup(lock, groupIdx);
    }
    // A shared_ptr copy of the group taken under the collection lock, so the group outlives a
    // concurrent rollbackInsert that erases it. nullptr when groupIdx is out of range.
    std::shared_ptr<NodeGroup> getNodeGroupShared(const common::node_group_idx_t groupIdx) const {
        const auto lock = nodeGroups.lock();
        if (groupIdx >= nodeGroups.getNumGroups(lock)) {
            return nullptr;
        }
        return nodeGroups.getGroupShared(lock, groupIdx);
    }
    // Lock order: the collection lock (nodeGroups) before a group's chunkedGroups lock, as in
    // append, checkpoint, rollbackInsert and addColumn. A NodeGroup never calls back into its
    // collection, so no path takes them in the other order. Holding the collection lock across
    // the group's check keeps alive a trailing group that a concurrent rollbackInsert would
    // otherwise remove (and free) between the lookup and the check.
    struct RowVisibility {
        bool rowExists = false;
        // The row's group when the row is visible, else null. A group that holds a visible row
        // is never removed, so the caller may keep the pointer.
        const NodeGroup* visibleNodeGroup = nullptr;
    };
    RowVisibility getRowVisibility(const transaction::Transaction* transaction,
        common::node_group_idx_t groupIdx, common::row_idx_t rowIdxInGroup) const;
    // NodeGroup::getNumLeadingVisibleRows under the collection lock; 0 for a missing group.
    common::row_idx_t getNumLeadingVisibleRows(const transaction::Transaction* transaction,
        common::node_group_idx_t groupIdx) const;
    NodeGroup* getOrCreateNodeGroup(const transaction::Transaction* transaction,
        common::node_group_idx_t groupIdx, NodeGroupDataFormat format);

    void setNodeGroup(const common::node_group_idx_t nodeGroupIdx,
        std::unique_ptr<NodeGroup> group) {
        const auto lock = nodeGroups.lock();
        nodeGroups.replaceGroup(lock, nodeGroupIdx, std::move(group));
    }

    bool rollbackInsert(common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows);

    void clear() {
        const auto lock = nodeGroups.lock();
        nodeGroups.clear(lock);
        numTotalRows = 0;
        stats = TableStats{std::span{types}};
    }

    common::column_id_t getNumColumns() const {
        const auto lock = nodeGroups.lock();
        return types.size();
    }

    void addColumn(TableAddColumnState& addColumnState, PageAllocator* pageAllocator = nullptr);

    void swapColumns(common::column_id_t lhs, common::column_id_t rhs) {
        const auto lock = nodeGroups.lock();
        DASSERT(lhs < types.size() && rhs < types.size());
        std::swap(types[lhs], types[rhs]);
        stats.swapColumns(lhs, rhs);
        for (const auto& nodeGroup : nodeGroups.getAllGroups(lock)) {
            nodeGroup->swapColumns(lhs, rhs);
        }
    }

    uint64_t getEstimatedMemoryUsage() const;

    void checkpoint(MemoryManager& memoryManager, NodeGroupCheckpointState& state);
    // True when any node group still carries a retention horizon from an earlier pinned
    // checkpoint (see NodeGroup::hasRetainedHorizon).
    bool hasRetainedHorizon() const;
    bool vacuumInMemoryUpdates(common::transaction_t horizon);
    void reclaimStorage(PageAllocator& pageAllocator) const;

    TableStats getStats() const {
        auto lock = nodeGroups.lock();
        return stats.copy();
    }
    TableStats getStats(const common::SharedMutexUniqLock& lock) const {
        DASSERT(lock.isLocked());
        UNUSED(lock);
        return stats.copy();
    }
    void mergeStats(const TableStats& stats) {
        auto lock = nodeGroups.lock();
        this->stats.merge(stats);
    }
    void mergeStats(const std::vector<common::column_id_t>& columnIDs, const TableStats& stats) {
        auto lock = nodeGroups.lock();
        this->stats.merge(columnIDs, stats);
    }

    void serialize(common::Serializer& ser);
    void deserialize(common::Deserializer& deSer, MemoryManager& memoryManager);

    void pushInsertInfo(const transaction::Transaction* transaction,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, const VersionRecordHandler* versionRecordHandler,
        bool incrementNumRows);

private:
    void pushInsertInfo(const transaction::Transaction* transaction, const NodeGroup* nodeGroup,
        common::row_idx_t numRows);

private:
    MemoryManager& mm;
    bool enableCompression;
    // Num rows in the collection regardless of deletions.
    std::atomic<common::row_idx_t> numTotalRows;
    std::vector<common::LogicalType> types;
    GroupCollection<NodeGroup> nodeGroups;
    ResidencyState residency;
    TableStats stats;
    const VersionRecordHandler* versionRecordHandler;
};

} // namespace storage
} // namespace lbug
