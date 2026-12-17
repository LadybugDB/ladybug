#include "binder/expression/expression_util.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/rel_expression.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/constants.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/persistent/logical_insert.h"
#include "planner/operator/persistent/logical_merge.h"
#include "planner/operator/persistent/logical_set.h"
#include "processor/expression_mapper.h"
#include "processor/operator/persistent/set.h"
#include "processor/plan_mapper.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "storage/table/table.h"
#include "transaction/transaction.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::catalog;
using namespace lbug::planner;
using namespace lbug::evaluator;
using namespace lbug::transaction;
using namespace lbug::storage;

namespace lbug {
namespace processor {

static column_id_t getColumnID(const TableCatalogEntry& entry,
    const PropertyExpression& propertyExpr) {
    auto columnID = INVALID_COLUMN_ID;
    if (propertyExpr.hasProperty(entry.getTableID())) {
        columnID = entry.getColumnID(propertyExpr.getPropertyName());
    }
    return columnID;
}

static NodeTableSetInfo getNodeTableSetInfo(const TableCatalogEntry& entry, const Expression& expr,
    main::ClientContext* clientContext) {
    auto table =
        storage::PartitionStorageRegistry::resolveNodeTableByID(clientContext, entry.getTableID())
            ->ptrCast<NodeTable>();
    auto columnID = getColumnID(entry, expr.constCast<PropertyExpression>());
    return NodeTableSetInfo(table, columnID);
}

static RelTableSetInfo getRelTableSetInfo(const RelGroupCatalogEntry& entry, table_id_t srcTableID,
    table_id_t dstTableID, const Expression& expr, StorageManager* storageManager) {
    auto relEntryInfo = entry.getRelEntryInfo(srcTableID, dstTableID);
    auto table = storageManager->getTable(relEntryInfo->oid)->ptrCast<RelTable>();
    auto columnID = getColumnID(entry, expr.constCast<PropertyExpression>());
    return RelTableSetInfo(table, columnID);
}

std::unique_ptr<NodeSetExecutor> PlanMapper::getNodeSetExecutor(
    const BoundSetPropertyInfo& boundInfo, const Schema& schema) const {
    auto& node = boundInfo.pattern->constCast<NodeExpression>();
    auto nodeIDPos = getDataPos(*node.getInternalID(), schema);
    auto& property = boundInfo.column->constCast<PropertyExpression>();
    auto columnVectorPos = DataPos::getInvalidPos();
    if (schema.isExpressionInScope(property)) {
        columnVectorPos = getDataPos(property, schema);
    }
    auto exprMapper = ExpressionMapper(&schema);
    auto evaluator = exprMapper.getEvaluator(boundInfo.columnData);
    auto setInfo = NodeSetInfo(nodeIDPos, columnVectorPos, std::move(evaluator));
    if (const auto* parent = getPartitionParent(node);
        parent && parent->getPartitionMethod() == BoundPartitionMethod::RANGE_DAY) {
        // MERGE ... ON CREATE SET may update a child first materialized by this very row.
        return std::make_unique<SingleLabelNodeSetExecutor>(std::move(setInfo),
            NodeTableSetInfo(nullptr, parent->getColumnID(property.getPropertyName())));
    }
    if (node.isMultiLabeled()) {
        table_id_map_t<NodeTableSetInfo> tableInfos;
        for (auto entry : node.getEntries()) {
            if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY &&
                entry->ptrCast<NodeTableCatalogEntry>()->isPartitioned()) {
                continue;
            }
            auto tableID = entry->getTableID();
            auto tableInfo = getNodeTableSetInfo(*entry, property, clientContext);
            if (tableInfo.columnID == INVALID_COLUMN_ID) {
                continue;
            }
            tableInfos.insert({tableID, std::move(tableInfo)});
        }
        return std::make_unique<MultiLabelNodeSetExecutor>(std::move(setInfo),
            std::move(tableInfos));
    }
    DASSERT(node.getNumEntries() == 1);
    auto tableInfo = getNodeTableSetInfo(*node.getEntry(0), property, clientContext);
    return std::make_unique<SingleLabelNodeSetExecutor>(std::move(setInfo), std::move(tableInfo));
}

std::unique_ptr<PhysicalOperator> PlanMapper::mapSetProperty(
    const LogicalOperator* logicalOperator) {
    auto set = logicalOperator->constPtrCast<LogicalSetProperty>();
    for (const auto& info : set->getInfos()) {
        if (auto* extAttachedDB =
                tryGetExtensionAttachedDB(info.pattern->constCast<NodeOrRelExpression>());
            extAttachedDB != nullptr) {
            auto prevOperator = mapOperator(logicalOperator->getChild(0).get());
            return extAttachedDB->getCatalog()->planSetProperty(*this, *set,
                std::move(prevOperator));
        }
    }
    switch (set->getTableType()) {
    case TableType::NODE: {
        return mapSetNodeProperty(logicalOperator);
    }
    case TableType::REL: {
        return mapSetRelProperty(logicalOperator);
    }
    default:
        UNREACHABLE_CODE;
    }
}

std::shared_ptr<DirtyColumnTracker> PlanMapper::getOrCreateDirtyColumnTracker() {
    if (!dirtyColumnTracker) {
        dirtyColumnTracker = std::make_shared<DirtyColumnTracker>();
    }
    return dirtyColumnTracker;
}

namespace {
struct RelEndpointIDExprs {
    std::shared_ptr<Expression> srcNodeID;
    std::shared_ptr<Expression> dstNodeID;
};

void collectRelEndpointMap(const LogicalOperator* op,
    std::unordered_map<std::string, RelEndpointIDExprs>& relEndpoints) {
    if (op == nullptr) {
        return;
    }
    switch (op->getOperatorType()) {
    case LogicalOperatorType::EXTEND: {
        auto rel = op->constCast<LogicalExtend>().getRel();
        if (rel != nullptr && !rel->isEmpty()) {
            relEndpoints.emplace(rel->getUniqueName(),
                RelEndpointIDExprs{rel->getSrcNode()->getInternalID(),
                    rel->getDstNode()->getInternalID()});
        }
    } break;
    case LogicalOperatorType::INSERT: {
        for (auto& info : op->constCast<LogicalInsert>().getInfos()) {
            if (info.tableType == TableType::REL) {
                auto& rel = info.pattern->constCast<RelExpression>();
                relEndpoints.emplace(rel.getUniqueName(),
                    RelEndpointIDExprs{rel.getSrcNode()->getInternalID(),
                        rel.getDstNode()->getInternalID()});
            }
        }
    } break;
    case LogicalOperatorType::MERGE: {
        for (auto& info : op->constCast<LogicalMerge>().getInsertRelInfos()) {
            auto& rel = info.pattern->constCast<RelExpression>();
            relEndpoints.emplace(rel.getUniqueName(),
                RelEndpointIDExprs{rel.getSrcNode()->getInternalID(),
                    rel.getDstNode()->getInternalID()});
        }
    } break;
    default:
        break;
    }
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        collectRelEndpointMap(op->getChild(i).get(), relEndpoints);
    }
}
} // namespace

