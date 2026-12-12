#include "binder/expression/variable_expression.h"

#include "common/exception/binder.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace binder {

void VariableExpression::cast(const LogicalType& type) {
    // A part that has a type keeps it: the expressions that read it are bound on that type.
    auto newType = LogicalTypeUtils::fillAny(type, dataType);
    if (!dataType.containsAny() || LogicalTypeUtils::fillAny(dataType, type) != newType) {
        throw BinderException(
            std::format("Cannot change variable expression data type from {} to {}.",
                dataType.toString(), type.toString()));
    }
    dataType = std::move(newType);
}

} // namespace binder
} // namespace lbug
