#include "storage/table/rel_table_data.h"

#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/enums/rel_direction.h"
#include "common/types/types.h"
#include "main/client_context.h"
#include "storage/local_storage/local_storage.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/table/node_group.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"
#include "transaction/transaction_manager.h"

using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

PersistentVersionRecordHandler::PersistentVersionRecordHandler(RelTableData* relTableData,
    catalog::Catalog* ownerCatalog)
    : VersionRecordHandler(ownerCatalog), relTableData(relTableData) {}

void PersistentVersionRecordHandler::applyFuncToChunkedGroups(version_record_handler_op_t func,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows,
    transaction_t commitTS) const {
    if (nodeGroupIdx < relTableData->getNumNodeGroups()) {
        auto& nodeGroup = relTableData->getNodeGroupNoLock(nodeGroupIdx)->cast<CSRNodeGroup>();
        if (auto* persistentChunkedGroup = nodeGroup.getPersistentChunkedGroup()) {
            std::invoke(func, *persistentChunkedGroup, startRow, numRows, commitTS);
        }
    }
}

void PersistentVersionRecordHandler::rollbackInsert(main::ClientContext* context,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows) const {
    VersionRecordHandler::rollbackInsert(context, nodeGroupIdx, startRow, numRows);
    relTableData->rollbackGroupCollectionInsert(context, nodeGroupIdx, startRow, numRows, true);
}

void PersistentVersionRecordHandler::onCommittedChange() const {
    relTableData->getTable().bumpCommittedChangeEpoch();
}

InMemoryVersionRecordHandler::InMemoryVersionRecordHandler(RelTableData* relTableData,
    catalog::Catalog* ownerCatalog)
    : VersionRecordHandler(ownerCatalog), relTableData(relTableData) {}

void InMemoryVersionRecordHandler::applyFuncToChunkedGroups(version_record_handler_op_t func,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows,
    transaction_t commitTS) const {
    auto* nodeGroup = relTableData->getNodeGroupNoLock(nodeGroupIdx);
    nodeGroup->applyFuncToChunkedGroups(func, startRow, numRows, commitTS);
}

void InMemoryVersionRecordHandler::rollbackInsert(main::ClientContext* context,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows) const {
    VersionRecordHandler::rollbackInsert(context, nodeGroupIdx, startRow, numRows);
    relTableData->rollbackGroupCollectionInsert(context, nodeGroupIdx, startRow, numRows, false);
}

void InMemoryVersionRecordHandler::onCommittedChange() const {
    relTableData->getTable().bumpCommittedChangeEpoch();
}

RelTableData::RelTableData(FileHandle* dataFH, MemoryManager* mm, ShadowFile* shadowFile,
    const RelGroupCatalogEntry& relGroupEntry, const RelTableCatalogInfo& relTableInfo,
    Table& table, RelDataDirection direction, table_id_t nbrTableID, bool enableCompression)
    : table{table}, mm{mm}, shadowFile{shadowFile}, enableCompression{enableCompression},
      direction{direction}, multiplicity{relTableInfo.getMultiplicity(direction)},
      persistentVersionRecordHandler(this,
          table.getOwnerCatalogName().empty() ? nullptr : relGroupEntry.getOwningCatalog()),
      inMemoryVersionRecordHandler(this,
          table.getOwnerCatalogName().empty() ? nullptr : relGroupEntry.getOwningCatalog()) {
    initCSRHeaderColumns(dataFH);
    initPropertyColumns(relGroupEntry, nbrTableID, dataFH);
    // default to using the persistent version record handler
    // if we want to use the in-memory handler, we will explicitly pass it into
    // nodeGroups.pushInsertInfo()
    nodeGroups = std::make_unique<NodeGroupCollection>(*mm, getColumnTypes(), enableCompression,
        ResidencyState::ON_DISK, &persistentVersionRecordHandler);
}

void RelTableData::initCSRHeaderColumns(FileHandle* dataFH) {
    // No NULL values is allowed for the csr length and offset column.
    auto csrOffsetColumnName = StorageUtils::getColumnName("", StorageUtils::ColumnType::CSR_OFFSET,
        RelDirectionUtils::relDirectionToString(direction));
    csrHeaderColumns.offset = std::make_unique<Column>(csrOffsetColumnName, LogicalType::UINT64(),
        dataFH, mm, shadowFile, enableCompression, false /* requireNullColumn */);
    auto csrLengthColumnName = StorageUtils::getColumnName("", StorageUtils::ColumnType::CSR_LENGTH,
        RelDirectionUtils::relDirectionToString(direction));
    csrHeaderColumns.length = std::make_unique<Column>(csrLengthColumnName, LogicalType::UINT64(),
        dataFH, mm, shadowFile, enableCompression, false /* requireNullColumn */);
}

