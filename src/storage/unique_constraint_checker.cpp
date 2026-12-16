#include "storage/unique_constraint_checker.h"

#include <algorithm>
#include <unordered_map>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/data_chunk/data_chunk.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/exception/runtime.h"
#include "common/system_config.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_rel_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/storage_manager.h"
#include "storage/storage_utils.h"
#include "storage/table/chunked_node_group.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/csr_chunked_node_group.h"
#include "storage/table/csr_node_group.h"
#include "storage/table/node_group_collection.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::catalog;
using namespace lbug::common;

namespace lbug {
namespace storage {

namespace {

[[noreturn]] void throwDuplicateError(const std::string& constraintName) {
    throw RuntimeException(
        std::format("Unique constraint {} violated: duplicate key.", constraintName));
}

// UNIQUE keys share ArtKey::appendExactKeyPart with the ART index, so float keys get the
// same treatment there: -0.0 encodes as +0.0 and every NaN encodes as the quiet NaN
// (see appendFloat in art_index.cpp), matching Value::operator==.
bool encodeRowKey(const std::vector<ValueVector*>& vectors, sel_t pos, std::vector<uint8_t>& out) {
    out.clear();
    for (auto* vec : vectors) {
        if (!ArtKey::appendExactKeyPart(out, vec, pos)) {
            return false;
        }
    }
    return !out.empty();
}

std::vector<ValueVector*> gatherInsertKeyVectors(
    const std::vector<UniqueConstraintChecker::ResolvedPart>& parts,
    const std::string& constraintName, [[maybe_unused]] bool isRel,
    const std::vector<ValueVector*>& propertyVectors, const ValueVector* srcNodeIDVector,
    const ValueVector* dstNodeIDVector) {
    using ResolvedPart = UniqueConstraintChecker::ResolvedPart;
    std::vector<ValueVector*> keyVectors;
    keyVectors.reserve(parts.size());
    for (const auto& part : parts) {
        if (part.kind == ResolvedPart::Kind::SRC) {
            DASSERT(isRel);
            keyVectors.push_back(const_cast<ValueVector*>(srcNodeIDVector));
        } else if (part.kind == ResolvedPart::Kind::DST) {
            DASSERT(isRel);
            keyVectors.push_back(const_cast<ValueVector*>(dstNodeIDVector));
        } else {
            if (part.propertyPosition >= propertyVectors.size()) {
                throw RuntimeException(
                    std::format("Unique constraint {} internal error: insert state has {} vectors.",
                        constraintName, propertyVectors.size()));
            }
            keyVectors.push_back(propertyVectors[part.propertyPosition]);
        }
    }
    return keyVectors;
}

bool hasNullEndpoint(const ValueVector* srcNodeIDVector, const ValueVector* dstNodeIDVector) {
    if (srcNodeIDVector != nullptr) {
        DASSERT(srcNodeIDVector->state->getSelVector().getSelSize() == 1);
        if (srcNodeIDVector->isNull(srcNodeIDVector->state->getSelVector()[0])) {
            return true;
        }
    }
    if (dstNodeIDVector != nullptr) {
        DASSERT(dstNodeIDVector->state->getSelVector().getSelSize() == 1);
        if (dstNodeIDVector->isNull(dstNodeIDVector->state->getSelVector()[0])) {
            return true;
        }
    }
    return false;
}

void scanNodeGroupsIntoArt(transaction::Transaction* transaction, NodeTable* table,
    node_group_idx_t numGroups, const std::function<NodeGroup*(node_group_idx_t)>& getGroup,
    TableScanSource source, const std::vector<column_id_t>& columnIDs,
    const std::vector<ValueVector*>& outVectors, std::shared_ptr<DataChunkState> chunkState,
    ArtPrimaryKeyIndex& art, const std::string& constraintName, bool failOnDuplicate) {
    auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, chunkState);
    scanState->setToTable(transaction, table, columnIDs, {});
    scanState->source = source;
    std::vector<uint8_t> keyBuf;
    keyBuf.reserve(columnIDs.size() * 8);
    for (node_group_idx_t groupIdx = 0; groupIdx < numGroups; groupIdx++) {
        auto* group = getGroup(groupIdx);
        if (group == nullptr || group->getNumChunkedGroups() == 0) {
            continue;
        }
        scanState->nodeGroup = group;
        scanState->nodeGroupIdx = groupIdx;
        group->initializeScanState(transaction, *scanState);
        while (true) {
            const auto res = group->scan(transaction, *scanState);
            if (res == NODE_GROUP_SCAN_EMPTY_RESULT) {
                break;
            }
            const auto& sel = chunkState->getSelVector();
            for (auto s = 0u; s < sel.getSelSize(); s++) {
                const auto pos = sel[s];
                if (!encodeRowKey(outVectors, pos, keyBuf)) {
                    continue;
                }
                if (!art.insertUniqueKey(keyBuf) && failOnDuplicate) {
                    throwDuplicateError(constraintName);
                }
            }
        }
    }
}

void scanNodeTableIntoArt(transaction::Transaction* transaction, NodeTable* table,
    const std::vector<UniqueConstraintChecker::ResolvedPart>& parts, MemoryManager* mm,
    ArtPrimaryKeyIndex& art, const std::string& constraintName, bool includeUncommitted,
    bool failOnDuplicate) {
    std::vector<column_id_t> columnIDs;
    std::vector<LogicalType> columnTypes;
    columnIDs.reserve(parts.size());
    columnTypes.reserve(parts.size());
    for (const auto& part : parts) {
        DASSERT(part.kind == UniqueConstraintChecker::ResolvedPart::Kind::PROPERTY);
        columnIDs.push_back(part.scanColumnID);
        columnTypes.push_back(table->getColumn(part.scanColumnID).getDataType().copy());
    }
    auto chunk = Table::constructDataChunk(mm, std::move(columnTypes));
    std::vector<ValueVector*> outVectors;
    outVectors.reserve(chunk.valueVectors.size());
    for (auto& vec : chunk.valueVectors) {
        outVectors.push_back(vec.get());
    }
    scanNodeGroupsIntoArt(
        transaction, table, table->getNumNodeGroups(),
        [&](node_group_idx_t idx) { return table->getNodeGroup(idx); }, TableScanSource::COMMITTED,
        columnIDs, outVectors, chunk.state, art, constraintName, failOnDuplicate);
    if (!includeUncommitted || transaction->getLocalStorage() == nullptr) {
        return;
    }
    if (auto* localTable = transaction->getLocalStorage()->getLocalTable(*table)) {
        auto& localNodeTable = localTable->cast<LocalNodeTable>();
        auto& localGroups = localNodeTable.getNodeGroups();
        for (const auto colID : columnIDs) {
            if (colID >= localNodeTable.getNumColumns()) {
                return;
            }
        }
        scanNodeGroupsIntoArt(
            transaction, table, localGroups.getNumNodeGroups(),
            [&](node_group_idx_t idx) { return localGroups.getNodeGroup(idx); },
            TableScanSource::UNCOMMITTED, columnIDs, outVectors, chunk.state, art, constraintName,
            failOnDuplicate);
    }
}

void scanRelPairIntoArt(main::ClientContext* context, transaction::Transaction* transaction,
    RelTable* pairTable, const std::vector<UniqueConstraintChecker::ResolvedPart>& parts,
    ArtPrimaryKeyIndex& art, const std::string& constraintName, bool includeUncommitted,
    bool failOnDuplicate, oid_t recordEndpointDeltaConstraintOID) {
    using ResolvedPart = UniqueConstraintChecker::ResolvedPart;
    auto mm = MemoryManager::Get(*context);
    auto storageManager = StorageManager::Get(*context);
    auto* groupEntry = Catalog::Get(*context)
                           ->getTableCatalogEntry(transaction, pairTable->getRelGroupID())
                           ->ptrCast<RelGroupCatalogEntry>();
    const auto& storedDirections = groupEntry->getRelDataDirections();
    const auto scanDirection = std::find(storedDirections.begin(), storedDirections.end(),
                                   RelDataDirection::FWD) != storedDirections.end() ?
                                   RelDataDirection::FWD :
                                   RelDataDirection::BWD;
    const auto boundIsSrc = scanDirection == RelDataDirection::FWD;
    const auto boundTableID =
        boundIsSrc ? pairTable->getFromNodeTableID() : pairTable->getToNodeTableID();
    auto* boundNodeTable = storageManager->getTable(boundTableID)->ptrCast<NodeTable>();

    std::vector<column_id_t> scanColumnIDs;
    std::vector<int64_t> scanIdx;
    scanIdx.reserve(parts.size());
    for (const auto& part : parts) {
        if (part.kind == ResolvedPart::Kind::SRC) {
            scanIdx.push_back(-1);
            continue;
        }
        scanIdx.push_back(static_cast<int64_t>(scanColumnIDs.size()));
        scanColumnIDs.push_back(part.scanColumnID);
    }
    std::vector<LogicalType> columnTypes;
    columnTypes.reserve(scanColumnIDs.size());
    for (auto columnID : scanColumnIDs) {
        columnTypes.push_back(pairTable->getColumn(columnID, scanDirection)->getDataType().copy());
    }
    auto chunk = Table::constructDataChunk(mm, std::move(columnTypes));
    std::vector<ValueVector*> outVectors;
    outVectors.reserve(chunk.valueVectors.size());
    for (auto& vec : chunk.valueVectors) {
        outVectors.push_back(vec.get());
    }
    auto boundState = std::make_shared<DataChunkState>();
    auto boundVector = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID(), mm, boundState);
    auto outState = chunk.state;
    auto scanState =
        std::make_unique<RelTableScanState>(*mm, boundVector.get(), outVectors, outState);
    scanState->setToTable(transaction, pairTable, scanColumnIDs, {}, scanDirection);
    if (!includeUncommitted) {
        scanState->localTableScanState.reset();
    }
    scanState->packedMultiParentScan = true;
    std::vector<uint8_t> keyBuf;
    keyBuf.reserve(parts.size() * 8);

