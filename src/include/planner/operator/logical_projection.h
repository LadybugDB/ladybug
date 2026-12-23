#pragma once

#include "binder/expression/expression.h"
#include "binder/expression/expression_util.h"
#include "planner/operator/logical_operator.h"

namespace lbug {
namespace planner {

class LBUG_API LogicalProjection : public LogicalOperator {
    static constexpr LogicalOperatorType type_ = LogicalOperatorType::PROJECTION;

public:
    LogicalProjection(binder::expression_vector expressions, std::shared_ptr<LogicalOperator> child,
        binder::expression_map<std::shared_ptr<binder::Expression>> outputs = {})
        : LogicalOperator{type_, std::move(child)}, expressions{std::move(expressions)},
          outputs{std::move(outputs)} {}

    void computeFactorizedSchema() override;
    void computeFlatSchema() override;

    std::string getExpressionsForPrinting() const override {
        return binder::ExpressionUtil::toString(expressions);
    }

    binder::expression_vector getExpressionsToProject() const { return expressions; }
    void setExpressionsToProject(const binder::expression_vector& expressions) {
        this->expressions = expressions;
    }

    std::unordered_set<uint32_t> getDiscardedGroupsPos() const;

    std::unique_ptr<LogicalOperator> copy() override {
        return make_unique<LogicalProjection>(expressions, children[0]->copy(), outputs);
    }

private:
    const std::shared_ptr<binder::Expression>& getOutput(
        const std::shared_ptr<binder::Expression>& expression) const {
        auto it = outputs.find(expression);
        return it == outputs.end() ? expression : it->second;
    }

private:
    binder::expression_vector expressions;
    // The expression that a computed one of the same unique name is in the schema, e.g. the
    // property that is read from a field of a struct.
    binder::expression_map<std::shared_ptr<binder::Expression>> outputs;
};

} // namespace planner
} // namespace lbug
