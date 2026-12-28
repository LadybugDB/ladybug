#include <algorithm>
#include <type_traits>
#include <unordered_set>

#include "common/exception/binder.h"
#include "common/exception/message.h"
#include "common/type_utils.h"
#include "function/hash/hash_functions.h"
#include "function/list/functions/list_position_function.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"

using namespace lbug::common;

namespace lbug {
namespace function {

struct ListHasAll {
    static constexpr list_size_t MIN_LIST_SIZE = 32;

    template<typename T>
    static bool matchRemaining(const list_entry_t& left, const list_entry_t& right,
        list_size_t start, const ValueVector& leftVector, const ValueVector& rightVector) {
        DASSERT(left.size > 0);
        auto hash = [](const T& key) {
            hash_t result;
            Hash::operation(key, result);
            return result;
        };
        auto equal = [](const T& a, const T& b) { return Equals::operation(a, b); };
        std::unordered_set<T, decltype(hash), decltype(equal)> missing;
        auto rightData = ListVector::getDataVector(&rightVector);
        auto required = reinterpret_cast<const T*>(ListVector::getListValues(&rightVector, right));
        auto leftData = ListVector::getDataVector(&leftVector);
        auto values = reinterpret_cast<const T*>(ListVector::getListValues(&leftVector, left));
        // Bound the work before reporting a miss even when the right list is much longer.
        while (start < right.size) {
            auto end = start + std::min(left.size, right.size - start);
            for (; start < end; ++start) {
                if (!rightData->isNull(right.offset + start)) {
                    missing.insert(required[start]);
                }
            }
            // For a few distinct keys most probes miss. Keep those buckets sparse.
            if (!missing.empty() && missing.size() < left.size / 4) {
                missing.rehash(4 * missing.size());
            }
            for (auto i = 0u; i < left.size && !missing.empty(); ++i) {
                if (!leftData->isNull(left.offset + i)) {
                    missing.erase(values[i]);
                }
            }
            if (!missing.empty()) {
                return false;
            }
        }
        return true;
    }

    template<typename T>
    static bool containsAll(list_entry_t& left, list_entry_t& right, ValueVector& leftVector,
        ValueVector& rightVector, ValueVector& resultVector) {
        auto rightData = ListVector::getDataVector(&rightVector);
        auto values = reinterpret_cast<T*>(ListVector::getListValues(&rightVector, right));
        auto tail = left;
        uint64_t scanned = 0;
        for (auto i = 0u; i < right.size; ++i) {
            if (rightData->isNull(right.offset + i)) {
                continue;
            }
            int64_t pos = 0;
            ListPosition::operation(tail, values[i], pos, leftVector, *rightData, resultVector);
            if constexpr (!std::is_same_v<T, list_entry_t> && !std::is_same_v<T, struct_entry_t>) {
                if (pos == 0 && tail.size < left.size) {
                    // This value can only be in the prefix. Reject a miss before hashing.
                    list_entry_t prefix{left.offset, left.size - tail.size};
                    ListPosition::operation(prefix, values[i], pos, leftVector, *rightData,
                        resultVector);
                    // Count the exhausted suffix too. Repeated runs of the left list
                    // can wrap often but still cost only a couple of comparisons per key.
                    scanned += tail.size;
                    if (pos != 0 && right.size - i > MIN_LIST_SIZE &&
                        scanned > uint64_t{right.size} + i) {
                        return matchRemaining<T>(left, right, i + 1, leftVector, rightVector);
                    }
                    tail = left;
                }
                // Repeated hits near the front can be cheaper than even one full scan.
                // After that much work, follow a subsequence, keeping the hit for duplicates.
                scanned += pos;
                if (pos > 1 && scanned >= left.size && left.size >= MIN_LIST_SIZE &&
                    (tail.size < left.size || right.size - i > MIN_LIST_SIZE)) {
                    tail.offset += pos - 1;
                    tail.size -= pos - 1;
                }
            }
            if (pos == 0) {
                return false;
            }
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
