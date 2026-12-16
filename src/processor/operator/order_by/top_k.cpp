#include "processor/operator/order_by/top_k.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "binder/expression/expression_util.h"
#include "common/constants.h"
#include "common/system_config.h"
#include "common/type_utils.h"
#include "common/utils.h"
#include "function/binary_function_executor.h"
#include "function/comparison/comparison_functions.h"
#include "processor/execution_context.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace lbug::common;

namespace lbug {
namespace processor {

std::string TopKPrintInfo::toString() const {
    std::string result = "Order By: ";
    result += binder::ExpressionUtil::toString(keys);
    result += ", Expressions: ";
    result += binder::ExpressionUtil::toString(payloads);
    result += ", Skip: ";
    result += std::to_string(skipNum);
    result += ", Limit: ";
    result += std::to_string(limitNum);
    return result;
}

TopKSortState::TopKSortState() : numTuples{0}, memoryManager{nullptr} {
    orderByLocalState = std::make_unique<SortLocalState>();
    orderBySharedState = std::make_unique<SortSharedState>();
}

void TopKSortState::init(const OrderByDataInfo& orderByDataInfo,
    storage::MemoryManager* memoryManager_) {
    this->memoryManager = memoryManager_;
    orderBySharedState->init(orderByDataInfo);
    orderByLocalState->init(orderByDataInfo, *orderBySharedState, memoryManager_);
    numTuples = 0;
}

void TopKSortState::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    numTuples += keyVectors[0]->state->getSelVector().getSelSize();
    orderByLocalState->append(keyVectors, payloadVectors);
}

void TopKSortState::finalize() {
    orderByLocalState->finalize(*orderBySharedState);
    auto merger = std::make_unique<KeyBlockMerger>(orderBySharedState->getPayloadTables(),
        orderBySharedState->getStrKeyColInfo(), orderBySharedState->getNumBytesPerTuple());
    auto dispatcher = std::make_unique<KeyBlockMergeTaskDispatcher>();
    dispatcher->init(memoryManager, orderBySharedState->getSortedKeyBlocks(),
        orderBySharedState->getPayloadTables(), orderBySharedState->getStrKeyColInfo(),
        orderBySharedState->getNumBytesPerTuple());
    while (!dispatcher->isDoneMerge()) {
        auto keyBlockMergeMorsel = dispatcher->getMorsel();
        merger->mergeKeyBlocks(*keyBlockMergeMorsel);
        dispatcher->doneMorsel(std::move(keyBlockMergeMorsel));
    }
}

TopKKeyHeap::TopKKeyHeap(const std::vector<LogicalType>& keyTypes, std::vector<bool> isAscOrder,
    uint64_t capacity)
    : isAscOrder{std::move(isAscOrder)}, keySize{0}, capacity{capacity},
      swapBytes{isLittleEndian()} {
    encodeFunctions.reserve(keyTypes.size());
    encodingSizes.reserve(keyTypes.size());
    for (auto& type : keyTypes) {
        encode_function_t encodeFunction;
        OrderByKeyEncoder::getEncodingFunction(type.getPhysicalType(), encodeFunction);
        encodeFunctions.push_back(std::move(encodeFunction));
        encodingSizes.push_back(OrderByKeyEncoder::getEncodingSize(type));
        keySize += encodingSizes.back();
    }
    keys.resize((capacity + 1) * keySize);
    heap.reserve(capacity);
}

static bool hasFixedSizeEncoding(PhysicalTypeID typeID) {
    switch (typeID) {
    case PhysicalTypeID::BOOL:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::INT128:
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::UINT128:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::INTERVAL:
        return true;
    case PhysicalTypeID::ANY:
    case PhysicalTypeID::INTERNAL_ID:
    case PhysicalTypeID::ALP_EXCEPTION_FLOAT:
    case PhysicalTypeID::ALP_EXCEPTION_DOUBLE:
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON:
    case PhysicalTypeID::LIST:
    case PhysicalTypeID::ARRAY:
    case PhysicalTypeID::STRUCT:
    case PhysicalTypeID::POINTER:
        return false;
    }
    return false;
}

bool TopKKeyHeap::canUse(const std::vector<LogicalType>& keyTypes, uint64_t skip, uint64_t limit) {
    if (keyTypes.empty()) {
        return false;
    }
    // The heap's memory is not tracked by the MemoryManager.
    constexpr uint64_t maxCapacity = OrderByConfig::MIN_SIZE_TO_REDUCE;
    if (limit > maxCapacity || skip > maxCapacity - limit || skip + limit == 0) {
        return false;
    }
    return std::all_of(keyTypes.begin(), keyTypes.end(),
        [](const LogicalType& type) { return hasFixedSizeEncoding(type.getPhysicalType()); });
}

bool TopKKeyHeap::tryInsert(const std::vector<ValueVector*>& keyVectors) {
    auto isFull = heap.size() == capacity;
    // Until the heap is full every row gets in, so its key is encoded straight into a free slot.
    auto slot = static_cast<uint32_t>(isFull ? capacity : heap.size());
    auto key = getKey(slot);
    for (auto i = 0u; i < keyVectors.size(); i++) {
        OrderByKeyEncoder::encodeFlatValue(*keyVectors[i], encodeFunctions[i], isAscOrder[i],
            swapBytes, key);
        key += encodingSizes[i];
    }
    auto isBefore = [this](uint32_t left, uint32_t right) {
        return memcmp(getKey(left), getKey(right), keySize) < 0;
    };
    if (!isFull) {
        heap.push_back(slot);
        std::push_heap(heap.begin(), heap.end(), isBefore);
        return true;
    }
    if (memcmp(getKey(slot), getKey(heap.front()), keySize) >= 0) {
        return false;
    }
    std::pop_heap(heap.begin(), heap.end(), isBefore);
    memcpy(getKey(heap.back()), getKey(slot), keySize);
    std::push_heap(heap.begin(), heap.end(), isBefore);
    return true;
}

void TopKBuffer::init(storage::MemoryManager* memoryManager_, uint64_t skipNumber,
    uint64_t limitNumber) {
    this->memoryManager = memoryManager_;
    sortState->init(*orderByDataInfo, memoryManager_);
    this->skip = skipNumber;
    this->limit = limitNumber;
    useKeyHeap = TopKKeyHeap::canUse(orderByDataInfo->keyTypes, skip, limit);
    keyHeap.reset();
    numRowsThroughKeyHeap = 0;
    initCompareFuncs();
}

void TopKBuffer::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    if (keyVectors[0]->state->isFlat()) {
        appendFlat(keyVectors, payloadVectors);
        return;
    }
    auto originalSelState = keyVectors[0]->state->getSelVectorShared();
    if (hasBoundaryValue) {
        compareUnflatKeys(0 /* startKeyVectorIdxToCompare */, keyVectors);
        if (keyVectors[0]->state->getSelVector().getSelSize() == 0) {
            keyVectors[0]->state->setSelVector(originalSelState);
            return;
        }
    }
    sortState->append(keyVectors, payloadVectors);
    keyVectors[0]->state->setSelVector(originalSelState);
}

