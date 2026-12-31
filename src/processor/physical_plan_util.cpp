#include "processor/physical_plan_util.h"

#include "processor/operator/aggregate/hash_aggregate.h"
#include "processor/operator/aggregate/packed_filtered_count.h"
#include "processor/operator/aggregate/simple_aggregate.h"
#include "processor/operator/hash_join/hash_join_build.h"
#include "processor/operator/order_by/order_by.h"
#include "processor/operator/order_by/top_k.h"
#include "processor/operator/recursive_extend.h"
#include "processor/operator/result_collector.h"
#include "processor/operator/table_function_call.h"

namespace lbug {
namespace processor {

OrderPreservationType PhysicalPlanUtil::getOrderPreservation(const PhysicalOperator& op) {
    if (op.isSource()) {
        return op.sourceOrder();
    }
    if (op.getNumChildren() == 0) {
        return op.operatorOrder();
    }
    // FIXED_ORDER short-circuits: if any operator on the path is fixed-order,
    // the result is fixed-order regardless of what comes after.
    const auto childType = getOrderPreservation(*op.getChild(0));
    if (childType == OrderPreservationType::FIXED_ORDER) {
        return childType;
    }
    return op.operatorOrder();
}

// Checks the class as well: some types are shared, e.g. ArrowResultCollector is a RESULT_COLLECTOR.
template<class OPERATOR>
static void releaseIf(PhysicalOperator& op) {
    if (auto* target = dynamic_cast<OPERATOR*>(&op)) {
        target->releaseExecutionState();
    }
}

void PhysicalPlanUtil::releaseExecutionState(PhysicalOperator& op) {
    switch (op.getOperatorType()) {
    case PhysicalOperatorType::AGGREGATE_FINALIZE:
        releaseIf<HashAggregateFinalize>(op);
        releaseIf<SimpleAggregateFinalize>(op);
        break;
    case PhysicalOperatorType::HASH_JOIN_BUILD:
    case PhysicalOperatorType::INTERSECT_BUILD:
        releaseIf<HashJoinBuild>(op);
        break;
    case PhysicalOperatorType::ORDER_BY:
        releaseIf<OrderBy>(op);
        break;
    case PhysicalOperatorType::TOP_K:
        releaseIf<TopK>(op);
        break;
    case PhysicalOperatorType::PACKED_FILTERED_COUNT:
        releaseIf<PackedFilteredCount>(op);
        break;
    case PhysicalOperatorType::RECURSIVE_EXTEND:
        releaseIf<RecursiveExtend>(op);
        break;
    case PhysicalOperatorType::RESULT_COLLECTOR:
        releaseIf<ResultCollector>(op);
        break;
    case PhysicalOperatorType::TABLE_FUNCTION_CALL:
        releaseIf<TableFunctionCall>(op);
        break;
    default:
        break;
    }
    for (auto i = 0u; i < op.getNumChildren(); i++) {
        releaseExecutionState(*op.getChild(i));
    }
}

} // namespace processor
} // namespace lbug