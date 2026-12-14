#pragma once

#include <mutex>
#include <vector>

#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/api.h"
#include "common/exception/runtime.h"
#include "common/mask.h"
#include "common/types/internal_id_util.h"
#include "storage/table/node_table.h"

namespace lbug {
namespace storage {

// Abstract class : State to track table scan
struct LBUG_API ColumnarNodeTableScanState : NodeTableScanState {
    bool initialized = false; // Track if this scan state has been initialized for scanning
    size_t totalRows = 0;
    bool scanCompleted = false; // Track if this scan state has finished reading

    ColumnarNodeTableScanState([[maybe_unused]] MemoryManager& mm,
        common::ValueVector* nodeIDVector, std::vector<common::ValueVector*> outputVectors,
        std::shared_ptr<common::DataChunkState> outChunkState)
        : NodeTableScanState{nodeIDVector, std::move(outputVectors), std::move(outChunkState)} {}
};

// Interface: Shared state to coordinate morsel assignment across parallel scan states
// batch - RowGroup for Parquet, RecordBatch for Arrow
struct LBUG_API ColumnarNodeTableScanSharedState {
    virtual ~ColumnarNodeTableScanSharedState() = default;

    virtual bool getNextMorsel(ColumnarNodeTableScanState* scanState) = 0;
};

// Abstract base class for columnar-format node tables (Icebug-Disk, Arrow, etc.)
// Exported for extensions providing columnar table storage (e.g. the lance extension).
class LBUG_API ColumnarNodeTableBase : public NodeTable {
public:
    ColumnarNodeTableBase(const StorageManager* storageManager,
        const catalog::NodeTableCatalogEntry* nodeTableEntry, MemoryManager* memoryManager,
        std::unique_ptr<ColumnarNodeTableScanSharedState> tableScanSharedState)
        : NodeTable{storageManager, nodeTableEntry, memoryManager},
          nodeTableCatalogEntry{nodeTableEntry},
          tableScanSharedState{std::move(tableScanSharedState)} {}

    virtual ~ColumnarNodeTableBase() = default;

    // Columnar tables don't support modifications
    void insert([[maybe_unused]] transaction::Transaction* transaction,
        [[maybe_unused]] TableInsertState& insertState) final {
        throw common::RuntimeException(
            "Cannot insert into " + getColumnarFormatName() + "-backed node table");
    }

    void update([[maybe_unused]] transaction::Transaction* transaction,
        [[maybe_unused]] TableUpdateState& updateState) final {
        throw common::RuntimeException(
            "Cannot update " + getColumnarFormatName() + "-backed node table");
    }

    bool tryUpdate(transaction::Transaction* transaction, TableUpdateState& updateState) final {
        update(transaction, updateState);
        return false;
    }

    bool delete_([[maybe_unused]] transaction::Transaction* transaction,
        [[maybe_unused]] TableDeleteState& deleteState) final {
        throw common::RuntimeException(
            "Cannot delete from " + getColumnarFormatName() + "-backed node table");
        return false;
    }

    common::row_idx_t getNumTotalRows(const transaction::Transaction* transaction) override;

    // The rows live outside the native node groups, so only the cardinality is known; column
    // statistics stay empty.
    TableStats getStats(const transaction::Transaction* transaction) const override;

protected:
    const catalog::NodeTableCatalogEntry* nodeTableCatalogEntry;
    mutable std::unique_ptr<ColumnarNodeTableScanSharedState> tableScanSharedState;

    // Template method pattern: subclasses implement format-specific operations
    virtual std::string getColumnarFormatName() const = 0;
    virtual common::node_group_idx_t getNumBatches(
        const transaction::Transaction* transaction) const = 0;
    virtual common::row_idx_t getTotalRowCount(
        const transaction::Transaction* transaction) const = 0;

public:
    ColumnarNodeTableScanSharedState* getTableScanSharedState() const {
        return tableScanSharedState.get();
    }
};

} // namespace storage
} // namespace lbug
