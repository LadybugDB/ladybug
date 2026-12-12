#pragma once

#include "expression.h"
#include "function/scalar_function.h"

namespace lbug {
namespace binder {

class ScalarFunctionExpression final : public Expression {
public:
    ScalarFunctionExpression(common::ExpressionType expressionType,
        std::unique_ptr<function::ScalarFunction> function,
        std::unique_ptr<function::FunctionBindData> bindData, expression_vector children,
        std::string uniqueName)
        : Expression{expressionType, bindData->resultType.copy(), std::move(children),
              std::move(uniqueName)},
          function{std::move(function)}, bindData{std::move(bindData)} {}

    const function::ScalarFunction& getFunction() const { return *function; }
    function::FunctionBindData* getBindData() const { return bindData.get(); }
    bool isCast() const;
    // A cast to a built-in type. A user function named CAST_*, or any CAST() to a CREATE TYPE
    // type (which may call a user CAST_TO_<name>), may do anything to the values.
    bool isBuiltInCast() const;

    // Only a field with untyped parts read from a STRUCT can be cast: the type goes to the STRUCT.
    void cast(const common::LogicalType& type) override;

    std::string toStringInternal() const override;

    static std::string getUniqueName(const std::string& functionName,
        const expression_vector& children);

private:
    std::unique_ptr<function::ScalarFunction> function;
    std::unique_ptr<function::FunctionBindData> bindData;
};

} // namespace binder
} // namespace lbug
