#include <algorithm>
#include <optional>
#include <string_view>

#include "binder/expression/expression_util.h"
#include "common/exception/binder.h"
#include "common/type_utils.h"
#include "function/list/functions/list_position_function.h"
#include "function/list/vector_list_functions.h"
#include "function/scalar_function.h"
#include <format>

using namespace lbug::common;
using namespace lbug::binder;

namespace lbug {
namespace function {

// `x IN list` is parsed into list_contains, so this also defines IN over a list.
// Under openCypher three-valued logic, `x IN list` is `x = v1 OR x = v2 ...`: a NULL member
// never matches, but a list without a match is NULL (not false) when any member is NULL.
// (DuckDB's list_contains instead returns false when no member matches even with NULLs.)
static bool listHasNullMember(common::list_entry_t& list, common::ValueVector& listVector) {
    auto* dataVector = common::ListVector::getDataVector(&listVector);
    for (auto i = 0u; i < list.size; ++i) {
        if (dataVector->isNull(list.offset + i)) {
            return true;
        }
    }
    return false;
}

// After the membership scan below leaves `false` where no non-NULL member matched, convert
// to NULL when the list holds a NULL member (and neither the list nor the element itself
// is NULL, in which case the executor already nulled the result).
// Nulls out every `false` result when hasNull is true, skipping rows the executor already
// nulled (NULL list or element) or that matched (true).
static void nullOutFalseResults(const std::vector<std::shared_ptr<common::ValueVector>>& params,
    const std::vector<common::SelectionVector*>& paramSelVectors, common::ValueVector& result,
    common::SelectionVector* resultSelVector, bool hasNull) {
    if (!hasNull) {
        return;
    }
    const bool bothFlat = params[0]->state->isFlat() && params[1]->state->isFlat();
    const auto numRows = params[0]->state->isFlat() ? paramSelVectors[1]->getSelSize() :
                                                      paramSelVectors[0]->getSelSize();
    for (common::sel_t i = 0; i < numRows; ++i) {
        const auto resPos = (*resultSelVector)[bothFlat ? 0 : i];
        if (result.isNull(resPos) || result.getValue<uint8_t>(resPos)) {
            continue;
        }
        result.setNull(resPos, true);
    }
}

static void fixFalseToNullForNullMembers(
    const std::vector<std::shared_ptr<common::ValueVector>>& params,
    const std::vector<common::SelectionVector*>& paramSelVectors, common::ValueVector& result,
    common::SelectionVector* resultSelVector) {
    auto& listVector = *params[0];
    const bool listFlat = listVector.state->isFlat();
    if (listFlat) {
        // One list applies to every row of the call: test it for a NULL member once.
        const auto lPos = (*paramSelVectors[0])[0];
        if (listVector.isNull(lPos)) {
            return;
        }
        auto list = listVector.getValue<common::list_entry_t>(lPos);
        nullOutFalseResults(params, paramSelVectors, result, resultSelVector,
            listHasNullMember(list, listVector));
        return;
    }
    const auto numRows = paramSelVectors[0]->getSelSize();
    for (common::sel_t i = 0; i < numRows; ++i) {
        const auto lPos = (*paramSelVectors[0])[i];
        const auto resPos = (*resultSelVector)[i];
        if (result.isNull(resPos) || result.getValue<uint8_t>(resPos)) {
            continue;
        }
        if (listVector.isNull(lPos)) {
            continue;
        }
        auto list = listVector.getValue<common::list_entry_t>(lPos);
        if (listHasNullMember(list, listVector)) {
            result.setNull(resPos, true);
        }
    }
}

struct ListContains {
    template<typename T>
    static void operation(common::list_entry_t& list, T& element, uint8_t& result,
        common::ValueVector& listVector, common::ValueVector& elementVector,
        common::ValueVector& resultVector) {
        int64_t pos = 0;
        ListPosition::operation(list, element, pos, listVector, elementVector, resultVector);
        result = (pos != 0);
    }

