#include "planner/operator/operator_properties.h"

#include "binder/expression/property_expression.h"
#include "common/types/types.h"
#include "planner/operator/logical_accumulate.h"
#include "planner/operator/logical_aggregate.h"
#include "planner/operator/logical_cross_product.h"
#include "planner/operator/logical_distinct.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_order_by.h"
#include "planner/operator/logical_table_function_call.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "planner/operator/sip/logical_semi_masker.h"

using namespace lbug::binder;
using namespace lbug::common;

namespace lbug {
namespace planner {

namespace {

// Returns whether a scan node table has no row-dropping predicates or index restrictions.
bool isUnfilteredFullNodeScan(const LogicalScanNodeTable& scan) {
    switch (scan.getScanType()) {
    case LogicalScanNodeTableType::SCAN:
        break;
    case LogicalScanNodeTableType::PRIMARY_KEY_SCAN:
    case LogicalScanNodeTableType::SECONDARY_INDEX_SCAN:
        return false;
    }
    for (const auto& predSet : scan.getPropertyPredicates()) {
        if (!predSet.isEmpty()) {
            return false;
        }
    }
    return true;
}

// Walks down child 0 of a probe subtree to locate a direct RECURSIVE_EXTEND (behind
// PATH_PROPERTY_PROBE and any transparent unary wrappers or inner joins on the same path).
const LogicalOperator* findDirectRecursiveExtend(const LogicalOperator* op) {
    const LogicalOperator* cur = op;
    while (cur != nullptr) {
        switch (cur->getOperatorType()) {
        case LogicalOperatorType::RECURSIVE_EXTEND:
            return cur;
        case LogicalOperatorType::PATH_PROPERTY_PROBE:
        case LogicalOperatorType::PROJECTION:
        case LogicalOperatorType::FLATTEN:
        case LogicalOperatorType::NOOP:
        case LogicalOperatorType::SEMI_MASKER:
        case LogicalOperatorType::HASH_JOIN:
            if (cur->getNumChildren() == 0) {
                return nullptr;
            }
            cur = cur->getChild(0).get();
            break;
        default:
            return nullptr;
        }
    }
    return nullptr;
}

// True when `buildRoot` carries a BUILD_TO_PROBE SEMI_MASKER on `buildKey` that masks
// `recExtend`'s input or output nodes. Since PathsOutputWriter checks the output mask before
// incrementing LimitCounter and RecursiveExtend only starts from masked input nodes, every row
// emitted by `recExtend` is guaranteed to match a key present in the unique build side.
bool buildMasksRecursiveExtendOnKey(const LogicalOperator& buildRoot,
    const LogicalOperator* recExtend, const Expression& buildKey) {
    const LogicalOperator* cur = &buildRoot;
    while (cur != nullptr && cur->getOperatorType() == LogicalOperatorType::SEMI_MASKER) {
        const auto& masker = cur->constCast<LogicalSemiMasker>();
        const auto targetType = masker.getTargetType();
        if ((targetType == SemiMaskTargetType::RECURSIVE_EXTEND_INPUT_NODE ||
                targetType == SemiMaskTargetType::RECURSIVE_EXTEND_OUTPUT_NODE) &&
            masker.getKey()->getUniqueName() == buildKey.getUniqueName()) {
            for (const auto* target : masker.getTargetOperators()) {
                if (target == recExtend) {
                    return true;
                }
            }
        }
        cur = cur->getNumChildren() == 1 ? cur->getChild(0).get() : nullptr;
    }
    return false;
}

// True when `op` is a unary operator that preserves row uniqueness from child 0 on a
// multiplicity-1 linear chain (used by both isUniqueKeyPreservingSubtree and
// isGroupedUniquelyOnNode).
bool preservesUnaryRowUniqueness(const LogicalOperator& op) {
    // Only unary operators can form a linear uniqueness-preserving chain. Checking this before
    // trait lookup also avoids running 1:1 join analysis on binary joins during planning.
    if (op.getNumChildren() != 1) {
        return false;
    }
    const auto type = op.getOperatorType();
    // MULTIPLICITY_REDUCER is AT_LEAST_ONE in general, but on a linear chain above a unique
    // source (multiplicity 1), it cannot introduce duplicates.
    if (type == LogicalOperatorType::MULTIPLICITY_REDUCER) {
        return true;
    }
    switch (analyzeOperator(op).child0Cardinality) {
    case RowCardinalityEffect::EXACT_ONE:
    case RowCardinalityEffect::AT_MOST_ONE:
        return true;
    case RowCardinalityEffect::AT_LEAST_ONE:
    case RowCardinalityEffect::ZERO_OR_MORE:
    case RowCardinalityEffect::GLOBAL:
        return false;
    }
    return false;
}

} // namespace

NullSupplyBehavior getOperatorNullSupply(const LogicalOperator& op) {
    const auto traits = getStaticOperatorTraits(op.getOperatorType());
    // Exhaustive over DynamicSemanticsKind (no default: label). O(1) — never recurses.
    switch (traits.dynamicKind) {
    case DynamicSemanticsKind::HASH_JOIN: {
        const auto& join = op.constCast<LogicalHashJoin>();
        return (joinNullsBuildOnlyColumns(join.getJoinType()) && !join.hasMark()) ?
                   NullSupplyBehavior::MAY_NULL_BUILD_ONLY :
                   NullSupplyBehavior::NEVER_NULLS;
    }
    case DynamicSemanticsKind::CROSS_PRODUCT: {
        const auto& cp = op.constCast<LogicalCrossProduct>();
        return (isOptionalAccumulate(cp.getAccumulateType()) && !cp.hasMark()) ?
                   NullSupplyBehavior::MAY_NULL_BUILD_ONLY :
                   NullSupplyBehavior::NEVER_NULLS;
    }
    case DynamicSemanticsKind::ACCUMULATE: {
        const auto& acc = op.constCast<LogicalAccumulate>();
        return (isOptionalAccumulate(acc.getAccumulateType()) && !acc.hasMark()) ?
                   NullSupplyBehavior::MAY_NULL_ANY :
                   NullSupplyBehavior::NEVER_NULLS;
    }
    case DynamicSemanticsKind::NONE:
    case DynamicSemanticsKind::ORDER_BY:
    case DynamicSemanticsKind::AGGREGATE:
    case DynamicSemanticsKind::TABLE_FUNCTION_CALL:
    case DynamicSemanticsKind::SCAN_NODE_TABLE:
        return traits.nullSupply;
    }
    return traits.nullSupply;
}

namespace {

// Exception for subtreeCanSupplyNulls: these NEVER_NULLS operators still count as supplying NULLs.
// The set is kept as it is, not derived from a rule. A MERGE's marked LEFT join and marked
// OPTIONAL accumulate count, its marked OPTIONAL cross product does not, although all three pad
// unmatched rows with NULL until the MERGE above fills those columns. A MARK join pads nothing;
// counting it only makes callers more conservative.
bool countsAsNullSupplyInSubtree(const LogicalOperator& op) {
    switch (getStaticOperatorTraits(op.getOperatorType()).dynamicKind) {
    case DynamicSemanticsKind::HASH_JOIN: {
        const auto& join = op.constCast<LogicalHashJoin>();
        return join.getJoinType() == JoinType::MARK ||
               (join.getJoinType() == JoinType::LEFT && join.hasMark());
    }
    case DynamicSemanticsKind::ACCUMULATE: {
        const auto& acc = op.constCast<LogicalAccumulate>();
        return isOptionalAccumulate(acc.getAccumulateType()) && acc.hasMark();
    }
    case DynamicSemanticsKind::NONE:
    case DynamicSemanticsKind::CROSS_PRODUCT:
    case DynamicSemanticsKind::ORDER_BY:
    case DynamicSemanticsKind::AGGREGATE:
    case DynamicSemanticsKind::TABLE_FUNCTION_CALL:
    case DynamicSemanticsKind::SCAN_NODE_TABLE:
        return false;
    }
    return false;
}

// Exception for keyCanBeNull: of the MAY_NULL_ANY operators, it counts only an accumulate. This
// keeps the answers keyCanBeNull has always given; it is not a proof that no other MAY_NULL_ANY
// operator can make a key NULL.
bool nullsReachKeys(const LogicalOperator& op) {
    return op.getOperatorType() == LogicalOperatorType::ACCUMULATE;
}

} // namespace

bool isUnfilteredUniqueNodeBuild(const LogicalOperator& buildRoot, const Expression& joinKey) {
    const LogicalOperator* current = &buildRoot;
    while (current != nullptr) {
        if (current->getOperatorType() == LogicalOperatorType::SCAN_NODE_TABLE) {
            const auto& scan = current->constCast<LogicalScanNodeTable>();
            return isUnfilteredFullNodeScan(scan) && *scan.getNodeID() == joinKey;
        }
        const auto traits = getStaticOperatorTraits(current->getOperatorType());
        if (traits.dynamicKind != DynamicSemanticsKind::NONE ||
            traits.child0Cardinality != RowCardinalityEffect::EXACT_ONE ||
            current->getNumChildren() != 1) {
            return false;
        }
        current = current->getChild(0).get();
    }
    return false;
}

bool keyCanBeNull(const LogicalOperator& op, const Expression& key) {
    // Uses O(1) getOperatorNullSupply() rather than analyzeOperator() to avoid quadratic/
    // exponential nested walks on deep INNER join chains.
    switch (getOperatorNullSupply(op)) {
    case NullSupplyBehavior::NEVER_NULLS:
        break;
    case NullSupplyBehavior::MAY_NULL_BUILD_ONLY: {
        // Build-only columns from an unmarked LEFT join or OPTIONAL cross product can be NULL.
        if (op.getNumChildren() >= 2 && !op.getChild(0)->getSchema()->isExpressionInScope(key) &&
            op.getChild(1)->getSchema()->isExpressionInScope(key)) {
            return true;
        }
        break;
    }
    case NullSupplyBehavior::MAY_NULL_ANY: {
        if (nullsReachKeys(op) && op.getNumChildren() == 1 &&
            op.getChild(0)->getSchema()->isExpressionInScope(key)) {
            return true;
        }
        break;
    }
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (keyCanBeNull(*op.getChild(i), key)) {
            return true;
        }
    }
    return false;
}

bool isGuaranteedOneToOneInnerJoin(const LogicalHashJoin& join) {
    if (join.getJoinType() != JoinType::INNER) {
        return false;
    }
    const auto& conditions = join.getJoinConditions();
    if (conditions.size() != 1) {
        return false;
    }
    const auto& [probeKey, buildKey] = conditions[0];
    if (probeKey->expressionType != ExpressionType::PROPERTY ||
        buildKey->expressionType != ExpressionType::PROPERTY) {
        return false;
    }
    const auto& probeProp = probeKey->constCast<PropertyExpression>();
    const auto& buildProp = buildKey->constCast<PropertyExpression>();
    if (!probeProp.isInternalID() || !buildProp.isInternalID() ||
        probeProp.getUniqueName() != buildProp.getUniqueName()) {
        return false;
    }
    const auto& buildRoot = *join.getChild(1);
    const bool buildGuaranteesMatch = [&]() {
        if (isUnfilteredUniqueNodeBuild(buildRoot, *buildKey)) {
            return true;
        }
        // A filtered unique node build (e.g. PK scan or FILTER -> SCAN) still guarantees a 1:1
        // match once HashJoinSIPOptimizer installs a BUILD_TO_PROBE semi-mask on the probe's
        // RECURSIVE_EXTEND for this join key. Without that mask (e.g. enable_semi_mask=false),
        // pushing a limit could drop all surviving rows and must be rejected.
        if (join.getSIPInfo().direction == SIPDirection::BUILD_TO_PROBE &&
            isUniqueKeyPreservingSubtree(buildRoot, buildKey.get())) {
            if (const auto* recExtend = findDirectRecursiveExtend(join.getChild(0).get());
                recExtend != nullptr &&
                buildMasksRecursiveExtendOnKey(buildRoot, recExtend, *buildKey)) {
                return true;
            }
        }
        return false;
    }();
    if (!buildGuaranteesMatch) {
        return false;
    }
    return !keyCanBeNull(*join.getChild(0), *probeKey);
}

OperatorSemantics analyzeOperator(const LogicalOperator& op) {
    const auto type = op.getOperatorType();
    const auto staticTraits = getStaticOperatorTraits(type);
    auto sem = OperatorSemantics::fromStatic(staticTraits);
    // Exhaustive over DynamicSemanticsKind (no default: label).
    switch (staticTraits.dynamicKind) {
    case DynamicSemanticsKind::NONE:
        return sem;
    case DynamicSemanticsKind::HASH_JOIN: {
        const auto& join = op.constCast<LogicalHashJoin>();
        const auto joinType = join.getJoinType();
        sem.child0Cardinality = joinProbeCardinalityEffect(joinType);
        sem.nullSupply = getOperatorNullSupply(op);
        switch (joinType) {
        case JoinType::LEFT:
        case JoinType::MARK:
        case JoinType::COUNT:
            sem.limitAction = LimitPushDownAction::PUSH_TO_PROBE_CHILD;
            break;
        case JoinType::INNER:
            if (isGuaranteedOneToOneInnerJoin(join)) {
                sem.child0Cardinality = RowCardinalityEffect::EXACT_ONE;
                sem.limitAction = LimitPushDownAction::PUSH_TO_PROBE_CHILD;
            } else {
                sem.limitAction = LimitPushDownAction::STOP;
            }
            break;
        }
        return sem;
    }
    case DynamicSemanticsKind::CROSS_PRODUCT: {
        const auto& cp = op.constCast<LogicalCrossProduct>();
        const bool optional = isOptionalAccumulate(cp.getAccumulateType());
        sem.child0Cardinality =
            optional ? RowCardinalityEffect::AT_LEAST_ONE : RowCardinalityEffect::GLOBAL;
        sem.nullSupply = getOperatorNullSupply(op);
        sem.limitAction = LimitPushDownAction::PUSH_TO_ALL_CHILDREN;
        return sem;
    }
    case DynamicSemanticsKind::ACCUMULATE: {
        const auto& acc = op.constCast<LogicalAccumulate>();
        const bool optional = isOptionalAccumulate(acc.getAccumulateType());
        sem.child0Cardinality =
            optional ? RowCardinalityEffect::GLOBAL : RowCardinalityEffect::EXACT_ONE;
        sem.nullSupply = getOperatorNullSupply(op);
        sem.limitAction = LimitPushDownAction::CAP_AND_PASS_THROUGH_CHILD_0;
        sem.filterAction = (!optional && !acc.hasMark()) ?
                               FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE :
                               FilterPushDownAction::STOP;
        sem.boolFoldingAction = (!optional && !acc.hasMark()) ?
                                    BoolFoldingAction::PRESERVE_FACTS_ONLY :
                                    BoolFoldingAction::STOP;
        return sem;
    }
    case DynamicSemanticsKind::ORDER_BY: {
        const auto& orderBy = op.constCast<LogicalOrderBy>();
        const bool hasBound = orderBy.hasLimitNum() || orderBy.hasSkipNum();
        if (hasBound) {
            sem.limitAction = LimitPushDownAction::STOP;
            sem.orderByAction = OrderByPushDownAction::STOP;
            sem.filterAction = FilterPushDownAction::STOP;
        } else {
            sem.limitAction = LimitPushDownAction::ABSORB_NATIVE;
            sem.orderByAction = OrderByPushDownAction::COMBINE_ORDER_BY;
            sem.filterAction = FilterPushDownAction::PASS_THROUGH_IF_EVALUABLE;
        }
        return sem;
    }
    case DynamicSemanticsKind::AGGREGATE: {
        const auto& agg = op.constCast<LogicalAggregate>();
        sem.filterAction =
            agg.hasKeys() ? FilterPushDownAction::SPLIT_ON_GROUP_KEYS : FilterPushDownAction::STOP;
        sem.boolFoldingAction =
            agg.hasKeys() ? BoolFoldingAction::PASS_THROUGH_CHILD_0 : BoolFoldingAction::STOP;
        return sem;
    }
    case DynamicSemanticsKind::TABLE_FUNCTION_CALL: {
        const auto& tfc = op.constCast<LogicalTableFunctionCall>();
        if (tfc.getTableFunc().supportsPushDownFunc()) {
            sem.limitAction = LimitPushDownAction::ABSORB_NATIVE;
            sem.orderByAction = OrderByPushDownAction::ABSORB_NATIVE;
            sem.filterAction = FilterPushDownAction::ABSORB_LEAF;
        } else {
            sem.limitAction = LimitPushDownAction::STOP;
            sem.orderByAction = OrderByPushDownAction::STOP;
            sem.filterAction = FilterPushDownAction::STOP;
        }
        return sem;
    }
    case DynamicSemanticsKind::SCAN_NODE_TABLE: {
        const auto& scan = op.constCast<LogicalScanNodeTable>();
        switch (scan.getScanType()) {
        case LogicalScanNodeTableType::SCAN:
        case LogicalScanNodeTableType::PRIMARY_KEY_SCAN:
        case LogicalScanNodeTableType::SECONDARY_INDEX_SCAN:
            sem.filterAction = FilterPushDownAction::ABSORB_LEAF;
            break;
        }
        return sem;
    }
    }
    return sem;
}

bool subtreeHasSideEffects(const LogicalOperator& op) {
    if (getStaticOperatorTraits(op.getOperatorType()).sideEffect != SideEffectClass::PURE) {
        return true;
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (subtreeHasSideEffects(*op.getChild(i))) {
            return true;
        }
    }
    return false;
}

bool subtreeCanSupplyNulls(const LogicalOperator& op) {
    if (getOperatorNullSupply(op) != NullSupplyBehavior::NEVER_NULLS ||
        countsAsNullSupplyInSubtree(op)) {
        return true;
    }
    for (auto i = 0u; i < op.getNumChildren(); ++i) {
        if (subtreeCanSupplyNulls(*op.getChild(i))) {
            return true;
        }
    }
    return false;
}

bool isUniqueKeyPreservingSubtree(const LogicalOperator& op, const Expression* requiredNodeID) {
    const LogicalOperator* cur = &op;
    while (cur != nullptr) {
        const auto type = cur->getOperatorType();
        if (type == LogicalOperatorType::SCAN_NODE_TABLE) {
            if (requiredNodeID != nullptr) {
                return *cur->constCast<LogicalScanNodeTable>().getNodeID() == *requiredNodeID;
            }
            return true;
        }
        if (type == LogicalOperatorType::INDEX_LOOK_UP && requiredNodeID == nullptr) {
            return true;
        }
        // When `requiredNodeID` is null (DISTINCT elimination), stop at QUERY_PRIMARY_KEY_LOOKUP:
        // a lookup binds a second node from a key expression that can repeat across input rows,
        // even when the underlying scan is unique. When `requiredNodeID` is specified, the scan
        // check at the leaf verifies we're checking the scanned node's own ID.
        if (requiredNodeID == nullptr && type == LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP) {
            return false;
        }
        if (!preservesUnaryRowUniqueness(*cur)) {
            return false;
        }
        cur = cur->getChild(0).get();
    }
    return false;
}

bool isGroupedUniquelyOnNode(const LogicalOperator& op, const PropertyExpression& nodeID) {
    const LogicalOperator* cur = &op;
    while (cur != nullptr) {
        const auto type = cur->getOperatorType();
        if (type == LogicalOperatorType::DISTINCT || type == LogicalOperatorType::AGGREGATE) {
            const auto keys = type == LogicalOperatorType::DISTINCT ?
                                  cur->constCast<LogicalDistinct>().getKeys() :
                                  cur->constCast<LogicalAggregate>().getKeys();
            auto hasNodeID = false;
            for (const auto& key : keys) {
                if (key->expressionType != ExpressionType::PROPERTY ||
                    key->constCast<PropertyExpression>().getVariableName() !=
                        nodeID.getVariableName()) {
                    return false;
                }
                hasNodeID |= key->getUniqueName() == nodeID.getUniqueName();
            }
            return hasNodeID;
        }
        if (!preservesUnaryRowUniqueness(*cur)) {
            return false;
        }
        cur = cur->getChild(0).get();
    }
    return false;
}

} // namespace planner
} // namespace lbug