void TopKBuffer::appendFlat(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    if (useKeyHeap) {
        appendThroughKeyHeap(keyVectors, payloadVectors);
        return;
    }
    if (!hasBoundaryValue || compareFlatKeys(0 /* vectorIdxToCompare */, keyVectors)) {
        sortState->append(keyVectors, payloadVectors);
    }
}

void TopKBuffer::appendThroughKeyHeap(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    if (!keyHeap.has_value()) {
        keyHeap.emplace(orderByDataInfo->keyTypes, orderByDataInfo->isAscOrder, skip + limit);
    }
    if (keyHeap->tryInsert(keyVectors)) {
        sortState->append(keyVectors, payloadVectors);
    }
    // The heap only pays off until the first reduce: after it the boundary check is cheaper per
    // row.
    if (++numRowsThroughKeyHeap == getReduceThreshold()) {
        // The heap let in every row that can be among the best SKIP + LIMIT, the first
        // SKIP + LIMIT rows included, so the reduce finds the true K-th row.
        DASSERT(sortState->getNumTuples() >= skip + limit);
        reduceToTopK();
    }
}

uint64_t TopKBuffer::getReduceThreshold() const {
    return std::max(OrderByConfig::MIN_SIZE_TO_REDUCE,
        OrderByConstants::MIN_LIMIT_RATIO_TO_REDUCE * (limit + skip));
}