    template<typename T>
    static void exec(const std::vector<std::shared_ptr<common::ValueVector>>& params,
        const std::vector<common::SelectionVector*>& paramSelVectors, common::ValueVector& result,
        common::SelectionVector* resultSelVector, void* dataPtr) {
        ScalarFunction::BinaryExecListStructFunction<common::list_entry_t, T, uint8_t,
            ListContains>(params, paramSelVectors, result, resultSelVector, dataPtr);
        fixFalseToNullForNullMembers(params, paramSelVectors, result, resultSelVector);
    }
};

// The members of a list, sorted for binary search, so a build allocates one buffer per vector
// rather than a node per member. For a list that can change between calls, the list the keys were
// built from is kept too, to detect a change.
struct ListContainsBindData final : FunctionBindData {
    std::vector<uint64_t> integerKeys;
    std::vector<std::string_view> stringKeys;
    // The bytes of the string members, which stringKeys and builtStringList point into.
    std::string stringData;
    // The list the keys were built from, in list order and with its NULLs.
    std::vector<std::optional<uint64_t>> builtIntegerList;
    std::vector<std::optional<std::string_view>> builtStringList;
    bool isBuilt = false;
    // Whether the built list holds a NULL member. Set by build(), so keyed exec paths can
    // null out non-matches without rescanning the list.
    bool hasNullMember = false;

    template<typename T>
    const auto& builtList() const {
        if constexpr (std::is_same_v<T, string_t>) {
            return builtStringList;
        } else {
            return builtIntegerList;
        }
    }

    ListContainsBindData(std::vector<LogicalType> paramTypes, LogicalType resultType)
        : FunctionBindData{std::move(paramTypes), std::move(resultType)} {}

    // A copy starts without keys, so no two copies share views into one stringData.
    std::unique_ptr<FunctionBindData> copy() const override {
        return std::make_unique<ListContainsBindData>(LogicalType::copy(paramTypes),
            resultType.copy());
    }
};

template<typename T>
concept KeyedListElement =
    std::is_same_v<T, string_t> ||
    (std::is_integral_v<T> && !std::is_same_v<T, bool> && sizeof(T) <= sizeof(uint64_t));

// The linear membership test, as a select operation.
struct ListContainsScan {
    template<typename T>
    static void operation(list_entry_t& list, T& element, uint8_t& result, ValueVector& listVector,
        ValueVector& elementVector, ValueVector& resultVector, void* /*dataPtr*/) {
        ListContains::operation(list, element, result, listVector, elementVector, resultVector);
    }
};

// list_contains over a literal or parameter list, the same for every row of an execution:
// binary-search the list's sorted members instead of scanning the list per row. Each execution
// copies the plan's operators and their bind data, so a cached plan run with another parameter
// list builds its keys again.
struct ListContainsConstantList {
    // The keys hold one list, so a list that is not flat, or whose element type is not the
    // element's, is scanned instead.
    static bool canUseKeys(const std::vector<std::shared_ptr<ValueVector>>& params, void* dataPtr) {
        return dataPtr != nullptr && params[0]->state->isFlat() &&
               ListType::getChildType(params[0]->dataType) == params[1]->dataType;
    }

    // Returns whether the call searches the keys, building them on first use. A call of one row
    // scans rather than sorting the whole list, unless the keys are already built.
    template<KeyedListElement T>
    static bool useKeys(const std::vector<std::shared_ptr<ValueVector>>& params,
        const SelectionVector& listSelVector, uint64_t numRows, void* dataPtr) {
        if (!canUseKeys(params, dataPtr)) {
            return false;
        }
        auto& bindData = *static_cast<ListContainsBindData*>(dataPtr);
        if (bindData.isBuilt) {
            return true;
        }
        auto& listVector = *params[0];
        const auto pos = listSelVector[0];
        if (numRows <= 1 || listVector.isNull(pos)) {
            return false;
        }
        build<T>(bindData, listVector.getValue<list_entry_t>(pos), listVector);
        return true;
    }

    template<KeyedListElement T>
    static void operation(list_entry_t& /*list*/, T& element, uint8_t& result,
        ValueVector& /*listVector*/, ValueVector& /*elementVector*/, ValueVector& /*resultVector*/,
        void* dataPtr) {
        const auto& bindData = *static_cast<ListContainsBindData*>(dataPtr);
        if constexpr (std::is_same_v<T, string_t>) {
            result = std::binary_search(bindData.stringKeys.begin(), bindData.stringKeys.end(),
                element.getAsStringView());
        } else {
            result = std::binary_search(bindData.integerKeys.begin(), bindData.integerKeys.end(),
                static_cast<uint64_t>(element));
        }
    }

