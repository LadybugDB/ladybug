#include "common/exception/overflow.h"
#include "common/types/interval_t.h"
#include "gtest/gtest.h"
#include "processor/operator/persistent/reader/parquet/parquet_timestamp.h"

using namespace lbug::common;
using namespace lbug::processor;

namespace {

Int96 makeImpalaTimestamp(uint32_t julianDay, int64_t nanosOfDay) {
    auto nanos = static_cast<uint64_t>(nanosOfDay);
    return Int96{{static_cast<uint32_t>(nanos), static_cast<uint32_t>(nanos >> 32), julianDay}};
}

void expectOutOfRange(const Int96& timestamp) {
    try {
        ParquetTimeStampUtils::impalaTimestampToMicroseconds(timestamp);
        FAIL();
    } catch (const OverflowException& e) {
        EXPECT_STREQ(e.what(), "Overflow exception: Timestamp value is out of range");
    }
}

} // namespace

TEST(ParquetTimestampTest, ImpalaTimestampRejectsOverflow) {
    constexpr uint32_t epochJulianDay = ParquetTimeStampUtils::JULIAN_TO_UNIX_EPOCH_DAYS;
    // 294247-01-10 04:00:54.775807 is the largest TIMESTAMP.
    constexpr uint32_t lastJulianDay = epochJulianDay + 106751991;
    constexpr int64_t lastNanosOfDay = 14454775807000;
    EXPECT_EQ(ParquetTimeStampUtils::impalaTimestampToMicroseconds(
                  makeImpalaTimestamp(lastJulianDay, lastNanosOfDay)),
        INT64_MAX);
    EXPECT_EQ(ParquetTimeStampUtils::impalaTimestampToMicroseconds(makeImpalaTimestamp(0, 0)),
        -int64_t{epochJulianDay} * Interval::MICROS_PER_DAY);
    expectOutOfRange(makeImpalaTimestamp(lastJulianDay, lastNanosOfDay + 1000));
    expectOutOfRange(makeImpalaTimestamp(lastJulianDay + 1, 0));
    expectOutOfRange(makeImpalaTimestamp(UINT32_MAX, 0));
}
