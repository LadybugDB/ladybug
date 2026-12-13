#pragma once

#include <string>
#include <unordered_set>
#include <vector>

#include "binder/query/query_graph.h"
#include "common/enums/extend_direction.h"
#include "planner/operator/logical_operator.h"

namespace lbug {
namespace planner {

// Helpers shared by the subquery planner (plan_subquery.cpp) and the special-case planners split
// out of it (plan_pk_lookup.cpp, plan_collect_membership.cpp, plan_seeded_chain.cpp,
// plan_distinct_pre_aggregate.cpp, plan_bound_expand.cpp).

binder::expression_vector getDependentExprs(std::shared_ptr<binder::Expression> expr,
    const Schema& schema);
// The side of the equality compared with the node's primary key, or nullptr if neither side is
// that key.
std::shared_ptr<binder::Expression> getPrimaryKeyEqualityOperand(const binder::Expression& equality,
    const binder::NodeExpression& node, common::table_id_t tableID);

bool isListContainsFunc(const std::shared_ptr<binder::Expression>& pred);
bool containsRef(const std::shared_ptr<binder::Expression>& expr, const std::string& uniqueName);
bool containsSubqueryOrLambda(const std::shared_ptr<binder::Expression>& expr);

bool subtreeHasNullSupply(LogicalOperator* op);
bool findPath(LogicalOperator* op, LogicalOperator* target, std::vector<LogicalOperator*>& path);
bool pathHasFanOut(const std::vector<LogicalOperator*>& path);

std::shared_ptr<binder::Expression> findInScope(Schema& schema, const std::string& uniqueName);
std::unordered_set<std::string> collectOuterScopeNames(Schema& schema);
std::unordered_set<std::string> collectGraphVarNames(
    const binder::QueryGraphCollection& collection);

bool hasRecursiveRel(const binder::QueryGraphCollection& queryGraphCollection);
common::ExtendDirection chainExtendDirection(const binder::RelExpression& rel,
    const binder::NodeExpression& boundNode);

} // namespace planner
} // namespace lbug
