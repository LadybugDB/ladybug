#include "processor/result/factorized_table.h"

#include <array>
#include <cstdint>
#include <type_traits>

#include "common/assert.h"
#include "common/exception/runtime.h"
#include "common/null_buffer.h"
#include "common/types/string_t.h"
#include "common/vector/auxiliary_buffer.h"
#include "common/vector/value_vector.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

#if defined(__GNUC__) || defined(__clang__)
#define LBUG_PREFETCH_READ(addr) __builtin_prefetch((addr), 0, 1)
#else
#define LBUG_PREFETCH_READ(addr) ((void)0)
#endif

namespace {

constexpr uint64_t PREFETCH_DISTANCE = 8;

inline bool isFixedWidthRowType(PhysicalTypeID physicalType) {
    switch (physicalType) {
    case PhysicalTypeID::STRUCT:
    case PhysicalTypeID::ARRAY:
    case PhysicalTypeID::LIST:
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON:
        return false;
    default:
        return true;
    }
}

inline bool isStringRowType(PhysicalTypeID physicalType) {
    return physicalType == PhysicalTypeID::STRING || physicalType == PhysicalTypeID::JSON;
}

template<typename Func>
inline void dispatchFixedWidth(uint32_t valueSize, Func&& func) {
    switch (valueSize) {
    case 1:
        func(std::integral_constant<uint32_t, 1>{});
        break;
    case 2:
        func(std::integral_constant<uint32_t, 2>{});
        break;
    case 4:
        func(std::integral_constant<uint32_t, 4>{});
        break;
    case 8:
        func(std::integral_constant<uint32_t, 8>{});
        break;
    case 16:
        func(std::integral_constant<uint32_t, 16>{});
        break;
    default:
        func(valueSize);
        break;
    }
}

inline void copyStringToRowData(const string_t& srcStr, uint8_t* rowData,
    InMemOverflowBuffer* rowOverflowBuffer) {
    // Default-construct so bytes past len are always zeroed for short strings (MSan/byte-equality).
    string_t dstStr;
    if (string_t::isShortString(srcStr.len)) {
        dstStr.setShortString(srcStr);
    } else {
        dstStr.overflowPtr =
            reinterpret_cast<uint64_t>(rowOverflowBuffer->allocateSpace(srcStr.len));
        dstStr.setLongString(srcStr);
    }
    memcpy(rowData, &dstStr, sizeof(string_t));
}

inline void copyStringFromRowData(const uint8_t* rowData, string_t& dstStr,
    InMemOverflowBuffer* overflowBuf) {
    string_t srcStr;
    memcpy(&srcStr, rowData, sizeof(string_t));
    if (string_t::isShortString(srcStr.len)) {
        dstStr.setShortString(srcStr);
    } else {
        dstStr.overflowPtr = reinterpret_cast<uint64_t>(overflowBuf->allocateSpace(srcStr.len));
        dstStr.setLongString(srcStr);
    }
}

} // namespace

static constexpr uint64_t ZERO_ON_CLAIM_GRANULE = 4096;

DataBlock::DataBlock(storage::MemoryManager* mm, uint64_t size, bool zeroOnClaim)
    : numTuples{0}, freeSize{size}, numUninitializedBytes{zeroOnClaim ? size : 0} {
    block = mm->allocateBuffer(!zeroOnClaim /* initializeToZero */, size);
}

DataBlock::~DataBlock() = default;

uint8_t* DataBlock::getData() const {
    return block->getBuffer().data();
}
std::span<uint8_t> DataBlock::getSizedData() const {
    return block->getBuffer();
}
uint8_t* DataBlock::getWritableData() const {
    return block->getBuffer().last(freeSize).data();
}
void DataBlock::zeroClaimedBytes() {
    auto size = block->getBuffer().size();
    auto zeroStart = size - numUninitializedBytes;
    auto claimedEnd = size - freeSize;
    auto zeroEnd = std::min<uint64_t>(size,
        (claimedEnd + ZERO_ON_CLAIM_GRANULE - 1) / ZERO_ON_CLAIM_GRANULE * ZERO_ON_CLAIM_GRANULE);
    memset(getData() + zeroStart, 0, zeroEnd - zeroStart);
    numUninitializedBytes = size - zeroEnd;
}
void DataBlock::truncate(uint64_t numBytes) {
    auto size = block->getBuffer().size();
    DASSERT(numBytes <= size - freeSize);
    freeSize = size - numBytes;
    numUninitializedBytes = freeSize;
}
void DataBlock::resetNumTuplesAndFreeSize() {
    freeSize = block->getBuffer().size();
    numUninitializedBytes = freeSize;
    numTuples = 0;
}
void DataBlock::resetToZero() {
    memset(block->getBuffer().data(), 0, block->getBuffer().size() - numUninitializedBytes);
}

void DataBlock::preventDestruction() {
    block->preventDestruction();
}

void DataBlock::copyTuples(DataBlock* blockToCopyFrom, ft_tuple_idx_t tupleIdxToCopyFrom,
    DataBlock* blockToCopyInto, ft_tuple_idx_t tupleIdxToCopyTo, uint32_t numTuplesToCopy,
    uint32_t numBytesPerTuple) {
    const auto totalBytes = static_cast<size_t>(numTuplesToCopy) * numBytesPerTuple;
    if (totalBytes > 0) {
        memmove(blockToCopyInto->getData() + (tupleIdxToCopyTo * numBytesPerTuple),
            blockToCopyFrom->getData() + (tupleIdxToCopyFrom * numBytesPerTuple), totalBytes);
    }
    blockToCopyInto->numTuples += numTuplesToCopy;
    blockToCopyInto->freeSize -= totalBytes;
    blockToCopyInto->numUninitializedBytes =
        std::min(blockToCopyInto->numUninitializedBytes, blockToCopyInto->freeSize);
}

void DataBlockCollection::merge(DataBlockCollection& other) {
    if (blocks.empty()) {
        append(std::move(other.blocks));
        return;
    }
    // Pop up the old last block first, and then push back blocks from other into the vector.
    auto oldLastBlock = std::move(blocks.back());
    blocks.pop_back();
    append(std::move(other.blocks));
    // Insert back tuples in the old last block to the new last block.
    auto newLastBlock = blocks.back().get();
    auto numTuplesToAppendIntoNewLastBlock =
        std::min(numTuplesPerBlock - newLastBlock->numTuples, oldLastBlock->numTuples);
    DataBlock::copyTuples(oldLastBlock.get(), 0, newLastBlock, newLastBlock->numTuples,
        numTuplesToAppendIntoNewLastBlock, numBytesPerTuple);
    // If any tuples left in the old last block, shift them to the beginning, and push the old last
    // block back.
    auto numTuplesLeftForNewBlock = oldLastBlock->numTuples - numTuplesToAppendIntoNewLastBlock;
    if (numTuplesLeftForNewBlock > 0) {
        auto tupleIdxInOldLastBlock = numTuplesToAppendIntoNewLastBlock;
        oldLastBlock->resetNumTuplesAndFreeSize();
        DataBlock::copyTuples(oldLastBlock.get(), tupleIdxInOldLastBlock, oldLastBlock.get(), 0,
            numTuplesLeftForNewBlock, numBytesPerTuple);
        blocks.push_back(std::move(oldLastBlock));
    }
}

FactorizedTable::FactorizedTable(MemoryManager* memoryManager, FactorizedTableSchema tableSchema)
    : memoryManager{memoryManager}, tableSchema{std::move(tableSchema)}, numTuples{0} {
    if (!this->tableSchema.isEmpty()) {
        inMemOverflowBuffer = std::make_unique<InMemOverflowBuffer>(memoryManager);
        auto numBytesPerTuple = this->tableSchema.getNumBytesPerTuple();
        if (numBytesPerTuple > TEMP_PAGE_SIZE) {
            // I realize it's unlikely to trigger this case because the fixed size part for
            // a column is always small. A quick calculation, assume average column size is 16 bytes
            // then we need more than 16K column to test this. I choose to throw exception until
            // we encounter a use case.
            throw RuntimeException(
                "Trying to allocate for a large tuple of size greater than 256KB. "
                "Allocation is disabled for performance reason.");
        }
        flatTupleBlockSize = TEMP_PAGE_SIZE;
        numFlatTuplesPerBlock = flatTupleBlockSize / numBytesPerTuple;
        flatTupleBlockCollection =
            std::make_unique<DataBlockCollection>(numBytesPerTuple, numFlatTuplesPerBlock);
        unFlatTupleBlockCollection = std::make_unique<DataBlockCollection>();
    }
}

FactorizedTable::~FactorizedTable() {
    if (!preventDestruction) {
        return;
    }
    flatTupleBlockCollection->preventDestruction();
    unFlatTupleBlockCollection->preventDestruction();
    inMemOverflowBuffer->preventDestruction();
}

