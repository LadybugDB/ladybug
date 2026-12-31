#pragma once

#include <array>
#include <cstdint>

#include "common/api.h"
#include "common/enums/accumulate_type.h"
#include "common/enums/join_type.h"
#include "planner/operator/logical_operator.h"

namespace lbug {
namespace binder {
class Expression;
class PropertyExpression;
} // namespace binder
namespace planner {

class LogicalHashJoin;

// Observable side effects of an operator. Exhaustively classified for every LogicalOperatorType.
enum class SideEffectClass : uint8_t {
    // Pure read-only relational operator.
    PURE = 0,
    // Mutates persistent graph data (INSERT, DELETE, SET_PROPERTY, MERGE, COPY_FROM).
    DATA_WRITE = 1,
    // DDL, transaction control, I/O, or session state mutation.
    META_OR_IO = 2,
};

// Per-input-row output multiplicity with respect to child 0 (or the probe child for joins).
// Forms a 2-bit lattice over (canDropRows, canDuplicateRows) plus GLOBAL for set/multi-child ops.
enum class RowCardinalityEffect : uint8_t {
    // [1, 1]: never drops an input row and never duplicates it.
    EXACT_ONE = 0,
    // [1, inf): never drops an input row; may amplify/duplicate it.
    AT_LEAST_ONE = 1,
    // [0, 1]: may drop input rows; never amplifies/duplicates them.
    AT_MOST_ONE = 2,
    // [0, inf): may both drop and duplicate input rows.
    ZERO_OR_MORE = 3,
    // Set-level, multi-child combining, or 0-child leaf/DDL operator.
    GLOBAL = 4,
};

// How an operator affects tuple ordering from child 0.
enum class OrderPreservation : uint8_t {
    // Preserves the input order of child 0.
    PRESERVES_ORDER = 0,
    // Establishes a new tuple order (ORDER_BY).
    PRODUCES_ORDER = 1,
    // Reorders tuples or merges multi-threaded state non-deterministically.
    BREAKS_ORDER = 2,
    // 0-child source, sink, or non-query statement.
    NONE = 3,
};

// Whether an operator can introduce NULL bindings for variables in scope.
enum class NullSupplyBehavior : uint8_t {
    // Only passes through, filters, or combines already-bound non-null rows.
    NEVER_NULLS = 0,
    // May NULL out build-only (child 1) expressions (unmarked LEFT join / OPTIONAL cross product).
    MAY_NULL_BUILD_ONLY = 1,
    // May introduce NULL bindings on any output expression (unmarked OPTIONAL accumulate, UNWIND,
    // EXPRESSIONS_SCAN, TABLE_FUNCTION_CALL, UNION_ALL, or conservative fallback).
    MAY_NULL_ANY = 2,
};

// Execution pipeline boundary behavior on child 0.
enum class PipelineBehavior : uint8_t {
    // Pulls child 0 lazily on demand; an upstream LIMIT stops pulling early.
    STREAMING = 0,
    // Materializes its entire child before producing the first output row.
    PIPELINE_BREAKER = 1,
    // 0-child source or terminal sink/DDL.
    LEAF_OR_SINK = 2,
};

// Exhaustive action for LimitPushDownOptimizer.
enum class LimitPushDownAction : uint8_t {
    // Hard barrier: cannot push row demand below this operator.
    STOP = 0,
    // Transparent streaming pass-through (1:1 or >=1 per input row) to child 0.
    PASS_THROUGH_CHILD_0 = 1,
    // Materializing 1:1 / optional sink (ACCUMULATE): install a physical cap directly below it
    // (when the child subtree is side-effect-free) and continue pushing into child 0.
    CAP_AND_PASS_THROUGH_CHILD_0 = 2,
    // LogicalLimit: tighten the active skip/limit demand and continue into child 0.
    COMBINE_LIMIT = 3,
    // Operator natively supports early termination (TABLE_FUNCTION_CALL with pushdown, DISTINCT,
    // RECURSIVE_EXTEND, or un-limited ORDER_BY absorbing a TOP_K cap).
    ABSORB_NATIVE = 4,
    // Join whose probe child (child 0) produces >= 1 output row per probe row (LEFT, MARK, COUNT,
    // or provably 1:1 non-null INNER join): push upper-bound cap to child 0.
    PUSH_TO_PROBE_CHILD = 5,
    // Multi-child operator where capping every child at skip + limit preserves exact semantics
    // when the outer SKIP/LIMIT stays in place (UNION_ALL, CROSS_PRODUCT for cap >= 1).
    PUSH_TO_ALL_CHILDREN = 6,
};

// Exhaustive action for OrderByPushDownOptimizer.
enum class OrderByPushDownAction : uint8_t {
    // Hard barrier (includes LIMIT, ACCUMULATE, AGGREGATE, DISTINCT, joins, EXTEND, writes, ...).
    STOP = 0,
    // Strictly order-preserving, non-limiting single-child pass-through.
    PASS_THROUGH_CHILD_0 = 1,
    // Inner ORDER_BY: combine or keep local depending on whether sort keys push down.
    COMBINE_ORDER_BY = 2,
    // Native sort pushdown target (TABLE_FUNCTION_CALL with supportsPushDownFunc()).
    ABSORB_NATIVE = 3,
};

// Exhaustive action for predicate / filter pushdown.
enum class FilterPushDownAction : uint8_t {
    // Hard barrier (LIMIT, limited ORDER_BY, OPTIONAL ACCUMULATE, writes, DDL, ...).
    STOP = 0,
    // LogicalFilter: absorb non-volatile predicates (folding literal TRUE/FALSE/NULL).
    ABSORB_FILTER = 1,
    // Unary operator through which evaluable predicates can pass unchanged.
    PASS_THROUGH_IF_EVALUABLE = 2,
    // Binary join / cross product: route predicates according to JoinType / AccumulateType.
    SPLIT_BY_JOIN_TYPE = 3,
    // UNION_ALL: multi-branch union boundary.
    PUSH_TO_ALL_CHILDREN = 4,
    // AGGREGATE with grouping keys / DISTINCT: push predicates composed solely of keys.
    SPLIT_ON_GROUP_KEYS = 5,
    // EXTEND / PACKED_EXTEND: attach zone-map predicates and push child-only predicates.
    ABSORB_ZONE_MAP_AND_PASS = 6,
    // Leaf scan / table function that consumes column or index predicates.
    ABSORB_LEAF = 7,
};

// Exhaustive action for BoolFoldingOptimizer (bottom-up boolean folding, guaranteed-fact
// propagation, and EMPTY_RESULT propagation).
enum class BoolFoldingAction : uint8_t {
    // Hard barrier / leaf / write / DDL / I/O / EXPLAIN / RECURSIVE_EXTEND / ungrouped AGGREGATE /
    // OPTIONAL ACCUMULATE: never collapse to EMPTY_RESULT, clear guaranteed facts.
    STOP = 0,
    // LogicalEmptyResult: empty source; callers observe EMPTY_RESULT directly.
    EMPTY_RESULT = 1,
    // LogicalFilter: fold predicate, check contradiction against child facts, record new facts,
    // collapse to EMPTY_RESULT on empty child or contradiction (unless child has side effects).
    FOLD_FILTER = 2,
    // Pure row-dependent operator on child 0 (with optional auxiliary children such as
    // PATH_PROPERTY_PROBE): empty child 0 -> EMPTY_RESULT (when auxiliary children have no side
    // effects), otherwise preserve child 0's guaranteed facts.
    PASS_THROUGH_CHILD_0 = 3,
    // REGULAR ACCUMULATE (without mark): preserves child 0's facts, but never collapses itself to
    // EMPTY_RESULT so correlated EXPRESSIONS_SCAN raw pointers stay valid until the parent
    // HASH_JOIN collapses the pair as a whole.
    PRESERVE_FACTS_ONLY = 4,
    // Binary HASH_JOIN or CROSS_PRODUCT: record MARK/uncorrelated EXISTS canonical keys, propagate
    // EMPTY_RESULT and guaranteed facts according to JoinType / AccumulateType.
    COMBINE_JOIN = 5,
    // INTERSECT (multi-way inner join): empty if any child is empty (and all children are pure);
    // merges guaranteed facts from all children when pure.
    COMBINE_INTERSECT = 6,
    // UNION_ALL: empty only when all children are empty; clears facts.
    COMBINE_UNION = 7,
};

// Identifies which operators require instance inspection beyond their LogicalOperatorType.
// Exhaustively switched in analyzeOperator() and getOperatorNullSupply() with NO default: label.
enum class DynamicSemanticsKind : uint8_t {
    NONE = 0,
    HASH_JOIN = 1,
    CROSS_PRODUCT = 2,
    ACCUMULATE = 3,
    ORDER_BY = 4,
    AGGREGATE = 5,
    TABLE_FUNCTION_CALL = 6,
    SCAN_NODE_TABLE = 7,
};

// Static, type-level algebraic traits for a LogicalOperatorType.
// Every LogicalOperatorType enumerator is classified in getStaticOperatorTraits() with NO default:
// label, so -Wswitch (and MSVC /we4062) turns an unclassified new operator into a build error.
struct StaticOperatorTraits {
    SideEffectClass sideEffect;
    DynamicSemanticsKind dynamicKind;
    RowCardinalityEffect child0Cardinality;
    OrderPreservation orderPreservation;
    NullSupplyBehavior nullSupply;
    PipelineBehavior pipelineBehavior;
    LimitPushDownAction limitAction;
    OrderByPushDownAction orderByAction;
    FilterPushDownAction filterAction;
    BoolFoldingAction boolFoldingAction;

