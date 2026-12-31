#include <typeinfo>

#include "binder/binder.h"
#include "binder/expression/property_expression.h"
#include "binder/expression_binder.h"
#include "catalog/catalog.h"
#include "planner/operator/scan/logical_query_primary_key_lookup.h"
#include "processor/expression_mapper.h"
#include "processor/operator/query_primary_key_lookup.h"
#include "processor/plan_mapper.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"

using namespace lbug::binder;
using namespace lbug::common;
using namespace lbug::planner;

namespace lbug {
namespace processor {

std::unique_ptr<PhysicalOperator> PlanMapper::mapQueryPrimaryKeyLookup(
    const LogicalOperator* logicalOperator) {
    auto& lookup = logicalOperator->constCast<LogicalQueryPrimaryKeyLookup>();
    auto child = logicalOperator->getChild(0).get();
    auto outSchema = lookup.getSchema();
    auto storageManager = storage::StorageManager::Get(*clientContext);
    auto catalog = catalog::Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto binder = Binder(clientContext);
    auto expressionBinder = ExpressionBinder(&binder, clientContext);

    auto nodeIDPos = getDataPos(*lookup.getNodeID(), *outSchema);
    std::vector<DataPos> outVectorsPos;
    for (auto& expression : lookup.getProperties()) {
        outVectorsPos.emplace_back(getDataPos(*expression, *outSchema));
    }
    auto scanInfo = ScanOpInfo(nodeIDPos, outVectorsPos);

    const auto& tableIDs = lookup.getTableIDs();
    DASSERT(tableIDs.size() == 1 ||
            lookup.getKey()->dataType.getLogicalTypeID() == LogicalTypeID::INTERNAL_ID);
    std::vector<storage::NodeTable*> tables;
    std::vector<ScanNodeTableInfo> tableInfos;
    tables.reserve(tableIDs.size());
    tableInfos.reserve(tableIDs.size());
    std::string tableNames;
    for (auto t = 0u; t < tableIDs.size(); ++t) {
        const auto tableID = tableIDs[t];
        auto table = storageManager->getTable(tableID)->ptrCast<storage::NodeTable>();
        // An internal-ID key resolves to the offset without the primary-key index.
        DASSERT(lookup.getKey()->dataType.getLogicalTypeID() == LogicalTypeID::INTERNAL_ID ||
                table->hasUsablePrimaryKeyIndex());
        // The operator calls the non-virtual NodeTable::lookupPKWithTarget, which is only correct
        // for native tables. Every planner site is gated on tryGetNativeNodeTable.
        DASSERT(typeid(*table) == typeid(storage::NodeTable));
        auto tableEntry = catalog->getTableCatalogEntry(transaction, tableID);
        if (t > 0) {
            tableNames += ", ";
        }
        tableNames += tableEntry->getName();
        auto tableInfo = ScanNodeTableInfo(table, {});
        for (auto& expression : lookup.getProperties()) {
            auto& property = expression->constCast<PropertyExpression>();
            auto propertyName = property.getPropertyName();
            if (!tableEntry->containsProperty(propertyName)) {
                if (tableEntry->containsProperty("data")) {
                    auto columnCaster = ColumnCaster(LogicalType::JSON());
                    columnCaster.setJSONExtract(propertyName);
                    tableInfo.addColumnInfo(tableEntry->getColumnID("data"),
                        std::move(columnCaster));
                    continue;
                }
                tableInfo.addColumnInfo(INVALID_COLUMN_ID,
                    ColumnCaster(property.getDataType().copy()));
                continue;
            }
            auto& columnType = tableEntry->getProperty(propertyName).getType();
            auto columnCaster = ColumnCaster(columnType.copy());
            if (property.getDataType() != columnType) {
                auto columnExpr = std::make_shared<PropertyExpression>(property);
                columnExpr->dataType = columnType.copy();
                columnCaster.setCastExpr(
                    expressionBinder.forceCast(columnExpr, property.getDataType()));
            }
            tableInfo.addColumnInfo(tableEntry->getColumnID(propertyName), std::move(columnCaster));
        }
        tables.push_back(table);
        tableInfos.push_back(std::move(tableInfo));
    }

    auto exprMapper = ExpressionMapper(child->getSchema());
    auto keyEvaluator = exprMapper.getEvaluator(lookup.getKey());
    auto alias = lookup.getNodeID()->cast<PropertyExpression>().getRawVariableName();
    auto printInfo = std::make_unique<QueryPrimaryKeyLookupPrintInfo>(std::move(tableNames),
        lookup.getKey()->toString(), alias, lookup.getProperties());
    return std::make_unique<QueryPrimaryKeyLookup>(std::move(tables), std::move(scanInfo),
        std::move(tableInfos), std::move(keyEvaluator), mapOperator(child), getOperatorID(),
        std::move(printInfo), lookup.getKeepUnmatched());
}

} // namespace processor
} // namespace lbug
