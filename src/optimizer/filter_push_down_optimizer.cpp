#include "optimizer/filter_push_down_optimizer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <optional>
#include <unordered_set>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/lambda_expression.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/parameter_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/expression_visitor.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/exception/internal.h"
#include "common/string_utils.h"
#include "common/vector/value_vector.h"
#include "expression_evaluator/expression_evaluator_utils.h"
#include "function/arithmetic/vector_arithmetic_functions.h"
#include "function/list/vector_list_functions.h"
#include "function/sequence/sequence_functions.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "optimizer/index_key_util.h"
#include "planner/join_order/cardinality_estimator.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/logical_accumulate.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_cross_product.h"
#include "planner/operator/logical_distinct.h"
#include "planner/operator/logical_empty_result.h"
#include "planner/operator/logical_filter.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/logical_table_function_call.h"
#include "planner/operator/operator_properties.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/local_storage/local_storage.h"
#include "storage/local_storage/local_table.h"
#include "storage/storage_manager.h"
#include "storage/table/columnar_node_table_base.h"
#include "storage/table/node_table.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::planner;
using namespace lbug::storage;
using namespace lbug::catalog;

namespace lbug {
namespace optimizer {

namespace {

// Like Schema::evaluable, but also treats PARAMETER as evaluable (so predicates like
// `a.age > $x` can push through projections/joins/aggregates) while rejecting LAMBDA/SUBQUERY/
// AGGREGATE_FUNCTION unless already materialized in scope.
bool isPredicateEvaluableInSchema(const Schema& schema, const Expression& expression) {
    if (schema.isExpressionInScope(expression)) {
        return true;
    }
    switch (expression.expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER:
        return true;
    case ExpressionType::AGGREGATE_FUNCTION:
    case ExpressionType::SUBQUERY:
    case ExpressionType::LAMBDA:
        return false;
    default:
        break;
    }
    auto children = ExpressionChildrenCollector::collectChildren(expression);
    if (children.empty()) {
        return false;
    }
    for (auto& child : children) {
        if (!isPredicateEvaluableInSchema(schema, *child)) {
            return false;
        }
    }
    return true;
}

// True for numeric casts that cannot overflow or fail at runtime (e.g. INT64 -> DOUBLE for
// `e1 < 5.5` implicit casts, or narrower -> wider integer promotions).
bool isWideningNumericCast(LogicalTypeID src, LogicalTypeID dst) {
    if (src == dst) {
        return true;
    }
    switch (src) {
    case LogicalTypeID::INT8:
        return dst == LogicalTypeID::INT16 || dst == LogicalTypeID::INT32 ||
               dst == LogicalTypeID::INT64 || dst == LogicalTypeID::INT128 ||
               dst == LogicalTypeID::FLOAT || dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::INT16:
        return dst == LogicalTypeID::INT32 || dst == LogicalTypeID::INT64 ||
               dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::INT32:
        return dst == LogicalTypeID::INT64 || dst == LogicalTypeID::INT128 ||
               dst == LogicalTypeID::FLOAT || dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::INT64:
        return dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::INT128:
        return dst == LogicalTypeID::FLOAT || dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::UINT8:
        return dst == LogicalTypeID::UINT16 || dst == LogicalTypeID::UINT32 ||
               dst == LogicalTypeID::UINT64 || dst == LogicalTypeID::INT16 ||
               dst == LogicalTypeID::INT32 || dst == LogicalTypeID::INT64 ||
               dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::UINT16:
        return dst == LogicalTypeID::UINT32 || dst == LogicalTypeID::UINT64 ||
               dst == LogicalTypeID::INT32 || dst == LogicalTypeID::INT64 ||
               dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::UINT32:
        return dst == LogicalTypeID::UINT64 || dst == LogicalTypeID::INT64 ||
               dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::UINT64:
        return dst == LogicalTypeID::INT128 || dst == LogicalTypeID::FLOAT ||
               dst == LogicalTypeID::DOUBLE;
    case LogicalTypeID::FLOAT:
        return dst == LogicalTypeID::DOUBLE;
    default:
        return false;
    }
}

// True when `expr` depends on or mutates observable session state (nextval, setval, setseed,
// currval). Unlike stateless random() / gen_random_uuid(), reordering other filters ahead of
// these changes observable call counts or returned sequence values (issue #1633).
bool isStateDependentVolatile(const Expression& expr) {
    if (expr.expressionType == ExpressionType::LAMBDA) {
        auto body = expr.constCast<LambdaExpression>().getFunctionExpr();
        if (body != nullptr && isStateDependentVolatile(*body)) {
            return true;
        }
    }
    if (expr.expressionType == ExpressionType::FUNCTION) {
        const auto& func = expr.constCast<ScalarFunctionExpression>().getFunction();
        if (!func.isReadOnly || func.name == function::SetSeedFunction::name ||
            func.name == function::CurrValFunction::name) {
            return true;
        }
    }
    for (auto& child : ExpressionChildrenCollector::collectChildren(expr)) {
        if (isStateDependentVolatile(*child)) {
            return true;
        }
    }
    return false;
}

// True when `op` evaluates a new volatile expression (not already materialized in `childSchema`),
// so pushing filters below `op` would change how many times the volatile expression runs.
bool computesVolatileExpression(const LogicalOperator& op, const Schema& childSchema) {
    auto hasComputedVolatile = [&](const expression_vector& exprs) {
        for (auto& expr : exprs) {
            if (!childSchema.isExpressionInScope(*expr) && ExpressionVisitor::isVolatile(*expr)) {
                return true;
            }
        }
        return false;
    };
    switch (op.getOperatorType()) {
    case LogicalOperatorType::PROJECTION:
        return hasComputedVolatile(op.constCast<LogicalProjection>().getExpressionsToProject());
    case LogicalOperatorType::DISTINCT: {
        const auto& distinct = op.constCast<LogicalDistinct>();
        return hasComputedVolatile(distinct.getKeys()) ||
               hasComputedVolatile(distinct.getPayloads());
    }
    case LogicalOperatorType::AGGREGATE: {
        const auto& agg = op.constCast<LogicalAggregate>();
        return hasComputedVolatile(agg.getAllKeys()) || hasComputedVolatile(agg.getAggregates());
    }
    default:
        return false;
    }
}

// True when evaluating `expr` against `childSchema` cannot throw a runtime error (unlike narrowing
// casts, division, list indexing, or arbitrary scalar functions). Guards pushing predicates across
// WITH/PROJECTION/JOIN/AGGREGATE/EXTEND boundaries where inner filters may guard fallible ops.
bool isNonThrowingInSchema(const Expression& expr, const Schema& childSchema) {
    if (childSchema.isExpressionInScope(expr)) {
        return true;
    }
    switch (expr.expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER:
    case ExpressionType::PROPERTY:
    case ExpressionType::VARIABLE:
    case ExpressionType::PATTERN:
        return true;
    case ExpressionType::AND:
    case ExpressionType::OR:
    case ExpressionType::XOR:
    case ExpressionType::NOT:
    case ExpressionType::IS_NULL:
    case ExpressionType::IS_NOT_NULL:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS: {
        for (auto& child : expr.getChildren()) {
            if (!isNonThrowingInSchema(*child, childSchema)) {
                return false;
            }
        }
        return true;
    }
    case ExpressionType::FUNCTION: {
        const auto& func = expr.constCast<ScalarFunctionExpression>();
        const auto& name = func.getFunction().name;
        const bool safeFunc =
            name == function::ListContainsFunction::name ||
            name == function::ListCreationFunction::name ||
            (func.isCast() && func.getNumChildren() == 1 &&
                isWideningNumericCast(func.getChild(0)->getDataType().getLogicalTypeID(),
                    func.getDataType().getLogicalTypeID()));
        if (!safeFunc) {
            return false;
        }
        for (auto& child : expr.getChildren()) {
            if (!isNonThrowingInSchema(*child, childSchema)) {
                return false;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

bool isComposedFromGroupKeys(const Expression& expression,
    const std::unordered_set<std::string>& groupKeyNames) {
    // Check key identity first: an expression projected by an earlier query part may itself be an
    // aggregate expression yet act as an ordinary grouping key in the current aggregate.
    if (groupKeyNames.contains(expression.getUniqueName())) {
        return true;
    }
    switch (expression.expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER:
        return true;
    case ExpressionType::AGGREGATE_FUNCTION:
    case ExpressionType::SUBQUERY:
    case ExpressionType::LAMBDA:
        return false;
    default:
        break;
    }
    auto children = ExpressionChildrenCollector::collectChildren(expression);
    if (children.empty()) {
        return false;
    }
    for (auto& child : children) {
        if (!isComposedFromGroupKeys(*child, groupKeyNames)) {
            return false;
        }
    }
    return true;
}

// When a join's probe child is an ACCUMULATE (isAccHashJoin), only push predicates that will pass
// *through* the ACCUMULATE (never landing between HASH_JOIN and ACCUMULATE, which would break
// LogicalOperatorUtils::isAccHashJoin).
bool canPushIntoJoinProbeChild(const LogicalOperator& probeChild, const Expression& predicate) {
    if (probeChild.getOperatorType() != LogicalOperatorType::ACCUMULATE) {
        return true;
    }
    if (analyzeOperator(probeChild).filterAction !=
        FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE) {
        return false;
    }
    return probeChild.getNumChildren() == 1 &&
           isPredicateEvaluableInSchema(*probeChild.getChild(0)->getSchema(), predicate) &&
           isNonThrowingInSchema(predicate, *probeChild.getChild(0)->getSchema());
}

} // namespace

void FilterPushDownOptimizer::rewrite(LogicalPlan* plan) {
    plan->setLastOperator(visitOperator(plan->getLastOperator()));
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitOperator(
    const std::shared_ptr<LogicalOperator>& op) {
    const auto sem = analyzeOperator(*op);
    // Exhaustive over FilterPushDownAction (no default: label).
    switch (sem.filterAction) {
    case FilterPushDownAction::ABSORB_FILTER: {
        return visitFilterReplace(op);
    }
    case FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE: {
        return visitUnaryPassThroughReplace(op);
    }
    case FilterPushDownAction::SPLIT_ON_GROUP_KEYS: {
        return visitGroupKeySplitReplace(op);
    }
    case FilterPushDownAction::SPLIT_BY_JOIN_TYPE: {
        if (op->getOperatorType() == LogicalOperatorType::CROSS_PRODUCT) {
            return visitCrossProductReplace(op);
        }
        return visitHashJoinReplace(op);
    }
    case FilterPushDownAction::ABSORB_ZONE_MAP_AND_PASS: {
        return visitExtendReplace(op);
    }
    case FilterPushDownAction::ABSORB_LEAF: {
        if (op->getOperatorType() == LogicalOperatorType::SCAN_NODE_TABLE) {
            return visitScanNodeTableReplace(op);
        }
        return visitTableFunctionCallReplace(op);
    }
    case FilterPushDownAction::PUSH_TO_ALL_CHILDREN:
    case FilterPushDownAction::STOP: {
        return visitChildren(op);
    }
    }
    return visitChildren(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitChildren(
    const std::shared_ptr<LogicalOperator>& op) {
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        // Start new push down for child.
        auto optimizer = FilterPushDownOptimizer(context, cardinalityEstimator);
        op->setChild(i, optimizer.visitOperator(op->getChild(i)));
    }
    op->computeFlatSchema();
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitFilterReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    auto& filter = op->constCast<LogicalFilter>();
    auto predicate = filter.getPredicate();
    // State-dependent volatile predicates (nextval/setval/setseed/currval) are full barriers:
    // neither they nor filters above them can be reordered across the boundary (issue #1633).
    if (isStateDependentVolatile(*predicate)) {
        return visitChildren(op);
    }
    // Stateless random predicates (random()/gen_random_uuid()) stay intact at this position so
    // they are not pushed across row-count-changing operators, while outer non-volatile filters
    // already in `predicateSet` still pass through (e.g. `WHERE random() < 2.0 AND n.v = m.v`
    // converts CROSS_PRODUCT to HASH_JOIN regardless of conjunct order).
    if (ExpressionVisitor::isVolatile(*predicate)) {
        op->setChild(0, visitOperator(filter.getChild(0)));
        op->computeFlatSchema();
        return op;
    }
    for (auto& conjunct : predicate->splitOnAND()) {
        if (conjunct->expressionType == ExpressionType::LITERAL) {
            // Avoid executing child plan if literal is Null or False.
            auto& literalExpr = conjunct->constCast<LiteralExpression>();
            if (literalExpr.isNull() || !literalExpr.getValue().getValue<bool>()) {
                // Keep the filter over writes: an empty result would skip them.
                if (subtreeHasSideEffects(*filter.getChild(0))) {
                    return visitChildren(op);
                }
                return std::make_shared<LogicalEmptyResult>(*op->getSchema());
            }
            // Ignore if literal is True.
        } else {
            predicateSet.addPredicate(conjunct);
        }
    }
    return visitOperator(filter.getChild(0));
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitUnaryPassThroughReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    if (predicateSet.isEmpty() || op->getNumChildren() != 1) {
        return visitChildren(op);
    }
    auto childSchema = op->getChild(0)->getSchema();
    // Do not push filters past a PROJECTION that computes a volatile expression (e.g. nextval),
    // which would change how many times it executes.
    if (computesVolatileExpression(*op, *childSchema)) {
        return visitChildren(op);
    }
    // When a PROJECTION sits directly over AGGREGATE/DISTINCT (the standard WITH ... AGGREGATE
    // plan shape), allow evaluable fallible predicates to reach visitGroupKeySplitReplace so
    // group-key predicates like `e1 = entity_id + 0` can still move directly below the aggregate
    // (visitGroupKeySplitReplace never pushes fallible predicates past inner filters).
    const auto childType = op->getChild(0)->getOperatorType();
    const bool allowFallibleToGroupKeySplit =
        op->getOperatorType() == LogicalOperatorType::PROJECTION &&
        (childType == LogicalOperatorType::AGGREGATE || childType == LogicalOperatorType::DISTINCT);
    PredicateSet childPSet;
    PredicateSet remainingPSet;
    for (auto& p : predicateSet.getAllPredicates()) {
        if (isPredicateEvaluableInSchema(*childSchema, *p) &&
            (allowFallibleToGroupKeySplit || isNonThrowingInSchema(*p, *childSchema))) {
            childPSet.addPredicate(p);
        } else {
            remainingPSet.addPredicate(p);
        }
    }
    auto childOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(childPSet));
    op->setChild(0, childOptimizer.visitOperator(op->getChild(0)));
    op->computeFlatSchema();
    predicateSet = std::move(remainingPSet);
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitGroupKeySplitReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    if (predicateSet.isEmpty() || op->getNumChildren() != 1) {
        return visitChildren(op);
    }
    auto childSchema = op->getChild(0)->getSchema();
    if (computesVolatileExpression(*op, *childSchema)) {
        return visitChildren(op);
    }
    std::unordered_set<std::string> groupKeyNames;
    if (op->getOperatorType() == LogicalOperatorType::AGGREGATE) {
        const auto& agg = op->constCast<LogicalAggregate>();
        for (auto& key : agg.getAllKeys()) {
            groupKeyNames.insert(key->getUniqueName());
        }
    } else if (op->getOperatorType() == LogicalOperatorType::DISTINCT) {
        const auto& distinct = op->constCast<LogicalDistinct>();
        for (auto& key : distinct.getKeys()) {
            groupKeyNames.insert(key->getUniqueName());
        }
    } else {
        return visitChildren(op);
    }
    if (groupKeyNames.empty()) {
        return visitChildren(op);
    }
    PredicateSet childPSet;
    // Key-only predicates that may throw (e.g. arithmetic functions like `e1 = entity_id + 0`)
    // cannot push past inner filters/guards, but placing them directly under the aggregate sees
    // the exact same key values, avoids building filtered-out groups, and still lets an immediate
    // regular CROSS_PRODUCT (optionally under a pure PROJECTION) convert into a computed-key
    // HASH_JOIN.
    PredicateSet directChildPSet;
    PredicateSet remainingPSet;
    for (auto& p : predicateSet.getAllPredicates()) {
        if (isComposedFromGroupKeys(*p, groupKeyNames) &&
            isPredicateEvaluableInSchema(*childSchema, *p)) {
            if (isNonThrowingInSchema(*p, *childSchema)) {
                childPSet.addPredicate(p);
            } else {
                directChildPSet.addPredicate(p);
            }
        } else {
            remainingPSet.addPredicate(p);
        }
    }
    auto childOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(childPSet));
    auto childResult = childOptimizer.visitOperator(op->getChild(0));
    if (!directChildPSet.isEmpty()) {
        // Look through a single pure non-volatile PROJECTION directly below AGGREGATE/DISTINCT
        // (the standard `AGGREGATE -> PROJECTION -> CROSS_PRODUCT` shape) so computed-key join
        // predicates like `e1 = entity_id + 0` still convert CROSS_PRODUCT into HASH_JOIN without
        // crossing any inner FILTER.
        auto* cpTarget = childResult.get();
        LogicalOperator* cpParent = nullptr;
        if (cpTarget->getOperatorType() == LogicalOperatorType::PROJECTION &&
            cpTarget->getNumChildren() == 1 &&
            !computesVolatileExpression(*cpTarget, *cpTarget->getChild(0)->getSchema())) {
            cpParent = cpTarget;
            cpTarget = cpTarget->getChild(0).get();
        }
        bool canRewriteCP =
            cpTarget->getOperatorType() == LogicalOperatorType::CROSS_PRODUCT &&
            !isOptionalAccumulate(cpTarget->constCast<LogicalCrossProduct>().getAccumulateType());
        if (canRewriteCP && cpParent != nullptr) {
            const auto* cpSchema = cpTarget->getSchema();
            for (auto& p : directChildPSet.getAllPredicates()) {
                if (!isPredicateEvaluableInSchema(*cpSchema, *p)) {
                    canRewriteCP = false;
                    break;
                }
            }
        }
        if (canRewriteCP) {
            if (cpParent != nullptr) {
                auto cpShared = cpParent->getChild(0);
                cpParent->setChild(0,
                    rewriteCrossProductJoinConditions(cpShared, std::move(directChildPSet)));
                cpParent->computeFlatSchema();
            } else {
                childResult =
                    rewriteCrossProductJoinConditions(childResult, std::move(directChildPSet));
            }
        } else {
            childResult =
                appendFiltersStatsAware(directChildPSet.getAllPredicates(), std::move(childResult));
        }
    }
    op->setChild(0, std::move(childResult));
    op->computeFlatSchema();
    predicateSet = std::move(remainingPSet);
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitHashJoinReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    if (predicateSet.isEmpty()) {
        return visitChildren(op);
    }
    auto& join = op->cast<LogicalHashJoin>();
    const auto probeSchema = op->getChild(0)->getSchema();
    const auto buildSchema = op->getChild(1)->getSchema();
    PredicateSet probePSet;
    PredicateSet buildPSet;
    PredicateSet remainingPSet;
    for (auto& p : predicateSet.getAllPredicates()) {
        const bool inProbe = isPredicateEvaluableInSchema(*probeSchema, *p);
        const bool inBuild = isPredicateEvaluableInSchema(*buildSchema, *p);
        // Exhaustive over JoinType (no default: label).
        switch (join.getJoinType()) {
        case JoinType::INNER: {
            if (inProbe && !inBuild && isNonThrowingInSchema(*p, *probeSchema) &&
                canPushIntoJoinProbeChild(*op->getChild(0), *p)) {
                probePSet.addPredicate(p);
            } else if (!inProbe && inBuild && isNonThrowingInSchema(*p, *buildSchema)) {
                buildPSet.addPredicate(p);
            } else {
                remainingPSet.addPredicate(p);
            }
            break;
        }
        case JoinType::LEFT:
        case JoinType::MARK:
        case JoinType::COUNT: {
            // Only probe-only predicates are sound to push; filtering the build side would alter
            // NULL-padded rows (LEFT), boolean marks (MARK), or match counts (COUNT).
            if (inProbe && !inBuild && isNonThrowingInSchema(*p, *probeSchema) &&
                canPushIntoJoinProbeChild(*op->getChild(0), *p)) {
                probePSet.addPredicate(p);
            } else {
                remainingPSet.addPredicate(p);
            }
            break;
        }
        }
    }
    auto probeOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(probePSet));
    op->setChild(0, probeOptimizer.visitOperator(op->getChild(0)));
    auto buildOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(buildPSet));
    op->setChild(1, buildOptimizer.visitOperator(op->getChild(1)));
    // Promote cross-side equality predicates (e.g. `message.ID = latestMessageId`) into INNER
    // hash-join keys so the hash probe filters directly instead of materializing a larger join
    // output and filtering afterwards.
    bool addedJoinCondition = false;
    if (join.getJoinType() == JoinType::INNER && !join.getMatchNullKeys() &&
        !remainingPSet.equalityPredicates.empty()) {
        const auto newProbeSchema = op->getChild(0)->getSchema();
        const auto newBuildSchema = op->getChild(1)->getSchema();
        expression_vector unpromotedEqualities;
        for (auto& p : remainingPSet.equalityPredicates) {
            auto left = p->getChild(0);
            auto right = p->getChild(1);
            std::shared_ptr<Expression> probeKey;
            std::shared_ptr<Expression> buildKey;
            if (newProbeSchema->isExpressionInScope(*left) &&
                !newBuildSchema->isExpressionInScope(*left) &&
                newBuildSchema->isExpressionInScope(*right) &&
                !newProbeSchema->isExpressionInScope(*right)) {
                probeKey = left;
                buildKey = right;
            } else if (newProbeSchema->isExpressionInScope(*right) &&
                       !newBuildSchema->isExpressionInScope(*right) &&
                       newBuildSchema->isExpressionInScope(*left) &&
                       !newProbeSchema->isExpressionInScope(*left)) {
                probeKey = right;
                buildKey = left;
            }
            if (probeKey != nullptr && probeKey->dataType == buildKey->dataType &&
                !LogicalTypeUtils::isNested(probeKey->dataType)) {
                bool duplicate = false;
                for (const auto& [existingProbe, existingBuild] : join.getJoinConditions()) {
                    if (*existingProbe == *probeKey && *existingBuild == *buildKey) {
                        duplicate = true;
                        break;
                    }
                }
                if (!duplicate) {
                    join.addJoinCondition({std::move(probeKey), std::move(buildKey)});
                    addedJoinCondition = true;
                }
            } else {
                unpromotedEqualities.push_back(p);
            }
        }
        remainingPSet.equalityPredicates = std::move(unpromotedEqualities);
    }
    op->computeFlatSchema();
    if (addedJoinCondition && cardinalityEstimator != nullptr) {
        op->setCardinality(cardinalityEstimator->estimateHashJoin(join.getJoinConditions(),
            join.getJoinType(), *op->getChild(0), *op->getChild(1)));
    }
    predicateSet = std::move(remainingPSet);
    return finishPushDown(op);
}

// A join key is a column of its own input, or an expression that only its own input can evaluate
// and that is not volatile: a computed key runs once per row of its input, while a filter over two
// flat inputs runs once per pair. A computed key must not be nested: the hash table compares NODE
// and REL values by internal ID, while `=` compares all their fields.
static bool isJoinKeyOf(const std::shared_ptr<Expression>& key, const Schema& own,
    const Schema& other) {
    if (own.isExpressionInScope(*key)) {
        return true;
    }
    return !LogicalTypeUtils::isNested(key->dataType) && own.evaluable(*key) &&
           !other.evaluable(*key) && !ExpressionVisitor::isVolatile(*key);
}

// Computes the keys that are not columns of the child yet, keeping the child's columns.
static std::shared_ptr<LogicalOperator> projectMissingKeys(
    const std::shared_ptr<LogicalOperator>& child, const expression_vector& keys) {
    auto schema = child->getSchema();
    auto expressions = schema->getExpressionsInScope();
    auto numColumns = expressions.size();
    std::unordered_set<std::string> projectedKeys;
    for (auto& key : keys) {
        if (!schema->isExpressionInScope(*key) &&
            projectedKeys.insert(key->getUniqueName()).second) {
            expressions.push_back(key);
        }
    }
    if (expressions.size() == numColumns) {
        return child;
    }
    auto projection = std::make_shared<LogicalProjection>(std::move(expressions), child);
    projection->computeFlatSchema();
    projection->setCardinality(child->getCardinality());
    return projection;
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitCrossProductReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    const auto& cp = op->constCast<LogicalCrossProduct>();
    const bool isOptional = isOptionalAccumulate(cp.getAccumulateType());
    auto remainingPSet = PredicateSet();
    auto probePSet = PredicateSet();
    auto buildPSet = PredicateSet();
    const auto probeInSchema = op->getChild(0)->getSchema();
    const auto buildInSchema = op->getChild(1)->getSchema();
    for (auto& p : predicateSet.getAllPredicates()) {
        auto inProbe = isPredicateEvaluableInSchema(*probeInSchema, *p);
        auto inBuild = isPredicateEvaluableInSchema(*buildInSchema, *p);
        if (inProbe && !inBuild && canPushIntoJoinProbeChild(*op->getChild(0), *p)) {
            probePSet.addPredicate(p);
        } else if (!isOptional && !inProbe && inBuild) {
            buildPSet.addPredicate(p);
        } else {
            remainingPSet.addPredicate(p);
        }
    }
    DASSERT(op->getNumChildren() == 2);
    // Push probe side
    auto probeOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(probePSet));
    op->setChild(0, probeOptimizer.visitOperator(op->getChild(0)));
    // Push build side
    auto buildOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(buildPSet));
    op->setChild(1, buildOptimizer.visitOperator(op->getChild(1)));
    op->computeFlatSchema();

    // Do not convert an OPTIONAL cross product into an INNER hash join: unmatched rows must keep
    // their NULL-padded / mark semantics.
    if (isOptional) {
        predicateSet = std::move(remainingPSet);
        return finishPushDown(op);
    }

    return rewriteCrossProductJoinConditions(op, std::move(remainingPSet));
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::rewriteCrossProductJoinConditions(
    const std::shared_ptr<LogicalOperator>& op, PredicateSet remainingPSet) {
    auto probeSchema = op->getChild(0)->getSchema();
    auto buildSchema = op->getChild(1)->getSchema();
    expression_vector predicates;
    std::vector<join_condition_t> joinConditions;
    std::vector<join_condition_t> computedJoinConditions;
    expression_vector computedJoinPredicates;
    for (auto& predicate : remainingPSet.equalityPredicates) {
        auto left = predicate->getChild(0);
        auto right = predicate->getChild(1);
        if (probeSchema->isExpressionInScope(*left) && buildSchema->isExpressionInScope(*right)) {
            joinConditions.emplace_back(left, right);
        } else if (probeSchema->isExpressionInScope(*right) &&
                   buildSchema->isExpressionInScope(*left)) {
            joinConditions.emplace_back(right, left);
        } else if (isJoinKeyOf(left, *probeSchema, *buildSchema) &&
                   isJoinKeyOf(right, *buildSchema, *probeSchema)) {
            computedJoinConditions.emplace_back(left, right);
            computedJoinPredicates.push_back(predicate);
        } else if (isJoinKeyOf(right, *probeSchema, *buildSchema) &&
                   isJoinKeyOf(left, *buildSchema, *probeSchema)) {
            computedJoinConditions.emplace_back(right, left);
            computedJoinPredicates.push_back(predicate);
        } else {
            // Collect predicates that cannot be rewritten as join conditions.
            predicates.push_back(predicate);
        }
    }
    // Computed keys only replace a cross product. Added to a join that has column keys, they can
    // force a factorized build side to be flattened.
    auto computedKeys = joinConditions.empty();
    if (computedKeys) {
        joinConditions = std::move(computedJoinConditions);
    } else {
        predicates.insert(predicates.end(), computedJoinPredicates.begin(),
            computedJoinPredicates.end());
    }
    if (joinConditions.empty()) { // Nothing to push down. Terminate.
        auto allPredicates = remainingPSet.getAllPredicates();
        if (allPredicates.empty()) {
            return op;
        }
        return appendFiltersStatsAware(std::move(allPredicates), op);
    }
    auto probeChild = op->getChild(0);
    auto buildChild = op->getChild(1);
    expression_vector columns;
    if (computedKeys) {
        columns = probeSchema->getExpressionsInScope();
        auto buildColumns = buildSchema->getExpressionsInScope();
        columns.insert(columns.end(), buildColumns.begin(), buildColumns.end());
        expression_vector probeKeys, buildKeys;
        for (auto& [probeKey, buildKey] : joinConditions) {
            probeKeys.push_back(probeKey);
            buildKeys.push_back(buildKey);
        }
        // Keys are evaluated for every row of their input, so a key that fails to evaluate, e.g. a
        // failed cast, fails the query even when the other input is empty.
        probeChild = projectMissingKeys(probeChild, probeKeys);
        buildChild = projectMissingKeys(buildChild, buildKeys);
    }
    auto hashJoin = std::make_shared<LogicalHashJoin>(joinConditions, JoinType::INNER,
        nullptr /* mark */, std::move(probeChild), std::move(buildChild), 0 /* cardinality */);
    // For non-id based joins, we disable side way information passing.
    hashJoin->getSIPInfoUnsafe().position = SemiMaskPosition::PROHIBIT;
    hashJoin->computeFlatSchema();
    if (cardinalityEstimator != nullptr) {
        hashJoin->setCardinality(cardinalityEstimator->estimateHashJoin(joinConditions,
            *hashJoin->getChild(0), *hashJoin->getChild(1)));
    }
    // Apply remaining predicates.
    predicates.insert(predicates.end(), remainingPSet.nonEqualityPredicates.begin(),
        remainingPSet.nonEqualityPredicates.end());
    std::shared_ptr<LogicalOperator> root = hashJoin;
    if (!predicates.empty()) {
        root = appendFiltersStatsAware(std::move(predicates), hashJoin);
    }
    if (!computedKeys) {
        return root;
    }
    // A computed key must not become a column above the join: an operator there that evaluates
    // the same expression, e.g. after an optional join that nulls the key, would read it instead.
    auto projection = std::make_shared<LogicalProjection>(std::move(columns), root);
    projection->computeFlatSchema();
    projection->setCardinality(root->getCardinality());
    return projection;
}

static ColumnPredicateSet getPredicateSet(const Expression& column,
    const binder::expression_vector& predicates) {
    auto predicateSet = ColumnPredicateSet();
    for (auto& predicate : predicates) {
        auto columnPredicate = ColumnPredicateUtil::tryConvert(column, *predicate);
        if (columnPredicate == nullptr) {
            continue;
        }
        predicateSet.addPredicate(std::move(columnPredicate));
    }
    return predicateSet;
}

static std::vector<ColumnPredicateSet> getColumnPredicateSets(const expression_vector& columns,
    const expression_vector& predicates) {
    std::vector<ColumnPredicateSet> predicateSets;
    for (auto& column : columns) {
        predicateSets.push_back(getPredicateSet(*column, predicates));
    }
    return predicateSets;
}

static bool isConstantExpression(const std::shared_ptr<Expression> expression) {
    switch (expression->expressionType) {
    case ExpressionType::LITERAL:
    case ExpressionType::PARAMETER: {
        return true;
    }
    // TODO(Xiyang): fold parameter expression in binder.
    case ExpressionType::FUNCTION: {
        auto& func = expression->constCast<ScalarFunctionExpression>();
        if (func.isCast()) {
            return isConstantExpression(func.getChild(0));
        } else {
            return false;
        }
    }
    default:
        return false;
    }
}

static bool isNodeProperty(const Expression& expression, const Expression& nodeID) {
    if (expression.expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    auto& property = expression.constCast<PropertyExpression>();
    return property.getVariableName() == nodeID.constCast<PropertyExpression>().getVariableName();
}

// Columnar tables (icebug-disk, Arrow, extension formats) keep their rows outside the node groups
// an index is built from, so an index on one misses those rows. CREATE INDEX refuses these tables,
// but a database created before that check can still contain such an index.
static bool isColumnarNodeTable(const NodeTable* table) {
    return dynamic_cast<const storage::ColumnarNodeTableBase*>(table) != nullptr;
}

static bool isExtensionAttachedDB(main::ClientContext* context, const std::string& dbName) {
    if (dbName.empty()) {
        return false;
    }
    auto* dbManager = main::DatabaseManager::Get(*context);
    if (!dbManager->hasAttachedDatabase(dbName)) {
        return false;
    }
    auto* attachedDB = dbManager->getAttachedDatabase(dbName);
    return attachedDB != nullptr && attachedDB->getDBType() != ATTACHED_LBUG_DB_TYPE &&
           attachedDB->ownsCatalog();
}

// Returns the name of a secondary ART index on the property, or an empty string if none exists.
static std::string getSecondaryARTIndexName(const PropertyExpression& property, table_id_t tableID,
    main::ClientContext* context, const std::string& dbName) {
    if (property.isPrimaryKey(tableID) || !property.hasProperty(tableID) ||
        isExtensionAttachedDB(context, dbName)) {
        return {};
    }
    auto [cat, sm] = main::DatabaseManager::resolveTableStorage(*context, tableID, dbName);
    auto transaction = transaction::Transaction::Get(*context);
    auto tableEntry = cat->getTableCatalogEntry(transaction, tableID);
    // Bind-time property presence (hasProperty) can disagree with the catalog entry
    // resolved here (e.g. ANY-graph tables share IDs with main-catalog tables and
    // resolveTableStorage with an empty dbName prefers the main catalog). Never throw
    // from the optimizer on that mismatch; skip the rewrite and keep scan + filter.
    if (!tableEntry->containsProperty(property.getPropertyName())) {
        return {};
    }
    const auto propertyID = tableEntry->getPropertyID(property.getPropertyName());
    auto* table = sm->getTable(tableID)->ptrCast<NodeTable>();
    if (isColumnarNodeTable(table)) {
        return {};
    }
    for (auto* indexEntry : cat->getIndexEntries(transaction, tableID)) {
        if (!indexEntry->containsPropertyID(propertyID) ||
            !StringUtils::caseInsensitiveEquals(indexEntry->getIndexType(),
                ArtPrimaryKeyIndex::getIndexType().typeName)) {
            continue;
        }
        auto index = table->getIndex(transaction, indexEntry->getIndexName());
        if (!index.has_value() || index.value()->isPrimary()) {
            continue;
        }
        return indexEntry->getIndexName();
    }
    return {};
}

static const TableStats* getStorageStats(const CardinalityEstimator* cardinalityEstimator,
    table_id_t tableID) {
    if (cardinalityEstimator == nullptr) {
        return nullptr;
    }
    auto* stats = cardinalityEstimator->getTableStats(tableID);
    return stats != nullptr && stats->storageStats.has_value() ? &*stats->storageStats : nullptr;
}

double FilterPushDownOptimizer::estimateScanCost(double numRows, double rowCost) const {
    const auto numThreads = std::max<uint64_t>(1, context->getClientConfig()->numThreads);
    return PlannerKnobs::SCAN_STARTUP_COST + numRows * rowCost / static_cast<double>(numThreads);
}

static double getARTLookupCost(double numRows) {
    return PlannerKnobs::ART_INDEX_LEVEL_COST * std::log2(std::max(2.0, numRows));
}

double FilterPushDownOptimizer::estimateInListScanCost(double numRows, double numKeys) const {
    // The scan sorts the list and binary-searches it for each row.
    return estimateScanCost(numRows,
               PlannerKnobs::IN_LIST_SCAN_ROW_COST +
                   PlannerKnobs::IN_LIST_SCAN_PROBE_COST * std::log2(numKeys + 1)) +
           numKeys * PlannerKnobs::IN_LIST_SCAN_KEY_COST;
}

bool FilterPushDownOptimizer::isPrimaryKeyLookupCheaper(table_id_t tableID, bool isHashIndex,
    uint64_t numKeys, bool chargeReplan) const {
    auto* stats = getStorageStats(cardinalityEstimator, tableID);
    if (stats == nullptr) {
        return true;
    }
    const auto numRows = static_cast<double>(stats->getTableCard());
    const auto keys = static_cast<double>(numKeys);
    const auto keyCost =
        isHashIndex ? PlannerKnobs::HASH_INDEX_KEY_LOOKUP_COST : getARTLookupCost(numRows);
    const auto indexCost = keys * (keyCost + PlannerKnobs::INDEX_ROW_FETCH_COST) +
                           (chargeReplan ? PlannerKnobs::REPLAN_COST : 0);
    return indexCost < estimateInListScanCost(numRows, keys);
}

bool FilterPushDownOptimizer::alwaysReplansKeyList(table_id_t tableID) const {
    auto* stats = getStorageStats(cardinalityEstimator, tableID);
    if (stats == nullptr) {
        return false;
    }
    const auto numRows = static_cast<double>(stats->getTableCard());
    return PlannerKnobs::REPLAN_COST <=
           PlannerKnobs::MAX_REPLAN_SHARE_OF_SCAN * estimateInListScanCost(numRows, 1);
}

static bool isCast(const Expression& expression) {
    return expression.expressionType == ExpressionType::FUNCTION &&
           expression.constCast<ScalarFunctionExpression>().isCast();
}

// A parameter, or a cast of one.
static bool isParameter(const Expression& expression) {
    if (isCast(expression)) {
        return isParameter(*expression.getChild(0));
    }
    return expression.expressionType == ExpressionType::PARAMETER;
}

// The index-or-scan choice for a key list depends on its size, so a plan chosen for a parameter
// list's size can't be reused for other values of the parameter.
static void markParameterBakedIntoPlan(const Expression& keys) {
    if (keys.expressionType == ExpressionType::PARAMETER) {
        keys.constCast<ParameterExpression>().markBakedIntoPlan();
    } else if (isCast(keys)) {
        markParameterBakedIntoPlan(*keys.getChild(0));
    }
}

// The number of index entries under a literal key, or nullopt for any other key.
static std::optional<uint64_t> countLiteralKeyEntries(ArtPrimaryKeyIndex& index,
    const Expression& key, const LogicalType& keyType, MemoryManager* memoryManager) {
    if (key.expressionType != ExpressionType::LITERAL) {
        return std::nullopt;
    }
    const auto& value = key.constCast<LiteralExpression>().getValueRef();
    if (value.getDataType() != keyType) {
        return std::nullopt;
    }
    if (value.isNull()) {
        return 0;
    }
    ValueVector keyVector(keyType.copy(), memoryManager);
    keyVector.state = DataChunkState::getSingleValueDataChunkState();
    keyVector.copyFromValue(0, value);
    return index.countKey(&keyVector, 0);
}

bool FilterPushDownOptimizer::isSecondaryARTLookupCheaper(table_id_t tableID,
    const std::string& dbName, const PropertyExpression& property, const std::string& indexName,
    const Expression& key) const {
    auto* stats = getStorageStats(cardinalityEstimator, tableID);
    if (stats == nullptr) {
        return true;
    }
    const auto numRows = static_cast<double>(stats->getTableCard());
    auto* sm = main::DatabaseManager::resolveTableStorage(*context, tableID, dbName).second;
    auto* table = sm->getTable(tableID)->ptrCast<NodeTable>();
    auto holder = table->getIndexHolderShared(transaction::Transaction::Get(*context), indexName);
    if (!holder || !holder->isLoaded()) {
        return true;
    }
    auto& artIndex = holder->getIndex()->cast<ArtPrimaryKeyIndex>();
    // A literal key is counted in the index: a per-key average misjudges hot keys and columns
    // whose distinct-value estimate is stale.
    double numMatchedRows = 0;
    if (const auto numEntries = countLiteralKeyEntries(artIndex, key, property.getDataType(),
            MemoryManager::Get(*context))) {
        numMatchedRows = static_cast<double>(*numEntries);
    } else {
        const auto numDistinct = stats->getNumDistinctValues(artIndex.getIndexInfo().columnIDs[0]);
        if (numDistinct == 0) {
            return true;
        }
        numMatchedRows = std::max(1.0, numRows / static_cast<double>(numDistinct));
    }
    numMatchedRows = std::min(numRows, numMatchedRows);
    const auto indexCost = getARTLookupCost(numRows) +
                           numMatchedRows * PlannerKnobs::INDEX_ROW_FETCH_COST +
                           getNumUncommittedRows(*table) * PlannerKnobs::UNCOMMITTED_ROW_MATCH_COST;
    return indexCost < estimateScanCost(numRows, PlannerKnobs::SCAN_ROW_COST);
}

// The ART index lacks this transaction's inserts, so each lookup also checks all of the
// transaction's uncommitted rows.
double FilterPushDownOptimizer::getNumUncommittedRows(const Table& table) const {
    auto* localStorage = transaction::Transaction::Get(*context)->getLocalStorage();
    if (localStorage == nullptr) {
        return 0;
    }
    auto* localTable = localStorage->getLocalTable(table);
    return localTable == nullptr ? 0 : static_cast<double>(localTable->getNumTotalRows());
}

// A range bound (a literal, a parameter, or a cast of either, as the binder writes a bound on a
// SERIAL key) as a single-value vector, or nullptr if it can't be evaluated while planning or is
// NULL (a NULL bound matches no rows, and the index returns none at once).
static std::unique_ptr<ValueVector> evaluateRangeBound(const std::shared_ptr<Expression>& bound,
    main::ClientContext* context, MemoryManager* memoryManager) {
    std::optional<Value> value;
    try {
        value =
            evaluator::ExpressionEvaluatorUtils::evaluateParameterizedExpression(bound, context);
    } catch (const InternalException&) {
        throw;
    } catch (const Exception&) {
        // Such as a cast that overflows; execution reports it.
        return nullptr;
    }
    if (value->isNull() || value->getDataType() != bound->getDataType()) {
        return nullptr;
    }
    auto vector = std::make_unique<ValueVector>(bound->getDataType().copy(), memoryManager);
    vector->state = DataChunkState::getSingleValueDataChunkState();
    vector->copyFromValue(0, *value);
    return vector;
}

bool FilterPushDownOptimizer::isPrimaryKeyRangeLookupCheaper(const NodeTable& table, Index& index,
    const PrimaryKeyRangePredicate& range) const {
    auto* stats = getStorageStats(cardinalityEstimator, table.getTableID());
    if (stats == nullptr) {
        return true;
    }
    auto* memoryManager = MemoryManager::Get(*context);
    std::unique_ptr<ValueVector> lowerBound, upperBound;
    if (range.lowerBound != nullptr) {
        lowerBound = evaluateRangeBound(range.lowerBound, context, memoryManager);
        if (lowerBound == nullptr) {
            return true;
        }
    }
    if (range.upperBound != nullptr) {
        upperBound = evaluateRangeBound(range.upperBound, context, memoryManager);
        if (upperBound == nullptr) {
            return true;
        }
    }
    const auto numRows = static_cast<double>(stats->getTableCard());
    // The index costs fixedCost plus a fetch per entry, so it wins up to maxRows entries.
    auto maxIndexCost = estimateScanCost(numRows, PlannerKnobs::RANGE_SCAN_ROW_COST);
    auto entryCost = PlannerKnobs::INDEX_ROW_FETCH_COST;
    // A range that scans is baked into the plan when a bound is a parameter, so every execution
    // plans it again and counts maxRows entries, which moves the break-even out.
    static_assert(PlannerKnobs::INDEX_ROW_FETCH_COST > PlannerKnobs::RANGE_ENTRY_COUNT_COST,
        "a counted entry must cost less than a fetched row");
    for (const auto& bound : {range.lowerBound, range.upperBound}) {
        if (bound != nullptr && isParameter(*bound)) {
            maxIndexCost += PlannerKnobs::REPLAN_COST;
            entryCost -= PlannerKnobs::RANGE_ENTRY_COUNT_COST;
            break;
        }
    }
    const auto fixedCost = getARTLookupCost(numRows) +
                           getNumUncommittedRows(table) * PlannerKnobs::UNCOMMITTED_ROW_MATCH_COST;
    if (fixedCost >= maxIndexCost) {
        return false;
    }
    const auto maxRows = static_cast<uint64_t>((maxIndexCost - fixedCost) / entryCost);
    // Counting stops at MAX_PROBED_RANGE_ENTRIES and a longer range is scanned, which caps the
    // planning cost.
    const auto probeLimit = std::min<uint64_t>(maxRows, PlannerKnobs::MAX_PROBED_RANGE_ENTRIES);
    return index.cast<ArtPrimaryKeyIndex>().countPrimaryKeyRange(lowerBound.get(), 0,
               range.lowerInclusive, upperBound.get(), 0, range.upperInclusive,
               probeLimit + 1) <= probeLimit;
}

static std::optional<std::pair<std::shared_ptr<Expression>, std::string>>
popSecondaryARTEqualityComparison(PredicateSet& predicateSet, const Expression& nodeID,
    table_id_t tableID, main::ClientContext* context, const std::string& dbName,
    const std::function<bool(const PropertyExpression&, const Expression&, const std::string&)>&
        isIndexCheaper) {
    for (auto i = 0u; i < predicateSet.equalityPredicates.size(); ++i) {
        auto predicate = predicateSet.equalityPredicates[i];
        auto lhs = IndexKeyUtil::stripWideningCasts(predicate->getChild(0));
        auto rhs = predicate->getChild(1);
        if (!isNodeProperty(*lhs, nodeID)) {
            lhs = IndexKeyUtil::stripWideningCasts(predicate->getChild(1));
            rhs = predicate->getChild(0);
        }
        if (!isNodeProperty(*lhs, nodeID) || !isConstantExpression(rhs)) {
            continue;
        }
        auto& property = lhs->constCast<PropertyExpression>();
        auto indexName = getSecondaryARTIndexName(property, tableID, context, dbName);
        if (indexName.empty()) {
            continue;
        }
        auto key = IndexKeyUtil::castToKeyType(rhs, property.getDataType());
        if (key == nullptr || !isIndexCheaper(property, *key, indexName)) {
            continue;
        }
        predicateSet.equalityPredicates.erase(predicateSet.equalityPredicates.begin() + i);
        return std::make_pair(key, indexName);
    }
    return std::nullopt;
}

static bool isListContains(const Expression& expression) {
    if (expression.expressionType != ExpressionType::FUNCTION) {
        return false;
    }
    auto& name = expression.constCast<ScalarFunctionExpression>().getFunction().name;
    return name == function::ListContainsFunction::name || name == function::ListHasFunction::name;
}

static void collectOrOperands(const std::shared_ptr<Expression>& expression,
    expression_vector& operands) {
    if (expression->expressionType != ExpressionType::OR) {
        operands.push_back(expression);
        return;
    }
    for (auto& child : expression->getChildren()) {
        collectOrOperands(child, operands);
    }
}

struct KeyListComparison {
    std::shared_ptr<Expression> property;
    // The keys as the query gives them, and as index keys of the property's type.
    std::shared_ptr<Expression> list;
    std::shared_ptr<Expression> keys;
};

static std::optional<KeyListComparison> getInListComparison(const Expression& predicate,
    const Expression& nodeID) {
    if (!isListContains(predicate)) {
        return std::nullopt;
    }
    auto list = predicate.getChild(0);
    auto element = IndexKeyUtil::stripWideningCasts(predicate.getChild(1));
    if (!isNodeProperty(*element, nodeID) || !isConstantExpression(list) ||
        list->getDataType().getLogicalTypeID() != LogicalTypeID::LIST) {
        return std::nullopt;
    }
    auto keys = IndexKeyUtil::castToKeyListType(list, element->getDataType());
    if (keys == nullptr) {
        return std::nullopt;
    }
    return KeyListComparison{element, list, keys};
}

// `n.pk = c1 OR n.pk = c2 OR ...` on the table's primary key as the key list [c1, c2, ...]. A
// NULL constant matches no row, as a NULL key does.
static std::optional<KeyListComparison> getEqualityDisjunction(
    const std::shared_ptr<Expression>& predicate, const Expression& nodeID, table_id_t tableID,
    main::ClientContext* context) {
    if (predicate->expressionType != ExpressionType::OR) {
        return std::nullopt;
    }
    expression_vector operands;
    collectOrOperands(predicate, operands);
    std::shared_ptr<Expression> property;
    expression_vector keys;
    for (auto& operand : operands) {
        if (operand->expressionType != ExpressionType::EQUALS) {
            return std::nullopt;
        }
        auto lhs = IndexKeyUtil::stripWideningCasts(operand->getChild(0));
        auto rhs = operand->getChild(1);
        if (!isNodeProperty(*lhs, nodeID)) {
            lhs = IndexKeyUtil::stripWideningCasts(operand->getChild(1));
            rhs = operand->getChild(0);
        }
        if (!isNodeProperty(*lhs, nodeID) ||
            !lhs->constCast<PropertyExpression>().isPrimaryKey(tableID) ||
            !isConstantExpression(rhs) || (property != nullptr && !(*lhs == *property))) {
            return std::nullopt;
        }
        auto key = IndexKeyUtil::castToKeyType(rhs, lhs->getDataType());
        if (key == nullptr) {
            return std::nullopt;
        }
        property = lhs;
        keys.push_back(std::move(key));
    }
    auto binder = Binder(context);
    auto list = binder.getExpressionBinder()->bindScalarFunctionExpression(keys,
        function::ListCreationFunction::name);
    return KeyListComparison{property, list, list};
}

// Pops `n.property IN <constant list>`, or an OR of equalities between the primary key and
// constants, for which canUseIndex(property, list) holds and returns the list as index keys of the
// property's type.
static std::shared_ptr<Expression> popInListComparison(PredicateSet& predicateSet,
    const Expression& nodeID, table_id_t tableID, main::ClientContext* context,
    const std::function<bool(const PropertyExpression&, const Expression&)>& canUseIndex) {
    auto& predicates = predicateSet.nonEqualityPredicates;
    for (auto i = 0u; i < predicates.size(); ++i) {
        auto comparison = getInListComparison(*predicates[i], nodeID);
        if (!comparison.has_value()) {
            comparison = getEqualityDisjunction(predicates[i], nodeID, tableID, context);
        }
        if (!comparison.has_value() ||
            !canUseIndex(comparison->property->constCast<PropertyExpression>(),
                *comparison->list)) {
            continue;
        }
        predicates.erase(predicates.begin() + i);
        return comparison->keys;
    }
    return nullptr;
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitScanNodeTableReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    auto& scan = op->cast<LogicalScanNodeTable>();
    prunePartitions(scan);
    if (scan.getTableIDs().empty()) {
        return std::make_shared<LogicalEmptyResult>(*scan.getSchema());
    }
    auto nodeID = scan.getNodeID();
    // Apply column predicates.
    if (context->getClientConfig()->enableZoneMap) {
        scan.setPropertyPredicates(
            getColumnPredicateSets(scan.getProperties(), predicateSet.getAllPredicates()));
    }
    // Apply index scan
    auto tableIDs = scan.getTableIDs();
    std::shared_ptr<Expression> primaryKeyEqualityComparison = nullptr;
    auto& dbMap = scan.getTableDBMap();
    auto getResolvedTable = [&](table_id_t id) -> storage::NodeTable* {
        auto dbIt = dbMap.find(id);
        auto dbName = dbIt != dbMap.end() ? dbIt->second : std::string{};
        auto [cat, sm] = main::DatabaseManager::resolveTableStorage(*context, id, dbName);
        return sm->getTable(id)->ptrCast<storage::NodeTable>();
    };
    std::string dbName;
    if (tableIDs.size() == 1) {
        auto dbIt = dbMap.find(tableIDs[0]);
        dbName = dbIt != dbMap.end() ? dbIt->second : std::string{};
        if (isExtensionAttachedDB(context, dbName)) {
            return finishPushDown(op);
        }
        primaryKeyEqualityComparison =
            predicateSet.popNodePKEqualityComparison(*nodeID, tableIDs[0]);
    }
    if (primaryKeyEqualityComparison != nullptr) { // Try rewrite index scan
        auto* table = getResolvedTable(tableIDs[0]);
        auto property = IndexKeyUtil::stripWideningCasts(primaryKeyEqualityComparison->getChild(0));
        auto rhs = primaryKeyEqualityComparison->getChild(1);
        auto key = isConstantExpression(rhs) ?
                       IndexKeyUtil::castToKeyType(rhs, property->getDataType()) :
                       nullptr;
        if (!isColumnarNodeTable(table) && table->hasUsablePrimaryKeyIndex() && key != nullptr) {
            auto extraInfo = std::make_unique<PrimaryKeyScanInfo>(key);
            scan.setScanType(LogicalScanNodeTableType::PRIMARY_KEY_SCAN);
            scan.setExtraInfo(std::move(extraInfo));
            scan.computeFlatSchema();
        } else {
            // Cannot rewrite and add predicate back.
            predicateSet.addPredicate(primaryKeyEqualityComparison);
        }
    } else if (tableIDs.size() == 1) {
        auto* table = getResolvedTable(tableIDs[0]);
        auto* pkIndex = table->tryGetPrimaryKeyIndex(transaction::Transaction::Get(*context));
        std::shared_ptr<Expression> primaryKeyList = nullptr;
        if ((pkIndex != nullptr || table->canUseInMemPKIndex()) && !isColumnarNodeTable(table)) {
            const auto isHashIndex =
                pkIndex == nullptr || pkIndex->getIndexInfo().indexType !=
                                          storage::ArtPrimaryKeyIndex::getIndexType().typeName;
            primaryKeyList = popInListComparison(predicateSet, *nodeID, tableIDs[0], context,
                [&](const PropertyExpression& property, const Expression& list) {
                    if (!property.isPrimaryKey(tableIDs[0])) {
                        return false;
                    }
                    const auto parameterList = isParameter(list);
                    const auto alwaysReplans = parameterList && alwaysReplansKeyList(tableIDs[0]);
                    if (alwaysReplans) {
                        markParameterBakedIntoPlan(list);
                    }
                    return isPrimaryKeyLookupCheaper(tableIDs[0], isHashIndex,
                        ExpressionUtil::getNumKeys(list), parameterList && !alwaysReplans);
                });
            if (primaryKeyList != nullptr) {
                markParameterBakedIntoPlan(*primaryKeyList);
            }
        }
        if (primaryKeyList != nullptr) {
            scan.setScanType(LogicalScanNodeTableType::PRIMARY_KEY_SCAN);
            scan.setExtraInfo(PrimaryKeyScanInfo::createKeyList(std::move(primaryKeyList)));
            scan.computeFlatSchema();
        } else if (pkIndex != nullptr && !isColumnarNodeTable(table) &&
                   pkIndex->getIndexInfo().indexType ==
                       storage::ArtPrimaryKeyIndex::getIndexType().typeName) {
            auto remainingPredicates = predicateSet.copy();
            auto primaryKeyRangeComparison =
                remainingPredicates.popNodePKRangeComparison(*nodeID, tableIDs[0]);
            if (primaryKeyRangeComparison.hasBound() &&
                isPrimaryKeyRangeLookupCheaper(*table, *pkIndex, primaryKeyRangeComparison)) {
                predicateSet = std::move(remainingPredicates);
                auto extraInfo = std::make_unique<PrimaryKeyScanInfo>(
                    primaryKeyRangeComparison.lowerBound, primaryKeyRangeComparison.lowerInclusive,
                    primaryKeyRangeComparison.upperBound, primaryKeyRangeComparison.upperInclusive);
                scan.setScanType(LogicalScanNodeTableType::PRIMARY_KEY_SCAN);
                scan.setExtraInfo(std::move(extraInfo));
                scan.computeFlatSchema();
            } else if (primaryKeyRangeComparison.hasBound()) {
                // A plan that keeps the index serves every parameter value; one that scans holds
                // only for the values it was planned with.
                for (const auto& bound :
                    {primaryKeyRangeComparison.lowerBound, primaryKeyRangeComparison.upperBound}) {
                    if (bound != nullptr) {
                        markParameterBakedIntoPlan(*bound);
                    }
                }
            }
        }
    }
    if (scan.getScanType() == LogicalScanNodeTableType::SCAN && tableIDs.size() == 1) {
        auto secondaryIndexComparison = popSecondaryARTEqualityComparison(predicateSet, *nodeID,
            tableIDs[0], context, dbName,
            [&](const PropertyExpression& property, const Expression& key,
                const std::string& indexName) {
                return isSecondaryARTLookupCheaper(tableIDs[0], dbName, property, indexName, key);
            });
        if (secondaryIndexComparison.has_value()) {
            scan.setScanType(LogicalScanNodeTableType::SECONDARY_INDEX_SCAN);
            scan.setExtraInfo(std::make_unique<SecondaryIndexScanInfo>(
                secondaryIndexComparison->second, secondaryIndexComparison->first));
            scan.computeFlatSchema();
        }
    }
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitTableFunctionCallReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    auto& tableFunctionCall = op->cast<LogicalTableFunctionCall>();
    if (!tableFunctionCall.getTableFunc().supportsPushDownFunc()) {
        return finishPushDown(op);
    }
    std::vector<ColumnPredicateSet> columnPredicates;
    std::unordered_set<const Expression*> pushedPredicates;
    auto predicates = predicateSet.getAllPredicates();
    for (auto& column : tableFunctionCall.getBindData()->columns) {
        auto columnPredicateSet = ColumnPredicateSet();
        for (auto& predicate : predicates) {
            auto columnPredicate = ColumnPredicateUtil::tryConvert(*column, *predicate);
            if (columnPredicate == nullptr) {
                continue;
            }
            columnPredicateSet.addPredicate(std::move(columnPredicate));
            pushedPredicates.insert(predicate.get());
        }
        columnPredicates.push_back(std::move(columnPredicateSet));
    }
    tableFunctionCall.setColumnPredicates(std::move(columnPredicates));
    auto remainingPredicates = PredicateSet();
    for (auto& predicate : predicates) {
        if (!pushedPredicates.contains(predicate.get())) {
            remainingPredicates.addPredicate(predicate);
        }
    }
    predicateSet = std::move(remainingPredicates);
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::visitExtendReplace(
    const std::shared_ptr<LogicalOperator>& op) {
    if (op->ptrCast<BaseLogicalExtend>()->isRecursive()) {
        return visitChildren(op);
    }
    auto& extend = op->cast<LogicalExtend>();
    // Apply column predicates (zone maps) for edge properties.
    if (context->getClientConfig()->enableZoneMap) {
        auto columnPredicates =
            getColumnPredicateSets(extend.getProperties(), predicateSet.getAllPredicates());
        extend.setPropertyPredicates(std::move(columnPredicates));
    }
    if (predicateSet.isEmpty()) {
        return visitChildren(op);
    }
    // Push non-throwing predicates that depend solely on the bound side (child 0) below EXTEND so
    // they can prune the bound node scan (e.g. turning SCAN_NODE_TABLE into PRIMARY_KEY_SCAN).
    const auto childSchema = extend.getChild(0)->getSchema();
    PredicateSet childPSet;
    PredicateSet remainingPSet;
    for (auto& p : predicateSet.getAllPredicates()) {
        if (isPredicateEvaluableInSchema(*childSchema, *p) &&
            isNonThrowingInSchema(*p, *childSchema)) {
            childPSet.addPredicate(p);
        } else {
            remainingPSet.addPredicate(p);
        }
    }
    auto childOptimizer =
        FilterPushDownOptimizer(context, cardinalityEstimator, std::move(childPSet));
    op->setChild(0, childOptimizer.visitOperator(op->getChild(0)));
    op->computeFlatSchema();
    predicateSet = std::move(remainingPSet);
    return finishPushDown(op);
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::finishPushDown(
    std::shared_ptr<LogicalOperator> op) {
    if (predicateSet.isEmpty()) {
        return op;
    }
    auto predicates = predicateSet.getAllPredicates();
    auto root = appendFiltersStatsAware(std::move(predicates), op);
    predicateSet.clear();
    return root;
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::appendFilters(
    const expression_vector& predicates, std::shared_ptr<LogicalOperator> child) {
    if (predicates.empty()) {
        return child;
    }
    // The first predicate becomes the innermost filter and runs first. Non-throwing
    // predicates (e.g. `t.x <> 0`) run before fallible ones (e.g. `10 / t.x > 1`):
    // splitting an AND into separate FILTERs loses row-level short-circuiting, so a
    // fallible predicate ordered before its guard throws on rows the guard would have
    // removed. Insertion order is preserved within each group.
    const auto& schema = *child->getSchema();
    expression_vector safe;
    expression_vector fallible;
    for (auto& p : predicates) {
        if (isNonThrowingInSchema(*p, schema)) {
            safe.push_back(p);
        } else {
            fallible.push_back(p);
        }
    }
    auto root = child;
    for (auto& p : safe) {
        root = appendFilter(p, root);
    }
    for (auto& p : fallible) {
        root = appendFilter(p, root);
    }
    return root;
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::appendFiltersStatsAware(
    expression_vector predicates, std::shared_ptr<LogicalOperator> child) {
    if (predicates.empty() || cardinalityEstimator == nullptr) {
        return appendFilters(predicates, std::move(child));
    }
    // Like appendFilters, non-throwing predicates run before fallible ones (the AND
    // split loses short-circuiting, and both the input order and the estimates can
    // differ across platforms/compilers); selectivity decides within each group.
    const auto& schema = *child->getSchema();
    auto root = child;
    while (!predicates.empty()) {
        auto bestIdx = 0u;
        auto bestFallible = !isNonThrowingInSchema(*predicates[bestIdx], schema);
        auto bestCardinality = cardinalityEstimator->estimateFilter(*root, *predicates[bestIdx]);
        for (auto i = 1u; i < predicates.size(); ++i) {
            const auto fallible = !isNonThrowingInSchema(*predicates[i], schema);
            const auto cardinality = cardinalityEstimator->estimateFilter(*root, *predicates[i]);
            if (fallible < bestFallible ||
                (fallible == bestFallible && cardinality < bestCardinality)) {
                bestFallible = fallible;
                bestCardinality = cardinality;
                bestIdx = i;
            }
        }
        auto predicate = predicates[bestIdx];
        predicates.erase(predicates.begin() + bestIdx);
        root = appendFilter(std::move(predicate), root);
        root->setCardinality(bestCardinality);
    }
    return root;
}

std::shared_ptr<LogicalOperator> FilterPushDownOptimizer::appendFilter(
    std::shared_ptr<Expression> predicate, std::shared_ptr<LogicalOperator> child) {
    auto printInfo = std::make_unique<OPPrintInfo>();
    auto filter = std::make_shared<LogicalFilter>(std::move(predicate), std::move(child));
    filter->computeFlatSchema();
    return filter;
}

void PredicateSet::addPredicate(std::shared_ptr<Expression> predicate) {
    if (predicate->expressionType == ExpressionType::EQUALS) {
        equalityPredicates.push_back(std::move(predicate));
    } else {
        nonEqualityPredicates.push_back(std::move(predicate));
    }
}

static bool isNodePrimaryKey(const Expression& expression, const Expression& nodeID,
    table_id_t tableID) {
    if (expression.expressionType != ExpressionType::PROPERTY) {
        // not property
        return false;
    }
    auto& property = expression.constCast<PropertyExpression>();
    if (property.getVariableName() != nodeID.constCast<PropertyExpression>().getVariableName()) {
        // not property for node
        return false;
    }
    // A primary key identifies a row only within its own table. After partition pruning the
    // scan may cover a single partition child of a multi-table variable, so ask the per-table
    // question for the remaining table instead of the cross-table uniqueness guarantee.
    return property.isPrimaryKey(tableID);
}

// The primary key, or a widening cast of it compared with a constant, which an index lookup can
// answer after casting the constant.
static bool isNodePrimaryKeyComparedWith(const std::shared_ptr<Expression>& side,
    const std::shared_ptr<Expression>& other, const Expression& nodeID, table_id_t tableID) {
    if (isNodePrimaryKey(*side, nodeID, tableID)) {
        return true;
    }
    auto property = IndexKeyUtil::stripWideningCasts(side);
    return property != side && isNodePrimaryKey(*property, nodeID, tableID) &&
           isConstantExpression(other);
}

std::shared_ptr<Expression> PredicateSet::popNodePKEqualityComparison(const Expression& nodeID,
    table_id_t tableID) {
    // We pop when the first primary key equality comparison is found.
    auto resultPredicateIdx = INVALID_IDX;
    for (auto i = 0u; i < equalityPredicates.size(); ++i) {
        auto predicate = equalityPredicates[i];
        if (isNodePrimaryKeyComparedWith(predicate->getChild(0), predicate->getChild(1), nodeID,
                tableID)) {
            resultPredicateIdx = i;
            break;
        } else if (isNodePrimaryKeyComparedWith(predicate->getChild(1), predicate->getChild(0),
                       nodeID, tableID)) {
            // Normalize primary key to LHS.
            auto leftChild = predicate->getChild(0);
            auto rightChild = predicate->getChild(1);
            predicate->setChild(1, leftChild);
            predicate->setChild(0, rightChild);
            resultPredicateIdx = i;
            break;
        }
    }
    if (resultPredicateIdx != INVALID_IDX) {
        auto result = equalityPredicates[resultPredicateIdx];
        equalityPredicates.erase(equalityPredicates.begin() + resultPredicateIdx);
        return result;
    }
    return nullptr;
}

PrimaryKeyRangePredicate PredicateSet::popNodePKRangeComparison(const Expression& nodeID,
    table_id_t tableID) {
    PrimaryKeyRangePredicate result;
    auto lowerPredicateIdx = INVALID_IDX;
    auto upperPredicateIdx = INVALID_IDX;
    for (auto i = 0u; i < nonEqualityPredicates.size(); ++i) {
        auto predicate = nonEqualityPredicates[i];
        if (!ExpressionTypeUtil::isComparison(predicate->expressionType) ||
            predicate->expressionType == ExpressionType::NOT_EQUALS) {
            continue;
        }
        auto comparisonType = predicate->expressionType;
        std::shared_ptr<Expression> bound;
        if (isNodePrimaryKey(*predicate->getChild(0), nodeID, tableID)) {
            bound = predicate->getChild(1);
        } else if (isNodePrimaryKey(*predicate->getChild(1), nodeID, tableID)) {
            bound = predicate->getChild(0);
            comparisonType = ExpressionTypeUtil::reverseComparisonDirection(comparisonType);
        } else {
            continue;
        }
        if (!isConstantExpression(bound)) {
            continue;
        }
        switch (comparisonType) {
        case ExpressionType::GREATER_THAN:
            if (lowerPredicateIdx != INVALID_IDX) {
                return {};
            }
            result.lowerBound = bound;
            result.lowerInclusive = false;
            lowerPredicateIdx = i;
            break;
        case ExpressionType::GREATER_THAN_EQUALS:
            if (lowerPredicateIdx != INVALID_IDX) {
                return {};
            }
            result.lowerBound = bound;
            result.lowerInclusive = true;
            lowerPredicateIdx = i;
            break;
        case ExpressionType::LESS_THAN:
            if (upperPredicateIdx != INVALID_IDX) {
                return {};
            }
            result.upperBound = bound;
            result.upperInclusive = false;
            upperPredicateIdx = i;
            break;
        case ExpressionType::LESS_THAN_EQUALS:
            if (upperPredicateIdx != INVALID_IDX) {
                return {};
            }
            result.upperBound = bound;
            result.upperInclusive = true;
            upperPredicateIdx = i;
            break;
        default:
            break;
        }
    }
    std::array<idx_t, 2> predicateIndices{lowerPredicateIdx, upperPredicateIdx};
    std::sort(predicateIndices.begin(), predicateIndices.end(), std::greater<>());
    for (auto predicateIdx : predicateIndices) {
        if (predicateIdx != INVALID_IDX) {
            nonEqualityPredicates.erase(nonEqualityPredicates.begin() + predicateIdx);
        }
    }
    return result;
}

expression_vector PredicateSet::getAllPredicates() {
    expression_vector result;
    result.insert(result.end(), equalityPredicates.begin(), equalityPredicates.end());
    result.insert(result.end(), nonEqualityPredicates.begin(), nonEqualityPredicates.end());
    return result;
}

} // namespace optimizer
} // namespace lbug
