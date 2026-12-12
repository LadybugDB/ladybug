#include "function/arithmetic/negate.h"

#include "common/exception/overflow.h"
#include "common/type_utils.h"
#include "function/arithmetic/try_arithmetic.h"
#include <format>

namespace lbug {
namespace function {

template<>
void Negate::operation(int8_t& input, int8_t& result) {
    if (!NegateInPlace::operation(input, result)) {
        throw common::OverflowException{std::format("Value {} cannot be negated within INT8 range.",
            common::TypeUtils::toString(input))};
    }
}

template<>
void Negate::operation(int16_t& input, int16_t& result) {
    if (!NegateInPlace::operation(input, result)) {
        throw common::OverflowException{std::format(
            "Value {} cannot be negated within INT16 range.", common::TypeUtils::toString(input))};
    }
}

template<>
void Negate::operation(int32_t& input, int32_t& result) {
    if (!NegateInPlace::operation(input, result)) {
        throw common::OverflowException{std::format(
            "Value {} cannot be negated within INT32 range.", common::TypeUtils::toString(input))};
    }
}

template<>
void Negate::operation(int64_t& input, int64_t& result) {
    if (!NegateInPlace::operation(input, result)) {
        throw common::OverflowException{std::format(
            "Value {} cannot be negated within INT64 range.", common::TypeUtils::toString(input))};
    }
}

} // namespace function
} // namespace lbug
