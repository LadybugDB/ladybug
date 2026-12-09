#include <cstdint>
#include <limits>

#include "common/exception/overflow.h"
#include "common/types/interval_t.h"
#include "function/arithmetic/add.h"
#include "function/arithmetic/subtract.h"
#include "gtest/gtest.h"

using namespace lbug::common;
using namespace lbug::function;

template<typename T>
static void expectConstAndRvalueAddChecked() {
    const T max = std::numeric_limits<T>::max();
    const T one = 1;
    T result = 0;
    EXPECT_THROW(Add::operation(max, one, result), OverflowException);
    EXPECT_THROW(Add::operation(std::numeric_limits<T>::max(), T{1}, result), OverflowException);
    Add::operation(one, one, result);
    EXPECT_EQ(result, T{2});
}

template<typename T>
static void expectConstAndRvalueSubtractChecked() {
    const T min = std::numeric_limits<T>::min();
    const T one = 1;
    T result = 0;
    EXPECT_THROW(Subtract::operation(min, one, result), OverflowException);
    EXPECT_THROW(Subtract::operation(std::numeric_limits<T>::min(), T{1}, result),
        OverflowException);
    Subtract::operation(one, one, result);
    EXPECT_EQ(result, T{0});
}

template<typename... T>
static void expectAllChecked() {
    (expectConstAndRvalueAddChecked<T>(), ...);
    (expectConstAndRvalueSubtractChecked<T>(), ...);
}

TEST(CheckedArithmeticTests, ConstAndRvalueOperandsAreChecked) {
    expectAllChecked<uint8_t, uint16_t, uint32_t, uint64_t, int8_t, int16_t, int32_t, int64_t>();
}

TEST(CheckedArithmeticTests, ConstexprIntervalConstantIsChecked) {
    const int64_t max = std::numeric_limits<int64_t>::max();
    int64_t result = 0;
    try {
        Add::operation(max, Interval::MICROS_PER_DAY, result);
        FAIL();
    } catch (OverflowException& e) {
        ASSERT_STREQ(e.what(), "Overflow exception: Value 9223372036854775807 + 86400000000 is "
                               "not within INT64 range.");
    }
    const int64_t min = std::numeric_limits<int64_t>::min();
    try {
        Subtract::operation(min, Interval::MICROS_PER_DAY, result);
        FAIL();
    } catch (OverflowException& e) {
        ASSERT_STREQ(e.what(), "Overflow exception: Value -9223372036854775808 - 86400000000 is "
                               "not within INT64 range.");
    }
}