template<typename Callback>
void FactorizedTable::allocateFlatTupleBlocks(uint64_t numTuplesToAppend, Callback&& onBlock) {
    const auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    while (numTuplesToAppend > 0) {
        if (flatTupleBlockCollection->needAllocation(numBytesPerTuple)) {
            auto newBlock = std::make_unique<DataBlock>(memoryManager, flatTupleBlockSize,
                true /* zeroOnClaim */);
            flatTupleBlockCollection->append(std::move(newBlock));
        }
        auto* block = flatTupleBlockCollection->getLastBlock();
        const auto numTuplesInCurBlock =
            std::min(numTuplesToAppend, block->freeSize / numBytesPerTuple);
        onBlock(BlockAppendingInfo{block->claim(numTuplesInCurBlock * numBytesPerTuple),
            numTuplesInCurBlock});
        block->numTuples += numTuplesInCurBlock;
        numTuplesToAppend -= numTuplesInCurBlock;
    }
}

void FactorizedTable::append(const std::vector<ValueVector*>& vectors) {
    const auto numTuplesToAppend = computeNumTuplesToAppend(vectors);
    constexpr size_t STACK_APPEND_CAPACITY = 4;
    std::array<BlockAppendingInfo, STACK_APPEND_CAPACITY> stackInfos{
        BlockAppendingInfo{nullptr, 0}, BlockAppendingInfo{nullptr, 0},
        BlockAppendingInfo{nullptr, 0}, BlockAppendingInfo{nullptr, 0}};
    std::vector<BlockAppendingInfo> heapInfos;
    size_t numAppendInfos = 0;
    allocateFlatTupleBlocks(numTuplesToAppend, [&](const BlockAppendingInfo& info) {
        if (heapInfos.empty() && numAppendInfos < STACK_APPEND_CAPACITY) {
            stackInfos[numAppendInfos++] = info;
        } else {
            if (heapInfos.empty()) {
                heapInfos.assign(stackInfos.begin(), stackInfos.begin() + numAppendInfos);
            }
            heapInfos.push_back(info);
        }
    });
    const std::span<const BlockAppendingInfo> appendInfos =
        heapInfos.empty() ? std::span<const BlockAppendingInfo>(stackInfos.data(), numAppendInfos) :
                            std::span<const BlockAppendingInfo>(heapInfos.data(), heapInfos.size());
    for (auto i = 0u; i < vectors.size(); i++) {
        auto numAppendedTuples = 0ul;
        for (const auto& blockAppendInfo : appendInfos) {
            copyVectorToColumn(*vectors[i], blockAppendInfo, numAppendedTuples, i);
            numAppendedTuples += blockAppendInfo.numTuplesToAppend;
        }
        DASSERT(numAppendedTuples == numTuplesToAppend);
    }
    numTuples += numTuplesToAppend;
}

void FactorizedTable::resize(uint64_t numTuples) {
    if (numTuples > this->numTuples) {
        // Fill remaining space in the current last block before allocating new blocks so every
        // non-last block stays packed with numFlatTuplesPerBlock tuples.
        allocateFlatTupleBlocks(numTuples - this->numTuples, [](const BlockAppendingInfo&) {});
    } else {
        auto numTuplesRemaining = numTuples;
        DASSERT(flatTupleBlockCollection->getBlocks().size() == 1);
        // TODO: It always adds to the end, so this will leave empty blocks in the middle if it's
        // reused
        for (auto& block : flatTupleBlockCollection->getBlocks()) {
            block->numTuples =
                std::min(static_cast<uint32_t>(numTuplesRemaining), numFlatTuplesPerBlock);
            block->truncate(block->numTuples * tableSchema.getNumBytesPerTuple());
            numTuplesRemaining -= block->numTuples;
        }
        DASSERT(numTuplesRemaining == 0);
    }
    this->numTuples = numTuples;
}
uint8_t* FactorizedTable::appendEmptyTuple() {
    auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    if (flatTupleBlockCollection->needAllocation(numBytesPerTuple)) {
        auto newBlock =
            std::make_unique<DataBlock>(memoryManager, flatTupleBlockSize, true /* zeroOnClaim */);
        flatTupleBlockCollection->append(std::move(newBlock));
    }
    auto block = flatTupleBlockCollection->getLastBlock();
    uint8_t* tuplePtr = block->claim(numBytesPerTuple);
    block->numTuples++;
    numTuples++;
    return tuplePtr;
}

void FactorizedTable::scan(std::span<ValueVector*> vectors, ft_tuple_idx_t tupleIdx,
    uint64_t numTuplesToScan, std::span<ft_col_idx_t> colIdxesToScan) const {
    DASSERT(tupleIdx + numTuplesToScan <= numTuples);
    DASSERT(vectors.size() == colIdxesToScan.size());
    if (numTuplesToScan == 0) {
        for (auto i = 0u; i < colIdxesToScan.size(); i++) {
            auto* vector = vectors[i];
            vector->resetAuxiliaryBuffer();
            const ft_col_idx_t colIdx = colIdxesToScan[i];
            if (!vector->state->isFlat()) {
                vector->state->getSelVectorUnsafe().setSelSize(0);
                if (hasNoNullGuarantee(colIdx)) {
                    vector->setAllNonNull();
                }
            }
        }
        return;
    }
    const auto [startBlockIdx, startOffsetInBlock] = getBlockIdxAndTupleIdxInBlock(tupleIdx);
    uint8_t* firstTuplePtr = flatTupleBlockCollection->getBlock(startBlockIdx)->getData() +
                             startOffsetInBlock * tableSchema.getNumBytesPerTuple();
    for (auto i = 0u; i < colIdxesToScan.size(); i++) {
        auto* vector = vectors[i];
        vector->resetAuxiliaryBuffer();
        const ft_col_idx_t colIdx = colIdxesToScan[i];
        if (tableSchema.getColumn(colIdx)->isFlat()) {
            DASSERT(!(vector->state->isFlat() && numTuplesToScan > 1));
            if (vector->state->isFlat()) {
                readFlatColToFlatVector(firstTuplePtr, colIdx, *vector,
                    vector->state->getSelVector()[0]);
            } else {
                readFlatColContiguousToUnflatVector(startBlockIdx, startOffsetInBlock, colIdx,
                    *vector, numTuplesToScan);
            }
        } else {
            DASSERT(!vector->state->isFlat() && numTuplesToScan == 1);
            readUnflatCol(&firstTuplePtr, colIdx, *vector);
        }
    }
}

void FactorizedTable::lookup(std::span<ValueVector*> vectors,
    std::span<ft_col_idx_t> colIdxesToScan, uint8_t** tuplesToRead, uint64_t startPos,
    uint64_t numTuplesToRead) const {
    DASSERT(vectors.size() == colIdxesToScan.size());
    for (auto i = 0u; i < colIdxesToScan.size(); i++) {
        auto vector = vectors[i];
        // TODO(Xiyang/Ziyi): we should set up a rule about when to reset. Should it be in operator?
        vector->resetAuxiliaryBuffer();
        ft_col_idx_t colIdx = colIdxesToScan[i];
        if (tableSchema.getColumn(colIdx)->isFlat()) {
            DASSERT(!(vector->state->isFlat() && numTuplesToRead > 1));
            readFlatCol(tuplesToRead + startPos, colIdx, *vector, numTuplesToRead);
        } else {
            // If the caller wants to read an unflat column from factorizedTable, the vector
            // must be unflat and the numTuplesToScan should be 1.
            DASSERT(!vector->state->isFlat() && numTuplesToRead == 1);
            readUnflatCol(tuplesToRead + startPos, colIdx, *vector);
        }
    }
}

void FactorizedTable::lookup(std::vector<ValueVector*>& vectors, const SelectionVector* selVector,
    std::vector<ft_col_idx_t>& colIdxesToScan, uint8_t* tupleToRead) const {
    DASSERT(vectors.size() == colIdxesToScan.size());
    for (auto i = 0u; i < colIdxesToScan.size(); i++) {
        vectors[i]->resetAuxiliaryBuffer();
        ft_col_idx_t colIdx = colIdxesToScan[i];
        if (tableSchema.getColumn(colIdx)->isFlat()) {
            readFlatCol(&tupleToRead, colIdx, *vectors[i], 1);
        } else {
            readUnflatCol(tupleToRead, *selVector, colIdx, *vectors[i]);
        }
    }
}

void FactorizedTable::lookup(std::vector<ValueVector*>& vectors,
    std::vector<ft_col_idx_t>& colIdxesToScan, std::vector<ft_tuple_idx_t>& tupleIdxesToRead,
    uint64_t startPos, uint64_t numTuplesToRead) const {
    DASSERT(vectors.size() == colIdxesToScan.size());
    DASSERT(numTuplesToRead > 0);
    if (numTuplesToRead <= DEFAULT_VECTOR_CAPACITY) {
        std::array<uint8_t*, DEFAULT_VECTOR_CAPACITY> stackTuples;
        for (auto i = 0u; i < numTuplesToRead; i++) {
            stackTuples[i] = getTuple(tupleIdxesToRead[i + startPos]);
        }
        lookup(vectors, colIdxesToScan, stackTuples.data(), 0 /* startPos */, numTuplesToRead);
        return;
    }
    auto tuplesToRead = std::make_unique<uint8_t*[]>(numTuplesToRead);
    for (auto i = 0u; i < numTuplesToRead; i++) {
        tuplesToRead[i] = getTuple(tupleIdxesToRead[i + startPos]);
    }
    lookup(vectors, colIdxesToScan, tuplesToRead.get(), 0 /* startPos */, numTuplesToRead);
}