std::vector<StoragePropertyRefreshInfo> PlanMapper::getStoragePropertyRefreshInfos(
    const LogicalOperator* childOp, const Schema& schema) const {
    std::unordered_map<std::string, DataPos> varNameToIDPos;
    for (auto& expr : schema.getExpressionsInScope()) {
        if (expr->expressionType == ExpressionType::PROPERTY) {
            auto& prop = expr->constCast<PropertyExpression>();
            if (prop.isInternalID()) {
                varNameToIDPos.emplace(prop.getVariableName(), getDataPos(*expr, schema));
            }
        }
    }
    std::vector<StoragePropertyRefreshInfo> refreshInfos;
    if (varNameToIDPos.empty()) {
        return refreshInfos;
    }
    std::unordered_map<std::string, RelEndpointIDExprs> relEndpoints;
    collectRelEndpointMap(childOp, relEndpoints);
    auto* catalog = Catalog::Get(*clientContext);
    auto* txn = Transaction::Get(*clientContext);
    auto* sm = StorageManager::Get(*clientContext);
    for (auto& expr : schema.getExpressionsInScope()) {
        if (expr->expressionType != ExpressionType::PROPERTY) {
            continue;
        }
        auto& prop = expr->constCast<PropertyExpression>();
        if (prop.isInternalID()) {
            continue;
        }
        auto idIt = varNameToIDPos.find(prop.getVariableName());
        if (idIt == varNameToIDPos.end()) {
            continue;
        }
        auto propPos = getDataPos(*expr, schema);
        auto relEndIt = relEndpoints.find(prop.getVariableName());
        const bool isRelVar = relEndIt != relEndpoints.end() &&
                              schema.isExpressionInScope(*relEndIt->second.srcNodeID) &&
                              schema.isExpressionInScope(*relEndIt->second.dstNodeID);
        if (isRelVar) {
            auto srcPos = getDataPos(*relEndIt->second.srcNodeID, schema);
            auto dstPos = getDataPos(*relEndIt->second.dstNodeID, schema);
            table_id_map_t<RelTable*> tableIDToRelTable;
            if (prop.isSingleLabel()) {
                auto tableID = prop.getSingleTableID();
                if (!catalog->containsTable(txn, tableID)) {
                    continue;
                }
                auto* entry = catalog->getTableCatalogEntry(txn, tableID);
                if (entry->getType() != CatalogEntryType::REL_GROUP_ENTRY ||
                    !entry->containsProperty(prop.getPropertyName())) {
                    continue;
                }
                auto colID = entry->getColumnID(prop.getPropertyName());
                auto& relGroupEntry = entry->constCast<RelGroupCatalogEntry>();
                for (auto& relEntryInfo : relGroupEntry.getRelEntryInfos()) {
                    if (auto* tbl = sm->getTable(relEntryInfo.oid)) {
                        tableIDToRelTable.emplace(relEntryInfo.oid, tbl->ptrCast<RelTable>());
                    }
                }
                refreshInfos.emplace_back(srcPos, dstPos, idIt->second, propPos, colID,
                    std::move(tableIDToRelTable));
            } else {
                table_id_map_t<column_id_t> tableIDToColumnID;
                for (auto& [tableID, singleInfo] : prop.getInfos()) {
                    if (!singleInfo.exists || !catalog->containsTable(txn, tableID)) {
                        continue;
                    }
                    auto* entry = catalog->getTableCatalogEntry(txn, tableID);
                    if (entry->getType() != CatalogEntryType::REL_GROUP_ENTRY ||
                        !entry->containsProperty(prop.getPropertyName())) {
                        continue;
                    }
                    auto colID = entry->getColumnID(prop.getPropertyName());
                    auto& relGroupEntry = entry->constCast<RelGroupCatalogEntry>();
                    for (auto& relEntryInfo : relGroupEntry.getRelEntryInfos()) {
                        tableIDToColumnID.emplace(relEntryInfo.oid, colID);
                        if (auto* tbl = sm->getTable(relEntryInfo.oid)) {
                            tableIDToRelTable.emplace(relEntryInfo.oid, tbl->ptrCast<RelTable>());
                        }
                    }
                }
                if (!tableIDToColumnID.empty()) {
                    refreshInfos.emplace_back(srcPos, dstPos, idIt->second, propPos,
                        std::move(tableIDToColumnID), std::move(tableIDToRelTable));
                }
            }
            continue;
        }
        // Node property refresh.
        table_id_map_t<NodeTable*> tableIDToNodeTable;
        if (prop.isSingleLabel()) {
            auto tableID = prop.getSingleTableID();
            if (!catalog->containsTable(txn, tableID)) {
                continue;
            }
            auto* entry = catalog->getTableCatalogEntry(txn, tableID);
            if (entry->getType() != CatalogEntryType::NODE_TABLE_ENTRY ||
                !entry->containsProperty(prop.getPropertyName())) {
                continue;
            }
            auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
            if (!nodeEntry->isPartitioned()) {
                if (auto* tbl =
                        PartitionStorageRegistry::resolveNodeTableByID(clientContext, tableID)) {
                    tableIDToNodeTable.emplace(tableID, tbl->ptrCast<NodeTable>());
                }
            }
            refreshInfos.emplace_back(idIt->second, propPos,
                entry->getColumnID(prop.getPropertyName()), std::move(tableIDToNodeTable));
        } else {
            table_id_map_t<column_id_t> tableIDToColumnID;
            for (auto& [tableID, singleInfo] : prop.getInfos()) {
                if (!singleInfo.exists || !catalog->containsTable(txn, tableID)) {
                    continue;
                }
                auto* entry = catalog->getTableCatalogEntry(txn, tableID);
                if (entry->getType() != CatalogEntryType::NODE_TABLE_ENTRY ||
                    !entry->containsProperty(prop.getPropertyName())) {
                    continue;
                }
                auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
                if (nodeEntry->isPartitioned()) {
                    continue;
                }
                tableIDToColumnID.emplace(tableID, entry->getColumnID(prop.getPropertyName()));
                if (auto* tbl =
                        PartitionStorageRegistry::resolveNodeTableByID(clientContext, tableID)) {
                    tableIDToNodeTable.emplace(tableID, tbl->ptrCast<NodeTable>());
                }
            }
            if (!tableIDToColumnID.empty()) {
                refreshInfos.emplace_back(idIt->second, propPos, std::move(tableIDToColumnID),
                    std::move(tableIDToNodeTable));
            }
        }
    }
    return refreshInfos;
}

