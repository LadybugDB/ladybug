#pragma once

#include "common/copy_constructors.h"
#include "storage/local_storage/local_hash_index.h"
#include "storage/local_storage/local_table.h"
#include "storage/table/node_group_collection.h"

namespace lbug {
namespace storage {

struct TableScanState;
class MemoryManager;

class LocalNodeTable final : public LocalTable {
public:
    LocalNodeTable(const catalog::TableCatalogEntry* tableEntry, Table& table, MemoryManager& mm);
    DELETE_COPY_AND_MOVE(LocalNodeTable);

    bool insert(transaction::Transaction* transaction, TableInsertState& insertState) override;
    bool update(transaction::Transaction* transaction, TableUpdateState& updateState) override;
    bool delete_(transaction::Transaction* transaction, TableDeleteState& deleteState) override;
    bool addColumn(TableAddColumnState& addColumnState) override;

    common::offset_t validateUniquenessConstraint(const transaction::Transaction* transaction,
        const common::ValueVector& pkVector) const;

    common::TableType getTableType() const override { return common::TableType::NODE; }

    void clear(MemoryManager& mm) override;

    common::row_idx_t getNumTotalRows() override { return nodeGroups.getNumTotalRows(); }
    common::node_group_idx_t getNumNodeGroups() const { return nodeGroups.getNumNodeGroups(); }

    NodeGroup* getNodeGroup(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups.getNodeGroup(nodeGroupIdx);
    }
    NodeGroupCollection& getNodeGroups() { return nodeGroups; }

    bool lookupPK(const transaction::Transaction* transaction, const common::ValueVector* keyVector,
        common::sel_t pos, common::offset_t& result) const;

    TableStats getStats() const { return nodeGroups.getStats(); }
    // Live storage column IDs (matching TableCatalogEntry::getProperties() at construction +
    // subsequent ADD COLUMN calls), in property-vector order.
    const std::vector<common::column_id_t>& getColumnIDs() const { return liveColumnIDs; }
    // Identity storage column IDs [0, numStorageColumns), matching nodeGroups' layout 1-to-1.
    const std::vector<common::column_id_t>& getStorageColumnIDs() const { return storageColumnIDs; }
    common::column_id_t getNumColumns() const {
        return static_cast<common::column_id_t>(storageColumnIDs.size());
    }
    // Position of `storageColumnID` inside `insertState.propertyVectors` (packed live properties);
    // throws if this table lacks the column.
    common::column_id_t getPropertyVectorIdx(common::column_id_t storageColumnID) const;
    // Throws as getPropertyVectorIdx does if this table lacks any of the columns.
    void checkColumns(const std::vector<common::column_id_t>& storageColumnIDs) const;
    // Throws unless there is one vector per live property of this table.
    void checkPropertyVectors(const std::vector<common::ValueVector*>& propertyVectors) const;
    common::offset_t getStartOffset() const { return startOffset; }
    bool isVisible(const transaction::Transaction* transaction, common::offset_t offset) const;

    static std::vector<common::LogicalType> getNodeTableColumnTypes(const Table& table);

private:
    void initLocalHashIndex(MemoryManager& mm);
    void initNullVectors(const Table& table, MemoryManager& mm);

private:
    // Disjoint local offset base (StorageConstants::MAX_NUM_ROWS_IN_TABLE), independent of
    // concurrent committed node counts.
    common::offset_t startOffset;
    common::PhysicalTypeID pkPhysicalType;
    PageCursor overflowCursor;
    std::unique_ptr<OverflowFile> overflowFile;
    OverflowFileHandle* overflowFileHandle;
    std::unique_ptr<LocalHashIndex> hashIndex;
    NodeGroupCollection nodeGroups;
    // Live storage column IDs in insert-property-vector order.
    std::vector<common::column_id_t> liveColumnIDs;
    // Identity storage column IDs [0, numStorageCols) matching nodeGroups' column layout 1-to-1.
    std::vector<common::column_id_t> storageColumnIDs;
    // Single-element NULL ValueVectors used to pad dropped/inactive storage column slots on insert.
    std::vector<std::unique_ptr<common::ValueVector>> nullVectors;
    MemoryManager& memoryManager;
};

} // namespace storage
} // namespace lbug
