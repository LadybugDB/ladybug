#pragma once

#include "function/aggregate_function.h"
#include "function/arithmetic/add.h"

namespace lbug {
namespace function {

template<typename RESULT_TYPE>
struct SumState : public AggregateStateWithNull {
    uint32_t getStateSize() const override { return sizeof(*this); }
    void writeToVector(common::ValueVector* outputVector, uint64_t pos) override {
        outputVector->setValue(pos, sum);
    }

    RESULT_TYPE sum{};
};

template<typename INPUT_TYPE, typename RESULT_TYPE>
struct SumFunction {
    static std::unique_ptr<AggregateState> initialize() {
        return std::make_unique<SumState<RESULT_TYPE>>();
    }

    static void updateAll(uint8_t* state_, common::ValueVector* input, uint64_t multiplicity,
        common::InMemOverflowBuffer* /*overflowBuffer*/) {
        DASSERT(!input->state->isFlat());
        auto* state = reinterpret_cast<SumState<RESULT_TYPE>*>(state_);
        input->forEachNonNull(
            [&](auto pos) { updateSingleValue(state, input, pos, multiplicity); });
    }

    static void updatePos(uint8_t* state_, common::ValueVector* input, uint64_t multiplicity,
        uint32_t pos, common::InMemOverflowBuffer* /*overflowBuffer*/) {
        auto* state = reinterpret_cast<SumState<RESULT_TYPE>*>(state_);
        updateSingleValue(state, input, pos, multiplicity);
    }

    static void updateStates(uint8_t* const* states, uint32_t stateOffset,
        common::ValueVector* input, const common::SelectionVector* /*selVector*/,
        uint64_t multiplicity, common::InMemOverflowBuffer* /*overflowBuffer*/) {
        const auto* data = reinterpret_cast<const INPUT_TYPE*>(input->getData());
        const auto& selVector = input->state->getSelVector();
        const auto selSize = selVector.getSelSize();
        auto updateOne = [&](uint32_t pos) {
            auto* state = reinterpret_cast<SumState<RESULT_TYPE>*>(states[pos] + stateOffset);
            const INPUT_TYPE val = data[pos];
            if (state->isNull) {
                state->sum = val;
                state->isNull = false;
            } else {
                Add::operation(state->sum, val, state->sum);
            }
        };
        if (multiplicity == 1) {
            if (input->hasNoNullsGuarantee()) {
                if (selVector.isUnfiltered()) {
                    for (common::sel_t i = 0; i < selSize; ++i) {
                        updateOne(i);
                    }
                } else {
                    const auto& selected = selVector.getSelectedPositions();
                    for (common::sel_t i = 0; i < selSize; ++i) {
                        updateOne(selected[i]);
                    }
                }
            } else {
                input->forEachNonNull(updateOne);
            }
        } else {
            input->forEachNonNull([&](auto pos) {
                auto* state = reinterpret_cast<SumState<RESULT_TYPE>*>(states[pos] + stateOffset);
                updateSingleValue(state, input, pos, multiplicity);
            });
        }
    }

    static void combineStates(uint8_t* const* dstStates, uint8_t* const* srcStates,
        uint64_t numTuples, uint32_t stateOffset, common::InMemOverflowBuffer* overflowBuffer) {
        for (uint64_t i = 0; i < numTuples; ++i) {
            combine(dstStates[i] + stateOffset, srcStates[i] + stateOffset, overflowBuffer);
        }
    }

    static void updateSingleValue(SumState<RESULT_TYPE>* state, common::ValueVector* input,
        uint32_t pos, uint64_t multiplicity) {
        INPUT_TYPE val = input->getValue<INPUT_TYPE>(pos);
        for (uint64_t j = 0; j < multiplicity; ++j) {
            if (state->isNull) {
                state->sum = val;
                state->isNull = false;
            } else {
                Add::operation(state->sum, val, state->sum);
            }
        }
    }

    static void combine(uint8_t* state_, uint8_t* otherState_,
        common::InMemOverflowBuffer* /*overflowBuffer*/) {
        auto* otherState = reinterpret_cast<SumState<RESULT_TYPE>*>(otherState_);
        if (otherState->isNull) {
            return;
        }
        auto* state = reinterpret_cast<SumState<RESULT_TYPE>*>(state_);
        if (state->isNull) {
            state->sum = otherState->sum;
            state->isNull = false;
        } else {
            Add::operation(state->sum, otherState->sum, state->sum);
        }
    }

    static void finalize(uint8_t* /*state_*/) {}
};

} // namespace function
} // namespace lbug
