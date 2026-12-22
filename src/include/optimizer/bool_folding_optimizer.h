#pragma once

#include "planner/operator/logical_plan.h"

namespace lbug {
namespace optimizer {

/**
 * Boolean constant folding pass with bottom-up tree propagation.
 *
 * Folded subtrees bubble up so parent operators can apply further
 * simplifications.  For example an OR whose left leg folds to false
 * collapses to the right leg alone.
 *
 * Rules (applied recursively bottom-up):
 *
 *   NOT(NOT(x))                      -> x
 *   NOT(true) / NOT(false)           -> false / true
 *   AND(false, ...)                  -> false
 *   AND(IS_NULL(x), IS_NOT_NULL(x))  -> false
 *   AND(true, x)                     -> x                    (identity)
 *   AND() / all-true conjuncts       -> true
 *   OR(true, ...)                    -> true
 *   OR(IS_NULL(x), IS_NOT_NULL(x))   -> true
 *   OR(false, x)                     -> x                    (identity)
 *
 * A filter keeps a row only when its predicate is true, so directly under the filter and through
 * AND/OR a NULL result drops the row like false does. Only there:
 *
 *   AND(NULL, ...) / AND(p, NOT(p))  -> false
 *   OR(NULL, x)                      -> x
 *
 * Under NOT, NULL stays NULL. OR(p, NOT(p)) is never folded: it is NULL where p is NULL.
 *
 * When the predicate folds to false/null, or contradicts a predicate guaranteed
 * to hold by an upstream operator (including equivalent EXISTS / NOT EXISTS
 * subqueries across separate filters or WITH clauses), the FILTER operator is
 * replaced with an EmptyResult node (avoiding unnecessary scans/traversals) and
 * EmptyResult is propagated upward through row-dependent pure operators.  When
 * it folds to a non-literal simplification the FILTER predicate is replaced.
 */
class BoolFoldingOptimizer {
public:
    void rewrite(planner::LogicalPlan* plan);
};

// True if `op` or a descendant writes data or evaluates a volatile expression
// (ExpressionVisitor::isVolatile: nextval, setseed, random(), ...), so running it on fewer rows is
// observable.
bool subtreeHasVolatileEffects(const planner::LogicalOperator& op);

} // namespace optimizer
} // namespace lbug
