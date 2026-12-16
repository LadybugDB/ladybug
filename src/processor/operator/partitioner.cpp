#include "processor/operator/partitioner.h"

#include "binder/expression/expression_util.h"
#include "catalog/catalog.h"
#include "processor/execution_context.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

std::string PartitionerPrintInfo::toString() const {
    std::string result = "Indexes: ";
    result += binder::ExpressionUtil::toString(expressions);
    return result;
}

void PartitionerFunctions::partitionRelData(ValueVector* key, ValueVector* partitionIdxes) {
    DASSERT(key->state == partitionIdxes->state &&
            key->dataType.getPhysicalType() == PhysicalTypeID::INT64);
    for (auto i = 0u; i < key->state->getSelVector().getSelSize(); i++) {
        const auto pos = key->state->getSelVector()[i];
        const partition_idx_t partitionIdx =
            key->getValue<offset_t>(pos) >> StorageConfig::NODE_GROUP_SIZE_LOG2;
        partitionIdxes->setValue(pos, partitionIdx);
    }
}

void CopyPartitionerSharedState::initialize(const logical_type_vec_t& columnTypes,
    idx_t numPartitioners, const main::ClientContext* clientContext) {
    PartitionerSharedState::initialize(columnTypes, numPartitioners, clientContext);
    Partitioner::initializePartitioningStates(columnTypes, partitioningBuffers, numPartitions,
        numPartitioners);
}

void CopyPartitionerSharedState::merge(
    const std::vector<std::unique_ptr<PartitioningBuffer>>& localPartitioningStates) {
    std::unique_lock xLck{mtx};
    DASSERT(partitioningBuffers.size() == localPartitioningStates.size());
    for (auto partitioningIdx = 0u; partitioningIdx < partitioningBuffers.size();
         partitioningIdx++) {
        partitioningBuffers[partitioningIdx]->merge(*localPartitioningStates[partitioningIdx]);
    }
}

void CopyPartitionerSharedState::resetState(common::idx_t partitioningIdx) {
    PartitionerSharedState::resetState(partitioningIdx);
    partitioningBuffers[partitioningIdx].reset();
    if (partitioningIdx == 0) {
        numLocalRowsInserted.store(0, std::memory_order_relaxed);
    }
}

void PartitioningBuffer::merge(const PartitioningBuffer& localPartitioningState) const {
    DASSERT(partitions.size() == localPartitioningState.partitions.size());
    for (auto partitionIdx = 0u; partitionIdx < partitions.size(); partitionIdx++) {
        auto& sharedPartition = partitions[partitionIdx];
        auto& localPartition = localPartitioningState.partitions[partitionIdx];
        sharedPartition->merge(*localPartition);
    }
}

Partitioner::Partitioner(PartitionerInfo info, PartitionerDataInfo dataInfo,
    std::shared_ptr<CopyPartitionerSharedState> sharedState,
    std::unique_ptr<PhysicalOperator> child, uint32_t id, std::unique_ptr<OPPrintInfo> printInfo)
    : Sink{type_, std::move(child), id, std::move(printInfo)}, dataInfo{std::move(dataInfo)},
      info{std::move(info)}, sharedState{std::move(sharedState)} {
    partitionIdxes = std::make_unique<ValueVector>(LogicalTypeID::INT64);
}

void Partitioner::initGlobalStateInternal(ExecutionContext* context) {
    const auto clientContext = context->clientContext;
    // If initialization is required
    if (!sharedState->srcNodeTable) {
        auto storageManager = StorageManager::Get(*clientContext);
        auto catalog = catalog::Catalog::Get(*clientContext);
        auto transaction = transaction::Transaction::Get(*clientContext);
        auto fromTableID =
            catalog->getTableCatalogEntry(transaction, dataInfo.fromTableName)->getTableID();
        auto toTableID =
            catalog->getTableCatalogEntry(transaction, dataInfo.toTableName)->getTableID();
        sharedState->srcNodeTable = storageManager->getTable(fromTableID)->ptrCast<NodeTable>();
        sharedState->dstNodeTable = storageManager->getTable(toTableID)->ptrCast<NodeTable>();
        auto& relGroupEntry = catalog->getTableCatalogEntry(transaction, dataInfo.tableName)
                                  ->constCast<catalog::RelGroupCatalogEntry>();
        auto relEntryInfo = relGroupEntry.getRelEntryInfo(fromTableID, toTableID);
        sharedState->relTable = storageManager->getTable(relEntryInfo->oid)->ptrCast<RelTable>();
    }
    sharedState->initialize(dataInfo.columnTypes, info.infos.size(), clientContext);
}

