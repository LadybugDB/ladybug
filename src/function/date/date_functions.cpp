#include "function/date/date_functions.h"

#include "common/exception/conversion.h"
#include "function/function.h"
#include "transaction/transaction.h"
#include <format>

namespace lbug {
namespace function {

static bool fitsInt32(int64_t value) {
    return value >= INT32_MIN && value <= INT32_MAX;
}

void MakeDate::operation(int64_t& year, int64_t& month, int64_t& day, common::date_t& result) {
    // No valid date has a component outside int32, so report these with the
    // message Date::fromDate uses for invalid dates.
    if (!fitsInt32(year) || !fitsInt32(month) || !fitsInt32(day)) {
        throw common::ConversionException(
            std::format("Date out of range: {}-{}-{}.", year, month, day));
    }
    result = common::Date::fromDate(static_cast<int32_t>(year), static_cast<int32_t>(month),
        static_cast<int32_t>(day));
}

void CurrentDate::operation(common::date_t& result, void* dataPtr) {
    auto clientContext = reinterpret_cast<FunctionBindData*>(dataPtr)->clientContext;
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto currentTS = transaction->getCurrentTS();
    result = common::Timestamp::getDate(common::timestamp_tz_t(currentTS));
}

void CurrentTimestamp::operation(common::timestamp_tz_t& result, void* dataPtr) {
    auto clientContext = reinterpret_cast<FunctionBindData*>(dataPtr)->clientContext;
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto currentTS = transaction->getCurrentTS();
    result = common::timestamp_tz_t(currentTS);
}

} // namespace function
} // namespace lbug