    auto* localStorage = transaction->getLocalStorage();
    auto emitRowKey = [&](sel_t pos, offset_t parentOffset) {
        keyBuf.clear();
        std::vector<LocalConstraintDelta::EndpointRemapPatch> endpointPatches;
        for (auto j = 0u; j < parts.size(); j++) {
            if (parts[j].kind == ResolvedPart::Kind::SRC) {
                if (parentOffset != INVALID_OFFSET &&
                    parentOffset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                    endpointPatches.push_back(
                        LocalConstraintDelta::EndpointRemapPatch{keyBuf.size() + sizeof(table_id_t),
                            pairTable->getOwnerCatalogName(), boundTableID});
                }
                ArtKey::appendNodeIDKeyPart(keyBuf, nodeID_t{parentOffset, boundTableID});
                continue;
            }
            auto* vec = outVectors[scanIdx[j]];
            if (parts[j].kind == ResolvedPart::Kind::DST && !vec->isNull(pos)) {
                const auto dstID = vec->getValue<nodeID_t>(pos);
                if (dstID.offset != INVALID_OFFSET &&
                    dstID.offset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                    endpointPatches.push_back(
                        LocalConstraintDelta::EndpointRemapPatch{keyBuf.size() + sizeof(table_id_t),
                            pairTable->getOwnerCatalogName(), dstID.tableID});
                }
            }
            if (!ArtKey::appendExactKeyPart(keyBuf, vec, pos)) {
                return;
            }
        }
        if (keyBuf.empty()) {
            return;
        }
        if (!endpointPatches.empty() && recordEndpointDeltaConstraintOID != INVALID_OID &&
            localStorage != nullptr) {
            const auto deltaState = localStorage->lookupConstraintDelta(storageManager,
                recordEndpointDeltaConstraintOID, keyBuf);
            if (deltaState == LocalIndexLookupState::KEY_FOUND ||
                (deltaState != LocalIndexLookupState::KEY_DELETED && art.containsKey(keyBuf))) {
                if (failOnDuplicate) {
                    throwDuplicateError(constraintName);
                }
                return;
            }
            localStorage->recordConstraintInsert(storageManager, recordEndpointDeltaConstraintOID,
                constraintName, &art, keyBuf, std::move(endpointPatches));
            return;
        }
        if (!art.insertUniqueKey(keyBuf) && failOnDuplicate) {
            throwDuplicateError(constraintName);
        }
    };

    auto scanBoundOffsetRange = [&](offset_t startOffset, offset_t endOffset) {
        auto nextOffset = startOffset;
        while (nextOffset < endOffset) {
            const auto batchSize =
                std::min<row_idx_t>(DEFAULT_VECTOR_CAPACITY, endOffset - nextOffset);
            boundVector->state->setToUnflat();
            boundVector->state->getSelVectorUnsafe().setToUnfiltered(batchSize);
            for (auto i = 0u; i < batchSize; i++) {
                boundVector->setValue<nodeID_t>(i, nodeID_t{nextOffset + i, boundTableID});
            }
            nextOffset += batchSize;
            pairTable->initScanState(transaction, *scanState);
            while (pairTable->scan(transaction, *scanState)) {
                const auto& sel = scanState->outState->getSelVector();
                const auto& boundSel = boundVector->state->getSelVector();
                const auto boundSelSize = boundSel.getSelSize();
                if (boundSelSize > 1) {
                    const auto& childOffsets = scanState->packedChildOffsets;
                    DASSERT(childOffsets.size() == size_t(boundSelSize) + 1);
                    for (auto p = 0u; p < static_cast<uint32_t>(boundSelSize); ++p) {
                        const auto parentOffset = boundVector->readNodeOffset(boundSel[p]);
                        for (auto r = childOffsets[p]; r < childOffsets[p + 1]; ++r) {
                            emitRowKey(sel[r], parentOffset);
                        }
                    }
                } else {
                    const auto parentOffset = boundVector->readNodeOffset(boundSel[0]);
                    for (auto s = 0u; s < sel.getSelSize(); s++) {
                        emitRowKey(sel[s], parentOffset);
                    }
                }
            }
            scanState->restoreBoundNodeBatch();
            scanState->releaseScanPin();
        }
    };

