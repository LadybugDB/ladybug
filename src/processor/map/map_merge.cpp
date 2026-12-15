#include "binder/expression/node_rel_expression.h"
#include "catalog/catalog.h"
#include "main/attached_database.h"
#include "planner/operator/persistent/logical_merge.h"
#include "processor/operator/persistent/merge.h"
#include "processor/plan_mapper.h"
#include <processor/expression_mapper.h>

using namespace lbug::planner;

namespace lbug {
namespace processor {

static FactorizedTableSchema getFactorizedTableSchema(const binder::expression_vector& keys,
    uint64_t numNodeInsertExecutors, uint64_t numRelInsertExecutors) {
    auto tableSchema = FactorizedTableSchema();
    auto isUnFlat = false;
    auto groupID = 0u;
    for (auto& key : keys) {
        auto size = common::LogicalTypeUtils::getRowLayoutSize(key->dataType);
        tableSchema.appendColumn(ColumnSchema(isUnFlat, groupID, size));
    }
    auto numNodeIDFields = numNodeInsertExecutors + numRelInsertExecutors;
    for (auto i = 0u; i < numNodeIDFields; i++) {
        tableSchema.appendColumn(ColumnSchema(isUnFlat, groupID, sizeof(common::nodeID_t)));
    }
    tableSchema.appendColumn(ColumnSchema(isUnFlat, groupID, sizeof(common::hash_t)));
    return tableSchema;
}

std::unique_ptr<PhysicalOperator> PlanMapper::mapMerge(const LogicalOperator* logicalOperator) {
    auto& logicalMerge = logicalOperator->constCast<LogicalMerge>();
    auto findMergeExtDB = [&]() -> main::AttachedDatabase* {
        for (const auto& info : logicalMerge.getInsertNodeInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        for (const auto& info : logicalMerge.getInsertRelInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        for (const auto& info : logicalMerge.getOnCreateSetNodeInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        for (const auto& info : logicalMerge.getOnCreateSetRelInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        for (const auto& info : logicalMerge.getOnMatchSetNodeInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        for (const auto& info : logicalMerge.getOnMatchSetRelInfos()) {
            if (auto* db = tryGetExtensionAttachedDB(
                    info.pattern->constCast<binder::NodeOrRelExpression>())) {
                return db;
            }
        }
        return nullptr;
    };
    if (auto* extAttachedDB = findMergeExtDB(); extAttachedDB != nullptr) {
        auto prevOperator = mapOperator(logicalMerge.getChild(0).get());
        return extAttachedDB->getCatalog()->planMerge(*this, logicalMerge, std::move(prevOperator));
    }
    auto outSchema = logicalMerge.getSchema();
    auto childOp = logicalMerge.getChild(0).get();
    auto inSchema = childOp->getSchema();
    auto prevOperator = mapOperator(childOp);
    auto existenceMarkPos = getDataPos(*logicalMerge.getExistenceMark(), *inSchema);
    std::vector<NodeInsertExecutor> nodeInsertExecutors;
    for (auto& info : logicalMerge.getInsertNodeInfos()) {
        nodeInsertExecutors.push_back(getNodeInsertExecutor(&info, *inSchema, *outSchema));
    }
    std::vector<RelInsertExecutor> relInsertExecutors;
    for (auto& info : logicalMerge.getInsertRelInfos()) {
        relInsertExecutors.push_back(getRelInsertExecutor(&info, *inSchema, *outSchema));
    }
    std::vector<std::unique_ptr<NodeSetExecutor>> onCreateNodeSetExecutors;
    for (auto& info : logicalMerge.getOnCreateSetNodeInfos()) {
        onCreateNodeSetExecutors.push_back(getNodeSetExecutor(info, *inSchema));
    }
    std::vector<std::unique_ptr<RelSetExecutor>> onCreateRelSetExecutors;
    for (auto& info : logicalMerge.getOnCreateSetRelInfos()) {
        onCreateRelSetExecutors.push_back(getRelSetExecutor(info, *inSchema));
    }
    std::vector<std::unique_ptr<NodeSetExecutor>> onMatchNodeSetExecutors;
    for (auto& info : logicalMerge.getOnMatchSetNodeInfos()) {
        onMatchNodeSetExecutors.push_back(getNodeSetExecutor(info, *inSchema));
    }
    std::vector<std::unique_ptr<RelSetExecutor>> onMatchRelSetExecutors;
    for (auto& info : logicalMerge.getOnMatchSetRelInfos()) {
        onMatchRelSetExecutors.push_back(getRelSetExecutor(info, *inSchema));
    }
    binder::expression_vector expressions;
    for (auto& info : logicalMerge.getInsertNodeInfos()) {
        for (auto& expr : info.columnExprs) {
            expressions.push_back(expr);
        }
    }
    for (auto& info : logicalMerge.getInsertRelInfos()) {
        for (auto& expr : info.columnExprs) {
            expressions.push_back(expr);
        }
    }
    std::vector<binder::expression_pair> onCreateOperation;
    for (auto& info : logicalMerge.getOnCreateSetRelInfos()) {
        onCreateOperation.emplace_back(info.column, info.columnData);
    }
    for (auto& info : logicalMerge.getOnCreateSetNodeInfos()) {
        onCreateOperation.emplace_back(info.column, info.columnData);
    }
    std::vector<binder::expression_pair> onMatchOperation;
    for (auto& info : logicalMerge.getOnMatchSetRelInfos()) {
        onMatchOperation.emplace_back(info.column, info.columnData);
    }
    for (auto& info : logicalMerge.getOnMatchSetNodeInfos()) {
        onMatchOperation.emplace_back(info.column, info.columnData);
    }
    auto printInfo =
        std::make_unique<MergePrintInfo>(expressions, onCreateOperation, onMatchOperation);
    std::vector<std::unique_ptr<evaluator::ExpressionEvaluator>> keyEvaluators;
    auto expressionMapper = ExpressionMapper(inSchema);
    for (auto& key : logicalMerge.getKeys()) {
        keyEvaluators.push_back(expressionMapper.getEvaluator(key));
    }

    auto suppressDuplicateCreatedOutput = logicalMerge.suppressesDuplicateCreatedOutput();
    // UnwindDedupOptimizer drops repeated rows under a node MERGE only when MERGE suppresses them.
    DASSERT(
        logicalMerge.getChild(0)->getOperatorType() != LogicalOperatorType::UNWIND_DEDUPLICATE ||
        !logicalMerge.getInsertRelInfos().empty() || suppressDuplicateCreatedOutput);
    MergeInfo mergeInfo{std::move(keyEvaluators),
        getFactorizedTableSchema(logicalMerge.getKeys(), logicalMerge.getInsertNodeInfos().size(),
            logicalMerge.getInsertRelInfos().size()),
        suppressDuplicateCreatedOutput, existenceMarkPos};
    return std::make_unique<Merge>(std::move(nodeInsertExecutors), std::move(relInsertExecutors),
        std::move(onCreateNodeSetExecutors), std::move(onCreateRelSetExecutors),
        std::move(onMatchNodeSetExecutors), std::move(onMatchRelSetExecutors),
        getStoragePropertyRefreshInfos(logicalOperator, *inSchema),
        getPathPropertyRefreshInfos(*inSchema), getOrCreateDirtyColumnTracker(),
        std::move(mergeInfo), std::move(prevOperator), getOperatorID(), std::move(printInfo));
}

} // namespace processor
} // namespace lbug
