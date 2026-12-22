#include "optimizer/count_existence_optimizer.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

#include "binder/binder.h"
#include "binder/expression/aggregate_function_expression.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression_binder.h"
#include "binder/expression_visitor.h"
#include "function/aggregate/count.h"
#include "function/aggregate/count_star.h"
#include "optimizer/bool_folding_optimizer.h"
#include "optimizer/limit_push_down_optimizer.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/operator_properties.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::planner;

namespace lbug {
namespace optimizer {

namespace {

struct Counts {
    std::unordered_set<std::string> names;
    // The value COUNT(x) counts, or nullptr for COUNT(*).
    std::shared_ptr<Expression> argument;
};

// The aggregate's counts if all of them are zero for the same input: only COUNT(*)s (each has its
// own name), or only COUNT(x) and COUNT(DISTINCT x) of one x.
std::optional<Counts> getCountsOfSameRows(const expression_vector& aggregates) {
    Counts counts;
    for (auto& expr : aggregates) {
        if (expr->expressionType != ExpressionType::AGGREGATE_FUNCTION) {
            return std::nullopt;
        }
        const auto& name = expr->constCast<AggregateFunctionExpression>().getFunction().name;
        std::shared_ptr<Expression> argument;
        if (name == function::CountFunction::name) {
            argument = expr->getChild(0);
        } else if (name != function::CountStarFunction::name) {
            return std::nullopt;
        }
        if (!counts.names.empty() && (argument == nullptr) != (counts.argument == nullptr)) {
            return std::nullopt;
        }
        if (argument != nullptr && counts.argument != nullptr &&
            argument->getUniqueName() != counts.argument->getUniqueName()) {
            return std::nullopt;
        }
        counts.names.insert(expr->getUniqueName());
        counts.argument = argument;
    }
    if (counts.names.empty()) {
        return std::nullopt;
    }
    return counts;
}

// Whether `expr` is `count OP literal` or `literal OP count` with the same result for every
// count >= 1, so a count capped at 1 gives the same answer.
bool isExistenceComparison(const Expression& expr, const Counts& counts) {
    if (!ExpressionTypeUtil::isComparison(expr.expressionType)) {
        return false;
    }
    auto type = expr.expressionType;
    auto count = expr.getChild(0);
    auto literal = expr.getChild(1);
    if (!counts.names.contains(count->getUniqueName())) {
        std::swap(count, literal);
        type = ExpressionTypeUtil::reverseComparisonDirection(type);
    }
    if (!counts.names.contains(count->getUniqueName()) ||
        literal->expressionType != ExpressionType::LITERAL) {
        return false;
    }
    const auto& value = literal->constCast<LiteralExpression>().getValueRef();
    if (value.isNull() || value.getDataType().getLogicalTypeID() != LogicalTypeID::INT64) {
        return false;
    }
    const auto bound = value.getValue<int64_t>();
    switch (type) {
    case ExpressionType::GREATER_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
        return bound < 1;
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
        return bound <= 1;
    default:
        return false;
    }
}

bool usesCountsOnlyForExistence(const Expression& expr, const Counts& counts) {
    // A lambda's body, which can read the count, is not among its children.
    if (counts.names.contains(expr.getUniqueName()) ||
        expr.expressionType == ExpressionType::LAMBDA) {
        return false;
    }
    if (isExistenceComparison(expr, counts)) {
        return true;
    }
    for (auto& child : ExpressionChildrenCollector::collectChildren(expr)) {
        if (!usesCountsOnlyForExistence(*child, counts)) {
            return false;
        }
    }
    return true;
}

// An internal ID is NULL only in rows that an operator below fills with NULLs, such as an optional
// match. The binder counts an enforced primary key as the internal ID.
bool countArgumentCanBeNull(const Expression& argument, const LogicalOperator& input) {
    if (argument.expressionType != ExpressionType::PROPERTY ||
        !argument.constCast<PropertyExpression>().isInternalID()) {
        return true;
    }
    return subtreeCanSupplyNulls(input);
}

bool projectsOnlyExistence(const Counts& counts, const expression_vector& projections) {
    for (auto& expr : projections) {
        if (!usesCountsOnlyForExistence(*expr, counts)) {
            return false;
        }
    }
    return true;
}

// The aggregate's counts if the projection above uses them only to decide whether the aggregate's
// input has a row, and the input may stop at its first row.
std::optional<Counts> getExistenceCounts(const LogicalProjection& projection,
    const LogicalAggregate& aggregate) {
    if (!aggregate.getAllKeys().empty()) {
        return std::nullopt;
    }
    auto counts = getCountsOfSameRows(aggregate.getAggregates());
    if (!counts.has_value() ||
        !projectsOnlyExistence(*counts, projection.getExpressionsToProject())) {
        return std::nullopt;
    }
    if (subtreeHasVolatileEffects(*aggregate.getChild(0))) {
        return std::nullopt;
    }
    return counts;
}

bool isProjectionOverAggregate(const LogicalOperator& op) {
    return op.getOperatorType() == LogicalOperatorType::PROJECTION &&
           op.getChild(0)->getOperatorType() == LogicalOperatorType::AGGREGATE;
}

bool containsExistenceCheck(const LogicalOperator& op) {
    if (isProjectionOverAggregate(op)) {
        const auto& projection = op.constCast<LogicalProjection>();
        const auto& aggregate = op.getChild(0)->constCast<LogicalAggregate>();
        if (getExistenceCounts(projection, aggregate).has_value()) {
            return true;
        }
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (containsExistenceCheck(*op.getChild(i))) {
            return true;
        }
    }
    return false;
}

bool isLimitOfAtMostOne(const LogicalOperator& op) {
    if (op.getOperatorType() != LogicalOperatorType::LIMIT) {
        return false;
    }
    const auto& limit = op.constCast<LogicalLimit>();
    return !limit.hasSkipNum() && limit.hasLimitNum() &&
           ExpressionUtil::canEvaluateAsLiteral(*limit.getLimitNum()) &&
           ExpressionUtil::evaluateAsSkipLimit(*limit.getLimitNum()) <= 1;
}

} // namespace

bool CountExistenceOptimizer::hasExistenceCheck(const LogicalPlan& plan) {
    return containsExistenceCheck(*plan.getLastOperator());
}

bool CountExistenceOptimizer::readsCountsOnlyForExistence(const expression_vector& aggregates,
    const expression_vector& projections) {
    auto counts = getCountsOfSameRows(aggregates);
    return counts.has_value() && projectsOnlyExistence(*counts, projections);
}

void CountExistenceOptimizer::rewrite(LogicalPlan* plan) {
    visitOperator(plan->getLastOperator().get());
}

void CountExistenceOptimizer::visitOperator(LogicalOperator* op) {
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        visitOperator(op->getChild(i).get());
    }
    if (isProjectionOverAggregate(*op)) {
        tryCapAggregateInput(op->constCast<LogicalProjection>(),
            op->getChild(0)->cast<LogicalAggregate>());
    }
}

void CountExistenceOptimizer::tryCapAggregateInput(const LogicalProjection& projection,
    LogicalAggregate& aggregate) {
    auto counts = getExistenceCounts(projection, aggregate);
    if (!counts.has_value()) {
        return;
    }
    // Under COUNT(*) the input is a PROJECTION that keeps no column, and a LIMIT cannot count rows
    // in an empty scope. The projection passes rows one for one, so the LIMIT goes below it.
    LogicalOperator* parent = &aggregate;
    while (parent->getChild(0)->getOperatorType() == LogicalOperatorType::PROJECTION &&
           parent->getChild(0)->getSchema()->getGroupsPosInScope().empty()) {
        parent = parent->getChild(0).get();
    }
    auto input = parent->getChild(0);
    if (input->getSchema()->getGroupsPosInScope().empty() || isLimitOfAtMostOne(*input)) {
        return;
    }
    if (counts->argument != nullptr && countArgumentCanBeNull(*counts->argument, *input)) {
        auto binder = Binder(context);
        auto notNull = binder.getExpressionBinder()->bindNullOperatorExpression(
            ExpressionType::IS_NOT_NULL, expression_vector{counts->argument});
        const auto cardinality = input->getCardinality();
        input = std::make_shared<LogicalFilter>(std::move(notNull), std::move(input), cardinality);
        input->computeFlatSchema();
    }
    parent->setChild(0, wrapWithLimitCap(std::move(input), 1));
    if (parent != &aggregate) {
        parent->computeFlatSchema();
    }
}

} // namespace optimizer
} // namespace lbug
