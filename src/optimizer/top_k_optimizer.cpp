#include "optimizer/top_k_optimizer.h"

#include "binder/expression/expression_util.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/logical_order_by.h"

using namespace lbug::planner;
using namespace lbug::common;

namespace lbug {
namespace optimizer {

void TopKOptimizer::rewrite(planner::LogicalPlan* plan) {
    plan->setLastOperator(visitOperator(plan->getLastOperator()));
}

std::shared_ptr<LogicalOperator> TopKOptimizer::visitOperator(
    const std::shared_ptr<LogicalOperator>& op) {
    // bottom-up traversal
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        op->setChild(i, visitOperator(op->getChild(i)));
    }
    auto result = visitOperatorReplaceSwitch(op);
    result->computeFlatSchema();
    return result;
}

// TODO(Xiyang): we should probably remove the projection between ORDER BY and MULTIPLICITY REDUCER
// We search for pattern
// ORDER BY -> PROJECTION -> MULTIPLICITY REDUCER -> LIMIT
// ORDER BY -> MULTIPLICITY REDUCER -> LIMIT
// and rewrite as TOP_K
std::shared_ptr<LogicalOperator> TopKOptimizer::visitLimitReplace(
    std::shared_ptr<LogicalOperator> op) {
    auto limit = op->ptrCast<LogicalLimit>();
    if (!limit->hasLimitNum()) {
        return op; // only skip no limit. No need to rewrite
    }
    auto multiplicityReducer = limit->getChild(0);
    DASSERT(multiplicityReducer->getOperatorType() == LogicalOperatorType::MULTIPLICITY_REDUCER);
    auto projectionOrOrderBy = multiplicityReducer->getChild(0);
    std::shared_ptr<LogicalOrderBy> orderBy;
    if (projectionOrOrderBy->getOperatorType() == LogicalOperatorType::PROJECTION) {
        if (projectionOrOrderBy->getChild(0)->getOperatorType() != LogicalOperatorType::ORDER_BY) {
            return op;
        }
        orderBy = std::static_pointer_cast<LogicalOrderBy>(projectionOrOrderBy->getChild(0));
    } else if (projectionOrOrderBy->getOperatorType() == LogicalOperatorType::ORDER_BY) {
        orderBy = std::static_pointer_cast<LogicalOrderBy>(projectionOrOrderBy);
    } else {
        return op;
    }
    DASSERT(orderBy != nullptr);
    if (orderBy->hasLimitNum() || orderBy->hasSkipNum()) {
        // Already folded an inner SKIP/LIMIT into this ORDER_BY. Only a pure outer LIMIT (no SKIP)
        // can safely tighten an existing literal limit without changing the skipped offset.
        if (limit->hasSkipNum()) {
            return op;
        }
        if (orderBy->hasLimitNum()) {
            if (!binder::ExpressionUtil::canEvaluateAsLiteral(*orderBy->getLimitNum()) ||
                !binder::ExpressionUtil::canEvaluateAsLiteral(*limit->getLimitNum())) {
                return op;
            }
            const auto oldLimit =
                binder::ExpressionUtil::evaluateAsSkipLimit(*orderBy->getLimitNum());
            const auto newLimit =
                binder::ExpressionUtil::evaluateAsSkipLimit(*limit->getLimitNum());
            if (newLimit < oldLimit) {
                orderBy->setLimitNum(limit->getLimitNum());
            }
            return projectionOrOrderBy;
        }
        orderBy->setLimitNum(limit->getLimitNum());
        return projectionOrOrderBy;
    }
    if (limit->hasLimitNum()) {
        orderBy->setLimitNum(limit->getLimitNum());
    }
    if (limit->hasSkipNum()) {
        orderBy->setSkipNum(limit->getSkipNum());
    }
    return projectionOrOrderBy;
}

} // namespace optimizer
} // namespace lbug
