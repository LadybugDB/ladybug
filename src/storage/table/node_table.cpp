#include "storage/table/node_table.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <typeinfo>
#include <unordered_set>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/cast.h"
#include "common/exception/catalog.h"
#include "common/exception/message.h"
#include "common/exception/runtime.h"
#include "common/task_system/progress_bar.h"
#include "common/type_utils.h"
#include "common/types/types.h"
#include "main/client_context.h"
#include "main/database.h"
#include "storage/index/art_index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/local_storage/local_table.h"
#include "storage/predicate/constant_predicate.h"
#include "storage/storage_manager.h"
#include "storage/unique_constraint_checker.h"
#include "storage/wal/local_wal.h"
#include "transaction/transaction.h"
#include "transaction/transaction_context.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::transaction;
using namespace lbug::evaluator;

namespace lbug {
namespace storage {
namespace {
bool isSecondaryArtIndex(const Index& index) {
    return index.getIndexInfo().indexType == ArtPrimaryKeyIndex::getIndexType().typeName &&
           !index.getIndexInfo().isPrimary;
}

// Whether index maintenance for an update must run AFTER the new value has been written to
// the node table. The HNSW index re-scans the updated node's embedding from the node table
// during re-insertion (see OnDiskHNSWIndex), so it must observe the NEW value. All other
// index kinds (e.g. FTS, which re-tokenizes the OLD document from the node table while
// deleting its entries) must run before the write. We key on the serialized index type
// name to avoid extending the extension-facing Index API.
// A secondary ART index also changes after the write, once it has passed the write-write
// conflict check, because a rollback restores it from its undo log.
bool updatesAfterTableWrite(const Index& index) {
    return index.getIndexInfo().indexType == "HNSW" || isSecondaryArtIndex(index);
}

// Indexes with needCommitInsert() == false (e.g. FTSIndex) normally run insert() directly during
// NodeTable::insert(), where newly inserted rows carry disjoint uncommitted offsets
// (>= MAX_NUM_ROWS_IN_TABLE). In auto-commit and WAL recovery no query can observe the index before
// commit, so deferring insert() to NodeTable::commit() lets the index see only final committed
// offsets. In manual transactions we still run insert() eagerly so in-transaction queries see the
// uncommitted row, then delete the temporary local-offset entry and re-insert at the committed
// offset during NodeTable::commit().
bool shouldDeferDirectInsertIndex(const Transaction* transaction) {
    if (transaction == nullptr) {
        return false;
    }
    if (transaction->isRecovery()) {
        return true;
    }
    auto* context = transaction->getClientContext();
    return context != nullptr &&
           transaction::TransactionContext::Get(*context)->isAutoTransaction();
}
} // namespace

NodeTableVersionRecordHandler::NodeTableVersionRecordHandler(NodeTable* table,
    catalog::Catalog* ownerCatalog)
    : VersionRecordHandler(ownerCatalog), table(table) {}

void NodeTableVersionRecordHandler::applyFuncToChunkedGroups(version_record_handler_op_t func,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows,
    transaction_t commitTS) const {
    table->getNodeGroupNoLock(nodeGroupIdx)
        ->applyFuncToChunkedGroups(func, startRow, numRows, commitTS);
    if (commitTS != INVALID_TRANSACTION) {
        table->onCommittedVersionChange(commitTS);
    }
}

void NodeTableVersionRecordHandler::rollbackInsert(main::ClientContext* context,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows) const {
    table->rollbackPKIndexInsert(context, startRow, numRows, nodeGroupIdx);

    // the only case where a node group would be empty (and potentially removed before) is if an
    // exception occurred while adding its first chunk
    DASSERT(nodeGroupIdx < table->getNumNodeGroups() || startRow == 0);
    if (nodeGroupIdx < table->getNumNodeGroups()) {
        VersionRecordHandler::rollbackInsert(context, nodeGroupIdx, startRow, numRows);
        // An active COPY may hold a group pointer. Even as the sole writer, truncate only if
        // the collection confirms this range is still the physical tail under its lock.
        if (TransactionManager::Get(*context)->hasMultipleActiveWriteTransactions() ||
            !table->rollbackGroupCollectionInsert(nodeGroupIdx, startRow, numRows)) {
            Transaction::Get(*context)->getLocalStorage()->retainOptimisticAllocations(
                table->getStorageManager(), *table->getNodeGroupNoLock(nodeGroupIdx));
        }
    }
}

void NodeTableVersionRecordHandler::onCommittedChange() const {
    table->bumpCommittedChangeEpoch();
}

NodeGroupScanResult NodeTableScanState::scanNext(Transaction* transaction, offset_t startOffset,
    offset_t numNodes) {
    DASSERT(columns.size() == outputVectors.size());
    if (source == TableScanSource::NONE) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    auto nodeGroupStartOffset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
    const auto tableID = table->getTableID();
    if (source == TableScanSource::UNCOMMITTED) {
        nodeGroupStartOffset = transaction->getUncommittedOffset(*table, nodeGroupStartOffset);
    }
    auto startOffsetInGroup = startOffset - nodeGroupStartOffset;
    const NodeGroupScanResult scanResult =
        nodeGroup->scan(transaction, *this, startOffsetInGroup, numNodes);
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return scanResult;
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector->setValue(i,
            nodeID_t{nodeGroupStartOffset + scanResult.startRow + i, tableID});
    }
    return scanResult;
}

std::unique_ptr<NodeTableScanState> IndexScanHelper::initScanState(const Transaction* transaction,
    DataChunk& dataChunk) {
    std::vector<ValueVector*> outVectors;
    for (auto& vector : dataChunk.valueVectors) {
        outVectors.push_back(vector.get());
    }
    auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, dataChunk.state);
    scanState->setToTable(transaction, table, index->getIndexInfo().columnIDs, {});
    return scanState;
}

namespace {

struct UncommittedDirectIndexCommitter final : IndexScanHelper {
    UncommittedDirectIndexCommitter(row_idx_t startNodeOffset, row_idx_t localStartOffset,
        bool deleteLocalFirst, NodeTable* table, Index* index, visible_func isVisible)
        : IndexScanHelper(table, index), startNodeOffset(startNodeOffset),
          localStartOffset(localStartOffset), deleteLocalFirst(deleteLocalFirst),
          nodeIDVector(LogicalType::INTERNAL_ID()), localNodeIDVector(LogicalType::INTERNAL_ID()),
          isVisible(std::move(isVisible)) {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override {
        auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
        nodeIDVector.setState(dataChunk.state);
        localNodeIDVector.setState(dataChunk.state);
        scanState->source = TableScanSource::UNCOMMITTED;
        return scanState;
    }

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override {
        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
            return false;
        }
        auto* transaction = transaction::Transaction::Get(*context);
        for (auto i = 0u; i < scanResult.numRows; i++) {
            nodeIDVector.setValue(i, nodeID_t{startNodeOffset + i, table->getTableID()});
            localNodeIDVector.setValue(i, nodeID_t{localStartOffset + i, table->getTableID()});
        }
        if (deleteLocalFirst) {
            if (!deleteState) {
                deleteState =
                    index->initDeleteState(transaction, MemoryManager::Get(*context), isVisible);
            }
            index->delete_(transaction, localNodeIDVector, *deleteState);
        }
        if (!insertState) {
            insertState = index->initInsertState(context, isVisible);
        }
        index->insert(transaction, nodeIDVector, scannedVectors, *insertState);
        startNodeOffset += scanResult.numRows;
        localStartOffset += scanResult.numRows;
        return true;
    }

    row_idx_t startNodeOffset;
    row_idx_t localStartOffset;
    bool deleteLocalFirst;
    ValueVector nodeIDVector;
    ValueVector localNodeIDVector;
    visible_func isVisible;
    std::unique_ptr<Index::InsertState> insertState;
    std::unique_ptr<Index::DeleteState> deleteState;
};

struct UncommittedIndexInserter final : IndexScanHelper {
    UncommittedIndexInserter(row_idx_t startNodeOffset, NodeTable* table, Index* index,
        visible_func isVisible)
        : IndexScanHelper(table, index), startNodeOffset(startNodeOffset),
          nodeIDVector(LogicalType::INTERNAL_ID()), isVisible(std::move(isVisible)) {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    row_idx_t startNodeOffset;
    ValueVector nodeIDVector;
    visible_func isVisible;
    std::unique_ptr<Index::InsertState> insertState;
};

struct RollbackPKDeleter final : IndexScanHelper {
    RollbackPKDeleter(row_idx_t startNodeOffset, row_idx_t numRows, NodeTable* table,
        Index* pkIndex)
        : IndexScanHelper(table, pkIndex), startNodeOffset(startNodeOffset), numRows(numRows),
          semiMask(SemiMaskUtil::createMask(startNodeOffset + numRows)) {
        semiMask->maskRange(startNodeOffset, startNodeOffset + numRows);
        semiMask->enable();
    }

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    row_idx_t startNodeOffset;
    row_idx_t numRows;
    std::unique_ptr<SemiMask> semiMask;
};

struct CommittedIndexInserter final : IndexScanHelper {
    CommittedIndexInserter(NodeTable* table, Index* index, visible_func isVisible)
        : IndexScanHelper(table, index), nodeIDVector(LogicalType::INTERNAL_ID()),
          isVisible(std::move(isVisible)) {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    ValueVector nodeIDVector;
    visible_func isVisible;
    std::unique_ptr<Index::InsertState> insertState;
};

std::unique_ptr<NodeTableScanState> UncommittedIndexInserter::initScanState(
    const Transaction* transaction, DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    nodeIDVector.setState(dataChunk.state);
    scanState->source = TableScanSource::UNCOMMITTED;
    return scanState;
}

bool UncommittedIndexInserter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector.setValue(i, nodeID_t{startNodeOffset + i, table->getTableID()});
    }
    if (!insertState) {
        insertState = index->initInsertState(context, isVisible);
    }
    index->commitInsert(transaction::Transaction::Get(*context), nodeIDVector, {scannedVectors},
        *insertState);
    startNodeOffset += scanResult.numRows;
    return true;
}

std::unique_ptr<NodeTableScanState> CommittedIndexInserter::initScanState(
    const Transaction* transaction, DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    nodeIDVector.setState(dataChunk.state);
    scanState->source = TableScanSource::COMMITTED;
    return scanState;
}

bool CommittedIndexInserter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    const auto startOffset =
        StorageUtils::getStartOffsetOfNodeGroup(currentNodeGroupIdx) + scanResult.startRow;
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector.setValue(i, nodeID_t{startOffset + i, table->getTableID()});
    }
    if (!insertState) {
        insertState = index->initInsertState(context, isVisible);
    }
    index->commitInsert(transaction::Transaction::Get(*context), nodeIDVector, {scannedVectors},
        *insertState);
    return true;
}

std::unique_ptr<NodeTableScanState> RollbackPKDeleter::initScanState(const Transaction* transaction,
    DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    scanState->source = TableScanSource::COMMITTED;
    scanState->semiMask = semiMask.get();
    return scanState;
}

bool RollbackPKDeleter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    DASSERT(scannedVectors.size() == 1);
    auto& scannedVector = *scannedVectors[0];
    // gh-1650: a failed COPY/INSERT may have appended rows whose keys duplicate existing
    // rows. Those duplicate keys were never inserted (insert returned false), so blindly
    // discarding every scanned key removes the pre-existing row's index entry. Only drop
    // a key when its indexed offset lies inside the rolled-back range.
    auto* transaction = transaction::Transaction::Get(*context);
    const auto endOffset = startNodeOffset + numRows;
    for (auto i = 0u; i < scannedVector.state->getSelVector().getSelSize(); i++) {
        const auto pos = scannedVector.state->getSelVector()[i];
        if (scannedVector.isNull(pos)) {
            continue;
        }
        offset_t indexedOffset = INVALID_OFFSET;
        const auto found = index->lookupPrimaryKey(transaction, &scannedVector, pos, indexedOffset,
            [start = startNodeOffset, endOffset](
                offset_t offset) { return offset >= start && offset < endOffset; });
        if (!found) {
            continue;
        }
        index->discardPrimaryKeyOffset(&scannedVector, pos, indexedOffset);
    }
    return true;
}
} // namespace

void NodeTableScanState::setToTable(const Transaction* transaction, Table* table_,
    std::vector<column_id_t> columnIDs_, std::vector<ColumnPredicateSet> columnPredicateSets_,
    RelDataDirection) {
    TableScanState::setToTable(transaction, table_, columnIDs_, std::move(columnPredicateSets_));
    columns.resize(columnIDs.size());
    for (auto i = 0u; i < columnIDs.size(); i++) {
        if (const auto columnID = columnIDs[i];
            columnID == INVALID_COLUMN_ID || columnID == ROW_IDX_COLUMN_ID) {
            columns[i] = nullptr;
        } else {
            columns[i] = &table->cast<NodeTable>().getColumn(columnID);
        }
    }
}

bool NodeTableScanState::scanNext(Transaction* transaction) {
    if (source == TableScanSource::NONE) {
        return false;
    }
    DASSERT(columns.size() == outputVectors.size());
    const NodeGroupScanResult scanResult = nodeGroup->scan(transaction, *this);
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    auto nodeGroupStartOffset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
    const auto tableID = table->getTableID();
    if (source == TableScanSource::UNCOMMITTED) {
        nodeGroupStartOffset = transaction->getUncommittedOffset(*table, nodeGroupStartOffset);
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        auto& nodeID = nodeIDVector->getValue<nodeID_t>(i);
        nodeID.tableID = tableID;
        nodeID.offset = nodeGroupStartOffset + scanResult.startRow + i;
    }
    return true;
}

NodeTable::NodeTable(const StorageManager* storageManager,
    const NodeTableCatalogEntry* nodeTableEntry, MemoryManager* mm)
    : Table{nodeTableEntry, storageManager, mm},
      pkColumnID{nodeTableEntry->getColumnID(nodeTableEntry->getPrimaryKeyName())},
      versionRecordHandler(this, nodeTableEntry->getOwningCatalogName().empty() ?
                                     nullptr :
                                     nodeTableEntry->getOwningCatalog()) {
    auto* dataFH = storageManager->getDataFH();
    auto& pageAllocator = *dataFH->getPageManager();
    columns.resize(nodeTableEntry->getNextColumnID());
    for (auto& property : nodeTableEntry->getProperties()) {
        const auto columnID = nodeTableEntry->getColumnID(property.getName());
        const auto columnName =
            StorageUtils::getColumnName(property.getName(), StorageUtils::ColumnType::DEFAULT, "");
        columns[columnID] = ColumnFactory::createColumn(columnName, property.getType().copy(),
            dataFH, mm, shadowFile, enableCompression);
    }
    auto& pkDefinition = nodeTableEntry->getPrimaryKeyDefinition();
    DASSERT(pkColumnID != INVALID_COLUMN_ID);
    auto hashIndexType = PrimaryKeyIndex::getIndexType();
    IndexInfo indexInfo{PrimaryKeyIndex::DEFAULT_NAME, hashIndexType.typeName, tableID,
        {pkColumnID}, {pkDefinition.getType().getPhysicalType()},
        hashIndexType.constraintType == IndexConstraintType::PRIMARY,
        hashIndexType.definitionType == IndexDefinitionType::BUILTIN};
    if (storageManager->defaultHashIndexEnabled()) {
        auto holder = std::make_shared<IndexHolder>(PrimaryKeyIndex::createNewIndex(indexInfo,
            storageManager->isInMemory(), *mm, pageAllocator, shadowFile));
        auto& registry = const_cast<StorageManager*>(storageManager)->getIndexRegistry();
        const auto syntheticOID = registry.allocateSyntheticTableIndexOID();
        registry.registerTableIndex(syntheticOID, holder);
        indexes.push_back(ManagedIndex{syntheticOID, std::move(holder)});
    }
    // A checkpoint pinned by a reader can retain dropped column slots. Empty tables have
    // no chunk metadata to restore their types from, so use an unused INT64 slot there.
    std::vector<LogicalType> columnTypes;
    for (auto columnID = 0u; columnID < columns.size(); ++columnID) {
        if (!columns[columnID]) {
            columns[columnID] =
                ColumnFactory::createColumn(std::format("__retained_dropped_{}", columnID),
                    LogicalType::INT64(), dataFH, mm, shadowFile, enableCompression);
        }
        columnTypes.push_back(columns[columnID]->getDataType().copy());
    }
    nodeGroups = std::make_unique<NodeGroupCollection>(*mm, columnTypes, enableCompression,
        storageManager->getDataFH() ? ResidencyState::ON_DISK : ResidencyState::IN_MEMORY,
        &versionRecordHandler);
}

