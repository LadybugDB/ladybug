#pragma once

#include <cstdint>
#include <type_traits>

#include "common/assert.h"
#include "common/exception/overflow.h"
#include "function/arithmetic/try_arithmetic.h"

namespace lbug {
namespace common {
namespace temporal {

enum class Kind : uint8_t { INTERVAL, DATE, TIMESTAMP };

inline const char* outOfRangeMessage(Kind kind) {
    switch (kind) {
    case Kind::INTERVAL:
        return "Interval value is out of range";
    case Kind::DATE:
        return "Date value is out of range";
    case Kind::TIMESTAMP:
        return "Timestamp value is out of range";
    }
    UNREACHABLE_CODE;
}

[[noreturn]] inline void throwOutOfRange(Kind kind) {
    throw OverflowException{outOfRangeMessage(kind)};
}

template<typename T>
inline constexpr bool isTemporalInt = std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t>;

template<typename T>
T add(T a, T b, Kind kind) {
    static_assert(isTemporalInt<T>);
    T result{};
    if (!function::AddInPlace::operation(a, b, result)) {
        throwOutOfRange(kind);
    }
    return result;
}

template<typename T>
T sub(T a, T b, Kind kind) {
    static_assert(isTemporalInt<T>);
    T result{};
    if (!function::SubtractInPlace::operation(a, b, result)) {
        throwOutOfRange(kind);
    }
    return result;
}

template<typename T>
T mul(T a, T b, Kind kind) {
    static_assert(isTemporalInt<T>);
    T result{};
    if (!function::TryMultiply::operation(a, b, result)) {
        throwOutOfRange(kind);
    }
    return result;
}

template<typename T>
T neg(T a, Kind kind) {
    static_assert(isTemporalInt<T>);
    T result{};
    if (!function::NegateInPlace::operation(a, result)) {
        throwOutOfRange(kind);
    }
    return result;
}

inline int32_t narrow32(int64_t v, Kind kind) {
    if (v < INT32_MIN || v > INT32_MAX) {
        throwOutOfRange(kind);
    }
    return static_cast<int32_t>(v);
}

// floorDiv and floorMod require b > 0. Every caller passes a positive constant.
inline int64_t floorDiv(int64_t a, int64_t b) {
    DASSERT(b > 0);
    int64_t quotient = a / b;
    return a % b < 0 ? quotient - 1 : quotient;
}

inline int64_t floorMod(int64_t a, int64_t b) {
    DASSERT(b > 0);
    int64_t remainder = a % b;
    return remainder < 0 ? remainder + b : remainder;
}

} // namespace temporal
} // namespace common
} // namespace lbug
