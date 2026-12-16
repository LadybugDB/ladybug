#include "binder/expression/scalar_function_expression.h"

#include <string_view>

#include "binder/expression/expression_util.h"
#include "function/cast/cast_function_bind_data.h"
#include "function/struct/vector_struct_functions.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace binder {

bool ScalarFunctionExpression::isCast() const {
    if (function == nullptr) {
        return false;
    }
    if (function->name != "CAST" && !function->name.starts_with("CAST_TO_")) {
        return false;
    }
    return dynamic_cast<const function::CastFunctionBindData*>(bindData.get()) != nullptr;
}

bool ScalarFunctionExpression::isBuiltInCast() const {
    static constexpr std::string_view prefix = "CAST_TO_";
    return isCast() && function->name.starts_with(prefix) &&
           LogicalType::isBuiltInType(function->name.substr(prefix.size()));
}

void ScalarFunctionExpression::cast(const LogicalType& type) {
    if (!ExpressionUtil::isFieldOfStruct(*this) || !dataType.containsAny()) {
        Expression::cast(type);
        return;
    }
    auto& child = *children[0];
    auto fieldIdx = bindData->cast<function::StructExtractBindData>().childIdx;
    // The STRUCT may have been typed since this field was bound.
    const auto& currentType = StructType::getField(child.getDataType(), fieldIdx).getType();
    auto fieldType = LogicalTypeUtils::fillAny(type, currentType);
    if (child.getDataType().containsAny() || fieldType != currentType) {
        std::vector<StructField> fields;
        for (auto i = 0u; i < StructType::getNumFields(child.getDataType()); ++i) {
            const auto& field = StructType::getField(child.getDataType(), i);
            fields.emplace_back(field.getName(),
                i == fieldIdx ? fieldType.copy() : field.getType().copy());
        }
        child.cast(LogicalType::STRUCT(std::move(fields)));
    }
    dataType = StructType::getField(child.getDataType(), fieldIdx).getType().copy();
    bindData->resultType = dataType.copy();
    bindData->paramTypes[0] = child.getDataType().copy();
}

std::string ScalarFunctionExpression::toStringInternal() const {
    if (isCast()) {
        return std::format("CAST({}, {})", ExpressionUtil::toString(children),
            bindData->resultType.toString());
    }
    return std::format("{}({})", function->name, ExpressionUtil::toString(children));
}

std::string ScalarFunctionExpression::getUniqueName(const std::string& functionName,
    const expression_vector& children) {
    return std::format("{}({})", functionName, ExpressionUtil::getUniqueName(children));
}

} // namespace binder
} // namespace lbug
