#pragma once

#include <atomic>
#include <cmath>
#include <shared_mutex>

#include "common/enums/rel_direction.h"
#include "common/enums/rel_multiplicity.h"
#include "storage/table/column.h"
#include "storage/table/csr_node_group.h"
#include "storage/table/node_group_collection.h"
#include "storage/table/rel_row_lookup_cache.h"

namespace lbug {
namespace catalog {
class RelGroupCatalogEntry;
struct RelTableCatalogInfo;
} // namespace catalog
namespace transaction {
class Transaction;
}
namespace storage {
class Table;
class MemoryManager;
class RelTableData;

struct CSRHeaderColumns {
    std::unique_ptr<Column> offset;
    std::unique_ptr<Column> length;
};

class PersistentVersionRecordHandler final : public VersionRecordHandler {
public:
    PersistentVersionRecordHandler(RelTableData* relTableData, catalog::Catalog* ownerCatalog);

    void applyFuncToChunkedGroups(version_record_handler_op_t func,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, common::transaction_t commitTS) const override;
    void rollbackInsert(main::ClientContext* context, common::node_group_idx_t nodeGroupIdx,
        common::row_idx_t startRow, common::row_idx_t numRows) const override;
    void onCommittedChange() const override;

private:
    RelTableData* relTableData;
};

class InMemoryVersionRecordHandler final : public VersionRecordHandler {
public:
    InMemoryVersionRecordHandler(RelTableData* relTableData, catalog::Catalog* ownerCatalog);

    void applyFuncToChunkedGroups(version_record_handler_op_t func,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, common::transaction_t commitTS) const override;
    void rollbackInsert(main::ClientContext* context, common::node_group_idx_t nodeGroupIdx,
        common::row_idx_t startRow, common::row_idx_t numRows) const override;
    void onCommittedChange() const override;

private:
    RelTableData* relTableData;
};

class RelTableData {
public:
    RelTableData(FileHandle* dataFH, MemoryManager* mm, ShadowFile* shadowFile,
        const catalog::RelGroupCatalogEntry& relGroupEntry,
        const catalog::RelTableCatalogInfo& relTableInfo, Table& table,
        common::RelDataDirection direction, common::table_id_t nbrTableID, bool enableCompression);

    bool update(transaction::Transaction* transaction, common::ValueVector& boundNodeIDVector,
        const common::ValueVector& relIDVector, common::column_id_t columnID,
        const common::ValueVector& dataVector) const;
    bool lookup(transaction::Transaction* transaction, common::ValueVector& boundNodeIDVector,
        const common::ValueVector& relIDVector, const std::vector<common::column_id_t>& columnIDs,
        const std::vector<common::ValueVector*>& outputVectors,
        common::sel_t posInOutput = 0) const;
    bool delete_(transaction::Transaction* transaction, common::ValueVector& boundNodeIDVector,
        const common::ValueVector& relIDVector,
        const std::function<void(const CSRNodeGroup&, CSRNodeGroupScanSource, common::row_idx_t)>&
            beforeDelete = nullptr);
    void addColumn(TableAddColumnState& addColumnState, PageAllocator& pageAllocator);

    bool checkIfNodeHasRels(transaction::Transaction* transaction,
        common::ValueVector* srcNodeIDVector) const;

    Table& getTable() const { return table; }
    Column* getNbrIDColumn() const { return getColumn(NBR_ID_COLUMN_ID); }
    Column* getCSROffsetColumn() const { return csrHeaderColumns.offset.get(); }
    Column* getCSRLengthColumn() const { return csrHeaderColumns.length.get(); }
    common::column_id_t getNumColumns() const {
        std::shared_lock lck{columnsMtx};
        return columns.size();
    }
    Column* getColumn(common::column_id_t columnID) const {
        std::shared_lock lck{columnsMtx};
        DASSERT(columnID < columns.size());
        return columns[columnID].get();
    }
    std::vector<const Column*> getColumns() const {
        std::shared_lock lck{columnsMtx};
        std::vector<const Column*> result;
        result.reserve(columns.size());
        for (const auto& column : columns) {
            result.push_back(column.get());
        }
        return result;
    }
    common::node_group_idx_t getNumNodeGroups() const { return nodeGroups->getNumNodeGroups(); }
    NodeGroup* getNodeGroup(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroup(nodeGroupIdx, true /*mayOutOfBound*/);
    }
    NodeGroup* getOrCreateNodeGroup(const transaction::Transaction* transaction,
        common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getOrCreateNodeGroup(transaction, nodeGroupIdx,
            NodeGroupDataFormat::CSR);
    }

