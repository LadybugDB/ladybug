#include <unordered_set>

#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/variable_expression.h"
#include "common/types/value/value.h"
#include "gtest/gtest.h"
#include "optimizer/limit_push_down_optimizer.h"
#include "planner/operator/logical_accumulate.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_cross_product.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_limit.h"
#include "planner/operator/logical_multiplcity_reducer.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_plan.h"
#include "planner/operator/logical_union.h"
#include "planner/operator/operator_properties.h"
#include "planner/operator/scan/logical_dummy_scan.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::planner;

namespace lbug {
namespace testing {

namespace {

// An operator of any type whose schema holds `exprs`, for classifying the types that need no
// instance inspection.
class TypedTestOperator final : public LogicalOperator {
public:
    TypedTestOperator(LogicalOperatorType type, expression_vector exprs,
        logical_op_vector_t children)
        : LogicalOperator{type, children}, exprs{std::move(exprs)} {
        computeFlatSchema();
    }

    void computeFactorizedSchema() override { computeFlatSchema(); }
    void computeFlatSchema() override {
        createEmptySchema();
        auto pos = schema->createGroup();
        schema->insertToGroupAndScope(exprs, pos);
    }

    std::string getExpressionsForPrinting() const override { return {}; }

    std::unique_ptr<LogicalOperator> copy() override {
        return std::make_unique<TypedTestOperator>(operatorType, exprs,
            LogicalOperator::copy(children));
    }

private:
    expression_vector exprs;
};

std::shared_ptr<LogicalOperator> makeLeaf(std::shared_ptr<Expression> expr) {
    return std::make_shared<TypedTestOperator>(LogicalOperatorType::DUMMY_SCAN,
        expression_vector{std::move(expr)}, logical_op_vector_t{});
}

std::shared_ptr<Expression> makeKey(const std::string& name) {
    return std::make_shared<VariableExpression>(LogicalType::INT64(), name, name);
}

using T = LogicalOperatorType;

const std::unordered_set<T> CYPHER_UPDATE_TYPES{T::INSERT, T::DELETE, T::SET_PROPERTY, T::MERGE};

const std::unordered_set<T> META_OR_IO_TYPES{T::ALTER, T::ANALYZE, T::ATTACH_DATABASE, T::COPY_TO,
    T::CREATE_CONSTRAINT, T::CREATE_GRAPH, T::CREATE_INDEX, T::CREATE_MACRO, T::CREATE_SEQUENCE,
    T::CREATE_TABLE, T::CREATE_TYPE, T::DETACH_DATABASE, T::DROP, T::DROP_CONSTRAINT,
    T::EXPORT_DATABASE, T::EXTENSION, T::EXTENSION_CLAUSE, T::IMPORT_DATABASE, T::STANDALONE_CALL,
    T::TRANSACTION, T::USE_DATABASE, T::USE_GRAPH};

// Read operators classified MAY_NULL_ANY; every write and META_OR_IO operator is too.
const std::unordered_set<T> MAY_NULL_ANY_READ_TYPES{T::EXPLAIN, T::NOOP, T::UNWIND_DEDUPLICATE,
    T::UNION_ALL, T::PARTITIONER, T::UNWIND, T::TABLE_FUNCTION_CALL, T::EXPRESSIONS_SCAN,
    T::DUMMY_SINK};

bool needsInstanceForNullSupply(T type) {
    return type == T::HASH_JOIN || type == T::CROSS_PRODUCT || type == T::ACCUMULATE;
}

} // namespace

TEST(OperatorPropertiesTest, AllLogicalOperatorsAreUniqueAndAlgebraicallyConsistent) {
    std::unordered_set<uint8_t> seen;
    for (auto type : ALL_LOGICAL_OPERATOR_TYPES) {
        ASSERT_TRUE(seen.insert(static_cast<uint8_t>(type)).second)
            << "Duplicate operator in ALL_LOGICAL_OPERATOR_TYPES: "
            << LogicalOperatorUtils::logicalOperatorTypeToString(type);
        const auto traits = getStaticOperatorTraits(type);
        const auto name = LogicalOperatorUtils::logicalOperatorTypeToString(type);

        // Invariant 1: Side-effecting operators (writes, DDL, I/O) must be hard pushdown barriers.
        if (traits.sideEffect != SideEffectClass::PURE) {
            EXPECT_EQ(traits.limitAction, LimitPushDownAction::STOP) << name;
            EXPECT_EQ(traits.orderByAction, OrderByPushDownAction::STOP) << name;
            EXPECT_EQ(traits.filterAction, FilterPushDownAction::STOP) << name;
            EXPECT_EQ(traits.boolFoldingAction, BoolFoldingAction::STOP) << name;
        }

        // Invariant 2: ORDER BY pass-through requires strict order preservation and must never
        // pass through LIMIT (ORDER BY does not commute with LIMIT).
        if (traits.orderByAction == OrderByPushDownAction::PASS_THROUGH_CHILD_0) {
            EXPECT_EQ(traits.orderPreservation, OrderPreservation::PRESERVES_ORDER) << name;
            EXPECT_NE(type, LogicalOperatorType::LIMIT) << name;
            EXPECT_EQ(traits.pipelineBehavior, PipelineBehavior::STREAMING) << name;
        }

        // Invariant 3: Transparent LIMIT pass-through requires a pure streaming operator that
        // never drops input rows (EXACT_ONE or AT_LEAST_ONE).
        if (traits.limitAction == LimitPushDownAction::PASS_THROUGH_CHILD_0) {
            EXPECT_EQ(traits.sideEffect, SideEffectClass::PURE) << name;
            EXPECT_EQ(traits.pipelineBehavior, PipelineBehavior::STREAMING) << name;
            EXPECT_TRUE(traits.child0Cardinality == RowCardinalityEffect::EXACT_ONE ||
                        traits.child0Cardinality == RowCardinalityEffect::AT_LEAST_ONE)
                << name;
        }

        // Invariant 4: LIMIT itself must block ORDER BY and FILTER pushdown.
        if (type == LogicalOperatorType::LIMIT) {
            EXPECT_EQ(traits.limitAction, LimitPushDownAction::COMBINE_LIMIT);
            EXPECT_EQ(traits.orderByAction, OrderByPushDownAction::STOP);
            EXPECT_EQ(traits.filterAction, FilterPushDownAction::STOP);
        }

        // Invariant 5: ACCUMULATE breaks order (multi-threaded merge) and must block ORDER BY.
        if (type == LogicalOperatorType::ACCUMULATE) {
            EXPECT_EQ(traits.orderPreservation, OrderPreservation::BREAKS_ORDER);
            EXPECT_EQ(traits.orderByAction, OrderByPushDownAction::STOP);
            EXPECT_EQ(traits.pipelineBehavior, PipelineBehavior::PIPELINE_BREAKER);
        }

        // Invariant 6: FILTER absorbs predicates; DISTINCT only splits on keys.
        if (type == LogicalOperatorType::FILTER) {
            EXPECT_EQ(traits.filterAction, FilterPushDownAction::ABSORB_FILTER);
            EXPECT_EQ(traits.boolFoldingAction, BoolFoldingAction::FOLD_FILTER);
        }
        if (type == LogicalOperatorType::DISTINCT) {
            EXPECT_EQ(traits.filterAction, FilterPushDownAction::SPLIT_ON_GROUP_KEYS);
        }

        // Invariant 7: BoolFolding pass-through / fact-preserving operators must be pure non-leafs,
        // and EXPLAIN / RECURSIVE_EXTEND must be STOP barriers.
        if (traits.boolFoldingAction == BoolFoldingAction::PASS_THROUGH_CHILD_0 ||
            traits.boolFoldingAction == BoolFoldingAction::PRESERVE_FACTS_ONLY) {
            EXPECT_EQ(traits.sideEffect, SideEffectClass::PURE) << name;
            EXPECT_NE(traits.pipelineBehavior, PipelineBehavior::LEAF_OR_SINK) << name;
        }
        if (type == LogicalOperatorType::EXPLAIN || type == LogicalOperatorType::RECURSIVE_EXTEND) {
            EXPECT_EQ(traits.boolFoldingAction, BoolFoldingAction::STOP) << name;
        }
        if (type == LogicalOperatorType::EMPTY_RESULT) {
            EXPECT_EQ(traits.boolFoldingAction, BoolFoldingAction::EMPTY_RESULT);
        }
    }
}

TEST(OperatorPropertiesTest, ExhaustiveJoinAndAccumulateHelpers) {
    EXPECT_FALSE(joinNullsBuildOnlyColumns(JoinType::INNER));
    EXPECT_FALSE(joinNullsBuildOnlyColumns(JoinType::MARK));
    EXPECT_FALSE(joinNullsBuildOnlyColumns(JoinType::COUNT));
    EXPECT_TRUE(joinNullsBuildOnlyColumns(JoinType::LEFT));

    EXPECT_EQ(joinProbeCardinalityEffect(JoinType::INNER), RowCardinalityEffect::ZERO_OR_MORE);
    EXPECT_EQ(joinProbeCardinalityEffect(JoinType::LEFT), RowCardinalityEffect::AT_LEAST_ONE);
    EXPECT_EQ(joinProbeCardinalityEffect(JoinType::MARK), RowCardinalityEffect::EXACT_ONE);
    EXPECT_EQ(joinProbeCardinalityEffect(JoinType::COUNT), RowCardinalityEffect::EXACT_ONE);

    EXPECT_FALSE(isOptionalAccumulate(AccumulateType::REGULAR));
    EXPECT_TRUE(isOptionalAccumulate(AccumulateType::OPTIONAL_));
}

TEST(OperatorPropertiesTest, DynamicSemanticsForJoinsAccumulatesOrderByAndAggregate) {
    auto dummy1 = std::make_shared<LogicalDummyScan>();
    dummy1->computeFlatSchema();
    auto dummy2 = std::make_shared<LogicalDummyScan>();
    dummy2->computeFlatSchema();
    auto varA = std::make_shared<VariableExpression>(LogicalType::INT64(), "a", "a");
    auto varB = std::make_shared<VariableExpression>(LogicalType::INT64(), "b", "b");
    auto mark = std::make_shared<VariableExpression>(LogicalType::BOOL(), "m", "m");

    // HASH_JOIN by JoinType
    {
        LogicalHashJoin leftJoin({{varA, varB}}, JoinType::LEFT, nullptr, dummy1, dummy2);
        auto sem = analyzeOperator(leftJoin);
        EXPECT_EQ(sem.child0Cardinality, RowCardinalityEffect::AT_LEAST_ONE);
        EXPECT_EQ(sem.limitAction, LimitPushDownAction::PUSH_TO_PROBE_CHILD);
        EXPECT_EQ(sem.nullSupply, NullSupplyBehavior::MAY_NULL_BUILD_ONLY);
        EXPECT_EQ(getOperatorNullSupply(leftJoin), sem.nullSupply);

        LogicalHashJoin markedLeft({{varA, varB}}, JoinType::LEFT, mark, dummy1, dummy2);
        EXPECT_EQ(analyzeOperator(markedLeft).nullSupply, NullSupplyBehavior::NEVER_NULLS);
        EXPECT_EQ(getOperatorNullSupply(markedLeft), NullSupplyBehavior::NEVER_NULLS);

        LogicalHashJoin markJoin({{varA, varB}}, JoinType::MARK, mark, dummy1, dummy2);
        EXPECT_EQ(analyzeOperator(markJoin).child0Cardinality, RowCardinalityEffect::EXACT_ONE);
        EXPECT_EQ(analyzeOperator(markJoin).limitAction, LimitPushDownAction::PUSH_TO_PROBE_CHILD);
        EXPECT_EQ(getOperatorNullSupply(markJoin), NullSupplyBehavior::NEVER_NULLS);

        LogicalHashJoin countJoin({{varA, varB}}, JoinType::COUNT, nullptr, dummy1, dummy2);
        EXPECT_EQ(analyzeOperator(countJoin).child0Cardinality, RowCardinalityEffect::EXACT_ONE);
        EXPECT_EQ(analyzeOperator(countJoin).limitAction, LimitPushDownAction::PUSH_TO_PROBE_CHILD);
        EXPECT_EQ(getOperatorNullSupply(countJoin), NullSupplyBehavior::NEVER_NULLS);

        LogicalHashJoin innerJoin({{varA, varB}}, JoinType::INNER, nullptr, dummy1, dummy2);
        EXPECT_EQ(analyzeOperator(innerJoin).limitAction, LimitPushDownAction::STOP);
        EXPECT_EQ(getOperatorNullSupply(innerJoin), NullSupplyBehavior::NEVER_NULLS);
    }

    // ACCUMULATE REGULAR vs OPTIONAL_
    {
        LogicalAccumulate regAcc(AccumulateType::REGULAR, {}, nullptr, dummy1);
        auto regSem = analyzeOperator(regAcc);
        EXPECT_EQ(regSem.child0Cardinality, RowCardinalityEffect::EXACT_ONE);
        EXPECT_EQ(regSem.nullSupply, NullSupplyBehavior::NEVER_NULLS);
        EXPECT_EQ(getOperatorNullSupply(regAcc), regSem.nullSupply);
        EXPECT_EQ(regSem.limitAction, LimitPushDownAction::CAP_AND_PASS_THROUGH_CHILD_0);
        EXPECT_EQ(regSem.filterAction, FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE);
        EXPECT_EQ(regSem.boolFoldingAction, BoolFoldingAction::PRESERVE_FACTS_ONLY);

        LogicalAccumulate optAcc(AccumulateType::OPTIONAL_, {}, nullptr, dummy1);
        auto optSem = analyzeOperator(optAcc);
        EXPECT_EQ(optSem.child0Cardinality, RowCardinalityEffect::GLOBAL);
        EXPECT_EQ(optSem.nullSupply, NullSupplyBehavior::MAY_NULL_ANY);
        EXPECT_EQ(getOperatorNullSupply(optAcc), optSem.nullSupply);
        EXPECT_EQ(optSem.limitAction, LimitPushDownAction::CAP_AND_PASS_THROUGH_CHILD_0);
        EXPECT_EQ(optSem.filterAction, FilterPushDownAction::STOP);
        EXPECT_EQ(optSem.boolFoldingAction, BoolFoldingAction::STOP);
    }

    // CROSS_PRODUCT REGULAR vs OPTIONAL_
    {
        LogicalCrossProduct regCP(AccumulateType::REGULAR, nullptr, dummy1, dummy2, 1);
        EXPECT_EQ(analyzeOperator(regCP).nullSupply, NullSupplyBehavior::NEVER_NULLS);
        EXPECT_EQ(getOperatorNullSupply(regCP), NullSupplyBehavior::NEVER_NULLS);
        EXPECT_EQ(analyzeOperator(regCP).limitAction, LimitPushDownAction::PUSH_TO_ALL_CHILDREN);

        LogicalCrossProduct optCP(AccumulateType::OPTIONAL_, nullptr, dummy1, dummy2, 1);
        EXPECT_EQ(analyzeOperator(optCP).nullSupply, NullSupplyBehavior::MAY_NULL_BUILD_ONLY);
        EXPECT_EQ(getOperatorNullSupply(optCP), NullSupplyBehavior::MAY_NULL_BUILD_ONLY);
        EXPECT_EQ(analyzeOperator(optCP).child0Cardinality, RowCardinalityEffect::AT_LEAST_ONE);

        LogicalCrossProduct markedOptCP(AccumulateType::OPTIONAL_, mark, dummy1, dummy2, 1);
        EXPECT_EQ(analyzeOperator(markedOptCP).nullSupply, NullSupplyBehavior::NEVER_NULLS);
        EXPECT_EQ(getOperatorNullSupply(markedOptCP), NullSupplyBehavior::NEVER_NULLS);
    }

    // ORDER_BY without vs with LIMIT
    {
        LogicalOrderBy orderBy({varA}, {true}, dummy1);
        auto unboundSem = analyzeOperator(orderBy);
        EXPECT_EQ(unboundSem.limitAction, LimitPushDownAction::ABSORB_NATIVE);
        EXPECT_EQ(unboundSem.orderByAction, OrderByPushDownAction::COMBINE_ORDER_BY);
        EXPECT_EQ(unboundSem.filterAction, FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE);

        orderBy.setLimitNum(std::make_shared<LiteralExpression>(Value(int64_t{5}), "_lim"));
        auto boundSem = analyzeOperator(orderBy);
        EXPECT_EQ(boundSem.limitAction, LimitPushDownAction::STOP);
        EXPECT_EQ(boundSem.orderByAction, OrderByPushDownAction::STOP);
        EXPECT_EQ(boundSem.filterAction, FilterPushDownAction::STOP);
    }

    // AGGREGATE keyless vs keyed
    {
        LogicalAggregate keyless({}, {}, dummy1);
        EXPECT_EQ(analyzeOperator(keyless).filterAction, FilterPushDownAction::STOP);
        EXPECT_EQ(analyzeOperator(keyless).boolFoldingAction, BoolFoldingAction::STOP);

        LogicalAggregate keyed({varA}, {}, dummy1);
        EXPECT_EQ(analyzeOperator(keyed).filterAction, FilterPushDownAction::SPLIT_ON_GROUP_KEYS);
        EXPECT_EQ(analyzeOperator(keyed).boolFoldingAction,
            BoolFoldingAction::PASS_THROUGH_CHILD_0);
    }
}

TEST(OperatorPropertiesTest, LimitPushDownCapsUnionAllBranchesAndFusesOrderBy) {
    auto dummy1 = std::make_shared<LogicalDummyScan>();
    dummy1->computeFlatSchema();
    auto dummy2 = std::make_shared<LogicalDummyScan>();
    dummy2->computeFlatSchema();
    auto varA = std::make_shared<VariableExpression>(LogicalType::INT64(), "a", "a");
    auto orderBy =
        std::make_shared<LogicalOrderBy>(expression_vector{varA}, std::vector<bool>{true}, dummy2);
    orderBy->computeFlatSchema();

    auto unionOp = std::make_shared<LogicalUnion>(expression_vector{},
        std::vector<std::shared_ptr<LogicalOperator>>{dummy1, orderBy});
    unionOp->computeFlatSchema();
    auto reducer = std::make_shared<LogicalMultiplicityReducer>(unionOp);
    reducer->computeFlatSchema();
    auto limitOp = std::make_shared<LogicalLimit>(
        std::make_shared<LiteralExpression>(Value(int64_t{2}), "_skip"),
        std::make_shared<LiteralExpression>(Value(int64_t{5}), "_lim"), reducer);
    limitOp->computeFlatSchema();

    LogicalPlan plan;
    plan.setLastOperator(limitOp);
    optimizer::LimitPushDownOptimizer opt;
    opt.rewrite(&plan);

    // Branch 0 (non-native leaf) gets capped with LIMIT(2 + 5 = 7).
    EXPECT_EQ(unionOp->getChild(0)->getOperatorType(), LogicalOperatorType::LIMIT);
    // Branch 1 (ORDER_BY) absorbs the cap directly as TOP_K(7).
    EXPECT_EQ(unionOp->getChild(1)->getOperatorType(), LogicalOperatorType::ORDER_BY);
    auto& rewrittenOrderBy = unionOp->getChild(1)->constCast<LogicalOrderBy>();
    ASSERT_TRUE(rewrittenOrderBy.hasLimitNum());
    EXPECT_EQ(ExpressionUtil::evaluateAsSkipLimit(*rewrittenOrderBy.getLimitNum()), 7u);
}

// isUpdate (and so hasUpdateRecursive and LogicalPlan::hasUpdate) asks for a Cypher updating
// clause. subtreeHasSideEffects also counts COPY_FROM and every META_OR_IO operator, so the two
// stay separate predicates.
TEST(OperatorPropertiesTest, HasWritesTable) {
    for (auto type : ALL_LOGICAL_OPERATOR_TYPES) {
        const auto name = LogicalOperatorUtils::logicalOperatorTypeToString(type);
        const bool update = CYPHER_UPDATE_TYPES.contains(type);
        const bool sideEffect = update || type == T::COPY_FROM || META_OR_IO_TYPES.contains(type);
        EXPECT_EQ(LogicalOperatorUtils::isUpdate(type), update) << name;
        TypedTestOperator op(type, {}, {});
        EXPECT_EQ(op.hasUpdateRecursive(), update) << name;
        EXPECT_EQ(subtreeHasSideEffects(op), sideEffect) << name;
    }
    TypedTestOperator projection(T::PROJECTION, {},
        {std::make_shared<TypedTestOperator>(T::SET_PROPERTY, expression_vector{},
            logical_op_vector_t{})});
    EXPECT_TRUE(projection.hasUpdateRecursive());
    EXPECT_TRUE(subtreeHasSideEffects(projection));
}

// Every operator type whose null supply needs no instance inspection, over a leaf child that holds
// the key. Only an OPTIONAL accumulate (instance table below) makes a key NULL for keyCanBeNull.
TEST(OperatorPropertiesTest, NullSupplyTableByType) {
    auto key = makeKey("k");
    for (auto type : ALL_LOGICAL_OPERATOR_TYPES) {
        if (needsInstanceForNullSupply(type)) {
            continue;
        }
        const auto name = LogicalOperatorUtils::logicalOperatorTypeToString(type);
        const bool mayNull = MAY_NULL_ANY_READ_TYPES.contains(type) ||
                             CYPHER_UPDATE_TYPES.contains(type) || type == T::COPY_FROM ||
                             META_OR_IO_TYPES.contains(type);
        TypedTestOperator op(type, {key}, {makeLeaf(key)});
        EXPECT_EQ(getOperatorNullSupply(op),
            mayNull ? NullSupplyBehavior::MAY_NULL_ANY : NullSupplyBehavior::NEVER_NULLS)
            << name;
        EXPECT_EQ(subtreeCanSupplyNulls(op), mayNull) << name;
        EXPECT_FALSE(keyCanBeNull(op, *key)) << name;
    }
}

// The instance rows of the null-supply table: getOperatorNullSupply, subtreeCanSupplyNulls, and
// keyCanBeNull for a key from the build (or only) child and for a key from the probe child.
TEST(OperatorPropertiesTest, NullSupplyTableByInstance) {
    auto probeKey = makeKey("p");
    auto buildKey = makeKey("b");
    auto mark = std::make_shared<VariableExpression>(LogicalType::BOOL(), "m", "m");
    struct Row {
        std::string name;
        std::shared_ptr<LogicalOperator> op;
        NullSupplyBehavior nullSupply;
        bool subtree;
        bool buildKeyCanBeNull;
    };
    auto join = [&](JoinType joinType, std::shared_ptr<Expression> joinMark) {
        return std::make_shared<LogicalHashJoin>(
            std::vector<join_condition_t>{{probeKey, buildKey}}, joinType, std::move(joinMark),
            makeLeaf(probeKey), makeLeaf(buildKey));
    };
    auto crossProduct = [&](AccumulateType accumulateType, std::shared_ptr<Expression> cpMark) {
        return std::make_shared<LogicalCrossProduct>(accumulateType, std::move(cpMark),
            makeLeaf(probeKey), makeLeaf(buildKey), 1);
    };
    auto accumulate = [&](AccumulateType accumulateType, std::shared_ptr<Expression> accMark) {
        return std::make_shared<LogicalAccumulate>(accumulateType, expression_vector{},
            std::move(accMark), makeLeaf(buildKey));
    };
    const auto never = NullSupplyBehavior::NEVER_NULLS;
    const auto buildOnly = NullSupplyBehavior::MAY_NULL_BUILD_ONLY;
    const auto any = NullSupplyBehavior::MAY_NULL_ANY;
    const std::vector<Row> rows{
        {"LEFT join", join(JoinType::LEFT, nullptr), buildOnly, true, true},
        {"marked LEFT join", join(JoinType::LEFT, mark), never, true, false},
        {"MARK join", join(JoinType::MARK, mark), never, true, false},
        {"COUNT join", join(JoinType::COUNT, nullptr), never, false, false},
        {"INNER join", join(JoinType::INNER, nullptr), never, false, false},
        {"OPTIONAL cross product", crossProduct(AccumulateType::OPTIONAL_, nullptr), buildOnly,
            true, true},
        {"marked OPTIONAL cross product", crossProduct(AccumulateType::OPTIONAL_, mark), never,
            false, false},
        {"REGULAR cross product", crossProduct(AccumulateType::REGULAR, nullptr), never, false,
            false},
        {"OPTIONAL accumulate", accumulate(AccumulateType::OPTIONAL_, nullptr), any, true, true},
        {"marked OPTIONAL accumulate", accumulate(AccumulateType::OPTIONAL_, mark), never, true,
            false},
        {"REGULAR accumulate", accumulate(AccumulateType::REGULAR, nullptr), never, false, false},
    };
    for (auto& row : rows) {
        EXPECT_EQ(getOperatorNullSupply(*row.op), row.nullSupply) << row.name;
        EXPECT_EQ(subtreeCanSupplyNulls(*row.op), row.subtree) << row.name;
        EXPECT_EQ(keyCanBeNull(*row.op, *buildKey), row.buildKeyCanBeNull) << row.name;
        EXPECT_FALSE(keyCanBeNull(*row.op, *probeKey)) << row.name;
        // Both answers come from the subtree: a row-preserving parent passes them on.
        TypedTestOperator parent(T::PROJECTION, {probeKey, buildKey}, {row.op});
        EXPECT_EQ(subtreeCanSupplyNulls(parent), row.subtree) << row.name;
        EXPECT_EQ(keyCanBeNull(parent, *buildKey), row.buildKeyCanBeNull) << row.name;
    }
}

} // namespace testing
} // namespace lbug
