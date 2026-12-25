#include <algorithm>
#include <type_traits>
#include <vector>

#include "common/exception/binder.h"
#include "common/exception/message.h"
#include "common/type_utils.h"
#include "function/list/functions/list_position_function.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"

using namespace lbug::common;

namespace lbug {
namespace function {

struct ListHasAll {
    static constexpr uint64_t MIN_SCANS_TO_SORT = 32;

    template<typename T>
    static std::vector<T> sortedMembers(const list_entry_t& list, const ValueVector& vector) {
        auto data = ListVector::getDataVector(&vector);
        auto values = reinterpret_cast<const T*>(ListVector::getListValues(&vector, list));
        std::vector<T> keys;
        keys.reserve(list.size);
        for (auto i = 0u; i < list.size; ++i) {
            if (!data->isNull(list.offset + i)) {
                keys.push_back(values[i]);
            }
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    template<typename T>
    static bool containsAll(list_entry_t& left, list_entry_t& right, ValueVector& leftVector,
        ValueVector& rightVector, ValueVector& resultVector) {
        auto rightData = ListVector::getDataVector(&rightVector);
        auto values = reinterpret_cast<T*>(ListVector::getListValues(&rightVector, right));
        uint64_t scanned = 0;
        std::vector<T> keys;
        for (auto i = 0u; i < right.size; ++i) {
            if (rightData->isNull(right.offset + i)) {
                continue;
            }
            if constexpr ((std::is_integral_v<T> && !std::is_same_v<T, bool>) ||
                          std::is_same_v<T, string_t>) {
                // ListPosition counts the elements examined on each hit. Charge for both
                // building the keys and probing them so repeated early hits keep scanning.
                if (keys.empty() && scanned > MIN_SCANS_TO_SORT * (uint64_t{left.size} + i) &&
                    right.size - i >= MIN_SCANS_TO_SORT) {
                    keys = sortedMembers<T>(left, leftVector);
                }
                if (!keys.empty()) {
                    if (!std::binary_search(keys.begin(), keys.end(), values[i])) {
                        return false;
                    }
                    continue;
                }
            }
            int64_t pos = 0;
            ListPosition::operation(left, values[i], pos, leftVector, *rightData, resultVector);
            if (pos == 0) {
                return false;
            }
            scanned += pos;
        }
        return true;
    }

    static void operation(common::list_entry_t& left, common::list_entry_t& right, uint8_t& result,
        common::ValueVector& leftVector, common::ValueVector& rightVector,
        common::ValueVector& resultVector) {
        result = right.size == 0 ||
                 TypeUtils::visit(ListType::getChildType(rightVector.dataType).getPhysicalType(),
                     [&]<typename T>(T) {
                         return containsAll<T>(left, right, leftVector, rightVector, resultVector);
                     });
    }
};

std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    std::vector<LogicalType> types;
    for (auto& arg : input.arguments) {
        if (arg->dataType == LogicalType::ANY()) {
            types.push_back(LogicalType::LIST(LogicalType::INT64()));
        } else {
            types.push_back(arg->dataType.copy());
        }
    }
    if (types[0] != types[1]) {
        throw common::BinderException(ExceptionMessage::listFunctionIncompatibleChildrenType(
            ListHasAllFunction::name, input.arguments[0]->getDataType().toString(),
            input.arguments[1]->getDataType().toString()));
    }
    return std::make_unique<FunctionBindData>(std::move(types), LogicalType::BOOL());
}

function_set ListHasAllFunction::getFunctionSet() {
    function_set result;
    auto execFunc = ScalarFunction::BinaryExecListStructFunction<list_entry_t, list_entry_t,
        uint8_t, ListHasAll>;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::LIST}, LogicalTypeID::BOOL,
        execFunc);
    function->bindFunc = bindFunc;
    result.push_back(std::move(function));
    return result;
}

} // namespace function
} // namespace lbug
