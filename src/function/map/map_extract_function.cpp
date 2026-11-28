#include "function/map/functions/map_extract_function.h"

#include "common/exception/binder.h"
#include "common/exception/runtime.h"
#include "common/type_utils.h"
#include "function/map/vector_map_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

static void validateKeyType(const std::shared_ptr<binder::Expression>& mapExpression,
    const std::shared_ptr<binder::Expression>& extractKeyExpression) {
    const auto& mapKeyType = MapType::getKeyType(mapExpression->dataType);
    if (mapKeyType != extractKeyExpression->dataType) {
        throw RuntimeException("Unmatched map key type and extract key type");
    }
}

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    auto scalarFunction = dynamic_cast_checked<ScalarFunction*>(input.definition);
    const auto& mapArgType = input.arguments[0]->dataType;
    const auto& keyArgType = input.arguments[1]->dataType;
    if (mapArgType.getLogicalTypeID() == LogicalTypeID::ANY) {
        auto keyType = keyArgType.getLogicalTypeID() == LogicalTypeID::ANY ? LogicalType::STRING() :
                                                                             keyArgType.copy();
        auto valType = LogicalType::STRING();
        TypeUtils::visit(keyType.getPhysicalType(), [&]<typename T>(T) {
            scalarFunction->execFunc = ScalarFunction::BinaryExecListStructFunction<list_entry_t, T,
                list_entry_t, MapExtract>;
        });
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(LogicalType::MAP(keyType.copy(), valType.copy()));
        paramTypes.push_back(std::move(keyType));
        return std::make_unique<FunctionBindData>(std::move(paramTypes),
            LogicalType::LIST(std::move(valType)));
    }
    if (mapArgType.getLogicalTypeID() != LogicalTypeID::MAP) {
        throw BinderException(std::format("{} expects a MAP as the first argument, got {}.",
            input.definition->name, mapArgType.toString()));
    }
    if (keyArgType.getLogicalTypeID() == LogicalTypeID::ANY) {
        auto keyType = MapType::getKeyType(mapArgType).copy();
        auto valType = MapType::getValueType(mapArgType).copy();
        TypeUtils::visit(keyType.getPhysicalType(), [&]<typename T>(T) {
            scalarFunction->execFunc = ScalarFunction::BinaryExecListStructFunction<list_entry_t, T,
                list_entry_t, MapExtract>;
        });
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(mapArgType.copy());
        paramTypes.push_back(std::move(keyType));
        return std::make_unique<FunctionBindData>(std::move(paramTypes),
            LogicalType::LIST(std::move(valType)));
    }
    validateKeyType(input.arguments[0], input.arguments[1]);
    TypeUtils::visit(keyArgType.getPhysicalType(), [&]<typename T>(T) {
        scalarFunction->execFunc =
            ScalarFunction::BinaryExecListStructFunction<list_entry_t, T, list_entry_t, MapExtract>;
    });
    auto resultType = LogicalType::LIST(MapType::getValueType(mapArgType).copy());
    return FunctionBindData::getSimpleBindData(input.arguments, resultType);
}

function_set MapExtractFunctions::getFunctionSet() {
    function_set functionSet;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::MAP, LogicalTypeID::ANY}, LogicalTypeID::LIST);
    function->bindFunc = bindFunc;
    functionSet.push_back(std::move(function));
    return functionSet;
}

} // namespace function
} // namespace lbug