NodeTable::~NodeTable() {
    if (storageManager != nullptr) {
        auto& registry = const_cast<StorageManager*>(storageManager)->getIndexRegistry();
        std::unique_lock lck{indexesMtx};
        for (const auto& managed : indexes) {
            if (managed.dropCommitTS == INVALID_TRANSACTION && managed.oid != INVALID_OID) {
                registry.removeTableIndex(managed.oid);
            }
        }
    }
}

static bool isLatestCommittedView(const Transaction* txn) {
    return txn == nullptr || txn->isDummy() ||
           (txn->getType() == TransactionType::CHECKPOINT &&
               txn->getStartTS() == Transaction::DUMMY_START_TIMESTAMP);
}

bool NodeTable::isManagedIndexVisible(const ManagedIndex& m, const Transaction* transaction) {
    if (isLatestCommittedView(transaction)) {
        return m.createCommitTS != INVALID_TRANSACTION && m.dropCommitTS == INVALID_TRANSACTION;
    }
    const bool createdVisible =
        (m.createdByTxnID != 0 && m.createdByTxnID == transaction->getID()) ||
        (m.createCommitTS != INVALID_TRANSACTION && m.createCommitTS <= transaction->getStartTS());
    if (!createdVisible) {
        return false;
    }
    const bool droppedVisible =
        (m.droppedByTxnID != INVALID_TRANSACTION && m.droppedByTxnID == transaction->getID()) ||
        (m.dropCommitTS != INVALID_TRANSACTION && m.dropCommitTS <= transaction->getStartTS());
    return !droppedVisible;
}

row_idx_t NodeTable::getNumTotalRows(const Transaction* transaction) {
    auto numLocalRows = 0u;
    if (transaction && transaction->getLocalStorage()) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
            numLocalRows = localTable->getNumTotalRows();
        }
    }
    return numLocalRows + nodeGroups->getNumTotalRows();
}