void RelTableData::initPropertyColumns(const RelGroupCatalogEntry& relGroupEntry,
    table_id_t nbrTableID, FileHandle* dataFH) {
    const auto maxColumnID = relGroupEntry.getMaxColumnID();
    columns.resize(maxColumnID + 1);
    auto nbrIDColName = StorageUtils::getColumnName("NBR_ID", StorageUtils::ColumnType::DEFAULT,
        RelDirectionUtils::relDirectionToString(direction));
    auto nbrIDColumn =
        std::make_unique<InternalIDColumn>(nbrIDColName, dataFH, mm, shadowFile, enableCompression);
    columns[NBR_ID_COLUMN_ID] = std::move(nbrIDColumn);
    for (auto& property : relGroupEntry.getProperties()) {
        const auto columnID = relGroupEntry.getColumnID(property.getName());
        const auto colName = StorageUtils::getColumnName(property.getName(),
            StorageUtils::ColumnType::DEFAULT, RelDirectionUtils::relDirectionToString(direction));
        columns[columnID] = ColumnFactory::createColumn(colName, property.getType().copy(), dataFH,
            mm, shadowFile, enableCompression);
    }
    // Set common tableID for nbrIDColumn and relIDColumn.
    columns[NBR_ID_COLUMN_ID]->cast<InternalIDColumn>().setCommonTableID(nbrTableID);
    columns[REL_ID_COLUMN_ID]->cast<InternalIDColumn>().setCommonTableID(table.getTableID());
}

bool RelTableData::update(Transaction* transaction, ValueVector& boundNodeIDVector,
    const ValueVector& relIDVector, column_id_t columnID, const ValueVector& dataVector) const {
    DASSERT(boundNodeIDVector.state->getSelVector().getSelSize() == 1);
    DASSERT(relIDVector.state->getSelVector().getSelSize() == 1);
    const auto boundNodePos = boundNodeIDVector.state->getSelVector()[0];
    const auto relIDPos = relIDVector.state->getSelVector()[0];
    if (boundNodeIDVector.isNull(boundNodePos) || relIDVector.isNull(relIDPos)) {
        return false;
    }
    const auto [source, rowIdx] = findMatchingRow(transaction, boundNodeIDVector, relIDVector);
    // A stale or uninitialized rel ID can point to a row that does not exist (e.g. an invalid
    // ID left over from a MERGE pattern lookup). Skip the update instead of corrupting memory.
    if (rowIdx == INVALID_ROW_IDX || source == CSRNodeGroupScanSource::NONE) {
        return false;
    }
    DASSERT(rowIdx != INVALID_ROW_IDX);
    const auto boundNodeOffset = boundNodeIDVector.getValue<nodeID_t>(boundNodePos).offset;
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(boundNodeOffset);
    if (nodeGroupIdx >= getNumNodeGroups()) {
        return false;
    }
    auto& csrNodeGroup = getNodeGroup(nodeGroupIdx)->cast<CSRNodeGroup>();
    csrNodeGroup.update(transaction, source, rowIdx, columnID, dataVector,
        getVersionRecordHandler(source));
    return true;
}