    const auto numCommittedBoundNodes =
        boundNodeTable->getNumTotalRows(&transaction::DUMMY_TRANSACTION);
    scanBoundOffsetRange(0, numCommittedBoundNodes);
    if (includeUncommitted && transaction->getLocalStorage() != nullptr) {
        if (auto* localBoundTable =
                transaction->getLocalStorage()->getLocalTable(*boundNodeTable)) {
            const auto numLocalBoundNodes = localBoundTable->getNumTotalRows();
            if (numLocalBoundNodes > 0) {
                scanBoundOffsetRange(StorageConstants::MAX_NUM_ROWS_IN_TABLE,
                    StorageConstants::MAX_NUM_ROWS_IN_TABLE + numLocalBoundNodes);
            }
        }
    }
}

} // namespace

void RelDetachDeleteConstraintHelper::init(main::ClientContext* clientContext, RelTable* relTable,
    RelDataDirection direction, std::shared_ptr<DataChunkState> outChunkState) {
    specs.clear();
    extraColumnIDs.clear();
    extraVectors.clear();
    if (clientContext == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*clientContext);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*clientContext);
    const auto groupID = relTable->getRelGroupID();
    auto constraints = catalog->getConstraintEntries(transaction, groupID);
    if (constraints.empty()) {
        return;
    }
    context = clientContext;
    storageManager = StorageManager::Get(*clientContext);
    auto* mm = MemoryManager::Get(*clientContext);
    auto* groupEntry = catalog->getTableCatalogEntry(transaction, groupID);

    std::unordered_map<column_id_t, int64_t> colToExtraIdx;
    for (auto* constraint : constraints) {
        ConstraintSpec spec;
        spec.constraintOID = constraint->getOID();
        spec.constraintName = constraint->getConstraintName();
        spec.parts = UniqueConstraintChecker::resolveParts(groupEntry, constraint);
        spec.extraVectorIdx.reserve(spec.parts.size());
        for (const auto& part : spec.parts) {
            if (part.kind != UniqueConstraintChecker::ResolvedPart::Kind::PROPERTY) {
                spec.extraVectorIdx.push_back(-1);
                continue;
            }
            auto [it, inserted] = colToExtraIdx.emplace(part.scanColumnID,
                static_cast<int64_t>(extraColumnIDs.size()));
            if (inserted) {
                extraColumnIDs.push_back(part.scanColumnID);
                auto colType =
                    relTable->getColumn(part.scanColumnID, direction)->getDataType().copy();
                extraVectors.push_back(
                    std::make_unique<ValueVector>(std::move(colType), mm, outChunkState));
            }
            spec.extraVectorIdx.push_back(it->second);
        }
        specs.push_back(std::move(spec));
    }
}

void RelDetachDeleteConstraintHelper::appendScanColumnsAndVectors(
    std::vector<column_id_t>& columnIDs, std::vector<ValueVector*>& outVectors) const {
    for (auto i = 0u; i < extraColumnIDs.size(); ++i) {
        columnIDs.push_back(extraColumnIDs[i]);
        outVectors.push_back(extraVectors[i].get());
    }
}

void RelDetachDeleteConstraintHelper::recordDeletedEdge(const ValueVector& boundNodeIDVector,
    const ValueVector& nbrNodeIDVector, sel_t edgePos, RelDataDirection direction) const {
    if (specs.empty() || context == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* localStorage = transaction->getLocalStorage();
    const auto boundPos = boundNodeIDVector.state->getSelVector()[0];
    if (boundNodeIDVector.isNull(boundPos) || nbrNodeIDVector.isNull(edgePos)) {
        return;
    }
    const auto boundID = boundNodeIDVector.getValue<nodeID_t>(boundPos);
    const auto nbrID = nbrNodeIDVector.getValue<nodeID_t>(edgePos);
    const auto srcID = direction == RelDataDirection::FWD ? boundID : nbrID;
    const auto dstID = direction == RelDataDirection::FWD ? nbrID : boundID;

    std::vector<uint8_t> keyBuf;
    for (const auto& spec : specs) {
        keyBuf.clear();
        bool hasNull = false;
        for (auto j = 0u; j < spec.parts.size(); ++j) {
            const auto& part = spec.parts[j];
            if (part.kind == UniqueConstraintChecker::ResolvedPart::Kind::SRC) {
                ArtKey::appendNodeIDKeyPart(keyBuf, srcID);
            } else if (part.kind == UniqueConstraintChecker::ResolvedPart::Kind::DST) {
                ArtKey::appendNodeIDKeyPart(keyBuf, dstID);
            } else {
                if (!ArtKey::appendExactKeyPart(keyBuf, extraVectors[spec.extraVectorIdx[j]].get(),
                        edgePos)) {
                    hasNull = true;
                    break;
                }
            }
        }
        if (!hasNull && !keyBuf.empty()) {
            auto* committedArt = storageManager->getConstraintIndex(spec.constraintOID);
            localStorage->recordConstraintDelete(storageManager, spec.constraintOID,
                spec.constraintName, committedArt, keyBuf);
        }
    }
}

NodeDeleteConstraintHelper::NodeDeleteConstraintHelper() = default;
NodeDeleteConstraintHelper::~NodeDeleteConstraintHelper() = default;
NodeDeleteConstraintHelper::NodeDeleteConstraintHelper(
    NodeDeleteConstraintHelper&&) noexcept = default;
NodeDeleteConstraintHelper& NodeDeleteConstraintHelper::operator=(
    NodeDeleteConstraintHelper&&) noexcept = default;

void NodeDeleteConstraintHelper::init(main::ClientContext* clientContext, NodeTable* nodeTable) {
    specs.clear();
    uniqueColIDs.clear();
    outVectors.clear();
    chunk.reset();
    nodeIDVec.reset();
    committedScanState.reset();
    localScanState.reset();
    localScanStateInitialized = false;
    table = nullptr;
    storageManager = nullptr;
    tableID = INVALID_TABLE_ID;
    if (clientContext == nullptr || nodeTable == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*clientContext);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*clientContext);
    const auto tid = nodeTable->getTableID();
    auto constraints = catalog->getConstraintEntries(transaction, tid);
    if (constraints.empty()) {
        return;
    }
    table = nodeTable;
    tableID = tid;
    storageManager = StorageManager::Get(*clientContext);
    auto* mm = MemoryManager::Get(*clientContext);
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, tid);

    std::unordered_map<column_id_t, idx_t> colToIdx;
    specs.reserve(constraints.size());
    for (auto* constraint : constraints) {
        const auto parts = UniqueConstraintChecker::resolveParts(tableEntry, constraint);
        Spec spec;
        spec.constraintOID = constraint->getOID();
        spec.constraintName = constraint->getConstraintName();
        spec.partIndices.reserve(parts.size());
        for (const auto& part : parts) {
            DASSERT(part.kind == UniqueConstraintChecker::ResolvedPart::Kind::PROPERTY);
            auto [it, inserted] = colToIdx.emplace(part.scanColumnID, uniqueColIDs.size());
            if (inserted) {
                uniqueColIDs.push_back(part.scanColumnID);
            }
            spec.partIndices.push_back(it->second);
        }
        specs.push_back(std::move(spec));
    }

    std::vector<LogicalType> colTypes;
    colTypes.reserve(uniqueColIDs.size());
    for (auto colID : uniqueColIDs) {
        colTypes.push_back(nodeTable->getColumn(colID).getDataType().copy());
    }
    chunk.emplace(Table::constructDataChunk(mm, std::move(colTypes)));
    chunk->state->setToFlat();
    chunk->state->getSelVectorUnsafe().setToUnfiltered(1);
    outVectors.reserve(chunk->valueVectors.size());
    for (auto& vec : chunk->valueVectors) {
        outVectors.push_back(vec.get());
    }
    nodeIDVec = std::make_unique<ValueVector>(LogicalType::INTERNAL_ID(), mm, chunk->state);
    committedScanState =
        std::make_unique<NodeTableScanState>(nodeIDVec.get(), outVectors, chunk->state);
    committedScanState->setToTable(transaction, nodeTable, uniqueColIDs, {});
    keyBuf.reserve(uniqueColIDs.size() * 8);
}