void NodeTable::initScanState(Transaction* transaction, TableScanState& scanState, bool) const {
    auto& nodeScanState = scanState.cast<NodeTableScanState>();
    NodeGroup* nodeGroup = nullptr;
    switch (nodeScanState.source) {
    case TableScanSource::COMMITTED: {
        nodeGroup = nodeGroups->getNodeGroup(nodeScanState.nodeGroupIdx);
    } break;
    case TableScanSource::UNCOMMITTED: {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        // An UNCOMMITTED morsel without a local table means a stale scan shared state
        // survived from an earlier (committed) write transaction (see
        // https://github.com/LadybugDB/ladybug/issues/1030). Throw instead of
        // dereferencing null.
        if (localTable == nullptr) {
            throw common::RuntimeException(
                "Node table scan reached uncommitted data that is no longer available. "
                "The scan state is stale; please retry the query.");
        }
        const auto& localNodeTable = localTable->cast<LocalNodeTable>();
        nodeGroup = localNodeTable.getNodeGroup(nodeScanState.nodeGroupIdx);
        DASSERT(nodeGroup);
    } break;
    case TableScanSource::NONE: {
        nodeScanState.nodeGroup = nullptr;
        return;
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
    nodeScanState.initState(transaction, nodeGroup);
}

void NodeTable::initScanState(Transaction* transaction, TableScanState& scanState,
    [[maybe_unused]] table_id_t tableID, offset_t startOffset) const {
    if (const auto localRowIdx = transaction->tryGetLocalRowIdx(*this, startOffset)) {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(*localRowIdx);
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        if (localTable == nullptr ||
            nodeGroupIdx >= localTable->cast<LocalNodeTable>().getNumNodeGroups()) {
            scanState.source = TableScanSource::NONE;
            scanState.nodeGroupIdx = INVALID_NODE_GROUP_IDX;
        } else {
            scanState.source = TableScanSource::UNCOMMITTED;
            scanState.nodeGroupIdx = nodeGroupIdx;
        }
    } else {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(startOffset);
        if (nodeGroupIdx >= nodeGroups->getNumNodeGroups()) {
            scanState.source = TableScanSource::NONE;
            scanState.nodeGroupIdx = INVALID_NODE_GROUP_IDX;
        } else {
            scanState.source = TableScanSource::COMMITTED;
            scanState.nodeGroupIdx = nodeGroupIdx;
        }
    }
    initScanState(transaction, scanState);
}

bool NodeTable::scanInternal(Transaction* transaction, TableScanState& scanState) {
    scanState.resetOutVectors();
    return scanState.scanNext(transaction);
}

template<bool lock>
bool NodeTable::lookup(const Transaction* transaction, const TableScanState& scanState) const {
    DASSERT(scanState.nodeIDVector->state->getSelVector().getSelSize() == 1);
    const auto nodeIDPos = scanState.nodeIDVector->state->getSelVector()[0];
    if (scanState.nodeIDVector->isNull(nodeIDPos)) {
        return false;
    }
    const auto nodeOffset = scanState.nodeIDVector->readNodeOffset(nodeIDPos);
    const offset_t rowIdxInGroup =
        transaction->tryGetLocalRowIdx(*this, nodeOffset).value_or(nodeOffset) -
        StorageUtils::getStartOffsetOfNodeGroup(scanState.nodeGroupIdx);
    scanState.rowIdxVector->setValue<row_idx_t>(nodeIDPos, rowIdxInGroup);
    return scanState.nodeGroup->lookup(transaction, scanState);
}

template bool NodeTable::lookup<true>(const Transaction* transaction,
    const TableScanState& scanState) const;
template bool NodeTable::lookup<false>(const Transaction* transaction,
    const TableScanState& scanState) const;

template<bool lock>
bool NodeTable::lookupMultiple(Transaction* transaction, TableScanState& scanState) const {
    const auto numRowsToRead = scanState.nodeIDVector->state->getSelSize();
    const auto& selVector = scanState.nodeIDVector->state->getSelVector();
    sel_t numRowsRead = 0;
    sel_t runStart = 0;
    bool hasRun = false;
    auto flushRun = [&](sel_t runEnd) {
        if (hasRun && runStart < runEnd) {
            numRowsRead +=
                scanState.nodeGroup->lookupRange(transaction, scanState, runStart, runEnd);
        }
        hasRun = false;
    };
    for (sel_t i = 0; i < numRowsToRead; i++) {
        const auto nodeIDPos = selVector[i];
        if (scanState.nodeIDVector->isNull(nodeIDPos)) {
            flushRun(i);
            continue;
        }
        const auto nodeOffset = scanState.nodeIDVector->readNodeOffset(nodeIDPos);
        const auto localRowIdx = transaction->tryGetLocalRowIdx(*this, nodeOffset);
        const auto source = localRowIdx ? TableScanSource::UNCOMMITTED : TableScanSource::COMMITTED;
        const auto rowIdx = localRowIdx.value_or(nodeOffset);
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(rowIdx);
        const offset_t rowIdxInGroup =
            rowIdx - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        if (scanState.source != source || scanState.nodeGroupIdx != nodeGroupIdx) {
            flushRun(i);
            scanState.source = source;
            scanState.nodeGroupIdx = nodeGroupIdx;
            initScanState(transaction, scanState);
        }
        if (!hasRun) {
            runStart = i;
            hasRun = true;
        }
        scanState.rowIdxVector->setValue<row_idx_t>(nodeIDPos, rowIdxInGroup);
    }
    flushRun(numRowsToRead);
    return numRowsRead == numRowsToRead;
}

template bool NodeTable::lookupMultiple<true>(Transaction* transaction,
    TableScanState& scanState) const;
template bool NodeTable::lookupMultiple<false>(Transaction* transaction,
    TableScanState& scanState) const;

offset_t NodeTable::validateUniquenessConstraint(const Transaction* transaction,
    const std::vector<ValueVector*>& propertyVectors) const {
    const auto pkVector = propertyVectors[pkColumnID];
    DASSERT(pkVector->state->getSelVector().getSelSize() == 1);
    const auto pkVectorPos = pkVector->state->getSelVector()[0];
    if (offset_t offset = INVALID_OFFSET;
        lookupPK(transaction, propertyVectors[pkColumnID], pkVectorPos, offset)) {
        return offset;
    }
    if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
        return localTable->cast<LocalNodeTable>().validateUniquenessConstraint(transaction,
            *pkVector);
    }
    return INVALID_OFFSET;
}

void NodeTable::validatePkNotExists(const Transaction* transaction, ValueVector* pkVector) const {
    offset_t dummyOffset = INVALID_OFFSET;
    auto& selVector = pkVector->state->getSelVector();
    DASSERT(selVector.getSelSize() == 1);
    if (pkVector->isNull(selVector[0])) {
        throw RuntimeException(ExceptionMessage::nullPKException());
    }
    if (lookupPK(transaction, pkVector, selVector[0], dummyOffset)) {
        throw RuntimeException(
            ExceptionMessage::duplicatePKException(pkVector->getAsValue(selVector[0])->toString()));
    }
}

void NodeTable::initInsertState(main::ClientContext* context, TableInsertState& insertState) {
    auto& nodeInsertState = insertState.cast<NodeTableInsertState>();
    auto* transaction = transaction::Transaction::Get(*context);
    nodeInsertState.indexHolders = getVisibleIndexHolders(transaction);
    nodeInsertState.indexInsertStates.resize(nodeInsertState.indexHolders.size());
    for (auto i = 0u; i < nodeInsertState.indexHolders.size(); i++) {
        auto& indexHolder = *nodeInsertState.indexHolders[i];
        // Skip unloaded (orphaned) index holders — e.g. after a WAL-replayed DROP INDEX that
        // could not reach the storage layer, the holder survives without its index object.
        // Dereferencing it here would segfault on the next insert; see insert().
        if (!indexHolder.isLoaded()) {
            nodeInsertState.indexInsertStates[i] = nullptr;
            continue;
        }
        const auto index = indexHolder.getIndex();
        nodeInsertState.indexInsertStates[i] =
            index->initInsertState(context, [&](offset_t offset) {
                return isVisible(transaction::Transaction::Get(*context), offset);
            });
    }
}

void NodeTable::insert(Transaction* transaction, TableInsertState& insertState) {
    const auto& nodeInsertState = insertState.cast<NodeTableInsertState>();
    auto& nodeIDSelVector = nodeInsertState.nodeIDVector.state->getSelVector();
    DASSERT(nodeInsertState.propertyVectors[0]->state->getSelVector().getSelSize() == 1);
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    if (nodeInsertState.nodeIDVector.isNull(nodeIDSelVector[0])) {
        return;
    }
    UniqueConstraintChecker::checkInsert(transaction->getClientContext(), this,
        nodeInsertState.propertyVectors, nullptr, nullptr);
    const auto localTable = transaction->getLocalStorage()->getOrCreateLocalTable(*this);
    // Checked before anything changes, so that both errors leave no local state behind.
    const auto& localNodeTable = localTable->cast<LocalNodeTable>();
    localNodeTable.checkPropertyVectors(nodeInsertState.propertyVectors);
    for (const auto& indexHolder : nodeInsertState.indexHolders) {
        if (indexHolder->isLoaded()) {
            localNodeTable.checkColumns(indexHolder->getIndex()->getIndexInfo().columnIDs);
        }
    }
    validatePkNotExists(transaction, const_cast<ValueVector*>(&nodeInsertState.pkVector));
    localTable->insert(transaction, insertState);
    UniqueConstraintChecker::recordInsert(transaction->getClientContext(), this,
        nodeInsertState.propertyVectors, nullptr, nullptr);
    // The local table appended the property vectors as its columns, in order.
    const bool deferDirectInsert = shouldDeferDirectInsertIndex(transaction);
    for (auto i = 0u; i < nodeInsertState.indexHolders.size(); i++) {
        // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
        // and index->insert() would segfault. Such a holder has no catalog entry, so no
        // index maintenance is expected.
        if (!nodeInsertState.indexHolders[i]->isLoaded()) {
            continue;
        }
        auto index = nodeInsertState.indexHolders[i]->getIndex();
        if (deferDirectInsert && !index->needCommitInsert()) {
            continue;
        }
        std::vector<ValueVector*> indexedPropertyVectors;
        for (const auto columnID : index->getIndexInfo().columnIDs) {
            indexedPropertyVectors.push_back(
                insertState.propertyVectors[localNodeTable.getPropertyVectorIdx(columnID)]);
        }
        index->insert(transaction, nodeInsertState.nodeIDVector, indexedPropertyVectors,
            *nodeInsertState.indexInsertStates[i]);
    }
    if (insertState.logToWAL && transaction->shouldLogToWAL()) {
        DASSERT(transaction->isWriteTransaction());
        auto& wal = transaction->getLocalWAL();
        wal.logTableInsertion(getOwnerCatalogName(), tableID, TableType::NODE,
            nodeInsertState.nodeIDVector.state->getSelVector().getSelSize(),
            insertState.propertyVectors);
    }
    setHasChanges();
}

void NodeTable::initUpdateState(main::ClientContext* context, TableUpdateState& updateState) const {
    auto& nodeUpdateState = updateState.cast<NodeTableUpdateState>();
    auto* transaction = transaction::Transaction::Get(*context);
    nodeUpdateState.indexHolders = getVisibleIndexHolders(transaction);
    nodeUpdateState.indexUpdateState.resize(nodeUpdateState.indexHolders.size());
    for (auto i = 0u; i < nodeUpdateState.indexHolders.size(); i++) {
        auto& indexHolder = *nodeUpdateState.indexHolders[i];
        // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
        // and index->isPrimary() would segfault.
        if (!indexHolder.isLoaded()) {
            nodeUpdateState.indexUpdateState[i] = nullptr;
            continue;
        }
        auto index = indexHolder.getIndex();
        if (index->isPrimary() || !index->isBuiltOnColumn(nodeUpdateState.columnID)) {
            nodeUpdateState.indexUpdateState[i] = nullptr;
            continue;
        }
        nodeUpdateState.indexUpdateState[i] =
            index->initUpdateState(context, nodeUpdateState.columnID, [&](offset_t offset) {
                return isVisible(transaction::Transaction::Get(*context), offset);
            });
    }
}

static bool isVectorValueBitEqual(const ValueVector& lhs, sel_t lhsPos, const ValueVector& rhs,
    sel_t rhsPos) {
    const bool lhsNull = lhs.isNull(lhsPos);
    const bool rhsNull = rhs.isNull(rhsPos);
    if (lhsNull || rhsNull) {
        return lhsNull == rhsNull;
    }
    switch (lhs.dataType.getPhysicalType()) {
    case PhysicalTypeID::STRING: {
        const auto& a = lhs.getValue<string_t>(lhsPos);
        const auto& b = rhs.getValue<string_t>(rhsPos);
        return a.len == b.len && (a.len == 0 || std::memcmp(a.getData(), b.getData(), a.len) == 0);
    }
    case PhysicalTypeID::BOOL:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::INT128:
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::INTERVAL:
    case PhysicalTypeID::INTERNAL_ID: {
        const auto numBytes = lhs.getNumBytesPerValue();
        return std::memcmp(lhs.getData() + lhsPos * numBytes, rhs.getData() + rhsPos * numBytes,
                   numBytes) == 0;
    }
    case PhysicalTypeID::LIST:
    case PhysicalTypeID::ARRAY:
    case PhysicalTypeID::STRUCT: {
        return *lhs.getAsValue(lhsPos) == *rhs.getAsValue(rhsPos);
    }
    default:
        return false;
    }
}

bool NodeTable::isNoOpUpdate(Transaction* transaction, offset_t nodeOffset, column_id_t columnID,
    const ValueVector& propertyVector) const {
    LogicalType columnType;
    {
        std::shared_lock schemaLock{schemaMtx};
        if (columnID >= columns.size()) {
            return false;
        }
        columnType = columns[columnID]->getDataType().copy();
    }
    if (propertyVector.dataType.getPhysicalType() != columnType.getPhysicalType()) {
        return false;
    }
    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
    if (nodeGroupIdx >= nodeGroups->getNumNodeGroups()) {
        return false;
    }
    const auto rowIdxInGroup = nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
    // Preserve write-write conflict detection: if another active/newer transaction updated this
    // row, fall through to UpdateInfo::update() so the conflict exception is still raised.
    if (nodeGroups->getNodeGroup(nodeGroupIdx)
            ->hasUpdateConflict(transaction, rowIdxInGroup, columnID)) {
        return false;
    }
    auto singleState = DataChunkState::getSingleValueDataChunkState();
    ValueVector nodeIDVec(LogicalType::INTERNAL_ID(), memoryManager, singleState);
    nodeIDVec.setValue<nodeID_t>(0, nodeID_t{nodeOffset, tableID});
    ValueVector currentVal(std::move(columnType), memoryManager, singleState);
    NodeTableScanState scanState(&nodeIDVec, {&currentVal}, singleState);
    scanState.setToTable(transaction, const_cast<NodeTable*>(this), {columnID}, {});
    scanState.source = TableScanSource::COMMITTED;
    scanState.nodeGroupIdx = nodeGroupIdx;
    initScanState(transaction, scanState);
    if (!lookup<true>(transaction, scanState)) {
        return false;
    }
    const auto newPos = propertyVector.state->getSelVector()[0];
    return isVectorValueBitEqual(currentVal, 0, propertyVector, newPos);
}

void NodeTable::update(Transaction* transaction, TableUpdateState& updateState) {
    tryUpdate(transaction, updateState);
}

bool NodeTable::tryUpdate(Transaction* transaction, TableUpdateState& updateState) {
    // NOTE: We assume all inputs are flattened now. This is to simplify the implementation.
    // We should optimize this to take unflattened input later.
    auto& nodeUpdateState = updateState.constCast<NodeTableUpdateState>();
    DASSERT(nodeUpdateState.nodeIDVector.state->getSelVector().getSelSize() == 1 &&
            nodeUpdateState.propertyVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeUpdateState.nodeIDVector.state->getSelVector()[0];
    if (nodeUpdateState.nodeIDVector.isNull(pos)) {
        return false;
    }
    if (nodeUpdateState.columnID == pkColumnID) {
        throw RuntimeException("Cannot update pk.");
    }
    const auto nodeOffset = nodeUpdateState.nodeIDVector.readNodeOffset(pos);
    if (!isVisible(transaction, nodeOffset)) {
        return false;
    }
    // Skip no-op updates on committed rows (direct self-assignment, computed equal values,
    // literal/parameter equal values, MERGE ON MATCH SET, etc.) so unchanged properties do not
    // dirty UpdateInfo, log WAL records, or trigger checkpoint segment rewrites (see #1751).
    if (!transaction->isUnCommitted(*this, nodeOffset) &&
        transaction->getType() != TransactionType::DUMMY &&
        isNoOpUpdate(transaction, nodeOffset, nodeUpdateState.columnID,
            nodeUpdateState.propertyVector)) {
        return true;
    }
    if (!transaction->isRecovery() && transaction->getLocalStorage() != nullptr) {
        transaction->getLocalStorage()->registerTableWriter(*this);
    }
    const auto isUncommitted = transaction->isUnCommitted(*this, nodeOffset);
    const bool skipDeferredDirectIndex = isUncommitted && shouldDeferDirectInsertIndex(transaction);
    // A secondary ART index takes the transaction's own rows only at commit; lookups read them
    // from the local table until then. Commit-deferred indexes (e.g. HNSW) also take uncommitted
    // rows only at commit, scanning the local table's final values.
    // Indexes that need to read the OLD value from the node table (e.g. FTS re-tokenizing the
    // document being deleted) must be updated before the row is written.
    for (auto i = 0u; i < nodeUpdateState.indexHolders.size(); i++) {
        // Skip unloaded (orphaned) index holders; see initUpdateState().
        if (!nodeUpdateState.indexHolders[i]->isLoaded()) {
            continue;
        }
        auto index = nodeUpdateState.indexHolders[i]->getIndex();
        if (!nodeUpdateState.needToUpdateIndex(i) || updatesAfterTableWrite(*index) ||
            (isUncommitted && index->needCommitInsert()) ||
            (skipDeferredDirectIndex && !index->needCommitInsert())) {
            continue;
        }
        index->update(transaction, nodeUpdateState.nodeIDVector, nodeUpdateState.propertyVector,
            *nodeUpdateState.indexUpdateState[i]);
    }
    // Indexes that re-scan the node table to observe the NEW value during update (e.g. HNSW)
    // must be updated after the row is written.
    if (transaction->isUnCommitted(*this, nodeOffset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        DASSERT(localTable);
        localTable->update(&DUMMY_TRANSACTION, updateState);
    } else {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
        const auto rowIdxInGroup =
            nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        nodeGroups->getNodeGroup(nodeGroupIdx)
            ->update(transaction, rowIdxInGroup, nodeUpdateState.columnID,
                nodeUpdateState.propertyVector, &versionRecordHandler);
    }
    for (auto i = 0u; i < nodeUpdateState.indexHolders.size(); i++) {
        // Skip unloaded (orphaned) index holders; see initUpdateState().
        if (!nodeUpdateState.indexHolders[i]->isLoaded()) {
            continue;
        }
        auto index = nodeUpdateState.indexHolders[i]->getIndex();
        // Uncommitted rows are inserted into commit-deferred indexes (e.g. HNSW) at commit time
        // from the local table's final values. Updating them here would index the temporary
        // local offset (>= MAX_NUM_ROWS_IN_TABLE) before the commit scan inserts the committed
        // row. Secondary ART indexes are handled the same way by their commit delta.
        if (!nodeUpdateState.needToUpdateIndex(i) || !updatesAfterTableWrite(*index) ||
            (isUncommitted && (isSecondaryArtIndex(*index) || index->needCommitInsert()))) {
            continue;
        }
        index->update(transaction, nodeUpdateState.nodeIDVector, nodeUpdateState.propertyVector,
            *nodeUpdateState.indexUpdateState[i]);
    }
    if (updateState.logToWAL && transaction->shouldLogToWAL()) {
        DASSERT(transaction->isWriteTransaction());
        auto& wal = transaction->getLocalWAL();
        wal.logNodeUpdate(getOwnerCatalogName(), tableID, nodeUpdateState.columnID, nodeOffset,
            &nodeUpdateState.propertyVector);
    }
    setHasChanges();
    return true;
}

bool NodeTable::delete_(Transaction* transaction, TableDeleteState& deleteState) {
    const auto& nodeDeleteState = dynamic_cast_checked<NodeTableDeleteState&>(deleteState);
    DASSERT(nodeDeleteState.nodeIDVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeDeleteState.nodeIDVector.state->getSelVector()[0];
    if (nodeDeleteState.nodeIDVector.isNull(pos)) {
        return false;
    }
    bool isDeleted = false;
    const auto nodeOffset = nodeDeleteState.nodeIDVector.readNodeOffset(pos);
    if (!transaction->isRecovery() && transaction->getLocalStorage() != nullptr) {
        transaction->getLocalStorage()->registerTableWriter(*this);
    }
    UniqueConstraintChecker::PendingDeleteKeys pendingConstraintDelete;
    if (nodeDeleteState.updateConstraintIndexes) {
        pendingConstraintDelete = UniqueConstraintChecker::prepareNodeDelete(
            transaction->getClientContext(), this, nodeOffset, nodeDeleteState.constraintHelper);
    }
    const auto skipArt = transaction->isUnCommitted(*this, nodeOffset);
    const bool skipDeferredDirectIndex = skipArt && shouldDeferDirectInsertIndex(transaction);
    const auto visibleHolders = getVisibleIndexHolders(transaction);
    // Secondary ART indexes change after the table write, as in update().
    auto deleteFromIndexes = [&](bool secondaryArt) {
        for (const auto& indexHolder : visibleHolders) {
            // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
            // and delete_() would segfault. See insert().
            if (!indexHolder->isLoaded() ||
                isSecondaryArtIndex(*indexHolder->getIndex()) != secondaryArt) {
                continue;
            }
            if (skipDeferredDirectIndex && !indexHolder->needCommitInsert()) {
                continue;
            }
            auto indexDeleteState = indexHolder->getIndex()->initDeleteState(transaction,
                memoryManager, getVisibleFunc(transaction));
            indexHolder->getIndex()->delete_(transaction, nodeDeleteState.nodeIDVector,
                *indexDeleteState);
        }
    };
    deleteFromIndexes(false);

    if (transaction->isUnCommitted(*this, nodeOffset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        isDeleted = localTable->delete_(&DUMMY_TRANSACTION, deleteState);
    } else {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
        const auto rowIdxInGroup =
            nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        isDeleted = nodeGroups->getNodeGroup(nodeGroupIdx)->delete_(transaction, rowIdxInGroup);
        if (transaction->shouldAppendToUndoBuffer()) {
            transaction->pushDeleteInfo(nodeGroupIdx, rowIdxInGroup, 1, &versionRecordHandler);
        }
    }
    if (isDeleted && !skipArt) {
        deleteFromIndexes(true);
    }
    if (isDeleted) {
        if (!transaction->isUnCommitted(*this, nodeOffset)) {
            if (auto* pkIndex = tryGetPKIndex(transaction)) {
                pkIndex->markMayHaveDeadEntries();
            }
        }
        UniqueConstraintChecker::commitPreparedDelete(transaction->getClientContext(),
            std::move(pendingConstraintDelete));
        setHasChanges();
        if (deleteState.logToWAL && transaction->shouldLogToWAL()) {
            DASSERT(transaction->isWriteTransaction());
            auto& wal = transaction->getLocalWAL();
            wal.logNodeDeletion(getOwnerCatalogName(), tableID, nodeOffset,
                &nodeDeleteState.pkVector);
        }
    }
    return isDeleted;
}

void NodeTable::addColumn(Transaction* transaction, TableAddColumnState& addColumnState,
    PageAllocator& pageAllocator) {
    auto& definition = addColumnState.propertyDefinition;
    auto column = ColumnFactory::createColumn(definition.getName(), definition.getType().copy(),
        pageAllocator.getDataFH(), memoryManager, shadowFile, enableCompression);
    column_id_t newColID = INVALID_COLUMN_ID;
    {
        std::unique_lock schemaLck{schemaMtx};
        newColID = static_cast<column_id_t>(columns.size());
        columns.push_back(std::move(column));
    }
    nodeGroups->addColumn(addColumnState, &pageAllocator);
    if (addColumnState.columnID < newColID) {
        // A prior rolled-back ADD left an inactive storage column at addColumnState.columnID
        // that no committed transaction can reference. Move the freshly populated column into
        // that catalog slot on both committed and local storage so catalog ID == storage slot
        // everywhere (reads, updates, stats, commits, and checkpoints).
        nodeGroups->swapColumns(addColumnState.columnID, newColID);
        std::unique_lock schemaLck{schemaMtx};
        std::swap(columns[addColumnState.columnID], columns[newColID]);
    }
    LocalTable* localTable = nullptr;
    if (transaction->getLocalStorage()) {
        localTable = transaction->getLocalStorage()->getLocalTable(*this);
    }
    if (localTable) {
        localTable->addColumn(addColumnState);
    }
    setHasChanges();
}

std::pair<offset_t, offset_t> NodeTable::appendToLastNodeGroup(Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, InMemChunkedNodeGroup& chunkedGroup,
    PageAllocator& pageAllocator) {
    setHasChanges();
    auto res = nodeGroups->appendToLastNodeGroupAndFlushWhenFull(transaction, columnIDs,
        chunkedGroup, pageAllocator);
    if (transaction != nullptr) {
        transaction->markUncommittedNodeCopy(this);
        if (res.second > 0) {
            transaction->recordUncommittedNodeCopy(this, versionRecordHandler.getOwnerCatalog(),
                res.first, res.second);
        }
    }
    invalidateInMemPKIndex();
    return res;
}

DataChunk NodeTable::constructDataChunkForColumns(const std::vector<column_id_t>& columnIDs) const {
    std::vector<LogicalType> types;
    std::shared_lock lck{schemaMtx};
    for (const auto& columnID : columnIDs) {
        DASSERT(columnID < columns.size());
        types.push_back(columns[columnID]->getDataType().copy());
    }
    return constructDataChunk(memoryManager, std::move(types));
}

namespace {

template<typename T>
struct PKSetTraits {
    using Stored = T;
    struct Hash {
        size_t operator()(const T& value) const { return HashIndexUtils::hash(value); }
    };
    struct Equal {
        bool operator()(const T& a, const T& b) const { return HashIndexUtils::keysEqual(a, b); }
    };
    using Set = std::unordered_set<Stored, Hash, Equal>;

    static T extract(const ValueVector* vector, uint64_t pos) { return vector->getValue<T>(pos); }
    static void insert(Set& set, const T& value) { set.insert(value); }
};

template<>
struct PKSetTraits<string_t> {
    using Stored = std::string;
    struct Hash {
        using is_transparent = void;
        size_t operator()(std::string_view value) const { return HashIndexUtils::hash(value); }
        size_t operator()(const std::string& value) const {
            return HashIndexUtils::hash(std::string_view{value});
        }
    };
    struct Equal {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const { return a == b; }
    };
    using Set = std::unordered_set<Stored, Hash, Equal>;

    static std::string_view extract(const ValueVector* vector, uint64_t pos) {
        return vector->getValue<string_t>(pos).getAsStringView();
    }
    static void insert(Set& set, std::string_view value) { set.emplace(value); }
};

void coalesceCopyRanges(std::vector<UncommittedNodeCopyRange>& ranges) {
    if (ranges.size() <= 1) {
        return;
    }
    std::sort(ranges.begin(), ranges.end(),
        [](const auto& a, const auto& b) { return a.startOffset < b.startOffset; });
    size_t writeIdx = 0;
    for (size_t i = 1; i < ranges.size(); ++i) {
        auto& cur = ranges[writeIdx];
        const auto& next = ranges[i];
        if (next.startOffset <= cur.startOffset + cur.numRows) {
            const auto end =
                std::max(cur.startOffset + cur.numRows, next.startOffset + next.numRows);
            cur.numRows = end - cur.startOffset;
        } else {
            ranges[++writeIdx] = next;
        }
    }
    ranges.resize(writeIdx + 1);
}

bool isOffsetInSortedRanges(const std::vector<UncommittedNodeCopyRange>& ranges, offset_t offset) {
    if (ranges.empty()) {
        return false;
    }
    auto it = std::upper_bound(ranges.begin(), ranges.end(), offset,
        [](offset_t off, const auto& r) { return off < r.startOffset; });
    if (it == ranges.begin()) {
        return false;
    }
    --it;
    return offset < it->startOffset + it->numRows;
}

} // namespace

void NodeTable::validatePrimaryKeysBeforeCommit(const Transaction& transaction,
    LocalNodeTable* localNodeTable,
    std::vector<UncommittedNodeCopyRange> uncommittedCopyRanges) const {
    const bool hasLocalRows = localNodeTable != nullptr && localNodeTable->getNumTotalRows() > 0;
    const bool hasCopyRows = !uncommittedCopyRanges.empty();
    if (transaction.isRecovery() || transaction.getCommitTS() == INVALID_TRANSACTION ||
        (!hasLocalRows && !hasCopyRows)) {
        return;
    }
    // If no commit landed between this transaction's snapshot and its own commit, its insert
    // checks already covered every committed row. Otherwise re-check against the latest state.
    if (transaction.getCommitTS() <= transaction.getStartTS() + 1) {
        return;
    }
    coalesceCopyRanges(uncommittedCopyRanges);

    // The view sees every earlier committed row (up to commitTS - 1) plus this transaction's own
    // deletes (and its uncommitted COPY appends in nodeGroups, which are excluded via
    // uncommittedCopyRanges). Using commitTS - 1 ensures any in-memory PK index reused or built
    // here never claims to cover this transaction's upcoming commitTS.
    Transaction committedView(TransactionType::WRITE, transaction.getID(),
        transaction.getCommitTS() - 1, transaction.getClientContext());

    auto forEachLocalPK = [&](auto&& onKey) {
        if (!hasLocalRows) {
            return;
        }
        auto dataChunk = constructDataChunkForColumns({pkColumnID});
        std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
        auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, dataChunk.state);
        scanState->source = TableScanSource::UNCOMMITTED;
        scanState->setToTable(&transaction, const_cast<NodeTable*>(this), {pkColumnID}, {});
        auto& localGroups = localNodeTable->getNodeGroups();
        for (node_group_idx_t groupIdx = 0; groupIdx < localGroups.getNumNodeGroups(); ++groupIdx) {
            auto* nodeGroup = localGroups.getNodeGroupNoLock(groupIdx);
            if (nodeGroup->getNumChunkedGroups() == 0) {
                continue;
            }
            scanState->nodeGroup = nodeGroup;
            scanState->nodeGroupIdx = groupIdx;
            nodeGroup->initializeScanState(&transaction, *scanState);
            while (true) {
                scanState->resetOutVectors();
                const auto scanResult = nodeGroup->scan(&transaction, *scanState);
                if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                    break;
                }
                auto* pkVector = scanState->outputVectors[0];
                const auto& selVector = pkVector->state->getSelVector();
                for (auto i = 0u; i < selVector.getSelSize(); ++i) {
                    const auto pos = selVector[i];
                    if (pkVector->isNull(pos)) {
                        throw RuntimeException(ExceptionMessage::nullPKException());
                    }
                    onKey(pkVector, pos);
                }
            }
        }
    };

    auto forEachCopyPK = [&](auto&& onKey) {
        if (!hasCopyRows) {
            return;
        }
        auto dataChunk = constructDataChunkForColumns({pkColumnID});
        std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
        auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, dataChunk.state);
        scanState->source = TableScanSource::COMMITTED;
        scanState->setToTable(&transaction, const_cast<NodeTable*>(this), {pkColumnID}, {});
        for (const auto& range : uncommittedCopyRanges) {
            offset_t curOffset = range.startOffset;
            const offset_t endOffset = range.startOffset + range.numRows;
            while (curOffset < endOffset) {
                const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(curOffset);
                const auto groupStartOffset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
                const auto groupEndOffset = groupStartOffset + StorageConfig::NODE_GROUP_SIZE;
                const auto sliceEnd = std::min(endOffset, groupEndOffset);
                const auto pinnedGroup = nodeGroups->getNodeGroupShared(nodeGroupIdx);
                if (pinnedGroup != nullptr && pinnedGroup->getNumChunkedGroups() > 0) {
                    scanState->nodeGroup = pinnedGroup.get();
                    scanState->nodeGroupIdx = nodeGroupIdx;
                    scanState->scanStartRowInGroup = curOffset - groupStartOffset;
                    scanState->scanEndRowInGroup = sliceEnd - groupStartOffset;
                    pinnedGroup->initializeScanState(&transaction, *scanState);
                    while (true) {
                        scanState->resetOutVectors();
                        const auto scanResult = pinnedGroup->scan(&transaction, *scanState);
                        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                            break;
                        }
                        auto* pkVector = scanState->outputVectors[0];
                        const auto& selVector = pkVector->state->getSelVector();
                        for (auto i = 0u; i < selVector.getSelSize(); ++i) {
                            const auto pos = selVector[i];
                            if (pkVector->isNull(pos)) {
                                throw RuntimeException(ExceptionMessage::nullPKException());
                            }
                            onKey(pkVector, pos);
                        }
                    }
                }
                curOffset = sliceEnd;
            }
        }
    };

    // Do not publish an ephemeral validation index into the shared inMemPKIndex cache: if this
    // transaction is committing COPY rows (or later aborts), a cache entry built from the
    // pre-publication snapshot would miss this transaction's COPY rows.
    const auto target = getPKLookupTarget(&committedView, false /* allowPublishInMemPKIndex */);
    if (target.pkIndex != nullptr || target.inMemPKIndex != nullptr) {
        ShadowFile::PairedReadScope pairedReadScope{target.pairedReadShadowFile};
        if (hasLocalRows) {
            forEachLocalPK([&](ValueVector* pkVector, uint64_t pos) {
                offset_t existingOffset = INVALID_OFFSET;
                if (lookupPKWithTarget(&committedView, target, pkVector, pos, existingOffset)) {
                    throw RuntimeException(ExceptionMessage::duplicatePKException(
                        pkVector->getAsValue(pos)->toString()));
                }
            });
        }
        if (hasCopyRows) {
            auto isCommittedOtherRow = [&](offset_t offset) {
                return !isOffsetInSortedRanges(uncommittedCopyRanges, offset) &&
                       isRowVisible(&committedView, offset, &target,
                           true /* missingRowIsCorruptIndex */);
            };
            forEachCopyPK([&](ValueVector* pkVector, uint64_t pos) {
                offset_t existingOffset = INVALID_OFFSET;
                const bool found = target.pkIndex != nullptr ?
                                       target.pkIndex->lookupPrimaryKey(&committedView, pkVector,
                                           pos, existingOffset, isCommittedOtherRow) :
                                       target.inMemPKIndex->lookup(pkVector, pos, existingOffset,
                                           isCommittedOtherRow);
                if (found) {
                    throw RuntimeException(ExceptionMessage::duplicatePKException(
                        pkVector->getAsValue(pos)->toString()));
                }
            });
        }
        return;
    }

    // Index-less fallback: hash-join staged keys against committed rows in a single pass
    // (O(N + M) time, O(min(N, M)) memory) instead of scanning committed groups per staged row.
    auto forEachCommittedOtherPK = [&](auto&& onKey) {
        auto dataChunk = constructDataChunkForColumns({pkColumnID});
        std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
        auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, dataChunk.state);
        scanState->source = TableScanSource::COMMITTED;
        scanState->setToTable(&committedView, const_cast<NodeTable*>(this), {pkColumnID}, {});
        const auto numNodeGroups = nodeGroups->getNumNodeGroups();
        for (node_group_idx_t groupIdx = 0; groupIdx < numNodeGroups; ++groupIdx) {
            const auto pinnedGroup = nodeGroups->getNodeGroupShared(groupIdx);
            if (pinnedGroup == nullptr) {
                break;
            }
            if (pinnedGroup->getNumChunkedGroups() == 0) {
                continue;
            }
            scanState->nodeGroup = pinnedGroup.get();
            scanState->nodeGroupIdx = groupIdx;
            pinnedGroup->initializeScanState(&committedView, *scanState);
            while (true) {
                scanState->resetOutVectors();
                const auto scanResult = pinnedGroup->scan(&committedView, *scanState);
                if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                    break;
                }
                auto* pkVector = scanState->outputVectors[0];
                const auto& selVector = pkVector->state->getSelVector();
                const auto baseOffset =
                    StorageUtils::getStartOffsetOfNodeGroup(groupIdx) + scanResult.startRow;
                for (auto i = 0u; i < selVector.getSelSize(); ++i) {
                    const auto pos = selVector[i];
                    if (pkVector->isNull(pos)) {
                        continue;
                    }
                    if (isOffsetInSortedRanges(uncommittedCopyRanges, baseOffset + pos)) {
                        continue;
                    }
                    onKey(pkVector, pos);
                }
            }
        }
    };

    offset_t numCopyRows = 0;
    for (const auto& range : uncommittedCopyRanges) {
        numCopyRows += range.numRows;
    }
    const offset_t numLocalRows = hasLocalRows ? localNodeTable->getNumTotalRows() : 0;
    const offset_t numStagedRows = numLocalRows + numCopyRows;
    const offset_t totalGroupRows = nodeGroups->getNumTotalRows();
    const offset_t numOtherRows = totalGroupRows > numCopyRows ? totalGroupRows - numCopyRows : 0;

    const auto pkPhysicalType = getColumn(pkColumnID).getDataType().getPhysicalType();
    TypeUtils::visit(
        pkPhysicalType,
        [&]<IndexHashable T>(T) {
            using Traits = PKSetTraits<T>;
            if (numStagedRows <= numOtherRows) {
                typename Traits::Set stagedKeys;
                stagedKeys.reserve(numStagedRows);
                auto collectStaged = [&](ValueVector* pkVector, uint64_t pos) {
                    const auto key = Traits::extract(pkVector, pos);
                    if (stagedKeys.contains(key)) {
                        throw RuntimeException(ExceptionMessage::duplicatePKException(
                            pkVector->getAsValue(pos)->toString()));
                    }
                    Traits::insert(stagedKeys, key);
                };
                forEachLocalPK(collectStaged);
                forEachCopyPK(collectStaged);
                if (stagedKeys.empty()) {
                    return;
                }
                forEachCommittedOtherPK([&](ValueVector* pkVector, uint64_t pos) {
                    if (stagedKeys.contains(Traits::extract(pkVector, pos))) {
                        throw RuntimeException(ExceptionMessage::duplicatePKException(
                            pkVector->getAsValue(pos)->toString()));
                    }
                });
            } else {
                typename Traits::Set committedKeys;
                committedKeys.reserve(numOtherRows);
                if (numOtherRows > 0) {
                    forEachCommittedOtherPK([&](ValueVector* pkVector, uint64_t pos) {
                        Traits::insert(committedKeys, Traits::extract(pkVector, pos));
                    });
                }
                if (hasLocalRows) {
                    forEachLocalPK([&](ValueVector* pkVector, uint64_t pos) {
                        const auto key = Traits::extract(pkVector, pos);
                        if (committedKeys.contains(key)) {
                            throw RuntimeException(ExceptionMessage::duplicatePKException(
                                pkVector->getAsValue(pos)->toString()));
                        }
                        if (hasCopyRows) {
                            Traits::insert(committedKeys, key);
                        }
                    });
                }
                if (hasCopyRows) {
                    forEachCopyPK([&](ValueVector* pkVector, uint64_t pos) {
                        if (committedKeys.contains(Traits::extract(pkVector, pos))) {
                            throw RuntimeException(ExceptionMessage::duplicatePKException(
                                pkVector->getAsValue(pos)->toString()));
                        }
                    });
                }
            }
        },
        [&](auto) { UNREACHABLE_CODE; });
}

