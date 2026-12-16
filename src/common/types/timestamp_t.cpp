#include "common/types/timestamp_t.h"

#include <chrono>
#include <string>

#include "common/exception/conversion.h"
#include "common/types/temporal_arith.h"
#include "function/arithmetic/multiply.h"
#include <format>

namespace lbug {
namespace common {

timestamp_t::timestamp_t() : value(0) {}

timestamp_t::timestamp_t(int64_t value_p) : value(value_p) {}

timestamp_t& timestamp_t::operator=(int64_t value_p) {
    value = value_p;
    return *this;
}

timestamp_t::operator int64_t() const {
    return value;
}

bool timestamp_t::operator==(const timestamp_t& rhs) const {
    return value == rhs.value;
}

bool timestamp_t::operator!=(const timestamp_t& rhs) const {
    return value != rhs.value;
}

bool timestamp_t::operator<=(const timestamp_t& rhs) const {
    return value <= rhs.value;
}

bool timestamp_t::operator<(const timestamp_t& rhs) const {
    return value < rhs.value;
}

bool timestamp_t::operator>(const timestamp_t& rhs) const {
    return value > rhs.value;
}

bool timestamp_t::operator>=(const timestamp_t& rhs) const {
    return value >= rhs.value;
}

bool timestamp_t::operator==(const date_t& rhs) const {
    return rhs == *this;
}

bool timestamp_t::operator!=(const date_t& rhs) const {
    return !(rhs == *this);
}

bool timestamp_t::operator<(const date_t& rhs) const {
    return rhs > *this;
}

bool timestamp_t::operator<=(const date_t& rhs) const {
    return rhs >= *this;
}

bool timestamp_t::operator>(const date_t& rhs) const {
    return rhs < *this;
}

bool timestamp_t::operator>=(const date_t& rhs) const {
    return rhs <= *this;
}

timestamp_t timestamp_t::operator+(const interval_t& interval) const {
    date_t date{};
    date_t result_date{};
    dtime_t time{};
    Timestamp::convert(*this, date, time);
    result_date = date + interval;
    date = result_date;
    int64_t diff =
        interval.micros - ((interval.micros / Interval::MICROS_PER_DAY) * Interval::MICROS_PER_DAY);
    time.micros += diff;
    if (time.micros >= Interval::MICROS_PER_DAY) {
        time.micros -= Interval::MICROS_PER_DAY;
        date.days = temporal::add<int32_t>(date.days, 1, temporal::Kind::TIMESTAMP);
    } else if (time.micros < 0) {
        time.micros += Interval::MICROS_PER_DAY;
        date.days = temporal::sub<int32_t>(date.days, 1, temporal::Kind::TIMESTAMP);
    }
    return Timestamp::fromDateTime(date, time);
}

timestamp_t timestamp_t::operator-(const interval_t& interval) const {
    return (*this) + Interval::negate(interval);
}

interval_t timestamp_t::operator-(const timestamp_t& rhs) const {
    interval_t result{};
    // Compute the magnitude without signed overflow and without abs(INT64_MIN)
    // UB. Note the casts happen *before* the subtraction: casting the result
    // of a signed subtraction (as in (uint64_t)(value - rhs.value)) would still
    // trigger signed overflow UB when the operands have opposite signs.
    // Unsigned subtraction wraps modulo 2^64, yielding the correct magnitude
    // since |value - rhs| <= UINT64_MAX.
    uint64_t diff = value >= rhs.value ?
                        static_cast<uint64_t>(value) - static_cast<uint64_t>(rhs.value) :
                        static_cast<uint64_t>(rhs.value) - static_cast<uint64_t>(value);
    uint64_t days = diff / Interval::MICROS_PER_DAY;
    uint64_t micros = diff % Interval::MICROS_PER_DAY;
    // days <= UINT64_MAX / MICROS_PER_DAY < INT32_MAX and micros < MICROS_PER_DAY,
    // so the narrowing and the negation below cannot overflow.
    result.months = 0;
    result.days = (int32_t)days;
    result.micros = (int64_t)micros;
    if (value < rhs.value) {
        result.days = -result.days;
        result.micros = -result.micros;
    }
    return result;
}

static_assert(sizeof(timestamp_t) == sizeof(int64_t), "timestamp_t was padded");

// nanos receives the seventh to ninth fractional digits of the seconds.
static bool tryConvertTimestampParts(const char* str, uint64_t len, timestamp_t& result,
    int32_t& nanos) {
    uint64_t pos = 0;
    date_t date;
    dtime_t time;
    bool hasOffset = false;
    nanos = 0;

    if (!Date::tryConvertDate(str, len, pos, date, true /*allowTrailing*/)) {
        return false;
    }
    if (pos == len) {
        // no time: only a date
        result = Timestamp::fromDateTime(date, dtime_t(0));
        return true;
    }
    // try to parse a time field
    if (str[pos] == ' ' || str[pos] == 'T') {
        pos++;
    }
    uint64_t time_pos = 0;
    if (!Time::tryConvertTime(str + pos, len - pos, time_pos, time, nanos)) {
        return false;
    }
    pos += time_pos;
    if (pos < len) {
        // skip a "Z" at the end (as per the ISO8601 specs)
        if (str[pos] == 'Z') {
            pos++;
        }
        int hour_offset = 0, minute_offset = 0;
        if (Timestamp::tryParseUTCOffset(str, pos, len, hour_offset, minute_offset)) {
            // The offset is applied to the date and time before they become a timestamp: a local
            // time outside the range can name an instant inside it. The parsed date is in the
            // DATE range and a two-digit offset moves it by a few days at most.
            auto micros = time.micros - (hour_offset * Interval::MICROS_PER_HOUR +
                                            minute_offset * Interval::MICROS_PER_MINUTE);
            auto days = micros / Interval::MICROS_PER_DAY - (micros % Interval::MICROS_PER_DAY < 0);
            date.days += static_cast<int32_t>(days);
            time.micros = micros - days * Interval::MICROS_PER_DAY;
            hasOffset = true;
        }
        // skip any spaces at the end
        while (pos < len && isspace(str[pos])) {
            pos++;
        }
        if (pos < len) {
            return false;
        }
    }
    if (!hasOffset) {
        result = Timestamp::fromDateTime(date, time);
        return true;
    }
    // An offset that moves the instant out of the range fails the parse.
    try {
        result = Timestamp::fromDateTime(date, time);
    } catch (const OverflowException&) {
        return false;
    }
    return true;
}

bool Timestamp::tryConvertTimestamp(const char* str, uint64_t len, timestamp_t& result) {
    int32_t nanos = 0;
    return tryConvertTimestampParts(str, len, result, nanos);
}

bool Timestamp::tryConvertTimestampNanos(const char* str, uint64_t len, int64_t& result) {
    timestamp_t micros;
    int32_t nanos = 0;
    if (!tryConvertTimestampParts(str, len, micros, nanos)) {
        return false;
    }
    // Near the int64 minimum, micros * 1000 is out of range while micros * 1000 + nanos is not, so
    // a negative value with nanoseconds starts from the next microsecond up.
    auto value = micros.value;
    int64_t offset = nanos;
    if (value < 0 && nanos > 0) {
        value += 1;
        offset -= Interval::NANOS_PER_MICRO;
    }
    int64_t scale = Interval::NANOS_PER_MICRO;
    return function::TryMultiply::operation(value, scale, result) &&
           function::AddInPlace::operation(result, offset, result);
}

// string format is YYYY-MM-DDThh:mm:ss[.mmmmmm]
// T may be a space, timezone is not supported yet
// ISO 8601
timestamp_t Timestamp::fromCString(const char* str, uint64_t len) {
    timestamp_t result;
    if (!tryConvertTimestamp(str, len, result)) {
        throw ConversionException(getTimestampConversionExceptionMsg(str, len));
    }
    return result;
}

timestamp_t Timestamp::fromCStringLocal(const char* str, uint64_t len) {
    uint64_t pos = 0;
    date_t date;
    dtime_t time;
    if (!Date::tryConvertDate(str, len, pos, date, true /*allowTrailing*/)) {
        throw ConversionException(getTimestampConversionExceptionMsg(str, len));
    }
    if (pos < len && (str[pos] == ' ' || str[pos] == 'T')) {
        pos++;
    }
    if (pos < len) {
        uint64_t time_pos = 0;
        if (!Time::tryConvertTime(str + pos, len - pos, time_pos, time)) {
            throw ConversionException(getTimestampConversionExceptionMsg(str, len));
        }
        pos += time_pos;
    }
    // Validate trailing chars: allow 'Z', optional UTC offset, whitespace.
    // Reject anything else for consistency with tryConvertTimestamp.
    if (pos < len) {
        if (str[pos] == 'Z') {
            pos++;
        }
        int hour_offset = 0, minute_offset = 0;
        if (Timestamp::tryParseUTCOffset(str, pos, len, hour_offset, minute_offset)) {
            // UTC offset present, deliberately ignored to keep wall-clock time.
        }
        while (pos < len && isspace(str[pos])) {
            pos++;
        }
        if (pos < len) {
            throw ConversionException(getTimestampConversionExceptionMsg(str, len));
        }
    }
    return fromDateTime(date, time);
}

bool Timestamp::tryParseUTCOffset(const char* str, uint64_t& pos, uint64_t len, int& hour_offset,
    int& minute_offset) {
    minute_offset = 0;
    uint64_t curpos = pos;
    // parse the next 3 characters
    if (curpos + 3 > len) {
        // no characters left to parse
        return false;
    }
    char sign_char = str[curpos];
    if (sign_char != '+' && sign_char != '-') {
        // expected either + or -
        return false;
    }
    curpos++;
    if (!isdigit(str[curpos]) || !isdigit(str[curpos + 1])) {
        // expected +HH or -HH
        return false;
    }
    hour_offset = (str[curpos] - '0') * 10 + (str[curpos + 1] - '0');
    if (sign_char == '-') {
        hour_offset = -hour_offset;
    }
    curpos += 2;

    // optional minute specifier: expected either "MM" or ":MM"
    if (curpos >= len) {
        // done, nothing left
        pos = curpos;
        return true;
    }
    if (str[curpos] == ':') {
        curpos++;
    }
    if (curpos + 2 > len || !isdigit(str[curpos]) || !isdigit(str[curpos + 1])) {
        // no MM specifier
        pos = curpos;
        return true;
    }
    // we have an MM specifier: parse it
    minute_offset = (str[curpos] - '0') * 10 + (str[curpos + 1] - '0');
    if (minute_offset >= Interval::MINS_PER_HOUR) {
        return false;
    }
    if (sign_char == '-') {
        minute_offset = -minute_offset;
    }
    pos = curpos + 2;
    return true;
}

std::string Timestamp::toString(timestamp_t timestamp) {
    date_t date;
    dtime_t time;
    Timestamp::convert(timestamp, date, time);
    return Date::toString(date) + " " + Time::toString(time);
}

// Date header is in the format: %Y%m%d.
std::string Timestamp::getDateHeader(const timestamp_t& timestamp) {
    auto date = Timestamp::getDate(timestamp);
    int32_t year = 0, month = 0, day = 0;
    std::string yearStr, monthStr, dayStr;
    Date::convert(date, year, month, day);
    yearStr = std::to_string(year);
    monthStr = std::to_string(month);
    dayStr = std::to_string(day);
    if (month < 10) {
        monthStr = "0" + monthStr;
    }
    if (day < 10) {
        dayStr = "0" + dayStr;
    }
    return std::format("{}{}{}", yearStr, monthStr, dayStr);
}

// Timestamp header is in the format: %Y%m%dT%H%M%SZ.
std::string Timestamp::getDateTimeHeader(const timestamp_t& timestamp) {
    auto dateHeader = getDateHeader(timestamp);
    auto time = Timestamp::getTime(timestamp);
    int32_t hours = 0, minutes = 0, seconds = 0, micros = 0;
    std::string hoursStr, minutesStr, secondsStr;
    Time::convert(time, hours, minutes, seconds, micros);
    hoursStr = std::to_string(hours);
    minutesStr = std::to_string(minutes);
    secondsStr = std::to_string(seconds);

    if (hours < 10) {
        hoursStr = "0" + hoursStr;
    }
    if (minutes < 10) {
        minutesStr = "0" + minutesStr;
    }
    if (seconds < 10) {
        secondsStr = "0" + secondsStr;
    }
    return std::format("{}T{}{}{}Z", dateHeader, hoursStr, minutesStr, secondsStr);
}

date_t Timestamp::getDate(timestamp_t timestamp) {
    // |INT64_MIN / MICROS_PER_DAY| < 2^27, so the day count fits int32.
    return date_t(
        static_cast<int32_t>(temporal::floorDiv(timestamp.value, Interval::MICROS_PER_DAY)));
}

dtime_t Timestamp::getTime(timestamp_t timestamp) {
    return dtime_t(temporal::floorMod(timestamp.value, Interval::MICROS_PER_DAY));
}

timestamp_t Timestamp::fromDateTime(date_t date, dtime_t time) {
    timestamp_t result;
    // Reject dates outside the DATE range with the TIMESTAMP message before
    // Date::convert rejects them with the DATE one.
    if (date.days < Date::MIN_DAYS || date.days > Date::MAX_DAYS) {
        temporal::throwOutOfRange(temporal::Kind::TIMESTAMP);
    }
    int32_t year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0, microsecond = -1;
    Date::convert(date, year, month, day);
    Time::convert(time, hour, minute, second, microsecond);
    auto dayMicros =
        temporal::mul<int64_t>(date.days, Interval::MICROS_PER_DAY, temporal::Kind::TIMESTAMP);
    result.value = temporal::add(dayMicros, time.micros, temporal::Kind::TIMESTAMP);
    return result;
}

void Timestamp::validate(timestamp_t timestamp) {
    if (!isValid(timestamp)) {
        temporal::throwOutOfRange(temporal::Kind::TIMESTAMP);
    }
}

void Timestamp::convert(timestamp_t timestamp, date_t& out_date, dtime_t& out_time) {
    out_date = getDate(timestamp);
    out_time = getTime(timestamp);
}

timestamp_t Timestamp::fromEpochMicroSeconds(int64_t micros) {
    return timestamp_t(micros);
}

timestamp_t Timestamp::fromEpochMilliSeconds(int64_t ms) {
    int64_t microSeconds = 0;
    function::Multiply::operation(ms, Interval::MICROS_PER_MSEC, microSeconds);
    return fromEpochMicroSeconds(microSeconds);
}

// LCOV_EXCL_START
// TODO(Kebing): will add the tests in the timestamp PR
timestamp_t Timestamp::fromEpochSeconds(int64_t sec) {
    int64_t microSeconds = 0;
    function::Multiply::operation(sec, Interval::MICROS_PER_SEC, microSeconds);
    return fromEpochMicroSeconds(microSeconds);
}
// LCOV_EXCL_STOP

// Rounds toward negative infinity for a positive divisor, so that a value before the epoch does
// not move past it.
static int64_t floorDiv(int64_t value, int64_t divisor) {
    return value / divisor - (value % divisor < 0 ? 1 : 0);
}

timestamp_t Timestamp::fromEpochNanoSeconds(int64_t ns) {
    return fromEpochMicroSeconds(floorDiv(ns, Interval::NANOS_PER_MICRO));
}

int32_t Timestamp::getTimestampPart(DatePartSpecifier specifier, timestamp_t timestamp) {
    switch (specifier) {
    case DatePartSpecifier::MICROSECOND:
        return getTime(timestamp).micros % Interval::MICROS_PER_MINUTE;
    case DatePartSpecifier::MILLISECOND:
        return getTimestampPart(DatePartSpecifier::MICROSECOND, timestamp) /
               Interval::MICROS_PER_MSEC;
    case DatePartSpecifier::SECOND:
        return getTimestampPart(DatePartSpecifier::MICROSECOND, timestamp) /
               Interval::MICROS_PER_SEC;
    case DatePartSpecifier::MINUTE:
        return (getTime(timestamp).micros % Interval::MICROS_PER_HOUR) /
               Interval::MICROS_PER_MINUTE;
    case DatePartSpecifier::HOUR:
        return getTime(timestamp).micros / Interval::MICROS_PER_HOUR;
    default:
        date_t date = getDate(timestamp);
        return Date::getDatePart(specifier, date);
    }
}

timestamp_t Timestamp::trunc(DatePartSpecifier specifier, timestamp_t timestamp) {
    int32_t hour = 0, min = 0, sec = 0, micros = 0;
    date_t date;
    dtime_t time;
    Timestamp::convert(timestamp, date, time);
    Time::convert(time, hour, min, sec, micros);
    switch (specifier) {
    case DatePartSpecifier::MICROSECOND:
        return timestamp;
    case DatePartSpecifier::MILLISECOND:
        micros -= micros % Interval::MICROS_PER_MSEC;
        return Timestamp::fromDateTime(date, Time::fromTime(hour, min, sec, micros));
    case DatePartSpecifier::SECOND:
        return Timestamp::fromDateTime(date, Time::fromTime(hour, min, sec, 0 /* microseconds */));
    case DatePartSpecifier::MINUTE:
        return Timestamp::fromDateTime(date,
            Time::fromTime(hour, min, 0 /* seconds */, 0 /* microseconds */));
    case DatePartSpecifier::HOUR:
        return Timestamp::fromDateTime(date,
            Time::fromTime(hour, 0 /* minutes */, 0 /* seconds */, 0 /* microseconds */));
    default:
        date = getDate(timestamp);
        return fromDateTime(Date::trunc(specifier, date), dtime_t(0));
    }
}

int64_t Timestamp::getEpochNanoSeconds(const timestamp_t& timestamp) {
    int64_t result = 0;
    function::Multiply::operation(timestamp.value, Interval::NANOS_PER_MICRO, result);
    return result;
}

int64_t Timestamp::getEpochMilliSeconds(const timestamp_t& timestamp) {
    return floorDiv(timestamp.value, Interval::MICROS_PER_MSEC);
}

int64_t Timestamp::getEpochSeconds(const timestamp_t& timestamp) {
    return floorDiv(timestamp.value, Interval::MICROS_PER_SEC);
}

timestamp_t Timestamp::getCurrentTimestamp() {
    auto now = std::chrono::system_clock::now();
    return Timestamp::fromEpochMilliSeconds(
        duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
}

} // namespace common
} // namespace lbug