void TopKBuffer::reduce() {
    if (sortState->getNumTuples() < getReduceThreshold()) {
        return;
    }
    reduceToTopK();
}

void TopKBuffer::reduceToTopK() {
    // From here on the boundary value filters the rows.
    releaseKeyHeap();
    initVectors();
    sortState->finalize();
    auto newSortState = std::make_unique<TopKSortState>();
    newSortState->init(*orderByDataInfo, memoryManager);
    auto scanner = sortState->getScanner(0, skip + limit);
    while (true) {
        auto numTuplesScanned = scanner->scan(payloadVecsToScan);
        if (numTuplesScanned == 0) {
            setBoundaryValue();
            break;
        }
        newSortState->append(keyVecsToScan, payloadVecsToScan);
        std::swap(payloadVecsToScan, lastPayloadVecsToScan);
        std::swap(keyVecsToScan, lastKeyVecsToScan);
    }
    sortState = std::move(newSortState);
}

void TopKBuffer::merge(TopKBuffer* other) {
    other->finalize();
    if (other->sortState->getSharedState()->getSortedKeyBlocks()->empty()) {
        return;
    }
    initVectors();
    auto scanner = other->sortState->getScanner(0, skip + limit);
    while (scanner->scan(payloadVecsToScan) > 0) {
        sortState->append(keyVecsToScan, payloadVecsToScan);
    }
    reduce();
}

void TopKBuffer::initVectors() {
    if (!tmpVectors.empty()) {
        return;
    }
    // A tuple's lists differ in length from one unflat group to the next, so each group has its
    // own state.
    std::unordered_map<common::idx_t, std::shared_ptr<common::DataChunkState>> payloadUnflatStates;
    auto payloadFlatState = common::DataChunkState::getSingleValueDataChunkState();
    std::unordered_map<common::idx_t, std::shared_ptr<common::DataChunkState>>
        lastPayloadUnflatStates;
    auto lastPayloadFlatState = common::DataChunkState::getSingleValueDataChunkState();
    for (auto i = 0u; i < orderByDataInfo->payloadTypes.size(); i++) {
        auto type = &orderByDataInfo->payloadTypes[i];
        auto payloadVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        auto lastPayloadVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        auto column = orderByDataInfo->payloadTableSchema.getColumn(i);
        if (column->isFlat()) {
            payloadVec->setState(payloadFlatState);
            lastPayloadVec->setState(lastPayloadFlatState);
        } else {
            auto groupID = column->getGroupID();
            if (!payloadUnflatStates.contains(groupID)) {
                payloadUnflatStates[groupID] = std::make_shared<common::DataChunkState>();
                lastPayloadUnflatStates[groupID] = std::make_shared<common::DataChunkState>();
            }
            payloadVec->setState(payloadUnflatStates.at(groupID));
            lastPayloadVec->setState(lastPayloadUnflatStates.at(groupID));
        }
        payloadVecsToScan.push_back(payloadVec.get());
        lastPayloadVecsToScan.push_back(lastPayloadVec.get());
        tmpVectors.push_back(std::move(payloadVec));
        tmpVectors.push_back(std::move(lastPayloadVec));
    }
    auto boundaryState = common::DataChunkState::getSingleValueDataChunkState();
    for (auto i = 0u; i < orderByDataInfo->keyTypes.size(); ++i) {
        auto type = &orderByDataInfo->keyTypes[i];
        auto boundaryVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        boundaryVec->setState(boundaryState);
        boundaryVecs.push_back(std::move(boundaryVec));
        auto posInPayload = orderByDataInfo->keyInPayloadPos[i];
        keyVecsToScan.push_back(payloadVecsToScan[posInPayload]);
        lastKeyVecsToScan.push_back(lastPayloadVecsToScan[posInPayload]);
    }
}

