#pragma once

#include "common/types/interval_t.h"
#include "common/types/temporal_arith.h"

namespace lbug {
namespace function {

struct ToYears {
    static inline void operation(int64_t& input, common::interval_t& result) {
        auto months = common::temporal::mul<int64_t>(input, common::Interval::MONTHS_PER_YEAR,
            common::temporal::Kind::INTERVAL);
        result.days = result.micros = 0;
        result.months = common::temporal::narrow32(months, common::temporal::Kind::INTERVAL);
    }
};

struct ToMonths {
    static inline void operation(int64_t& input, common::interval_t& result) {
        result.days = result.micros = 0;
        result.months = common::temporal::narrow32(input, common::temporal::Kind::INTERVAL);
    }
};

struct ToDays {
    static inline void operation(int64_t& input, common::interval_t& result) {
        result.micros = result.months = 0;
        result.days = common::temporal::narrow32(input, common::temporal::Kind::INTERVAL);
    }
};

struct ToHours {
    static inline void operation(int64_t& input, common::interval_t& result) {
        auto micros = common::temporal::mul<int64_t>(input, common::Interval::MICROS_PER_HOUR,
            common::temporal::Kind::INTERVAL);
        result.months = result.days = 0;
        result.micros = micros;
    }
};

struct ToMinutes {
    static inline void operation(int64_t& input, common::interval_t& result) {
        auto micros = common::temporal::mul<int64_t>(input, common::Interval::MICROS_PER_MINUTE,
            common::temporal::Kind::INTERVAL);
        result.months = result.days = 0;
        result.micros = micros;
    }
};

struct ToSeconds {
    static inline void operation(int64_t& input, common::interval_t& result) {
        auto micros = common::temporal::mul<int64_t>(input, common::Interval::MICROS_PER_SEC,
            common::temporal::Kind::INTERVAL);
        result.months = result.days = 0;
        result.micros = micros;
    }
};

struct ToMilliseconds {
    static inline void operation(int64_t& input, common::interval_t& result) {
        auto micros = common::temporal::mul<int64_t>(input, common::Interval::MICROS_PER_MSEC,
            common::temporal::Kind::INTERVAL);
        result.months = result.days = 0;
        result.micros = micros;
    }
};

struct ToMicroseconds {
    static inline void operation(int64_t& input, common::interval_t& result) {
        result.months = result.days = 0;
        result.micros = input;
    }
};

} // namespace function
} // namespace lbug