void Partitioner::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    localState = std::make_unique<PartitionerLocalState>();
    initializePartitioningStates(dataInfo.columnTypes, localState->partitioningBuffers,
        sharedState->numPartitions, info.infos.size());
    for (const auto& evaluator : dataInfo.columnEvaluators) {
        evaluator->init(*resultSet, context->clientContext);
    }
}

DataChunk Partitioner::constructDataChunk(const std::shared_ptr<DataChunkState>& state) const {
    const auto numColumns = dataInfo.columnEvaluators.size();
    DataChunk dataChunk(numColumns, state);
    for (auto i = 0u; i < numColumns; ++i) {
        auto& evaluator = dataInfo.columnEvaluators[i];
        dataChunk.insert(i, evaluator->resultVector);
    }
    return dataChunk;
}

void Partitioner::initializePartitioningStates(const logical_type_vec_t& columnTypes,
    std::vector<std::unique_ptr<PartitioningBuffer>>& partitioningBuffers,
    const std::array<partition_idx_t, CopyPartitionerSharedState::DIRECTIONS>& numPartitions,
    idx_t numPartitioners) {
    partitioningBuffers.resize(numPartitioners);
    for (auto partitioningIdx = 0u; partitioningIdx < numPartitioners; partitioningIdx++) {
        const auto numPartition = numPartitions[partitioningIdx];
        auto partitioningBuffer = std::make_unique<PartitioningBuffer>();
        partitioningBuffer->partitions.reserve(numPartition);
        for (auto i = 0u; i < numPartition; i++) {
            partitioningBuffer->partitions.push_back(
                std::make_unique<InMemChunkedNodeGroupCollection>(LogicalType::copy(columnTypes)));
        }
        partitioningBuffers[partitioningIdx] = std::move(partitioningBuffer);
    }
}