template<typename FUNC>
void TopKBuffer::getSelectComparisonFunction(common::PhysicalTypeID typeID,
    vector_select_comparison_func& selectFunc) {
    common::TypeUtils::visit(
        typeID,
        [&selectFunc]<ComparableTypes T>(
            T) { selectFunc = function::BinaryFunctionExecutor::selectComparison<T, T, FUNC>; },
        [](auto) { UNREACHABLE_CODE; });
}

void TopKBuffer::initCompareFuncs() {
    compareFuncs.reserve(orderByDataInfo->isAscOrder.size());
    equalsFuncs.reserve(orderByDataInfo->isAscOrder.size());
    vector_select_comparison_func compareFunc;
    vector_select_comparison_func equalsFunc;
    for (auto i = 0u; i < orderByDataInfo->isAscOrder.size(); i++) {
        auto physicalType = orderByDataInfo->keyTypes[i].getPhysicalType();
        if (orderByDataInfo->isAscOrder[i]) {
            getSelectComparisonFunction<function::LessThan>(physicalType, compareFunc);
        } else {
            getSelectComparisonFunction<function::GreaterThan>(physicalType, compareFunc);
        }
        getSelectComparisonFunction<function::Equals>(physicalType, equalsFunc);
        compareFuncs.push_back(compareFunc);
        equalsFuncs.push_back(equalsFunc);
    }
}

void TopKBuffer::setBoundaryValue() {
    for (auto i = 0u; i < boundaryVecs.size(); i++) {
        auto boundaryVec = boundaryVecs[i].get();
        auto srcVector = lastKeyVecsToScan[i];
        auto& srcSelVector = srcVector->state->getSelVector();
        boundaryVec->copyFromVectorData(boundaryVec->state->getSelVector()[0], srcVector,
            srcSelVector[srcSelVector.getSelSize() - 1]);
        hasBoundaryValue = true;
    }
}

static bool isFlatNull(const ValueVector& vector) {
    return !vector.hasNoNullsGuarantee() && vector.isNull(vector.state->getSelVector()[0]);
}

bool TopKBuffer::isBoundaryNull(idx_t keyIdx) const {
    return isFlatNull(*boundaryVecs[keyIdx]);
}

static void appendPositionsByNull(const ValueVector& vector, bool isNull,
    SelectionVector& selVector) {
    vector.state->getSelVector().forEach([&](auto pos) {
        if (static_cast<bool>(vector.isNull(pos)) == isNull) {
            selVector[selVector.getSelSize()] = pos;
            selVector.incrementSelSize();
        }
    });
}

bool TopKBuffer::compareFlatKeys(idx_t vectorIdxToCompare,
    const std::vector<ValueVector*>& keyVectors) {
    DASSERT(!keyVectors.empty());
    const bool keyIsNull = isFlatNull(*keyVectors[vectorIdxToCompare]);
    const bool boundaryIsNull = isBoundaryNull(vectorIdxToCompare);
    if (keyIsNull && boundaryIsNull) {
        return vectorIdxToCompare < keyVectors.size() - 1 &&
               compareFlatKeys(vectorIdxToCompare + 1, keyVectors);
    }
    if (keyIsNull || boundaryIsNull) {
        return keyIsNull == nullsFirst(vectorIdxToCompare);
    }
    // Called for every row. The keys and the boundary values are flat, and a comparison of two
    // flat vectors takes a selection vector and leaves it unused.
    if (flatKeySelVector == nullptr) {
        flatKeySelVector =
            std::make_unique<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
        flatKeySelVector->setToFiltered();
    }
    if (vectorIdxToCompare < keyVectors.size() - 1 &&
        equalsFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
            *boundaryVecs[vectorIdxToCompare], *flatKeySelVector, nullptr /* dataPtr */)) {
        return compareFlatKeys(vectorIdxToCompare + 1, keyVectors);
    } else {
        return compareFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
            *boundaryVecs[vectorIdxToCompare], *flatKeySelVector, nullptr /* dataPtr */);
    }
}

