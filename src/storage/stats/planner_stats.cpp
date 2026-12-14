#include "storage/stats/planner_stats.h"

#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/constants.h"
#include "common/enums/extend_direction_util.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"

using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

static PlannerRelDirectionStats computeRelDirectionStats(RelTable& relTable,
    const Transaction* transaction, RelDataDirection direction) {
    const auto degrees = relTable.getDegreeSummary(transaction, direction);
    auto stats = PlannerRelDirectionStats{};
    stats.numRows = relTable.getNumTotalRows(transaction);
    stats.numActiveBoundNodes = degrees.numActiveBoundNodes;
    stats.maxDegree = degrees.maxDegree;
    stats.avgDegree = degrees.numActiveBoundNodes == 0 ?
                          0 :
                          static_cast<double>(degrees.totalDegree) / degrees.numActiveBoundNodes;
    stats.boundKeysUnique = degrees.maxDegree <= 1;
    return stats;
}

static const RelTableCatalogInfo& getRelTableInfo(const RelGroupCatalogEntry& relGroupEntry,
    table_id_t tableID) {
    for (const auto& relInfo : relGroupEntry.getRelEntryInfos()) {
        if (relInfo.oid == tableID) {
            return relInfo;
        }
    }
    UNREACHABLE_CODE;
}

static PlannerRelDirectionStats computeRelDirectionSchemaStats(RelTable& relTable,
    const Transaction* transaction, const RelTableCatalogInfo& relInfo,
    RelDataDirection direction) {
    auto stats = PlannerRelDirectionStats{};
    stats.numRows = relTable.getNumTotalRows(transaction);
    stats.boundKeysUnique = relInfo.getMultiplicity(direction) == RelMultiplicity::ONE;
    if (stats.boundKeysUnique) {
        stats.maxDegree = 1;
        stats.avgDegree = stats.numRows == 0 ? 0 : 1;
    }
    return stats;
}

static void appendIndexStats(PlannerTableStats& plannerStats, const Catalog& catalog,
    const Transaction* transaction, const TableCatalogEntry& tableEntry, table_id_t tableID) {
    for (const auto indexEntry : catalog.getIndexEntries(transaction, tableID)) {
        auto indexStats = PlannerIndexStats{};
        indexStats.indexType = indexEntry->getIndexType();
        indexStats.isPrimary = indexEntry->getIndexName() == InternalKeyword::ID;
        for (const auto propertyID : indexEntry->getPropertyIDs()) {
            indexStats.columnIDs.push_back(tableEntry.getColumnID(propertyID));
        }
        plannerStats.indexStats.push_back(std::move(indexStats));
    }
}

static Table* resolveStatsTable(StorageManager& storageManager, main::ClientContext* context,
    table_id_t tableID) {
    // Partition children resolve through their own StorageManager (phase-B per-partition files).
    return storageManager.containsTable(tableID) ?
               storageManager.getTable(tableID) :
               PartitionStorageRegistry::resolveNodeTableByID(context, tableID);
}

PlannerTableStats buildCommittedPlannerTableStats(StorageManager& storageManager,
    const Catalog& catalog, main::ClientContext* context, const TableCatalogEntry& tableEntry,
    table_id_t physicalTableID, PlannerStatsMode mode) {
    auto tableID = physicalTableID == INVALID_TABLE_ID ? tableEntry.getTableID() : physicalTableID;
    auto* table = resolveStatsTable(storageManager, context, tableID);
    // Use a lightweight committed-view transaction that carries `context` (needed by columnar
    // backends such as IcebugDisk and Lance to access VFS) with null localStorage so uncommitted
    // rows never leak into globally cached planner stats.
    const Transaction committedTxnObj(TransactionType::CHECKPOINT,
        Transaction::DUMMY_TRANSACTION_ID, Transaction::START_TRANSACTION_ID - 1, context);
    const auto* committedTxn = &committedTxnObj;
    auto plannerStats = PlannerTableStats{};
    plannerStats.tableID = tableID;
    plannerStats.tableType = tableEntry.getTableType();
    plannerStats.tableChangeEpoch = table->getCommittedChangeEpoch();
    plannerStats.catalogPlanVersion = catalog.getPlanVersion();
    switch (tableEntry.getTableType()) {
    case TableType::NODE: {
        plannerStats.storageStats = table->cast<NodeTable>().getStats(committedTxn);
    } break;
    case TableType::REL: {
        auto& relGroupEntry = tableEntry.constCast<RelGroupCatalogEntry>();
        auto* relTable = table->ptrCast<RelTable>();
        const auto& relInfo = getRelTableInfo(relGroupEntry, tableID);
        for (const auto direction : relGroupEntry.getRelDataDirections()) {
            const auto directionKey = RelDirectionUtils::relDirectionToKeyIdx(direction);
            if (mode != PlannerStatsMode::ANALYZE) {
                plannerStats.relDirectionStats[directionKey] =
                    computeRelDirectionSchemaStats(*relTable, committedTxn, relInfo, direction);
                continue;
            }
            try {
                plannerStats.relDirectionStats[directionKey] =
                    computeRelDirectionStats(*relTable, committedTxn, direction);
            } catch (const std::exception&) {
                // Degree data unavailable for this direction (e.g. single-direction
                // storage); fall back to schema stats rather than failing planning.
                plannerStats.relDirectionStats[directionKey] =
                    computeRelDirectionSchemaStats(*relTable, committedTxn, relInfo, direction);
            }
        }
    } break;
    default: {
        UNREACHABLE_CODE;
    }
    }
    appendIndexStats(plannerStats, catalog, committedTxn, tableEntry, tableID);
    return plannerStats;
}

