#pragma once

#include "base_count.h"

namespace lbug {
namespace function {

struct CountFunction : public BaseCountFunction {
    static constexpr const char* name = "COUNT";

    static void updateAll(uint8_t* state_, common::ValueVector* input, uint64_t multiplicity,
        common::InMemOverflowBuffer* overflowBuffer);

    // NOLINTNEXTLINE(readability-non-const-parameter): Would cast away qualifiers.
    static inline void updatePos(uint8_t* state_, common::ValueVector* /*input*/,
        uint64_t multiplicity, uint32_t /*pos*/, common::InMemOverflowBuffer* /*overflowBuffer*/) {
        // state_ may point into a packed factorized-table tuple without alignment
        // padding; go through memcpy (see BaseCountFunction::addToCount).
        addToCount(state_, multiplicity);
    }

    static void updateStates(uint8_t* const* states, uint32_t stateOffset,
        common::ValueVector* input, const common::SelectionVector* /*selVector*/,
        uint64_t multiplicity, common::InMemOverflowBuffer* /*overflowBuffer*/) {
        DASSERT(input != nullptr);
        const auto& selVector = input->state->getSelVector();
        const auto selSize = selVector.getSelSize();
        if (input->hasNoNullsGuarantee()) {
            if (selVector.isUnfiltered()) {
                for (common::sel_t i = 0; i < selSize; ++i) {
                    addToCount(states[i] + stateOffset, multiplicity);
                }
            } else {
                const auto& selected = selVector.getSelectedPositions();
                for (common::sel_t i = 0; i < selSize; ++i) {
                    addToCount(states[selected[i]] + stateOffset, multiplicity);
                }
            }
        } else {
            input->forEachNonNull(
                [&](auto pos) { addToCount(states[pos] + stateOffset, multiplicity); });
        }
    }

    static void paramRewriteFunc(binder::expression_vector& arguments);

    static function_set getFunctionSet();
};

} // namespace function
} // namespace lbug