void TopKBuffer::compareUnflatKeys(idx_t vectorIdxToCompare, std::vector<ValueVector*> keyVectors) {
    auto& keyVector = *keyVectors[vectorIdxToCompare];
    auto& boundaryVector = *boundaryVecs[vectorIdxToCompare];
    auto isLastKey = vectorIdxToCompare == keyVectors.size() - 1;
    auto compareSelVector =
        std::make_shared<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
    compareSelVector->setToFiltered();
    std::shared_ptr<common::SelectionVector> equalsSelVector;
    if (!isLastKey) {
        equalsSelVector =
            std::make_shared<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
        equalsSelVector->setToFiltered();
    }
    if (isBoundaryNull(vectorIdxToCompare)) {
        if (!nullsFirst(vectorIdxToCompare)) {
            appendPositionsByNull(keyVector, false /* isNull */, *compareSelVector);
        }
        if (!isLastKey) {
            appendPositionsByNull(keyVector, true /* isNull */, *equalsSelVector);
        }
    } else {
        compareFuncs[vectorIdxToCompare](keyVector, boundaryVector, *compareSelVector,
            nullptr /* dataPtr */);
        if (nullsFirst(vectorIdxToCompare) && !keyVector.hasNoNullsGuarantee()) {
            appendPositionsByNull(keyVector, true /* isNull */, *compareSelVector);
        }
        if (!isLastKey) {
            equalsFuncs[vectorIdxToCompare](keyVector, boundaryVector, *equalsSelVector,
                nullptr /* dataPtr */);
        }
    }
    if (!isLastKey && equalsSelVector->getSelSize() > 0) {
        keyVector.state->setSelVector(equalsSelVector);
        compareUnflatKeys(vectorIdxToCompare + 1, keyVectors);
        appendSelState(compareSelVector.get(), equalsSelVector.get());
    }
    keyVector.state->setSelVector(std::move(compareSelVector));
}

void TopKBuffer::appendSelState(common::SelectionVector* selVector,
    common::SelectionVector* selVectorToAppend) {
    for (auto i = 0u; i < selVectorToAppend->getSelSize(); i++) {
        selVector->operator[](selVector->getSelSize() + i) = selVectorToAppend->operator[](i);
    }
    selVector->incrementSelSize(selVectorToAppend->getSelSize());
}

void TopKLocalState::init(const OrderByDataInfo& orderByDataInfo,
    storage::MemoryManager* memoryManager, ResultSet& /*resultSet*/, uint64_t skipNumber,
    uint64_t limitNumber) {
    buffer = std::make_unique<TopKBuffer>(orderByDataInfo);
    buffer->init(memoryManager, skipNumber, limitNumber);
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void TopKLocalState::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    buffer->append(keyVectors, payloadVectors);
    buffer->reduce();
}

void TopK::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    payloadVectors.clear();
    orderByVectors.clear();
    localState = TopKLocalState();
    localState.init(info, storage::MemoryManager::Get(*context->clientContext), *resultSet,
        skipNumber, limitNumber);
    for (auto& dataPos : info.payloadsPos) {
        payloadVectors.push_back(resultSet->getValueVector(dataPos).get());
    }
    for (auto& dataPos : info.keysPos) {
        orderByVectors.push_back(resultSet->getValueVector(dataPos).get());
    }
}

void TopK::initGlobalStateInternal(ExecutionContext* context) {
    sharedState->init(info, storage::MemoryManager::Get(*context->clientContext), skipNumber,
        limitNumber);
}

void TopK::executeInternal(ExecutionContext* context) {
    while (children[0]->getNextTuple(context)) {
        for (auto i = 0u; i < resultSet->multiplicity; i++) {
            localState.append(orderByVectors, payloadVectors);
        }
    }
    localState.finalize();
    sharedState->mergeLocalState(&localState);
}

} // namespace processor
} // namespace lbug