void NodeDeleteConstraintHelper::captureNode(const transaction::Transaction* transaction,
    offset_t nodeOffset, UniqueConstraintChecker::PendingDeleteKeys& out) {
    if (specs.empty() || table == nullptr) {
        return;
    }
    out.storageManager = storageManager;
    nodeIDVec->setValue<nodeID_t>(0, nodeID_t{nodeOffset, tableID});
    NodeTableScanState* scanState = committedScanState.get();
    if (transaction->isUnCommitted(*table, nodeOffset)) {
        auto* localTable = transaction->getLocalStorage()->getLocalTable(*table);
        if (localTable == nullptr) {
            return;
        }
        const auto numLocalCols = localTable->cast<LocalNodeTable>().getNumColumns();
        for (const auto colID : uniqueColIDs) {
            if (colID >= numLocalCols) {
                return;
            }
        }
    }
    table->initScanState(const_cast<transaction::Transaction*>(transaction), *scanState, tableID,
        nodeOffset);
    if (!table->lookup<true>(transaction, *scanState)) {
        return;
    }
    for (const auto& spec : specs) {
        keyBuf.clear();
        bool hasNull = false;
        for (auto idx : spec.partIndices) {
            if (!ArtKey::appendExactKeyPart(keyBuf, outVectors[idx], 0)) {
                hasNull = true;
                break;
            }
        }
        if (!hasNull && !keyBuf.empty()) {
            out.entries.push_back(UniqueConstraintChecker::PendingDeleteKeys::Entry{
                spec.constraintOID, spec.constraintName, keyBuf});
        }
    }
}

RelDeleteConstraintHelper::RelDeleteConstraintHelper() = default;
RelDeleteConstraintHelper::~RelDeleteConstraintHelper() = default;
RelDeleteConstraintHelper::RelDeleteConstraintHelper(
    RelDeleteConstraintHelper&&) noexcept = default;
RelDeleteConstraintHelper& RelDeleteConstraintHelper::operator=(
    RelDeleteConstraintHelper&&) noexcept = default;

void RelDeleteConstraintHelper::init(main::ClientContext* clientContext, RelTable* table) {
    specs.clear();
    uniquePropCols.clear();
    uniquePropPositions.clear();
    propVectors.clear();
    propChunk.reset();
    committedLookupState.reset();
    localLookupState.reset();
    relTable = nullptr;
    storageManager = nullptr;
    if (clientContext == nullptr || table == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*clientContext);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*clientContext);
    const auto groupID = table->getRelGroupID();
    auto constraints = catalog->getConstraintEntries(transaction, groupID);
    if (constraints.empty()) {
        return;
    }
    relTable = table;
    storageManager = StorageManager::Get(*clientContext);
    auto* mm = MemoryManager::Get(*clientContext);
    auto* groupEntry = catalog->getTableCatalogEntry(transaction, groupID);

    std::unordered_map<column_id_t, idx_t> colToIdx;
    specs.reserve(constraints.size());
    for (auto* constraint : constraints) {
        Spec spec;
        spec.constraintOID = constraint->getOID();
        spec.constraintName = constraint->getConstraintName();
        spec.parts = UniqueConstraintChecker::resolveParts(groupEntry, constraint);
        spec.propIdx.reserve(spec.parts.size());
        for (const auto& part : spec.parts) {
            if (part.kind != UniqueConstraintChecker::ResolvedPart::Kind::PROPERTY) {
                spec.propIdx.push_back(-1);
                continue;
            }
            auto [it, inserted] = colToIdx.emplace(part.scanColumnID, uniquePropCols.size());
            if (inserted) {
                uniquePropCols.push_back(part.scanColumnID);
                uniquePropPositions.push_back(part.propertyPosition);
            }
            spec.propIdx.push_back(static_cast<int64_t>(it->second));
        }
        specs.push_back(std::move(spec));
    }
    keyBuf.reserve(16 + uniquePropCols.size() * 8);
    if (uniquePropCols.empty()) {
        return;
    }

    std::vector<LogicalType> propTypes;
    std::vector<column_id_t> localColIDs;
    std::vector<const Column*> committedColumns;
    propTypes.reserve(uniquePropCols.size());
    localColIDs.reserve(uniquePropCols.size());
    committedColumns.reserve(uniquePropCols.size());
    for (auto i = 0u; i < uniquePropCols.size(); ++i) {
        const auto* col = table->getColumn(uniquePropCols[i], RelDataDirection::FWD);
        propTypes.push_back(col->getDataType().copy());
        committedColumns.push_back(col);
        localColIDs.push_back(
            static_cast<column_id_t>(LOCAL_REL_ID_COLUMN_ID + uniquePropPositions[i]));
    }
    propChunk.emplace(Table::constructDataChunk(mm, std::move(propTypes)));
    propChunk->state->setToFlat();
    propChunk->state->getSelVectorUnsafe().setToUnfiltered(1);
    propVectors.reserve(propChunk->valueVectors.size());
    for (auto& vec : propChunk->valueVectors) {
        propVectors.push_back(vec.get());
    }

    committedLookupState = std::make_unique<TableScanState>(nullptr, propVectors, propChunk->state);
    committedLookupState->columnIDs = uniquePropCols;
    committedLookupState->columns = std::move(committedColumns);
    committedLookupState->nodeGroupScanState =
        std::make_unique<NodeGroupScanState>(uniquePropCols.size());

    localLookupState = std::make_unique<TableScanState>(nullptr, propVectors, propChunk->state);
    localLookupState->columnIDs = std::move(localColIDs);
    localLookupState->nodeGroupScanState =
        std::make_unique<NodeGroupScanState>(uniquePropCols.size());
}

