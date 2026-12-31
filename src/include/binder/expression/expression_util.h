#pragma once

#include "common/types/types.h"
#include "common/types/value/value.h"
#include "expression.h"

namespace lbug {
namespace binder {

struct LBUG_API ExpressionUtil {
    static expression_vector getExpressionsWithDataType(const expression_vector& expressions,
        common::LogicalTypeID dataTypeID);

    static uint32_t find(const Expression* target, const expression_vector& expressions);

    // Print as a1,a2,a3,...
    static std::string toString(const expression_vector& expressions);
    static std::string toStringOrdered(const expression_vector& expressions);
    // Print as a1=a2, a3=a4,...
    static std::string toString(const std::vector<expression_pair>& expressionPairs);
    // Print as a1=a2
    static std::string toString(const expression_pair& expressionPair);
    static std::string getUniqueName(const expression_vector& expressions);

    static expression_vector excludeExpression(const expression_vector& exprs,
        const Expression& exprToExclude);
    static expression_vector excludeExpressions(const expression_vector& expressions,
        const expression_vector& expressionsToExclude);

    static common::logical_type_vec_t getDataTypes(const expression_vector& expressions);

    static expression_vector removeDuplication(const expression_vector& expressions);

    static bool isEmptyPattern(const Expression& expression);
    static bool isNodePattern(const Expression& expression);
    static bool isRelPattern(const Expression& expression);
    static bool isRecursiveRelPattern(const Expression& expression);
    static bool isNullLiteral(const Expression& expression);
    static bool isBoolLiteral(const Expression& expression);
    static bool isFalseLiteral(const Expression& expression);
    static bool isEmptyList(const Expression& expression);

    static void validateExpressionType(const Expression& expr, common::ExpressionType expectedType);
    static void validateExpressionType(const Expression& expr,
        std::vector<common::ExpressionType> expectedType);

    // Validate data type.
    static void validateDataType(const Expression& expr, const common::LogicalType& expectedType);
    // Validate recursive data type top level (used when child type is unknown).
    static void validateDataType(const Expression& expr, common::LogicalTypeID expectedTypeID);
    static void validateDataType(const Expression& expr,
        const std::vector<common::LogicalTypeID>& expectedTypeIDs);
    template<typename T>
    static T getLiteralValue(const Expression& expr);

    static bool tryCombineDataType(const expression_vector& expressions,
        common::LogicalType& result);

    // Check If we can directly assign a new data type to an expression.
    // This mostly happen when a literal is an empty list. By default, we assign its data type to
    // INT64[] but it can be cast to any other list type at compile time.
    static bool canCastStatically(const Expression& expr, const common::LogicalType& targetType);

    // Typing by use follows field reads only, so the function is told apart by its name.
    static bool isFieldOfStruct(const Expression& expr);
    // A field, of a parameter, a variable or a literal, that still has a part with no type.
    static bool isUntypedFieldRead(const Expression& expr);
    // A NULL or an empty LIST nested in a parameter, a variable or a literal has no type until
    // something reads it. An expression that is untyped as a whole is not counted: its reader
    // types it.
    static bool hasUntypedParts(const Expression& expr);
    // Gives the untyped parts STRING, after taking the types other reads of the value gave them.
    static void typeUntypedParts(Expression& expr);

    static bool canEvaluateAsLiteral(const Expression& expr);
    static common::Value evaluateAsLiteralValue(const Expression& expr);
    // Freezes a skip/limit value into the plan. Marks PARAMETER expressions as baked (see
    // ParameterExpression::markBakedIntoPlan) so the statement is kept off the
    // physical-plan cache. New plan-time bakes of parameter values must mark likewise;
    // execution-time reads must instead re-read the shared Value per execution (cf.
    // LiteralExpressionEvaluator::resolveResultVector).
    static uint64_t evaluateAsSkipLimit(const Expression& expr);
    // The number of keys in a key list that is a literal, a parameter, a cast of either or a
    // LIST_CREATION, read without copying the list: the list's length, or 1 for a single value.
    static uint64_t getNumKeys(const Expression& keys);

    template<typename T>
    using validate_param_func = void (*)(T);

    template<typename T>
    static T getExpressionVal(const Expression& expr, const common::Value& value,
        const common::LogicalType& targetType, validate_param_func<T> validateParamFunc = nullptr);

    template<typename T>
    static T evaluateLiteral(main::ClientContext* context, std::shared_ptr<Expression> expression,
        const common::LogicalType& type, validate_param_func<T> validateParamFunc = nullptr);

    static std::shared_ptr<Expression> applyImplicitCastingIfNecessary(main::ClientContext* context,
        std::shared_ptr<Expression> expr, common::LogicalType targetType);
};

} // namespace binder
} // namespace lbug