    // KEEP_LIST also records the list, which only a list that can change between calls needs.
    template<KeyedListElement T, bool KEEP_LIST = false>
    static void build(ListContainsBindData& bindData, const list_entry_t& list,
        ValueVector& listVector) {
        bindData.isBuilt = false;
        bindData.hasNullMember = false;
        auto dataVector = ListVector::getDataVector(&listVector);
        const auto values = reinterpret_cast<T*>(ListVector::getListValues(&listVector, list));
        if constexpr (std::is_same_v<T, string_t>) {
            bindData.stringData.clear();
            bindData.stringKeys.resize(list.size);
            if constexpr (KEEP_LIST) {
                bindData.builtStringList.assign(list.size, std::nullopt);
            }
            uint64_t numBytes = 0;
            for (auto i = 0u; i < list.size; ++i) {
                if (!dataVector->isNull(list.offset + i)) {
                    numBytes += values[i].len;
                }
            }
            // Reserved up front, so appending never moves the bytes the views point into.
            bindData.stringData.reserve(numBytes);
            uint64_t numKeys = 0;
            for (auto i = 0u; i < list.size; ++i) {
                if (dataVector->isNull(list.offset + i)) {
                    bindData.hasNullMember = true;
                    continue;
                }
                const auto value = values[i].getAsStringView();
                const auto start = bindData.stringData.size();
                bindData.stringData.append(value);
                const std::string_view key{bindData.stringData.data() + start, value.size()};
                if constexpr (KEEP_LIST) {
                    bindData.builtStringList[i] = key;
                }
                bindData.stringKeys[numKeys++] = key;
            }
            bindData.stringKeys.resize(numKeys);
            std::sort(bindData.stringKeys.begin(), bindData.stringKeys.end());
        } else {
            bindData.integerKeys.resize(list.size);
            if constexpr (KEEP_LIST) {
                bindData.builtIntegerList.assign(list.size, std::nullopt);
            }
            uint64_t numKeys = 0;
            for (auto i = 0u; i < list.size; ++i) {
                if (dataVector->isNull(list.offset + i)) {
                    bindData.hasNullMember = true;
                    continue;
                }
                const auto key = static_cast<uint64_t>(values[i]);
                if constexpr (KEEP_LIST) {
                    bindData.builtIntegerList[i] = key;
                }
                bindData.integerKeys[numKeys++] = key;
            }
            bindData.integerKeys.resize(numKeys);
            std::sort(bindData.integerKeys.begin(), bindData.integerKeys.end());
        }
        bindData.isBuilt = true;
    }

    template<KeyedListElement T>
    static void exec(const std::vector<std::shared_ptr<ValueVector>>& params,
        const std::vector<SelectionVector*>& paramSelVectors, ValueVector& result,
        SelectionVector* resultSelVector, void* dataPtr) {
        if (useKeys<T>(params, *paramSelVectors[0], paramSelVectors[1]->getSelSize(), dataPtr)) {
            ScalarFunction::BinaryExecWithBindData<list_entry_t, T, uint8_t,
                ListContainsConstantList>(params, paramSelVectors, result, resultSelVector,
                dataPtr);
            // Keys already record whether the (flat) list holds a NULL, so reuse the flag
            // instead of rescanning the list per row.
            nullOutFalseResults(params, paramSelVectors, result, resultSelVector,
                static_cast<ListContainsBindData*>(dataPtr)->hasNullMember);
            return;
        }
        ScalarFunction::BinaryExecListStructFunction<list_entry_t, T, uint8_t, ListContains>(params,
            paramSelVectors, result, resultSelVector, dataPtr);
        fixFalseToNullForNullMembers(params, paramSelVectors, result, resultSelVector);
    }

