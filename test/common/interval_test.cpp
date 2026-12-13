#include <cstdint>
#include <limits>
#include <string>

#include "common/exception/overflow.h"
#include "common/types/interval_t.h"
#include "gtest/gtest.h"

using namespace lbug::common;

TEST(IntervalTests, FromCString) {
    interval_t result;
    result = Interval::fromCString("2 years 4 months 21 days 3 hours 4 minutes 28 us",
        strlen("2 years 4 months 21 days 3 hours 4 minutes 28 us"));
    EXPECT_EQ(result.months, 28);
    EXPECT_EQ(result.days, 21);
    EXPECT_EQ(result.micros, 11040000028);
    result = Interval::fromCString("32 days 48 hours 12 minutes 280 us",
        strlen("32 days 48 hours 12 minutes 280 us"));
    EXPECT_EQ(result.months, 0);
    EXPECT_EQ(result.days, 32);
    EXPECT_EQ(result.micros, 173520000280);
    result = Interval::fromCString(
        "3 years 32 days     2 years 48 hours 12 minutes 280 us 52 days 32 months 20 minutes",
        strlen(
            "3 years 32 days     2 years 48 hours 12 minutes 280 us 52 days 32 months 20 minutes"));
    EXPECT_EQ(result.months, 92);
    EXPECT_EQ(result.days, 84);
    EXPECT_EQ(result.micros, 174720000280);
    result = Interval::fromCString("2 years 4 months 21 days 03:04:00.000028",
        strlen("2 years 4 months 21 days 03:04:00.000028"));
    EXPECT_EQ(result.months, 28);
    EXPECT_EQ(result.days, 21);
    EXPECT_EQ(result.micros, 11040000028);
    result = Interval::fromCString("2 years 4 months 21 days 03:04:00",
        strlen("2 years 4 months 21 days 03:04:00"));
    EXPECT_EQ(result.months, 28);
    EXPECT_EQ(result.days, 21);
    EXPECT_EQ(result.micros, 11040000000);
}

TEST(IntervalTests, toString) {
    std::string result;
    result = Interval::toString(
        Interval::fromCString("4 years 6 months 28 days 700 microseconds 20 seconds",
            strlen("4 years 6 months 28 days 700 microseconds 20 seconds")));
    EXPECT_EQ(result, "4 years 6 months 28 days 00:00:20.0007");

    result = Interval::toString(
        Interval::fromCString("3 hours 2 days 30 years 600 microseconds 200 seconds",
            strlen("3 hours 2 days 30 years 600 microseconds 200 seconds")));
    EXPECT_EQ(result, "30 years 2 days 03:03:20.0006");
}

static void expectIntervalOutOfRange(int64_t (*fn)(const interval_t&), interval_t interval) {
    try {
        fn(interval);
        FAIL();
    } catch (OverflowException& e) {
        ASSERT_STREQ(e.what(), "Overflow exception: Interval value is out of range");
    } catch (std::exception& e) {
        FAIL() << e.what();
    }
}

TEST(IntervalTests, GetMicroIsChecked) {
    constexpr auto int64Max = std::numeric_limits<int64_t>::max();
    constexpr auto int32Max = std::numeric_limits<int32_t>::max();
    constexpr auto int32Min = std::numeric_limits<int32_t>::min();
    EXPECT_EQ(Interval::getMicro(interval_t(13, 1, 1)),
        (365 + 30 + 1) * Interval::MICROS_PER_DAY + 1);
    // 106751991 days 04:00:54.775807 is INT64_MAX microseconds.
    EXPECT_EQ(Interval::getMicro(interval_t(0, 106751991, 14454775807)), int64Max);
    // Days alone exceed INT64 microseconds, but the negative micros bring the total back.
    EXPECT_EQ(Interval::getMicro(interval_t(0, 106751992, -Interval::MICROS_PER_DAY)),
        106751991 * Interval::MICROS_PER_DAY);
    expectIntervalOutOfRange(Interval::getMicro, interval_t(0, 106751991, 14454775808));
    expectIntervalOutOfRange(Interval::getMicro, interval_t(0, 106751992, 0));
    expectIntervalOutOfRange(Interval::getMicro, interval_t(int32Max, 0, 0));
    expectIntervalOutOfRange(Interval::getMicro,
        interval_t(int32Min, int32Min, std::numeric_limits<int64_t>::min()));
}

TEST(IntervalTests, GetNanosecondsIsChecked) {
    constexpr auto maxMicros = std::numeric_limits<int64_t>::max() / Interval::NANOS_PER_MICRO;
    EXPECT_EQ(Interval::getNanoseconds(interval_t(0, 0, maxMicros)),
        maxMicros * Interval::NANOS_PER_MICRO);
    expectIntervalOutOfRange(Interval::getNanoseconds, interval_t(0, 0, maxMicros + 1));
    expectIntervalOutOfRange(Interval::getNanoseconds, interval_t(0, 106751992, 0));
}