void FactorizedTable::mergeMayContainNulls(FactorizedTable& other) {
    for (auto i = 0u; i < other.tableSchema.getNumColumns(); i++) {
        if (!other.hasNoNullGuarantee(i)) {
            tableSchema.setMayContainsNullsToTrue(i);
        }
    }
}

void FactorizedTable::merge(FactorizedTable& other) {
    DASSERT(tableSchema == other.tableSchema);
    if (other.numTuples == 0) {
        return;
    }
    mergeMayContainNulls(other);
    unFlatTupleBlockCollection->append(std::move(other.unFlatTupleBlockCollection));
    flatTupleBlockCollection->merge(*other.flatTupleBlockCollection);
    inMemOverflowBuffer->merge(*other.inMemOverflowBuffer);
    numTuples += other.numTuples;
}

bool FactorizedTable::hasUnflatCol() const {
    for (uint32_t i = 0; i < tableSchema.getNumColumns(); i++) {
        if (!tableSchema.getColumn(i)->isFlat()) {
            return true;
        }
    }
    return false;
}

uint64_t FactorizedTable::getTotalNumFlatTuples() const {
    if (numTuples == 0) {
        return 0;
    }
    // Collect the byte offset of one representative column per distinct unflat group.
    constexpr size_t STACK_GROUP_CAPACITY = 16;
    std::array<idx_t, STACK_GROUP_CAPACITY> seenGroupsStack;
    std::array<ft_col_offset_t, STACK_GROUP_CAPACITY> unflatOffsetsStack;
    size_t numUnflatGroups = 0;
    std::vector<idx_t> seenGroupsHeap;
    std::vector<ft_col_offset_t> unflatOffsetsHeap;

    const auto numCols = tableSchema.getNumColumns();
    for (uint32_t i = 0; i < numCols; i++) {
        const auto* column = tableSchema.getColumn(i);
        if (column->isFlat()) {
            continue;
        }
        const auto groupID = column->getGroupID();
        bool alreadySeen = false;
        if (seenGroupsHeap.empty()) {
            for (size_t j = 0; j < numUnflatGroups; j++) {
                if (seenGroupsStack[j] == groupID) {
                    alreadySeen = true;
                    break;
                }
            }
            if (!alreadySeen) {
                if (numUnflatGroups < STACK_GROUP_CAPACITY) {
                    seenGroupsStack[numUnflatGroups] = groupID;
                    unflatOffsetsStack[numUnflatGroups] = tableSchema.getColOffset(i);
                    numUnflatGroups++;
                } else {
                    seenGroupsHeap.assign(seenGroupsStack.begin(),
                        seenGroupsStack.begin() + numUnflatGroups);
                    unflatOffsetsHeap.assign(unflatOffsetsStack.begin(),
                        unflatOffsetsStack.begin() + numUnflatGroups);
                    seenGroupsHeap.push_back(groupID);
                    unflatOffsetsHeap.push_back(tableSchema.getColOffset(i));
                }
            }
        } else {
            for (auto seen : seenGroupsHeap) {
                if (seen == groupID) {
                    alreadySeen = true;
                    break;
                }
            }
            if (!alreadySeen) {
                seenGroupsHeap.push_back(groupID);
                unflatOffsetsHeap.push_back(tableSchema.getColOffset(i));
            }
        }
    }

    if (numUnflatGroups == 0 && unflatOffsetsHeap.empty()) {
        return numTuples;
    }

    const std::span<const ft_col_offset_t> unflatOffsets =
        unflatOffsetsHeap.empty() ?
            std::span<const ft_col_offset_t>(unflatOffsetsStack.data(), numUnflatGroups) :
            std::span<const ft_col_offset_t>(unflatOffsetsHeap.data(), unflatOffsetsHeap.size());
    const auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    uint64_t totalNumFlatTuples = 0;
    for (const auto& block : flatTupleBlockCollection->getBlocks()) {
        const uint8_t* tuplePtr = block->getData();
        const auto blockTuples = block->numTuples;
        if (unflatOffsets.size() == 1) {
            const auto offset = unflatOffsets[0];
            for (uint32_t i = 0; i < blockTuples; i++) {
                overflow_value_t overflowValue;
                memcpy(&overflowValue, tuplePtr + offset, sizeof(overflow_value_t));
                totalNumFlatTuples += overflowValue.numElements;
                tuplePtr += numBytesPerTuple;
            }
        } else {
            for (uint32_t i = 0; i < blockTuples; i++) {
                uint64_t flatTuples = 1;
                for (auto offset : unflatOffsets) {
                    overflow_value_t overflowValue;
                    memcpy(&overflowValue, tuplePtr + offset, sizeof(overflow_value_t));
                    flatTuples *= overflowValue.numElements;
                }
                totalNumFlatTuples += flatTuples;
                tuplePtr += numBytesPerTuple;
            }
        }
    }
    return totalNumFlatTuples;
}

uint64_t FactorizedTable::getNumFlatTuples(ft_tuple_idx_t tupleIdx) const {
    constexpr size_t STACK_GROUP_CAPACITY = 16;
    std::array<idx_t, STACK_GROUP_CAPACITY> seenGroupsStack;
    size_t numSeen = 0;
    std::vector<idx_t> seenGroupsHeap;
    uint64_t numFlatTuples = 1;
    const uint8_t* tupleBuffer = getTuple(tupleIdx);
    for (uint32_t i = 0; i < tableSchema.getNumColumns(); i++) {
        const auto* column = tableSchema.getColumn(i);
        if (!column->isFlat()) {
            const auto groupID = column->getGroupID();
            bool alreadySeen = false;
            if (seenGroupsHeap.empty()) {
                for (size_t j = 0; j < numSeen; j++) {
                    if (seenGroupsStack[j] == groupID) {
                        alreadySeen = true;
                        break;
                    }
                }
                if (!alreadySeen) {
                    if (numSeen < STACK_GROUP_CAPACITY) {
                        seenGroupsStack[numSeen++] = groupID;
                    } else {
                        seenGroupsHeap.assign(seenGroupsStack.begin(),
                            seenGroupsStack.begin() + numSeen);
                        seenGroupsHeap.push_back(groupID);
                    }
                }
            } else {
                for (auto seen : seenGroupsHeap) {
                    if (seen == groupID) {
                        alreadySeen = true;
                        break;
                    }
                }
                if (!alreadySeen) {
                    seenGroupsHeap.push_back(groupID);
                }
            }
            if (!alreadySeen) {
                overflow_value_t overflowValue;
                memcpy(&overflowValue, tupleBuffer, sizeof(overflow_value_t));
                numFlatTuples *= overflowValue.numElements;
            }
        }
        tupleBuffer += column->getNumBytes();
    }
    return numFlatTuples;
}

uint8_t* FactorizedTable::getTuple(ft_tuple_idx_t tupleIdx) const {
    DASSERT(tupleIdx < numTuples);
    auto [blockIdx, tupleIdxInBlock] = getBlockIdxAndTupleIdxInBlock(tupleIdx);
    auto buffer = flatTupleBlockCollection->getBlock(blockIdx)->getSizedData();
    // Check that the end of the block doesn't overflow the buffer
    DASSERT((tupleIdxInBlock + 1) * tableSchema.getNumBytesPerTuple() <= buffer.size());
    return buffer.data() + tupleIdxInBlock * tableSchema.getNumBytesPerTuple();
}

void FactorizedTable::updateFlatCell(uint8_t* tuplePtr, ft_col_idx_t colIdx,
    ValueVector* valueVector, uint32_t pos) {
    auto nullBuffer = tuplePtr + tableSchema.getNullMapOffset();
    if (valueVector->isNull(pos)) {
        setNonOverflowColNull(nullBuffer, colIdx);
    } else {
        valueVector->copyToRowData(pos, tuplePtr + tableSchema.getColOffset(colIdx),
            inMemOverflowBuffer.get());
        NullBuffer::setNoNull(nullBuffer, colIdx);
    }
}

bool FactorizedTable::isOverflowColNull(const uint8_t* nullBuffer, ft_tuple_idx_t tupleIdx,
    ft_col_idx_t colIdx) const {
    DASSERT(colIdx < tableSchema.getNumColumns());
    if (tableSchema.getColumn(colIdx)->hasNoNullGuarantee()) {
        return false;
    }
    return NullBuffer::isNull(nullBuffer, tupleIdx);
}

bool FactorizedTable::isNonOverflowColNull(const uint8_t* nullBuffer, ft_col_idx_t colIdx) const {
    DASSERT(colIdx < tableSchema.getNumColumns());
    if (tableSchema.getColumn(colIdx)->hasNoNullGuarantee()) {
        return false;
    }
    return NullBuffer::isNull(nullBuffer, colIdx);
}

bool FactorizedTable::isNonOverflowColNull(ft_tuple_idx_t tupleIdx, ft_col_idx_t colIdx) const {
    DASSERT(colIdx < tableSchema.getNumColumns());
    if (tableSchema.getColumn(colIdx)->hasNoNullGuarantee()) {
        return false;
    }
    return NullBuffer::isNull(getTuple(tupleIdx) + tableSchema.getNullMapOffset(), colIdx);
}

void FactorizedTable::setNonOverflowColNull(uint8_t* nullBuffer, ft_col_idx_t colIdx) {
    NullBuffer::setNull(nullBuffer, colIdx);
    tableSchema.setMayContainsNullsToTrue(colIdx);
}

