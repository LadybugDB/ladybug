#include "common/exception/binder.h"
#include "function/scalar_function.h"
#include "function/union/functions/union_tag.h"
#include "function/union/vector_union_functions.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace function {

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    const auto& argType = input.arguments[0]->getDataType();
    if (argType.getLogicalTypeID() == LogicalTypeID::ANY) {
        std::vector<StructField> fields;
        fields.emplace_back("null", LogicalType::STRING());
        std::vector<LogicalType> paramTypes;
        paramTypes.push_back(LogicalType::UNION(std::move(fields)));
        return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::STRING());
    }
    if (argType.getLogicalTypeID() != LogicalTypeID::UNION) {
        throw BinderException(std::format("{} expects a UNION argument, got {}.",
            input.definition->name, argType.toString()));
    }
    return FunctionBindData::getSimpleBindData(input.arguments, LogicalType::STRING());
}

function_set UnionTagFunction::getFunctionSet() {
    function_set functionSet;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::UNION}, LogicalTypeID::STRING,
        ScalarFunction::UnaryExecNestedTypeFunction<union_entry_t, common::string_t, UnionTag>);
    function->bindFunc = bindFunc;
    functionSet.push_back(std::move(function));
    return functionSet;
}

} // namespace function
} // namespace lbug
