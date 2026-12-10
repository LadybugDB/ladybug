#include <functional>

#include "binder/expression/node_expression.h"
#include "binder/expression_visitor.h"
#include "binder/query/normalized_query_part.h"
#include "binder/query/return_with_clause/bound_projection_body.h"
#include "planner/planner.h"

using namespace lbug::binder;

namespace lbug {
namespace planner {

void Planner::planProjectionBody(const BoundProjectionBody* projectionBody, LogicalPlan& plan) {
    planProjectionBody(projectionBody, {}, plan);
}

void Planner::planProjectionBody(const BoundProjectionBody* projectionBody,
    const std::vector<binder::LatePropertyFetch>& postLimitLateFetches, LogicalPlan& plan) {
    auto expressionsToProject = projectionBody->getProjectionExpressions();
    // Seed the plan before the empty-projection check, not after.
    //
    // A projection body binds to no expressions at all when everything it projects is constant
    // and nothing downstream reads it (`WITH 1 AS gate ...`). Returning here used to leave the
    // plan empty, and `planQueryPart` then appended this body's WHERE onto that empty plan --
    // building a LogicalFilter whose child is null, which segfaults the process as soon as the
    // planner asks the child for its schema.
    //
    // A projection body over no input is one row, so the dummy scan is the correct input for it
    // whether or not there is anything left to project.
    if (plan.isEmpty()) { // e.g. RETURN 1, COUNT(2)
        appendDummyScan(plan);
    }
    if (expressionsToProject.empty()) {
        return;
    }
    if (!postLimitLateFetches.empty() && projectionBody->hasOrderByExpressions() &&
        projectionBody->hasSkipOrLimit() && !projectionBody->isDistinct() &&
        projectionBody->getAggregateExpressions().empty()) {
        expression_set latePropSet;
        for (auto& fetch : postLimitLateFetches) {
            latePropSet.insert(fetch.properties.begin(), fetch.properties.end());
        }
        expression_vector preOrderByExprs;
        expression_set preOrderBySet;
        auto addPreOrderBy = [&](const std::shared_ptr<Expression>& expr) {
            if (preOrderBySet.insert(expr).second) {
                preOrderByExprs.push_back(expr);
            }
        };
        for (auto& expr : projectionBody->getOrderByExpressions()) {
            addPreOrderBy(expr);
        }
        std::function<void(const std::shared_ptr<Expression>&)> collectDeps =
            [&](const std::shared_ptr<Expression>& e) {
                if (latePropSet.contains(e)) {
                    return;
                }
                if (plan.getSchema()->isExpressionInScope(*e)) {
                    addPreOrderBy(e);
                    return;
                }
                for (auto& child : e->getChildren()) {
                    collectDeps(child);
                }
            };
        for (auto& expr : expressionsToProject) {
            auto propCollector = PropertyExprCollector();
            propCollector.visit(expr);
            bool usesLateProp = false;
            for (auto& p : propCollector.getPropertyExprs()) {
                if (latePropSet.contains(p)) {
                    usesLateProp = true;
                    break;
                }
            }
            if (!usesLateProp) {
                addPreOrderBy(expr);
            } else {
                collectDeps(expr);
            }
        }
        for (auto& fetch : postLimitLateFetches) {
            addPreOrderBy(fetch.node->getInternalID());
        }
        appendProjection(preOrderByExprs, plan);
        appendOrderBy(projectionBody->getOrderByExpressions(), projectionBody->getSortingOrders(),
            plan);
        appendMultiplicityReducer(plan);
        appendLimit(projectionBody->getSkipNumber(), projectionBody->getLimitNumber(), plan);
        for (auto& fetch : postLimitLateFetches) {
            planLatePropertyFetch(fetch, plan);
        }
        appendProjection(expressionsToProject, plan);
        return;
    }
    auto expressionsToAggregate = projectionBody->getAggregateExpressions();
    auto expressionsToGroupBy = projectionBody->getGroupByExpressions();
    if (!expressionsToAggregate.empty()) {
        planAggregate(expressionsToAggregate, expressionsToGroupBy, plan);
    }
    // We might order by an expression that is not in projection list, so after order by we
    // always need to append a projection.
    // If distinct is presented in projection list, we need to first append project to evaluate the
    // list, then take the distinct.
    // Order by should always be the last operator (except for skip/limit) because other operators
    // will break the order.
    if (projectionBody->isDistinct() && projectionBody->hasOrderByExpressions()) {
        appendProjection(expressionsToProject, plan);
        appendDistinct(expressionsToProject, plan);
        planOrderBy(expressionsToProject, projectionBody->getOrderByExpressions(),
            projectionBody->getSortingOrders(), plan);
        appendProjection(expressionsToProject, plan);
    } else if (projectionBody->isDistinct()) {
        appendProjection(expressionsToProject, plan);
        appendDistinct(expressionsToProject, plan);
    } else if (projectionBody->hasOrderByExpressions()) {
        planOrderBy(expressionsToProject, projectionBody->getOrderByExpressions(),
            projectionBody->getSortingOrders(), plan);
        appendProjection(expressionsToProject, plan);
    } else {
        appendProjection(expressionsToProject, plan);
    }
    if (projectionBody->hasSkipOrLimit()) {
        appendMultiplicityReducer(plan);
        appendLimit(projectionBody->getSkipNumber(), projectionBody->getLimitNumber(), plan);
    }
}

void Planner::planAggregate(const expression_vector& expressionsToAggregate,
    const expression_vector& expressionsToGroupBy, LogicalPlan& plan) {
    DASSERT(!expressionsToAggregate.empty());
    expression_vector expressionsToProject;
    for (auto& expressionToAggregate : expressionsToAggregate) {
        if (ExpressionChildrenCollector::collectChildren(*expressionToAggregate)
                .empty()) { // skip COUNT(*)
            continue;
        }
        expressionsToProject.push_back(expressionToAggregate->getChild(0));
    }
    for (auto& expressionToGroupBy : expressionsToGroupBy) {
        expressionsToProject.push_back(expressionToGroupBy);
    }
    appendProjection(expressionsToProject, plan);
    appendAggregate(expressionsToGroupBy, expressionsToAggregate, plan);
}

void Planner::planOrderBy(const binder::expression_vector& expressionsToProject,
    const binder::expression_vector& expressionsToOrderBy, const std::vector<bool>& isAscOrders,
    LogicalPlan& plan) {
    auto expressionsToProjectBeforeOrderBy = expressionsToProject;
    auto expressionsToProjectSet =
        expression_set{expressionsToProject.begin(), expressionsToProject.end()};
    for (auto& expression : expressionsToOrderBy) {
        if (!expressionsToProjectSet.contains(expression)) {
            expressionsToProjectBeforeOrderBy.push_back(expression);
        }
    }
    appendProjection(expressionsToProjectBeforeOrderBy, plan);
    appendOrderBy(expressionsToOrderBy, isAscOrders, plan);
}

} // namespace planner
} // namespace lbug