std::vector<PathPropertyRefreshInfo> PlanMapper::getPathPropertyRefreshInfos(
    const Schema& schema) const {
    std::vector<PathPropertyRefreshInfo> pathRefreshInfos;
    auto* sm = StorageManager::Get(*clientContext);
    for (auto& expr : schema.getExpressionsInScope()) {
        if (!ExpressionUtil::isRecursiveRelPattern(*expr)) {
            continue;
        }
        auto& rel = expr->constCast<RelExpression>();
        auto* recursiveInfo = rel.getRecursiveInfo();
        if (recursiveInfo == nullptr) {
            continue;
        }
        auto pathPos = getDataPos(*expr, schema);
        table_id_map_t<std::vector<PathFieldColumnMapping>> nodeTableFields;
        table_id_map_t<std::vector<PathFieldColumnMapping>> relTableFields;
        table_id_map_t<NodeTable*> tableIDToNodeTable;
        table_id_map_t<RelTable*> tableIDToRelTable;
        const std::string nodesFieldName{InternalKeyword::NODES};
        const auto& nodesListType =
            StructType::getField(rel.getDataType(), nodesFieldName).getType();
        const auto& nodeStructType = ListType::getChildType(nodesListType);
        const auto& nodeFields = StructType::getFields(nodeStructType);
        for (auto* entry : recursiveInfo->node->getEntries()) {
            if (entry->getType() != CatalogEntryType::NODE_TABLE_ENTRY) {
                continue;
            }
            auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
            if (nodeEntry->isPartitioned()) {
                continue;
            }
            auto tableID = entry->getTableID();
            std::vector<PathFieldColumnMapping> mappings;
            for (struct_field_idx_t fIdx = 0; fIdx < nodeFields.size(); ++fIdx) {
                const auto& fieldName = nodeFields[fIdx].getName();
                if (fieldName == InternalKeyword::ID || fieldName == InternalKeyword::LABEL) {
                    continue;
                }
                if (entry->containsProperty(fieldName)) {
                    mappings.push_back({fIdx, entry->getColumnID(fieldName)});
                }
            }
            if (!mappings.empty()) {
                nodeTableFields.emplace(tableID, std::move(mappings));
                if (auto* tbl =
                        PartitionStorageRegistry::resolveNodeTableByID(clientContext, tableID)) {
                    tableIDToNodeTable.emplace(tableID, tbl->ptrCast<NodeTable>());
                }
            }
        }
        const std::string relsFieldName{InternalKeyword::RELS};
        const auto& relsListType = StructType::getField(rel.getDataType(), relsFieldName).getType();
        const auto& relStructType = ListType::getChildType(relsListType);
        const auto& relFields = StructType::getFields(relStructType);
        for (auto* entry : recursiveInfo->rel->getEntries()) {
            if (entry->getType() != CatalogEntryType::REL_GROUP_ENTRY) {
                continue;
            }
            auto& relGroupEntry = entry->constCast<RelGroupCatalogEntry>();
            std::vector<PathFieldColumnMapping> mappings;
            for (struct_field_idx_t fIdx = 0; fIdx < relFields.size(); ++fIdx) {
                const auto& fieldName = relFields[fIdx].getName();
                if (fieldName == InternalKeyword::SRC || fieldName == InternalKeyword::DST ||
                    fieldName == InternalKeyword::ID || fieldName == InternalKeyword::LABEL) {
                    continue;
                }
                if (entry->containsProperty(fieldName)) {
                    mappings.push_back({fIdx, entry->getColumnID(fieldName)});
                }
            }
            if (!mappings.empty()) {
                for (const auto& relEntryInfo : relGroupEntry.getRelEntryInfos()) {
                    relTableFields.emplace(relEntryInfo.oid, mappings);
                    if (auto* tbl = sm->getTable(relEntryInfo.oid)) {
                        tableIDToRelTable.emplace(relEntryInfo.oid, tbl->ptrCast<RelTable>());
                    }
                }
            }
        }
        if (!nodeTableFields.empty() || !relTableFields.empty()) {
            pathRefreshInfos.emplace_back(pathPos, std::move(nodeTableFields),
                std::move(relTableFields), std::move(tableIDToNodeTable),
                std::move(tableIDToRelTable));
        }
    }
    return pathRefreshInfos;
}