void FactorizedTable::clear() {
    if (tableSchema.isEmpty()) {
        // Tables with an empty schema (e.g. the root ResultCollector of a CREATE / DDL
        // statement) never allocate block collections or an overflow buffer; there is
        // nothing to reset. Mirrors the constructor, which skips allocation entirely for
        // an empty schema.
        return;
    }
    numTuples = 0;
    // Reuse the first DataBlock (zeroed) and drop the rest. This skips the
    // 256KB malloc on the next append while preserving the dense-packing
    // invariant that getBlockIdxAndTupleIdxInBlock(tupleIdx) =
    // tupleIdx / numFlatTuplesPerBlock relies on: the "next" block to write
    // to must live at index 0. Once it fills, allocateFlatTupleBlocks
    // appends new blocks at the tail, so block 1, 2, ... keep the formula
    // correct.
    if (!flatTupleBlockCollection->isEmpty()) {
        auto& firstBlock = flatTupleBlockCollection->getBlocks().front();
        firstBlock->resetToZero();
        firstBlock->freeSize = firstBlock->getSizedData().size();
        firstBlock->numTuples = 0;
        flatTupleBlockCollection->keepFirstBlock();
    }
    unFlatTupleBlockCollection = std::make_unique<DataBlockCollection>();
    inMemOverflowBuffer->resetBuffer();
}

void FactorizedTable::setOverflowColNull(uint8_t* nullBuffer, ft_col_idx_t colIdx,
    ft_tuple_idx_t tupleIdx) {
    NullBuffer::setNull(nullBuffer, tupleIdx);
    tableSchema.setMayContainsNullsToTrue(colIdx);
}

// TODO(Guodong): change this function to not use dataChunkPos in ColumnSchema.
uint64_t FactorizedTable::computeNumTuplesToAppend(
    const std::vector<ValueVector*>& vectorsToAppend) const {
    DASSERT(!vectorsToAppend.empty());
    auto numTuplesToAppend = 1ul;
    for (auto i = 0u; i < vectorsToAppend.size(); i++) {
        // If the caller tries to append an unflat vector to a flat column in the
        // factorizedTable, the factorizedTable needs to flatten that vector.
        if (tableSchema.getColumn(i)->isFlat() && !vectorsToAppend[i]->state->isFlat()) {
            // The caller is not allowed to append multiple unFlat columns from different
            // datachunks to multiple flat columns in the factorizedTable.
            numTuplesToAppend = vectorsToAppend[i]->state->getSelVector().getSelSize();
        }
    }
    return numTuplesToAppend;
}

std::vector<BlockAppendingInfo> FactorizedTable::allocateFlatTupleBlocks(
    uint64_t numTuplesToAppend) {
    std::vector<BlockAppendingInfo> appendingInfos;
    allocateFlatTupleBlocks(numTuplesToAppend,
        [&](const BlockAppendingInfo& info) { appendingInfos.push_back(info); });
    return appendingInfos;
}

uint64_t getDataBlockSize(uint32_t numBytes) {
    if (numBytes < TEMP_PAGE_SIZE) {
        return TEMP_PAGE_SIZE;
    }
    return numBytes + 1;
}

uint8_t* FactorizedTable::allocateUnflatTupleBlock(uint32_t numBytes) {
    if (unFlatTupleBlockCollection->isEmpty()) {
        auto newBlock = std::make_unique<DataBlock>(memoryManager, getDataBlockSize(numBytes));
        unFlatTupleBlockCollection->append(std::move(newBlock));
    }
    auto lastBlock = unFlatTupleBlockCollection->getLastBlock();
    if (lastBlock->freeSize > numBytes) {
        auto writableData = lastBlock->getWritableData();
        lastBlock->freeSize -= numBytes;
        return writableData;
    }
    auto newBlock = std::make_unique<DataBlock>(memoryManager, getDataBlockSize(numBytes));
    unFlatTupleBlockCollection->append(std::move(newBlock));
    lastBlock = unFlatTupleBlockCollection->getLastBlock();
    lastBlock->freeSize -= numBytes;
    return lastBlock->getData();
}

void FactorizedTable::copyFlatVectorToFlatColumn(const ValueVector& vector,
    const BlockAppendingInfo& blockAppendInfo, ft_col_idx_t colIdx) {
    const auto numTuplesToAppend = blockAppendInfo.numTuplesToAppend;
    if (numTuplesToAppend == 0) {
        return;
    }
    const auto valuePos = vector.state->getSelVector()[0];
    const auto colOffset = tableSchema.getColOffset(colIdx);
    const auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    auto* dstTuple = blockAppendInfo.data;
    if (vector.isNull(valuePos)) {
        const auto nullByteOffset =
            tableSchema.getNullMapOffset() + colIdx / NullBuffer::NUM_NULL_MASKS_PER_BYTE;
        const uint8_t nullBitMask =
            static_cast<uint8_t>(1u << (colIdx % NullBuffer::NUM_NULL_MASKS_PER_BYTE));
        for (auto i = 0u; i < numTuplesToAppend; i++) {
            dstTuple[nullByteOffset] |= nullBitMask;
            dstTuple += numBytesPerTuple;
        }
        tableSchema.setMayContainsNullsToTrue(colIdx);
        return;
    }
    const auto physicalType = vector.dataType.getPhysicalType();
    if (isFixedWidthRowType(physicalType)) {
        const auto valueSize = vector.getNumBytesPerValue();
        DASSERT(LogicalTypeUtils::getRowLayoutSize(vector.dataType) == valueSize);
        const uint8_t* srcVal = vector.getData() + valuePos * valueSize;
        dispatchFixedWidth(valueSize, [&](auto sizeTag) {
            const uint32_t SIZE = sizeTag;
            uint8_t* dst = dstTuple + colOffset;
            for (auto i = 0u; i < numTuplesToAppend; i++) {
                memcpy(dst, srcVal, SIZE);
                dst += numBytesPerTuple;
            }
        });
        return;
    }
    if (isStringRowType(physicalType)) {
        const auto& srcStr = vector.getValue<string_t>(valuePos);
        uint8_t* dst = dstTuple + colOffset;
        if (string_t::isShortString(srcStr.len)) {
            string_t encodedStr;
            encodedStr.setShortString(srcStr);
            for (auto i = 0u; i < numTuplesToAppend; i++) {
                memcpy(dst, &encodedStr, sizeof(string_t));
                dst += numBytesPerTuple;
            }
        } else {
            // Allocate per row so each row owns its overflow bytes independently.
            auto* overflowBuf = inMemOverflowBuffer.get();
            for (auto i = 0u; i < numTuplesToAppend; i++) {
                copyStringToRowData(srcStr, dst, overflowBuf);
                dst += numBytesPerTuple;
            }
        }
        return;
    }
    for (auto i = 0u; i < numTuplesToAppend; i++) {
        vector.copyToRowData(valuePos, dstTuple + colOffset, inMemOverflowBuffer.get());
        dstTuple += numBytesPerTuple;
    }
}