    // Single-field override helpers (one overload per distinct enum type) so each case in
    // getStaticOperatorTraits() expresses only how it differs from its named preset.
    constexpr StaticOperatorTraits with(SideEffectClass v) const {
        auto copy = *this;
        copy.sideEffect = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(DynamicSemanticsKind v) const {
        auto copy = *this;
        copy.dynamicKind = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(RowCardinalityEffect v) const {
        auto copy = *this;
        copy.child0Cardinality = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(OrderPreservation v) const {
        auto copy = *this;
        copy.orderPreservation = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(NullSupplyBehavior v) const {
        auto copy = *this;
        copy.nullSupply = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(PipelineBehavior v) const {
        auto copy = *this;
        copy.pipelineBehavior = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(LimitPushDownAction v) const {
        auto copy = *this;
        copy.limitAction = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(OrderByPushDownAction v) const {
        auto copy = *this;
        copy.orderByAction = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(FilterPushDownAction v) const {
        auto copy = *this;
        copy.filterAction = v;
        return copy;
    }
    constexpr StaticOperatorTraits with(BoolFoldingAction v) const {
        auto copy = *this;
        copy.boolFoldingAction = v;
        return copy;
    }
};

// Resolved, instance-aware algebraic semantics for a concrete LogicalOperator node.
struct OperatorSemantics {
    SideEffectClass sideEffect;
    RowCardinalityEffect child0Cardinality;
    OrderPreservation orderPreservation;
    NullSupplyBehavior nullSupply;
    PipelineBehavior pipelineBehavior;
    LimitPushDownAction limitAction;
    OrderByPushDownAction orderByAction;
    FilterPushDownAction filterAction;
    BoolFoldingAction boolFoldingAction;

    static constexpr OperatorSemantics fromStatic(const StaticOperatorTraits& traits) {
        return OperatorSemantics{
            traits.sideEffect,
            traits.child0Cardinality,
            traits.orderPreservation,
            traits.nullSupply,
            traits.pipelineBehavior,
            traits.limitAction,
            traits.orderByAction,
            traits.filterAction,
            traits.boolFoldingAction,
        };
    }

    constexpr bool isPure() const { return sideEffect == SideEffectClass::PURE; }
    constexpr bool neverDropsChild0Rows() const {
        return child0Cardinality == RowCardinalityEffect::EXACT_ONE ||
               child0Cardinality == RowCardinalityEffect::AT_LEAST_ONE;
    }
    constexpr bool neverDuplicatesChild0Rows() const {
        return child0Cardinality == RowCardinalityEffect::EXACT_ONE ||
               child0Cardinality == RowCardinalityEffect::AT_MOST_ONE;
    }
};

#pragma push_macro("DELETE")
#undef DELETE

// Exhaustive compile-time list of all LogicalOperatorType enumerators (useful for invariant tests).
inline constexpr std::array<LogicalOperatorType, 65> ALL_LOGICAL_OPERATOR_TYPES = {
    LogicalOperatorType::ACCUMULATE,
    LogicalOperatorType::AGGREGATE,
    LogicalOperatorType::ALTER,
    LogicalOperatorType::ANALYZE,
    LogicalOperatorType::ATTACH_DATABASE,
    LogicalOperatorType::COPY_FROM,
    LogicalOperatorType::COPY_TO,
    LogicalOperatorType::COUNT_ANTI_EDGE_CHAIN,
    LogicalOperatorType::COUNT_EXTEND_CHAIN,
    LogicalOperatorType::COUNT_REL_TABLE,
    LogicalOperatorType::CREATE_CONSTRAINT,
    LogicalOperatorType::CREATE_GRAPH,
    LogicalOperatorType::CREATE_INDEX,
    LogicalOperatorType::CREATE_MACRO,
    LogicalOperatorType::CREATE_SEQUENCE,
    LogicalOperatorType::CREATE_TABLE,
    LogicalOperatorType::CREATE_TYPE,
    LogicalOperatorType::CROSS_PRODUCT,
    LogicalOperatorType::DELETE,
    LogicalOperatorType::DETACH_DATABASE,
    LogicalOperatorType::DISTINCT,
    LogicalOperatorType::DROP,
    LogicalOperatorType::DROP_CONSTRAINT,
    LogicalOperatorType::DUMMY_SCAN,
    LogicalOperatorType::DUMMY_SINK,
    LogicalOperatorType::EMPTY_RESULT,
    LogicalOperatorType::EXPLAIN,
    LogicalOperatorType::EXPORT_DATABASE,
    LogicalOperatorType::EXPRESSIONS_SCAN,
    LogicalOperatorType::EXTEND,
    LogicalOperatorType::EXTENSION,
    LogicalOperatorType::EXTENSION_CLAUSE,
    LogicalOperatorType::FILTER,
    LogicalOperatorType::FLATTEN,
    LogicalOperatorType::GROUPED_REACHABLE_COUNT,
    LogicalOperatorType::HASH_JOIN,
    LogicalOperatorType::IMPORT_DATABASE,
    LogicalOperatorType::INDEX_LOOK_UP,
    LogicalOperatorType::INSERT,
    LogicalOperatorType::INTERSECT,
    LogicalOperatorType::LIMIT,
    LogicalOperatorType::MERGE,
    LogicalOperatorType::MULTIPLICITY_REDUCER,
    LogicalOperatorType::NODE_LABEL_FILTER,
    LogicalOperatorType::NOOP,
    LogicalOperatorType::ORDER_BY,
    LogicalOperatorType::PACKED_EXTEND,
    LogicalOperatorType::PARTITIONER,
    LogicalOperatorType::PATH_PROPERTY_PROBE,
    LogicalOperatorType::PROJECTION,
    LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP,
    LogicalOperatorType::REACHABLE_COUNT,
    LogicalOperatorType::RECURSIVE_EXTEND,
    LogicalOperatorType::REL_DEGREE_TABLE,
    LogicalOperatorType::SCAN_NODE_TABLE,
    LogicalOperatorType::SEMI_MASKER,
    LogicalOperatorType::SET_PROPERTY,
    LogicalOperatorType::STANDALONE_CALL,
    LogicalOperatorType::TABLE_FUNCTION_CALL,
    LogicalOperatorType::TRANSACTION,
    LogicalOperatorType::UNION_ALL,
    LogicalOperatorType::UNWIND,
    LogicalOperatorType::UNWIND_DEDUPLICATE,
    LogicalOperatorType::USE_DATABASE,
    LogicalOperatorType::USE_GRAPH,
};

namespace detail {

// Every preset explicitly names all 10 fields so no field is implicitly value-initialized.
inline constexpr StaticOperatorTraits ROW_PRESERVING{
    .sideEffect = SideEffectClass::PURE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::EXACT_ONE,
    .orderPreservation = OrderPreservation::PRESERVES_ORDER,
    .nullSupply = NullSupplyBehavior::NEVER_NULLS,
    .pipelineBehavior = PipelineBehavior::STREAMING,
    .limitAction = LimitPushDownAction::PASS_THROUGH_CHILD_0,
    .orderByAction = OrderByPushDownAction::PASS_THROUGH_CHILD_0,
    .filterAction = FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE,
    .boolFoldingAction = BoolFoldingAction::PASS_THROUGH_CHILD_0,
};

inline constexpr StaticOperatorTraits ROW_FILTERING{
    .sideEffect = SideEffectClass::PURE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::AT_MOST_ONE,
    .orderPreservation = OrderPreservation::PRESERVES_ORDER,
    .nullSupply = NullSupplyBehavior::NEVER_NULLS,
    .pipelineBehavior = PipelineBehavior::STREAMING,
    .limitAction = LimitPushDownAction::STOP,
    .orderByAction = OrderByPushDownAction::PASS_THROUGH_CHILD_0,
    .filterAction = FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE,
    .boolFoldingAction = BoolFoldingAction::PASS_THROUGH_CHILD_0,
};

inline constexpr StaticOperatorTraits BLOCKING_OP{
    .sideEffect = SideEffectClass::PURE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::GLOBAL,
    .orderPreservation = OrderPreservation::BREAKS_ORDER,
    .nullSupply = NullSupplyBehavior::NEVER_NULLS,
    .pipelineBehavior = PipelineBehavior::PIPELINE_BREAKER,
    .limitAction = LimitPushDownAction::STOP,
    .orderByAction = OrderByPushDownAction::STOP,
    .filterAction = FilterPushDownAction::STOP,
    .boolFoldingAction = BoolFoldingAction::STOP,
};

inline constexpr StaticOperatorTraits EXPANDING_OP{
    .sideEffect = SideEffectClass::PURE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::ZERO_OR_MORE,
    .orderPreservation = OrderPreservation::BREAKS_ORDER,
    .nullSupply = NullSupplyBehavior::NEVER_NULLS,
    .pipelineBehavior = PipelineBehavior::STREAMING,
    .limitAction = LimitPushDownAction::STOP,
    .orderByAction = OrderByPushDownAction::STOP,
    .filterAction = FilterPushDownAction::STOP,
    .boolFoldingAction = BoolFoldingAction::PASS_THROUGH_CHILD_0,
};

inline constexpr StaticOperatorTraits READ_LEAF{
    .sideEffect = SideEffectClass::PURE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::GLOBAL,
    .orderPreservation = OrderPreservation::NONE,
    .nullSupply = NullSupplyBehavior::NEVER_NULLS,
    .pipelineBehavior = PipelineBehavior::LEAF_OR_SINK,
    .limitAction = LimitPushDownAction::STOP,
    .orderByAction = OrderByPushDownAction::STOP,
    .filterAction = FilterPushDownAction::STOP,
    .boolFoldingAction = BoolFoldingAction::STOP,
};

inline constexpr StaticOperatorTraits DATA_WRITE_OP{
    .sideEffect = SideEffectClass::DATA_WRITE,
    .dynamicKind = DynamicSemanticsKind::NONE,
    .child0Cardinality = RowCardinalityEffect::GLOBAL,
    .orderPreservation = OrderPreservation::NONE,
    .nullSupply = NullSupplyBehavior::MAY_NULL_ANY,
    .pipelineBehavior = PipelineBehavior::LEAF_OR_SINK,
    .limitAction = LimitPushDownAction::STOP,
    .orderByAction = OrderByPushDownAction::STOP,
    .filterAction = FilterPushDownAction::STOP,
    .boolFoldingAction = BoolFoldingAction::STOP,
};

inline constexpr StaticOperatorTraits META_OR_IO_OP =
    DATA_WRITE_OP.with(SideEffectClass::META_OR_IO);

} // namespace detail

// Authoritative exhaustive trait table for every LogicalOperatorType.
// Intentionally has NO `default:` label: -Wswitch turns any unclassified new operator into a
// compile error (see #935).
constexpr StaticOperatorTraits getStaticOperatorTraits(LogicalOperatorType type) {
    using namespace detail;
    switch (type) {
    // ---- Unary transparent / pass-through operators ----
    case LogicalOperatorType::PROJECTION:
    case LogicalOperatorType::SEMI_MASKER:
    case LogicalOperatorType::FLATTEN:
        return ROW_PRESERVING;
    case LogicalOperatorType::EXPLAIN:
        return ROW_PRESERVING.with(NullSupplyBehavior::MAY_NULL_ANY).with(BoolFoldingAction::STOP);
    case LogicalOperatorType::NOOP:
        return ROW_PRESERVING.with(NullSupplyBehavior::MAY_NULL_ANY);
    case LogicalOperatorType::MULTIPLICITY_REDUCER:
        return ROW_PRESERVING.with(RowCardinalityEffect::AT_LEAST_ONE);
    case LogicalOperatorType::PATH_PROPERTY_PROBE:
        return ROW_PRESERVING.with(OrderPreservation::BREAKS_ORDER)
            .with(OrderByPushDownAction::STOP)
            .with(FilterPushDownAction::STOP);

    // ---- Row-filtering / row-limiting operators ----
    case LogicalOperatorType::FILTER:
        return ROW_FILTERING.with(FilterPushDownAction::ABSORB_FILTER)
            .with(BoolFoldingAction::FOLD_FILTER);
    case LogicalOperatorType::NODE_LABEL_FILTER:
        return ROW_FILTERING;
    case LogicalOperatorType::LIMIT:
        return ROW_FILTERING.with(LimitPushDownAction::COMBINE_LIMIT)
            .with(OrderByPushDownAction::STOP)
            .with(FilterPushDownAction::STOP);
    // A QUERY_PRIMARY_KEY_LOOKUP with keepUnmatched keeps the rows without a match, with their
    // node ID and NULL properties, so it still binds no variable to NULL.
    case LogicalOperatorType::INDEX_LOOK_UP:
    case LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP:
        return ROW_FILTERING.with(OrderByPushDownAction::STOP).with(FilterPushDownAction::STOP);

    // ---- Blocking / global / deduplicating / sorting operators ----
    case LogicalOperatorType::DISTINCT:
        return BLOCKING_OP.with(RowCardinalityEffect::AT_MOST_ONE)
            .with(LimitPushDownAction::ABSORB_NATIVE)
            .with(FilterPushDownAction::SPLIT_ON_GROUP_KEYS)
            .with(BoolFoldingAction::PASS_THROUGH_CHILD_0);
    case LogicalOperatorType::UNWIND_DEDUPLICATE:
        return BLOCKING_OP.with(RowCardinalityEffect::AT_MOST_ONE)
            .with(NullSupplyBehavior::MAY_NULL_ANY)
            .with(BoolFoldingAction::PASS_THROUGH_CHILD_0);
    case LogicalOperatorType::ORDER_BY:
        return BLOCKING_OP.with(DynamicSemanticsKind::ORDER_BY)
            .with(OrderPreservation::PRODUCES_ORDER)
            .with(LimitPushDownAction::ABSORB_NATIVE)
            .with(OrderByPushDownAction::COMBINE_ORDER_BY)
            .with(FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE)
            .with(BoolFoldingAction::PASS_THROUGH_CHILD_0);
    case LogicalOperatorType::AGGREGATE:
        return BLOCKING_OP.with(DynamicSemanticsKind::AGGREGATE);
    case LogicalOperatorType::ACCUMULATE:
        // Static nullSupply is conservatively MAY_NULL_ANY for type-only callers;
        // getOperatorNullSupply() / analyzeOperator() refines REGULAR vs OPTIONAL_.
        return BLOCKING_OP.with(DynamicSemanticsKind::ACCUMULATE)
            .with(RowCardinalityEffect::EXACT_ONE)
            .with(NullSupplyBehavior::MAY_NULL_ANY)
            .with(LimitPushDownAction::CAP_AND_PASS_THROUGH_CHILD_0);
    case LogicalOperatorType::UNION_ALL:
        return BLOCKING_OP.with(NullSupplyBehavior::MAY_NULL_ANY)
            .with(LimitPushDownAction::PUSH_TO_ALL_CHILDREN)
            .with(FilterPushDownAction::PUSH_TO_ALL_CHILDREN)
            .with(BoolFoldingAction::COMBINE_UNION);
    case LogicalOperatorType::PARTITIONER:
        return BLOCKING_OP.with(NullSupplyBehavior::MAY_NULL_ANY);

    // ---- Expanding / joining / combining operators ----
    case LogicalOperatorType::EXTEND:
    case LogicalOperatorType::PACKED_EXTEND:
        return EXPANDING_OP.with(FilterPushDownAction::ABSORB_ZONE_MAP_AND_PASS);
    case LogicalOperatorType::RECURSIVE_EXTEND:
        return EXPANDING_OP.with(LimitPushDownAction::ABSORB_NATIVE).with(BoolFoldingAction::STOP);
    case LogicalOperatorType::INTERSECT:
        return EXPANDING_OP.with(BoolFoldingAction::COMBINE_INTERSECT);
    case LogicalOperatorType::UNWIND:
        return EXPANDING_OP.with(NullSupplyBehavior::MAY_NULL_ANY);
    case LogicalOperatorType::HASH_JOIN:
        return EXPANDING_OP.with(DynamicSemanticsKind::HASH_JOIN)
            .with(NullSupplyBehavior::MAY_NULL_ANY)
            .with(FilterPushDownAction::SPLIT_BY_JOIN_TYPE)
            .with(BoolFoldingAction::COMBINE_JOIN);
    case LogicalOperatorType::CROSS_PRODUCT:
        return EXPANDING_OP.with(DynamicSemanticsKind::CROSS_PRODUCT)
            .with(RowCardinalityEffect::GLOBAL)
            .with(LimitPushDownAction::PUSH_TO_ALL_CHILDREN)
            .with(FilterPushDownAction::SPLIT_BY_JOIN_TYPE)
            .with(BoolFoldingAction::COMBINE_JOIN);

    // ---- Leaf scans and specialized read operators ----
    case LogicalOperatorType::SCAN_NODE_TABLE:
        return READ_LEAF.with(DynamicSemanticsKind::SCAN_NODE_TABLE)
            .with(FilterPushDownAction::ABSORB_LEAF);
    case LogicalOperatorType::TABLE_FUNCTION_CALL:
        return READ_LEAF.with(DynamicSemanticsKind::TABLE_FUNCTION_CALL)
            .with(NullSupplyBehavior::MAY_NULL_ANY);
    case LogicalOperatorType::EXPRESSIONS_SCAN:
    case LogicalOperatorType::DUMMY_SINK:
        return READ_LEAF.with(NullSupplyBehavior::MAY_NULL_ANY);
    case LogicalOperatorType::EMPTY_RESULT:
        return READ_LEAF.with(BoolFoldingAction::EMPTY_RESULT);
    case LogicalOperatorType::DUMMY_SCAN:
    case LogicalOperatorType::COUNT_REL_TABLE:
    case LogicalOperatorType::COUNT_EXTEND_CHAIN:
    case LogicalOperatorType::COUNT_ANTI_EDGE_CHAIN:
    case LogicalOperatorType::REACHABLE_COUNT:
    case LogicalOperatorType::GROUPED_REACHABLE_COUNT:
    case LogicalOperatorType::REL_DEGREE_TABLE:
        return READ_LEAF;

    // ---- Data-writing DML operators ----
    case LogicalOperatorType::INSERT:
    case LogicalOperatorType::DELETE:
    case LogicalOperatorType::SET_PROPERTY:
    case LogicalOperatorType::MERGE:
    case LogicalOperatorType::COPY_FROM:
        return DATA_WRITE_OP;

    // ---- DDL / I/O / session / metadata operators ----
    case LogicalOperatorType::ALTER:
    case LogicalOperatorType::ANALYZE:
    case LogicalOperatorType::ATTACH_DATABASE:
    case LogicalOperatorType::COPY_TO:
    case LogicalOperatorType::CREATE_CONSTRAINT:
    case LogicalOperatorType::CREATE_GRAPH:
    case LogicalOperatorType::CREATE_INDEX:
    case LogicalOperatorType::CREATE_MACRO:
    case LogicalOperatorType::CREATE_SEQUENCE:
    case LogicalOperatorType::CREATE_TABLE:
    case LogicalOperatorType::CREATE_TYPE:
    case LogicalOperatorType::DETACH_DATABASE:
    case LogicalOperatorType::DROP:
    case LogicalOperatorType::DROP_CONSTRAINT:
    case LogicalOperatorType::EXPORT_DATABASE:
    case LogicalOperatorType::EXTENSION:
    case LogicalOperatorType::EXTENSION_CLAUSE:
    case LogicalOperatorType::IMPORT_DATABASE:
    case LogicalOperatorType::STANDALONE_CALL:
    case LogicalOperatorType::TRANSACTION:
    case LogicalOperatorType::USE_DATABASE:
    case LogicalOperatorType::USE_GRAPH:
        return META_OR_IO_OP;
    }
    // Unreachable for valid enumerators; kept outside switch so -Wswitch enforces exhaustiveness.
    return META_OR_IO_OP;
}

#pragma pop_macro("DELETE")

// Exhaustive join-type helpers (no default: so adding a new JoinType fails to compile).
constexpr bool joinNullsBuildOnlyColumns(common::JoinType joinType) {
    switch (joinType) {
    case common::JoinType::INNER:
    case common::JoinType::MARK:
    case common::JoinType::COUNT:
        return false;
    case common::JoinType::LEFT:
        return true;
    }
    return true;
}

constexpr RowCardinalityEffect joinProbeCardinalityEffect(common::JoinType joinType) {
    switch (joinType) {
    case common::JoinType::MARK:
    case common::JoinType::COUNT:
        return RowCardinalityEffect::EXACT_ONE;
    case common::JoinType::LEFT:
        return RowCardinalityEffect::AT_LEAST_ONE;
    case common::JoinType::INNER:
        return RowCardinalityEffect::ZERO_OR_MORE;
    }
    return RowCardinalityEffect::ZERO_OR_MORE;
}

// Exhaustive accumulate-type helper (no default: so adding a new AccumulateType fails to compile).
constexpr bool isOptionalAccumulate(common::AccumulateType accumulateType) {
    switch (accumulateType) {
    case common::AccumulateType::REGULAR:
        return false;
    case common::AccumulateType::OPTIONAL_:
        return true;
    }
    return true;
}

// O(1) null-supply classification for a single operator node (never recurses into subtrees or
// triggers 1:1 join analysis). subtreeCanSupplyNulls and keyCanBeNull derive from it, each with
// one named exception in operator_properties.cpp.
LBUG_API NullSupplyBehavior getOperatorNullSupply(const LogicalOperator& op);

// Resolves full instance-aware semantics for a concrete LogicalOperator.
LBUG_API OperatorSemantics analyzeOperator(const LogicalOperator& op);

// True if `op` or any descendant has SideEffectClass != PURE.
LBUG_API bool subtreeHasSideEffects(const LogicalOperator& op);

// True if `op` or any descendant is not NEVER_NULLS, or is a MARK join or a MERGE's marked LEFT
// join or marked OPTIONAL accumulate.
LBUG_API bool subtreeCanSupplyNulls(const LogicalOperator& op);

// True if `key` may evaluate to NULL at the output of `op` due to an optional join, optional
// cross product, or optional accumulate: a build-only key under MAY_NULL_BUILD_ONLY, or a key of
// the child of an OPTIONAL accumulate, the only MAY_NULL_ANY operator that counts here.
LBUG_API bool keyCanBeNull(const LogicalOperator& op, const binder::Expression& key);

// True when `buildRoot` is an unfiltered, full-table node scan (optionally wrapped in EXACT_ONE
// operators) producing each internal ID of `joinKey` exactly once.
LBUG_API bool isUnfilteredUniqueNodeBuild(const LogicalOperator& buildRoot,
    const binder::Expression& joinKey);

// True when `join` is an INNER join guaranteed to match every probe row with exactly 1 build row
// (either via an unfiltered full-table node build, or via a filtered unique build whose
// BUILD_TO_PROBE semi-mask restricts the probe's RECURSIVE_EXTEND on the join key).
LBUG_API bool isGuaranteedOneToOneInnerJoin(const LogicalHashJoin& join);

// True when `op` is a linear chain of non-duplicating unary operators ending at a unique node scan
// (replaces JoinNodeIDUniquenessAnalyzer and RemoveUnnecessaryDistinctOptimizer's helper).
// When `requiredNodeID` is null (e.g. DISTINCT elimination), stops at QUERY_PRIMARY_KEY_LOOKUP
// because a lookup can bind a new node from a repeating key; when non-null, verifies the scan's
// node ID matches `*requiredNodeID`.
LBUG_API bool isUniqueKeyPreservingSubtree(const LogicalOperator& op,
    const binder::Expression* requiredNodeID = nullptr);

// True when `op` is a linear chain of non-duplicating unary operators above a DISTINCT or
// AGGREGATE keyed solely on `nodeID` (plus any of that node's own properties), so each bound
// node is yielded at most once.
LBUG_API bool isGroupedUniquelyOnNode(const LogicalOperator& op,
    const binder::PropertyExpression& nodeID);

} // namespace planner
} // namespace lbug
