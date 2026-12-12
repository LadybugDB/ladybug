#include "binder/expression/parameter_expression.h"

#include "common/exception/binder.h"
#include <format>

namespace lbug {
using namespace common;

namespace binder {

void ParameterExpression::cast(const LogicalType& type) {
    if (!dataType.containsAny()) {
        // LCOV_EXCL_START
        throw BinderException(
            std::format("Cannot change parameter expression data type from {} to {}.",
                dataType.toString(), type.toString()));
        // LCOV_EXCL_STOP
    }
    if (dataType.getLogicalTypeID() == LogicalTypeID::ANY) {
        dataType = type.copy();
        value->setDataType(type);
        return;
    }
    // Every occurrence of a parameter shares its value, and another one may have typed a part.
    const auto& valueType = value->getDataType();
    auto newType = LogicalTypeUtils::fillAny(type, valueType);
    if (LogicalTypeUtils::fillAny(valueType, type) != newType) {
        throw BinderException(
            std::format("Cannot change parameter expression data type from {} to {}.",
                valueType.toString(), type.toString()));
    }
    value->setDataType(newType);
    dataType = std::move(newType);
}

void ParameterExpression::typeUntypedParts() {
    if (dataType.getLogicalTypeID() == LogicalTypeID::ANY || !dataType.containsAny()) {
        return;
    }
    cast(LogicalTypeUtils::purgeAny(LogicalTypeUtils::fillAny(dataType, value->getDataType()),
        LogicalType::STRING()));
}

} // namespace binder
} // namespace lbug