void FactorizedTable::copyUnflatVectorToFlatColumn(const ValueVector& vector,
    const BlockAppendingInfo& blockAppendInfo, uint64_t numAppendedTuples, ft_col_idx_t colIdx) {
    const auto numTuplesToAppend = blockAppendInfo.numTuplesToAppend;
    if (numTuplesToAppend == 0) {
        return;
    }
    const auto colOffset = tableSchema.getColOffset(colIdx);
    const auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    const auto nullByteOffset =
        tableSchema.getNullMapOffset() + colIdx / NullBuffer::NUM_NULL_MASKS_PER_BYTE;
    const uint8_t nullBitMask =
        static_cast<uint8_t>(1u << (colIdx % NullBuffer::NUM_NULL_MASKS_PER_BYTE));
    const auto& selVec = vector.state->getSelVector();
    const bool isUnfiltered = selVec.isUnfiltered();
    const bool noNulls = vector.hasNoNullsGuarantee();
    const auto physicalType = vector.dataType.getPhysicalType();
    auto* dstTuple = blockAppendInfo.data;
    bool anyNull = false;

    if (isFixedWidthRowType(physicalType)) {
        const auto valueSize = vector.getNumBytesPerValue();
        DASSERT(LogicalTypeUtils::getRowLayoutSize(vector.dataType) == valueSize);
        const uint8_t* srcData = vector.getData();
        dispatchFixedWidth(valueSize, [&](auto sizeTag) {
            const uint32_t SIZE = sizeTag;
            if (isUnfiltered) {
                const uint8_t* src = srcData + numAppendedTuples * SIZE;
                if (noNulls) {
                    uint8_t* dst = dstTuple + colOffset;
                    for (auto i = 0u; i < numTuplesToAppend; i++) {
                        memcpy(dst, src, SIZE);
                        src += SIZE;
                        dst += numBytesPerTuple;
                    }
                } else {
                    for (auto i = 0u; i < numTuplesToAppend; i++) {
                        if (vector.isNull(numAppendedTuples + i)) {
                            dstTuple[nullByteOffset] |= nullBitMask;
                            anyNull = true;
                        } else {
                            memcpy(dstTuple + colOffset, src, SIZE);
                        }
                        src += SIZE;
                        dstTuple += numBytesPerTuple;
                    }
                }
            } else {
                const auto* selPos = selVec.getSelectedPositions().data() + numAppendedTuples;
                if (noNulls) {
                    uint8_t* dst = dstTuple + colOffset;
                    for (auto i = 0u; i < numTuplesToAppend; i++) {
                        memcpy(dst, srcData + static_cast<size_t>(selPos[i]) * SIZE, SIZE);
                        dst += numBytesPerTuple;
                    }
                } else {
                    for (auto i = 0u; i < numTuplesToAppend; i++) {
                        const auto pos = selPos[i];
                        if (vector.isNull(pos)) {
                            dstTuple[nullByteOffset] |= nullBitMask;
                            anyNull = true;
                        } else {
                            memcpy(dstTuple + colOffset,
                                srcData + static_cast<size_t>(pos) * SIZE, SIZE);
                        }
                        dstTuple += numBytesPerTuple;
                    }
                }
            }
        });
    } else if (isStringRowType(physicalType)) {
        const auto* srcStrings = reinterpret_cast<const string_t*>(vector.getData());
        auto* overflowBuf = inMemOverflowBuffer.get();
        if (isUnfiltered) {
            if (noNulls) {
                uint8_t* dst = dstTuple + colOffset;
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    copyStringToRowData(srcStrings[numAppendedTuples + i], dst, overflowBuf);
                    dst += numBytesPerTuple;
                }
            } else {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    const auto pos = numAppendedTuples + i;
                    if (vector.isNull(pos)) {
                        dstTuple[nullByteOffset] |= nullBitMask;
                        anyNull = true;
                    } else {
                        copyStringToRowData(srcStrings[pos], dstTuple + colOffset, overflowBuf);
                    }
                    dstTuple += numBytesPerTuple;
                }
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data() + numAppendedTuples;
            if (noNulls) {
                uint8_t* dst = dstTuple + colOffset;
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    copyStringToRowData(srcStrings[selPos[i]], dst, overflowBuf);
                    dst += numBytesPerTuple;
                }
            } else {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    const auto pos = selPos[i];
                    if (vector.isNull(pos)) {
                        dstTuple[nullByteOffset] |= nullBitMask;
                        anyNull = true;
                    } else {
                        copyStringToRowData(srcStrings[pos], dstTuple + colOffset, overflowBuf);
                    }
                    dstTuple += numBytesPerTuple;
                }
            }
        }
    } else {
        if (isUnfiltered) {
            if (noNulls) {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    vector.copyToRowData(numAppendedTuples + i, dstTuple + colOffset,
                        inMemOverflowBuffer.get());
                    dstTuple += numBytesPerTuple;
                }
            } else {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    if (vector.isNull(numAppendedTuples + i)) {
                        dstTuple[nullByteOffset] |= nullBitMask;
                        anyNull = true;
                    } else {
                        vector.copyToRowData(numAppendedTuples + i, dstTuple + colOffset,
                            inMemOverflowBuffer.get());
                    }
                    dstTuple += numBytesPerTuple;
                }
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data() + numAppendedTuples;
            if (noNulls) {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    vector.copyToRowData(selPos[i], dstTuple + colOffset,
                        inMemOverflowBuffer.get());
                    dstTuple += numBytesPerTuple;
                }
            } else {
                for (auto i = 0u; i < numTuplesToAppend; i++) {
                    const auto pos = selPos[i];
                    if (vector.isNull(pos)) {
                        dstTuple[nullByteOffset] |= nullBitMask;
                        anyNull = true;
                    } else {
                        vector.copyToRowData(pos, dstTuple + colOffset, inMemOverflowBuffer.get());
                    }
                    dstTuple += numBytesPerTuple;
                }
            }
        }
    }

    if (anyNull) {
        tableSchema.setMayContainsNullsToTrue(colIdx);
    }
}

// For an unflat column, only an unflat vector is allowed to copy from, for the column, we only
// store an overflow_value_t, which contains a pointer to the overflow dataBlock in the
// factorizedTable. NullMasks are stored inside the overflow buffer.
void FactorizedTable::copyVectorToUnflatColumn(const ValueVector& vector,
    const BlockAppendingInfo& blockAppendInfo, ft_col_idx_t colIdx) {
    // A flat vector is stored as a one-element unflat value. This happens when a group is
    // unflat at plan time but flat at run time, e.g. the packed extend's bound node chunk
    // (flat with selSize 1 per output batch) appended by an Accumulate directly above it.
    DASSERT(!vector.state->isFlat() || vector.state->getSelVector().getSelSize() == 1);
    auto unflatTupleValue = appendVectorToUnflatTupleBlocks(vector, colIdx);
    auto blockPtr = blockAppendInfo.data + tableSchema.getColOffset(colIdx);
    for (auto i = 0u; i < blockAppendInfo.numTuplesToAppend; i++) {
        memcpy(blockPtr, (uint8_t*)&unflatTupleValue, sizeof(overflow_value_t));
        blockPtr += tableSchema.getNumBytesPerTuple();
    }
}

void FactorizedTable::copyVectorToColumn(const ValueVector& vector,
    const BlockAppendingInfo& blockAppendInfo, uint64_t numAppendedTuples, ft_col_idx_t colIdx) {
    if (tableSchema.getColumn(colIdx)->isFlat()) {
        copyVectorToFlatColumn(vector, blockAppendInfo, numAppendedTuples, colIdx);
    } else {
        copyVectorToUnflatColumn(vector, blockAppendInfo, colIdx);
    }
}

overflow_value_t FactorizedTable::appendVectorToUnflatTupleBlocks(const ValueVector& vector,
    ft_col_idx_t colIdx) {
    // See copyVectorToUnflatColumn: flat vectors (single selected value) are allowed and are
    // stored as a one-element unflat value.
    DASSERT(!vector.state->isFlat() || vector.state->getSelVector().getSelSize() == 1);
    const auto& selVec = vector.state->getSelVector();
    const auto numFlatTuplesInVector = selVec.getSelSize();
    const auto numBytesPerValue = LogicalTypeUtils::getRowLayoutSize(vector.dataType);
    const auto numBytesForData = numBytesPerValue * numFlatTuplesInVector;
    auto* overflowBlockBuffer = allocateUnflatTupleBlock(
        numBytesForData + NullBuffer::getNumBytesForNullValues(numFlatTuplesInVector));
    const auto physicalType = vector.dataType.getPhysicalType();
    const bool isUnfiltered = selVec.isUnfiltered();
    const bool noNulls = vector.hasNoNullsGuarantee();
    auto* nullBuf = overflowBlockBuffer + numBytesForData;
    bool anyNull = false;

    if (isFixedWidthRowType(physicalType)) {
        DASSERT(vector.getNumBytesPerValue() == numBytesPerValue);
        const uint8_t* srcData = vector.getData();
        if (isUnfiltered && noNulls) {
            if (numBytesForData > 0) {
                memcpy(overflowBlockBuffer, srcData, numBytesForData);
            }
        } else {
            dispatchFixedWidth(numBytesPerValue, [&](auto sizeTag) {
                const uint32_t SIZE = sizeTag;
                uint8_t* dst = overflowBlockBuffer;
                if (isUnfiltered) {
                    const uint8_t* src = srcData;
                    for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                        if (vector.isNull(i)) {
                            NullBuffer::setNull(nullBuf, i);
                            anyNull = true;
                        } else {
                            memcpy(dst, src, SIZE);
                        }
                        src += SIZE;
                        dst += SIZE;
                    }
                } else {
                    const auto* selPos = selVec.getSelectedPositions().data();
                    if (noNulls) {
                        for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                            memcpy(dst, srcData + static_cast<size_t>(selPos[i]) * SIZE, SIZE);
                            dst += SIZE;
                        }
                    } else {
                        for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                            const auto pos = selPos[i];
                            if (vector.isNull(pos)) {
                                NullBuffer::setNull(nullBuf, i);
                                anyNull = true;
                            } else {
                                memcpy(dst, srcData + static_cast<size_t>(pos) * SIZE, SIZE);
                            }
                            dst += SIZE;
                        }
                    }
                }
            });
        }
    } else if (isStringRowType(physicalType)) {
        const auto* srcStrings = reinterpret_cast<const string_t*>(vector.getData());
        auto* overflowBuf = inMemOverflowBuffer.get();
        uint8_t* dst = overflowBlockBuffer;
        if (isUnfiltered) {
            if (noNulls) {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    copyStringToRowData(srcStrings[i], dst, overflowBuf);
                    dst += sizeof(string_t);
                }
            } else {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    if (vector.isNull(i)) {
                        NullBuffer::setNull(nullBuf, i);
                        anyNull = true;
                    } else {
                        copyStringToRowData(srcStrings[i], dst, overflowBuf);
                    }
                    dst += sizeof(string_t);
                }
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data();
            if (noNulls) {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    copyStringToRowData(srcStrings[selPos[i]], dst, overflowBuf);
                    dst += sizeof(string_t);
                }
            } else {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    const auto pos = selPos[i];
                    if (vector.isNull(pos)) {
                        NullBuffer::setNull(nullBuf, i);
                        anyNull = true;
                    } else {
                        copyStringToRowData(srcStrings[pos], dst, overflowBuf);
                    }
                    dst += sizeof(string_t);
                }
            }
        }
    } else {
        auto* dstDataBuffer = overflowBlockBuffer;
        if (isUnfiltered) {
            if (noNulls) {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    vector.copyToRowData(i, dstDataBuffer, inMemOverflowBuffer.get());
                    dstDataBuffer += numBytesPerValue;
                }
            } else {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    if (vector.isNull(i)) {
                        NullBuffer::setNull(nullBuf, i);
                        anyNull = true;
                    } else {
                        vector.copyToRowData(i, dstDataBuffer, inMemOverflowBuffer.get());
                    }
                    dstDataBuffer += numBytesPerValue;
                }
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data();
            if (noNulls) {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    vector.copyToRowData(selPos[i], dstDataBuffer, inMemOverflowBuffer.get());
                    dstDataBuffer += numBytesPerValue;
                }
            } else {
                for (auto i = 0u; i < numFlatTuplesInVector; i++) {
                    const auto pos = selPos[i];
                    if (vector.isNull(pos)) {
                        NullBuffer::setNull(nullBuf, i);
                        anyNull = true;
                    } else {
                        vector.copyToRowData(pos, dstDataBuffer, inMemOverflowBuffer.get());
                    }
                    dstDataBuffer += numBytesPerValue;
                }
            }
        }
    }
    if (anyNull) {
        tableSchema.setMayContainsNullsToTrue(colIdx);
    }
    return overflow_value_t{numFlatTuplesInVector, overflowBlockBuffer};
}