void RelDeleteConstraintHelper::emitFromVectors(nodeID_t srcID, nodeID_t dstID,
    UniqueConstraintChecker::PendingDeleteKeys& out) {
    out.storageManager = storageManager;
    for (const auto& spec : specs) {
        keyBuf.clear();
        bool hasNull = false;
        for (auto j = 0u; j < spec.parts.size(); ++j) {
            const auto& part = spec.parts[j];
            if (part.kind == UniqueConstraintChecker::ResolvedPart::Kind::SRC) {
                ArtKey::appendNodeIDKeyPart(keyBuf, srcID);
            } else if (part.kind == UniqueConstraintChecker::ResolvedPart::Kind::DST) {
                ArtKey::appendNodeIDKeyPart(keyBuf, dstID);
            } else {
                if (!ArtKey::appendExactKeyPart(keyBuf, propVectors[spec.propIdx[j]], 0)) {
                    hasNull = true;
                    break;
                }
            }
        }
        if (!hasNull && !keyBuf.empty()) {
            out.entries.push_back(UniqueConstraintChecker::PendingDeleteKeys::Entry{
                spec.constraintOID, spec.constraintName, keyBuf});
        }
    }
}

void RelDeleteConstraintHelper::captureEndpointOnly(nodeID_t srcID, nodeID_t dstID,
    UniqueConstraintChecker::PendingDeleteKeys& out) {
    if (specs.empty()) {
        return;
    }
    DASSERT(uniquePropCols.empty());
    emitFromVectors(srcID, dstID, out);
}

void RelDeleteConstraintHelper::captureCommittedRow(const transaction::Transaction* transaction,
    const CSRNodeGroup& csrNodeGroup, CSRNodeGroupScanSource source, row_idx_t rowIdxInGroup,
    nodeID_t srcID, nodeID_t dstID, UniqueConstraintChecker::PendingDeleteKeys& out) {
    if (specs.empty()) {
        return;
    }
    if (uniquePropCols.empty()) {
        emitFromVectors(srcID, dstID, out);
        return;
    }
    if (csrNodeGroup.lookupRow(transaction, source, rowIdxInGroup, *committedLookupState,
            *committedLookupState->nodeGroupScanState, 0)) {
        emitFromVectors(srcID, dstID, out);
    }
}

void RelDeleteConstraintHelper::captureLocalRow(const transaction::Transaction* transaction,
    offset_t relOffset, nodeID_t srcID, nodeID_t dstID,
    UniqueConstraintChecker::PendingDeleteKeys& out) {
    if (specs.empty()) {
        return;
    }
    if (uniquePropCols.empty()) {
        emitFromVectors(srcID, dstID, out);
        return;
    }
    auto* localTable = transaction->getLocalStorage()->getLocalTable(*relTable);
    if (localTable == nullptr) {
        return;
    }
    auto& localRelTable = localTable->cast<LocalRelTable>();
    const auto localRow =
        static_cast<row_idx_t>(relOffset - StorageConstants::MAX_NUM_ROWS_IN_TABLE);
    auto& localNodeGroup = localRelTable.getLocalNodeGroup();
    if (localRow >= localNodeGroup.getNumRows()) {
        return;
    }
    localLookupState->rowIdxVector->setValue<row_idx_t>(0, localRow);
    if (localNodeGroup.lookup(&transaction::DUMMY_TRANSACTION, *localLookupState)) {
        emitFromVectors(srcID, dstID, out);
    }
}

std::vector<UniqueConstraintChecker::ResolvedPart> UniqueConstraintChecker::resolveParts(
    TableCatalogEntry* tableEntry, const std::vector<property_id_t>& propertyIDs) {
    std::vector<ResolvedPart> parts;
    const auto properties = tableEntry->getProperties();
    for (auto propertyID : propertyIDs) {
        if (propertyID == ConstraintCatalogEntry::SRC_ENDPOINT_ID) {
            parts.push_back(
                ResolvedPart{ResolvedPart::Kind::SRC, INVALID_COLUMN_ID, INVALID_COLUMN_ID});
            continue;
        }
        if (propertyID == ConstraintCatalogEntry::DST_ENDPOINT_ID) {
            parts.push_back(
                ResolvedPart{ResolvedPart::Kind::DST, NBR_ID_COLUMN_ID, INVALID_COLUMN_ID});
            continue;
        }
        uint32_t position = INVALID_COLUMN_ID;
        for (auto i = 0u; i < properties.size(); i++) {
            if (tableEntry->getPropertyID(properties[i].getName()) == propertyID) {
                position = i;
                break;
            }
        }
        if (position == INVALID_COLUMN_ID) {
            throw RuntimeException(std::format(
                "Unique constraint internal error: property ID {} not found in table {}.",
                propertyID, tableEntry->getName()));
        }
        const auto columnID = tableEntry->getColumnID(properties[position].getName());
        parts.push_back(ResolvedPart{ResolvedPart::Kind::PROPERTY, columnID, position});
    }
    return parts;
}

std::vector<UniqueConstraintChecker::ResolvedPart> UniqueConstraintChecker::resolveParts(
    TableCatalogEntry* tableEntry, const ConstraintCatalogEntry* constraint) {
    return resolveParts(tableEntry, constraint->getPropertyIDs());
}

std::unique_ptr<ArtPrimaryKeyIndex> UniqueConstraintChecker::buildConstraintIndex(
    main::ClientContext* context, TableCatalogEntry* tableEntry,
    const std::vector<ResolvedPart>& parts, const std::string& constraintName,
    bool includeUncommitted, bool failOnDuplicate, const transaction::Transaction* overrideTxn,
    oid_t recordEndpointDeltaConstraintOID) {
    auto art =
        ArtPrimaryKeyIndex::createUniqueConstraintIndex(constraintName, tableEntry->getTableID());
    if (parts.empty()) {
        return art;
    }
    auto* transaction = overrideTxn != nullptr ?
                            const_cast<transaction::Transaction*>(overrideTxn) :
                            transaction::Transaction::Get(*context);
    auto* mm = MemoryManager::Get(*context);
    auto* storageManager = StorageManager::Get(*context);
    if (tableEntry->getTableType() == TableType::NODE) {
        auto* nodeTable = storageManager->getTable(tableEntry->getTableID())->ptrCast<NodeTable>();
        scanNodeTableIntoArt(transaction, nodeTable, parts, mm, *art, constraintName,
            includeUncommitted, failOnDuplicate);
        return art;
    }
    auto& relGroupEntry = tableEntry->constCast<RelGroupCatalogEntry>();
    for (const auto& pairInfo : relGroupEntry.getRelEntryInfos()) {
        auto* pairTable = storageManager->getTable(pairInfo.oid)->ptrCast<RelTable>();
        scanRelPairIntoArt(context, transaction, pairTable, parts, *art, constraintName,
            includeUncommitted, failOnDuplicate, recordEndpointDeltaConstraintOID);
    }
    return art;
}

