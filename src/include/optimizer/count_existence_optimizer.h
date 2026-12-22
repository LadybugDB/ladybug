#pragma once

#include "binder/expression/expression.h"
#include "planner/operator/logical_plan.h"

namespace lbug {
namespace main {
class ClientContext;
}

namespace planner {
class LogicalAggregate;
class LogicalProjection;
} // namespace planner

namespace optimizer {

/**
 * Stops counting once the answer is known when a count only decides whether any row exists.
 *
 * Pattern detected:
 *   PROJECTION (uses the count only in `count OP literal` comparisons that give the same
 *               result for every count >= 1, e.g. COUNT(DISTINCT x) > 0 or COUNT(*) = 0;
 *               an uncorrelated EXISTS is planned this way)
 *     AGGREGATE (no GROUP BY keys; only COUNT(*)s, or only COUNT(x) and COUNT(DISTINCT x) of one x)
 *
 * The aggregate's input becomes LIMIT 1 over its old input, so the pipeline feeding the aggregate
 * ends at the first row. COUNT(x) skips NULLs, so a FILTER x IS NOT NULL goes under the LIMIT
 * unless x is an internal ID and no operator below can supply NULLs (subtreeCanSupplyNulls).
 * Inputs that write data or evaluate a volatile function (nextval, setseed, random()) are left
 * alone: they must see every row.
 */
class CountExistenceOptimizer {
public:
    explicit CountExistenceOptimizer(main::ClientContext* context) : context{context} {}

    // Whether the plan has a count compared only for existence, which the rewrite may cap.
    static bool hasExistenceCheck(const planner::LogicalPlan& plan);

    void rewrite(planner::LogicalPlan* plan);

    // Whether `projections` read the `aggregates`, computed without grouping keys, only as this
    // pass requires, so their input can stop at its first row.
    static bool readsCountsOnlyForExistence(const binder::expression_vector& aggregates,
        const binder::expression_vector& projections);

private:
    void visitOperator(planner::LogicalOperator* op);

    void tryCapAggregateInput(const planner::LogicalProjection& projection,
        planner::LogicalAggregate& aggregate);

    main::ClientContext* context;
};

} // namespace optimizer
} // namespace lbug
