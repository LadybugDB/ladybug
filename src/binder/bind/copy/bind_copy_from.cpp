#include "binder/binder.h"
#include "binder/copy/bound_copy_from.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "parser/copy.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::binder;
using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::parser;
using namespace lbug::function;

namespace lbug {
namespace binder {

static void throwTableNotExist(const std::string& tableName) {
    throw BinderException(std::format("Table {} does not exist.", tableName));
}

static bool getBoolCopyOption(const options_t& parsingOptions, const char* optionName,
    bool defaultValue) {
    const auto it = parsingOptions.find(optionName);
    if (it == parsingOptions.end()) {
        return defaultValue;
    }
    const auto& value = *it->second;
    auto strValue = value.toString();
    StringUtils::toUpper(strValue);
    if (strValue == "TRUE" || strValue == "1") {
        return true;
    }
    if (strValue == "FALSE" || strValue == "0") {
        return false;
    }
    throw BinderException(
        std::format("The type of copy parsing option {} must be a boolean.", optionName));
}

std::unique_ptr<BoundStatement> Binder::bindLegacyCopyRelGroupFrom(const Statement& statement) {
    auto& copyFrom = statement.constCast<CopyFrom>();
    auto catalog = Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto tableName = copyFrom.getTableName();
    auto tableNameParts = common::StringUtils::split(tableName, "_");
    if (tableNameParts.size() != 3 || !catalog->containsTable(transaction, tableNameParts[0])) {
        throwTableNotExist(tableName);
    }
    auto entry = catalog->getTableCatalogEntry(transaction, tableNameParts[0]);
    if (entry->getType() != CatalogEntryType::REL_GROUP_ENTRY) {
        throwTableNotExist(tableName);
    }
    auto relGroupEntry = entry->ptrCast<RelGroupCatalogEntry>();
    try {
        return bindCopyRelFrom(copyFrom, *relGroupEntry, tableNameParts[1], tableNameParts[2]);
    } catch (Exception& e) {
        throwTableNotExist(tableName);
        return nullptr;
    }
}

struct CopyTargetCatalog {
    std::string dbName;
    std::string tableName;
    Catalog* catalog = nullptr;
    main::AttachedDatabase* attachedDB = nullptr;
};

static CopyTargetCatalog resolveCopyTargetCatalog(main::ClientContext* clientContext,
    const std::string& rawTableName) {
    auto* dbManager = main::DatabaseManager::Get(*clientContext);
    auto dotPos = rawTableName.find('.');
    if (dotPos != std::string::npos) {
        auto dbName = rawTableName.substr(0, dotPos);
        if (dbManager->hasAttachedDatabase(dbName)) {
            auto tableName = rawTableName.substr(dotPos + 1);
            auto* attachedDB = dbManager->getAttachedDatabase(dbName);
            return {std::move(dbName), std::move(tableName), attachedDB->getCatalog(), attachedDB};
        }
        // No attached database with that prefix: fall through and treat the full name as an
        // unqualified table name (backtick-quoted identifiers may contain dots, e.g. `a.b`).
    }
    if (auto* defaultGraphCatalog = dbManager->getDefaultGraphCatalog();
        defaultGraphCatalog != nullptr) {
        return {"", rawTableName, defaultGraphCatalog, nullptr};
    }
    if (dbManager->hasDefaultDatabase()) {
        auto defaultDBName = dbManager->getDefaultDatabase();
        auto* attachedDB = dbManager->getAttachedDatabase(defaultDBName);
        if (attachedDB != nullptr &&
            (attachedDB->getDBType() == ATTACHED_LBUG_DB_TYPE || attachedDB->ownsCatalog())) {
            return {defaultDBName, rawTableName, attachedDB->getCatalog(), attachedDB};
        }
    }
    return {"", rawTableName, Catalog::Get(*clientContext), nullptr};
}

std::unique_ptr<BoundStatement> Binder::bindCopyFromClause(const Statement& statement) {
    auto& copyStatement = statement.constCast<CopyFrom>();
    auto target = resolveCopyTargetCatalog(clientContext, copyStatement.getTableName());
    auto catalog = target.catalog;
    auto transaction = transaction::Transaction::Get(*clientContext);
    if (!catalog->containsTable(transaction, target.tableName)) {
        if (target.dbName.empty()) {
            return bindLegacyCopyRelGroupFrom(statement);
        }
        throwTableNotExist(copyStatement.getTableName());
    }
    auto tableEntry = catalog->getTableCatalogEntry(transaction, target.tableName);
    switch (tableEntry->getType()) {
    case CatalogEntryType::NODE_TABLE_ENTRY: {
        return bindCopyNodeFrom(statement, *tableEntry->ptrCast<NodeTableCatalogEntry>());
    }
    case CatalogEntryType::REL_GROUP_ENTRY: {
        auto entry = tableEntry->ptrCast<RelGroupCatalogEntry>();
        auto properties = entry->getProperties();
        DASSERT(entry->getNumRelTables() > 0);
        if (entry->getNumRelTables() == 1) {
            auto fromToNodePair = entry->getSingleRelEntryInfo().nodePair;
            auto fromTable = catalog->getTableCatalogEntry(transaction, fromToNodePair.srcTableID);
            auto toTable = catalog->getTableCatalogEntry(transaction, fromToNodePair.dstTableID);
            return bindCopyRelFrom(statement, *entry, fromTable->getName(), toTable->getName());
        } else {
            auto options = bindParsingOptions(copyStatement.getParsingOptions());
            if (!options.contains(CopyConstants::FROM_OPTION_NAME) ||
                !options.contains(CopyConstants::TO_OPTION_NAME)) {
                throw BinderException(std::format(
                    "The table {} has multiple FROM and TO pairs defined in the schema. A "
                    "specific pair of FROM and TO options is expected when copying data "
                    "into "
                    "the {} table.",
                    target.tableName, target.tableName));
            }
            auto from = options.at(CopyConstants::FROM_OPTION_NAME).getValue<std::string>();
            auto to = options.at(CopyConstants::TO_OPTION_NAME).getValue<std::string>();
            return bindCopyRelFrom(statement, *entry, from, to);
        }
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

static void bindExpectedNodeColumns(const NodeTableCatalogEntry& entry,
    const CopyFromColumnInfo& info, std::vector<std::string>& columnNames,
    std::vector<LogicalType>& columnTypes);
static void bindExpectedRelColumns(const RelGroupCatalogEntry& entry,
    const NodeTableCatalogEntry& fromEntry, const NodeTableCatalogEntry& toEntry,
    const CopyFromColumnInfo& info, std::vector<std::string>& columnNames,
    std::vector<LogicalType>& columnTypes);

// Returns the source column that feeds a table property. A scan source names its leading columns
// from expectedColumnNames by position, so the position decides which column a property reads.
// The name of the bound expression cannot be used for this: a query source may return one shared
// Expression object for several columns (e.g. RETURN i, i). Columns past the expected ones carry
// copy warnings. A source bound without expected names, such as a table whose only column is
// SERIAL, keeps the names it read from the file and is matched by those names.
static std::pair<ColumnEvaluateType, std::shared_ptr<Expression>> matchColumnExpression(
    const expression_vector& columns, const std::vector<std::string>& expectedColumnNames,
    const PropertyDefinition& property, ExpressionBinder& expressionBinder) {
    for (auto i = 0u; i < columns.size(); ++i) {
        auto columnName =
            i < expectedColumnNames.size() ? expectedColumnNames[i] : columns[i]->toString();
        if (property.getName() != columnName) {
            continue;
        }
        auto& column = columns[i];
        if (column->dataType == property.getType()) {
            return {ColumnEvaluateType::REFERENCE, column};
        }
        return {ColumnEvaluateType::CAST, expressionBinder.forceCast(column, property.getType())};
    }
    return {ColumnEvaluateType::DEFAULT, expressionBinder.bindExpression(*property.defaultExpr)};
}

BoundCopyFromInfo Binder::bindCopyNodeFromInfo(std::string tableName,
    const std::vector<PropertyDefinition>& properties, const BaseScanSource* source,
    const options_t& parsingOptions, const std::vector<std::string>& expectedColumnNames,
    const std::vector<LogicalType>& expectedColumnTypes, bool byColumn,
    std::optional<NodePartitionWriteInfo> partitionInfo) {
    const auto skipDuplicatePK = getBoolCopyOption(parsingOptions,
        CopyConstants::SKIP_DUPLICATE_PK_OPTION_NAME, CopyConstants::DEFAULT_SKIP_DUPLICATE_PK);
    const auto ignoreErrors = getBoolCopyOption(parsingOptions,
        CopyConstants::IGNORE_ERRORS_OPTION_NAME, CopyConstants::DEFAULT_IGNORE_ERRORS);
    if (skipDuplicatePK && ignoreErrors) {
        throw BinderException("IGNORE_ERRORS=true (DUPLICATE_PK_ONLY) cannot be used together with "
                              "IGNORE_ERRORS=true.");
    }
    if (skipDuplicatePK && source->type != ScanSourceType::FILE) {
        throw BinderException("IGNORE_ERRORS=true (DUPLICATE_PK_ONLY) is only supported for COPY "
                              "FROM files into node tables.");
    }
    auto boundSource =
        bindScanSource(source, parsingOptions, expectedColumnNames, expectedColumnTypes);
    expression_vector warningDataExprs = boundSource->getWarningColumns();
    if (boundSource->type == ScanSourceType::FILE) {
        auto bindData = boundSource->constCast<BoundTableScanSource>()
                            .info.bindData->constPtrCast<ScanFileBindData>();
        if (byColumn && bindData->fileScanInfo.fileTypeInfo.fileType != FileType::NPY) {
            throw BinderException(std::format("Copy by column with {} file type is not supported.",
                bindData->fileScanInfo.fileTypeInfo.fileTypeStr));
        }
    }
    expression_vector columns;
    std::vector<ColumnEvaluateType> evaluateTypes;
    for (auto& property : properties) {
        auto [evaluateType, column] = matchColumnExpression(boundSource->getColumns(),
            expectedColumnNames, property, expressionBinder);
        columns.push_back(column);
        evaluateTypes.push_back(evaluateType);
    }
    columns.insert(columns.end(), warningDataExprs.begin(), warningDataExprs.end());
    auto offset =
        createInvisibleVariable(std::string(InternalKeyword::ROW_OFFSET), LogicalType::INT64());
    return BoundCopyFromInfo(tableName, TableType::NODE, std::move(boundSource), std::move(offset),
        std::move(columns), std::move(evaluateTypes), nullptr /* extraInfo */, skipDuplicatePK,
        std::move(partitionInfo));
}

std::unique_ptr<BoundStatement> Binder::bindCopyNodeFrom(const Statement& statement,
    NodeTableCatalogEntry& nodeTableEntry) {
    auto& copyStatement = statement.constCast<CopyFrom>();
    // A partitioned parent owns no physical storage. Rows are routed into the partition
    // subgraphs at runtime by NodeBatchInsert; bind the parent schema (identical to each
    // partition's schema) and carry the routing metadata to the physical plan.
    std::optional<NodePartitionWriteInfo> partitionWriteInfo;
    if (nodeTableEntry.isPartitioned()) {
        partitionWriteInfo = NodePartitionWriteInfo{
            static_cast<PartitionMethod>(*nodeTableEntry.getPartitionMethod()),
            nodeTableEntry.getTableID(), nodeTableEntry.getPartitionColumnID(),
            nodeTableEntry.getNumPartitions(), nodeTableEntry.getChildTableIDs()};
    }
    // Check extension secondary index loaded
    auto* catalog = nodeTableEntry.getOwningCatalog() ? nodeTableEntry.getOwningCatalog() :
                                                        Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    for (auto indexEntry : catalog->getIndexEntries(transaction, nodeTableEntry.getTableID())) {
        if (!indexEntry->isLoaded()) {
            throw BinderException(std::format(
                "Trying to insert into an index on table {} but its extension is not loaded.",
                nodeTableEntry.getName()));
        }
    }
    // Bind expected columns based on catalog information.
    std::vector<std::string> expectedColumnNames;
    std::vector<LogicalType> expectedColumnTypes;
    bindExpectedNodeColumns(nodeTableEntry, copyStatement.getCopyColumnInfo(), expectedColumnNames,
        expectedColumnTypes);
    auto boundCopyFromInfo =
        bindCopyNodeFromInfo(nodeTableEntry.getName(), nodeTableEntry.getProperties(),
            copyStatement.getSource(), copyStatement.getParsingOptions(), expectedColumnNames,
            expectedColumnTypes, copyStatement.byColumn(), std::move(partitionWriteInfo));
    if (catalog->getAttachedDatabase() != nullptr) {
        boundCopyFromInfo.dbName = catalog->getAttachedDatabase()->getDBName();
    }
    return std::make_unique<BoundCopyFrom>(std::move(boundCopyFromInfo));
}

static options_t getScanSourceOptions(const CopyFrom& copyFrom) {
    options_t options;
    static case_insensitve_set_t copyFromPairsOptions = {CopyConstants::FROM_OPTION_NAME,
        CopyConstants::TO_OPTION_NAME};
    for (auto& option : copyFrom.getParsingOptions()) {
        if (copyFromPairsOptions.contains(option.first)) {
            continue;
        }
        options.emplace(option.first, option.second->copy());
    }
    return options;
}

BoundCopyFromInfo Binder::bindCopyRelFromInfo(std::string tableName,
    const std::vector<PropertyDefinition>& properties, const BaseScanSource* source,
    const options_t& parsingOptions, const std::vector<std::string>& expectedColumnNames,
    const std::vector<LogicalType>& expectedColumnTypes, const NodeTableCatalogEntry* fromTable,
    const NodeTableCatalogEntry* toTable) {
    if (getBoolCopyOption(parsingOptions, CopyConstants::SKIP_DUPLICATE_PK_OPTION_NAME,
            CopyConstants::DEFAULT_SKIP_DUPLICATE_PK)) {
        throw BinderException("IGNORE_ERRORS=true (DUPLICATE_PK_ONLY) is only supported for COPY "
                              "FROM files into node tables.");
    }
    auto boundSource =
        bindScanSource(source, parsingOptions, expectedColumnNames, expectedColumnTypes);
    expression_vector warningDataExprs = boundSource->getWarningColumns();
    auto columns = boundSource->getColumns();
    auto offset =
        createInvisibleVariable(std::string(InternalKeyword::ROW_OFFSET), LogicalType::INT64());
    auto srcOffset = createVariable(std::string(InternalKeyword::SRC_OFFSET), LogicalType::INT64());
    auto dstOffset = createVariable(std::string(InternalKeyword::DST_OFFSET), LogicalType::INT64());
    expression_vector columnExprs{srcOffset, dstOffset, offset};
    std::vector<ColumnEvaluateType> evaluateTypes{ColumnEvaluateType::REFERENCE,
        ColumnEvaluateType::REFERENCE, ColumnEvaluateType::REFERENCE};
    for (auto i = 1u; i < properties.size(); ++i) { // skip internal ID
        auto& property = properties[i];
        auto [evaluateType, column] = matchColumnExpression(boundSource->getColumns(),
            expectedColumnNames, property, expressionBinder);
        columnExprs.push_back(column);
        evaluateTypes.push_back(evaluateType);
    }
    columnExprs.insert(columnExprs.end(), warningDataExprs.begin(), warningDataExprs.end());
    std::shared_ptr<Expression> srcKey = nullptr, dstKey = nullptr;
    if (expectedColumnTypes[0] != columns[0]->getDataType()) {
        srcKey = expressionBinder.forceCast(columns[0], expectedColumnTypes[0]);
    } else {
        srcKey = columns[0];
    }
    if (expectedColumnTypes[1] != columns[1]->getDataType()) {
        dstKey = expressionBinder.forceCast(columns[1], expectedColumnTypes[1]);
    } else {
        dstKey = columns[1];
    }
    auto srcLookUpInfo =
        IndexLookupInfo(fromTable->getTableID(), srcOffset, srcKey, warningDataExprs);
    auto dstLookUpInfo =
        IndexLookupInfo(toTable->getTableID(), dstOffset, dstKey, warningDataExprs);
    auto lookupInfos = std::vector<IndexLookupInfo>{srcLookUpInfo, dstLookUpInfo};
    auto internalIDColumnIndices = std::vector<idx_t>{0, 1, 2};
    auto extraCopyRelInfo = std::make_unique<ExtraBoundCopyRelInfo>(fromTable->getName(),
        toTable->getName(), internalIDColumnIndices, lookupInfos);
    return BoundCopyFromInfo(tableName, TableType::REL, boundSource->copy(), offset,
        std::move(columnExprs), std::move(evaluateTypes), std::move(extraCopyRelInfo), false);
}

std::unique_ptr<BoundStatement> Binder::bindCopyRelFrom(const Statement& statement,
    RelGroupCatalogEntry& relGroupEntry, const std::string& fromTableName,
    const std::string& toTableName) {
    auto& copyStatement = statement.constCast<CopyFrom>();
    if (copyStatement.byColumn()) {
        throw BinderException(
            std::format("Copy by column is not supported for relationship table."));
    }
    // Bind from to tables
    auto* catalog = relGroupEntry.getOwningCatalog() ? relGroupEntry.getOwningCatalog() :
                                                       Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto fromTable =
        catalog->getTableCatalogEntry(transaction, fromTableName)->ptrCast<NodeTableCatalogEntry>();
    auto toTable =
        catalog->getTableCatalogEntry(transaction, toTableName)->ptrCast<NodeTableCatalogEntry>();
    auto relInfo = relGroupEntry.getRelEntryInfo(fromTable->getTableID(), toTable->getTableID());
    if (relInfo == nullptr) {
        throw BinderException(std::format("Rel table {} does not contain {}-{} from-to pair.",
            relGroupEntry.getName(), fromTable->getName(), toTable->getName()));
    }
    // Bind expected columns based on catalog information.
    std::vector<std::string> expectedColumnNames;
    std::vector<LogicalType> expectedColumnTypes;
    bindExpectedRelColumns(relGroupEntry, *fromTable, *toTable, copyStatement.getCopyColumnInfo(),
        expectedColumnNames, expectedColumnTypes);
    // Bind info
    auto boundCopyFromInfo =
        bindCopyRelFromInfo(relGroupEntry.getName(), relGroupEntry.getProperties(),
            copyStatement.getSource(), getScanSourceOptions(copyStatement), expectedColumnNames,
            expectedColumnTypes, fromTable, toTable);
    if (auto* attachedDB = catalog->getAttachedDatabase(); attachedDB != nullptr) {
        boundCopyFromInfo.dbName = attachedDB->getDBName();
        if (attachedDB->ownsCatalog() && attachedDB->getDBType() != ATTACHED_LBUG_DB_TYPE) {
            // Extension-owned attached DBs skip native PK-lookup and CSR partitioner;
            // expose [srcKey, dstKey, prop1, ...] directly so every columnExpr is evaluable
            // against the source schema.
            auto& extraRelInfo = boundCopyFromInfo.extraInfo->constCast<ExtraBoundCopyRelInfo>();
            expression_vector extColumnExprs;
            std::vector<ColumnEvaluateType> extEvalTypes;
            extColumnExprs.push_back(extraRelInfo.infos[0].key);
            extEvalTypes.push_back(ColumnEvaluateType::REFERENCE);
            extColumnExprs.push_back(extraRelInfo.infos[1].key);
            extEvalTypes.push_back(ColumnEvaluateType::REFERENCE);
            for (auto i = 3u; i < boundCopyFromInfo.columnExprs.size(); ++i) {
                extColumnExprs.push_back(boundCopyFromInfo.columnExprs[i]);
                extEvalTypes.push_back(boundCopyFromInfo.columnEvaluateTypes[i]);
            }
            boundCopyFromInfo.columnExprs = std::move(extColumnExprs);
            boundCopyFromInfo.columnEvaluateTypes = std::move(extEvalTypes);
        }
    }
    return std::make_unique<BoundCopyFrom>(std::move(boundCopyFromInfo));
}

static bool skipPropertyInFile(const PropertyDefinition& property) {
    if (property.getName() == InternalKeyword::ID) {
        return true;
    }
    return false;
}

static bool skipPropertyInSchema(const PropertyDefinition& property) {
    if (property.getType().getLogicalTypeID() == LogicalTypeID::SERIAL) {
        return true;
    }
    if (property.getName() == InternalKeyword::ID) {
        return true;
    }
    return false;
}

static void bindExpectedColumns(const TableCatalogEntry& entry, const CopyFromColumnInfo& info,
    std::vector<std::string>& columnNames, std::vector<LogicalType>& columnTypes) {
    if (info.inputColumnOrder) {
        std::unordered_set<std::string> inputColumnNamesSet;
        for (auto& columName : info.columnNames) {
            if (inputColumnNamesSet.contains(columName)) {
                throw BinderException(
                    std::format("Detect duplicate column name {} during COPY.", columName));
            }
            inputColumnNamesSet.insert(columName);
        }
        // Search column data type for each input column.
        for (auto& columnName : info.columnNames) {
            if (!entry.containsProperty(columnName)) {
                throw BinderException(std::format("Table {} does not contain column {}.",
                    entry.getName(), columnName));
            }
            auto& property = entry.getProperty(columnName);
            if (skipPropertyInFile(property)) {
                continue;
            }
            columnNames.push_back(columnName);
            columnTypes.push_back(property.getType().copy());
        }
    } else {
        // No column specified. Fall back to schema columns.
        for (auto& property : entry.getProperties()) {
            if (skipPropertyInSchema(property)) {
                continue;
            }
            columnNames.push_back(property.getName());
            columnTypes.push_back(property.getType().copy());
        }
    }
}

void bindExpectedNodeColumns(const NodeTableCatalogEntry& entry, const CopyFromColumnInfo& info,
    std::vector<std::string>& columnNames, std::vector<LogicalType>& columnTypes) {
    DASSERT(columnNames.empty() && columnTypes.empty());
    bindExpectedColumns(entry, info, columnNames, columnTypes);
}

void bindExpectedRelColumns(const RelGroupCatalogEntry& entry,
    const NodeTableCatalogEntry& fromEntry, const NodeTableCatalogEntry& toEntry,
    const CopyFromColumnInfo& info, std::vector<std::string>& columnNames,
    std::vector<LogicalType>& columnTypes) {
    DASSERT(columnNames.empty() && columnTypes.empty());
    columnNames.push_back("from");
    columnNames.push_back("to");
    auto srcPKColumnType = fromEntry.getPrimaryKeyDefinition().getType().copy();
    if (srcPKColumnType.getLogicalTypeID() == LogicalTypeID::SERIAL) {
        srcPKColumnType = LogicalType::INT64();
    }
    auto dstPKColumnType = toEntry.getPrimaryKeyDefinition().getType().copy();
    if (dstPKColumnType.getLogicalTypeID() == LogicalTypeID::SERIAL) {
        dstPKColumnType = LogicalType::INT64();
    }
    columnTypes.push_back(std::move(srcPKColumnType));
    columnTypes.push_back(std::move(dstPKColumnType));
    bindExpectedColumns(entry, info, columnNames, columnTypes);
}

} // namespace binder
} // namespace lbug