void NodeTable::commit(main::ClientContext* context, TableCatalogEntry* tableEntry,
    LocalTable* localTable) {
    const auto startNodeOffset = nodeGroups->getNumTotalRows();
    auto& localNodeTable = localTable->cast<LocalNodeTable>();

    auto transaction = transaction::Transaction::Get(*context);
    transaction->getLocalStorage()->recordCommittedNodeStartOffset(getOwnerCatalogName(), tableID,
        startNodeOffset);
    // 1. Append all tuples from local storage to nodeGroups regardless of deleted or not.
    // Note: We cannot simply remove all deleted tuples in local node table, as they may have
    // connected local rels. Directly removing them will cause shift of committed node offset,
    // leading to an inconsistent result with connected rels.
    nodeGroups->append(transaction, localNodeTable.getStorageColumnIDs(),
        localNodeTable.getNodeGroups());
    // 2. Set deleted flag for tuples that are deleted in local storage.
    row_idx_t numLocalRows = 0u;
    for (auto localNodeGroupIdx = 0u; localNodeGroupIdx < localNodeTable.getNumNodeGroups();
         localNodeGroupIdx++) {
        const auto localNodeGroup = localNodeTable.getNodeGroup(localNodeGroupIdx);
        if (localNodeGroup->hasDeletions(transaction)) {
            // TODO(Guodong): Assume local storage is small here. Should optimize the loop away by
            // grabbing a set of deleted rows.
            for (auto row = 0u; row < localNodeGroup->getNumRows(); row++) {
                if (localNodeGroup->isDeleted(transaction, row)) {
                    const auto nodeOffset = startNodeOffset + numLocalRows + row;
                    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
                    const auto rowIdxInGroup =
                        nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
                    [[maybe_unused]] const bool isDeleted =
                        nodeGroups->getNodeGroup(nodeGroupIdx)->delete_(transaction, rowIdxInGroup);
                    DASSERT(isDeleted);
                    if (transaction->shouldAppendToUndoBuffer()) {
                        transaction->pushDeleteInfo(nodeGroupIdx, rowIdxInGroup, 1,
                            &versionRecordHandler);
                    }
                }
            }
        }
        numLocalRows += localNodeGroup->getNumRows();
    }

    // 3. Scan index columns for newly inserted tuples.
    const auto visibleHolders = getVisibleIndexHolders(transaction);
    for (const auto& indexHolder : visibleHolders) {
        auto& index = *indexHolder;
        // Check isLoaded BEFORE needCommitInsert(): the latter dereferences the index object,
        // which is null for an unloaded (orphan) holder — e.g. after a WAL-replayed DROP INDEX
        // that removed only the catalog entry — and would segfault during commit/recovery.
        if (!index.isLoaded()) {
            // An unloaded holder is either an orphan (its catalog entry is already gone, so
            // there is nothing to maintain), or a cataloged index whose extension is not
            // loaded. For the latter, the binder refuses INSERT/DELETE/COPY and SET of indexed
            // columns on tables with cataloged-but-unloaded indexes, so user transactions can
            // only reach commit() with the orphan case, which we skip silently. WAL replay
            // bypasses the binder, but throwing during recovery would prevent the database
            // from opening at all, so the index is left stale (rebuildable) there. The check
            // below is a tripwire for future paths that bypass the binder: rows were appended
            // in step 1 and would never be indexed — fail loudly instead of silently
            // committing them.
            if (!transaction->isRecovery() && numLocalRows > 0 &&
                Catalog::Get(*context)->containsIndex(transaction, tableEntry->getTableID(),
                    index.getName())) {
                throw RuntimeException(
                    "Cannot commit index insertions for index " + index.getName() +
                    ", because it is not loaded. Please load the extension for the index first.");
            }
            continue;
        }
        if (!index.needCommitInsert()) {
            const bool deleteLocalFirst = !shouldDeferDirectInsertIndex(transaction);
            UncommittedDirectIndexCommitter directCommitter{startNodeOffset,
                localNodeTable.getStartOffset(), deleteLocalFirst, this, index.getIndex(),
                getVisibleFunc(transaction)};
            scanIndexColumns(context, directCommitter, localNodeTable.getNodeGroups());
            continue;
        }
        UncommittedIndexInserter indexInserter{startNodeOffset, this, index.getIndex(),
            getVisibleFunc(transaction)};
        // We need to scan from local storage here because some tuples in local node groups might
        // have been deleted.
        scanIndexColumns(context, indexInserter, localNodeTable.getNodeGroups());
    }

    // 4. Incrementally update or invalidate cached in-memory PK hash index before clearing local
    //    table so small commits (e.g. single-row CREATE/MERGE) avoid full rebuilds.
    const auto commitTS = transaction->getCommitTS();
    {
        if (commitTS != INVALID_TRANSACTION && commitTS != 0) {
            auto prev = inMemPKLastMutationCommitTS.load(std::memory_order_relaxed);
            while (prev < commitTS &&
                   !inMemPKLastMutationCommitTS.compare_exchange_weak(prev, commitTS,
                       std::memory_order_acq_rel, std::memory_order_relaxed)) {}
        }
        std::shared_ptr<InMemPKHashIndex> existing;
        {
            std::shared_lock lck{inMemPKIndexMtx};
            existing = inMemPKIndex;
        }
        std::shared_ptr<InMemPKHashIndex> updated;
        if (existing != nullptr && canUseInMemPKIndex() && commitTS != INVALID_TRANSACTION &&
            commitTS != 0 && !transaction->hasUncommittedNodeCopyRanges(this) &&
            existing->getDeltaSize() + localNodeTable.getNumTotalRows() <=
                InMemPKHashIndex::MAX_DELTA_ENTRIES) {
            const auto newVersion =
                inMemPKMutationVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
            updated = existing->withAppendedLocalTable(*this, memoryManager, localNodeTable,
                startNodeOffset, newVersion, commitTS);
            std::unique_lock lck{inMemPKIndexMtx};
            if (updated != nullptr && inMemPKIndex == existing &&
                inMemPKMutationVersion.load(std::memory_order_acquire) == newVersion) {
                inMemPKIndex = std::move(updated);
            } else {
                inMemPKIndex.reset();
            }
        } else {
            inMemPKMutationVersion.fetch_add(1, std::memory_order_acq_rel);
            std::unique_lock lck{inMemPKIndexMtx};
            inMemPKIndex.reset();
        }
    }

    // 5. Clear local table.
    localTable->clear(*MemoryManager::Get(*context));
    bumpCommittedChangeEpoch();
}

visible_func NodeTable::getVisibleFunc(const Transaction* transaction) const {
    return
        [this, transaction](offset_t offset_) -> bool { return isVisible(transaction, offset_); };
}

