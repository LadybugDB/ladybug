#include <cstdint>
#include <limits>
#include <string>

#include "common/exception/conversion.h"
#include "common/exception/overflow.h"
#include "common/types/int128_t.h"
#include "common/types/interval_t.h"
#include "common/types/temporal_arith.h"
#include "gtest/gtest.h"

using namespace lbug::common;
using namespace lbug::common::temporal;

template<typename F>
static std::string overflowMessage(F f) {
    try {
        f();
    } catch (OverflowException& e) {
        return e.what();
    }
    return "no exception";
}

TEST(TemporalArithTests, MessagePerKind) {
    EXPECT_EQ(overflowMessage([] { throwOutOfRange(Kind::INTERVAL); }),
        "Overflow exception: Interval value is out of range");
    EXPECT_EQ(overflowMessage([] { throwOutOfRange(Kind::DATE); }),
        "Overflow exception: Date value is out of range");
    EXPECT_EQ(overflowMessage([] { throwOutOfRange(Kind::TIMESTAMP); }),
        "Overflow exception: Timestamp value is out of range");
}

template<typename T>
static void expectCheckedOps() {
    constexpr T max = std::numeric_limits<T>::max();
    constexpr T min = std::numeric_limits<T>::min();
    EXPECT_EQ(add<T>(max - 1, 1, Kind::DATE), max);
    EXPECT_EQ(sub<T>(min + 1, 1, Kind::DATE), min);
    EXPECT_EQ(mul<T>(max / 2, 2, Kind::DATE), max - 1);
    EXPECT_EQ(neg<T>(max, Kind::DATE), min + 1);
    EXPECT_THROW(add<T>(max, 1, Kind::DATE), OverflowException);
    EXPECT_THROW(add<T>(min, -1, Kind::DATE), OverflowException);
    EXPECT_THROW(sub<T>(min, 1, Kind::DATE), OverflowException);
    EXPECT_THROW(sub<T>(max, -1, Kind::DATE), OverflowException);
    EXPECT_THROW(mul<T>(max, 2, Kind::DATE), OverflowException);
    EXPECT_THROW(mul<T>(min, -1, Kind::DATE), OverflowException);
    EXPECT_THROW(neg<T>(min, Kind::DATE), OverflowException);
}

TEST(TemporalArithTests, CheckedOps) {
    expectCheckedOps<int32_t>();
    expectCheckedOps<int64_t>();
    EXPECT_EQ(overflowMessage([] { add<int64_t>(INT64_MAX, 1, Kind::TIMESTAMP); }),
        "Overflow exception: Timestamp value is out of range");
    EXPECT_EQ(
        overflowMessage([] { mul<int64_t>(INT64_MAX, Interval::MICROS_PER_DAY, Kind::INTERVAL); }),
        "Overflow exception: Interval value is out of range");
}

// The portable check is what MSVC builds use; compare it, and TryMultiply on this compiler, with
// the exact int128 product.
TEST(TemporalArithTests, PortableInt64Multiply) {
    const int64_t values[] = {0, 1, -1, 2, -2, 3037000499, 3037000500, -3037000500, 2562047788,
        2562047789, -2562047789, Interval::MICROS_PER_HOUR, -Interval::MICROS_PER_HOUR, 4294967295,
        4294967296, -4294967296, INT64_MAX / 2, INT64_MAX / 2 + 1, INT64_MIN / 2, INT64_MIN / 2 - 1,
        INT64_MAX, INT64_MIN + 1, INT64_MIN};
    for (auto left : values) {
        for (auto right : values) {
            int64_t expected = 0;
            const bool fits = Int128_t::tryCast(int128_t(left) * int128_t(right), expected);
            int64_t portable = 0;
            EXPECT_EQ(lbug::function::tryMultiplyInt64Portable(left, right, portable), fits)
                << left << " * " << right;
            int64_t l = left, r = right, checked = 0;
            EXPECT_EQ(lbug::function::TryMultiply::operation(l, r, checked), fits)
                << left << " * " << right;
            if (fits) {
                EXPECT_EQ(portable, expected) << left << " * " << right;
                EXPECT_EQ(checked, expected) << left << " * " << right;
            }
        }
    }
}

