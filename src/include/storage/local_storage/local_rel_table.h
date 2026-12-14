#pragma once

#include <functional>
#include <map>
#include <vector>

#include "common/enums/rel_direction.h"
#include "storage/local_storage/local_table.h"
#include "storage/table/csr_node_group.h"

namespace lbug {
namespace storage {
class MemoryManager;

static constexpr common::column_id_t LOCAL_BOUND_NODE_ID_COLUMN_ID = 0;
static constexpr common::column_id_t LOCAL_NBR_NODE_ID_COLUMN_ID = 1;
static constexpr common::column_id_t LOCAL_REL_ID_COLUMN_ID = 2;

class RelTable;
struct TableScanState;
struct RelTableUpdateState;

// A bound node's uncommitted rows in ascending order. A long list keeps deleted rows until they are
// more than half of it, so removing a row from it is amortised O(1); size() counts live rows only.
struct LocalRelRows {
    row_idx_vec_t rows;
    common::row_idx_t numDeleted = 0;

    common::row_idx_t size() const {
        DASSERT(rows.size() >= numDeleted);
        return rows.size() - numDeleted;
    }
    bool empty() const { return size() == 0; }
};

struct DirectedCSRIndex {
    using index_t = std::map<common::offset_t, LocalRelRows>;

    explicit DirectedCSRIndex(common::RelDataDirection direction) : direction(direction) {}

    bool isEmpty() const { return index.empty(); }
    void clear() { index.clear(); }

    common::RelDataDirection direction;
    index_t index;
};

class LocalRelTable final : public LocalTable {
public:
    LocalRelTable(const catalog::TableCatalogEntry* tableEntry, const Table& table,
        MemoryManager& mm);
    DELETE_COPY_AND_MOVE(LocalRelTable);

    bool insert(transaction::Transaction* transaction, TableInsertState& state) override;
    bool update(transaction::Transaction* transaction, TableUpdateState& state) override;
    bool delete_(transaction::Transaction* transaction, TableDeleteState& state) override;
    bool addColumn(TableAddColumnState& addColumnState) override;

    bool checkIfNodeHasRels(common::ValueVector* srcNodeIDVector,
        common::RelDataDirection direction) const;

    common::TableType getTableType() const override { return common::TableType::REL; }

    static void initializeScan(TableScanState& state);
    bool scan(const transaction::Transaction* transaction, TableScanState& state) const;
    bool lookup(const common::ValueVector& srcNodeIDVector,
        const common::ValueVector& dstNodeIDVector, const common::ValueVector& relIDVector,
        const std::vector<common::column_id_t>& columnIDs,
        const std::vector<common::ValueVector*>& outputVectors,
        common::sel_t posInOutput = 0) const;

    void clear(MemoryManager&) override {
        localNodeGroup.reset();
        for (auto& index : directedIndices) {
            index.clear();
        }
        deletedRows.clear();
        liveColumnIDs.clear();
        nullVectors.clear();
    }
    bool isEmpty() const {
        DASSERT(directedIndices.size() >= 1);
        RUNTIME_CHECK(for (const auto& index
                           : directedIndices) {
            DASSERT(index.index.empty() == directedIndices[0].index.empty());
        });
        return directedIndices[0].isEmpty();
    }

    common::column_id_t getNumColumns() const { return localNodeGroup->getDataTypes().size(); }
    common::row_idx_t getNumTotalRows() override { return localNodeGroup->getNumRows(); }

    DirectedCSRIndex::index_t& getCSRIndex(common::RelDataDirection direction) {
        const auto directionIdx = common::RelDirectionUtils::relDirectionToKeyIdx(direction);
        DASSERT(directionIdx < directedIndices.size());
        return directedIndices[directionIdx].index;
    }
    NodeGroup& getLocalNodeGroup() const { return *localNodeGroup; }
    // Drops deleted rows from every list, so each list holds exactly its live rows.
    void removeDeletedRows();
    // Remaps any uncommitted node offsets (>= StorageConstants::MAX_NUM_ROWS_IN_TABLE) stored
    // in localNodeGroup's endpoint columns and in directedIndices' bound-node keys to their
    // newly assigned committed node offsets.
    void remapNodeOffsets(const std::function<common::offset_t(common::offset_t)>& remapSrc,
        const std::function<common::offset_t(common::offset_t)>& remapDst);

    static std::vector<common::column_id_t> rewriteLocalColumnIDs(
        common::RelDataDirection direction, const std::vector<common::column_id_t>& columnIDs);
    static common::column_id_t rewriteLocalColumnID(common::RelDataDirection direction,
        common::column_id_t columnID);

private:
    bool isDeleted(common::row_idx_t row) const {
        return row < deletedRows.size() && deletedRows[row];
    }
    void removeDeletedRows(LocalRelRows& list) const;

    // We don't duplicate local rel tuples. Tuples are stored same as node tuples.
    // Chunks stored in local rel table are organized as follows:
    // [srcNodeID, dstNodeID, relID, property1, property2, ...]
    // All local rel tuples are stored in a single node group, and they are indexed by src/dst
    // NodeID.
    std::vector<DirectedCSRIndex> directedIndices;
    std::unique_ptr<NodeGroup> localNodeGroup;
    // Marks, by local row, deleted rows that a list still holds. insert only appends rows and
    // delete_ never frees one, so a mark stays valid.
    std::vector<bool> deletedRows;
    // Storage column IDs of live rel properties in insertState.propertyVectors order (starting
    // with REL_ID_COLUMN_ID = 1). localNodeGroup's columns match RelTable's full storage layout
    // shifted by +1 (col 0 = src, col 1 = dst, col c+1 = storage col c for c >= 1).
    std::vector<common::column_id_t> liveColumnIDs;
    // Single-element NULL ValueVectors used to pad dropped/inactive storage column slots on insert.
    std::vector<std::unique_ptr<common::ValueVector>> nullVectors;
    MemoryManager& memoryManager;
};

} // namespace storage
} // namespace lbug