bool NodeTable::checkpoint(main::ClientContext* context, TableCatalogEntry* tableEntry,
    PageAllocator& pageAllocator, const Transaction* snapshotTxn, uint64_t epochWatermark,
    transaction_t retentionHorizon, const std::vector<transaction_t>&) {
    const auto effectiveEpoch =
        epochWatermark > 0 ? epochWatermark : changeEpoch.load(std::memory_order_acquire);
    const bool retainColumns = retentionHorizon != INVALID_TRANSACTION;
    // Both dropped columns and a rolled-back ADD can leave unused physical slots.
    const bool needsColumnCompaction =
        !retainColumns && getNumColumns() != tableEntry->getNumProperties();
    // A group that still carries a retention horizon from an earlier pinned checkpoint is
    // re-checkpointed even when its epoch is unchanged, provided no reader is open: the
    // retained versions and update chains are then unobservable garbage and this is the
    // only reclamation pass. While readers are open the old retention still covers them
    // (the horizon never moves backward across overlapping checkpoints), so the skip stands.
    const auto liveIndexHolders = getVisibleIndexHolders(nullptr);
    const bool hasArtDeadEntries =
        std::any_of(liveIndexHolders.begin(), liveIndexHolders.end(), [](const auto& idx) {
            if (!idx->isLoaded()) {
                return false;
            }
            const auto* art = dynamic_cast<const ArtPrimaryKeyIndex*>(idx->getIndex());
            return art != nullptr && art->hasPotentialDeadEntries();
        });
    const bool hasPKDeadEntries =
        std::any_of(liveIndexHolders.begin(), liveIndexHolders.end(), [](const auto& idx) {
            if (!idx->isLoaded()) {
                return false;
            }
            const auto* pkIdx = dynamic_cast<const PrimaryKeyIndex*>(idx->getIndex());
            return pkIdx != nullptr && pkIdx->hasPotentialDeadEntries();
        });
    if (!needsColumnCompaction && effectiveEpoch <= lastCheckpointedEpoch &&
        (retentionHorizon != INVALID_TRANSACTION ||
            (!nodeGroups->hasRetainedHorizon() && !hasArtDeadEntries && !hasPKDeadEntries))) {
        return false;
    }
    // Build column IDs and raw pointers for checkpoint WITHOUT moving columns yet.
    // The destructive column move is deferred until after nodeGroups->checkpoint() succeeds.
    // This ensures exception safety: if checkpoint fails, columns remain in their original
    // state and a subsequent checkpoint (e.g., from Database::~Database) won't crash due to
    // an inconsistency between the columns vector and the catalog's column IDs.
    std::vector<column_id_t> columnIDs;
    std::vector<Column*> checkpointColumnPtrs;
    {
        std::unique_lock schemaLck{schemaMtx};
        const auto numColumns = tableEntry->getNextColumnID();
        if (numColumns > columns.size()) {
            throw RuntimeException(std::format("Cannot checkpoint node table {}: the catalog "
                                               "requires {} column slots but storage has {}.",
                tableEntry->getName(), numColumns, columns.size()));
        }
        if (retainColumns) {
            // Keep committed slots for old catalog versions, including dropped columns.
            // Trailing slots from rolled-back ADDs are invisible to every reader.
            for (auto columnID = 0u; columnID < numColumns; ++columnID) {
                columnIDs.push_back(columnID);
                checkpointColumnPtrs.push_back(columns[columnID].get());
            }
        } else {
            for (auto& property : tableEntry->getProperties()) {
                auto columnID = tableEntry->getColumnID(property.getName());
                columnIDs.push_back(columnID);
                checkpointColumnPtrs.push_back(columns[columnID].get());
            }
        }
    }

    const auto* checkpointTxn =
        snapshotTxn != nullptr ? snapshotTxn : &DUMMY_CHECKPOINT_TRANSACTION;
    pruneArtIndexesForCheckpoint(checkpointTxn, retentionHorizon);

    NodeGroupCheckpointState state{columnIDs, std::move(checkpointColumnPtrs), pageAllocator,
        memoryManager, snapshotTxn};
    state.retentionHorizon = retentionHorizon;
    nodeGroups->checkpoint(*memoryManager, state);
    invalidateInMemPKIndex();
    for (const auto& indexHolder : liveIndexHolders) {
        if (indexHolder->isLoaded()) {
            if (auto* pkIndex = dynamic_cast<PrimaryKeyIndex*>(indexHolder->getIndex());
                pkIndex != nullptr && pkIndex->hasPotentialDeadEntries()) {
                bool retainedForHorizon = false;
                auto isDeadPKOffset = [&](offset_t offset) -> bool {
                    if (offset == INVALID_OFFSET) {
                        return true;
                    }
                    const auto [nodeGroupIdx, rowIdxInGroup] =
                        StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
                    auto* nodeGroup =
                        nodeGroups->getNodeGroup(nodeGroupIdx, true /*mayOutOfBound*/);
                    if (nodeGroup == nullptr || rowIdxInGroup >= nodeGroup->getNumRows()) {
                        return true;
                    }
                    if (nodeGroup->isVisible(checkpointTxn, rowIdxInGroup)) {
                        return false;
                    }
                    if (retentionHorizon == INVALID_TRANSACTION) {
                        return true;
                    }
                    const auto deleteTS = nodeGroup->getDeleteCommitTS(rowIdxInGroup);
                    if (deleteTS != INVALID_TRANSACTION && deleteTS >= retentionHorizon) {
                        retainedForHorizon = true;
                        return false;
                    }
                    return true;
                };
                pkIndex->checkpointWithVacuum(context, pageAllocator, *shadowFile, isDeadPKOffset,
                    retentionHorizon == INVALID_TRANSACTION);
                if (!retainedForHorizon && retentionHorizon != INVALID_TRANSACTION) {
                    // All dead entries observed were strictly below retentionHorizon; clear flag
                    // on finalize via re-marking only when retainedForHorizon is true.
                    pkIndex->clearMayHaveDeadEntries();
                }
                continue;
            }
        }
        indexHolder->checkpoint(context, pageAllocator, *shadowFile);
    }
    // Checkpoint succeeded. Discard rolled-back additions, and vacuum dropped columns
    // and update catalog IDs only when no reader needs the old layout.
    // Guard under schemaMtx so concurrent readers see a consistent view.
    {
        std::unique_lock schemaLck{schemaMtx};
        std::vector<std::unique_ptr<Column>> checkpointColumns;
        checkpointColumns.reserve(columnIDs.size());
        for (auto columnID : columnIDs) {
            checkpointColumns.push_back(std::move(columns[columnID]));
        }
        columns = std::move(checkpointColumns);
        if (!retainColumns && tableEntry->vacuumColumnIDs(0 /*nextColumnID*/)) {
            tableEntry->getOwningCatalog()->incrementColumnIDsVersion();
        }
    }
    storeCheckpointedEpoch(effectiveEpoch);
    return true;
}

void NodeTable::rollbackPKIndexInsert(main::ClientContext* context, row_idx_t startRow,
    row_idx_t numRows_, node_group_idx_t nodeGroupIdx_) {
    auto pkHolder = tryGetPrimaryKeyIndexHolder(transaction::Transaction::Get(*context));
    if (!pkHolder || !pkHolder->isLoaded()) {
        return;
    }
    auto* pkIndex = pkHolder->getIndex();
    const row_idx_t startNodeOffset =
        startRow + StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx_);

    RollbackPKDeleter pkDeleter{startNodeOffset, numRows_, this, pkIndex};
    scanIndexColumns(context, pkDeleter, *nodeGroups);
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
bool NodeTable::rollbackGroupCollectionInsert(node_group_idx_t nodeGroupIdx, row_idx_t startRow,
    row_idx_t numRows) {
    auto res = nodeGroups->rollbackInsert(nodeGroupIdx, startRow, numRows);
    std::vector<std::shared_ptr<IndexHolder>> holders;
    {
        std::shared_lock lck{indexesMtx};
        holders.reserve(indexes.size());
        for (const auto& managed : indexes) {
            if (managed.dropCommitTS == INVALID_TRANSACTION && managed.holder != nullptr) {
                holders.push_back(managed.holder);
            }
        }
    }
    for (const auto& indexHolder : holders) {
        if (!indexHolder->isLoaded()) {
            continue;
        }
        if (auto* artIndex = dynamic_cast<ArtPrimaryKeyIndex*>(indexHolder->getIndex())) {
            artIndex->markMayHaveDeadEntries();
        }
    }
    invalidateInMemPKIndex();
    return res;
}

void NodeTable::pruneArtIndexesForCheckpoint(const Transaction* checkpointTxn,
    transaction_t retentionHorizon) {
    const auto liveIndexHolders = getVisibleIndexHolders(nullptr);
    for (const auto& indexHolder : liveIndexHolders) {
        if (!indexHolder->isLoaded()) {
            continue;
        }
        auto* artIndex = dynamic_cast<ArtPrimaryKeyIndex*>(indexHolder->getIndex());
        if (artIndex == nullptr || !artIndex->hasPotentialDeadEntries() ||
            artIndex->getIndexInfo().columnIDs.empty()) {
            continue;
        }
        const auto columnID = artIndex->getIndexInfo().columnIDs[0];
        const auto isPrimary = artIndex->isPrimary();
        auto dataChunk = constructDataChunkForColumns({columnID});
        auto& valVec = dataChunk.getValueVectorMutable(0);
        dataChunk.state->getSelVectorUnsafe().setToUnfiltered(1);
        ValueVector nodeIDVec(LogicalType::INTERNAL_ID(), memoryManager);
        nodeIDVec.setState(dataChunk.state);
        std::vector<ValueVector*> outVectors = {&valVec};
        NodeTableScanState scanState(&nodeIDVec, std::move(outVectors), dataChunk.state);
        scanState.setToTable(checkpointTxn, this, {columnID}, {});
        scanState.source = TableScanSource::COMMITTED;
        std::unordered_map<node_group_idx_t, bool> groupRetainedUpdates;
        bool retainedForHorizon = false;
        artIndex->pruneEntries(
            [&](const std::vector<uint8_t>& keyBytes, offset_t offset) -> bool {
                if (offset == INVALID_OFFSET) {
                    return false;
                }
                const auto [nodeGroupIdx, rowIdxInGroup] =
                    StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
                auto* nodeGroup = nodeGroups->getNodeGroup(nodeGroupIdx, true /*mayOutOfBound*/);
                if (nodeGroup == nullptr || rowIdxInGroup >= nodeGroup->getNumRows()) {
                    return false;
                }
                if (!nodeGroup->isVisible(checkpointTxn, rowIdxInGroup)) {
                    if (retentionHorizon == INVALID_TRANSACTION) {
                        return false;
                    }
                    const auto deleteTS = nodeGroup->getDeleteCommitTS(rowIdxInGroup);
                    if (deleteTS != INVALID_TRANSACTION && deleteTS >= retentionHorizon) {
                        retainedForHorizon = true;
                        return true;
                    }
                    return false;
                }
                if (!isPrimary && retentionHorizon != INVALID_TRANSACTION) {
                    auto [it, inserted] = groupRetainedUpdates.emplace(nodeGroupIdx, false);
                    if (inserted) {
                        it->second =
                            nodeGroup->hasRetainedUpdatesForColumn(columnID, retentionHorizon);
                    }
                    if (it->second) {
                        retainedForHorizon = true;
                        return true;
                    }
                }
                valVec.resetAuxiliaryBuffer();
                nodeIDVec.setValue<nodeID_t>(0, {offset, tableID});
                if (scanState.nodeGroupIdx != nodeGroupIdx || scanState.nodeGroup != nodeGroup) {
                    scanState.nodeGroupIdx = nodeGroupIdx;
                    scanState.initState(const_cast<Transaction*>(checkpointTxn), nodeGroup);
                }
                if (!lookup<true>(checkpointTxn, scanState) || valVec.isNull(0)) {
                    return false;
                }
                return ArtKey::encode(&valVec, 0).getBytes() == keyBytes;
            },
            false /* clearDeadFlag */);
        if (!retainedForHorizon) {
            artIndex->clearMayHaveDeadEntries();
        }
    }
}

void NodeTable::rollbackCheckpoint() {
    restoreCheckpointedEpoch();
    const auto liveIndexHolders = getVisibleIndexHolders(nullptr);
    for (const auto& indexHolder : liveIndexHolders) {
        indexHolder->rollbackCheckpoint();
    }
}

void NodeTable::finalizeCheckpoint(main::ClientContext& context) {
    commitCheckpointedEpoch();
    // Publish ONLY the primary-key index's staged checkpoint. Other indexes (e.g. extension
    // HNSW/FTS indexes) define Index::finalize for their own explicit flows with a live
    // transaction; invoking it here post-commit crashes (no active transaction), and main
    // never calls it from the checkpoint path.
    auto pkHolder = tryGetPrimaryKeyIndexHolder(nullptr);
    if (pkHolder && pkHolder->isLoaded() &&
        pkHolder->getIndex()->getIndexInfo().indexType == PrimaryKeyIndex::TYPE_NAME) {
        pkHolder->getIndex()->cast<PrimaryKeyIndex>().finalize(&context);
    }
}

bool NodeTable::reclaimDroppedIndexes(PageAllocator& pageAllocator,
    transaction_t retentionHorizon) {
    std::vector<ManagedIndex> toReclaim;
    {
        std::unique_lock lck{indexesMtx};
        std::vector<ManagedIndex> remaining;
        remaining.reserve(indexes.size());
        for (auto& managed : indexes) {
            if (managed.dropCommitTS != INVALID_TRANSACTION &&
                (retentionHorizon == INVALID_TRANSACTION ||
                    managed.dropCommitTS < retentionHorizon)) {
                toReclaim.push_back(std::move(managed));
            } else {
                remaining.push_back(std::move(managed));
            }
        }
        indexes = std::move(remaining);
    }
    if (storageManager == nullptr) {
        // When there is no owning StorageManager/IndexRegistry, reclaim storage directly.
        for (const auto& managed : toReclaim) {
            if (managed.holder != nullptr) {
                managed.holder->reclaimStorage(pageAllocator);
            }
        }
    }
    return !toReclaim.empty();
}

bool NodeTable::reclaimDroppedIndexesInMemory(transaction_t retentionHorizon) {
    std::vector<ManagedIndex> toReclaim;
    {
        std::unique_lock lck{indexesMtx};
        std::vector<ManagedIndex> remaining;
        remaining.reserve(indexes.size());
        for (auto& managed : indexes) {
            if (managed.dropCommitTS != INVALID_TRANSACTION &&
                (retentionHorizon == INVALID_TRANSACTION ||
                    managed.dropCommitTS < retentionHorizon)) {
                toReclaim.push_back(std::move(managed));
            } else {
                remaining.push_back(std::move(managed));
            }
        }
        indexes = std::move(remaining);
    }
    return !toReclaim.empty();
}

bool NodeTable::vacuumInMemoryUpdates(transaction_t horizon) {
    return nodeGroups->vacuumInMemoryUpdates(horizon);
}

void NodeTable::reclaimStorage(PageAllocator& pageAllocator) const {
    nodeGroups->reclaimStorage(pageAllocator);
    std::vector<ManagedIndex> snapshot;
    {
        std::shared_lock lck{indexesMtx};
        snapshot = indexes;
    }
    auto* registry = storageManager != nullptr ?
                         &const_cast<StorageManager*>(storageManager)->getIndexRegistry() :
                         nullptr;
    for (const auto& managed : snapshot) {
        if (managed.holder == nullptr) {
            continue;
        }
        // Already-retired indexes (dropCommitTS != INVALID_TRANSACTION) are owned by
        // StorageManager::indexRegistry::retiredTableIndexes to avoid double-freeing pages.
        if (managed.dropCommitTS == INVALID_TRANSACTION) {
            if (registry != nullptr && managed.oid != INVALID_OID) {
                registry->removeTableIndex(managed.oid);
            }
            managed.holder->reclaimStorage(pageAllocator);
        } else if (registry == nullptr) {
            managed.holder->reclaimStorage(pageAllocator);
        }
    }
}

TableStats NodeTable::getStats(const Transaction* transaction) const {
    auto stats = nodeGroups->getStats();
    if (transaction != nullptr && transaction->getLocalStorage() != nullptr) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
            const auto& localNodeTable = localTable->cast<LocalNodeTable>();
            stats.merge(localNodeTable.getStorageColumnIDs(), localNodeTable.getStats());
        }
    }
    return stats;
}

bool NodeTable::isVisible(const Transaction* transaction, offset_t offset) const {
    return isRowVisible(transaction, offset, nullptr /* target */,
        false /* missingRowIsCorruptIndex */);
}

NodeVisibilityCache::NodeVisibilityCache(const NodeTable& table, const Transaction* transaction)
    : table{table}, transaction{transaction}, minUncommittedOffset{INVALID_OFFSET},
      numNodeGroups{table.getNumNodeGroups()} {
    inlineCounts.fill(INVALID_ROW_IDX);
    const auto* localStorage = transaction->getLocalStorage();
    if (localStorage == nullptr) {
        return;
    }
    if (auto* localTable = localStorage->getLocalTable(table)) {
        minUncommittedOffset = localTable->cast<LocalNodeTable>().getStartOffset();
    }
}

row_idx_t& NodeVisibilityCache::getCount(node_group_idx_t nodeGroupIdx) {
    if (nodeGroupIdx < NUM_INLINE_COUNTS) {
        return inlineCounts[nodeGroupIdx];
    }
    if (otherCounts.empty()) {
        otherCounts.assign(numNodeGroups - NUM_INLINE_COUNTS, INVALID_ROW_IDX);
    }
    return otherCounts[nodeGroupIdx - NUM_INLINE_COUNTS];
}

bool NodeVisibilityCache::isVisible(offset_t offset) {
    // A transaction's own inserts can share offsets with rows other writers commit later, and
    // isVisible looks them up in local storage first.
    if (offset >= minUncommittedOffset) {
        return table.isVisible(transaction, offset);
    }
    const auto [nodeGroupIdx, rowIdxInGroup] =
        StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    if (nodeGroupIdx >= numNodeGroups) {
        return table.isVisible(transaction, offset);
    }
    auto& numVisible = getCount(nodeGroupIdx);
    if (numVisible == INVALID_ROW_IDX) {
        // A group that another transaction's COPY appended is gone once that COPY rolls back.
        numVisible = table.getNumLeadingVisibleRows(transaction, nodeGroupIdx);
    }
    return rowIdxInGroup < numVisible || table.isVisible(transaction, offset);
}

