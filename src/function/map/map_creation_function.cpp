#include "function/map/functions/map_creation_function.h"

#include "common/exception/binder.h"
#include "function/map/vector_map_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

static std::pair<LogicalType, LogicalType> resolveListParam(const LogicalType& argType,
    const std::string& funcName) {
    if (argType.getLogicalTypeID() == LogicalTypeID::ANY) {
        auto childType = LogicalType::JSON();
        return {LogicalType::LIST(childType.copy()), std::move(childType)};
    }
    if (argType.getPhysicalType() != PhysicalTypeID::LIST &&
        argType.getPhysicalType() != PhysicalTypeID::ARRAY) {
        throw BinderException(
            std::format("{} expects LIST arguments, got {}.", funcName, argType.toString()));
    }
    auto childType = ListType::getChildType(argType).copy();
    if (childType.containsAny()) {
        childType = LogicalType::JSON();
    }
    return {argType.copy(), std::move(childType)};
}

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    auto [keyParamType, keyType] =
        resolveListParam(input.arguments[0]->dataType, input.definition->name);
    auto [valueParamType, valueType] =
        resolveListParam(input.arguments[1]->dataType, input.definition->name);
    auto resultType = LogicalType::MAP(std::move(keyType), std::move(valueType));
    std::vector<LogicalType> paramTypes;
    paramTypes.push_back(std::move(keyParamType));
    paramTypes.push_back(std::move(valueParamType));
    return std::make_unique<FunctionBindData>(std::move(paramTypes), std::move(resultType));
}

function_set MapCreationFunctions::getFunctionSet() {
    auto execFunc = ScalarFunction::BinaryExecWithBindData<list_entry_t, list_entry_t, list_entry_t,
        MapCreation>;
    function_set functionSet;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::LIST}, LogicalTypeID::MAP,
        execFunc);
    function->bindFunc = bindFunc;
    functionSet.push_back(std::move(function));
    return functionSet;
}

} // namespace function
} // namespace lbug
