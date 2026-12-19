#pragma once

#include "date_t.h"
#include "dtime_t.h"

namespace lbug {
namespace common {

// Type used to represent timestamps (value is in microseconds since 1970-01-01)
struct LBUG_API timestamp_t {
    int64_t value = 0;

    timestamp_t();
    explicit timestamp_t(int64_t value_p);
    timestamp_t& operator=(int64_t value_p);

    // explicit conversion
    explicit operator int64_t() const;

    // Comparison operators with timestamp_t.
    bool operator==(const timestamp_t& rhs) const;
    bool operator!=(const timestamp_t& rhs) const;
    bool operator<=(const timestamp_t& rhs) const;
    bool operator<(const timestamp_t& rhs) const;
    bool operator>(const timestamp_t& rhs) const;
    bool operator>=(const timestamp_t& rhs) const;

    // Comparison operators with date_t.
    bool operator==(const date_t& rhs) const;
    bool operator!=(const date_t& rhs) const;
    bool operator<(const date_t& rhs) const;
    bool operator<=(const date_t& rhs) const;
    bool operator>(const date_t& rhs) const;
    bool operator>=(const date_t& rhs) const;

    // arithmetic operator
    timestamp_t operator+(const interval_t& interval) const;
    timestamp_t operator-(const interval_t& interval) const;

    interval_t operator-(const timestamp_t& rhs) const;
};

struct timestamp_tz_t : public timestamp_t { // NO LINT
    using timestamp_t::timestamp_t;
};
struct timestamp_ns_t : public timestamp_t { // NO LINT
    using timestamp_t::timestamp_t;
};
struct timestamp_ms_t : public timestamp_t { // NO LINT
    using timestamp_t::timestamp_t;
};
struct timestamp_sec_t : public timestamp_t { // NO LINT
    using timestamp_t::timestamp_t;
};

// Note: Aside from some minor changes, this implementation is copied from DuckDB's source code:
// https://github.com/duckdb/duckdb/blob/master/src/include/duckdb/common/types/timestamp.hpp.
// https://github.com/duckdb/duckdb/blob/master/src/common/types/timestamp.cpp.
// For example, instead of using their idx_t type to refer to indices, we directly use uint64_t,
// which is the actual type of idx_t (so we say uint64_t len instead of idx_t len). When more
// functionality is needed, we should first consult these DuckDB links.

// The Timestamp class is a static class that holds helper functions for the Timestamp type.
// timestamp/datetime uses 64 bits, high 32 bits for date and low 32 bits for time
class Timestamp {
public:
    LBUG_API static timestamp_t fromCString(const char* str, uint64_t len);

    // Like fromCString but ignores any parsed UTC offset, preserving the
    // wall-clock time. Used by TIMESTAMP (without TZ) CAST operations.
    LBUG_API static timestamp_t fromCStringLocal(const char* str, uint64_t len);

    // Convert a timestamp object to a std::string in the format "YYYY-MM-DD hh:mm:ss".
    LBUG_API static std::string toString(timestamp_t timestamp);

    // Date header is in the format: %Y%m%d.
    LBUG_API static std::string getDateHeader(const timestamp_t& timestamp);

    // Timestamp header is in the format: %Y%m%dT%H%M%SZ.
    LBUG_API static std::string getDateTimeHeader(const timestamp_t& timestamp);

    LBUG_API static date_t getDate(timestamp_t timestamp);

    LBUG_API static dtime_t getTime(timestamp_t timestamp);

    // Create a Timestamp object from a specified (date, time) combination.
    LBUG_API static timestamp_t fromDateTime(date_t date, dtime_t time);

    // True if the date part of a microsecond timestamp is within the DATE range. Every int64
    // microsecond value is at or before MAX_YEAR-12-31, so only the lower bound is checked.
    static bool isValid(timestamp_t timestamp) {
        return timestamp.value >= int64_t{Date::MIN_DAYS} * Interval::MICROS_PER_DAY;
    }

    // Throws "Timestamp value is out of range" unless isValid(timestamp).
    LBUG_API static void validate(timestamp_t timestamp);

    LBUG_API static bool tryConvertTimestamp(const char* str, uint64_t len, timestamp_t& result);

    // Like tryConvertTimestamp, but in nanoseconds since the epoch and keeping nine fractional
    // digits. Fails if the value is outside the int64 range; result is then unspecified.
    LBUG_API static bool tryConvertTimestampNanos(const char* str, uint64_t len, int64_t& result);

    // Extract the date and time from a given timestamp object.
    LBUG_API static void convert(timestamp_t timestamp, date_t& out_date, dtime_t& out_time);

    // Create a Timestamp object from the specified epochMs.
    LBUG_API static timestamp_t fromEpochMicroSeconds(int64_t epochMs);

    // Create a Timestamp object from the specified epochMs.
    LBUG_API static timestamp_t fromEpochMilliSeconds(int64_t ms);

    // Create a Timestamp object from the specified epochSec.
    LBUG_API static timestamp_t fromEpochSeconds(int64_t sec);

    // Create a Timestamp object from the specified epochNs.
    LBUG_API static timestamp_t fromEpochNanoSeconds(int64_t ns);

    LBUG_API static int32_t getTimestampPart(DatePartSpecifier specifier, timestamp_t timestamp);

    LBUG_API static timestamp_t trunc(DatePartSpecifier specifier, timestamp_t date);

    LBUG_API static int64_t getEpochNanoSeconds(const timestamp_t& timestamp);

    LBUG_API static int64_t getEpochMilliSeconds(const timestamp_t& timestamp);

    LBUG_API static int64_t getEpochSeconds(const timestamp_t& timestamp);

    LBUG_API static bool tryParseUTCOffset(const char* str, uint64_t& pos, uint64_t len,
        int& hour_offset, int& minute_offset);

    static std::string getTimestampConversionExceptionMsg(const char* str, uint64_t len,
        const std::string& typeID = "TIMESTAMP") {
        // NB: str may be null with len 0 (empty-string storage); std::string(nullptr, 0)
        // is UB, so guard inline here to avoid pulling string_utils.h into the public header tree.
        const std::string fraction = typeID == "TIMESTAMP_NS" ? "zzzzzzzzz" : "zzzzzz";
        return "Error occurred during parsing " + typeID + ". Given: \"" +
               (str == nullptr ? std::string{} : std::string(str, len)) +
               "\". Expected format: (YYYY-MM-DD hh:mm:ss[." + fraction + "][+-TT[:tt]])";
    }

    LBUG_API static timestamp_t getCurrentTimestamp();
};

} // namespace common
} // namespace lbug
