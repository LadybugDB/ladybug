#include "common/exception/binder.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "expression_evaluator/lambda_evaluator.h"
#include "expression_evaluator/list_slice_info.h"
#include "function/function.h"
#include "function/list/vector_list_functions.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

void execQuantifierFunc(quantifier_handler handler,
    const std::vector<std::shared_ptr<common::ValueVector>>& input,
    const std::vector<common::SelectionVector*>& inputSelVectors, common::ValueVector& result,
    common::SelectionVector* resultSelVector, void* bindData) {
    auto listLambdaBindData = reinterpret_cast<evaluator::ListLambdaBindData*>(bindData);
    auto* sliceInfo = listLambdaBindData->sliceInfo;
    auto& inputVector = *input[0];
    DASSERT(input.size() == 2);

    if (sliceInfo->getSliceSize() > 0 || listLambdaBindData->lambdaParamEvaluators.empty()) {
        listLambdaBindData->rootEvaluator->evaluate();
    }

    auto& filterVector = *input[1];
    auto& filterSelVector = *inputSelVectors[1];
    DASSERT(filterSelVector.isUnfiltered());
    // A predicate without lambda parameters has the same value for every element.
    const bool isConstantExpr = listLambdaBindData->lambdaParamEvaluators.empty();
    const bool isConstantNullExpr = isConstantExpr && filterVector.isNull(filterSelVector[0]);
    const bool isConstantTrueExpr =
        isConstantExpr && !isConstantNullExpr && filterVector.getValue<bool>(filterSelVector[0]);

    if (!isConstantExpr) {
        // Accumulate per-list counts for this slice. The filter vector is indexed by
        // slice position (unfiltered, size == slice size), not by data offset.
        for (sel_t i = 0; i < sliceInfo->getSliceSize(); ++i) {
            const auto [listEntryPos, dataOffset] = sliceInfo->getPos(i);
            (void)dataOffset;
            if (filterVector.isNull(i)) {
                sliceInfo->incrementQuantifierNullCount(listEntryPos);
            } else if (filterVector.getValue<bool>(i)) {
                sliceInfo->incrementQuantifierCount(listEntryPos);
            }
        }
    }

    if (sliceInfo->done()) {
        auto& listInputSelVector = *inputSelVectors[0];
        for (auto i = 0u; i < listInputSelVector.getSelSize(); ++i) {
            auto pos = listInputSelVector[i];
            if (inputVector.isNull(pos)) {
                result.setNull((*resultSelVector)[i], true);
                continue;
            }
            auto srcListEntry = inputVector.getValue<list_entry_t>(pos);
            uint64_t numTrue = 0;
            uint64_t numNull = 0;
            if (isConstantNullExpr) {
                numNull = srcListEntry.size;
            } else if (isConstantTrueExpr) {
                numTrue = srcListEntry.size;
            } else if (!isConstantExpr) {
                numTrue = sliceInfo->getQuantifierCount(pos);
                numNull = sliceInfo->getQuantifierNullCount(pos);
            }
            const auto resultPos = (*resultSelVector)[i];
            const auto value = handler(numTrue, numNull, srcListEntry.size);
            result.setNull(resultPos, !value.has_value());
            if (value.has_value()) {
                result.setValue(resultPos, *value);
            }
        }
    }
}

std::unique_ptr<FunctionBindData> bindQuantifierFunc(const ScalarBindFuncInput& input) {
    if (input.arguments[1]->expressionType != ExpressionType::LAMBDA) {
        throw BinderException(
            std::format("The second argument of {} should be a lambda expression but got {}.",
                input.definition->name,
                ExpressionTypeUtil::toString(input.arguments[1]->expressionType)));
    }
    std::vector<common::LogicalType> paramTypes;
    paramTypes.push_back(input.arguments[0]->getDataType().copy());
    paramTypes.push_back(input.arguments[1]->getDataType().copy());
    return std::make_unique<FunctionBindData>(std::move(paramTypes), common::LogicalType::BOOL());
}

} // namespace function
} // namespace lbug