bool NodeTable::isVisibleNoLock(const Transaction* transaction, offset_t offset) const {
    return isRowVisible(transaction, offset, nullptr /* target */,
        true /* missingRowIsCorruptIndex */);
}

bool NodeTable::isCommittedRowVisible(const Transaction* transaction, offset_t offset) const {
    if (offset == INVALID_OFFSET) {
        return false;
    }
    const auto [nodeGroupIdx, offsetInGroup] =
        StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    const auto visibility = nodeGroups->getRowVisibility(transaction, nodeGroupIdx, offsetInGroup);
    return visibility.rowExists && visibility.visibleNodeGroup != nullptr;
}

bool NodeTable::isRowVisible(const Transaction* transaction, offset_t offset,
    const PKLookupTarget* target, bool missingRowIsCorruptIndex) const {
    if (missingRowIsCorruptIndex && offset == INVALID_OFFSET) {
        throw RuntimeException(
            "Index contains an invalid node offset. Please drop and rebuild the index.");
    }
    if (transaction && transaction->isUnCommitted(*this, offset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        if (localTable == nullptr) {
            return false;
        }
        return localTable->cast<LocalNodeTable>().isVisible(transaction, offset);
    }
    auto [nodeGroupIdx, offsetInGroup] = StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    // Unless the batch already holds the group, the collection is read under its lock (a
    // concurrent commit may grow it, a rollback may remove a trailing group) and the group is
    // checked before that lock is released. The group checks visibility under its own lock (a
    // concurrent CHECKPOINT frees the chunked groups it replaces).
    NodeGroupCollection::RowVisibility visibility;
    if (target != nullptr && target->visibleNodeGroupIdx == nodeGroupIdx) {
        // A group that holds a visible row is never removed.
        const auto* nodeGroup = target->visibleNodeGroup;
        visibility.rowExists = offsetInGroup < nodeGroup->getNumRows();
        if (visibility.rowExists && nodeGroup->isVisible(transaction, offsetInGroup)) {
            visibility.visibleNodeGroup = nodeGroup;
        }
    } else {
        visibility = nodeGroups->getRowVisibility(transaction, nodeGroupIdx, offsetInGroup);
    }
    if (!visibility.rowExists) {
        if (missingRowIsCorruptIndex) {
            throw RuntimeException(
                "Index contains an invalid node offset. Please drop and rebuild the index.");
        }
        return false;
    }
    if (visibility.visibleNodeGroup == nullptr) {
        return false;
    }
    if (target != nullptr) {
        target->visibleNodeGroupIdx = nodeGroupIdx;
        target->visibleNodeGroup = visibility.visibleNodeGroup;
    }
    return true;
}

PrimaryKeyIndex* NodeTable::tryGetPKIndex(const Transaction* transaction) const {
    // Called once per lookup batch (and per probe outside QueryPrimaryKeyLookup), so it must not
    // copy index metadata or build temporary strings.
    std::shared_lock lck{indexesMtx};
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
            continue;
        }
        auto& indexHolder = *managed.holder;
        if (!StringUtils::caseInsensitiveEquals(indexHolder.getName(),
                PrimaryKeyIndex::DEFAULT_NAME)) {
            continue;
        }
        if (!indexHolder.isLoaded()) {
            throw RuntimeException(std::format(
                "Index {} is not loaded yet. Please load the index before accessing it.",
                PrimaryKeyIndex::DEFAULT_NAME));
        }
        auto* index = indexHolder.getIndex();
        if (index->getIndexInfo().indexType != PrimaryKeyIndex::TYPE_NAME) {
            return nullptr;
        }
        return &index->cast<PrimaryKeyIndex>();
    }
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr ||
            !managed.holder->isLoaded()) {
            continue;
        }
        auto* loadedIndex = managed.holder->getIndex();
        if (loadedIndex->isPrimary() &&
            loadedIndex->getIndexInfo().indexType == PrimaryKeyIndex::TYPE_NAME) {
            return &loadedIndex->cast<PrimaryKeyIndex>();
        }
    }
    return nullptr;
}

std::shared_ptr<IndexHolder> NodeTable::tryGetPrimaryKeyIndexHolder(
    const Transaction* transaction) const {
    std::shared_lock lck{indexesMtx};
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
            continue;
        }
        auto& indexHolder = *managed.holder;
        if (!StringUtils::caseInsensitiveEquals(indexHolder.getName(),
                PrimaryKeyIndex::DEFAULT_NAME)) {
            continue;
        }
        if (!indexHolder.isLoaded()) {
            throw RuntimeException(std::format(
                "Index {} is not loaded yet. Please load the index before accessing it.",
                PrimaryKeyIndex::DEFAULT_NAME));
        }
        if (indexHolder.getIndex()->getIndexInfo().indexType == PrimaryKeyIndex::TYPE_NAME) {
            return managed.holder;
        }
        break;
    }
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr ||
            !managed.holder->isLoaded()) {
            continue;
        }
        auto* loadedIndex = managed.holder->getIndex();
        if (loadedIndex->isPrimary() &&
            loadedIndex->getIndexInfo().indexType == PrimaryKeyIndex::TYPE_NAME) {
            return managed.holder;
        }
    }
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr ||
            !managed.holder->isLoaded()) {
            continue;
        }
        if (managed.holder->getIndex()->isPrimary()) {
            return managed.holder;
        }
    }
    return nullptr;
}

Index* NodeTable::tryGetPrimaryKeyIndex(const Transaction* transaction) const {
    auto holder = tryGetPrimaryKeyIndexHolder(transaction);
    return holder != nullptr && holder->isLoaded() ? holder->getIndex() : nullptr;
}

bool NodeTable::canUseInMemPKIndex() const {
    return storageManager != nullptr && storageManager->inMemoryHashIndexEnabled() &&
           typeid(*this) == typeid(NodeTable);
}

bool NodeTable::hasUsablePrimaryKeyIndex() const {
    return tryGetPrimaryKeyIndex() != nullptr || canUseInMemPKIndex();
}

void NodeTable::invalidateInMemPKIndex(transaction_t commitTS) const {
    if (commitTS != INVALID_TRANSACTION && commitTS != 0) {
        auto prev = inMemPKLastMutationCommitTS.load(std::memory_order_relaxed);
        while (prev < commitTS && !inMemPKLastMutationCommitTS.compare_exchange_weak(prev, commitTS,
                                      std::memory_order_acq_rel, std::memory_order_relaxed)) {}
    }
    inMemPKMutationVersion.fetch_add(1, std::memory_order_acq_rel);
    std::unique_lock lck{inMemPKIndexMtx};
    inMemPKIndex.reset();
}

void NodeTable::onCommittedVersionChange(transaction_t commitTS) const {
    if (commitTS != INVALID_TRANSACTION && commitTS != 0) {
        auto prev = inMemPKLastMutationCommitTS.load(std::memory_order_relaxed);
        while (prev < commitTS && !inMemPKLastMutationCommitTS.compare_exchange_weak(prev, commitTS,
                                      std::memory_order_acq_rel, std::memory_order_relaxed)) {}
    }
    std::unique_lock lck{inMemPKIndexMtx};
    // Preserve an index whose delta already includes this commitTS (from NodeTable::commit).
    // Otherwise bump the version (blocking any concurrent in-flight build from publishing) and
    // drop any stale cached index.
    if (inMemPKIndex == nullptr || inMemPKIndex->getSnapshotTS() < commitTS) {
        inMemPKMutationVersion.fetch_add(1, std::memory_order_acq_rel);
        inMemPKIndex.reset();
    }
}

bool NodeTable::tryEvictInMemPKIndex() const {
    std::unique_lock lck{inMemPKIndexMtx, std::try_to_lock};
    if (!lck.owns_lock() || inMemPKIndex == nullptr) {
        return false;
    }
    inMemPKIndex.reset();
    return true;
}

std::shared_ptr<InMemPKHashIndex> NodeTable::getOrBuildInMemPKIndex(const Transaction* transaction,
    main::ClientContext* clientContext, bool allowPublish) const {
    if (!canUseInMemPKIndex() || transaction == nullptr ||
        transaction->hasInMemPKBuildFailed(this)) {
        return nullptr;
    }
    auto* ctx = clientContext != nullptr ? clientContext : transaction->getClientContext();

    // A transaction that bulk-appended uncommitted COPY rows into this table's node groups must
    // build and reuse a private index using its own transaction so it sees those uncommitted rows
    // without polluting the shared cache.
    if (transaction->hasUncommittedNodeCopy(this)) {
        if (auto cached = transaction->getPrivateInMemPKIndex(this)) {
            return cached;
        }
        const auto version = inMemPKMutationVersion.load(std::memory_order_acquire);
        auto built = InMemPKHashIndex::build(*this, memoryManager, transaction, ctx, version,
            transaction->getStartTS(), true /* useCallerTrx */);
        if (built != nullptr) {
            transaction->setPrivateInMemPKIndex(this, built);
        } else {
            transaction->markInMemPKBuildFailed(this);
        }
        return built;
    }

    // invalidateInMemPKIndex / commit store the commit timestamp before bumping the version, so
    // loading the version first and checking the timestamp guarantees a version that includes a
    // commit is always checked against that commit's timestamp.
    const auto isOlderThanLastMutation = [&]() {
        return transaction->getType() != TransactionType::DUMMY &&
               transaction->getStartTS() <
                   inMemPKLastMutationCommitTS.load(std::memory_order_acquire);
    };

    auto buildPrivateForOlderSnapshot = [&](uint64_t expectedVersion) {
        if (auto cached = transaction->getPrivateInMemPKIndex(this)) {
            return cached;
        }
        auto built = InMemPKHashIndex::build(*this, memoryManager, transaction, ctx,
            expectedVersion, transaction->getStartTS(), false /* useCallerTrx */);
        if (built != nullptr) {
            transaction->setPrivateInMemPKIndex(this, built);
        } else {
            transaction->markInMemPKBuildFailed(this);
        }
        return built;
    };

    const auto version = inMemPKMutationVersion.load(std::memory_order_acquire);
    if (isOlderThanLastMutation()) {
        return buildPrivateForOlderSnapshot(version);
    }
    {
        std::shared_lock lck{inMemPKIndexMtx};
        if (inMemPKIndex != nullptr && inMemPKIndex->getMutationVersion() == version) {
            return inMemPKIndex;
        }
    }
    if (!allowPublish) {
        return InMemPKHashIndex::build(*this, memoryManager, transaction, ctx, version,
            transaction->getStartTS(), false /* useCallerTrx */);
    }
    std::lock_guard buildLock{inMemPKBuildMtx};
    const auto versionBeforeBuild = inMemPKMutationVersion.load(std::memory_order_acquire);
    // A commit may have landed while this thread waited for the build lock.
    if (isOlderThanLastMutation()) {
        return buildPrivateForOlderSnapshot(versionBeforeBuild);
    }
    {
        std::shared_lock lck{inMemPKIndexMtx};
        if (inMemPKIndex != nullptr && inMemPKIndex->getMutationVersion() == versionBeforeBuild) {
            return inMemPKIndex;
        }
    }
    auto built = InMemPKHashIndex::build(*this, memoryManager, transaction, ctx, versionBeforeBuild,
        transaction->getStartTS(), false /* useCallerTrx */);
    if (built == nullptr) {
        transaction->markInMemPKBuildFailed(this);
        return nullptr;
    }
    const auto lastCommitAfterBuild = inMemPKLastMutationCommitTS.load(std::memory_order_acquire);
    if (inMemPKMutationVersion.load(std::memory_order_acquire) == versionBeforeBuild &&
        (transaction->getType() == TransactionType::DUMMY ||
            built->getSnapshotTS() >= lastCommitAfterBuild)) {
        std::unique_lock lck{inMemPKIndexMtx};
        if (inMemPKMutationVersion.load(std::memory_order_acquire) == versionBeforeBuild &&
            (transaction->getType() == TransactionType::DUMMY ||
                built->getSnapshotTS() >=
                    inMemPKLastMutationCommitTS.load(std::memory_order_acquire))) {
            inMemPKIndex = built;
        }
    }
    return built;
}

NodeTable::PKLookupTarget NodeTable::getPKLookupTarget(const transaction::Transaction* transaction,
    bool allowPublishInMemPKIndex) const {
    PKLookupTarget target;
    if (auto holder = tryGetPrimaryKeyIndexHolder(transaction); holder && holder->isLoaded()) {
        auto* pkIdx = holder->getIndex();
        target.pkIndex = pkIdx;
        target.pkIndexHolder = std::move(holder);
        if (pkIdx->getIndexInfo().indexType == PrimaryKeyIndex::TYPE_NAME &&
            transaction->getType() != transaction::TransactionType::CHECKPOINT) {
            target.pairedReadShadowFile = &pkIdx->cast<PrimaryKeyIndex>().getShadowFile();
        }
        return target;
    }
    if (canUseInMemPKIndex()) {
        target.inMemPKIndex = getOrBuildInMemPKIndex(transaction, nullptr /* clientContext */,
            allowPublishInMemPKIndex);
    }
    return target;
}

bool NodeTable::lookupPK(const Transaction* transaction, ValueVector* keyVector, uint64_t vectorPos,
    offset_t& result) const {
    // No target: it is resolved only if the lookup reaches the index, so local-storage hits and
    // internal-ID keys never scan the index list (or throw on an unloaded index).
    return lookupPKImpl(transaction, nullptr /* target */, keyVector, vectorPos, result);
}

bool NodeTable::lookupPKWithTarget(const Transaction* transaction, const PKLookupTarget& target,
    ValueVector* keyVector, uint64_t vectorPos, offset_t& result) const {
    return lookupPKImpl(transaction, &target, keyVector, vectorPos, result);
}

bool NodeTable::lookupPKImpl(const Transaction* transaction, const PKLookupTarget* target,
    ValueVector* keyVector, uint64_t vectorPos, offset_t& result) const {
    // Lookup joins on node internal IDs (e.g. fetching Person payloads for already-bound
    // `p._ID`s) resolve directly to offsets: the offset is embedded in the ID, so no
    // primary-key index probe (HASH or ART) is needed -- only table-ID, bounds and
    // visibility checks. Uncommitted rows live in local storage past the committed bound
    // (`LocalNodeTable::getStartOffset`), with visibility tracked locally.
    if (keyVector->dataType.getLogicalTypeID() == LogicalTypeID::INTERNAL_ID) {
        if (keyVector->isNull(vectorPos)) {
            return false;
        }
        const auto nodeID = keyVector->getValue<nodeID_t>(vectorPos);
        if (nodeID.tableID != tableID || nodeID.offset == INVALID_OFFSET) {
            return false;
        }
        if (transaction->getLocalStorage()) {
            if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
                auto& localNodeTable = localTable->cast<LocalNodeTable>();
                if (nodeID.offset >= localNodeTable.getStartOffset()) {
                    if (nodeID.offset >=
                        localNodeTable.getStartOffset() + localNodeTable.getNumTotalRows()) {
                        return false;
                    }
                    if (!localNodeTable.isVisible(transaction, nodeID.offset)) {
                        return false;
                    }
                    result = nodeID.offset;
                    return true;
                }
            }
        }
        // Offsets past the committed rows are not visible. Rows this transaction deleted are
        // marked in their committed node group.
        if (!isRowVisible(transaction, nodeID.offset, target,
                false /* missingRowIsCorruptIndex */)) {
            return false;
        }
        result = nodeID.offset;
        return true;
    }
    if (transaction->getLocalStorage()) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
            localTable && localTable->cast<LocalNodeTable>().lookupPK(transaction, keyVector,
                              vectorPos, result)) {
            return true;
        }
    }
    PKLookupTarget resolvedTarget;
    // A caller-resolved target means a native table (see lookupPKWithTarget), whose visibility
    // checks can share the target's node group. Otherwise a subclass may override
    // isVisibleNoLock.
    const bool nativeBatch = target != nullptr;
    if (target == nullptr) {
        resolvedTarget = getPKLookupTarget(transaction);
        target = &resolvedTarget;
    }
    if (target->pkIndex != nullptr) {
        if (!nativeBatch) {
            return target->pkIndex->lookupPrimaryKey(transaction, keyVector, vectorPos, result,
                [&](offset_t offset) { return isVisibleNoLock(transaction, offset); });
        }
        // The callback is copied into a std::function at every index layer. Capturing two
        // pointers keeps it in the function's inline buffer, with no heap allocation per probe.
        const std::pair probeState{transaction, target};
        return target->pkIndex->lookupPrimaryKey(transaction, keyVector, vectorPos, result,
            [this, &probeState](offset_t offset) {
                return isRowVisible(probeState.first, offset, probeState.second,
                    true /* missingRowIsCorruptIndex */);
            });
    }
    if (target->inMemPKIndex != nullptr) {
        if (!nativeBatch) {
            return target->inMemPKIndex->lookup(keyVector, vectorPos, result,
                [&](offset_t offset) { return isVisibleNoLock(transaction, offset); });
        }
        const std::pair probeState{transaction, target};
        return target->inMemPKIndex->lookup(keyVector, vectorPos, result,
            [this, &probeState](offset_t offset) {
                return isRowVisible(probeState.first, offset, probeState.second,
                    true /* missingRowIsCorruptIndex */);
            });
    }
    auto keyToLookup = keyVector->getAsValue(vectorPos);
    ColumnPredicateSet predicateSet;
    predicateSet.addPredicate(std::make_unique<ColumnConstantPredicate>(
        std::string{getColumn(pkColumnID).getName()}, ExpressionType::EQUALS, *keyToLookup));
    std::vector<ColumnPredicateSet> predicateSets;
    predicateSets.push_back(std::move(predicateSet));
    return scanPKColumn(transaction, *keyToLookup, std::move(predicateSets), result);
}

