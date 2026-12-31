#include "function/aggregate/count_star.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace function {

void CountStarFunction::updateAll(uint8_t* state_, ValueVector* input, uint64_t multiplicity,
    InMemOverflowBuffer* /*overflowBuffer*/) {
    DASSERT(input == nullptr);
    (void)input;
    // state_ may point into a packed factorized-table tuple without alignment padding.
    addToCount(state_, multiplicity);
}

void CountStarFunction::updatePos(uint8_t* state_, ValueVector* input, uint64_t multiplicity,
    uint32_t /*pos*/, InMemOverflowBuffer* /*overflowBuffer*/) {
    DASSERT(input == nullptr);
    (void)input;
    addToCount(state_, multiplicity);
}

void CountStarFunction::updateStates(uint8_t* const* states, uint32_t stateOffset,
    ValueVector* input, const SelectionVector* selVector, uint64_t multiplicity,
    InMemOverflowBuffer* /*overflowBuffer*/) {
    DASSERT(input == nullptr && selVector != nullptr);
    (void)input;
    const auto selSize = selVector->getSelSize();
    if (selVector->isUnfiltered()) {
        for (sel_t i = 0; i < selSize; ++i) {
            addToCount(states[i] + stateOffset, multiplicity);
        }
    } else {
        const auto& selected = selVector->getSelectedPositions();
        for (sel_t i = 0; i < selSize; ++i) {
            addToCount(states[selected[i]] + stateOffset, multiplicity);
        }
    }
}

function_set CountStarFunction::getFunctionSet() {
    function_set result;
    auto aggFunc = std::make_unique<AggregateFunction>(name, std::vector<LogicalTypeID>{},
        LogicalTypeID::INT64, initialize, updateAll, updatePos, combine, finalize, false);
    aggFunc->needToHandleNulls = true;
    aggFunc->updateStatesFunc = updateStates;
    aggFunc->combineStatesFunc = combineStates;
    result.push_back(std::move(aggFunc));
    return result;
}

} // namespace function
} // namespace lbug
