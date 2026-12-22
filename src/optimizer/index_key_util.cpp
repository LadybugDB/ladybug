#include "optimizer/index_key_util.h"

#include <limits>
#include <optional>
#include <utility>

#include "binder/expression/literal_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "common/type_utils.h"
#include "common/types/value/nested.h"
#include "common/vector/value_vector.h"
#include "function/cast/cast_function_bind_data.h"
#include <concepts>
#include <format>

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace optimizer {

template<typename T>
concept KeyInteger = std::integral<T> && !std::same_as<T, bool>;

template<typename T>
concept SourceInteger = KeyInteger<T> || std::same_as<T, int128_t>;

struct IntegerRange {
    bool isSigned;
    uint32_t numBits;
};

static std::optional<IntegerRange> getIntegerRange(LogicalTypeID typeID) {
    switch (typeID) {
    case LogicalTypeID::INT8:
        return IntegerRange{true, 8};
    case LogicalTypeID::INT16:
        return IntegerRange{true, 16};
    case LogicalTypeID::INT32:
        return IntegerRange{true, 32};
    case LogicalTypeID::INT64:
        return IntegerRange{true, 64};
    case LogicalTypeID::INT128:
        return IntegerRange{true, 128};
    case LogicalTypeID::UINT8:
        return IntegerRange{false, 8};
    case LogicalTypeID::UINT16:
        return IntegerRange{false, 16};
    case LogicalTypeID::UINT32:
        return IntegerRange{false, 32};
    case LogicalTypeID::UINT64:
        return IntegerRange{false, 64};
    case LogicalTypeID::UINT128:
        return IntegerRange{false, 128};
    default:
        return std::nullopt;
    }
}

static bool isKeyType(const LogicalType& type) {
    auto range = getIntegerRange(type.getLogicalTypeID());
    return range.has_value() && range->numBits <= 64;
}

static bool isSourceType(const LogicalType& type) {
    return isKeyType(type) || type.getLogicalTypeID() == LogicalTypeID::INT128;
}

// Whether every value of `from` is also a value of `to`. Lists compare their element types.
static bool keepsEveryValue(const LogicalType& from, const LogicalType& to) {
    if (from.getLogicalTypeID() == LogicalTypeID::LIST &&
        to.getLogicalTypeID() == LogicalTypeID::LIST) {
        return keepsEveryValue(ListType::getChildType(from), ListType::getChildType(to));
    }
    auto fromRange = getIntegerRange(from.getLogicalTypeID());
    auto toRange = getIntegerRange(to.getLogicalTypeID());
    if (!fromRange.has_value() || !toRange.has_value()) {
        return false;
    }
    if (fromRange->isSigned == toRange->isSigned) {
        return toRange->numBits >= fromRange->numBits;
    }
    return toRange->isSigned && toRange->numBits > fromRange->numBits;
}

template<KeyInteger T, SourceInteger S>
static bool tryNarrow(S value, T& result) {
    if constexpr (std::same_as<S, int128_t>) {
        if (value < int128_t(static_cast<int64_t>(std::numeric_limits<T>::min())) ||
            value > int128_t(static_cast<uint64_t>(std::numeric_limits<T>::max()))) {
            return false;
        }
        result = static_cast<T>(value.low);
    } else {
        if (!std::in_range<T>(value)) {
            return false;
        }
        result = static_cast<T>(value);
    }
    return true;
}

static Value narrowValue(const Value& value, const LogicalType& keyType) {
    auto result = Value::createNullValue(keyType);
    if (value.isNull()) {
        return result;
    }
    if (keyType.getLogicalTypeID() == LogicalTypeID::LIST) {
        std::vector<std::unique_ptr<Value>> children;
        for (auto i = 0u; i < NestedVal::getChildrenSize(&value); ++i) {
            children.push_back(std::make_unique<Value>(
                narrowValue(*NestedVal::getChildVal(&value, i), ListType::getChildType(keyType))));
        }
        return Value(keyType.copy(), std::move(children));
    }
    TypeUtils::visit(value.getDataType().getPhysicalType(), [&]<typename S>(S) {
        if constexpr (SourceInteger<S>) {
            TypeUtils::visit(keyType.getPhysicalType(), [&]<typename T>(T) {
                if constexpr (KeyInteger<T>) {
                    T narrowed{};
                    if (tryNarrow(value.getValue<S>(), narrowed)) {
                        result = Value(narrowed);
                    }
                }
            });
        }
    });
    return result;
}

template<KeyInteger T, SourceInteger S>
static void narrowEntry(const ValueVector& input, uint64_t inputPos, ValueVector& result,
    uint64_t resultPos) {
    T narrowed{};
    if (input.isNull(inputPos) || !tryNarrow(input.getValue<S>(inputPos), narrowed)) {
        result.setNull(resultPos, true);
        return;
    }
    result.setNull(resultPos, false);
    result.setValue(resultPos, narrowed);
}

static void narrowKeys(const std::vector<std::shared_ptr<ValueVector>>& params,
    const std::vector<SelectionVector*>& paramSelVectors, ValueVector& result,
    SelectionVector* resultSelVector, void* /*dataPtr*/) {
    // The input is a constant (literals are folded when planning), so it and the result are flat.
    auto& input = *params[0];
    DASSERT(input.state->isFlat() && result.state->isFlat());
    const auto isList = input.dataType.getLogicalTypeID() == LogicalTypeID::LIST;
    if (isList) {
        result.resetAuxiliaryBuffer();
    }
    const auto& inputType = isList ? ListType::getChildType(input.dataType) : input.dataType;
    const auto& keyType = isList ? ListType::getChildType(result.dataType) : result.dataType;
    TypeUtils::visit(inputType.getPhysicalType(), [&]<typename S>(S) {
        if constexpr (SourceInteger<S>) {
            TypeUtils::visit(keyType.getPhysicalType(), [&]<typename T>(T) {
                if constexpr (KeyInteger<T>) {
                    auto inputPos = (*paramSelVectors[0])[0];
                    auto resultPos = (*resultSelVector)[0];
                    if (!isList) {
                        narrowEntry<T, S>(input, inputPos, result, resultPos);
                        return;
                    }
                    if (input.isNull(inputPos)) {
                        result.setNull(resultPos, true);
                        return;
                    }
                    auto entry = input.getValue<list_entry_t>(inputPos);
                    auto resultEntry = ListVector::addList(&result, entry.size);
                    result.setNull(resultPos, false);
                    result.setValue(resultPos, resultEntry);
                    auto* inputValues = ListVector::getDataVector(&input);
                    auto* resultValues = ListVector::getDataVector(&result);
                    for (auto i = 0u; i < entry.size; ++i) {
                        narrowEntry<T, S>(*inputValues, entry.offset + i, *resultValues,
                            resultEntry.offset + i);
                    }
                }
            });
        }
    });
}

bool IndexKeyUtil::isConstant(const std::shared_ptr<Expression>& expression) {
    switch (expression->expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER: {
        return true;
    }
    // TODO(Xiyang): fold parameter expression in binder.
    case ExpressionType::FUNCTION: {
        auto& func = expression->constCast<ScalarFunctionExpression>();
        return func.isCast() && isConstant(func.getChild(0));
    }
    default:
        return false;
    }
}

std::shared_ptr<Expression> IndexKeyUtil::stripWideningCasts(
    const std::shared_ptr<Expression>& expression) {
    if (expression->expressionType != ExpressionType::FUNCTION) {
        return expression;
    }
    auto& function = expression->constCast<ScalarFunctionExpression>();
    if (!function.isBuiltInCast() ||
        !keepsEveryValue(function.getChild(0)->getDataType(), function.getDataType())) {
        return expression;
    }
    return stripWideningCasts(function.getChild(0));
}

static std::shared_ptr<Expression> castTo(const std::shared_ptr<Expression>& key,
    const LogicalType& keyType) {
    auto source = IndexKeyUtil::stripWideningCasts(key);
    auto& sourceType = source->getDataType();
    if (sourceType == keyType) {
        return source;
    }
    const auto isList = keyType.getLogicalTypeID() == LogicalTypeID::LIST;
    if (isList != (sourceType.getLogicalTypeID() == LogicalTypeID::LIST) ||
        !isSourceType(isList ? ListType::getChildType(sourceType) : sourceType)) {
        return nullptr;
    }
    // Named and bound as a cast so that the planner (ExpressionUtil::getNumKeys) looks through it,
    // but a value outside the key's range becomes NULL instead of failing.
    const auto name = "CAST_TO_KEY";
    auto uniqueName = std::format("{}({}, {})", name, source->getUniqueName(), keyType.toString());
    if (source->expressionType == ExpressionType::LITERAL) {
        return std::make_shared<LiteralExpression>(
            narrowValue(source->constCast<LiteralExpression>().getValueRef(), keyType),
            std::move(uniqueName));
    }
    auto function = std::make_unique<function::ScalarFunction>(name,
        std::vector<LogicalTypeID>{sourceType.getLogicalTypeID()}, keyType.getLogicalTypeID(),
        narrowKeys);
    return std::make_shared<ScalarFunctionExpression>(ExpressionType::FUNCTION, std::move(function),
        std::make_unique<function::CastFunctionBindData>(keyType.copy()), expression_vector{source},
        std::move(uniqueName));
}

std::shared_ptr<Expression> IndexKeyUtil::castToKeyType(const std::shared_ptr<Expression>& key,
    const LogicalType& keyType) {
    if (key->getDataType() == keyType) {
        return key;
    }
    return isKeyType(keyType) ? castTo(key, keyType) : nullptr;
}

std::shared_ptr<Expression> IndexKeyUtil::castToKeyListType(const std::shared_ptr<Expression>& list,
    const LogicalType& keyType) {
    auto listType = LogicalType::LIST(keyType.copy());
    if (list->getDataType() == listType) {
        return list;
    }
    return isKeyType(keyType) ? castTo(list, listType) : nullptr;
}

} // namespace optimizer
} // namespace lbug
