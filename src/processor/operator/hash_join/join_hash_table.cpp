#include "processor/operator/hash_join/join_hash_table.h"

#include <algorithm>
#include <atomic>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h>
#endif
#endif

#include "common/utils.h"
#include "function/comparison/comparison_functions.h"
#include "function/hash/hash_functions.h"
#include "function/hash/vector_hash_functions.h"
#include "processor/result/factorized_table.h"

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::function;

namespace lbug {
namespace processor {

JoinHashTable::JoinHashTable(MemoryManager& memoryManager, logical_type_vec_t keyTypes,
    FactorizedTableSchema tableSchema, bool matchNullKeys)
    : BaseHashTable{memoryManager, std::move(keyTypes)}, matchNullKeys{matchNullKeys} {
    constexpr uint64_t numSlotsPerBlock = HASH_BLOCK_SIZE / sizeof(slot_t);
    static_assert(numSlotsPerBlock > 0 && (numSlotsPerBlock & (numSlotsPerBlock - 1)) == 0,
        "numSlotsPerBlock must be a power of two");
    initSlotConstant(numSlotsPerBlock);
    // Prev pointer is always the last column in the table; hash is second-to-last.
    prevPtrColOffset = tableSchema.getColOffset(tableSchema.getNumColumns() - PREV_PTR_COL_IDX);
    hashColOffset = tableSchema.getColOffset(tableSchema.getNumColumns() - HASH_COL_IDX);
    factorizedTable = std::make_unique<FactorizedTable>(&memoryManager, std::move(tableSchema));
}

// Returns false if no tuple has all keys non-null. Only the unflat keys' state is compacted
// (appendVectors and the probe operator restore it); a flat key's state is left alone, since its
// producer keeps writing through that selection vector.
static bool discardNullFromKeys(const std::vector<ValueVector*>& vectors) {
    for (auto& vector : vectors) {
        if (vector->state->isFlat()) {
            const auto& selVector = vector->state->getSelVector();
            if (selVector.getSelSize() == 0 || vector->isNull(selVector[0])) {
                return false;
            }
        } else if (!ValueVector::discardNull(*vector)) {
            return false;
        }
    }
    return true;
}

static bool mayHaveNullUnflatKeys(const std::vector<ValueVector*>& keyVectors) {
    return std::any_of(keyVectors.begin(), keyVectors.end(), [](const ValueVector* vector) {
        return !vector->state->isFlat() && !vector->hasNoNullsGuarantee();
    });
}

void JoinHashTable::copySelVector(const SelectionVector& from, SelectionVector& to) {
    if (from.isUnfiltered()) {
        to.setToUnfiltered(from.getSelSize());
    } else {
        std::memcpy(to.getMutableBuffer().data(), from.getSelectedPositions().data(),
            from.getSelSize() * sizeof(sel_t));
        to.setToFiltered(from.getSelSize());
    }
}

uint64_t JoinHashTable::appendVectors(const std::vector<ValueVector*>& keyVectors,
    const std::vector<ValueVector*>& payloadVectors, DataChunkState* keyState) {
    // Discarding null keys compacts the unflat key state's selection vector, which the child
    // writes its next batch through. Compact a copy and give the child's back afterwards.
    if (matchNullKeys || !mayHaveNullUnflatKeys(keyVectors)) {
        return appendVectorsDiscardingNulls(keyVectors, payloadVectors, keyState);
    }
    if (nullFreeSelVector == nullptr) {
        nullFreeSelVector = std::make_shared<SelectionVector>(DEFAULT_VECTOR_CAPACITY);
    }
    auto childSelVector = keyState->getSelVectorShared();
    copySelVector(*childSelVector, *nullFreeSelVector);
    keyState->setSelVector(nullFreeSelVector);
    const auto numAppended = appendVectorsDiscardingNulls(keyVectors, payloadVectors, keyState);
    keyState->setSelVector(std::move(childSelVector));
    return numAppended;
}

uint64_t JoinHashTable::appendVectorsDiscardingNulls(const std::vector<ValueVector*>& keyVectors,
    const std::vector<ValueVector*>& payloadVectors, DataChunkState* keyState) {
    if (matchNullKeys) {
        if (keyState->getSelVector().getSelSize() == 0) {
            return 0;
        }
    } else if (!discardNullFromKeys(keyVectors)) {
        return 0;
    }
    auto numTuplesToAppend = keyState->getSelVector().getSelSize();
    auto appendInfos = factorizedTable->allocateFlatTupleBlocks(numTuplesToAppend);
    computeVectorHashes(keyVectors);
    auto colIdx = 0u;
    for (auto& vector : keyVectors) {
        appendVector(vector, appendInfos, colIdx++);
    }
    for (auto& vector : payloadVectors) {
        appendVector(vector, appendInfos, colIdx++);
    }
    appendVector(hashVector.get(), appendInfos, colIdx);
    factorizedTable->numTuples += numTuplesToAppend;
    return numTuplesToAppend;
}

void JoinHashTable::appendVector(ValueVector* vector,
    const std::vector<BlockAppendingInfo>& appendInfos, ft_col_idx_t colIdx) {
    auto numAppendedTuples = 0ul;
    for (auto& blockAppendInfo : appendInfos) {
        factorizedTable->copyVectorToColumn(*vector, blockAppendInfo, numAppendedTuples, colIdx);
        numAppendedTuples += blockAppendInfo.numTuplesToAppend;
    }
}

static void sortSelectedPos(ValueVector* nodeIDVector) {
    auto& selVector = nodeIDVector->state->getSelVectorUnsafe();
    auto size = selVector.getSelSize();
    auto buffer = selVector.getMutableBuffer();
    if (selVector.isUnfiltered()) {
        std::memcpy(buffer.data(), selVector.getSelectedPositions().data(), size * sizeof(sel_t));
        selVector.setToFiltered();
    }
    std::sort(buffer.begin(), buffer.begin() + size, [nodeIDVector](sel_t left, sel_t right) {
        return nodeIDVector->getValue<nodeID_t>(left) < nodeIDVector->getValue<nodeID_t>(right);
    });
}

uint64_t JoinHashTable::appendVectorWithSorting(ValueVector* keyVector,
    std::vector<ValueVector*> payloadVectors) {
    auto numTuplesToAppend = 1;
    DASSERT(keyVector->state->getSelVector().getSelSize() == 1);
    // Based on the way we are planning, we assume that the first and second vectors are both
    // nodeIDs from extending, while the first one is key, and the second one is payload.
    auto payloadNodeIDVector = payloadVectors[0];
    auto payloadsState = payloadNodeIDVector->state.get();
    if (!payloadsState->isFlat()) {
        // Sorting is only needed when the payload is unFlat (a list of values).
        sortSelectedPos(payloadNodeIDVector);
    }
    // A single appendInfo will return from `allocateFlatTupleBlocks` when numTuplesToAppend is 1.
    auto appendInfos = factorizedTable->allocateFlatTupleBlocks(numTuplesToAppend);
    DASSERT(appendInfos.size() == 1);
    auto colIdx = 0u;
    std::vector<ValueVector*> keyVectors = {keyVector};
    computeVectorHashes(keyVectors);
    factorizedTable->copyVectorToColumn(*keyVector, appendInfos[0], numTuplesToAppend, colIdx++);
    for (auto& vector : payloadVectors) {
        factorizedTable->copyVectorToColumn(*vector, appendInfos[0], numTuplesToAppend, colIdx++);
    }
    factorizedTable->copyVectorToColumn(*hashVector, appendInfos[0], numTuplesToAppend, colIdx);
    if (!payloadsState->isFlat()) {
        // TODO(Xiyang): I can no longer recall why I set to un-filtered but this is probably wrong.
        // We should set back to the un-sorted state.
        payloadsState->getSelVectorUnsafe().setToUnfiltered();
    }
    factorizedTable->numTuples += numTuplesToAppend;
    return numTuplesToAppend;
}

void JoinHashTable::allocateHashSlots(uint64_t numTuples) {
    if (numTuples == 0) {
        setMaxNumHashSlots(0);
        return;
    }
    // Check whether all tuple block addresses fit in the low 57 bits so we can safely pack a
    // 7-bit Bloom mask into bits 57..63 (disabled automatically on platforms with top-byte pointer
    // tagging such as ARM64 MTE/TBI, Android Scudo, or HWASan).
    useTaggedSlots = true;
    const auto numBytesPerTuple = getTableSchema()->getNumBytesPerTuple();
    for (const auto& block : factorizedTable->getTupleDataBlocks()) {
        const auto startAddr = packRawPtr(block->getData());
        const auto endAddr = packRawPtr(block->getData() + block->numTuples * numBytesPerTuple);
        if (((startAddr | endAddr) & ~SLOT_POINTER_MASK) != 0) {
            useTaggedSlots = false;
            break;
        }
    }
    setMaxNumHashSlots(numTuples * 2);
    auto numSlotsPerBlock = (uint64_t)1 << numSlotsPerBlockLog2;
    auto numBlocksNeeded = (maxNumHashSlots + numSlotsPerBlock - 1) / numSlotsPerBlock;
    while (hashSlotsBlocks.size() < numBlocksNeeded) {
        hashSlotsBlocks.emplace_back(std::make_unique<DataBlock>(memoryManager, HASH_BLOCK_SIZE));
    }
}

void JoinHashTable::buildHashSlots() {
    if (getNumEntries() == 0) {
        return;
    }
    const auto numBytesPerTuple = getTableSchema()->getNumBytesPerTuple();
    for (auto& tupleBlock : factorizedTable->getTupleDataBlocks()) {
        uint8_t* tuple = tupleBlock->getData();
        for (auto i = 0u; i < tupleBlock->numTuples; i++) {
            hash_t hash;
            memcpy(&hash, tuple + hashColOffset, sizeof(hash_t));
            insertEntry(tuple, hash);
            tuple += numBytesPerTuple;
        }
    }
}

void JoinHashTable::buildHashSlotsParallel() {
    if (getNumEntries() == 0) {
        return;
    }
    const auto& blocks = factorizedTable->getTupleDataBlocks();
    const auto numBlocks = blocks.size();
    const auto numBytesPerTuple = getTableSchema()->getNumBytesPerTuple();
    while (true) {
        const auto blockIdx = nextBuildBlockIdx.fetch_add(1, std::memory_order_relaxed);
        if (blockIdx >= numBlocks) {
            break;
        }
        auto& tupleBlock = blocks[blockIdx];
        uint8_t* tuple = tupleBlock->getData();
        for (auto i = 0u; i < tupleBlock->numTuples; i++) {
            hash_t hash;
            memcpy(&hash, tuple + hashColOffset, sizeof(hash_t));
            insertEntryParallel(tuple, hash);
            tuple += numBytesPerTuple;
        }
    }
}

static bool tryComputeSingleFlatHash(const ValueVector& vector, sel_t pos, hash_t& outHash) {
    if (vector.isNull(pos)) {
        outHash = NULL_HASH;
        return true;
    }
    switch (vector.dataType.getPhysicalType()) {
    case PhysicalTypeID::INT64:
        Hash::operation(vector.getValue<int64_t>(pos), outHash);
        return true;
    case PhysicalTypeID::INT32:
        Hash::operation(vector.getValue<int32_t>(pos), outHash);
        return true;
    case PhysicalTypeID::UINT64:
        Hash::operation(vector.getValue<uint64_t>(pos), outHash);
        return true;
    case PhysicalTypeID::UINT32:
        Hash::operation(vector.getValue<uint32_t>(pos), outHash);
        return true;
    case PhysicalTypeID::INTERNAL_ID:
        Hash::operation(vector.getValue<internalID_t>(pos), outHash);
        return true;
    case PhysicalTypeID::DOUBLE:
        Hash::operation(vector.getValue<double>(pos), outHash);
        return true;
    case PhysicalTypeID::FLOAT:
        Hash::operation(vector.getValue<float>(pos), outHash);
        return true;
    case PhysicalTypeID::STRING:
        Hash::operation(vector.getValue<string_t>(pos), outHash);
        return true;
    default:
        return false;
    }
}

void JoinHashTable::probe(const std::vector<ValueVector*>& keyVectors, ValueVector& hashVector,
    SelectionVector& hashSelVec, ValueVector* tmpHashResultVector, uint8_t** probedTuples) {
    DASSERT(keyVectors.size() == keyTypes.size());
    if (getNumEntries() == 0) {
        probedTuples[0] = nullptr;
        return;
    }
    if (matchNullKeys) {
        if (keyVectors[0]->state->getSelVector().getSelSize() == 0) {
            probedTuples[0] = nullptr;
            return;
        }
    } else if (!discardNullFromKeys(keyVectors)) {
        // A null flat key keeps its selection size, so drop the chain left by the previous probe.
        probedTuples[0] = nullptr;
        if (!keyVectors[0]->state->isFlat()) {
            keyVectors[0]->state->getSelVectorUnsafe().setSelSize(0);
        }
        return;
    }
    if (keyVectors.size() == 1 && keyVectors[0]->state->isFlat()) {
        const auto pos = keyVectors[0]->state->getSelVector()[0];
        hash_t hash = 0;
        if (tryComputeSingleFlatHash(*keyVectors[0], pos, hash)) {
            hashVector.setValue<hash_t>(0, hash);
            probedTuples[0] = getTupleForHash(hash);
            return;
        }
    }
    hashSelVec.setSelSize(keyVectors[0]->state->getSelVector().getSelSize());
    VectorHashFunction::computeHash(*keyVectors[0], keyVectors[0]->state->getSelVector(),
        hashVector, hashSelVec);
    for (auto i = 1u; i < keyVectors.size(); i++) {
        hashSelVec.setSelSize(keyVectors[i]->state->getSelVector().getSelSize());
        VectorHashFunction::computeHash(*keyVectors[i], keyVectors[i]->state->getSelVector(),
            *tmpHashResultVector, hashSelVec);
        VectorHashFunction::combineHash(hashVector, hashSelVec, *tmpHashResultVector, hashSelVec,
            hashVector, hashSelVec);
    }
    for (auto i = 0u; i < hashSelVec.getSelSize(); i++) {
        DASSERT(i < DEFAULT_VECTOR_CAPACITY);
        probedTuples[i] = getTupleForHash(hashVector.getValue<hash_t>(hashSelVec[i]));
    }
}

template<typename T>
static inline bool comparePrimitiveWithEntry(const ValueVector* vector, sel_t pos,
    const uint8_t* entryCol) {
    T entryVal;
    memcpy(&entryVal, entryCol, sizeof(T));
    uint8_t eq = 0;
    Equals::operation(vector->getValue<T>(pos), entryVal, eq, nullptr, nullptr);
    return eq != 0;
}

static inline bool compareFlatKeyColFast(const ValueVector* vector, sel_t pos,
    const uint8_t* entryCol, const compare_function_t& fallback) {
    switch (vector->dataType.getPhysicalType()) {
    case PhysicalTypeID::INT64:
        return comparePrimitiveWithEntry<int64_t>(vector, pos, entryCol);
    case PhysicalTypeID::INT32:
        return comparePrimitiveWithEntry<int32_t>(vector, pos, entryCol);
    case PhysicalTypeID::UINT64:
        return comparePrimitiveWithEntry<uint64_t>(vector, pos, entryCol);
    case PhysicalTypeID::UINT32:
        return comparePrimitiveWithEntry<uint32_t>(vector, pos, entryCol);
    case PhysicalTypeID::INT16:
        return comparePrimitiveWithEntry<int16_t>(vector, pos, entryCol);
    case PhysicalTypeID::INT8:
        return comparePrimitiveWithEntry<int8_t>(vector, pos, entryCol);
    case PhysicalTypeID::UINT16:
        return comparePrimitiveWithEntry<uint16_t>(vector, pos, entryCol);
    case PhysicalTypeID::UINT8:
        return comparePrimitiveWithEntry<uint8_t>(vector, pos, entryCol);
    case PhysicalTypeID::BOOL:
        return comparePrimitiveWithEntry<bool>(vector, pos, entryCol);
    case PhysicalTypeID::DOUBLE:
        return comparePrimitiveWithEntry<double>(vector, pos, entryCol);
    case PhysicalTypeID::FLOAT:
        return comparePrimitiveWithEntry<float>(vector, pos, entryCol);
    case PhysicalTypeID::INTERNAL_ID:
        return comparePrimitiveWithEntry<internalID_t>(vector, pos, entryCol);
    case PhysicalTypeID::STRING:
        return comparePrimitiveWithEntry<string_t>(vector, pos, entryCol);
    default:
        return fallback(vector, pos, entryCol);
    }
}

sel_t JoinHashTable::matchFlatKeys(const std::vector<ValueVector*>& keyVectors,
    uint8_t** probedTuples, uint8_t** matchedTuples, hash_t probeHash, bool hasProbeHash) {
    sel_t numMatchedTuples = 0;
    const auto* schema = getTableSchema();
    const auto nullMapOffset = schema->getNullMapOffset();
    const auto numKeys = keyVectors.size();
    while (probedTuples[0]) {
        if (numMatchedTuples == DEFAULT_VECTOR_CAPACITY) {
            break;
        }
        auto* currentTuple = probedTuples[0];
        probedTuples[0] = getPrevTupleValue(currentTuple);
        if (hasProbeHash) {
            hash_t tupleHash;
            memcpy(&tupleHash, currentTuple + hashColOffset, sizeof(hash_t));
            if (tupleHash != probeHash) {
                continue;
            }
        }
        bool matched = true;
        for (auto i = 0u; i < numKeys; ++i) {
            const auto* keyVector = keyVectors[i];
            const auto pos = keyVector->state->getSelVector()[0];
            const bool isKeyNull = keyVector->isNull(pos);
            const bool isEntryNull =
                factorizedTable->isNonOverflowColNull(currentTuple + nullMapOffset, i);
            if (isKeyNull && isEntryNull) {
                continue;
            }
            if (isKeyNull != isEntryNull) {
                matched = false;
                break;
            }
            if (!compareFlatKeyColFast(keyVector, pos, currentTuple + schema->getColOffset(i),
                    compareEntryFuncs[i])) {
                matched = false;
                break;
            }
        }
        if (matched) {
            matchedTuples[numMatchedTuples++] = currentTuple;
        }
    }
    return numMatchedTuples;
}

static inline void prefetchRead(const void* ptr) {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(ptr, 0, 1);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_prefetch(static_cast<const char*>(ptr), _MM_HINT_T1);
#else
    (void)ptr;
#endif
}

template<typename T>
static sel_t matchUnFlatPrimitiveKeyPass(const FactorizedTable& factorizedTable,
    const JoinHashTable& ht, const ValueVector* keyVector, uint8_t** probedTuples,
    hash_t* probeHashes, sel_t* remainingPos, sel_t& numRemaining, uint8_t** matchedTuples,
    SelectionVector& matchedTuplesSelVector, bool matchNullKeys, uint32_t nullMapOffset,
    uint64_t hashColOffset, bool advanceChains) {
    sel_t numMatchedTuples = 0;
    sel_t newNumRemaining = 0;
    const auto* keyData = reinterpret_cast<const T*>(keyVector->getData());
    const sel_t count = numRemaining;
    constexpr sel_t PREFETCH_DIST = 8;
    for (sel_t i = 0; i < count; ++i) {
        if (i + PREFETCH_DIST < count && probedTuples[i + PREFETCH_DIST] != nullptr) {
            prefetchRead(probedTuples[i + PREFETCH_DIST]);
        }
        const auto pos = remainingPos[i];
        const auto probeHash = probeHashes[i];
        const bool isKeyNull = matchNullKeys && keyVector->isNull(pos);
        const T& keyVal = keyData[pos];
        uint8_t* currentTuple = probedTuples[i];
        while (currentTuple != nullptr) {
            uint8_t* nextTuple = ht.getPrevTupleValue(currentTuple);
            hash_t tupleHash;
            memcpy(&tupleHash, currentTuple + hashColOffset, sizeof(hash_t));
            if (tupleHash == probeHash) {
                bool entryCompareResult = false;
                if (matchNullKeys) {
                    const bool isEntryNull =
                        factorizedTable.isNonOverflowColNull(currentTuple + nullMapOffset, 0);
                    if (isKeyNull && isEntryNull) {
                        entryCompareResult = true;
                    } else if (isKeyNull == isEntryNull) {
                        T entryVal;
                        memcpy(&entryVal, currentTuple, sizeof(T));
                        uint8_t eq = 0;
                        Equals::operation(keyVal, entryVal, eq, nullptr, nullptr);
                        entryCompareResult = eq != 0;
                    }
                } else {
                    T entryVal;
                    memcpy(&entryVal, currentTuple, sizeof(T));
                    uint8_t eq = 0;
                    Equals::operation(keyVal, entryVal, eq, nullptr, nullptr);
                    entryCompareResult = eq != 0;
                }
                if (entryCompareResult) {
                    matchedTuples[numMatchedTuples] = currentTuple;
                    matchedTuplesSelVector[numMatchedTuples] = pos;
                    numMatchedTuples++;
                    if (advanceChains && nextTuple != nullptr) {
                        probedTuples[newNumRemaining] = nextTuple;
                        probeHashes[newNumRemaining] = probeHash;
                        remainingPos[newNumRemaining] = pos;
                        newNumRemaining++;
                    }
                    break;
                }
            }
            currentTuple = nextTuple;
        }
    }
    numRemaining = newNumRemaining;
    return numMatchedTuples;
}

sel_t JoinHashTable::matchUnFlatKeysPass(const std::vector<ValueVector*>& keyVectors,
    uint8_t** probedTuples, hash_t* probeHashes, sel_t* remainingPos, sel_t& numRemaining,
    uint8_t** matchedTuples, SelectionVector& matchedTuplesSelVector, bool advanceChains) {
    const auto* schema = getTableSchema();
    const auto nullMapOffset = schema->getNullMapOffset();
    if (keyVectors.size() == 1) {
        switch (keyVectors[0]->dataType.getPhysicalType()) {
        case PhysicalTypeID::INT64:
            return matchUnFlatPrimitiveKeyPass<int64_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::INT32:
            return matchUnFlatPrimitiveKeyPass<int32_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::UINT64:
            return matchUnFlatPrimitiveKeyPass<uint64_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::UINT32:
            return matchUnFlatPrimitiveKeyPass<uint32_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::INTERNAL_ID:
            return matchUnFlatPrimitiveKeyPass<internalID_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::DOUBLE:
            return matchUnFlatPrimitiveKeyPass<double>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::FLOAT:
            return matchUnFlatPrimitiveKeyPass<float>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        case PhysicalTypeID::STRING:
            return matchUnFlatPrimitiveKeyPass<string_t>(*factorizedTable, *this, keyVectors[0],
                probedTuples, probeHashes, remainingPos, numRemaining, matchedTuples,
                matchedTuplesSelVector, matchNullKeys, nullMapOffset, hashColOffset, advanceChains);
        default:
            break;
        }
    }
    sel_t numMatchedTuples = 0;
    sel_t newNumRemaining = 0;
    const auto numKeys = keyVectors.size();
    const sel_t count = numRemaining;
    constexpr sel_t PREFETCH_DIST = 8;
    for (sel_t i = 0; i < count; ++i) {
        if (i + PREFETCH_DIST < count && probedTuples[i + PREFETCH_DIST] != nullptr) {
            prefetchRead(probedTuples[i + PREFETCH_DIST]);
        }
        const auto pos = remainingPos[i];
        const auto probeHash = probeHashes[i];
        uint8_t* currentTuple = probedTuples[i];
        while (currentTuple != nullptr) {
            uint8_t* nextTuple = getPrevTupleValue(currentTuple);
            hash_t tupleHash;
            memcpy(&tupleHash, currentTuple + hashColOffset, sizeof(hash_t));
            if (tupleHash == probeHash) {
                bool matched = true;
                for (auto k = 0u; k < numKeys; ++k) {
                    const auto* keyVector = keyVectors[k];
                    const bool isKeyNull = matchNullKeys && keyVector->isNull(pos);
                    const bool isEntryNull =
                        factorizedTable->isNonOverflowColNull(currentTuple + nullMapOffset, k);
                    if (isKeyNull && isEntryNull) {
                        continue;
                    }
                    if (isKeyNull != isEntryNull) {
                        matched = false;
                        break;
                    }
                    if (!compareFlatKeyColFast(keyVector, pos,
                            currentTuple + schema->getColOffset(k), compareEntryFuncs[k])) {
                        matched = false;
                        break;
                    }
                }
                if (matched) {
                    matchedTuples[numMatchedTuples] = currentTuple;
                    matchedTuplesSelVector[numMatchedTuples] = pos;
                    numMatchedTuples++;
                    if (advanceChains && nextTuple != nullptr) {
                        probedTuples[newNumRemaining] = nextTuple;
                        probeHashes[newNumRemaining] = probeHash;
                        remainingPos[newNumRemaining] = pos;
                        newNumRemaining++;
                    }
                    break;
                }
            }
            currentTuple = nextTuple;
        }
    }
    numRemaining = newNumRemaining;
    return numMatchedTuples;
}

JoinHashTable::slot_t* JoinHashTable::findHashSlotByHash(hash_t hash) const {
    auto slotIdx = getSlotIdxForHash(hash);
    return reinterpret_cast<slot_t*>(hashSlotsBlocks[slotIdx >> numSlotsPerBlockLog2]->getData() +
                                     (slotIdx & slotIdxInBlockMask) * sizeof(slot_t));
}

void JoinHashTable::insertEntry(uint8_t* tuple, hash_t hash) const {
    auto* slot = findHashSlotByHash(hash);
    const slot_t oldVal = *slot;
    const slot_t tuplePtr = packRawPtr(tuple);
    if (!useTaggedSlots) {
        setPrevTupleValue(tuple, unpackRawPtr(oldVal));
        *slot = tuplePtr;
        return;
    }
    setPrevTupleValue(tuple, unpackSlotPtr(oldVal));
    *slot = tuplePtr | (oldVal & ~SLOT_POINTER_MASK) | getBloomBit(hash);
}

static inline uint64_t atomicLoadRelaxed(uint64_t* addr) {
#if defined(__cpp_lib_atomic_ref) && __cpp_lib_atomic_ref >= 201806L
    return std::atomic_ref<uint64_t>(*addr).load(std::memory_order_relaxed);
#elif defined(_MSC_VER)
    return static_cast<uint64_t>(
        __iso_volatile_load64(reinterpret_cast<const volatile __int64*>(addr)));
#else
    return __atomic_load_n(addr, __ATOMIC_RELAXED);
#endif
}

static inline bool atomicCasWeakRelease(uint64_t* addr, uint64_t& expected, uint64_t desired) {
#if defined(__cpp_lib_atomic_ref) && __cpp_lib_atomic_ref >= 201806L
    return std::atomic_ref<uint64_t>(*addr).compare_exchange_weak(expected, desired,
        std::memory_order_release, std::memory_order_relaxed);
#elif defined(_MSC_VER)
    const uint64_t prev = static_cast<uint64_t>(
        _InterlockedCompareExchange64(reinterpret_cast<volatile long long*>(addr),
            static_cast<long long>(desired), static_cast<long long>(expected)));
    if (prev == expected) {
        return true;
    }
    expected = prev;
    return false;
#else
    return __atomic_compare_exchange_n(addr, &expected, desired, true /* weak */, __ATOMIC_RELEASE,
        __ATOMIC_RELAXED);
#endif
}

void JoinHashTable::insertEntryParallel(uint8_t* tuple, hash_t hash) const {
    auto* slot = findHashSlotByHash(hash);
    const slot_t tuplePtr = packRawPtr(tuple);
    slot_t oldVal = atomicLoadRelaxed(slot);
    if (!useTaggedSlots) {
        while (true) {
            setPrevTupleValue(tuple, unpackRawPtr(oldVal));
            if (atomicCasWeakRelease(slot, oldVal, tuplePtr)) {
                break;
            }
        }
        return;
    }
    const slot_t bloom = getBloomBit(hash);
    while (true) {
        setPrevTupleValue(tuple, unpackSlotPtr(oldVal));
        const slot_t newVal = tuplePtr | (oldVal & ~SLOT_POINTER_MASK) | bloom;
        if (atomicCasWeakRelease(slot, oldVal, newVal)) {
            break;
        }
    }
}

void JoinHashTable::computeVectorHashes(std::vector<common::ValueVector*> keyVectors) {
    BaseHashTable::computeVectorHashes(keyVectors);
}

offset_t JoinHashTable::getHashValueColOffset() const {
    return getTableSchema()->getColOffset(getTableSchema()->getNumColumns() - HASH_COL_IDX);
}

} // namespace processor
} // namespace lbug