std::unique_ptr<PhysicalOperator> PlanMapper::mapSetNodeProperty(
    const LogicalOperator* logicalOperator) {
    auto set = logicalOperator->constPtrCast<LogicalSetProperty>();
    auto childOp = set->getChild(0).get();
    auto inSchema = childOp->getSchema();
    auto prevOperator = mapOperator(childOp);
    std::vector<std::unique_ptr<NodeSetExecutor>> executors;
    for (auto& info : set->getInfos()) {
        executors.push_back(getNodeSetExecutor(info, *inSchema));
    }
    std::vector<binder::expression_pair> expressions;
    for (auto& info : set->getInfos()) {
        expressions.emplace_back(info.column, info.columnData);
    }
    auto printInfo = std::make_unique<SetPropertyPrintInfo>(expressions);
    return std::make_unique<SetNodeProperty>(std::move(executors),
        getStoragePropertyRefreshInfos(childOp, *inSchema), getPathPropertyRefreshInfos(*inSchema),
        getOrCreateDirtyColumnTracker(), std::move(prevOperator), getOperatorID(),
        std::move(printInfo));
}

std::unique_ptr<RelSetExecutor> PlanMapper::getRelSetExecutor(const BoundSetPropertyInfo& boundInfo,
    const Schema& schema) const {
    auto& rel = boundInfo.pattern->constCast<RelExpression>();
    auto srcNodeIDPos = getDataPos(*rel.getSrcNode()->getInternalID(), schema);
    auto dstNodeIDPos = getDataPos(*rel.getDstNode()->getInternalID(), schema);
    auto relIDPos = getDataPos(*rel.getInternalID(), schema);
    auto& property = boundInfo.column->constCast<PropertyExpression>();
    auto columnVectorPos = DataPos::getInvalidPos();
    if (schema.isExpressionInScope(property)) {
        columnVectorPos = getDataPos(property, schema);
    }
    auto exprMapper = ExpressionMapper(&schema);
    auto evaluator = exprMapper.getEvaluator(boundInfo.columnData);
    auto info =
        RelSetInfo(srcNodeIDPos, dstNodeIDPos, relIDPos, columnVectorPos, std::move(evaluator));
    if (rel.isMultiLabeled()) {
        table_id_map_t<RelTableSetInfo> tableInfos;
        for (auto entry : rel.getEntries()) {
            auto& relGroupEntry = entry->constCast<RelGroupCatalogEntry>();
            for (auto& relEntryInfo : relGroupEntry.getRelEntryInfos()) {
                auto srcTableID = relEntryInfo.nodePair.srcTableID;
                auto dstTableID = relEntryInfo.nodePair.dstTableID;
                auto tableInfo = getRelTableSetInfo(relGroupEntry, srcTableID, dstTableID, property,
                    StorageManager::Get(*clientContext));
                if (tableInfo.columnID == INVALID_COLUMN_ID) {
                    continue;
                }
                tableInfos.insert({tableInfo.table->getTableID(), std::move(tableInfo)});
            }
        }
        return std::make_unique<MultiLabelRelSetExecutor>(std::move(info), std::move(tableInfos));
    }
    DASSERT(rel.getNumEntries() == 1);
    auto& relGroupEntry = rel.getEntry(0)->constCast<RelGroupCatalogEntry>();
    auto fromToNodePair = relGroupEntry.getSingleRelEntryInfo().nodePair;
    auto tableInfo = getRelTableSetInfo(relGroupEntry, fromToNodePair.srcTableID,
        fromToNodePair.dstTableID, property, StorageManager::Get(*clientContext));
    return std::make_unique<SingleLabelRelSetExecutor>(std::move(info), std::move(tableInfo));
}

std::unique_ptr<PhysicalOperator> PlanMapper::mapSetRelProperty(
    const LogicalOperator* logicalOperator) {
    auto set = logicalOperator->constPtrCast<LogicalSetProperty>();
    auto childOp = set->getChild(0).get();
    auto inSchema = childOp->getSchema();
    auto prevOperator = mapOperator(childOp);
    std::vector<std::unique_ptr<RelSetExecutor>> executors;
    for (auto& info : set->getInfos()) {
        executors.push_back(getRelSetExecutor(info, *inSchema));
    }
    std::vector<expression_pair> expressions;
    for (auto& info : set->getInfos()) {
        expressions.emplace_back(info.column, info.columnData);
    }
    auto printInfo = std::make_unique<SetPropertyPrintInfo>(expressions);
    return std::make_unique<SetRelProperty>(std::move(executors),
        getStoragePropertyRefreshInfos(childOp, *inSchema), getPathPropertyRefreshInfos(*inSchema),
        getOrCreateDirtyColumnTracker(), std::move(prevOperator), getOperatorID(),
        std::move(printInfo));
}

} // namespace processor
} // namespace lbug