void applyLocalPlannerTableStats(PlannerTableStats& plannerStats, StorageManager& storageManager,
    const Catalog& catalog, const Transaction* transaction, const TableCatalogEntry& tableEntry,
    table_id_t physicalTableID) {
    if (transaction == nullptr) {
        return;
    }
    auto tableID = physicalTableID == INVALID_TABLE_ID ? tableEntry.getTableID() : physicalTableID;
    if (transaction->getLocalStorage() != nullptr) {
        auto* table = resolveStatsTable(storageManager, transaction->getClientContext(), tableID);
        if (auto* localTable = transaction->getLocalStorage()->getLocalTable(*table)) {
            if (tableEntry.getTableType() == TableType::NODE) {
                if (plannerStats.storageStats.has_value()) {
                    const auto& localNodeTable = localTable->cast<LocalNodeTable>();
                    plannerStats.storageStats->merge(localNodeTable.getStorageColumnIDs(),
                        localNodeTable.getStats());
                }
            } else if (tableEntry.getTableType() == TableType::REL) {
                const auto numLocalRows = localTable->getNumTotalRows();
                if (numLocalRows > 0) {
                    for (auto& dirStats : plannerStats.relDirectionStats) {
                        if (dirStats.has_value()) {
                            dirStats->numRows += numLocalRows;
                            if (dirStats->boundKeysUnique && dirStats->avgDegree == 0) {
                                dirStats->avgDegree = 1;
                            }
                        }
                    }
                }
            }
        }
    }
    if (transaction->hasCatalogChanges()) {
        plannerStats.indexStats.clear();
        appendIndexStats(plannerStats, catalog, transaction, tableEntry, tableID);
    }
}

PlannerTableStats buildPlannerTableStats(StorageManager& storageManager, const Catalog& catalog,
    const Transaction* transaction, const TableCatalogEntry& tableEntry, table_id_t physicalTableID,
    PlannerStatsMode mode) {
    auto stats = buildCommittedPlannerTableStats(storageManager, catalog,
        transaction != nullptr ? transaction->getClientContext() : nullptr, tableEntry,
        physicalTableID, mode);
    applyLocalPlannerTableStats(stats, storageManager, catalog, transaction, tableEntry,
        physicalTableID);
    return stats;
}

std::vector<table_id_t> analyzePlannerStats(StorageManager& storageManager, const Catalog& catalog,
    const Transaction* transaction, const std::optional<std::string>& tableName) {
    std::vector<table_id_t> analyzedTables;
    auto* context = transaction != nullptr ? transaction->getClientContext() : nullptr;
    auto analyzeTable = [&](const TableCatalogEntry& tableEntry) {
        if (tableEntry.getType() == CatalogEntryType::FOREIGN_TABLE_ENTRY) {
            return;
        }
        const bool isCommittedTable = tableEntry.getTimestamp() < Transaction::START_TRANSACTION_ID;
        if (tableEntry.getTableType() == TableType::REL) {
            auto& relGroupEntry = tableEntry.constCast<RelGroupCatalogEntry>();
            for (const auto& relInfo : relGroupEntry.getRelEntryInfos()) {
                if (isCommittedTable) {
                    storageManager.setCachedPlannerTableStats(buildCommittedPlannerTableStats(
                        storageManager, catalog, context, tableEntry, relInfo.oid));
                }
                analyzedTables.push_back(relInfo.oid);
            }
            return;
        }
        if (isCommittedTable) {
            storageManager.setCachedPlannerTableStats(
                buildCommittedPlannerTableStats(storageManager, catalog, context, tableEntry));
        }
        analyzedTables.push_back(tableEntry.getTableID());
    };
    if (tableName.has_value()) {
        analyzeTable(*catalog.getTableCatalogEntry(transaction, tableName.value(), false));
        return analyzedTables;
    }
    for (const auto tableEntry : catalog.getTableEntries(transaction, false /* useInternal */)) {
        analyzeTable(*tableEntry);
    }
    return analyzedTables;
}

} // namespace storage
} // namespace lbug
