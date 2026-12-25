#pragma once

#include <functional>
#include <utility>

#include "common/in_mem_overflow_buffer.h"
#include "common/vector/value_vector.h"
#include "function/function.h"

namespace lbug {
namespace function {

struct AggregateState {
    virtual uint32_t getStateSize() const = 0;
    virtual void writeToVector(common::ValueVector* outputVector, uint64_t pos) = 0;
    virtual ~AggregateState() = default;
    template<class TARGET>
    const TARGET& constCast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }
};

struct AggregateStateWithNull : public AggregateState {
    bool isNull = true;
};

using param_rewrite_function_t = std::function<void(binder::expression_vector&)>;
using aggr_initialize_function_t = std::function<std::unique_ptr<AggregateState>()>;
using aggr_update_all_function_t = std::function<void(uint8_t* state, common::ValueVector* input,
    uint64_t multiplicity, common::InMemOverflowBuffer* overflowBuffer)>;
using aggr_update_pos_function_t = std::function<void(uint8_t* state, common::ValueVector* input,
    uint64_t multiplicity, uint32_t pos, common::InMemOverflowBuffer* overflowBuffer)>;
using aggr_combine_function_t = std::function<void(uint8_t* state, uint8_t* otherState,
    common::InMemOverflowBuffer* overflowBuffer)>;
using aggr_finalize_function_t = std::function<void(uint8_t* state)>;
// Batch update kernel for grouped aggregation.
// Contract: when `input != nullptr`, kernels read active positions from
// `input->state->getSelVector()` (and `selVector`, if non-null, must match it).
// When `input == nullptr` (e.g. COUNT(*)), `selVector` must be non-null and supplies the active
// positions.
using aggr_update_states_function_t = void (*)(uint8_t* const* states, uint32_t stateOffset,
    common::ValueVector* input, const common::SelectionVector* selVector, uint64_t multiplicity,
    common::InMemOverflowBuffer* overflowBuffer);
using aggr_combine_states_function_t = void (*)(uint8_t* const* dstStates,
    uint8_t* const* srcStates, uint64_t numTuples, uint32_t stateOffset,
    common::InMemOverflowBuffer* overflowBuffer);

struct AggregateFunction final : public ScalarOrAggregateFunction {
    bool isDistinct;
    bool needToHandleNulls = false;
    aggr_initialize_function_t initializeFunc;
    aggr_update_all_function_t updateAllFunc;
    aggr_update_pos_function_t updatePosFunc;
    aggr_combine_function_t combineFunc;
    aggr_finalize_function_t finalizeFunc;
    aggr_update_states_function_t updateStatesFunc = nullptr;
    aggr_combine_states_function_t combineStatesFunc = nullptr;
    std::unique_ptr<AggregateState> initialNullAggregateState;
    // Rewrite aggregate on NODE/REL, e.g. COUNT(a) -> COUNT(a._id)
    param_rewrite_function_t paramRewriteFunc;

    AggregateFunction(std::string name, std::vector<common::LogicalTypeID> parameterTypeIDs,
        common::LogicalTypeID returnTypeID, aggr_initialize_function_t initializeFunc,
        aggr_update_all_function_t updateAllFunc, aggr_update_pos_function_t updatePosFunc,
        aggr_combine_function_t combineFunc, aggr_finalize_function_t finalizeFunc, bool isDistinct,
        scalar_bind_func bindFunc = nullptr, param_rewrite_function_t paramRewriteFunc = nullptr)
        : ScalarOrAggregateFunction{std::move(name), std::move(parameterTypeIDs), returnTypeID,
              std::move(bindFunc)},
          isDistinct{isDistinct}, initializeFunc{std::move(initializeFunc)},
          updateAllFunc{std::move(updateAllFunc)}, updatePosFunc{std::move(updatePosFunc)},
          combineFunc{std::move(combineFunc)}, finalizeFunc{std::move(finalizeFunc)},
          paramRewriteFunc{std::move(paramRewriteFunc)} {
        initialNullAggregateState = createInitialNullAggregateState();
    }

    EXPLICIT_COPY_DEFAULT_MOVE(AggregateFunction);

    common::idx_t getAggregateStateSize() const {
        return initialNullAggregateState->getStateSize();
    }