void UniqueConstraintChecker::buildMissingConstraintIndexesOnOpen(
    main::ClientContext& clientContext) {
    auto* catalog = Catalog::Get(clientContext);
    auto* storageManager = StorageManager::Get(clientContext);
    if (catalog == nullptr || storageManager == nullptr) {
        return;
    }
    auto* openTxn = &transaction::DUMMY_CHECKPOINT_TRANSACTION;
    for (auto* constraint : catalog->getConstraintEntries(openTxn)) {
        if (storageManager->getConstraintIndex(constraint->getOID()) != nullptr) {
            continue;
        }
        if (!catalog->containsTable(openTxn, constraint->getTableID())) {
            continue;
        }
        auto* tableEntry = catalog->getTableCatalogEntry(openTxn, constraint->getTableID());
        const auto parts = resolveParts(tableEntry, constraint);
        auto built =
            buildConstraintIndex(&clientContext, tableEntry, parts, constraint->getConstraintName(),
                false /* includeUncommitted */, false /* failOnDuplicate */, openTxn);
        built->markDirty();
        storageManager->addConstraintIndex(constraint->getOID(), std::move(built));
    }
}

ArtPrimaryKeyIndex* UniqueConstraintChecker::getConstraintIndex(main::ClientContext* context,
    const ConstraintCatalogEntry* constraint) {
    return StorageManager::Get(*context)->getConstraintIndex(constraint->getOID());
}

void UniqueConstraintChecker::rebuildTableConstraintIndexes(main::ClientContext* context,
    TableCatalogEntry* tableEntry, bool stageInLocalStorage) {
    auto* transaction = transaction::Transaction::Get(*context);
    auto* catalog = Catalog::Get(*context);
    auto constraints = catalog->getConstraintEntries(transaction, tableEntry->getTableID());
    if (constraints.empty()) {
        return;
    }
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    for (auto* constraint : constraints) {
        const auto parts = resolveParts(tableEntry, constraint);
        auto rebuilt =
            buildConstraintIndex(context, tableEntry, parts, constraint->getConstraintName(),
                true /* includeUncommitted */, false /* failOnDuplicate */);
        const auto constraintOID = constraint->getOID();
        auto oldIndex = storageManager->replaceConstraintIndex(constraintOID, std::move(rebuilt));
        if (stageInLocalStorage && localStorage != nullptr) {
            localStorage->clearConstraintDelta(storageManager, constraintOID);
            transaction->pushRollbackCallback(
                [storageManager, constraintOID, oldIndex](transaction::Transaction&) {
                    storageManager->restoreConstraintIndexOnRollback(constraintOID, oldIndex);
                });
            if (oldIndex != nullptr) {
                transaction->pushCommitCallback(
                    [storageManager, oldIndex](transaction::Transaction& txn) {
                        storageManager->retireConstraintIndex(oldIndex, txn.getCommitTS());
                    });
            }
        } else if (oldIndex != nullptr) {
            storageManager->retireConstraintIndex(oldIndex, 0);
        }
    }
}

void UniqueConstraintChecker::checkInsert(main::ClientContext* context, Table* table,
    const std::vector<ValueVector*>& propertyVectors, const ValueVector* srcNodeIDVector,
    const ValueVector* dstNodeIDVector) {
    if (context == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->isRecovery()) {
        return;
    }
    auto* catalog = Catalog::Get(*context);
    const bool isRel = table->getTableType() == TableType::REL;
    const auto targetTableID =
        isRel ? table->ptrCast<RelTable>()->getRelGroupID() : table->getTableID();
    auto constraints = catalog->getConstraintEntries(transaction, targetTableID);
    if (constraints.empty()) {
        return;
    }
    if (isRel && hasNullEndpoint(srcNodeIDVector, dstNodeIDVector)) {
        return;
    }
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, targetTableID);
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    for (auto* constraint : constraints) {
        const auto parts = resolveParts(tableEntry, constraint);
        auto keyVectors = gatherInsertKeyVectors(parts, constraint->getConstraintName(), isRel,
            propertyVectors, srcNodeIDVector, dstNodeIDVector);
        const auto key = ArtKey::encodeCompositeSelected(keyVectors);
        if (!key.has_value()) {
            continue;
        }
        auto* committedArt = getConstraintIndex(context, constraint);
        DASSERT(committedArt != nullptr);
        const auto deltaState =
            localStorage != nullptr ?
                localStorage->lookupConstraintDelta(storageManager, constraint->getOID(), *key) :
                LocalIndexLookupState::KEY_NOT_EXIST;
        if (deltaState == LocalIndexLookupState::KEY_FOUND) {
            throwDuplicateError(constraint->getConstraintName());
        }
        if (deltaState != LocalIndexLookupState::KEY_DELETED && committedArt != nullptr &&
            committedArt->containsKey(*key)) {
            throwDuplicateError(constraint->getConstraintName());
        }
    }
}