static bool isWithinBounds(const ArtKey& key, const std::optional<ArtKey>& lowerBound,
    bool lowerInclusive, const std::optional<ArtKey>& upperBound, bool upperInclusive) {
    if (lowerBound.has_value()) {
        const auto order = key.getBytes() <=> lowerBound->getBytes();
        if (order < 0 || (order == 0 && !lowerInclusive)) {
            return false;
        }
    }
    if (upperBound.has_value()) {
        const auto order = key.getBytes() <=> upperBound->getBytes();
        if (order > 0 || (order == 0 && !upperInclusive)) {
            return false;
        }
    }
    return true;
}

bool NodeTable::lookupPKRange(const Transaction* transaction, ValueVector* lowerBoundVector,
    uint64_t lowerBoundPos, bool lowerInclusive, ValueVector* upperBoundVector,
    uint64_t upperBoundPos, bool upperInclusive, idx_t maxResults,
    std::vector<offset_t>& results) const {
    auto pkHolder = tryGetPrimaryKeyIndexHolder(transaction);
    return pkHolder != nullptr && pkHolder->isLoaded() &&
           lookupRange(transaction, *pkHolder->getIndex(), lowerBoundVector, lowerBoundPos,
               lowerInclusive, upperBoundVector, upperBoundPos, upperInclusive, maxResults,
               results);
}

bool NodeTable::lookupIndexRange(const Transaction* transaction, const std::string& indexName,
    ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
    ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive, idx_t maxResults,
    std::vector<offset_t>& results) const {
    auto holder = getIndexHolderShared(transaction, indexName);
    if (!holder) {
        return false;
    }
    if (!holder->isLoaded()) {
        throw RuntimeException(std::format(
            "Index {} is not loaded yet. Please load the index before accessing it.", indexName));
    }
    return lookupRange(transaction, *holder->getIndex(), lowerBoundVector, lowerBoundPos,
        lowerInclusive, upperBoundVector, upperBoundPos, upperInclusive, maxResults, results);
}

bool NodeTable::lookupRange(const Transaction* transaction, Index& index,
    ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
    ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive, idx_t maxResults,
    std::vector<offset_t>& results) const {
    // As in the index, a NULL bound, which encodes empty, matches nothing.
    std::optional<ArtKey> lowerBound, upperBound;
    if (lowerBoundVector != nullptr) {
        lowerBound = ArtKey::encodeBound(lowerBoundVector, lowerBoundPos, lowerInclusive, true);
        if (lowerBound->empty()) {
            return !results.empty();
        }
    }
    if (upperBoundVector != nullptr) {
        upperBound = ArtKey::encodeBound(upperBoundVector, upperBoundPos, upperInclusive, false);
        if (upperBound->empty()) {
            return !results.empty();
        }
    }
    if (results.size() < maxResults) {
        if (!index.isPrimary()) {
            auto matchesBounds = [&](const ArtKey& rowKey) {
                return isWithinBounds(rowKey, lowerBound, lowerInclusive, upperBound,
                    upperInclusive);
            };
            if (auto* artIndex = dynamic_cast<ArtPrimaryKeyIndex*>(&index)) {
                const auto remaining = maxResults - results.size();
                const auto pageSize =
                    std::min<idx_t>(DEFAULT_VECTOR_CAPACITY, std::max<idx_t>(remaining, 64));
                artIndex->scanPrimaryKeyRangePaged(
                    lowerBoundVector, lowerBoundPos, lowerInclusive, upperBoundVector,
                    upperBoundPos, upperInclusive, pageSize,
                    [&](offset_t offset) { return isCommittedRowVisible(transaction, offset); },
                    [&](std::vector<offset_t>& page) {
                        filterSecondaryArtCandidates(transaction, index, page, matchesBounds);
                        const auto need = maxResults - results.size();
                        const auto toAppend = std::min<idx_t>(page.size(), need);
                        results.insert(results.end(), page.begin(), page.begin() + toAppend);
                        return results.size() < maxResults;
                    });
            } else {
                std::vector<offset_t> candidates;
                index.scanPrimaryKeyRange(lowerBoundVector, lowerBoundPos, lowerInclusive,
                    upperBoundVector, upperBoundPos, upperInclusive,
                    std::numeric_limits<idx_t>::max(), candidates,
                    [&](offset_t offset) { return isCommittedRowVisible(transaction, offset); });
                filterSecondaryArtCandidates(transaction, index, candidates, matchesBounds);
                const auto remaining = maxResults - results.size();
                const auto toAppend = std::min<idx_t>(candidates.size(), remaining);
                results.insert(results.end(), candidates.begin(), candidates.begin() + toAppend);
            }
        } else {
            index.scanPrimaryKeyRange(lowerBoundVector, lowerBoundPos, lowerInclusive,
                upperBoundVector, upperBoundPos, upperInclusive, maxResults - results.size(),
                results,
                [&](offset_t offset) { return isCommittedRowVisible(transaction, offset); });
        }
    }
    auto* localNodeTable = getUncommittedRowsForArtIndex(transaction, index);
    if (localNodeTable == nullptr) {
        return !results.empty();
    }
    lookupUncommittedRows(
        transaction, *localNodeTable, index,
        [&](const ArtKey& key) {
            return isWithinBounds(key, lowerBound, lowerInclusive, upperBound, upperInclusive);
        },
        maxResults, results);
    return !results.empty();
}

bool NodeTable::lookupIndex(const Transaction* transaction, const std::string& indexName,
    ValueVector* keyVector, uint64_t keyPos, std::vector<offset_t>& results) const {
    auto holder = getIndexHolderShared(transaction, indexName);
    if (!holder) {
        return false;
    }
    if (!holder->isLoaded()) {
        throw RuntimeException(std::format(
            "Index {} is not loaded yet. Please load the index before accessing it.", indexName));
    }
    auto* index = holder->getIndex();
    const auto key = ArtKey::encode(keyVector, keyPos);
    // NULL encodes empty and matches nothing.
    if (key.empty()) {
        return !results.empty();
    }
    const auto otherZero = ArtKey::encodeOtherZero(keyVector, keyPos);
    std::vector<offset_t> candidates;
    index->lookupAll(transaction, keyVector, keyPos, candidates,
        [&](offset_t offset) { return isCommittedRowVisible(transaction, offset); });
    if (!index->isPrimary()) {
        filterSecondaryArtCandidates(transaction, *index, candidates, [&](const ArtKey& rowKey) {
            return rowKey.getBytes() == key.getBytes() ||
                   (!otherZero.empty() && rowKey.getBytes() == otherZero.getBytes());
        });
    }
    results.insert(results.end(), candidates.begin(), candidates.end());
    auto* localNodeTable = getUncommittedRowsForArtIndex(transaction, *index);
    if (localNodeTable == nullptr) {
        return !results.empty();
    }
    lookupUncommittedRows(
        transaction, *localNodeTable, *index,
        [&](const ArtKey& rowKey) {
            return rowKey.getBytes() == key.getBytes() ||
                   (!otherZero.empty() && rowKey.getBytes() == otherZero.getBytes());
        },
        std::numeric_limits<idx_t>::max(), results);
    return !results.empty();
}

template<typename MATCHES>
void NodeTable::filterSecondaryArtCandidates(const Transaction* transaction, const Index& index,
    std::vector<offset_t>& candidates, MATCHES&& matches) const {
    if (candidates.empty()) {
        return;
    }
    const auto columnID = index.getIndexInfo().columnIDs[0];
    auto dataChunk = constructDataChunkForColumns({columnID});
    auto& valVec = dataChunk.getValueVectorMutable(0);
    ValueVector nodeIDVec(LogicalType::INTERNAL_ID(), memoryManager);
    nodeIDVec.setState(dataChunk.state);
    std::vector<ValueVector*> outVectors = {&valVec};
    NodeTableScanState scanState(&nodeIDVec, std::move(outVectors), dataChunk.state);
    scanState.setToTable(transaction, const_cast<NodeTable*>(this), {columnID}, {});
    std::vector<offset_t> verified;
    verified.reserve(candidates.size());
    for (idx_t base = 0; base < candidates.size(); base += DEFAULT_VECTOR_CAPACITY) {
        const auto batchSize = std::min<idx_t>(DEFAULT_VECTOR_CAPACITY, candidates.size() - base);
        valVec.resetAuxiliaryBuffer();
        auto& selVector = dataChunk.state->getSelVectorUnsafe();
        selVector.setToUnfiltered(batchSize);
        for (idx_t i = 0; i < batchSize; ++i) {
            nodeIDVec.setValue<nodeID_t>(i, {candidates[base + i], tableID});
        }
        // Candidates came from the shared ART index, so read strictly from committed nodeGroups
        // rather than LocalNodeTable.
        sel_t runStart = 0;
        bool hasRun = false;
        auto flushRun = [&](sel_t runEnd) {
            if (hasRun && runStart < runEnd) {
                scanState.nodeGroup->lookupRange(transaction, scanState, runStart, runEnd);
            }
            hasRun = false;
        };
        for (sel_t i = 0; i < batchSize; ++i) {
            const auto offset = candidates[base + i];
            const auto [nodeGroupIdx, rowIdxInGroup] =
                StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
            if (scanState.source != TableScanSource::COMMITTED ||
                scanState.nodeGroupIdx != nodeGroupIdx) {
                flushRun(i);
                scanState.source = TableScanSource::COMMITTED;
                scanState.nodeGroupIdx = nodeGroupIdx;
                initScanState(const_cast<Transaction*>(transaction), scanState);
            }
            if (!hasRun) {
                runStart = i;
                hasRun = true;
            }
            scanState.rowIdxVector->setValue<row_idx_t>(i, rowIdxInGroup);
        }
        flushRun(batchSize);
        for (idx_t i = 0; i < batchSize; ++i) {
            if (!valVec.isNull(i) && matches(ArtKey::encode(&valVec, i))) {
                verified.push_back(candidates[base + i]);
            }
        }
    }
    candidates = std::move(verified);
}

LocalNodeTable* NodeTable::getUncommittedRowsForArtIndex(const Transaction* transaction,
    const Index& index) const {
    if (index.getIndexInfo().indexType != ArtPrimaryKeyIndex::getIndexType().typeName ||
        transaction->getLocalStorage() == nullptr) {
        return nullptr;
    }
    auto* localTable = transaction->getLocalStorage()->getLocalTable(*this);
    return localTable == nullptr ? nullptr : &localTable->cast<LocalNodeTable>();
}

template<typename MATCHES>
void NodeTable::lookupUncommittedRows(const Transaction* transaction,
    LocalNodeTable& localNodeTable, const Index& index, MATCHES&& matches, idx_t maxResults,
    std::vector<offset_t>& results) const {
    if (results.size() >= maxResults) {
        return;
    }
    // An ART index covers one column; CREATE ART INDEX rejects more.
    const auto columnID = index.getIndexInfo().columnIDs[0];
    if (columnID >= localNodeTable.getNumColumns()) {
        return;
    }
    auto& localNodeGroups = localNodeTable.getNodeGroups();
    auto dataChunk = constructDataChunkForColumns({columnID});
    std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
    auto scanState =
        std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors), dataChunk.state);
    scanState->source = TableScanSource::UNCOMMITTED;
    scanState->setToTable(transaction, const_cast<NodeTable*>(this), {columnID}, {});
    for (node_group_idx_t nodeGroupIdx = 0; nodeGroupIdx < localNodeGroups.getNumNodeGroups();
         ++nodeGroupIdx) {
        auto* nodeGroup = localNodeGroups.getNodeGroupNoLock(nodeGroupIdx);
        if (nodeGroup->getNumChunkedGroups() == 0) {
            continue;
        }
        scanState->nodeGroup = nodeGroup;
        scanState->nodeGroupIdx = nodeGroupIdx;
        nodeGroup->initializeScanState(transaction, *scanState);
        while (true) {
            const auto scanResult = nodeGroup->scan(transaction, *scanState);
            if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                break;
            }
            auto* scannedVector = scanState->outputVectors[0];
            for (idx_t i = 0; i < scannedVector->state->getSelSize(); ++i) {
                const auto pos = scannedVector->state->getSelVector()[i];
                if (scannedVector->isNull(pos) || !matches(ArtKey::encode(scannedVector, pos))) {
                    continue;
                }
                const auto offset = transaction->getUncommittedOffset(*this,
                    StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx) + scanResult.startRow +
                        pos);
                if (isVisibleNoLock(transaction, offset)) {
                    results.push_back(offset);
                    if (results.size() >= maxResults) {
                        return;
                    }
                }
            }
        }
    }
}

bool NodeTable::scanPKColumn(const Transaction* transaction, const Value& keyToLookup,
    std::vector<ColumnPredicateSet> columnPredicateSets, offset_t& result) const {
    auto dataChunk = constructDataChunkForColumns({pkColumnID});
    std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
    auto scanState =
        std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors), dataChunk.state);
    scanState->source = TableScanSource::COMMITTED;
    scanState->setToTable(transaction, const_cast<NodeTable*>(this), {pkColumnID},
        std::move(columnPredicateSets));
    // Read-only transactions get here concurrently with writers that grow the collection, so the
    // snapshot bounds the scan to the groups that existed at the start. A concurrent rollback can
    // drop trailing groups meanwhile: each group is pinned for its scan, and a missing index ends
    // the scan (committed rows never sit in a group a rollback removes).
    const auto numNodeGroups = nodeGroups->getNumNodeGroups();
    for (node_group_idx_t nodeGroupIdx = 0; nodeGroupIdx < numNodeGroups; ++nodeGroupIdx) {
        const auto pinnedGroup = nodeGroups->getNodeGroupShared(nodeGroupIdx);
        if (pinnedGroup == nullptr) {
            break;
        }
        auto* nodeGroup = pinnedGroup.get();
        if (nodeGroup->getNumChunkedGroups() == 0) {
            continue;
        }
        scanState->nodeGroup = nodeGroup;
        scanState->nodeGroupIdx = nodeGroupIdx;
        nodeGroup->initializeScanState(transaction, *scanState);
        while (true) {
            const auto scanResult = nodeGroup->scan(transaction, *scanState);
            if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                break;
            }
            auto* scannedVector = scanState->outputVectors[0];
            for (idx_t i = 0; i < scannedVector->state->getSelSize(); ++i) {
                const auto pos = scannedVector->state->getSelVector()[i];
                if (scannedVector->isNull(pos)) {
                    continue;
                }
                if (!(*scannedVector->getAsValue(pos) == keyToLookup)) {
                    continue;
                }
                const auto offset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx) +
                                    scanResult.startRow + pos;
                if (isVisibleNoLock(transaction, offset)) {
                    result = offset;
                    return true;
                }
            }
        }
    }
    return false;
}

