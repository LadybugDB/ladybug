#pragma once

#include <unordered_map>

#include "common/system_config.h"
#include "common/vector/value_vector.h"

namespace lbug::evaluator {

class ListEntryTracker {
public:
    explicit ListEntryTracker(common::ValueVector* listVector);

    common::offset_t getCurDataOffset() const { return getCurListEntry().offset + offsetInList; }
    common::offset_t getNextDataOffset();
    common::list_entry_t getCurListEntry() const {
        return listVector->getValue<common::list_entry_t>(getListEntryPos());
    }
    common::idx_t getListEntryPos() const { return listEntries[listEntryIdx]; }

    bool done() const { return listEntryIdx >= listEntries.size(); }

private:
    void updateListEntry();

    common::ValueVector* listVector;
    common::idx_t listEntryIdx;
    common::offset_t offsetInList;

    // selected pos of each list entry
    std::vector<common::sel_t> listEntries;
};

/**
 * List data vectors can their number of elements exceed DEFAULT_VECTOR_CAPACITY
 * However, most expression evaluators can only process elements in batches of size
 * DEFAULT_VECTOR_CAPACITY
 * This means that in order for lambda evaluators to work it must pass in its data in slices of size
 * DEFAULT_VECTOR_CAPACITY for processing by child evaluators
 *
 * A consequence of this is that some lists may have their data vectors split into different slices
 * and thus it is unreasonable to have execFuncs operate on a list-by-list basis. Instead, they
 * should operate on each data vector entry individually.
 *
 * Before each execFunc call, the lambda evaluator gathers the slice's elements into the lambda
 * variable's vector at positions 0 to getSliceSize() - 1, so every vector computed from the
 * variable holds its value for slice element i at position i. Strings and the elements of nested
 * lists are referenced in the list's data vector, not copied.
 *
 * Instead, any lambda execFunc should follow this pattern using the ListSliceInfo struct
 * void execFunc(...) {
 *   auto& sliceInfo = *listLambdaBindData->sliceInfo;
 *   // loop through each data vector entry in the slice
 *   for (sel_t i = 0; i < sliceInfo.getSliceSize(); ++i) {
 *       // dataOffset: the offset of the current entry in the input data vector
 *       // listEntryPos: the pos of the list entry containing to the data entry in the list vector
 *       const auto [listEntryPos, dataOffset] = sliceInfo.getPos(i);
 *       doSomething(listEntryPos, dataOffset);
 *   }
 *
 *   // do any final processing required on each list entry vector
 *   // only do this once for all slices
 *   if (sliceInfo.done()) {
 *       for (uint64_t i = 0; i < inputSelVector.getSelSize(); ++i) {
 *           auto pos = inputSelVector[i];
 *           doSomething(inputVector, pos);
 *       }
 *   }
 */
class ListSliceInfo {
public:
    explicit ListSliceInfo(common::ValueVector* listVector)
        : resultSliceOffset(0), listEntryTracker(listVector),
          sliceDataState(std::make_shared<common::DataChunkState>()),
          sliceListEntryState(std::make_shared<common::DataChunkState>()) {
        sliceDataState->setToUnflat();
        sliceDataState->getSelVectorUnsafe().setToFiltered();
        sliceListEntryState->setToUnflat();
        sliceListEntryState->getSelVectorUnsafe().setToFiltered();
    }

    void nextSlice();

    void setMaxSliceSize(common::sel_t size) { maxSliceSize = size; }

    // use in cases (like list filter) where the output data offset may not correspond to the input
    // data offset
    common::offset_t& getResultSliceOffset() { return resultSliceOffset; }

    bool done() const;

    common::sel_t getSliceSize() const {
        DASSERT(sliceDataState->getSelSize() == sliceListEntryState->getSelSize());
        return sliceDataState->getSelSize();
    }

    // returns {list entry pos, data pos}
    std::pair<common::sel_t, common::sel_t> getPos(common::idx_t i) const {
        return {sliceListEntryState->getSelVector()[i], sliceDataState->getSelVector()[i]};
    }

    // The slice's data positions, in slice order.
    const common::SelectionVector& getDataSelVector() const {
        return sliceDataState->getSelVector();
    }

    void incrementQuantifierCount(common::sel_t listEntryPos) {
        quantifierSelectedCounts[listEntryPos]++;
    }

    uint64_t getQuantifierCount(common::sel_t listEntryPos) const {
        auto it = quantifierSelectedCounts.find(listEntryPos);
        return it == quantifierSelectedCounts.end() ? 0 : it->second;
    }

    void incrementQuantifierNullCount(common::sel_t listEntryPos) {
        quantifierNullCounts[listEntryPos]++;
    }

    uint64_t getQuantifierNullCount(common::sel_t listEntryPos) const {
        auto it = quantifierNullCounts.find(listEntryPos);
        return it == quantifierNullCounts.end() ? 0 : it->second;
    }

private:
    void updateSelVector();

    // offset/size refer to the data vector
    common::offset_t resultSliceOffset;

    // Accumulates, per list entry pos, the number of data elements in processed
    // slices whose lambda predicate evaluated to true. Used by quantifier exec
    // funcs (ANY/ALL/NONE/SINGLE), whose lists may span multiple slices.
    // Lifetime is one evaluateInternal() call, so it is fresh per data chunk.
    std::unordered_map<common::sel_t, uint64_t> quantifierSelectedCounts;
    // Same, for elements whose lambda predicate evaluated to NULL.
    std::unordered_map<common::sel_t, uint64_t> quantifierNullCounts;

    ListEntryTracker listEntryTracker;

    // Maximum number of data elements per slice. Defaults to the vector capacity.
    // Lowered to 1 when the lambda body contains a correlated nested list lambda, so a
    // correlated outer variable is bound to a single element while the inner lambda evaluates.
    common::sel_t maxSliceSize = common::DEFAULT_VECTOR_CAPACITY;

    std::shared_ptr<common::DataChunkState> sliceDataState;
    std::shared_ptr<common::DataChunkState> sliceListEntryState;
};

} // namespace lbug::evaluator