    // NOLINTNEXTLINE(readability-make-member-function-const): Returns a non-const pointer.
    AggregateState* getInitialNullAggregateState() { return initialNullAggregateState.get(); }

    std::unique_ptr<AggregateState> createInitialNullAggregateState() const {
        return initializeFunc();
    }

    void updateAllState(uint8_t* state, common::ValueVector* input, uint64_t multiplicity,
        common::InMemOverflowBuffer* overflowBuffer) const {
        return updateAllFunc(state, input, multiplicity, overflowBuffer);
    }

    void updatePosState(uint8_t* state, common::ValueVector* input, uint64_t multiplicity,
        uint32_t pos, common::InMemOverflowBuffer* overflowBuffer) const {
        return updatePosFunc(state, input, multiplicity, pos, overflowBuffer);
    }

    void combineState(uint8_t* state, uint8_t* otherState,
        common::InMemOverflowBuffer* overflowBuffer) const {
        return combineFunc(state, otherState, overflowBuffer);
    }

    void updateStates(uint8_t* const* states, uint32_t stateOffset, common::ValueVector* input,
        const common::SelectionVector* selVector, uint64_t multiplicity,
        common::InMemOverflowBuffer* overflowBuffer) const {
        DASSERT(input == nullptr ?
                    selVector != nullptr :
                    (selVector == nullptr || selVector == &input->state->getSelVector()));
        if (updateStatesFunc != nullptr) {
            updateStatesFunc(states, stateOffset, input, selVector, multiplicity, overflowBuffer);
            return;
        }
        if (input == nullptr) {
            DASSERT(selVector != nullptr);
            selVector->forEach([&](auto pos) {
                updatePosFunc(states[pos] + stateOffset, nullptr, multiplicity, 0 /* dummy pos */,
                    overflowBuffer);
            });
        } else {
            input->forEachNonNull([&](auto pos) {
                updatePosFunc(states[pos] + stateOffset, input, multiplicity, pos, overflowBuffer);
            });
        }
    }

    void combineStates(uint8_t* const* dstStates, uint8_t* const* srcStates, uint64_t numTuples,
        uint32_t stateOffset, common::InMemOverflowBuffer* overflowBuffer) const {
        if (combineStatesFunc != nullptr) {
            combineStatesFunc(dstStates, srcStates, numTuples, stateOffset, overflowBuffer);
            return;
        }
        for (uint64_t i = 0; i < numTuples; ++i) {
            combineFunc(dstStates[i] + stateOffset, srcStates[i] + stateOffset, overflowBuffer);
        }
    }

    void finalizeState(uint8_t* state) const { return finalizeFunc(state); }

    bool isFunctionDistinct() const { return isDistinct; }

private:
    AggregateFunction(const AggregateFunction& other);
};

struct AggregateFunctionUtils {
    template<typename T>
    static std::unique_ptr<AggregateFunction> getAggFunc(std::string name,
        common::LogicalTypeID inputType, common::LogicalTypeID resultType, bool isDistinct,
        param_rewrite_function_t paramRewriteFunc = nullptr) {
        auto func = std::make_unique<AggregateFunction>(std::move(name),
            std::vector<common::LogicalTypeID>{inputType}, resultType, T::initialize, T::updateAll,
            T::updatePos, T::combine, T::finalize, isDistinct, nullptr /* bindFunc */,
            paramRewriteFunc);
        if constexpr (requires { T::updateStates; }) {
            func->updateStatesFunc = T::updateStates;
        }
        if constexpr (requires { T::combineStates; }) {
            func->combineStatesFunc = T::combineStates;
        }
        return func;
    }

    template<template<typename, typename> class FunctionType>
    static void appendSumOrAvgFuncs(std::string name, common::LogicalTypeID inputType,
        function_set& result);
};

struct AggregateSumFunction {
    static constexpr const char* name = "SUM";

    static function_set getFunctionSet();
};

struct AggregateAvgFunction {
    static constexpr const char* name = "AVG";

    static function_set getFunctionSet();
};

struct AggregateMinFunction {
    static constexpr const char* name = "MIN";

    static function_set getFunctionSet();
};

struct AggregateMaxFunction {
    static constexpr const char* name = "MAX";

    static function_set getFunctionSet();
};

struct CollectFunction {
    static constexpr const char* name = "COLLECT";

    static function_set getFunctionSet();
};

} // namespace function
} // namespace lbug