void NodeTable::scanIndexColumns(main::ClientContext* context, IndexScanHelper& scanHelper,
    const NodeGroupCollection& nodeGroups_, std::optional<uint64_t> queryID) const {
    auto dataChunk = constructDataChunkForColumns(scanHelper.index->getIndexInfo().columnIDs);
    const auto scanState =
        scanHelper.initScanState(transaction::Transaction::Get(*context), dataChunk);

    const auto numNodeGroups = nodeGroups_.getNumNodeGroups();
    auto* progressBar = queryID.has_value() ? common::ProgressBar::Get(*context) : nullptr;
    if (progressBar != nullptr) {
        progressBar->addPipeline();
        progressBar->updateProgress(queryID.value(), numNodeGroups == 0 ? 1.0 : 0.01);
    }
    for (node_group_idx_t nodeGroupToScan = 0u; nodeGroupToScan < numNodeGroups;
         ++nodeGroupToScan) {
        scanState->nodeGroup = nodeGroups_.getNodeGroupNoLock(nodeGroupToScan);

        // It is possible for the node group to have no chunked groups if we are rolling back due to
        // an exception that is thrown before any chunked groups could be appended to the node group
        if (scanState->nodeGroup->getNumChunkedGroups() > 0) {
            scanState->nodeGroupIdx = nodeGroupToScan;
            scanHelper.currentNodeGroupIdx = nodeGroupToScan;
            DASSERT(scanState->nodeGroup);
            scanState->nodeGroup->initializeScanState(transaction::Transaction::Get(*context),
                *scanState);
            while (true) {
                if (const auto scanResult = scanState->nodeGroup->scan(
                        transaction::Transaction::Get(*context), *scanState);
                    !scanHelper.processScanOutput(context, scanResult, scanState->outputVectors)) {
                    break;
                }
            }
        }
        if (progressBar != nullptr) {
            progressBar->updateProgress(queryID.value(),
                static_cast<double>(nodeGroupToScan + 1) / numNodeGroups);
        }
    }
}

void NodeTable::addIndex(std::unique_ptr<Index> index) {
    addIndex(nullptr, INVALID_OID, std::move(index));
}

void NodeTable::addIndex(Transaction* transaction, oid_t indexOID, std::unique_ptr<Index> index) {
    auto* registry = storageManager != nullptr ?
                         &const_cast<StorageManager*>(storageManager)->getIndexRegistry() :
                         nullptr;
    const auto effectiveOID =
        indexOID != INVALID_OID ?
            indexOID :
            (registry != nullptr ? registry->allocateSyntheticTableIndexOID() : INVALID_OID);
    auto holder = std::make_shared<IndexHolder>(std::move(index));
    const auto indexName = holder->getName();
    const bool isTransactional = transaction != nullptr && !isLatestCommittedView(transaction);
    {
        std::unique_lock lck{indexesMtx};
        // If a visible holder with the same name already exists (including an unloaded orphan
        // left by a torn DROP INDEX whose catalog entry is gone), reject loaded duplicates and
        // retire unloaded orphans before adding the new one.
        for (auto& managed : indexes) {
            if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
                continue;
            }
            if (StringUtils::caseInsensitiveEquals(managed.holder->getName(), indexName)) {
                if (managed.holder->isLoaded()) {
                    throw RuntimeException("Index with name " + indexName + " already exists.");
                }
                managed.dropCommitTS = 0;
                managed.droppedByTxnID = INVALID_TRANSACTION;
                if (registry != nullptr) {
                    registry->retireTableIndex(managed.oid, managed.holder, 0);
                }
                break;
            }
        }
        ManagedIndex managed;
        managed.oid = effectiveOID;
        managed.holder = holder;
        if (isTransactional) {
            managed.createdByTxnID = transaction->getID();
            managed.createCommitTS = INVALID_TRANSACTION;
        } else {
            managed.createdByTxnID = 0;
            managed.createCommitTS = 0;
        }
        indexes.push_back(std::move(managed));
    }
    if (registry != nullptr && effectiveOID != INVALID_OID) {
        registry->registerTableIndex(effectiveOID, holder);
    }
    if (isTransactional) {
        transaction->pushRollbackCallback([this, holder, effectiveOID, registry](Transaction&) {
            {
                std::unique_lock lck{indexesMtx};
                std::erase_if(indexes,
                    [&](const ManagedIndex& m) { return m.holder.get() == holder.get(); });
            }
            if (registry != nullptr && effectiveOID != INVALID_OID) {
                registry->removeTableIndex(effectiveOID);
            }
            invalidateInMemPKIndex();
        });
        transaction->pushCommitCallback([this, holder](Transaction& txn) {
            const auto commitTS = txn.getCommitTS();
            {
                std::unique_lock lck{indexesMtx};
                for (auto& m : indexes) {
                    if (m.holder.get() == holder.get()) {
                        m.createdByTxnID = 0;
                        m.createCommitTS = commitTS;
                        break;
                    }
                }
            }
            invalidateInMemPKIndex(commitTS);
        });
    }
    invalidateInMemPKIndex();
    setHasChanges();
}

void NodeTable::buildIndex(main::ClientContext* context, Index& index,
    std::optional<uint64_t> queryID) {
    CommittedIndexInserter indexInserter{this, &index,
        getVisibleFunc(transaction::Transaction::Get(*context))};
    scanIndexColumns(context, indexInserter, *nodeGroups, queryID);
}

void NodeTable::buildIndexAndAdd(main::ClientContext* context, std::unique_ptr<Index> index,
    std::optional<uint64_t> queryID) {
    buildIndexAndAdd(context, nullptr, INVALID_OID, std::move(index), queryID);
}

void NodeTable::buildIndexAndAdd(main::ClientContext* context, Transaction* transaction,
    oid_t indexOID, std::unique_ptr<Index> index, std::optional<uint64_t> queryID) {
    if (getIndex(transaction, index->getName()).has_value()) {
        throw RuntimeException("Index with name " + index->getName() + " already exists.");
    }
    buildIndex(context, *index, queryID);
    addIndex(transaction, indexOID, std::move(index));
}

void NodeTable::dropIndex(const std::string& name) {
    dropIndex(nullptr, name);
}

void NodeTable::dropIndex(Transaction* transaction, const std::string& name) {
    auto* registry = storageManager != nullptr ?
                         &const_cast<StorageManager*>(storageManager)->getIndexRegistry() :
                         nullptr;
    const bool isTransactional = transaction != nullptr && !isLatestCommittedView(transaction);
    std::shared_ptr<IndexHolder> droppedHolder;
    oid_t droppedOID = INVALID_OID;
    {
        std::unique_lock lck{indexesMtx};
        for (auto& managed : indexes) {
            if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
                continue;
            }
            if (!StringUtils::caseInsensitiveEquals(managed.holder->getName(), name)) {
                continue;
            }
            if (isTransactional) {
                if (managed.droppedByTxnID != INVALID_TRANSACTION &&
                    managed.droppedByTxnID != transaction->getID()) {
                    throw CatalogException(std::format(
                        "Write-write conflict on dropping index {} on table {}.", name, tableName));
                }
                managed.droppedByTxnID = transaction->getID();
                droppedHolder = managed.holder;
                droppedOID = managed.oid;
            } else {
                managed.dropCommitTS = 0;
                managed.droppedByTxnID = INVALID_TRANSACTION;
                droppedHolder = managed.holder;
                droppedOID = managed.oid;
                if (registry != nullptr) {
                    registry->retireTableIndex(droppedOID, droppedHolder, 0);
                }
            }
            break;
        }
    }
    if (!droppedHolder) {
        return;
    }
    if (isTransactional) {
        transaction->pushRollbackCallback([this, droppedHolder](Transaction&) {
            {
                std::unique_lock lck{indexesMtx};
                for (auto& m : indexes) {
                    if (m.holder.get() == droppedHolder.get()) {
                        m.droppedByTxnID = INVALID_TRANSACTION;
                        break;
                    }
                }
            }
            invalidateInMemPKIndex();
        });
        transaction->pushCommitCallback(
            [this, droppedHolder, droppedOID, registry](Transaction& txn) {
                const auto commitTS = txn.getCommitTS();
                {
                    std::unique_lock lck{indexesMtx};
                    for (auto& m : indexes) {
                        if (m.holder.get() == droppedHolder.get()) {
                            m.droppedByTxnID = INVALID_TRANSACTION;
                            m.dropCommitTS = commitTS;
                            break;
                        }
                    }
                }
                if (registry != nullptr) {
                    registry->retireTableIndex(droppedOID, droppedHolder, commitTS);
                }
                invalidateInMemPKIndex(commitTS);
            });
    }
    invalidateInMemPKIndex();
    setHasChanges();
}

std::optional<std::reference_wrapper<IndexHolder>> NodeTable::getIndexHolder(
    const Transaction* transaction, const std::string& name) {
    std::shared_lock lck{indexesMtx};
    for (auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
            continue;
        }
        if (StringUtils::caseInsensitiveEquals(managed.holder->getName(), name)) {
            return *managed.holder;
        }
    }
    return std::nullopt;
}

std::shared_ptr<IndexHolder> NodeTable::getIndexHolderShared(const Transaction* transaction,
    const std::string& name) const {
    std::shared_lock lck{indexesMtx};
    for (const auto& managed : indexes) {
        if (!isManagedIndexVisible(managed, transaction) || managed.holder == nullptr) {
            continue;
        }
        if (StringUtils::caseInsensitiveEquals(managed.holder->getName(), name)) {
            return managed.holder;
        }
    }
    return nullptr;
}

std::optional<Index*> NodeTable::getIndex(const Transaction* transaction,
    const std::string& name) const {
    auto holder = getIndexHolderShared(transaction, name);
    if (!holder) {
        return std::nullopt;
    }
    if (holder->isLoaded()) {
        return holder->getIndex();
    }
    throw RuntimeException(std::format(
        "Index {} is not loaded yet. Please load the index before accessing it.", name));
}

std::vector<std::shared_ptr<IndexHolder>> NodeTable::getVisibleIndexHolders(
    const Transaction* transaction) const {
    std::shared_lock lck{indexesMtx};
    std::vector<std::shared_ptr<IndexHolder>> result;
    result.reserve(indexes.size());
    for (const auto& managed : indexes) {
        if (isManagedIndexVisible(managed, transaction) && managed.holder != nullptr) {
            result.push_back(managed.holder);
        }
    }
    return result;
}

bool NodeTable::hasLoadedDirectInsertIndex(const Transaction* transaction) const {
    for (const auto& indexHolder : getVisibleIndexHolders(transaction)) {
        if (indexHolder->isLoaded() && !indexHolder->needCommitInsert()) {
            return true;
        }
    }
    return false;
}

void NodeTable::serialize(Serializer& serializer) const {
    nodeGroups->serialize(serializer);
    const auto liveIndexHolders = getVisibleIndexHolders(nullptr);
    serializer.write<uint64_t>(liveIndexHolders.size());
    for (const auto& holder : liveIndexHolders) {
        holder->serialize(serializer);
    }
}

void NodeTable::deserialize(main::ClientContext* context, StorageManager* storageManager,
    Deserializer& deSer) {
    nodeGroups->deserialize(deSer, *memoryManager);
    if (nodeGroups->getNumNodeGroups() > 0) {
        // Retained dropped columns are self-describing in the checkpoint's chunk metadata.
        // Restore their types before an ADD or another pinned checkpoint uses the slots.
        const auto& columnTypes = nodeGroups->getNodeGroup(0)->getDataTypes();
        if (columnTypes.size() != columns.size()) {
            throw RuntimeException(std::format("Cannot load node table {}: checkpoint data has "
                                               "{} column slots but the catalog expects {}.",
                getTableName(), columnTypes.size(), columns.size()));
        }
        for (auto columnID = 0u; columnID < columnTypes.size(); ++columnID) {
            if (columns[columnID]->getDataType() != columnTypes[columnID]) {
                columns[columnID] = ColumnFactory::createColumn(
                    std::format("__retained_dropped_{}", columnID), columnTypes[columnID].copy(),
                    storageManager->getDataFH(), memoryManager, shadowFile, enableCompression);
            }
        }
    }
    std::vector<IndexInfo> indexInfos;
    std::vector<length_t> storageInfoBufferSizes;
    std::vector<std::unique_ptr<uint8_t[]>> storageInfoBuffers;
    std::vector<std::vector<PageRange>> ownedPageRangesList;
    uint64_t numIndexes = 0u;
    deSer.deserializeValue<uint64_t>(numIndexes);
    deSer.validateLength(numIndexes);
    indexInfos.reserve(numIndexes);
    storageInfoBufferSizes.reserve(numIndexes);
    storageInfoBuffers.reserve(numIndexes);
    ownedPageRangesList.reserve(numIndexes);
    for (uint64_t i = 0; i < numIndexes; ++i) {
        IndexInfo indexInfo = IndexInfo::deserialize(deSer);
        indexInfos.push_back(indexInfo);
        uint64_t storageInfoSize = 0u;
        deSer.deserializeValue<uint64_t>(storageInfoSize);
        deSer.validateLength(storageInfoSize);
        storageInfoBufferSizes.push_back(storageInfoSize);
        auto storageInfoBuffer = std::make_unique<uint8_t[]>(storageInfoSize);
        deSer.read(storageInfoBuffer.get(), storageInfoSize);
        storageInfoBuffers.push_back(std::move(storageInfoBuffer));
        std::vector<PageRange> ownedRanges;
        if (deSer.getStorageVersion() >= StorageVersionInfo::STORAGE_VERSION_55) {
            uint64_t trailerSize = 0u;
            deSer.deserializeValue<uint64_t>(trailerSize);
            deSer.validateLength(trailerSize);
            if (trailerSize > 0u) {
                auto trailerBuf = std::make_unique<uint8_t[]>(trailerSize);
                deSer.read(trailerBuf.get(), trailerSize);
                Deserializer trailerDeSer{
                    std::make_unique<BufferReader>(trailerBuf.get(), trailerSize)};
                uint64_t numRanges = 0u;
                trailerDeSer.deserializeValue<uint64_t>(numRanges);
                trailerDeSer.validateLength(numRanges);
                ownedRanges.reserve(numRanges);
                for (uint64_t r = 0; r < numRanges; ++r) {
                    page_idx_t startPageIdx = INVALID_PAGE_IDX;
                    page_idx_t numPages = 0u;
                    trailerDeSer.deserializeValue<page_idx_t>(startPageIdx);
                    trailerDeSer.deserializeValue<page_idx_t>(numPages);
                    ownedRanges.emplace_back(startPageIdx, numPages);
                }
                // Any unread trailing bytes belong to future fields and are skipped safely.
            }
        }
        ownedPageRangesList.push_back(std::move(ownedRanges));
    }
    auto* registry = storageManager != nullptr ? &storageManager->getIndexRegistry() : nullptr;
    {
        std::unique_lock lck{indexesMtx};
        if (registry != nullptr) {
            for (const auto& existing : indexes) {
                if (existing.dropCommitTS == INVALID_TRANSACTION && existing.oid != INVALID_OID) {
                    registry->removeTableIndex(existing.oid);
                }
            }
        }
        indexes.clear();
        indexes.reserve(indexInfos.size());
        for (auto i = 0u; i < indexInfos.size(); ++i) {
            auto holder =
                std::make_shared<IndexHolder>(indexInfos[i], std::move(storageInfoBuffers[i]),
                    storageInfoBufferSizes[i], std::move(ownedPageRangesList[i]));
            if (indexInfos[i].isBuiltin) {
                holder->load(context, storageManager);
            }
            const auto syntheticOID =
                registry != nullptr ? registry->allocateSyntheticTableIndexOID() : INVALID_OID;
            if (registry != nullptr && syntheticOID != INVALID_OID) {
                registry->registerTableIndex(syntheticOID, holder);
            }
            indexes.push_back(ManagedIndex{syntheticOID, std::move(holder)});
        }
    }
}

void NodeTable::applySemiMaskFilter(const TableScanState& state, row_idx_t startOffset,
    row_idx_t numRowsToScan, SelectionVector& selVector) {
    if (!state.semiMask || !state.semiMask->isEnabled()) {
        return;
    }
    applySemiMaskFilter(state.semiMask->range(startOffset, startOffset + numRowsToScan),
        startOffset, selVector);
}

void NodeTable::applySemiMaskFilter(const offset_vec_t& arr, row_idx_t startOffset,
    SelectionVector& selVector) {
    if (arr.empty()) {
        selVector.setSelSize(0);
    } else {
        auto stat = selVector.getMutableBuffer();
        sel_t numSelectedValues = 0;

        if (selVector.isUnfiltered()) {
            for (size_t j = 0; j < arr.size(); ++j) {
                auto temp = arr[j] - startOffset;
                stat[numSelectedValues++] = temp;
            }
        } else {
            auto selectedPos = selVector.getSelectedPositions();
            auto itr = selectedPos.begin();
            auto end = selectedPos.end();
            size_t i = 0;

            while (itr != end && i < arr.size()) {
                auto temp = arr[i] - startOffset;
                itr = std::lower_bound(itr, end, temp);

                if (itr == end) {
                    break;
                }

                if (*itr == temp) {
                    stat[numSelectedValues++] = temp;
                    ++itr;
                }
                ++i;
            }
        }

        selVector.setToFiltered(numSelectedValues);
    }
}

} // namespace storage
} // namespace lbug