void FactorizedTable::readUnflatCol(uint8_t** tuplesToRead, ft_col_idx_t colIdx,
    ValueVector& vector) const {
    overflow_value_t overflowColValue;
    memcpy(&overflowColValue, tuplesToRead[0] + tableSchema.getColOffset(colIdx),
        sizeof(overflow_value_t));
    DASSERT(vector.state->getSelVector().isUnfiltered());
    const auto numElements = overflowColValue.numElements;
    const auto numBytesPerValue = LogicalTypeUtils::getRowLayoutSize(vector.dataType);
    const auto physicalType = vector.dataType.getPhysicalType();
    const bool noNulls = hasNoNullGuarantee(colIdx);
    const auto* overflowColNullData = overflowColValue.value + numElements * numBytesPerValue;

    if (noNulls) {
        vector.setAllNonNull();
    }

    if (isFixedWidthRowType(physicalType)) {
        DASSERT(vector.getNumBytesPerValue() == numBytesPerValue);
        if (noNulls) {
            if (numElements > 0) {
                memcpy(vector.getData(), overflowColValue.value,
                    static_cast<size_t>(numElements) * numBytesPerValue);
            }
        } else {
            uint8_t* dstData = vector.getData();
            dispatchFixedWidth(numBytesPerValue, [&](auto sizeTag) {
                const uint32_t SIZE = sizeTag;
                const uint8_t* src = overflowColValue.value;
                uint8_t* dst = dstData;
                for (auto i = 0u; i < numElements; i++) {
                    if (NullBuffer::isNull(overflowColNullData, i)) {
                        vector.setNull(i, true);
                    } else {
                        vector.setNull(i, false);
                        memcpy(dst, src, SIZE);
                    }
                    src += SIZE;
                    dst += SIZE;
                }
            });
        }
    } else if (isStringRowType(physicalType)) {
        auto* stringBuffer = StringVector::getInMemOverflowBuffer(&vector);
        auto* dstStrings = reinterpret_cast<string_t*>(vector.getData());
        const uint8_t* src = overflowColValue.value;
        if (noNulls) {
            for (auto i = 0u; i < numElements; i++) {
                copyStringFromRowData(src, dstStrings[i], stringBuffer);
                src += sizeof(string_t);
            }
        } else {
            for (auto i = 0u; i < numElements; i++) {
                if (NullBuffer::isNull(overflowColNullData, i)) {
                    vector.setNull(i, true);
                } else {
                    vector.setNull(i, false);
                    copyStringFromRowData(src, dstStrings[i], stringBuffer);
                }
                src += sizeof(string_t);
            }
        }
    } else {
        const auto* overflowColData = overflowColValue.value;
        if (noNulls) {
            for (auto i = 0u; i < numElements; i++) {
                vector.copyFromRowData(i, overflowColData);
                overflowColData += numBytesPerValue;
            }
        } else {
            for (auto i = 0u; i < numElements; i++) {
                if (NullBuffer::isNull(overflowColNullData, i)) {
                    vector.setNull(i, true);
                } else {
                    vector.setNull(i, false);
                    vector.copyFromRowData(i, overflowColData);
                }
                overflowColData += numBytesPerValue;
            }
        }
    }
    vector.state->getSelVectorUnsafe().setSelSize(numElements);
}

void FactorizedTable::readUnflatCol(const uint8_t* tupleToRead, const SelectionVector& selVector,
    ft_col_idx_t colIdx, ValueVector& vector) const {
    overflow_value_t vectorOverflowValue;
    memcpy(&vectorOverflowValue, tupleToRead + tableSchema.getColOffset(colIdx),
        sizeof(overflow_value_t));
    DASSERT(vector.state->getSelVector().isUnfiltered());
    const auto selSize = selVector.getSelSize();
    const auto numBytesPerValue = LogicalTypeUtils::getRowLayoutSize(vector.dataType);
    const auto physicalType = vector.dataType.getPhysicalType();
    const bool noNulls = hasNoNullGuarantee(colIdx);
    const auto* nullData =
        vectorOverflowValue.value + vectorOverflowValue.numElements * numBytesPerValue;

    if (noNulls) {
        vector.setAllNonNull();
    }

    if (isFixedWidthRowType(physicalType)) {
        DASSERT(vector.getNumBytesPerValue() == numBytesPerValue);
        const uint8_t* srcBase = vectorOverflowValue.value;
        uint8_t* dstData = vector.getData();
        dispatchFixedWidth(numBytesPerValue, [&](auto sizeTag) {
            const uint32_t SIZE = sizeTag;
            uint8_t* dst = dstData;
            if (noNulls) {
                for (auto i = 0u; i < selSize; i++) {
                    const auto pos = selVector[i];
                    memcpy(dst, srcBase + static_cast<size_t>(pos) * SIZE, SIZE);
                    dst += SIZE;
                }
            } else {
                for (auto i = 0u; i < selSize; i++) {
                    const auto pos = selVector[i];
                    if (NullBuffer::isNull(nullData, pos)) {
                        vector.setNull(i, true);
                    } else {
                        vector.setNull(i, false);
                        memcpy(dst, srcBase + static_cast<size_t>(pos) * SIZE, SIZE);
                    }
                    dst += SIZE;
                }
            }
        });
    } else if (isStringRowType(physicalType)) {
        auto* stringBuffer = StringVector::getInMemOverflowBuffer(&vector);
        auto* dstStrings = reinterpret_cast<string_t*>(vector.getData());
        const uint8_t* srcBase = vectorOverflowValue.value;
        if (noNulls) {
            for (auto i = 0u; i < selSize; i++) {
                const auto pos = selVector[i];
                copyStringFromRowData(srcBase + static_cast<size_t>(pos) * sizeof(string_t),
                    dstStrings[i], stringBuffer);
            }
        } else {
            for (auto i = 0u; i < selSize; i++) {
                const auto pos = selVector[i];
                if (NullBuffer::isNull(nullData, pos)) {
                    vector.setNull(i, true);
                } else {
                    vector.setNull(i, false);
                    copyStringFromRowData(srcBase + static_cast<size_t>(pos) * sizeof(string_t),
                        dstStrings[i], stringBuffer);
                }
            }
        }
    } else {
        if (noNulls) {
            const auto* val = vectorOverflowValue.value;
            for (auto i = 0u; i < selSize; i++) {
                const auto pos = selVector[i];
                vector.copyFromRowData(i, val + pos * numBytesPerValue);
            }
        } else {
            for (auto i = 0u; i < selSize; i++) {
                const auto pos = selVector[i];
                if (NullBuffer::isNull(nullData, pos)) {
                    vector.setNull(i, true);
                } else {
                    vector.setNull(i, false);
                    vector.copyFromRowData(i, vectorOverflowValue.value + pos * numBytesPerValue);
                }
            }
        }
    }
    vector.state->getSelVectorUnsafe().setSelSize(selSize);
}

void FactorizedTable::readFlatColToFlatVector(uint8_t* tupleToRead, ft_col_idx_t colIdx,
    ValueVector& vector, sel_t pos) const {
    if (isNonOverflowColNull(tupleToRead + tableSchema.getNullMapOffset(), colIdx)) {
        vector.setNull(pos, true);
    } else {
        vector.setNull(pos, false);
        vector.copyFromRowData(pos, tupleToRead + tableSchema.getColOffset(colIdx));
    }
}

void FactorizedTable::readFlatCol(uint8_t** tuplesToRead, ft_col_idx_t colIdx, ValueVector& vector,
    uint64_t numTuplesToRead) const {
    if (vector.state->isFlat()) {
        auto pos = vector.state->getSelVector()[0];
        readFlatColToFlatVector(tuplesToRead[0], colIdx, vector, pos);
    } else {
        readFlatColToUnflatVector(tuplesToRead, colIdx, vector, numTuplesToRead);
    }
}