void UniqueConstraintChecker::recordInsert(main::ClientContext* context, Table* table,
    const std::vector<ValueVector*>& propertyVectors, const ValueVector* srcNodeIDVector,
    const ValueVector* dstNodeIDVector) {
    if (context == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*context);
    const bool isRel = table->getTableType() == TableType::REL;
    const auto targetTableID =
        isRel ? table->ptrCast<RelTable>()->getRelGroupID() : table->getTableID();
    auto constraints = catalog->getConstraintEntries(transaction, targetTableID);
    if (constraints.empty()) {
        return;
    }
    if (isRel && hasNullEndpoint(srcNodeIDVector, dstNodeIDVector)) {
        return;
    }
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, targetTableID);
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    for (auto* constraint : constraints) {
        const auto parts = resolveParts(tableEntry, constraint);
        auto keyVectors = gatherInsertKeyVectors(parts, constraint->getConstraintName(), isRel,
            propertyVectors, srcNodeIDVector, dstNodeIDVector);
        std::vector<uint8_t> keyBuf;
        keyBuf.reserve(keyVectors.size() * 8);
        std::vector<LocalConstraintDelta::EndpointRemapPatch> endpointPatches;
        bool hasNull = keyVectors.empty();
        for (auto i = 0u; i < keyVectors.size(); ++i) {
            auto* vec = keyVectors[i];
            if (vec == nullptr) {
                hasNull = true;
                break;
            }
            DASSERT(vec->state->getSelVector().getSelSize() == 1);
            const auto pos = vec->state->getSelVector()[0];
            if (vec->isNull(pos)) {
                hasNull = true;
                break;
            }
            if (isRel && (parts[i].kind == ResolvedPart::Kind::SRC ||
                             parts[i].kind == ResolvedPart::Kind::DST)) {
                const auto nodeID = vec->getValue<nodeID_t>(pos);
                if (nodeID.offset != INVALID_OFFSET &&
                    nodeID.offset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                    endpointPatches.push_back(
                        LocalConstraintDelta::EndpointRemapPatch{keyBuf.size() + sizeof(table_id_t),
                            table->getOwnerCatalogName(), nodeID.tableID});
                }
            }
            if (!ArtKey::appendExactKeyPart(keyBuf, vec, pos)) {
                hasNull = true;
                break;
            }
        }
        if (hasNull || keyBuf.empty()) {
            continue;
        }
        auto* committedArt = getConstraintIndex(context, constraint);
        localStorage->recordConstraintInsert(storageManager, constraint->getOID(),
            constraint->getConstraintName(), committedArt, keyBuf, std::move(endpointPatches));
    }
}

UniqueConstraintChecker::PendingDeleteKeys UniqueConstraintChecker::prepareNodeDelete(
    main::ClientContext* context, NodeTable* table, offset_t nodeOffset,
    NodeDeleteConstraintHelper* helper) {
    PendingDeleteKeys result;
    if (context == nullptr) {
        return result;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return result;
    }
    if (helper != nullptr) {
        helper->captureNode(transaction, nodeOffset, result);
        return result;
    }
    NodeDeleteConstraintHelper oneShot;
    oneShot.init(context, table);
    oneShot.captureNode(transaction, nodeOffset, result);
    return result;
}

void UniqueConstraintChecker::commitPreparedDelete(main::ClientContext* context,
    PendingDeleteKeys&& pending) {
    if (pending.empty() || context == nullptr) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* localStorage = transaction->getLocalStorage();
    for (const auto& entry : pending.entries) {
        auto* committedArt = pending.storageManager->getConstraintIndex(entry.constraintOID);
        localStorage->recordConstraintDelete(pending.storageManager, entry.constraintOID,
            entry.constraintName, committedArt, entry.key);
    }
}

void UniqueConstraintChecker::checkAndRecordNodeBatchInsert(main::ClientContext* context,
    NodeTable* table, const InMemChunkedNodeGroup& chunkedGroup,
    const std::vector<column_id_t>& insertColumnIDs, const std::vector<idx_t>& outputDataColumns,
    offset_t numRowsWritten) {
    if (context == nullptr || numRowsWritten == 0) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*context);
    const auto tableID = table->getTableID();
    auto constraints = catalog->getConstraintEntries(transaction, tableID);
    if (constraints.empty()) {
        return;
    }
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, tableID);
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    auto* mm = MemoryManager::Get(*context);

    for (auto* constraint : constraints) {
        auto* committedArt = getConstraintIndex(context, constraint);
        DASSERT(committedArt != nullptr);
        const auto parts = resolveParts(tableEntry, constraint);
        std::vector<const ColumnChunkData*> keyChunks;
        keyChunks.reserve(parts.size());
        std::vector<LogicalType> keyTypes;
        keyTypes.reserve(parts.size());
        for (const auto& part : parts) {
            DASSERT(part.kind == ResolvedPart::Kind::PROPERTY);
            const auto it =
                std::find(insertColumnIDs.begin(), insertColumnIDs.end(), part.scanColumnID);
            DASSERT(it != insertColumnIDs.end());
            const auto chunkIdx =
                outputDataColumns[static_cast<idx_t>(std::distance(insertColumnIDs.begin(), it))];
            const auto& chunkData = chunkedGroup.getColumnChunk(chunkIdx);
            keyChunks.push_back(&chunkData);
            keyTypes.push_back(chunkData.getDataType().copy());
        }
        auto dataChunk = Table::constructDataChunk(mm, std::move(keyTypes));
        std::vector<ValueVector*> keyVecs;
        keyVecs.reserve(dataChunk.valueVectors.size());
        for (auto& vec : dataChunk.valueVectors) {
            keyVecs.push_back(vec.get());
        }
        std::vector<uint8_t> keyBuf;
        keyBuf.reserve(parts.size() * 8);
        for (offset_t start = 0; start < numRowsWritten; start += DEFAULT_VECTOR_CAPACITY) {
            const auto batchSize =
                std::min<offset_t>(DEFAULT_VECTOR_CAPACITY, numRowsWritten - start);
            dataChunk.state->getSelVectorUnsafe().setToUnfiltered(batchSize);
            for (auto c = 0u; c < keyChunks.size(); ++c) {
                keyChunks[c]->scan(*keyVecs[c], start, batchSize);
            }
            for (auto i = 0u; i < batchSize; ++i) {
                if (!encodeRowKey(keyVecs, static_cast<sel_t>(i), keyBuf)) {
                    continue;
                }
                if (!localStorage->checkAndRecordConstraintKey(storageManager, constraint->getOID(),
                        constraint->getConstraintName(), committedArt, keyBuf, true /* isBulk */)) {
                    throwDuplicateError(constraint->getConstraintName());
                }
            }
        }
    }
}