void Partitioner::executeInternal(ExecutionContext* context) {
    const auto relOffsetVector = resultSet->getValueVector(info.relOffsetDataPos);
    auto* mm = MemoryManager::Get(*context->clientContext);
    auto* transaction = transaction::Transaction::Get(*context->clientContext);
    while (children[0]->getNextTuple(context)) {
        DASSERT(dataInfo.columnEvaluators.size() >= 2);
        const auto numRels = relOffsetVector->state->getSelVector().getSelSize();
        evaluateExpressions(numRels);

        auto* srcVec = dataInfo.columnEvaluators[0]->resultVector.get();
        auto* dstVec = dataInfo.columnEvaluators[1]->resultVector.get();
        auto& batchSel = relOffsetVector->state->getSelVector();
        std::vector<sel_t> uncommittedPositions;
        std::vector<sel_t> committedPositions;
        for (auto i = 0u; i < numRels; ++i) {
            const auto pos = batchSel[i];
            const auto srcPos = srcVec->state->isFlat() ? srcVec->state->getSelVector()[0] : pos;
            const auto dstPos = dstVec->state->isFlat() ? dstVec->state->getSelVector()[0] : pos;
            const auto srcOffset = srcVec->getValue<offset_t>(srcPos);
            const auto dstOffset = dstVec->getValue<offset_t>(dstPos);
            if (srcOffset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE ||
                dstOffset >= StorageConstants::MAX_NUM_ROWS_IN_TABLE) {
                uncommittedPositions.push_back(pos);
            } else {
                committedPositions.push_back(pos);
            }
        }

        if (!uncommittedPositions.empty()) {
            // Route rels referencing uncommitted local nodes through LocalRelTable so they remain
            // visible pre-commit and remap accurately to committed node offsets at commit time.
            auto singleState = DataChunkState::getSingleValueDataChunkState();
            ValueVector srcNodeIDVec(LogicalType::INTERNAL_ID(), mm, singleState);
            ValueVector dstNodeIDVec(LogicalType::INTERNAL_ID(), mm, singleState);
            ValueVector relIDVec(LogicalType::INTERNAL_ID(), mm, singleState);
            std::vector<std::unique_ptr<ValueVector>> propStorage;
            std::vector<ValueVector*> propVecs;
            propVecs.reserve(dataInfo.columnEvaluators.size() - 2);
            propVecs.push_back(&relIDVec);
            for (auto c = 3u; c < dataInfo.columnEvaluators.size(); ++c) {
                propStorage.push_back(
                    std::make_unique<ValueVector>(dataInfo.columnTypes[c].copy(), mm, singleState));
                propVecs.push_back(propStorage.back().get());
            }
            const auto fromTableID = sharedState->relTable->getFromNodeTableID();
            const auto toTableID = sharedState->relTable->getToNodeTableID();
            RelTableInsertState insertState(srcNodeIDVec, dstNodeIDVec, std::move(propVecs));
            std::lock_guard lck{sharedState->mtx};
            for (const auto pos : uncommittedPositions) {
                const auto srcPos =
                    srcVec->state->isFlat() ? srcVec->state->getSelVector()[0] : pos;
                const auto dstPos =
                    dstVec->state->isFlat() ? dstVec->state->getSelVector()[0] : pos;
                srcNodeIDVec.setValue<nodeID_t>(0,
                    nodeID_t{srcVec->getValue<offset_t>(srcPos), fromTableID});
                dstNodeIDVec.setValue<nodeID_t>(0,
                    nodeID_t{dstVec->getValue<offset_t>(dstPos), toTableID});
                for (auto c = 3u; c < dataInfo.columnEvaluators.size(); ++c) {
                    auto* evalVec = dataInfo.columnEvaluators[c]->resultVector.get();
                    const auto valPos =
                        evalVec->state->isFlat() ? evalVec->state->getSelVector()[0] : pos;
                    propStorage[c - 3]->resetAuxiliaryBuffer();
                    propStorage[c - 3]->copyFromVectorData(0, evalVec, valPos);
                }
                sharedState->relTable->insert(transaction, insertState);
            }
            sharedState->numLocalRowsInserted.fetch_add(uncommittedPositions.size(),
                std::memory_order_relaxed);
            if (committedPositions.empty()) {
                continue;
            }
            auto& mutSel = relOffsetVector->state->getSelVectorUnsafe();
            mutSel.setToFiltered(committedPositions.size());
            for (auto i = 0u; i < committedPositions.size(); ++i) {
                mutSel[i] = committedPositions[i];
            }
        }

        const auto numCommittedRels = relOffsetVector->state->getSelVector().getSelSize();
        auto currentRelOffset = sharedState->relTable->reserveRelOffsets(numCommittedRels);
        for (auto i = 0u; i < numCommittedRels; i++) {
            const auto pos = relOffsetVector->state->getSelVector()[i];
            relOffsetVector->setValue<offset_t>(pos, currentRelOffset++);
        }
        for (auto partitioningIdx = 0u; partitioningIdx < info.infos.size(); partitioningIdx++) {
            auto& partitionInfo = info.infos[partitioningIdx];
            auto keyVector = dataInfo.columnEvaluators[partitionInfo.keyIdx]->resultVector;
            partitionIdxes->state = keyVector->state;
            partitionInfo.partitionerFunc(keyVector.get(), partitionIdxes.get());
            auto chunkToCopyFrom = constructDataChunk(keyVector->state);
            copyDataToPartitions(*mm, partitioningIdx, chunkToCopyFrom);
        }
    }
    sharedState->merge(localState->partitioningBuffers);
}

void Partitioner::evaluateExpressions(uint64_t numRels) const {
    for (auto i = 0u; i < dataInfo.evaluateTypes.size(); ++i) {
        auto evaluator = dataInfo.columnEvaluators[i].get();
        switch (dataInfo.evaluateTypes[i]) {
        case ColumnEvaluateType::DEFAULT: {
            evaluator->evaluate(numRels);
        } break;
        default: {
            evaluator->evaluate();
        }
        }
    }
}

void Partitioner::copyDataToPartitions(MemoryManager& memoryManager,
    partition_idx_t partitioningIdx, const DataChunk& chunkToCopyFrom) const {
    std::vector<ValueVector*> vectorsToAppend;
    vectorsToAppend.reserve(chunkToCopyFrom.getNumValueVectors());
    for (auto j = 0u; j < chunkToCopyFrom.getNumValueVectors(); j++) {
        vectorsToAppend.push_back(&chunkToCopyFrom.getValueVectorMutable(j));
    }
    for (auto i = 0u; i < chunkToCopyFrom.state->getSelVector().getSelSize(); i++) {
        const auto posToCopyFrom = chunkToCopyFrom.state->getSelVector()[i];
        const auto partitionIdx = partitionIdxes->getValue<partition_idx_t>(posToCopyFrom);
        DASSERT(
            partitionIdx < localState->getPartitioningBuffer(partitioningIdx)->partitions.size());
        const auto& partition =
            localState->getPartitioningBuffer(partitioningIdx)->partitions[partitionIdx];
        partition->append(memoryManager, vectorsToAppend, i, 1);
    }
}

} // namespace processor
} // namespace lbug