    // Mirrors exec: select gets no selection vectors, so the executors read the vectors' states.
    template<KeyedListElement T>
    static bool select(const std::vector<std::shared_ptr<ValueVector>>& params,
        SelectionVector& selVector, void* dataPtr) {
        if (useKeys<T>(params, params[0]->state->getSelVector(),
                params[1]->state->getSelVector().getSelSize(), dataPtr)) {
            return ScalarFunction::BinarySelectWithBindData<list_entry_t, T,
                ListContainsConstantList>(params, selVector, dataPtr);
        }
        return ScalarFunction::BinarySelectWithBindData<list_entry_t, T, ListContainsScan>(params,
            selVector, dataPtr);
    }
};

// list_contains over a list that can differ between calls. When one list applies to all rows of a
// call (a flat list against unflat elements), its keys are used, and rebuilt when the list changes.
struct ListContainsFlatList {
    // A call needs this many rows to rebuild a changed list's keys; with fewer, sorting a long list
    // costs more than scanning it per row.
    static constexpr uint64_t MIN_ROWS_TO_BUILD_KEYS = 64;

    static bool canUseKeys(const std::vector<std::shared_ptr<ValueVector>>& params, void* dataPtr) {
        return ListContainsConstantList::canUseKeys(params, dataPtr) && !params[1]->state->isFlat();
    }

    // Returns whether the keys hold the members of the call's list, building them if the call has
    // enough rows. The list is compared in full on every call, since a list vector can be
    // overwritten in place between calls.
    template<KeyedListElement T>
    static bool refresh(ListContainsBindData& bindData, ValueVector& listVector,
        const SelectionVector& listSelVector, uint64_t numRows) {
        const auto pos = listSelVector[0];
        if (listVector.isNull(pos)) {
            return false;
        }
        auto& list = listVector.getValue<list_entry_t>(pos);
        if (bindData.isBuilt && isBuiltFrom<T>(bindData, list, listVector)) {
            return true;
        }
        if (numRows < MIN_ROWS_TO_BUILD_KEYS) {
            return false;
        }
        ListContainsConstantList::build<T, true /* KEEP_LIST */>(bindData, list, listVector);
        return true;
    }

    template<KeyedListElement T>
    static bool isBuiltFrom(const ListContainsBindData& bindData, const list_entry_t& list,
        ValueVector& listVector) {
        const auto& built = bindData.builtList<T>();
        if (built.size() != list.size) {
            return false;
        }
        auto dataVector = ListVector::getDataVector(&listVector);
        const auto values = reinterpret_cast<T*>(ListVector::getListValues(&listVector, list));
        for (auto i = 0u; i < list.size; ++i) {
            if (dataVector->isNull(list.offset + i)) {
                if (built[i].has_value()) {
                    return false;
                }
                continue;
            }
            if constexpr (std::is_same_v<T, string_t>) {
                if (built[i] != values[i].getAsStringView()) {
                    return false;
                }
            } else {
                if (built[i] != static_cast<uint64_t>(values[i])) {
                    return false;
                }
            }
        }
        return true;
    }

    template<KeyedListElement T>
    static void exec(const std::vector<std::shared_ptr<ValueVector>>& params,
        const std::vector<SelectionVector*>& paramSelVectors, ValueVector& result,
        SelectionVector* resultSelVector, void* dataPtr) {
        if (canUseKeys(params, dataPtr) &&
            refresh<T>(*static_cast<ListContainsBindData*>(dataPtr), *params[0],
                *paramSelVectors[0], paramSelVectors[1]->getSelSize())) {
            ScalarFunction::BinaryExecWithBindData<list_entry_t, T, uint8_t,
                ListContainsConstantList>(params, paramSelVectors, result, resultSelVector,
                dataPtr);
            // Keys already record whether the (flat) list holds a NULL, so reuse the flag
            // instead of rescanning the list per row.
            nullOutFalseResults(params, paramSelVectors, result, resultSelVector,
                static_cast<ListContainsBindData*>(dataPtr)->hasNullMember);
            return;
        }
        ScalarFunction::BinaryExecListStructFunction<list_entry_t, T, uint8_t, ListContains>(params,
            paramSelVectors, result, resultSelVector, dataPtr);
        fixFalseToNullForNullMembers(params, paramSelVectors, result, resultSelVector);
    }