void FactorizedTable::readFlatColToUnflatVector(uint8_t** tuplesToRead, ft_col_idx_t colIdx,
    ValueVector& vector, uint64_t numTuplesToRead) const {
    vector.state->getSelVectorUnsafe().setSelSize(numTuplesToRead);
    const bool noNulls = hasNoNullGuarantee(colIdx);
    if (noNulls) {
        vector.setAllNonNull();
    }
    if (numTuplesToRead == 0) {
        return;
    }
    const auto colOffset = tableSchema.getColOffset(colIdx);
    const auto nullByteOffset =
        tableSchema.getNullMapOffset() + colIdx / NullBuffer::NUM_NULL_MASKS_PER_BYTE;
    const uint8_t nullBitMask =
        static_cast<uint8_t>(1u << (colIdx % NullBuffer::NUM_NULL_MASKS_PER_BYTE));
    const auto& selVec = vector.state->getSelVector();
    const bool isUnfiltered = selVec.isUnfiltered();
    const auto physicalType = vector.dataType.getPhysicalType();

    if (isFixedWidthRowType(physicalType)) {
        const auto valueSize = vector.getNumBytesPerValue();
        DASSERT(LogicalTypeUtils::getRowLayoutSize(vector.dataType) == valueSize);
        uint8_t* dstData = vector.getData();
        dispatchFixedWidth(valueSize, [&](auto sizeTag) {
            const uint32_t SIZE = sizeTag;
            if (isUnfiltered) {
                uint8_t* dst = dstData;
                if (noNulls) {
                    for (uint64_t i = 0; i < numTuplesToRead; i++) {
                        if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                            LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                        }
                        memcpy(dst, tuplesToRead[i] + colOffset, SIZE);
                        dst += SIZE;
                    }
                } else {
                    for (uint64_t i = 0; i < numTuplesToRead; i++) {
                        if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                            LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                        }
                        const auto* tuple = tuplesToRead[i];
                        if ((tuple[nullByteOffset] & nullBitMask) != 0) {
                            vector.setNull(i, true);
                        } else {
                            vector.setNull(i, false);
                            memcpy(dst, tuple + colOffset, SIZE);
                        }
                        dst += SIZE;
                    }
                }
            } else {
                const auto* selPos = selVec.getSelectedPositions().data();
                if (noNulls) {
                    for (uint64_t i = 0; i < numTuplesToRead; i++) {
                        if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                            LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                        }
                        memcpy(dstData + static_cast<size_t>(selPos[i]) * SIZE,
                            tuplesToRead[i] + colOffset, SIZE);
                    }
                } else {
                    for (uint64_t i = 0; i < numTuplesToRead; i++) {
                        if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                            LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                        }
                        const auto pos = selPos[i];
                        const auto* tuple = tuplesToRead[i];
                        if ((tuple[nullByteOffset] & nullBitMask) != 0) {
                            vector.setNull(pos, true);
                        } else {
                            vector.setNull(pos, false);
                            memcpy(dstData + static_cast<size_t>(pos) * SIZE, tuple + colOffset,
                                SIZE);
                        }
                    }
                }
            }
        });
        return;
    }

    if (isStringRowType(physicalType)) {
        auto* stringBuffer = StringVector::getInMemOverflowBuffer(&vector);
        auto* dstStrings = reinterpret_cast<string_t*>(vector.getData());
        if (isUnfiltered) {
            if (noNulls) {
                for (uint64_t i = 0; i < numTuplesToRead; i++) {
                    if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                        LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                    }
                    copyStringFromRowData(tuplesToRead[i] + colOffset, dstStrings[i], stringBuffer);
                }
            } else {
                for (uint64_t i = 0; i < numTuplesToRead; i++) {
                    if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                        LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                    }
                    const auto* tuple = tuplesToRead[i];
                    if ((tuple[nullByteOffset] & nullBitMask) != 0) {
                        vector.setNull(i, true);
                    } else {
                        vector.setNull(i, false);
                        copyStringFromRowData(tuple + colOffset, dstStrings[i], stringBuffer);
                    }
                }
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data();
            if (noNulls) {
                for (uint64_t i = 0; i < numTuplesToRead; i++) {
                    if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                        LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                    }
                    copyStringFromRowData(tuplesToRead[i] + colOffset, dstStrings[selPos[i]],
                        stringBuffer);
                }
            } else {
                for (uint64_t i = 0; i < numTuplesToRead; i++) {
                    if (i + PREFETCH_DISTANCE < numTuplesToRead) {
                        LBUG_PREFETCH_READ(tuplesToRead[i + PREFETCH_DISTANCE] + colOffset);
                    }
                    const auto pos = selPos[i];
                    const auto* tuple = tuplesToRead[i];
                    if ((tuple[nullByteOffset] & nullBitMask) != 0) {
                        vector.setNull(pos, true);
                    } else {
                        vector.setNull(pos, false);
                        copyStringFromRowData(tuple + colOffset, dstStrings[pos], stringBuffer);
                    }
                }
            }
        }
        return;
    }

    if (noNulls) {
        for (uint64_t i = 0; i < numTuplesToRead; i++) {
            const auto pos = selVec[i];
            vector.copyFromRowData(pos, tuplesToRead[i] + colOffset);
        }
    } else {
        for (uint64_t i = 0; i < numTuplesToRead; i++) {
            const auto pos = selVec[i];
            const auto* tuple = tuplesToRead[i];
            if ((tuple[nullByteOffset] & nullBitMask) != 0) {
                vector.setNull(pos, true);
            } else {
                vector.setNull(pos, false);
                vector.copyFromRowData(pos, tuple + colOffset);
            }
        }
    }
}

void FactorizedTable::readFlatColContiguousToUnflatVector(ft_block_idx_t startBlockIdx,
    ft_block_offset_t startOffsetInBlock, ft_col_idx_t colIdx, ValueVector& vector,
    uint64_t numTuplesToRead) const {
    vector.state->getSelVectorUnsafe().setSelSize(numTuplesToRead);
    const bool noNulls = hasNoNullGuarantee(colIdx);
    if (noNulls) {
        vector.setAllNonNull();
    }
    if (numTuplesToRead == 0) {
        return;
    }
    const auto colOffset = tableSchema.getColOffset(colIdx);
    const auto numBytesPerTuple = tableSchema.getNumBytesPerTuple();
    const auto nullByteOffset =
        tableSchema.getNullMapOffset() + colIdx / NullBuffer::NUM_NULL_MASKS_PER_BYTE;
    const uint8_t nullBitMask =
        static_cast<uint8_t>(1u << (colIdx % NullBuffer::NUM_NULL_MASKS_PER_BYTE));
    const auto& selVec = vector.state->getSelVector();
    const bool isUnfiltered = selVec.isUnfiltered();
    const auto physicalType = vector.dataType.getPhysicalType();

    auto forEachBlockRun = [&](auto&& processRun) {
        ft_block_idx_t blockIdx = startBlockIdx;
        ft_block_offset_t offsetInBlock = startOffsetInBlock;
        uint64_t dstIdx = 0;
        uint64_t remaining = numTuplesToRead;
        while (remaining > 0) {
            const uint64_t count =
                std::min<uint64_t>(remaining, numFlatTuplesPerBlock - offsetInBlock);
            const uint8_t* tuplePtr = flatTupleBlockCollection->getBlock(blockIdx)->getData() +
                                      static_cast<size_t>(offsetInBlock) * numBytesPerTuple;
            processRun(tuplePtr, dstIdx, count);
            dstIdx += count;
            remaining -= count;
            blockIdx++;
            offsetInBlock = 0;
        }
    };

    if (isFixedWidthRowType(physicalType)) {
        const auto valueSize = vector.getNumBytesPerValue();
        DASSERT(LogicalTypeUtils::getRowLayoutSize(vector.dataType) == valueSize);
        uint8_t* dstData = vector.getData();
        dispatchFixedWidth(valueSize, [&](auto sizeTag) {
            const uint32_t SIZE = sizeTag;
            if (isUnfiltered) {
                if (noNulls) {
                    forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                        const uint8_t* src = tuplePtr + colOffset;
                        uint8_t* dst = dstData + dstIdx * SIZE;
                        for (uint64_t i = 0; i < count; i++) {
                            memcpy(dst, src, SIZE);
                            src += numBytesPerTuple;
                            dst += SIZE;
                        }
                    });
                } else {
                    forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                        uint8_t* dst = dstData + dstIdx * SIZE;
                        for (uint64_t i = 0; i < count; i++) {
                            if ((tuplePtr[nullByteOffset] & nullBitMask) != 0) {
                                vector.setNull(dstIdx + i, true);
                            } else {
                                vector.setNull(dstIdx + i, false);
                                memcpy(dst, tuplePtr + colOffset, SIZE);
                            }
                            tuplePtr += numBytesPerTuple;
                            dst += SIZE;
                        }
                    });
                }
            } else {
                const auto* selPos = selVec.getSelectedPositions().data();
                if (noNulls) {
                    forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                        const uint8_t* src = tuplePtr + colOffset;
                        for (uint64_t i = 0; i < count; i++) {
                            memcpy(dstData + static_cast<size_t>(selPos[dstIdx + i]) * SIZE, src,
                                SIZE);
                            src += numBytesPerTuple;
                        }
                    });
                } else {
                    forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                        for (uint64_t i = 0; i < count; i++) {
                            const auto pos = selPos[dstIdx + i];
                            if ((tuplePtr[nullByteOffset] & nullBitMask) != 0) {
                                vector.setNull(pos, true);
                            } else {
                                vector.setNull(pos, false);
                                memcpy(dstData + static_cast<size_t>(pos) * SIZE,
                                    tuplePtr + colOffset, SIZE);
                            }
                            tuplePtr += numBytesPerTuple;
                        }
                    });
                }
            }
        });
        return;
    }

    if (isStringRowType(physicalType)) {
        auto* stringBuffer = StringVector::getInMemOverflowBuffer(&vector);
        auto* dstStrings = reinterpret_cast<string_t*>(vector.getData());
        if (isUnfiltered) {
            if (noNulls) {
                forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                    const uint8_t* src = tuplePtr + colOffset;
                    for (uint64_t i = 0; i < count; i++) {
                        copyStringFromRowData(src, dstStrings[dstIdx + i], stringBuffer);
                        src += numBytesPerTuple;
                    }
                });
            } else {
                forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                    for (uint64_t i = 0; i < count; i++) {
                        if ((tuplePtr[nullByteOffset] & nullBitMask) != 0) {
                            vector.setNull(dstIdx + i, true);
                        } else {
                            vector.setNull(dstIdx + i, false);
                            copyStringFromRowData(tuplePtr + colOffset, dstStrings[dstIdx + i],
                                stringBuffer);
                        }
                        tuplePtr += numBytesPerTuple;
                    }
                });
            }
        } else {
            const auto* selPos = selVec.getSelectedPositions().data();
            if (noNulls) {
                forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                    const uint8_t* src = tuplePtr + colOffset;
                    for (uint64_t i = 0; i < count; i++) {
                        copyStringFromRowData(src, dstStrings[selPos[dstIdx + i]], stringBuffer);
                        src += numBytesPerTuple;
                    }
                });
            } else {
                forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
                    for (uint64_t i = 0; i < count; i++) {
                        const auto pos = selPos[dstIdx + i];
                        if ((tuplePtr[nullByteOffset] & nullBitMask) != 0) {
                            vector.setNull(pos, true);
                        } else {
                            vector.setNull(pos, false);
                            copyStringFromRowData(tuplePtr + colOffset, dstStrings[pos],
                                stringBuffer);
                        }
                        tuplePtr += numBytesPerTuple;
                    }
                });
            }
        }
        return;
    }

    if (noNulls) {
        forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
            const uint8_t* src = tuplePtr + colOffset;
            for (uint64_t i = 0; i < count; i++) {
                vector.copyFromRowData(selVec[dstIdx + i], src);
                src += numBytesPerTuple;
            }
        });
    } else {
        forEachBlockRun([&](const uint8_t* tuplePtr, uint64_t dstIdx, uint64_t count) {
            for (uint64_t i = 0; i < count; i++) {
                const auto pos = selVec[dstIdx + i];
                if ((tuplePtr[nullByteOffset] & nullBitMask) != 0) {
                    vector.setNull(pos, true);
                } else {
                    vector.setNull(pos, false);
                    vector.copyFromRowData(pos, tuplePtr + colOffset);
                }
                tuplePtr += numBytesPerTuple;
            }
        });
    }
}

