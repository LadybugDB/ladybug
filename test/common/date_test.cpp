#include <cstdint>
#include <limits>

#include "common/exception/overflow.h"
#include "common/types/date_t.h"
#include "gtest/gtest.h"

using namespace lbug::common;

TEST(DateTests, IsLeapYearTest) {
    EXPECT_TRUE(Date::isLeapYear(2000));
    EXPECT_FALSE(Date::isLeapYear(2001));
}

TEST(DateTests, FromDateConvertGivesSame) {
    int32_t year, month, day;
    Date::convert(Date::fromDate(1909, 8, 28), year, month, day);
    EXPECT_EQ(1909, year);
    EXPECT_EQ(8, month);
    EXPECT_EQ(28, day);
}

TEST(DateTests, DayRangeMatchesYearRange) {
    EXPECT_EQ(Date::fromDate(Date::MIN_YEAR, 1, 1).days, Date::MIN_DAYS);
    EXPECT_EQ(Date::fromDate(Date::MAX_YEAR, 12, 31).days, Date::MAX_DAYS);
}

TEST(DateTests, ConvertRejectsDaysOutsideRange) {
    int32_t year = 0, month = 0, day = 0;
    Date::convert(date_t(Date::MIN_DAYS), year, month, day);
    EXPECT_EQ(Date::MIN_YEAR, year);
    EXPECT_EQ(1, month);
    EXPECT_EQ(1, day);
    Date::convert(date_t(Date::MAX_DAYS), year, month, day);
    EXPECT_EQ(Date::MAX_YEAR, year);
    EXPECT_EQ(12, month);
    EXPECT_EQ(31, day);

    for (auto days : {Date::MIN_DAYS - 1, Date::MAX_DAYS + 1, std::numeric_limits<int32_t>::min(),
             std::numeric_limits<int32_t>::max()}) {
        try {
            Date::convert(date_t(days), year, month, day);
            FAIL() << days;
        } catch (OverflowException& e) {
            ASSERT_STREQ(e.what(), "Overflow exception: Date value is out of range");
        } catch (std::exception& e) {
            FAIL() << e.what();
        }
    }

    try {
        Date::toString(date_t(Date::MAX_DAYS + 1));
        FAIL();
    } catch (OverflowException& e) {
        ASSERT_STREQ(e.what(), "Overflow exception: Date value is out of range");
    } catch (std::exception& e) {
        FAIL() << e.what();
    }
}

TEST(DateTests, GetDayNameRejectsDaysOutsideRange) {
    EXPECT_EQ("Thursday", Date::getDayName(date_t(Date::MIN_DAYS)));
    EXPECT_EQ("Friday", Date::getDayName(date_t(Date::MAX_DAYS)));
    for (auto days : {Date::MIN_DAYS - 1, Date::MAX_DAYS + 1, std::numeric_limits<int32_t>::min(),
             std::numeric_limits<int32_t>::max()}) {
        try {
            Date::getDayName(date_t(days));
            FAIL() << days;
        } catch (OverflowException& e) {
            ASSERT_STREQ(e.what(), "Overflow exception: Date value is out of range");
        } catch (std::exception& e) {
            FAIL() << e.what();
        }
    }
}