void UniqueConstraintChecker::checkAndRecordNodeRangeInsert(main::ClientContext* context,
    NodeTable* table, offset_t startOffset, offset_t endOffset) {
    if (context == nullptr || startOffset >= endOffset) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*context);
    const auto tableID = table->getTableID();
    auto constraints = catalog->getConstraintEntries(transaction, tableID);
    if (constraints.empty()) {
        return;
    }
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, tableID);
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    auto* mm = MemoryManager::Get(*context);

    for (auto* constraint : constraints) {
        auto* committedArt = getConstraintIndex(context, constraint);
        DASSERT(committedArt != nullptr);
        const auto parts = resolveParts(tableEntry, constraint);
        std::vector<column_id_t> colIDs;
        std::vector<LogicalType> colTypes;
        colIDs.reserve(parts.size());
        colTypes.reserve(parts.size());
        for (const auto& part : parts) {
            colIDs.push_back(part.scanColumnID);
            colTypes.push_back(table->getColumn(part.scanColumnID).getDataType().copy());
        }
        auto chunk = Table::constructDataChunk(mm, std::move(colTypes));
        std::vector<ValueVector*> outVecs;
        outVecs.reserve(chunk.valueVectors.size());
        for (auto& vec : chunk.valueVectors) {
            outVecs.push_back(vec.get());
        }
        auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVecs, chunk.state);
        scanState->setToTable(transaction, table, colIDs, {});
        scanState->source = TableScanSource::COMMITTED;
        const auto firstGroup = StorageUtils::getNodeGroupIdx(startOffset);
        const auto lastGroup = StorageUtils::getNodeGroupIdx(endOffset - 1);
        std::vector<uint8_t> keyBuf;
        keyBuf.reserve(parts.size() * 8);
        for (auto groupIdx = firstGroup;
             groupIdx <= lastGroup && groupIdx < table->getNumNodeGroups(); ++groupIdx) {
            auto* group = table->getNodeGroup(groupIdx);
            if (group == nullptr || group->getNumChunkedGroups() == 0) {
                continue;
            }
            const auto groupStart = StorageUtils::getStartOffsetOfNodeGroup(groupIdx);
            const auto rangeStartInGroup = startOffset > groupStart ? startOffset - groupStart : 0;
            const auto rangeEndInGroup =
                std::min<offset_t>(group->getNumRows(), endOffset - groupStart);
            if (rangeStartInGroup >= rangeEndInGroup) {
                continue;
            }
            scanState->nodeGroup = group;
            scanState->nodeGroupIdx = groupIdx;
            group->initializeScanState(transaction, *scanState);
            for (offset_t posInGroup = rangeStartInGroup; posInGroup < rangeEndInGroup;
                 posInGroup += DEFAULT_VECTOR_CAPACITY) {
                const auto numToScan =
                    std::min<offset_t>(DEFAULT_VECTOR_CAPACITY, rangeEndInGroup - posInGroup);
                const auto scanRes = group->scan(transaction, *scanState, posInGroup, numToScan);
                if (scanRes == NODE_GROUP_SCAN_EMPTY_RESULT) {
                    continue;
                }
                const auto& sel = chunk.state->getSelVector();
                for (auto s = 0u; s < sel.getSelSize(); ++s) {
                    if (!encodeRowKey(outVecs, sel[s], keyBuf)) {
                        continue;
                    }
                    if (!localStorage->checkAndRecordConstraintKey(storageManager,
                            constraint->getOID(), constraint->getConstraintName(), committedArt,
                            keyBuf, true /* isBulk */)) {
                        throwDuplicateError(constraint->getConstraintName());
                    }
                }
            }
        }
    }
}

void UniqueConstraintChecker::checkAndRecordRelBatchInsert(main::ClientContext* context,
    RelTable* relTable, const InMemChunkedCSRNodeGroup& chunkedGroup,
    const InMemChunkedCSRHeader& csrHeader, offset_t startNodeOffset, offset_t numNodes,
    const std::vector<column_id_t>& insertColumnIDs, const std::vector<idx_t>& outputDataColumns) {
    if (context == nullptr || numNodes == 0) {
        return;
    }
    auto* transaction = transaction::Transaction::Get(*context);
    if (transaction == nullptr || transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* catalog = Catalog::Get(*context);
    const auto groupID = relTable->getRelGroupID();
    auto constraints = catalog->getConstraintEntries(transaction, groupID);
    if (constraints.empty()) {
        return;
    }
    auto* groupEntry = catalog->getTableCatalogEntry(transaction, groupID);
    auto* storageManager = StorageManager::Get(*context);
    auto* localStorage = transaction->getLocalStorage();
    auto* mm = MemoryManager::Get(*context);
    const auto fromTableID = relTable->getFromNodeTableID();

    for (auto* constraint : constraints) {
        auto* committedArt = getConstraintIndex(context, constraint);
        DASSERT(committedArt != nullptr);
        const auto parts = resolveParts(groupEntry, constraint);
        std::vector<const ColumnChunkData*> keyChunks;
        std::vector<LogicalType> keyTypes;
        std::vector<int64_t> partToVecIdx;
        partToVecIdx.reserve(parts.size());
        for (const auto& part : parts) {
            if (part.kind == ResolvedPart::Kind::SRC) {
                partToVecIdx.push_back(-1);
                continue;
            }
            const auto it =
                std::find(insertColumnIDs.begin(), insertColumnIDs.end(), part.scanColumnID);
            DASSERT(it != insertColumnIDs.end());
            const auto chunkIdx =
                outputDataColumns[static_cast<idx_t>(std::distance(insertColumnIDs.begin(), it))];
            const auto& chunkData = chunkedGroup.getColumnChunk(chunkIdx);
            partToVecIdx.push_back(static_cast<int64_t>(keyChunks.size()));
            keyChunks.push_back(&chunkData);
            keyTypes.push_back(chunkData.getDataType().copy());
        }
        auto dataChunk = Table::constructDataChunk(mm, std::move(keyTypes));
        std::vector<ValueVector*> keyVecs;
        keyVecs.reserve(dataChunk.valueVectors.size());
        for (auto& vec : dataChunk.valueVectors) {
            keyVecs.push_back(vec.get());
        }
        std::vector<uint8_t> keyBuf;
        keyBuf.reserve(parts.size() * 8);

        for (offset_t nodeIdx = 0; nodeIdx < numNodes; ++nodeIdx) {
            const auto len = csrHeader.getCSRLength(nodeIdx);
            if (len == 0) {
                continue;
            }
            const auto srcNodeID = nodeID_t{startNodeOffset + nodeIdx, fromTableID};
            const auto startRow = csrHeader.getStartCSROffset(nodeIdx);
            for (offset_t offsetInList = 0; offsetInList < len;
                 offsetInList += DEFAULT_VECTOR_CAPACITY) {
                const auto batchSize =
                    std::min<offset_t>(DEFAULT_VECTOR_CAPACITY, len - offsetInList);
                dataChunk.state->getSelVectorUnsafe().setToUnfiltered(batchSize);
                for (auto c = 0u; c < keyChunks.size(); ++c) {
                    keyChunks[c]->scan(*keyVecs[c], startRow + offsetInList, batchSize);
                }
                for (auto i = 0u; i < batchSize; ++i) {
                    keyBuf.clear();
                    bool hasNull = false;
                    for (auto p = 0u; p < parts.size(); ++p) {
                        if (parts[p].kind == ResolvedPart::Kind::SRC) {
                            ArtKey::appendNodeIDKeyPart(keyBuf, srcNodeID);
                        } else if (!ArtKey::appendExactKeyPart(keyBuf, keyVecs[partToVecIdx[p]],
                                       i)) {
                            hasNull = true;
                            break;
                        }
                    }
                    if (hasNull || keyBuf.empty()) {
                        continue;
                    }
                    if (!localStorage->checkAndRecordConstraintKey(storageManager,
                            constraint->getOID(), constraint->getConstraintName(), committedArt,
                            keyBuf, true /* isBulk */)) {
                        throwDuplicateError(constraint->getConstraintName());
                    }
                }
            }
        }
    }
}

} // namespace storage
} // namespace lbug
