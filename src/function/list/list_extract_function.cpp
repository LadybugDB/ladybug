#include "function/list/functions/list_extract_function.h"

#include "common/exception/binder.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"
#include "function/string/functions/array_extract_function.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

template<typename LEFT_TYPE, typename RIGHT_TYPE, typename RESULT_TYPE, typename FUNC>
static void BinaryExecListExtractFunction(
    const std::vector<std::shared_ptr<common::ValueVector>>& params,
    const std::vector<common::SelectionVector*>& paramSelVectors, common::ValueVector& result,
    common::SelectionVector* resultSelVector, void* dataPtr = nullptr) {
    DASSERT(params.size() == 2);
    BinaryFunctionExecutor::executeSwitch<LEFT_TYPE, RIGHT_TYPE, RESULT_TYPE, FUNC,
        BinaryListExtractFunctionWrapper>(*params[0], paramSelVectors[0], *params[1],
        paramSelVectors[1], result, resultSelVector, dataPtr);
}

static std::unique_ptr<FunctionBindData> ListExtractBindFunc(const ScalarBindFuncInput& input) {
    const auto& arg0Type = input.arguments[0]->dataType;
    auto scalarFunction = input.definition->ptrCast<ScalarFunction>();
    if (arg0Type.getPhysicalType() != PhysicalTypeID::LIST &&
        arg0Type.getPhysicalType() != PhysicalTypeID::ARRAY) {
        if (arg0Type.getLogicalTypeID() != LogicalTypeID::ANY) {
            throw BinderException(
                std::format("Cannot extract element from {}.", arg0Type.toString()));
        }
        scalarFunction->execFunc =
            BinaryExecListExtractFunction<list_entry_t, int64_t, int64_t, ListExtract>;
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(LogicalType::LIST(LogicalType::INT64()));
        paramTypes.push_back(LogicalType(input.definition->parameterTypeIDs[1]));
        return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::INT64());
    }
    const auto& childType = ListType::getChildType(arg0Type);
    if (childType.getLogicalTypeID() == LogicalTypeID::ANY) {
        scalarFunction->execFunc =
            BinaryExecListExtractFunction<list_entry_t, int64_t, int64_t, ListExtract>;
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(LogicalType::LIST(LogicalType::INT64()));
        paramTypes.push_back(LogicalType(input.definition->parameterTypeIDs[1]));
        return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::INT64());
    }
    TypeUtils::visit(childType.getPhysicalType(), [&scalarFunction]<typename T>(T) {
        scalarFunction->execFunc =
            BinaryExecListExtractFunction<list_entry_t, int64_t, T, ListExtract>;
    });
    std::vector<LogicalType> paramTypes;
    paramTypes.push_back(arg0Type.copy());
    paramTypes.push_back(LogicalType(input.definition->parameterTypeIDs[1]));
    return std::make_unique<FunctionBindData>(std::move(paramTypes), childType.copy());
}

function_set ListExtractFunction::getFunctionSet() {
    function_set result;
    std::unique_ptr<ScalarFunction> func;
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::INT64}, LogicalTypeID::ANY);
    func->bindFunc = ListExtractBindFunc;
    result.push_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::STRING, LogicalTypeID::INT64},
        LogicalTypeID::STRING,
        ScalarFunction::BinaryStringExecFunction<string_t, int64_t, string_t, ArrayExtract>);
    result.push_back(std::move(func));
    func = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::ARRAY, LogicalTypeID::INT64}, LogicalTypeID::ANY);
    func->bindFunc = ListExtractBindFunc;
    result.push_back(std::move(func));
    return result;
}

} // namespace function
} // namespace lbug