TEST(TemporalArithTests, Narrow32) {
    EXPECT_EQ(narrow32(INT32_MAX, Kind::INTERVAL), INT32_MAX);
    EXPECT_EQ(narrow32(INT32_MIN, Kind::INTERVAL), INT32_MIN);
    EXPECT_THROW(narrow32(int64_t{INT32_MAX} + 1, Kind::INTERVAL), OverflowException);
    EXPECT_THROW(narrow32(int64_t{INT32_MIN} - 1, Kind::INTERVAL), OverflowException);
}

TEST(TemporalArithTests, FloorDivAndMod) {
    const int64_t day = Interval::MICROS_PER_DAY;
    EXPECT_EQ(floorDiv(0, day), 0);
    EXPECT_EQ(floorMod(0, day), 0);
    EXPECT_EQ(floorDiv(day - 1, day), 0);
    EXPECT_EQ(floorMod(day - 1, day), day - 1);
    EXPECT_EQ(floorDiv(-1, day), -1);
    EXPECT_EQ(floorMod(-1, day), day - 1);
    EXPECT_EQ(floorDiv(-day, day), -1);
    EXPECT_EQ(floorMod(-day, day), 0);
    EXPECT_EQ(floorDiv(INT64_MIN, day), -106751992);
    EXPECT_EQ(floorMod(INT64_MIN, day), 71945224192);
    EXPECT_EQ(floorDiv(INT64_MAX, day), 106751991);
    EXPECT_EQ(floorMod(INT64_MAX, day), 14454775807);
}

TEST(TemporalArithTests, IntervalNegate) {
    const interval_t negated = Interval::negate(interval_t{3, -4, 5});
    EXPECT_EQ(negated.months, -3);
    EXPECT_EQ(negated.days, 4);
    EXPECT_EQ(negated.micros, -5);
    const auto intervalOutOfRange = "Overflow exception: Interval value is out of range";
    EXPECT_EQ(overflowMessage([] { Interval::negate(interval_t{INT32_MIN, 0, 0}); }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] { Interval::negate(interval_t{0, INT32_MIN, 0}); }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] { Interval::negate(interval_t{0, 0, INT64_MIN}); }),
        intervalOutOfRange);
}

TEST(TemporalArithTests, IntervalAddition) {
    interval_t sum{};
    Interval::addition(sum, 1, "DAY");
    Interval::addition(sum, 3, "seconds");
    Interval::addition(sum, 5, "us");
    Interval::addition(sum, 2, "y");
    EXPECT_EQ(sum.months, 24);
    EXPECT_EQ(sum.days, 1);
    EXPECT_EQ(sum.micros, 3000005);
    interval_t hours{};
    Interval::addition(hours, INT64_MAX / Interval::MICROS_PER_HOUR, "h");
    EXPECT_EQ(hours.micros, 2562047788 * Interval::MICROS_PER_HOUR);

    const auto intervalOutOfRange = "Overflow exception: Interval value is out of range";
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT64_MAX / Interval::MONTHS_PER_YEAR + 1, "years");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT32_MAX, "months");
        Interval::addition(result, 1, "months");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT32_MAX, "days");
        Interval::addition(result, 1, "days");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT64_MAX, "microseconds");
        Interval::addition(result, 1, "microseconds");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT64_MAX, "hours");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, INT64_MAX / Interval::MICROS_PER_HOUR + 1, "hours");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, 4294967295, "hours");
    }),
        intervalOutOfRange);
    EXPECT_EQ(overflowMessage([] {
        interval_t result{};
        Interval::addition(result, static_cast<uint64_t>(INT64_MAX) + 1, "us");
    }),
        intervalOutOfRange);

    interval_t result{};
    try {
        Interval::addition(result, 1, "Fortnight");
        FAIL() << "no exception";
    } catch (ConversionException& e) {
        EXPECT_STREQ(e.what(), "Conversion exception: Unrecognized interval specifier string: "
                               "fortnight.");
    }
}
