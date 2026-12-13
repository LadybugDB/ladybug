#include "planner/plan_subquery_helpers.h"

#include "binder/expression/property_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "function/list/vector_list_functions.h"
#include "planner/operator/factorization/flatten_resolver.h"
#include "planner/operator/operator_properties.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

expression_vector getDependentExprs(std::shared_ptr<Expression> expr, const Schema& schema) {
    auto analyzer = GroupDependencyAnalyzer(true /* collectDependentExpr */, schema);
    analyzer.visit(expr);
    return analyzer.getDependentExprs();
}

static bool isNodePrimaryKey(const Expression& expression, const NodeExpression& node,
    table_id_t tableID) {
    if (expression.expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    auto& property = expression.constCast<PropertyExpression>();
    return property.getVariableName() == node.getInternalID()->getVariableName() &&
           property.isPrimaryKey(tableID);
}

std::shared_ptr<Expression> getPrimaryKeyEqualityOperand(const Expression& equality,
    const NodeExpression& node, table_id_t tableID) {
    auto lhs = equality.getChild(0);
    auto rhs = equality.getChild(1);
    if (isNodePrimaryKey(*rhs, node, tableID)) {
        std::swap(lhs, rhs);
    }
    return isNodePrimaryKey(*lhs, node, tableID) ? rhs : nullptr;
}

bool isListContainsFunc(const std::shared_ptr<Expression>& pred) {
    if (pred->expressionType != ExpressionType::FUNCTION) {
        return false;
    }
    auto& funcExpr = pred->constCast<ScalarFunctionExpression>();
    auto name = funcExpr.getFunction().name;
    return name == function::ListContainsFunction::name || name == function::ListHasFunction::name;
}

bool containsRef(const std::shared_ptr<Expression>& expr, const std::string& uniqueName) {
    if (expr->getUniqueName() == uniqueName) {
        return true;
    }
    for (auto& child : expr->getChildren()) {
        if (containsRef(child, uniqueName)) {
            return true;
        }
    }
    return false;
}

bool containsSubqueryOrLambda(const std::shared_ptr<Expression>& expr) {
    if (expr->expressionType == ExpressionType::SUBQUERY ||
        expr->expressionType == ExpressionType::LAMBDA) {
        return true;
    }
    for (auto& child : expr->getChildren()) {
        if (containsSubqueryOrLambda(child)) {
            return true;
        }
    }
    return false;
}

bool subtreeHasNullSupply(planner::LogicalOperator* op) {
    return op != nullptr && subtreeCanSupplyNulls(*op);
}

// Collects the operators between root and target, excluding target, starting with the one
// above target. Returns false when target is not under root.
bool findPath(planner::LogicalOperator* op, planner::LogicalOperator* target,
    std::vector<planner::LogicalOperator*>& path) {
    if (op == target) {
        return true;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        if (findPath(op->getChild(i).get(), target, path)) {
            path.push_back(op);
            return true;
        }
    }
    return false;
}

// True when some op on the path may not preserve row count: a fan-out, a non-unary operator
// or a primary-key lookup. When false, the (group key, element) rows formed at the top
// correspond 1:1 to collect groups modulo reduction. The collect-membership rewrites do not
// rewrite across joins (MARK/COUNT/INNER) or primary-key lookups.
bool pathHasFanOut(const std::vector<planner::LogicalOperator*>& path) {
    for (auto* op : path) {
        const auto type = op->getOperatorType();
        if (type == LogicalOperatorType::INTERSECT) {
            continue;
        }
        if (op->getNumChildren() != 1 || type == LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP ||
            type == LogicalOperatorType::INDEX_LOOK_UP) {
            return true;
        }
        const auto sem = analyzeOperator(*op);
        if (sem.neverDuplicatesChild0Rows() || type == LogicalOperatorType::ORDER_BY ||
            type == LogicalOperatorType::MULTIPLICITY_REDUCER) {
            continue;
        }
        return true;
    }
    return false;
}

std::shared_ptr<Expression> findInScope(planner::Schema& schema, const std::string& uniqueName) {
    for (auto& expr : schema.getExpressionsInScope()) {
        if (expr->getUniqueName() == uniqueName) {
            return expr;
        }
    }
    return nullptr;
}

std::unordered_set<std::string> collectOuterScopeNames(planner::Schema& schema) {
    std::unordered_set<std::string> names;
    for (auto& expr : schema.getExpressionsInScope()) {
        names.insert(expr->getUniqueName());
    }
    return names;
}

std::unordered_set<std::string> collectGraphVarNames(const QueryGraphCollection& collection) {
    std::unordered_set<std::string> names;
    for (auto& node : collection.getQueryNodes()) {
        names.insert(node->getUniqueName());
    }
    for (auto& rel : collection.getQueryRels()) {
        names.insert(rel->getUniqueName());
    }
    return names;
}

bool hasRecursiveRel(const QueryGraphCollection& queryGraphCollection) {
    for (auto& rel : queryGraphCollection.getQueryRels()) {
        if (QueryRelTypeUtils::isRecursive(rel->getRelType())) {
            return true;
        }
    }
    return false;
}

common::ExtendDirection chainExtendDirection(const RelExpression& rel,
    const NodeExpression& boundNode) {
    if (rel.getDirectionType() == binder::RelDirectionType::BOTH) {
        return common::ExtendDirection::BOTH;
    }
    return *rel.getSrcNode() == boundNode ? common::ExtendDirection::FWD :
                                            common::ExtendDirection::BWD;
}

} // namespace planner
} // namespace lbug