FactorizedTableIterator::FactorizedTableIterator(FactorizedTable& factorizedTable)
    : factorizedTable{factorizedTable}, currentTupleBuffer{nullptr}, numFlatTuples{0},
      nextFlatTupleIdx{0}, nextTupleIdx{1} {
    resetState();
}

void FactorizedTableIterator::getNext(FlatTuple& tuple) {
    // Go to the next tuple if we have iterated all the flat tuples of the current tuple.
    if (nextFlatTupleIdx >= numFlatTuples) {
        currentTupleBuffer = factorizedTable.getTuple(nextTupleIdx);
        numFlatTuples = factorizedTable.getNumFlatTuples(nextTupleIdx);
        nextFlatTupleIdx = 0;
        updateNumElementsInDataChunk();
        nextTupleIdx++;
    }
    for (auto i = 0ul; i < factorizedTable.getTableSchema()->getNumColumns(); i++) {
        auto column = factorizedTable.getTableSchema()->getColumn(i);
        if (column->isFlat()) {
            readFlatColToFlatTuple(i, currentTupleBuffer, tuple);
        } else {
            readUnflatColToFlatTuple(i, currentTupleBuffer, tuple);
        }
    }
    updateFlatTuplePositionsInDataChunk();
    nextFlatTupleIdx++;
}

void FactorizedTableIterator::resetState() {
    numFlatTuples = 0;
    nextFlatTupleIdx = 0;
    nextTupleIdx = 1;
    if (factorizedTable.getNumTuples()) {
        currentTupleBuffer = factorizedTable.getTuple(0);
        numFlatTuples = factorizedTable.getNumFlatTuples(0);
        updateNumElementsInDataChunk();
        updateInvalidEntriesInFlatTuplePositionsInDataChunk();
    }
}

void FactorizedTableIterator::readUnflatColToFlatTuple(ft_col_idx_t colIdx, uint8_t* valueBuffer,
    FlatTuple& tuple) {
    overflow_value_t overflowValue;
    memcpy(&overflowValue, valueBuffer + factorizedTable.getTableSchema()->getColOffset(colIdx),
        sizeof(overflow_value_t));
    auto groupID = factorizedTable.getTableSchema()->getColumn(colIdx)->getGroupID();
    auto tupleSizeInOverflowBuffer =
        LogicalTypeUtils::getRowLayoutSize(tuple[colIdx].getDataType());
    valueBuffer = overflowValue.value +
                  tupleSizeInOverflowBuffer * flatTuplePositionsInDataChunk[groupID].first;
    auto isNull = factorizedTable.isOverflowColNull(
        overflowValue.value + tupleSizeInOverflowBuffer * overflowValue.numElements,
        flatTuplePositionsInDataChunk[groupID].first, colIdx);
    tuple[colIdx].setNull(isNull);
    if (!isNull) {
        tuple[colIdx].copyFromRowLayout(valueBuffer);
    }
}

void FactorizedTableIterator::readFlatColToFlatTuple(ft_col_idx_t colIdx, uint8_t* valueBuffer,
    FlatTuple& tuple) {
    auto isNull = factorizedTable.isNonOverflowColNull(
        valueBuffer + factorizedTable.getTableSchema()->getNullMapOffset(), colIdx);
    tuple[colIdx].setNull(isNull);
    if (!isNull) {
        tuple[colIdx].copyFromRowLayout(
            valueBuffer + factorizedTable.getTableSchema()->getColOffset(colIdx));
    }
}

void FactorizedTableIterator::updateInvalidEntriesInFlatTuplePositionsInDataChunk() {
    for (auto i = 0u; i < flatTuplePositionsInDataChunk.size(); i++) {
        bool isValidEntry = false;
        for (auto j = 0u; j < factorizedTable.getTableSchema()->getNumColumns(); j++) {
            if (factorizedTable.getTableSchema()->getColumn(j)->getGroupID() == i) {
                isValidEntry = true;
                break;
            }
        }
        if (!isValidEntry) {
            flatTuplePositionsInDataChunk[i] = std::make_pair(UINT64_MAX, UINT64_MAX);
        }
    }
}

void FactorizedTableIterator::updateNumElementsInDataChunk() {
    auto colOffsetInTupleBuffer = 0ul;
    for (auto i = 0u; i < factorizedTable.getTableSchema()->getNumColumns(); i++) {
        auto column = factorizedTable.getTableSchema()->getColumn(i);
        auto groupID = column->getGroupID();
        // If this is an unflat column, the number of elements is stored in the
        // overflow_value_t struct. Otherwise, the number of elements is 1.
        uint64_t numElementsInDataChunk = 1;
        if (!column->isFlat()) {
            overflow_value_t overflowValue;
            memcpy(&overflowValue, currentTupleBuffer + colOffsetInTupleBuffer,
                sizeof(overflow_value_t));
            numElementsInDataChunk = overflowValue.numElements;
        }
        if (groupID >= flatTuplePositionsInDataChunk.size()) {
            flatTuplePositionsInDataChunk.resize(groupID + 1);
        }
        flatTuplePositionsInDataChunk[groupID] =
            std::make_pair(0 /* nextIdxToReadInDataChunk */, numElementsInDataChunk);
        colOffsetInTupleBuffer += column->getNumBytes();
    }
}

void FactorizedTableIterator::updateFlatTuplePositionsInDataChunk() {
    for (auto i = 0u; i < flatTuplePositionsInDataChunk.size(); i++) {
        if (!isValidDataChunkPos(i)) {
            continue;
        }
        flatTuplePositionsInDataChunk.at(i).first++;
        // If we have output all elements in the current column, we reset the
        // nextIdxToReadInDataChunk in the current column to 0.
        if (flatTuplePositionsInDataChunk.at(i).first >=
            flatTuplePositionsInDataChunk.at(i).second) {
            flatTuplePositionsInDataChunk.at(i).first = 0;
        } else {
            // If the current dataChunk is not full, then we don't need to update the next
            // dataChunk.
            break;
        }
    }
}

} // namespace processor
} // namespace lbug
