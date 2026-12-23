#include <limits>
#include <optional>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/expression_binder.h"
#include "catalog/catalog.h"
#include "common/exception/binder.h"
#include "common/types/interval_t.h"
#include "common/types/temporal_arith.h"
#include "common/types/timestamp_t.h"
#include "function/built_in_function_utils.h"
#include "function/struct/vector_struct_functions.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::catalog;
using namespace lbug::parser;
using namespace lbug::function;

namespace lbug {
namespace binder {

std::shared_ptr<Expression> ExpressionBinder::bindComparisonExpression(
    const ParsedExpression& parsedExpression) {
    expression_vector children;
    for (auto i = 0u; i < parsedExpression.getNumChildren(); ++i) {
        auto child = bindExpression(*parsedExpression.getChild(i));
        children.push_back(std::move(child));
    }
    return bindComparisonExpression(parsedExpression.getExpressionType(), children);
}

// A node or rel *pattern* expression (e.g. from a MATCH) has an internal ID property and can
// be rewritten to an internal-ID comparison. A plain variable holding a NODE/REL value (e.g. a
// lambda variable bound from `relationships(p)`) is a VariableExpression with a NODE/REL logical
// type but no internal ID, so it must go through the regular value comparison path.
static bool isNodeOrRelPattern(const Expression& expression) {
    if (expression.expressionType != ExpressionType::PATTERN) {
        return false;
    }
    switch (expression.getDataType().getLogicalTypeID()) {
    case LogicalTypeID::NODE:
    case LogicalTypeID::REL:
        return true;
    default:
        return false;
    }
}

// TIMESTAMP is the common type of TIMESTAMP_NS and TIMESTAMP, but casting to it drops the digits
// after the sixth. Such comparisons keep the TIMESTAMP_NS side and use the mixed signatures
// registered in ComparisonFunction.
static bool isTimestampNanosComparison(const expression_vector& children,
    const LogicalType& combinedType) {
    if (combinedType.getLogicalTypeID() != LogicalTypeID::TIMESTAMP) {
        return false;
    }
    auto leftIsNanos = children[0]->dataType.getLogicalTypeID() == LogicalTypeID::TIMESTAMP_NS;
    auto rightIsNanos = children[1]->dataType.getLogicalTypeID() == LogicalTypeID::TIMESTAMP_NS;
    return leftIsNanos != rightIsNanos;
}

// A TIMESTAMP constant inside the TIMESTAMP_NS range converts to TIMESTAMP_NS exactly. The
// comparison then stays a plain TIMESTAMP_NS comparison, which range estimates and zone maps use.
static std::shared_ptr<Expression> tryCastConstantToNanos(ExpressionBinder& binder,
    const std::shared_ptr<Expression>& expression) {
    if (expression->expressionType != ExpressionType::LITERAL) {
        return nullptr;
    }
    const auto& value = expression->constCast<LiteralExpression>().getValue();
    if (!value.isNull()) {
        const auto micros = value.getValue<timestamp_t>().value;
        constexpr auto nanosPerMicro = Interval::NANOS_PER_MICRO;
        if (micros > std::numeric_limits<int64_t>::max() / nanosPerMicro ||
            micros < std::numeric_limits<int64_t>::min() / nanosPerMicro) {
            return nullptr;
        }
    }
    return binder.foldExpression(binder.forceCast(expression, LogicalType::TIMESTAMP_NS()));
}

static std::shared_ptr<Expression> keepName(std::shared_ptr<Expression> replacement,
    const Expression& original) {
    replacement->setAlias(original.hasAlias() ? original.getAlias() : original.toString());
    return replacement;
}

// The rewritten comparison and its TIMESTAMP constant, or empty to compare exactly at run time.
struct TimestampConstantComparison {
    ExpressionType expressionType;
    std::shared_ptr<Expression> constant;
};

// A TIMESTAMP_NS constant n lies within the microsecond from floor(n / 1000), so an ordered
// comparison of whole microseconds against n is one against that floor. `ts < n` and `ts <= n`
// become `ts <= floor`, `ts > n` and `ts >= n` become `ts > floor`.
static std::optional<TimestampConstantComparison> tryConvertNanosConstant(ExpressionBinder& binder,
    ExpressionType expressionType, const std::shared_ptr<Expression>& nanos, bool nanosOnLeft) {
    if (nanos->expressionType != ExpressionType::LITERAL) {
        return {};
    }
    const auto& value = nanos->constCast<LiteralExpression>().getValue();
    if (value.isNull()) {
        return TimestampConstantComparison{expressionType,
            binder.foldExpression(binder.forceCast(nanos, LogicalType::TIMESTAMP()))};
    }
    const auto nanosValue = value.getValue<int64_t>();
    constexpr auto nanosPerMicro = Interval::NANOS_PER_MICRO;
    auto micros = binder.createLiteralExpression(
        Value(timestamp_t{temporal::floorDiv(nanosValue, nanosPerMicro)}));
    if (temporal::floorMod(nanosValue, nanosPerMicro) == 0) {
        return TimestampConstantComparison{expressionType, std::move(micros)};
    }
    // Written as `ts OP n`.
    auto type = nanosOnLeft ? ExpressionTypeUtil::reverseComparisonDirection(expressionType) :
                              expressionType;
    switch (type) {
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
        type = ExpressionType::LESS_THAN_EQUALS;
        break;
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
        type = ExpressionType::GREATER_THAN;
        break;
    default:
        return {};
    }
    if (nanosOnLeft) {
        type = ExpressionTypeUtil::reverseComparisonDirection(type);
    }
    return TimestampConstantComparison{type, std::move(micros)};
}

std::shared_ptr<Expression> ExpressionBinder::bindComparisonExpression(
    ExpressionType expressionType, const expression_vector& children) {
    // Rewrite node or rel comparison
    DASSERT(children.size() == 2);
    if (isNodeOrRelPattern(*children[0]) && isNodeOrRelPattern(*children[1])) {
        expression_vector newChildren;
        newChildren.reserve(children.size());
        for (const auto& child : children) {
            newChildren.push_back(child->constCast<NodeOrRelExpression>().getInternalID());
        }
        return bindComparisonExpression(expressionType, newChildren);
    }

    auto catalog = Catalog::Get(*context);
    auto transaction = transaction::Transaction::Get(*context);
    auto functionName = ExpressionTypeUtil::toString(expressionType);
    LogicalType combinedType(LogicalTypeID::ANY);
    if (!ExpressionUtil::tryCombineDataType(children, combinedType)) {
        throw BinderException(std::format("Type Mismatch: Cannot compare types {} and {}",
            children[0]->dataType.toString(), children[1]->dataType.toString()));
    }
    if (combinedType.getLogicalTypeID() == LogicalTypeID::ANY) {
        combinedType = LogicalType(LogicalTypeID::INT8);
    }
    combinedType = LogicalTypeUtils::purgeAny(combinedType, LogicalType::STRING());
    auto timestampNanos = isTimestampNanosComparison(children, combinedType);
    if (timestampNanos) {
        auto nanosIdx =
            children[0]->dataType.getLogicalTypeID() == LogicalTypeID::TIMESTAMP_NS ? 0u : 1u;
        auto otherIdx = 1 - nanosIdx;
        auto newChildren = children;
        if (auto nanosConstant = tryCastConstantToNanos(*this, children[otherIdx])) {
            newChildren[otherIdx] = keepName(std::move(nanosConstant), *children[otherIdx]);
            return bindComparisonExpression(expressionType, newChildren);
        }
        if (auto converted =
                tryConvertNanosConstant(*this, expressionType, children[nanosIdx], nanosIdx == 0)) {
            newChildren[nanosIdx] = keepName(std::move(converted->constant), *children[nanosIdx]);
            return bindComparisonExpression(converted->expressionType, newChildren);
        }
    }
    std::vector<LogicalType> childrenTypes;
    for (auto& child : children) {
        auto keepNanos =
            timestampNanos && child->dataType.getLogicalTypeID() == LogicalTypeID::TIMESTAMP_NS;
        childrenTypes.push_back(keepNanos ? child->dataType.copy() : combinedType.copy());
    }
    auto entry =
        catalog->getFunctionEntry(transaction, functionName)->ptrCast<FunctionCatalogEntry>();
    auto function = BuiltInFunctionsUtils::matchFunction(functionName, childrenTypes, entry)
                        ->ptrCast<ScalarFunction>();
    expression_vector childrenAfterCast;
    for (auto i = 0u; i < children.size(); ++i) {
        if (children[i]->dataType != childrenTypes[i]) {
            childrenAfterCast.push_back(forceCast(children[i], childrenTypes[i]));
        } else {
            childrenAfterCast.push_back(children[i]);
        }
    }
    if (function->bindFunc) {
        // Resolve exec and select function if necessary
        // Only used for decimal at the moment. See `bindDecimalCompare`.
        function->bindFunc({childrenAfterCast, function, nullptr,
            std::vector<std::string>{} /* optionalParams */});
    }
    auto bindData = std::make_unique<FunctionBindData>(LogicalType(function->returnTypeID));
    auto uniqueExpressionName =
        ScalarFunctionExpression::getUniqueName(function->name, childrenAfterCast);
    if (!timestampNanos) {
        return std::make_shared<ScalarFunctionExpression>(expressionType, function->copy(),
            std::move(bindData), std::move(childrenAfterCast), uniqueExpressionName);
    }
    // Join, lookup and pushdown rules match comparison expression types and assume both sides
    // share one type, so the mixed comparison is bound as a plain function call.
    auto exactComparison = std::make_shared<ScalarFunctionExpression>(ExpressionType::FUNCTION,
        function->copy(), std::move(bindData), childrenAfterCast, uniqueExpressionName);
    if (expressionType != ExpressionType::EQUALS) {
        return exactComparison;
    }
    // Exact equality implies equality after casting TIMESTAMP_NS to TIMESTAMP. Adding that
    // comparison keeps hash joins, primary-key lookups and scan predicates available.
    expression_vector timestampChildren;
    for (auto& child : childrenAfterCast) {
        timestampChildren.push_back(
            child->dataType == combinedType ? child : forceCast(child, combinedType));
    }
    auto timestampComparison = bindComparisonExpression(expressionType, timestampChildren);
    return bindBooleanExpression(ExpressionType::AND,
        expression_vector{std::move(timestampComparison), std::move(exactComparison)});
}

std::shared_ptr<Expression> ExpressionBinder::createEqualityComparisonExpression(
    std::shared_ptr<Expression> left, std::shared_ptr<Expression> right) {
    return bindComparisonExpression(ExpressionType::EQUALS,
        expression_vector{std::move(left), std::move(right)});
}

} // namespace binder
} // namespace lbug
