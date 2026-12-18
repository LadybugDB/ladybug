#include "binder/binder.h"
#include "binder/expression_binder.h"
#include "planner/operator/logical_filter.h"
#include "planner/planner.h"

using namespace lbug::binder;

namespace lbug {
namespace planner {

void Planner::appendFilters(const expression_vector& predicates, LogicalPlan& plan) {
    for (auto& predicate : predicates) {
        appendFilter(predicate, plan);
    }
}

void Planner::appendFilter(const std::shared_ptr<Expression>& predicate, LogicalPlan& plan) {
    planSubqueryIfNecessary(predicate, plan);
    auto filter = make_shared<LogicalFilter>(predicate, plan.getLastOperator());
    appendFlattens(filter->getGroupsPosToFlatten(), plan);
    filter->setChild(0, plan.getLastOperator());
    filter->computeFactorizedSchema();
    // estimate cardinality
    filter->setCardinality(
        cardinalityEstimator.estimateFilter(plan.getLastOperatorRef(), *predicate));
    plan.setLastOperator(std::move(filter));
}

void Planner::appendNotNullFilter(const std::shared_ptr<Expression>& expression,
    LogicalPlan& plan) {
    Binder binder(clientContext);
    ExpressionBinder expressionBinder(&binder, clientContext);
    appendFilter(expressionBinder.bindNullOperatorExpression(common::ExpressionType::IS_NOT_NULL,
                     expression_vector{expression}),
        plan);
}

} // namespace planner
} // namespace lbug
