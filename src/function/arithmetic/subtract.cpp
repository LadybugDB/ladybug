#include "function/arithmetic/subtract.h"

#include "common/exception/overflow.h"
#include "common/type_utils.h"
#include "function/arithmetic/try_arithmetic.h"
#include <format>

namespace lbug {
namespace function {

void Subtract::operation(uint8_t left, uint8_t right, uint8_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within UINT8 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(uint16_t left, uint16_t right, uint16_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within UINT16 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(uint32_t left, uint32_t right, uint32_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within UINT32 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(uint64_t left, uint64_t right, uint64_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within UINT64 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(int8_t left, int8_t right, int8_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within INT8 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(int16_t left, int16_t right, int16_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within INT16 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(int32_t left, int32_t right, int32_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within INT32 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

void Subtract::operation(int64_t left, int64_t right, int64_t& result) {
    if (!SubtractInPlace::operation(left, right, result)) {
        throw common::OverflowException{std::format("Value {} - {} is not within INT64 range.",
            common::TypeUtils::toString(left), common::TypeUtils::toString(right))};
    }
}

} // namespace function
} // namespace lbug
