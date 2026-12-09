#include "processor/operator/intersect/intersect.h"

#include <algorithm>
#include <cstring>

#include "function/hash/hash_functions.h"
#include "processor/result/factorized_table.h"

using namespace lbug::common;

namespace lbug {
namespace processor {

std::string IntersectPrintInfo::toString() const {
    std::string result = "Key: ";
    result += key->toString();
    return result;
}

void Intersect::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* /*context*/) {
    // Clear member vectors so re-execution on a reused operator starts clean.
    probeKeyVectors.clear();
    payloadColumnIdxesToScanFrom.clear();
    payloadVectorsToScanInto.clear();
    intersectSelVectors.clear();
    isIntersectListAFlatValue.clear();
    outKeyVector = resultSet->getValueVector(outputDataPos);
    for (auto& dataInfo : intersectDataInfos) {
        probeKeyVectors.push_back(resultSet->getValueVector(dataInfo.keyDataPos));
        std::vector<uint32_t> columnIdxesToScanFrom;
        std::vector<ValueVector*> vectorsToReadInto;
        for (auto i = 0u; i < dataInfo.payloadsDataPos.size(); i++) {
            auto vector = resultSet->getValueVector(dataInfo.payloadsDataPos[i]);
            // Always skip the first two columns in the fTable: build key and intersect key.
            // TODO(Guodong): Remove this assumption so that keys can be stored in any order. Change
            // mapping logic too so that we don't need to maintain this order explicitly.
            columnIdxesToScanFrom.push_back(i + 2);
            vectorsToReadInto.push_back(vector.get());
        }
        payloadColumnIdxesToScanFrom.push_back(columnIdxesToScanFrom);
        payloadVectorsToScanInto.push_back(std::move(vectorsToReadInto));
    }
    for (auto& sharedHT : sharedHTs) {
        intersectSelVectors.push_back(std::make_unique<SelectionVector>(DEFAULT_VECTOR_CAPACITY));
        isIntersectListAFlatValue.push_back(
            sharedHT->getHashTable()->getTableSchema()->getColumn(1)->isFlat());
    }
    alignedRightList.resize(DEFAULT_VECTOR_CAPACITY);
    flatTuplesToIntersect.assign(sharedHTs.size(), nullptr);
    listsToIntersect.assign(sharedHTs.size(), overflow_value_t{});
    listIdxes.assign(sharedHTs.size(), 0);
    selVectorsForIntersectedLists.clear();
    selVectorsForIntersectedLists.reserve(sharedHTs.size());
    for (auto& tuples : probedFlatTuples) {
        tuples.clear();
    }
    std::fill(tupleIdxPerBuildSide.begin(), tupleIdxPerBuildSide.end(), 0);
    carryBuildSideIdx = -1u;
    repeatedKeyIntersect.reset();
}

void Intersect::probeHTs() {
    hash_t hashVal = 0;
    for (auto i = 0u; i < probeKeyVectors.size(); i++) {
        DASSERT(probeKeyVectors[i]->state->isFlat());
        probedFlatTuples[i].clear();
        if (sharedHTs[i]->getHashTable()->getNumEntries() == 0) {
            continue;
        }
        auto key =
            probeKeyVectors[i]->getValue<nodeID_t>(probeKeyVectors[i]->state->getSelVector()[0]);
        function::Hash::operation<nodeID_t>(key, false, hashVal);
        auto flatTuple = sharedHTs[i]->getHashTable()->getTupleForHash(hashVal);
        while (flatTuple) {
            nodeID_t tupleKey;
            memcpy(&tupleKey, flatTuple, sizeof(nodeID_t));
            if (tupleKey == key) {
                probedFlatTuples[i].push_back(flatTuple);
            }
            flatTuple = sharedHTs[i]->getHashTable()->getPrevTupleValue(flatTuple);
        }
    }
}

bool Intersect::twoWayIntersect(nodeID_t* leftNodeIDs, SelectionVector& lSelVector,
    const uint8_t* leftList, nodeID_t* rightNodeIDs, SelectionVector& rSelVector) {
    using intersect_kernels_detail::isSameNodeID;
    DASSERT(lSelVector.getSelSize() <= rSelVector.getSelSize());
    const auto leftCount = lSelVector.getSelSize();
    const auto rightCount = rSelVector.getSelSize();
    auto leftPositionBuffer = lSelVector.getMutableBuffer();
    auto rightPositionBuffer = rSelVector.getMutableBuffer();
    const auto numMatches = intersectNodeIDs(leftNodeIDs, leftCount, rightNodeIDs, rightCount,
        leftPositionBuffer.data(), rightPositionBuffer.data());
    // The kernels meet each node ID at its first copy on both lists, so a repeated match shows as
    // an equal next value on either list.
    for (auto i = 0u; i < numMatches; i++) {
        const auto rightPosition = rightPositionBuffer[i];
        const auto& matchedNodeID = rightNodeIDs[rightPosition];
        if (rightPosition + 1 < rightCount &&
            isSameNodeID(rightNodeIDs[rightPosition + 1], matchedNodeID)) {
            return false;
        }
        const auto nextLeftPosition = leftPositionBuffer[i] + 1;
        if (leftList != nullptr && nextLeftPosition < leftCount) {
            nodeID_t nextLeftNodeID;
            memcpy(&nextLeftNodeID, leftList + nextLeftPosition * sizeof(nodeID_t),
                sizeof(nodeID_t));
            if (isSameNodeID(nextLeftNodeID, matchedNodeID)) {
                return false;
            }
        }
    }
    lSelVector.setToFiltered(numMatches);
    rSelVector.setToFiltered(numMatches);
    return true;
}

// Overwrites every entry of listsToIntersect, which has one entry per tuple.
static void fetchListsToIntersectFromTuples(const std::vector<uint8_t*>& tuples,
    const std::vector<bool>& isFlatValue, std::vector<overflow_value_t>& listsToIntersect) {
    DASSERT(listsToIntersect.size() == tuples.size());
    for (auto i = 0u; i < tuples.size(); i++) {
        if (isFlatValue[i]) {
            listsToIntersect[i] =
                overflow_value_t{1 /* numElements */, tuples[i] + sizeof(nodeID_t)};
        } else {
            // Tuples are packed without alignment padding; use memcpy.
            memcpy(&listsToIntersect[i], tuples[i] + sizeof(nodeID_t), sizeof(overflow_value_t));
        }
    }
}

// Overwrites every entry of listIdxes, which has one entry per list.
static void swapSmallestListToFront(std::vector<overflow_value_t>& lists,
    std::vector<uint32_t>& listIdxes) {
    DASSERT(lists.size() >= 2 && listIdxes.size() == lists.size());
    iota(listIdxes.begin(), listIdxes.end(), 0);
    uint32_t smallestListIdx = 0;
    for (auto i = 1u; i < lists.size(); i++) {
        if (lists[i].numElements < lists[smallestListIdx].numElements) {
            smallestListIdx = i;
        }
    }
    if (smallestListIdx != 0) {
        std::swap(lists[smallestListIdx], lists[0]);
        std::swap(listIdxes[smallestListIdx], listIdxes[0]);
    }
}

static void sliceSelVectors(const std::vector<SelectionVector*>& selVectorsToSlice,
    SelectionVector& slicer) {
    for (auto selVec : selVectorsToSlice) {
        for (auto i = 0u; i < slicer.getSelSize(); i++) {
            auto pos = slicer[i];
            auto buffer = selVec->getMutableBuffer();
            buffer[i] = selVec->operator[](pos);
        }
        selVec->setToFiltered(slicer.getSelSize());
    }
}

// Returns false, leaving the output unset, when a matched node ID repeats on one of the lists.
bool Intersect::intersectLists() {
    if (listsToIntersect[0].numElements == 0) {
        outKeyVector->state->getSelVectorUnsafe().setSelSize(0);
        return true;
    }
    DASSERT(listsToIntersect[0].numElements <= DEFAULT_VECTOR_CAPACITY);
    memcpy(outKeyVector->getData(), listsToIntersect[0].value,
        listsToIntersect[0].numElements * sizeof(nodeID_t));
    leftSelVector.setToUnfiltered(listsToIntersect[0].numElements);
    selVectorsForIntersectedLists.clear();
    intersectSelVectors[0]->setToUnfiltered(listsToIntersect[0].numElements);
    selVectorsForIntersectedLists.push_back(intersectSelVectors[0].get());
    // Lists live in packed factorized-table/unflat storage without alignment padding, so the raw
    // value pointer may be misaligned for nodeID_t; copy each right-hand list into aligned storage
    // before intersecting. Each list is one build-side tuple appended from a single ValueVector, so
    // it holds at most DEFAULT_VECTOR_CAPACITY nodeIDs, like the left list in outKeyVector.
    for (auto i = 0u; i < listsToIntersect.size() - 1; i++) {
        const auto& rightList = listsToIntersect[i + 1];
        DASSERT(rightList.numElements <= DEFAULT_VECTOR_CAPACITY);
        if (rightList.numElements > alignedRightList.size()) {
            alignedRightList.resize(rightList.numElements);
        }
        intersectSelVectors[i + 1]->setToUnfiltered(rightList.numElements);
        if (rightList.numElements > 0) {
            memcpy(alignedRightList.data(), rightList.value,
                rightList.numElements * sizeof(nodeID_t));
        }
        // The survivors of a round without repeated matches are distinct, so only the first
        // round's left list needs checking for repeats.
        const auto* leftList = i == 0 ? listsToIntersect[0].value : nullptr;
        if (!twoWayIntersect((nodeID_t*)outKeyVector->getData(), leftSelVector, leftList,
                alignedRightList.data(), *intersectSelVectors[i + 1])) {
            return false;
        }
        // Here we need to slice all selVectors that have been previously intersected, as all these
        // lists need to be selected synchronously to read payloads correctly.
        sliceSelVectors(selVectorsForIntersectedLists, leftSelVector);
        // twoWayIntersect moved the surviving left IDs to the front of outKeyVector, so the next
        // round reads its first getSelSize() entries in order.
        leftSelVector.setToUnfiltered(leftSelVector.getSelSize());
        selVectorsForIntersectedLists.push_back(intersectSelVectors[i + 1].get());
    }
    outKeyVector->state->getSelVectorUnsafe().setSelSize(leftSelVector.getSelSize());
    return true;
}

void Intersect::startRepeatedKeyIntersect() {
    alignedLists.resize(listsToIntersect.size());
    for (auto i = 0u; i < listsToIntersect.size(); i++) {
        const auto& list = listsToIntersect[i];
        alignedLists[i].resize(list.numElements);
        memcpy(alignedLists[i].data(), list.value, list.numElements * sizeof(nodeID_t));
    }
    repeatedKeyIntersect.init(alignedLists);
}

void Intersect::emitRepeatedKeyRows() {
    // FactorizedTable::lookup reads flat payload columns into a single row, so with a flat
    // intersect list rows go out one at a time. The planner builds no such list today.
    const sel_t maxRows =
        std::ranges::find(isIntersectListAFlatValue, true) != isIntersectListAFlatValue.end() ?
            1 :
            DEFAULT_VECTOR_CAPACITY;
    repeatedKeyPositions.clear();
    for (auto& selVector : intersectSelVectors) {
        repeatedKeyPositions.push_back(selVector->getMutableBuffer().data());
    }
    const auto numRows = repeatedKeyIntersect.emitRows((nodeID_t*)outKeyVector->getData(),
        repeatedKeyPositions, maxRows);
    for (auto& selVector : intersectSelVectors) {
        selVector->setToFiltered(numRows);
    }
    outKeyVector->state->getSelVectorUnsafe().setSelSize(numRows);
}

void Intersect::populatePayloads() {
    for (auto i = 0u; i < listIdxes.size(); i++) {
        auto listIdx = listIdxes[i];
        sharedHTs[listIdx]->getHashTable()->getFactorizedTable()->lookup(
            payloadVectorsToScanInto[listIdx], intersectSelVectors[i].get(),
            payloadColumnIdxesToScanFrom[listIdx], flatTuplesToIntersect[listIdx]);
    }
}

bool Intersect::hasNextTuplesToIntersect() {
    tupleIdxPerBuildSide[carryBuildSideIdx]++;
    if (tupleIdxPerBuildSide[carryBuildSideIdx] == probedFlatTuples[carryBuildSideIdx].size()) {
        if (carryBuildSideIdx == 0) {
            return false;
        }
        tupleIdxPerBuildSide[carryBuildSideIdx] = 0;
        carryBuildSideIdx--;
        if (!hasNextTuplesToIntersect()) {
            return false;
        }
        carryBuildSideIdx++;
    }
    return true;
}

bool Intersect::getNextTuplesInternal(ExecutionContext* context) {
    do {
        while (carryBuildSideIdx == -1u) {
            if (!children[0]->getNextTuple(context)) {
                return false;
            }
            // For each build side, probe its HT and return a vector of matched flat tuples.
            probeHTs();
            auto maxNumTuplesToIntersect = 1u;
            for (auto i = 0u; i < getNumBuilds(); i++) {
                maxNumTuplesToIntersect *= probedFlatTuples[i].size();
            }
            if (maxNumTuplesToIntersect == 0) {
                // Skip if any build side has no matches.
                continue;
            }
            carryBuildSideIdx = getNumBuilds() - 1;
            std::fill(tupleIdxPerBuildSide.begin(), tupleIdxPerBuildSide.end(), 0);
        }
        // Cartesian product of all flat tuples probed from all build sides.
        // Notice: when there are large adjacency lists in the build side, which means the list is
        // too large to fit in a single ValueVector, we end up chunking the list as multiple tuples
        // in FTable. Thus, when performing the intersection, we need to perform cartesian product
        // between all flat tuples probed from all build sides.
        for (auto i = 0u; i < getNumBuilds(); i++) {
            flatTuplesToIntersect[i] = probedFlatTuples[i][tupleIdxPerBuildSide[i]];
        }
        fetchListsToIntersectFromTuples(flatTuplesToIntersect, isIntersectListAFlatValue,
            listsToIntersect);
        swapSmallestListToFront(listsToIntersect, listIdxes);
        // Rows left in repeatedKeyIntersect come from these tuples, so the lists are the same.
        if (repeatedKeyIntersect.hasMoreRows()) {
            emitRepeatedKeyRows();
        } else if (!intersectLists()) {
            startRepeatedKeyIntersect();
            emitRepeatedKeyRows();
        }
        if (outKeyVector->state->getSelVector().getSelSize() != 0) {
            populatePayloads();
        }
        if (!repeatedKeyIntersect.hasMoreRows() && !hasNextTuplesToIntersect()) {
            carryBuildSideIdx = -1u;
        }
    } while (outKeyVector->state->getSelVector().getSelSize() == 0);
    metrics->numOutputTuple.increase(outKeyVector->state->getSelVector().getSelSize());
    return true;
}

} // namespace processor
} // namespace lbug
