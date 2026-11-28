#include "function/map/functions/map_keys_function.h"

#include "common/exception/binder.h"
#include "function/map/vector_map_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    const auto& argType = input.arguments[0]->dataType;
    if (argType.getLogicalTypeID() == LogicalTypeID::ANY) {
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(LogicalType::MAP(LogicalType::STRING(), LogicalType::STRING()));
        return std::make_unique<FunctionBindData>(std::move(paramTypes),
            LogicalType::LIST(LogicalType::STRING()));
    }
    if (argType.getLogicalTypeID() != LogicalTypeID::MAP) {
        throw BinderException(std::format("{} expects a MAP argument, got {}.",
            input.definition->name, argType.toString()));
    }
    auto resultType = LogicalType::LIST(MapType::getKeyType(argType).copy());
    return FunctionBindData::getSimpleBindData(input.arguments, resultType);
}

function_set MapKeysFunctions::getFunctionSet() {
    auto execFunc =
        ScalarFunction::UnaryExecNestedTypeFunction<list_entry_t, list_entry_t, MapKeys>;
    function_set functionSet;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::MAP}, LogicalTypeID::LIST, execFunc);
    function->bindFunc = bindFunc;
    functionSet.push_back(std::move(function));
    return functionSet;
}

} // namespace function
} // namespace lbug
