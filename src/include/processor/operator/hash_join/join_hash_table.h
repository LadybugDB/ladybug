#pragma once

#include "processor/result/base_hash_table.h"
#include "processor/result/factorized_table.h"

namespace lbug {
namespace storage {
class MemoryManager;
}
namespace processor {

class JoinHashTable : public BaseHashTable {
public:
    static void copySelVector(const common::SelectionVector& from, common::SelectionVector& to);

    JoinHashTable(storage::MemoryManager& memoryManager, common::logical_type_vec_t keyTypes,
        FactorizedTableSchema tableSchema, bool matchNullKeys = false);

    uint64_t appendVectors(const std::vector<common::ValueVector*>& keyVectors,
        const std::vector<common::ValueVector*>& payloadVectors, common::DataChunkState* keyState);
    void appendVector(common::ValueVector* vector,
        const std::vector<BlockAppendingInfo>& appendInfos, ft_col_idx_t colIdx);

    // Used in worst-case optimal join
    uint64_t appendVectorWithSorting(common::ValueVector* keyVector,
        std::vector<common::ValueVector*> payloadVectors);

    void allocateHashSlots(uint64_t numTuples);
    void buildHashSlots();

    // The tmpHashResultVector may be null if there is only one keyVector
    void probe(const std::vector<common::ValueVector*>& keyVectors, common::ValueVector& hashVector,
        common::SelectionVector& hashSelVec, common::ValueVector* tmpHashResultVector,
        uint8_t** probedTuples);
    // All key vectors must be flat. Thus input is a tuple, multiple matches can be found for the
    // given key tuple.
    common::sel_t matchFlatKeys(const std::vector<common::ValueVector*>& keyVectors,
        uint8_t** probedTuples, uint8_t** matchedTuples);
    // Input is multiple tuples, at most one match exist for each key.
    common::sel_t matchUnFlatKey(common::ValueVector* keyVector, uint8_t** probedTuples,
        uint8_t** matchedTuples, common::SelectionVector& matchedTuplesSelVector);

    void lookup(std::vector<common::ValueVector*>& vectors, std::vector<uint32_t>& colIdxesToScan,
        uint8_t** tuplesToRead, uint64_t startPos, uint64_t numTuplesToRead) {
        factorizedTable->lookup(vectors, colIdxesToScan, tuplesToRead, startPos, numTuplesToRead);
    }
    void merge(JoinHashTable& other) { factorizedTable->merge(*other.factorizedTable); }
    bool isMatchNullKeys() const { return matchNullKeys; }
    // Drop all entries and hash slots so the table can be re-built on the next execution of a
    // cached physical plan. Nothing outside the owning HashJoinSharedState references the
    // factorized table, so clearing in place is safe.
    void resetForReuse() {
        factorizedTable->clear();
        hashSlotsBlocks.clear();
        setMaxNumHashSlots(0);
    }
    uint8_t** getPrevTuple(const uint8_t* tuple) const {
        return (uint8_t**)(tuple + prevPtrColOffset);
    }
    // Misaligned-safe accessors: the prev-pointer column lives in a packed tuple and may
    // itself be misaligned, so dereference via memcpy instead of *getPrevTuple().
    uint8_t* getPrevTupleValue(const uint8_t* tuple) const {
        uint8_t* prev = nullptr;
        memcpy(&prev, tuple + prevPtrColOffset, sizeof(uint8_t*));
        return prev;
    }
    void setPrevTupleValue(uint8_t* tuple, uint8_t* prev) const {
        memcpy(tuple + prevPtrColOffset, &prev, sizeof(uint8_t*));
    }
    uint8_t* getTupleForHash(common::hash_t hash) {
        auto slotIdx = getSlotIdxForHash(hash);
        DASSERT(slotIdx < maxNumHashSlots);
        return ((uint8_t**)(hashSlotsBlocks[slotIdx >> numSlotsPerBlockLog2]
                                ->getData()))[slotIdx & slotIdxInBlockMask];
    }

private:
    uint64_t appendVectorsDiscardingNulls(const std::vector<common::ValueVector*>& keyVectors,
        const std::vector<common::ValueVector*>& payloadVectors, common::DataChunkState* keyState);
    uint8_t** findHashSlot(const uint8_t* tuple) const;
    // This function returns the pointer that previously stored in the same slot.
    uint8_t* insertEntry(uint8_t* tuple) const;

    // Join hash table assumes all keys to be flat.
    void computeVectorHashes(std::vector<common::ValueVector*> keyVectors);

    common::offset_t getHashValueColOffset() const;

private:
    static constexpr uint64_t PREV_PTR_COL_IDX = 1;
    static constexpr uint64_t HASH_COL_IDX = 2;
    uint64_t prevPtrColOffset;
    bool matchNullKeys = false;
    // The copy of the unflat key state's selection vector that appendVectors compacts.
    std::shared_ptr<common::SelectionVector> nullFreeSelVector;
};

} // namespace processor
} // namespace lbug