    common::RelMultiplicity getMultiplicity() const { return multiplicity; }

    TableStats getStats() const { return nodeGroups->getStats(); }

    void reclaimStorage(PageAllocator& pageAllocator) const;
    bool vacuumInMemoryUpdates(common::transaction_t horizon);
    void checkpoint(const std::vector<common::column_id_t>& columnIDs, PageAllocator& pageAllocator,
        const transaction::Transaction* snapshotTxn = nullptr,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {});

    void pushInsertInfo(const transaction::Transaction* transaction, const CSRNodeGroup& nodeGroup,
        common::row_idx_t numRows_, CSRNodeGroupScanSource source);

    void serialize(common::Serializer& serializer) const;
    void deserialize(common::Deserializer& deSerializer, MemoryManager& memoryManager);

    NodeGroup* getNodeGroupNoLock(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroupNoLock(nodeGroupIdx);
    }

    void rollbackGroupCollectionInsert(main::ClientContext* context,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, bool isPersistent);

    common::RelDataDirection getDirection() const { return direction; }

private:
    void initCSRHeaderColumns(FileHandle* dataFH);
    void initPropertyColumns(const catalog::RelGroupCatalogEntry& relGroupEntry,
        common::table_id_t nbrTableID, FileHandle* dataFH);

    std::pair<CSRNodeGroupScanSource, common::row_idx_t> findMatchingRow(
        transaction::Transaction* transaction, common::ValueVector& boundNodeIDVector,
        const common::ValueVector& relIDVector) const;
    // Calls visit(relOffset, source, readRowIdx) on the bound node's committed rels visible to
    // the transaction until it returns true.
    template<typename Visit>
    void scanCommittedRels(transaction::Transaction* transaction,
        common::ValueVector& boundNodeIDVector, common::node_group_idx_t nodeGroupIdx,
        Visit visit) const;
    void buildRowLookupEntry(transaction::Transaction* transaction,
        common::ValueVector& boundNodeIDVector, common::node_group_idx_t nodeGroupIdx,
        RelRowLookupCache& cache, RelRowLookupCache::Entry& entry) const;

    template<typename T1, typename T2>
    static double divideNoRoundUp(T1 v1, T2 v2) {
        static_assert(std::is_arithmetic_v<T1> && std::is_arithmetic_v<T2>);
        return static_cast<double>(v1) / static_cast<double>(v2);
    }
    template<typename T1, typename T2>
    static uint64_t multiplyAndRoundUpTo(T1 v1, T2 v2) {
        static_assert(std::is_arithmetic_v<T1> && std::is_arithmetic_v<T2>);
        return std::ceil(static_cast<double>(v1) * static_cast<double>(v2));
    }

    std::vector<common::LogicalType> getColumnTypes() const {
        std::shared_lock lck{columnsMtx};
        std::vector<common::LogicalType> types;
        types.reserve(columns.size());
        for (const auto& column : columns) {
            types.push_back(column->getDataType().copy());
        }
        return types;
    }

    const VersionRecordHandler* getVersionRecordHandler(CSRNodeGroupScanSource source) const;

private:
    Table& table;
    MemoryManager* mm;
    ShadowFile* shadowFile;
    bool enableCompression;
    PackedCSRInfo packedCSRInfo;
    common::RelDataDirection direction;
    common::RelMultiplicity multiplicity;

    std::unique_ptr<NodeGroupCollection> nodeGroups;

    CSRHeaderColumns csrHeaderColumns;
    // Guards the `columns` vector, as NodeTable::schemaMtx guards the node table's: checkpoint
    // swaps it and ALTER TABLE ADD grows it under a unique lock while other connections' scans
    // read it under a shared lock. A Column* stays valid for every column a checkpoint keeps.
    mutable std::shared_mutex columnsMtx;
    std::vector<std::unique_ptr<Column>> columns;

    PersistentVersionRecordHandler persistentVersionRecordHandler;
    InMemoryVersionRecordHandler inMemoryVersionRecordHandler;

    const uint64_t rowLookupCacheID = RelRowLookupCache::newTableDataID();
    // Bumped on every append to committed storage (COPY, commit); see RelRowLookupCache.
    std::atomic<uint64_t> appendVersion{0};
};

} // namespace storage
} // namespace lbug