    template<KeyedListElement T>
    static bool select(const std::vector<std::shared_ptr<ValueVector>>& params,
        SelectionVector& selVector, void* dataPtr) {
        if (canUseKeys(params, dataPtr) &&
            refresh<T>(*static_cast<ListContainsBindData*>(dataPtr), *params[0],
                params[0]->state->getSelVector(), params[1]->state->getSelVector().getSelSize())) {
            return ScalarFunction::BinarySelectWithBindData<list_entry_t, T,
                ListContainsConstantList>(params, selVector, dataPtr);
        }
        return ScalarFunction::BinarySelectWithBindData<list_entry_t, T, ListContainsScan>(params,
            selVector, dataPtr);
    }
};

static bool fitsInInt64(const LogicalType& type) {
    switch (type.getLogicalTypeID()) {
    case LogicalTypeID::INT8:
    case LogicalTypeID::INT16:
    case LogicalTypeID::INT32:
    case LogicalTypeID::INT64:
    case LogicalTypeID::UINT8:
    case LogicalTypeID::UINT16:
    case LogicalTypeID::UINT32:
        return true;
    default:
        return false;
    }
}

static bool isConstantList(const Expression& listExpr) {
    return listExpr.expressionType == ExpressionType::LITERAL ||
           listExpr.expressionType == ExpressionType::PARAMETER;
}

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    auto scalarFunction = input.definition->ptrCast<ScalarFunction>();
    // for list_contains(list, input), we expect input and list child have the same type, if list
    // is empty, we use in the input type. Otherwise, we use list child type because casting list
    // is more expensive.
    std::vector<LogicalType> paramTypes;
    LogicalType childType;
    auto listExpr = input.arguments[0];
    auto elementExpr = input.arguments[1];
    // A NULL literal (or unbound parameter) list has type ANY and no child type.
    if (ExpressionUtil::isEmptyList(*listExpr) ||
        listExpr->getDataType().getLogicalTypeID() == LogicalTypeID::ANY) {
        childType = elementExpr->getDataType().copy();
    } else {
        auto& listChildType = ListType::getChildType(listExpr->getDataType());
        auto& elementType = elementExpr->getDataType();
        if (!LogicalTypeUtils::tryGetMaxLogicalType(listChildType, elementType, childType)) {
            throw BinderException(std::format("Cannot compare {} and {} in list_contains function.",
                listChildType.toString(), elementType.toString()));
        }
        // As comparisons do, cast a constant integer list to SERIAL rather than the SERIAL
        // element, so a SERIAL primary key stays usable for index lookups.
        if (elementType.getLogicalTypeID() == LogicalTypeID::SERIAL && isConstantList(*listExpr) &&
            fitsInInt64(listChildType)) {
            childType = LogicalType::SERIAL();
        }
    }
    if (childType.getLogicalTypeID() == LogicalTypeID::ANY) {
        childType = LogicalType::STRING();
    }
    auto listType = LogicalType::LIST(childType.copy());
    paramTypes.push_back(listType.copy());
    paramTypes.push_back(childType.copy());
    auto useKeys = false;
    TypeUtils::visit(childType.getPhysicalType(), [&]<typename T>(T) {
        scalarFunction->selectFunc = nullptr;
        if constexpr (KeyedListElement<T>) {
            useKeys = true;
            if (isConstantList(*listExpr)) {
                scalarFunction->execFunc = ListContainsConstantList::exec<T>;
                scalarFunction->selectFunc = ListContainsConstantList::select<T>;
            } else {
                scalarFunction->execFunc = ListContainsFlatList::exec<T>;
                scalarFunction->selectFunc = ListContainsFlatList::select<T>;
            }
            return;
        }
        scalarFunction->execFunc = ListContains::exec<T>;
    });
    if (useKeys) {
        return std::make_unique<ListContainsBindData>(std::move(paramTypes), LogicalType::BOOL());
    }
    return std::make_unique<FunctionBindData>(std::move(paramTypes), LogicalType::BOOL());
}

function_set ListContainsFunction::getFunctionSet() {
    function_set result;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::ANY}, LogicalTypeID::BOOL);
    function->bindFunc = bindFunc;
    result.push_back(std::move(function));
    return result;
}

} // namespace function
} // namespace lbug