bool RelTableData::lookup(Transaction* transaction, ValueVector& boundNodeIDVector,
    const ValueVector& relIDVector, const std::vector<column_id_t>& columnIDs,
    const std::vector<ValueVector*>& outputVectors, sel_t posInOutput) const {
    DASSERT(columnIDs.size() == outputVectors.size());
    DASSERT(boundNodeIDVector.state->getSelVector().getSelSize() == 1);
    DASSERT(relIDVector.state->getSelVector().getSelSize() == 1);
    const auto boundNodePos = boundNodeIDVector.state->getSelVector()[0];
    const auto relIDPos = relIDVector.state->getSelVector()[0];
    if (boundNodeIDVector.isNull(boundNodePos) || relIDVector.isNull(relIDPos)) {
        return false;
    }
    const auto [source, rowIdx] = findMatchingRow(transaction, boundNodeIDVector, relIDVector);
    if (rowIdx == INVALID_ROW_IDX || source == CSRNodeGroupScanSource::NONE) {
        return false;
    }
    const auto boundNodeOffset = boundNodeIDVector.getValue<nodeID_t>(boundNodePos).offset;
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(boundNodeOffset);
    if (nodeGroupIdx >= getNumNodeGroups()) {
        return false;
    }
    std::vector<const Column*> cols;
    cols.reserve(columnIDs.size());
    {
        std::shared_lock lck{columnsMtx};
        for (const auto columnID : columnIDs) {
            if (columnID == INVALID_COLUMN_ID || columnID == ROW_IDX_COLUMN_ID) {
                cols.push_back(nullptr);
            } else {
                DASSERT(columnID < columns.size());
                cols.push_back(columns[columnID].get());
            }
        }
    }
    TableScanState scanState(columnIDs, std::move(cols));
    scanState.outputVectors = outputVectors;
    scanState.nodeGroupScanState = std::make_unique<NodeGroupScanState>(columnIDs.size());
    const auto& csrNodeGroup = getNodeGroup(nodeGroupIdx)->cast<CSRNodeGroup>();
    return csrNodeGroup.lookupRow(transaction, source, rowIdx, scanState,
        *scanState.nodeGroupScanState, posInOutput);
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
bool RelTableData::delete_(Transaction* transaction, ValueVector& boundNodeIDVector,
    const ValueVector& relIDVector,
    const std::function<void(const CSRNodeGroup&, CSRNodeGroupScanSource, row_idx_t)>&
        beforeDelete) {
    const auto boundNodePos = boundNodeIDVector.state->getSelVector()[0];
    const auto relIDPos = relIDVector.state->getSelVector()[0];
    if (boundNodeIDVector.isNull(boundNodePos) || relIDVector.isNull(relIDPos)) {
        return false;
    }
    const auto [source, rowIdx] = findMatchingRow(transaction, boundNodeIDVector, relIDVector);
    if (rowIdx == INVALID_ROW_IDX || source == CSRNodeGroupScanSource::NONE) {
        return false;
    }
    const auto boundNodeOffset = boundNodeIDVector.getValue<nodeID_t>(boundNodePos).offset;
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(boundNodeOffset);
    if (nodeGroupIdx >= getNumNodeGroups()) {
        return false;
    }
    auto& csrNodeGroup = getNodeGroup(nodeGroupIdx)->cast<CSRNodeGroup>();
    if (beforeDelete != nullptr) {
        beforeDelete(csrNodeGroup, source, rowIdx);
    }
    bool isDeleted = csrNodeGroup.delete_(transaction, source, rowIdx);
    if (isDeleted && transaction->shouldAppendToUndoBuffer()) {
        transaction->pushDeleteInfo(nodeGroupIdx, rowIdx, 1, getVersionRecordHandler(source));
    }
    return isDeleted;
}

void RelTableData::addColumn(TableAddColumnState& addColumnState, PageAllocator& pageAllocator) {
    auto& definition = addColumnState.propertyDefinition;
    auto column = ColumnFactory::createColumn(definition.getName(), definition.getType().copy(),
        pageAllocator.getDataFH(), mm, shadowFile, enableCompression);
    {
        std::unique_lock lck{columnsMtx};
        columns.push_back(std::move(column));
    }
    nodeGroups->addColumn(addColumnState, &pageAllocator);
}

std::pair<CSRNodeGroupScanSource, row_idx_t> RelTableData::findMatchingRow(Transaction* transaction,
    ValueVector& boundNodeIDVector, const ValueVector& relIDVector) const {
    DASSERT(boundNodeIDVector.state->getSelVector().getSelSize() == 1);
    DASSERT(relIDVector.state->getSelVector().getSelSize() == 1);
    const auto boundNodePos = boundNodeIDVector.state->getSelVector()[0];
    const auto relIDPos = relIDVector.state->getSelVector()[0];
    const auto boundNodeOffset = boundNodeIDVector.getValue<nodeID_t>(boundNodePos).offset;
    const auto relOffset = relIDVector.getValue<nodeID_t>(relIDPos).offset;
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(boundNodeOffset);
    if (nodeGroupIdx >= getNumNodeGroups()) {
        // The bound node's node group does not exist (e.g. the rel table is still empty), so
        // there cannot be a matching row.
        return {CSRNodeGroupScanSource::NONE, INVALID_ROW_IDX};
    }

    RelRowLookupCache::Entry* entry = nullptr;
    if (auto* cache = transaction->getRelRowLookupCache()) {
        entry = &cache->getEntry(rowLookupCacheID, boundNodeOffset, appendVersion.load());
        if (entry->shouldBuild()) {
            buildRowLookupEntry(transaction, boundNodeIDVector, nodeGroupIdx, *cache, *entry);
        }
        // A built entry holds every row the transaction could see when it was built; rows seen
        // since were appended, which reset the entry. So a miss needs no scan, and a hit only
        // needs a check that the row wasn't deleted since.
        if (entry->built) {
            const auto* row = entry->find(relOffset);
            if (row == nullptr ||
                getNodeGroup(nodeGroupIdx)
                    ->cast<CSRNodeGroup>()
                    .isCommittedRowDeleted(transaction, row->source, row->rowIdx)) {
                return {CSRNodeGroupScanSource::NONE, INVALID_ROW_IDX};
            }
            return {row->source, row->rowIdx};
        }
    }

    std::pair<CSRNodeGroupScanSource, row_idx_t> match{CSRNodeGroupScanSource::NONE,
        INVALID_ROW_IDX};
    uint64_t numRowsScanned = 0;
    scanCommittedRels(transaction, boundNodeIDVector, nodeGroupIdx,
        [&](offset_t scannedRelOffset, CSRNodeGroupScanSource source, auto readRowIdx) {
            numRowsScanned++;
            if (scannedRelOffset != relOffset) {
                return false;
            }
            match = {source, readRowIdx()};
            return true;
        });
    if (entry != nullptr) {
        entry->numLookups++;
        entry->numRowsScanned += numRowsScanned;
    }
    return match;
}

template<typename Visit>
void RelTableData::scanCommittedRels(Transaction* transaction, ValueVector& boundNodeIDVector,
    node_group_idx_t nodeGroupIdx, Visit visit) const {
    DataChunk scanChunk(1);
    // RelID output vector.
    scanChunk.insert(0, std::make_shared<ValueVector>(LogicalType::INTERNAL_ID()));
    std::vector columnIDs = {REL_ID_COLUMN_ID, ROW_IDX_COLUMN_ID};
    auto scanState = std::make_unique<RelTableScanState>(*mm, &boundNodeIDVector,
        std::vector{&scanChunk.getValueVectorMutable(0)}, scanChunk.state, true /*randomLookup*/);
    scanState->setToTable(transaction, &table, columnIDs, {}, direction);
    scanState->initState(transaction, getNodeGroup(nodeGroupIdx));
    const auto scannedIDVector = scanState->outputVectors[0];
    while (scanState->nodeGroup->scan(transaction, *scanState) != NODE_GROUP_SCAN_EMPTY_RESULT) {
        const auto source = scanState->nodeGroupScanState->cast<CSRNodeGroupScanState>().source;
        for (auto i = 0u; i < scanState->outState->getSelVector().getSelSize(); i++) {
            const auto pos = scanState->outState->getSelVector()[i];
            const auto readRowIdx = [&] {
                const auto rowIdxPos = scanState->rowIdxVector->state->getSelVector()[i];
                return scanState->rowIdxVector->getValue<row_idx_t>(rowIdxPos);
            };
            if (visit(scannedIDVector->getValue<internalID_t>(pos).offset, source, readRowIdx)) {
                return;
            }
        }
    }
}

void RelTableData::buildRowLookupEntry(Transaction* transaction, ValueVector& boundNodeIDVector,
    node_group_idx_t nodeGroupIdx, RelRowLookupCache& cache,
    RelRowLookupCache::Entry& entry) const {
    std::vector<RelRowLookupCache::Row> rows;
    scanCommittedRels(transaction, boundNodeIDVector, nodeGroupIdx,
        [&](offset_t relOffset, CSRNodeGroupScanSource source, auto readRowIdx) {
            if (rows.size() == RelRowLookupCache::MAX_NUM_CACHED_ROWS) {
                entry.tooLarge = true;
                return true;
            }
            rows.push_back({relOffset, readRowIdx(), source});
            return false;
        });
    if (!entry.tooLarge) {
        cache.setRows(entry, std::move(rows));
    }
}

bool RelTableData::checkIfNodeHasRels(Transaction* transaction,
    ValueVector* srcNodeIDVector) const {
    DASSERT(srcNodeIDVector->state->isFlat());
    const auto nodeIDPos = srcNodeIDVector->state->getSelVector()[0];
    const auto nodeOffset = srcNodeIDVector->getValue<nodeID_t>(nodeIDPos).offset;
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
    if (nodeGroupIdx >= getNumNodeGroups()) {
        return false;
    }
    DataChunk scanChunk(1);
    // RelID output vector.
    scanChunk.insert(0, std::make_shared<ValueVector>(LogicalType::INTERNAL_ID()));
    std::vector columnIDs = {REL_ID_COLUMN_ID};
    auto scanState = std::make_unique<RelTableScanState>(*mm, srcNodeIDVector,
        std::vector{&scanChunk.getValueVectorMutable(0)}, scanChunk.state, true /*randomLookup*/);
    scanState->setToTable(transaction, &table, columnIDs, {}, direction);
    scanState->initState(transaction, getNodeGroup(nodeGroupIdx));
    while (true) {
        const auto scanResult = scanState->nodeGroup->scan(transaction, *scanState);
        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
            break;
        }
        if (scanState->outState->getSelVector().getSelSize() > 0) {
            return true;
        }
    }
    return false;
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void RelTableData::pushInsertInfo(const Transaction* transaction, const CSRNodeGroup& nodeGroup,
    row_idx_t numRows_, CSRNodeGroupScanSource source) {
    // we shouldn't be appending directly to the to the persistent data
    // unless we are performing batch insert and the persistent chunked group is empty
    DASSERT(source != CSRNodeGroupScanSource::COMMITTED_PERSISTENT ||
            !nodeGroup.getPersistentChunkedGroup() ||
            nodeGroup.getPersistentChunkedGroup()->getNumRows() == 0);

    // Parallel COPY threads append here, so the version is atomic. The cache itself needs no
    // lock: it belongs to one transaction, whose SET, DELETE and MERGE operators run
    // single-threaded (isParallel() is false, which QueryProcessor::initTask applies to their
    // pipeline), as does WAL replay.
    appendVersion++;
    const auto [startRow, shouldIncrementNumRows] =
        (source == CSRNodeGroupScanSource::COMMITTED_PERSISTENT) ?
            std::make_pair(static_cast<row_idx_t>(0), false) :
            std::make_pair(nodeGroup.getNumRows(), true);

    nodeGroups->pushInsertInfo(transaction, nodeGroup.getNodeGroupIdx(), startRow, numRows_,
        getVersionRecordHandler(source), shouldIncrementNumRows);
}

void RelTableData::checkpoint(const std::vector<column_id_t>& columnIDs,
    PageAllocator& pageAllocator, const Transaction* snapshotTxn, transaction_t retentionHorizon,
    const std::vector<transaction_t>& openStartTSs) {
    std::vector<Column*> checkpointColumnPtrs;
    {
        std::unique_lock lck{columnsMtx};
        std::vector<std::unique_ptr<Column>> checkpointColumns;
        for (auto i = 0u; i < columnIDs.size(); i++) {
            const auto columnID = columnIDs[i];
            checkpointColumns.push_back(std::move(columns[columnID]));
        }
        columns = std::move(checkpointColumns);
        for (const auto& column : columns) {
            checkpointColumnPtrs.push_back(column.get());
        }
    }

    CSRNodeGroupCheckpointState state{columnIDs, std::move(checkpointColumnPtrs), pageAllocator, mm,
        csrHeaderColumns.offset.get(), csrHeaderColumns.length.get()};
    state.transaction = snapshotTxn;
    state.retentionHorizon = retentionHorizon;
    state.openStartTSs = openStartTSs;
    nodeGroups->checkpoint(*mm, state);
}

void RelTableData::serialize(Serializer& serializer) const {
    nodeGroups->serialize(serializer);
}

void RelTableData::deserialize(Deserializer& deSerializer, MemoryManager& memoryManager) {
    nodeGroups->deserialize(deSerializer, memoryManager);
}

const VersionRecordHandler* RelTableData::getVersionRecordHandler(
    CSRNodeGroupScanSource source) const {
    if (source == CSRNodeGroupScanSource::COMMITTED_PERSISTENT) {
        return &persistentVersionRecordHandler;
    } else {
        DASSERT(source == CSRNodeGroupScanSource::COMMITTED_IN_MEMORY);
        return &inMemoryVersionRecordHandler;
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void RelTableData::rollbackGroupCollectionInsert(main::ClientContext* context,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows, bool isPersistent) {
    if (nodeGroupIdx >= getNumNodeGroups()) {
        return;
    }
    // The persistent CSR header still addresses these slots until checkpoint rebuilds it.
    // Only in-memory appends can reclaim an owned suffix, after the same writer and tail
    // checks as node tables.
    if (!isPersistent && !TransactionManager::Get(*context)->hasMultipleActiveWriteTransactions() &&
        nodeGroups->rollbackInsert(nodeGroupIdx, startRow, numRows)) {
        return;
    }
    Transaction::Get(*context)->getLocalStorage()->retainOptimisticAllocations(
        table.getStorageManager(), *getNodeGroupNoLock(nodeGroupIdx));
}

void RelTableData::reclaimStorage(PageAllocator& pageAllocator) const {
    nodeGroups->reclaimStorage(pageAllocator);
}

bool RelTableData::vacuumInMemoryUpdates(transaction_t horizon) {
    return nodeGroups->vacuumInMemoryUpdates(horizon);
}

} // namespace storage
} // namespace lbug
