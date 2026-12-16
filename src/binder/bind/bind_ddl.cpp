#include <algorithm>
#include <optional>

#include "binder/binder.h"
#include "binder/bound_standalone_call_function.h"
#include "binder/ddl/bound_alter.h"
#include "binder/ddl/bound_create_constraint.h"
#include "binder/ddl/bound_create_index.h"
#include "binder/ddl/bound_create_sequence.h"
#include "binder/ddl/bound_create_table.h"
#include "binder/ddl/bound_create_type.h"
#include "binder/ddl/bound_drop.h"
#include "binder/ddl/bound_drop_constraint.h"
#include "binder/expression_visitor.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/sequence_catalog_entry.h"
#include "common/constants.h"
#include "common/enums/extend_direction_util.h"
#include "common/enums/storage_format.h"
#include "common/exception/binder.h"
#include "common/exception/message.h"
#include "common/string_utils.h"
#include "common/system_config.h"
#include "common/types/types.h"
#include "function/arithmetic/vector_arithmetic_functions.h"
#include "function/cast/functions/cast_from_string_functions.h"
#include "function/sequence/sequence_functions.h"
#include "function/table/simple_table_function.h"
#include "function/table/table_function.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "parser/ddl/alter.h"
#include "parser/ddl/create_constraint.h"
#include "parser/ddl/create_index.h"
#include "parser/ddl/create_sequence.h"
#include "parser/ddl/create_table.h"
#include "parser/ddl/create_table_info.h"
#include "parser/ddl/create_type.h"
#include "parser/ddl/drop.h"
#include "parser/ddl/drop_constraint.h"
#include "parser/ddl/show_constraints.h"
#include "parser/expression/parsed_expression_visitor.h"
#include "parser/expression/parsed_function_expression.h"
#include "parser/expression/parsed_literal_expression.h"
#include "storage/index/art_index.h"
#include "storage/index/hash_index.h"
#include "storage/storage_manager.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::parser;
using namespace lbug::catalog;

namespace lbug {
namespace binder {

std::string BoundCreateIndexInfo::toString() const {
    return std::format("{} INDEX {} ON {}({})", indexType, indexName, tableName, propertyName);
}

static std::string getExistingIndexName(Catalog* catalog, transaction::Transaction* transaction,
    common::table_id_t tableID, common::property_id_t propertyID) {
    for (auto* indexEntry : catalog->getIndexEntries(transaction, tableID)) {
        if (indexEntry->containsPropertyID(propertyID)) {
            return indexEntry->getIndexName();
        }
    }
    return "";
}

static void validatePropertyName(const std::vector<PropertyDefinition>& definitions) {
    case_insensitve_set_t nameSet;
    for (auto& definition : definitions) {
        if (nameSet.contains(definition.getName())) {
            throw BinderException(std::format(
                "Duplicated column name: {}, column name must be unique.", definition.getName()));
        }
        if (Binder::reservedInColumnName(definition.getName())) {
            throw BinderException(
                std::format("{} is a reserved property name.", definition.getName()));
        }
        nameSet.insert(definition.getName());
    }
}

std::vector<PropertyDefinition> Binder::bindPropertyDefinitions(
    const std::vector<ParsedPropertyDefinition>& parsedDefinitions, const std::string& tableName) {
    std::vector<PropertyDefinition> definitions;
    for (auto& def : parsedDefinitions) {
        auto type = LogicalType::convertFromString(def.getType(), clientContext);
        auto defaultExpr =
            resolvePropertyDefault(def.defaultExpr.get(), type, tableName, def.getName());
        auto boundExpr = expressionBinder.bindExpression(*defaultExpr);
        if (boundExpr->dataType != type) {
            expressionBinder.implicitCast(boundExpr, type);
        }
        auto columnDefinition = ColumnDefinition(def.getName(), std::move(type));
        definitions.emplace_back(std::move(columnDefinition), std::move(defaultExpr));
    }
    validatePropertyName(definitions);
    return definitions;
}

namespace {
// A DEFAULT is evaluated for every inserted row, and the default evaluator handles nextval as its
// only side-effecting function, so setval and setseed are refused there.
class StatefulFunctionFinder final : public ParsedExpressionVisitor {
public:
    std::string found;

    void visitFunctionExpr(const ParsedExpression* expr) override {
        const auto& functionName = expr->constCast<ParsedFunctionExpression>().getFunctionName();
        auto upperName = StringUtils::getUpper(functionName);
        if (upperName == function::SetValFunction::name ||
            upperName == function::SetSeedFunction::name) {
            found = StringUtils::getLower(functionName);
        }
    }
};
} // namespace

std::unique_ptr<ParsedExpression> Binder::resolvePropertyDefault(ParsedExpression* parsedDefault,
    const LogicalType& type, const std::string& tableName, const std::string& propertyName) {
    if (parsedDefault == nullptr) { // No default provided.
        if (type.getLogicalTypeID() == LogicalTypeID::SERIAL) {
            auto serialName = SequenceCatalogEntry::getSerialName(tableName, propertyName);
            auto literalExpr = std::make_unique<ParsedLiteralExpression>(Value(serialName), "");
            return std::make_unique<ParsedFunctionExpression>(function::NextValFunction::name,
                std::move(literalExpr), "" /* rawName */);
        } else {
            return std::make_unique<ParsedLiteralExpression>(Value::createNullValue(type), "NULL");
        }
    } else {
        if (type.getLogicalTypeID() == LogicalTypeID::SERIAL) {
            throw BinderException("No DEFAULT value should be set for SERIAL columns");
        }
        StatefulFunctionFinder finder;
        finder.visit(parsedDefault);
        if (!finder.found.empty()) {
            throw BinderException(finder.found + " is not allowed in a DEFAULT expression.");
        }
        return parsedDefault->copy();
    }
}

static void validatePrimaryKey(const std::string& pkColName,
    const std::vector<PropertyDefinition>& definitions) {
    uint32_t primaryKeyIdx = UINT32_MAX;
    for (auto i = 0u; i < definitions.size(); i++) {
        if (definitions[i].getName() == pkColName) {
            primaryKeyIdx = i;
        }
    }
    if (primaryKeyIdx == UINT32_MAX) {
        throw BinderException(
            "Primary key " + pkColName + " does not match any of the predefined node properties.");
    }
    const auto& pkType = definitions[primaryKeyIdx].getType();
    if (!pkType.isInternalType()) {
        throw BinderException(ExceptionMessage::invalidPKType(pkType.toString()));
    }
    if (pkType.getLogicalTypeID() == LogicalTypeID::JSON) {
        throw BinderException(ExceptionMessage::invalidPKType(pkType.toString()));
    }
    switch (pkType.getPhysicalType()) {
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::INT128:
    case PhysicalTypeID::UINT128:
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::DOUBLE:
        break;
    default:
        throw BinderException(ExceptionMessage::invalidPKType(pkType.toString()));
    }
}

BoundCreateTableInfo Binder::bindCreateTableInfo(const CreateTableInfo* info) {
    switch (info->type) {
    case TableType::NODE: {
        return bindCreateNodeTableInfo(info);
    }
    case TableType::REL: {
        return bindCreateRelTableGroupInfo(info);
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

void Binder::validateNodeTableType(const TableCatalogEntry* entry) {
    if (entry->getType() != CatalogEntryType::NODE_TABLE_ENTRY &&
        entry->getType() != CatalogEntryType::FOREIGN_TABLE_ENTRY) {
        throw BinderException(std::format("{} is not of type NODE.", entry->getName()));
    }
}

void Binder::validateTableExistence(const main::ClientContext& context,
    const std::string& tableName) {
    auto transaction = transaction::Transaction::Get(context);
    if (!Catalog::Get(context)->containsTable(transaction, tableName)) {
        throw BinderException{std::format("Table {} does not exist.", tableName)};
    }
}

void Binder::validateColumnExistence(const TableCatalogEntry* entry,
    const std::string& columnName) {
    if (!entry->containsProperty(columnName)) {
        throw BinderException{
            std::format("Column {} does not exist in table {}.", columnName, entry->getName())};
    }
}

static std::string getStorage(const case_insensitive_map_t<Value>& options) {
    if (options.contains(TableOptionConstants::REL_STORAGE_OPTION)) {
        return options.at(TableOptionConstants::REL_STORAGE_OPTION).toString();
    }
    return "";
}

static ExtendDirection getStorageDirection(const case_insensitive_map_t<Value>& options) {
    if (options.contains(TableOptionConstants::REL_STORAGE_DIRECTION_OPTION)) {
        return ExtendDirectionUtil::fromString(
            options.at(TableOptionConstants::REL_STORAGE_DIRECTION_OPTION).toString());
    }
    return DEFAULT_EXTEND_DIRECTION;
}

static ParsedStorageFormat getStorageFormat(const case_insensitive_map_t<Value>& options) {
    if (options.contains(TableOptionConstants::STORAGE_FORMAT_OPTION)) {
        return StorageFormatUtils::parse(
            options.at(TableOptionConstants::STORAGE_FORMAT_OPTION).toString());
    }
    return ParsedStorageFormat{StorageFormat::NONE, ""};
}

static void validatePartitionColumn(const std::vector<PropertyDefinition>& propertyDefinitions,
    const std::string& columnName, BoundPartitionMethod method) {
    auto propertyIt = std::find_if(propertyDefinitions.begin(), propertyDefinitions.end(),
        [&](const PropertyDefinition& def) { return def.getName() == columnName; });
    if (propertyIt == propertyDefinitions.end()) {
        throw BinderException(std::format(
            "Partition column {} does not exist. A partition column must be an existing column "
            "of the table.",
            columnName));
    }
    const auto type = propertyIt->getType().getLogicalTypeID();
    if (method == BoundPartitionMethod::RANGE_DAY) {
        if (type != LogicalTypeID::DATE && type != LogicalTypeID::TIMESTAMP_TZ &&
            !LogicalTypeUtils::isTimestamp(type)) {
            throw BinderException(std::format(
                "Daily RANGE partition column {} must have a DATE or TIMESTAMP type.", columnName));
        }
        return;
    }
    if (!LogicalTypeUtils::isPartitionable(type)) {
        throw BinderException(std::format(
            "Partition column {} has type {} which is not eligible for partitioning. Partition "
            "columns must be an integral, temporal or textual type.",
            columnName, propertyIt->getType().toString()));
    }
}

static void validateDailyRangeRelEndpoint(TableCatalogEntry* entry) {
    if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY &&
        entry->constCast<NodeTableCatalogEntry>().getPartitionMethod() ==
            BoundPartitionMethod::RANGE_DAY) {
        throw BinderException(
            std::format("Daily RANGE parent {} cannot be a relationship endpoint yet. "
                        "Use a materialized child table as the endpoint.",
                entry->getName()));
    }
}

// A rel table physically attaches to node tables through CSR indexes keyed by the node table's
// ID. A partitioned parent owns no storage, so declaring FROM/TO against it must resolve to its
// partition subgraphs: one FROM-TO pair per (source partition, destination table). This mirrors
// how reads expand a partitioned parent into its partitions.
static std::vector<TableCatalogEntry*> resolveRelEndpoints(Catalog* catalog,
    const transaction::Transaction* transaction, TableCatalogEntry* entry) {
    if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
        auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
        if (nodeEntry->isPartitioned()) {
            std::vector<TableCatalogEntry*> partitions;
            partitions.reserve(nodeEntry->getChildTableIDs().size());
            for (auto childID : nodeEntry->getChildTableIDs()) {
                partitions.push_back(catalog->getTableCatalogEntry(transaction, childID));
            }
            return partitions;
        }
    }
    return {entry};
}

struct DDLTargetCatalog {
    std::string dbName;
    std::string tableName;
    Catalog* catalog = nullptr;
    main::AttachedDatabase* attachedDB = nullptr;
};

static DDLTargetCatalog resolveDDLTargetCatalog(main::ClientContext* clientContext,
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

static bool isCatalogOwningEndpointDatabase(main::DatabaseManager* dbManager,
    const std::string& dbName) {
    if (dbName.empty() || !dbManager->hasAttachedDatabase(dbName)) {
        return false;
    }
    auto* attachedDB = dbManager->getAttachedDatabase(dbName);
    return attachedDB->getDBType() == ATTACHED_LBUG_DB_TYPE || attachedDB->ownsCatalog();
}

static bool areRelEndpointDatabasesCompatible(main::ClientContext* clientContext,
    const DDLTargetCatalog& target, const std::string& srcDbName, const std::string& dstDbName) {
    // Both endpoints must always resolve to the same database namespace.
    if (!StringUtils::caseInsensitiveEquals(srcDbName, dstDbName)) {
        return false;
    }
    if (!target.dbName.empty()) {
        return StringUtils::caseInsensitiveEquals(srcDbName, target.dbName) &&
               StringUtils::caseInsensitiveEquals(dstDbName, target.dbName);
    }
    // A local (main) target may host foreign-shadow rel tables backed by a legacy non-catalog
    // owning attachment, but never endpoints from a catalog-owning attached database.
    auto* dbManager = main::DatabaseManager::Get(*clientContext);
    return !isCatalogOwningEndpointDatabase(dbManager, srcDbName) &&
           !isCatalogOwningEndpointDatabase(dbManager, dstDbName);
}

BoundCreateTableInfo Binder::bindCreateNodeTableInfo(const CreateTableInfo* info) {
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto propertyDefinitions = bindPropertyDefinitions(info->propertyDefinitions, target.tableName);
    auto& extraInfo = info->extraInfo->constCast<ExtraCreateNodeTableInfo>();
    validatePrimaryKey(extraInfo.pKName, propertyDefinitions);
    auto boundOptions = bindParsingOptions(extraInfo.options);
    auto storage = getStorage(boundOptions);
    auto parsedFormat = getStorageFormat(boundOptions);
    auto storageFormat = parsedFormat.format;
    auto storageFormatName = std::move(parsedFormat.externalName);
    std::optional<BoundPartitionInfo> partitionInfo;
    if (extraInfo.partitionInfo.has_value()) {
        const auto& parsed = *extraInfo.partitionInfo;
        BoundPartitionMethod method;
        switch (parsed.method) {
        case ParsedPartitionMethod::HASH:
            if (parsed.numPartitions == 0) {
                throw BinderException("Number of partitions must be greater than 0.");
            }
            method = BoundPartitionMethod::HASH;
            break;
        case ParsedPartitionMethod::LIST:
            method = BoundPartitionMethod::LIST;
            break;
        case ParsedPartitionMethod::RANGE_DAY:
            if (!storage.empty() || storageFormat != StorageFormat::NONE) {
                throw BinderException(
                    "Daily RANGE partitioning requires native node table storage.");
            }
            method = BoundPartitionMethod::RANGE_DAY;
            break;
        case ParsedPartitionMethod::RANGE:
            throw BinderException(
                "RANGE with PARTITIONS does not define partition bounds. "
                "Use PARTITION BY RANGE (column) INTERVAL '1 day' for daily partitions.");
        default:
            UNREACHABLE_CODE;
        }
        validatePartitionColumn(propertyDefinitions, parsed.columnName, method);
        partitionInfo.emplace(method, parsed.columnName, parsed.numPartitions);
    }
    auto boundExtraInfo = std::make_unique<BoundExtraCreateNodeTableInfo>(extraInfo.pKName,
        std::move(propertyDefinitions), std::move(storage), std::move(storageFormat),
        std::move(partitionInfo), std::move(storageFormatName));
    return BoundCreateTableInfo(CatalogEntryType::NODE_TABLE_ENTRY, target.tableName,
        info->onConflict, std::move(boundExtraInfo), clientContext->useInternalCatalogEntry(),
        false /* hasParent */, target.dbName);
}

std::vector<PropertyDefinition> Binder::bindRelPropertyDefinitions(const CreateTableInfo& info) {
    std::vector<PropertyDefinition> propertyDefinitions;
    propertyDefinitions.emplace_back(
        ColumnDefinition(InternalKeyword::ID, LogicalType::INTERNAL_ID()));
    for (auto& definition : bindPropertyDefinitions(info.propertyDefinitions, info.tableName)) {
        propertyDefinitions.push_back(definition.copy());
    }
    return propertyDefinitions;
}

BoundCreateTableInfo Binder::bindCreateRelTableGroupInfo(const CreateTableInfo* info) {
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto propertyDefinitions = bindRelPropertyDefinitions(*info);
    auto& extraInfo = info->extraInfo->constCast<ExtraCreateRelTableGroupInfo>();
    auto srcMultiplicity = RelMultiplicityUtils::getFwd(extraInfo.relMultiplicity);
    auto dstMultiplicity = RelMultiplicityUtils::getBwd(extraInfo.relMultiplicity);
    auto boundOptions = bindParsingOptions(extraInfo.options);
    auto storageDirection = getStorageDirection(boundOptions);
    auto storage = getStorage(boundOptions);
    auto parsedFormat = getStorageFormat(boundOptions);
    auto storageFormat = parsedFormat.format;
    auto storageFormatName = std::move(parsedFormat.externalName);
    std::optional<function::TableFunction> scanFunction = std::nullopt;
    std::optional<std::unique_ptr<function::TableFuncBindData>> scanBindData = std::nullopt;
    std::string foreignDatabaseName;
    if (!storage.empty()) {
        auto dotPos = storage.find('.');
        // Check if storage is database.table format by verifying the attached database exists
        // Handle special case where columnar storage paths (e.g. icebug-disk, lance)
        // could contain a dot. Only unformatted storage is probed as database.table.
        // Otherwise, treat as file path (e.g., "dataset/demo-db/icebug-disk/demo" or
        // "data.parquet")
        if (storageFormat == StorageFormat::NONE && dotPos != std::string::npos) {
            std::string dbName = storage.substr(0, dotPos);
            std::string tableName = storage.substr(dotPos + 1);
            if (!dbName.empty()) {
                auto transaction = transaction::Transaction::Get(*clientContext);
                auto attachedDB =
                    main::DatabaseManager::Get(*clientContext)->getAttachedDatabase(dbName);
                // Only process as database.table if the database is actually attached
                if (attachedDB) {
                    if (!attachedDB->getCatalog()->containsTable(transaction, tableName,
                            clientContext->useInternalCatalogEntry())) {
                        throw BinderException(
                            std::format("Table '{}' does not exist in attached database '{}'.",
                                tableName, dbName));
                    }
                    auto tableEntry = attachedDB->getCatalog()->getTableCatalogEntry(transaction,
                        tableName, clientContext->useInternalCatalogEntry());

                    // For external storage, derive property definitions from the external table's
                    // schema Get column information from the table properties
                    auto tableProperties = tableEntry->getProperties();
                    propertyDefinitions.clear();
                    propertyDefinitions.emplace_back(
                        ColumnDefinition(InternalKeyword::ID, LogicalType::INTERNAL_ID()));

                    // Add properties from external table columns
                    for (auto& property : tableProperties) {
                        auto columnName = property.getName();
                        propertyDefinitions.emplace_back(
                            ColumnDefinition(columnName, property.getType().copy()));
                    }

                    if (propertyDefinitions.size() == 1) { // Only has ID column
                        throw BinderException(
                            std::format("Storage table '{}' must have at least one property "
                                        "column.",
                                tableName));
                    }

                    scanFunction = tableEntry->getScanFunction();
                    auto boundScanInfo =
                        tableEntry->getBoundScanInfo(clientContext, storage /* nodeUniqueName */);
                    if (!boundScanInfo &&
                        tableEntry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
                        auto nodeTableEntry = tableEntry->ptrCast<NodeTableCatalogEntry>();
                        // Try the referenced entry (real entry for shadow tables)
                        boundScanInfo = nodeTableEntry->getReferencedEntry()->getBoundScanInfo(
                            clientContext, storage);
                    }
                    scanBindData = std::move(boundScanInfo->bindData);
                    // Set foreign database name for attached databases
                    foreignDatabaseName = std::format("{}({})", dbName, attachedDB->getDBType());
                }
                // else: attachedDB doesn't exist, so treat storage as a file path
            }
        }
    }
    // Bind from to pairs
    auto* catalog = target.catalog;
    auto* transaction = transaction::Transaction::Get(*clientContext);
    node_table_id_pair_set_t nodePairsSet;
    std::vector<BoundRelTableInfo> relTableInfos;
    auto qualifyEndpoint = [&](const std::string& rawEndpoint) -> std::string {
        if (!target.dbName.empty() && rawEndpoint.find('.') == std::string::npos) {
            return target.dbName + "." + rawEndpoint;
        }
        return rawEndpoint;
    };
    for (auto& connection : extraInfo.connections) {
        const auto& srcTableName = connection.srcTableName;
        const auto& dstTableName = connection.dstTableName;
        auto [srcEntry, srcDbName] = bindNodeTableEntry(qualifyEndpoint(srcTableName));
        validateNodeTableType(srcEntry);
        auto [dstEntry, dstDbName] = bindNodeTableEntry(qualifyEndpoint(dstTableName));
        validateNodeTableType(dstEntry);
        if (!areRelEndpointDatabasesCompatible(clientContext, target, srcDbName, dstDbName)) {
            throw BinderException(std::format(
                "Cannot create relationship table '{}' in database '{}' with endpoints in "
                "different databases ('{}', '{}').",
                target.tableName, target.dbName, srcDbName, dstDbName));
        }
        validateDailyRangeRelEndpoint(srcEntry);
        validateDailyRangeRelEndpoint(dstEntry);

        // For foreign-backed rel tables, validate that FROM and TO are foreign tables
        if (scanFunction.has_value()) {
            // Both must be foreign tables
            if (srcEntry->getType() != CatalogEntryType::FOREIGN_TABLE_ENTRY ||
                dstEntry->getType() != CatalogEntryType::FOREIGN_TABLE_ENTRY) {
                throw BinderException("Foreign-backed rel tables require both FROM and TO tables "
                                      "to be foreign tables.");
            }
            // Extract database names from qualified table names
            auto srcDotPos = srcTableName.find('.');
            auto dstDotPos = dstTableName.find('.');
            if (srcDotPos == std::string::npos || dstDotPos == std::string::npos) {
                throw BinderException(
                    "Foreign-backed rel tables require qualified table names (database.table).");
            }
            auto srcDbName = srcTableName.substr(0, srcDotPos);
            auto dstDbName = dstTableName.substr(0, dstDotPos);
            if (srcDbName != dstDbName) {
                throw BinderException(
                    std::format("Cannot create rel table with FROM and TO tables from different "
                                "databases. FROM is from '{}', TO is from '{}'.",
                        srcDbName, dstDbName));
            }
        }

        auto getEntryStorageFormat = [](TableCatalogEntry* entry) {
            if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
                auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
                return std::pair{nodeEntry->getStorageFormat(), nodeEntry->getStorageFormatName()};
            }
            return std::pair{StorageFormat::NONE, std::string{}};
        };
        const auto [srcStorageFormat, srcStorageFormatName] = getEntryStorageFormat(srcEntry);
        const auto [dstStorageFormat, dstStorageFormatName] = getEntryStorageFormat(dstEntry);

        // We don't allow mixing columnar-format tables with tables of another format.
        // A rel table must use the same storage format as the node tables it connects:
        // native with native, icebug-disk with icebug-disk, and an extension format
        // (e.g. lance) only with the same extension format. Core compares the format
        // enum plus the external format name without enumerating extension names.
        if (!StorageFormatUtils::equals(storageFormat, storageFormatName, srcStorageFormat,
                srcStorageFormatName) ||
            !StorageFormatUtils::equals(storageFormat, storageFormatName, dstStorageFormat,
                dstStorageFormatName)) {
            const auto oddFormat = !StorageFormatUtils::equals(storageFormat, storageFormatName,
                                       StorageFormat::NONE, "") ?
                                       std::pair{storageFormat, storageFormatName} :
                                   !StorageFormatUtils::equals(srcStorageFormat,
                                       srcStorageFormatName, StorageFormat::NONE, "") ?
                                       std::pair{srcStorageFormat, srcStorageFormatName} :
                                       std::pair{dstStorageFormat, dstStorageFormatName};
            const auto oddName = StorageFormatUtils::displayName(oddFormat.first, oddFormat.second);
            throw BinderException(std::format("Cannot mix {} tables with non-{} tables in CREATE "
                                              "REL TABLE.",
                oddName, oddName));
        }

        // Use the actual shadow table IDs, not FOREIGN_TABLE_ID
        // The shadow tables allow the query planner to distinguish between different node tables
        // A partitioned parent resolves to its partition subgraphs (one pair per partition).
        for (auto* srcEndpoint : resolveRelEndpoints(catalog, transaction, srcEntry)) {
            for (auto* dstEndpoint : resolveRelEndpoints(catalog, transaction, dstEntry)) {
                auto srcTableID = srcEndpoint->getTableID();
                auto dstTableID = dstEndpoint->getTableID();
                NodeTableIDPair pair{srcTableID, dstTableID};
                if (nodePairsSet.contains(pair)) {
                    throw BinderException(std::format("Found duplicate FROM-TO {}-{} pairs.",
                        srcTableName, dstTableName));
                }
                nodePairsSet.insert(pair);
                const auto& connectionMultiplicity = connection.relMultiplicity.has_value() ?
                                                         *connection.relMultiplicity :
                                                         extraInfo.relMultiplicity;
                relTableInfos.emplace_back(pair,
                    RelMultiplicityUtils::getFwd(connectionMultiplicity),
                    RelMultiplicityUtils::getBwd(connectionMultiplicity));
            }
        }
    }
    auto boundExtraInfo =
        std::make_unique<BoundExtraCreateRelTableGroupInfo>(std::move(propertyDefinitions),
            srcMultiplicity, dstMultiplicity, storageDirection, std::move(relTableInfos),
            std::move(storage), std::move(storageFormat), std::move(scanFunction),
            std::move(scanBindData), std::move(foreignDatabaseName), std::move(storageFormatName));
    return BoundCreateTableInfo(CatalogEntryType::REL_GROUP_ENTRY, target.tableName,
        info->onConflict, std::move(boundExtraInfo), clientContext->useInternalCatalogEntry(),
        false /* hasParent */, target.dbName);
}

std::unique_ptr<BoundStatement> Binder::bindCreateTable(const Statement& statement) {
    auto& createTable = statement.constCast<CreateTable>();
    if (createTable.getSource()) {
        return bindCreateTableAs(createTable);
    }
    auto boundCreateInfo = bindCreateTableInfo(createTable.getInfo());
    return std::make_unique<BoundCreateTable>(std::move(boundCreateInfo),
        BoundStatementResult::createSingleStringColumnResult());
}

std::unique_ptr<BoundStatement> Binder::bindCreateIndex(const Statement& statement) {
    auto& createIndex = statement.constCast<CreateIndex>();
    auto& info = createIndex.getInfo();
    auto indexType = info.indexType;
    StringUtils::toUpper(indexType);
    auto indexTypeOptional = storage::StorageManager::Get(*clientContext)->getIndexType(indexType);
    if (!indexTypeOptional.has_value()) {
        throw BinderException(std::format("Index type {} does not exist.", info.indexType));
    }
    const auto& registeredIndexType = indexTypeOptional.value().get();
    if (registeredIndexType.constraintType != storage::IndexConstraintType::PRIMARY) {
        throw BinderException(
            std::format("Only primary-key indexes are supported by CREATE INDEX."));
    }
    auto catalog = Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    validateTableExistence(*clientContext, info.tableName);
    auto tableEntry = catalog->getTableCatalogEntry(transaction, info.tableName);
    validateNodeTableType(tableEntry);
    validateColumnExistence(tableEntry, info.propertyName);
    auto nodeTableEntry = tableEntry->ptrCast<NodeTableCatalogEntry>();
    if (!nodeTableEntry->getStorage().empty() ||
        nodeTableEntry->getStorageFormat() != StorageFormat::NONE) {
        throw BinderException("CREATE INDEX is only supported on native node tables.");
    }
    // A partitioned parent holds no physical storage, and each partition owns its own
    // StorageManager in PartitionStorageRegistry, so CreateIndex cannot target either yet.
    if (nodeTableEntry->isPartitioned() || nodeTableEntry->isPartitionChild()) {
        throw BinderException("CREATE INDEX is not supported on partitioned node tables yet. "
                              "Create the index on a non-partitioned table instead.");
    }
    const auto isPrimaryIndex =
        StringUtils::caseInsensitiveEquals(nodeTableEntry->getPrimaryKeyName(), info.propertyName);
    const auto isArtIndex = StringUtils::caseInsensitiveEquals(indexType,
        storage::ArtPrimaryKeyIndex::getIndexType().typeName);
    if (!isPrimaryIndex && !isArtIndex) {
        throw BinderException(std::format(
            "{} indexes are currently supported only on node primary keys.", indexType));
    }
    auto boundOptions = bindParsingOptions(info.options);
    if (!boundOptions.empty()) {
        throw BinderException(std::format("CREATE {} INDEX does not support OPTIONS.", indexType));
    }
    auto& property = tableEntry->getProperty(info.propertyName);
    std::vector<PropertyDefinition> propertyDefinitions;
    propertyDefinitions.push_back(property.copy());
    if (isPrimaryIndex) {
        validatePrimaryKey(property.getName(), propertyDefinitions);
    }
    auto indexName = info.indexName.empty() ? std::string(storage::PrimaryKeyIndex::DEFAULT_NAME) :
                                              info.indexName;
    if (info.onConflict == ConflictAction::ON_CONFLICT_THROW) {
        const auto indexNameExists =
            catalog->containsIndex(transaction, tableEntry->getTableID(), indexName);
        const auto indexedPropertyExists = catalog->containsIndex(transaction,
            tableEntry->getTableID(), tableEntry->getPropertyID(property.getName()));
        if (indexNameExists || indexedPropertyExists) {
            const auto existingIndexName =
                indexNameExists ?
                    indexName :
                    getExistingIndexName(catalog, transaction, tableEntry->getTableID(),
                        tableEntry->getPropertyID(property.getName()));
            throw BinderException(existingIndexName + " already exists in catalog.");
        }
    }
    BoundCreateIndexInfo boundInfo{indexType, std::move(indexName), info.tableName,
        tableEntry->getTableID(), property.getName(), tableEntry->getPropertyID(property.getName()),
        tableEntry->getColumnID(property.getName()), property.getType().getPhysicalType(),
        isPrimaryIndex, info.onConflict};
    return std::make_unique<BoundCreateIndex>(std::move(boundInfo));
}

std::string BoundCreateConstraintInfo::toString() const {
    std::string props;
    for (auto i = 0u; i < propertyNames.size(); i++) {
        props += (i == 0 ? "" : ", ") + propertyNames[i];
    }
    return std::format("CONSTRAINT {} ON {}({})", constraintName, tableName, props);
}

std::unique_ptr<BoundStatement> Binder::bindCreateConstraint(const Statement& statement) {
    auto& createConstraint = statement.constCast<CreateConstraint>();
    auto& info = createConstraint.getInfo();
    auto catalog = Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    validateTableExistence(*clientContext, info.tableName);
    auto tableEntry = catalog->getTableCatalogEntry(transaction, info.tableName);
    if (tableEntry->getType() != CatalogEntryType::NODE_TABLE_ENTRY &&
        tableEntry->getType() != CatalogEntryType::REL_GROUP_ENTRY) {
        throw BinderException("CREATE CONSTRAINT is only supported on native node and rel tables.");
    }
    // Immutable columnar formats manage their own storage layout; scan-based enforcement
    // does not cover them. BWD-only rel storage is rejected too: the engine cannot
    // address it through the directional table data used by the scans.
    if (tableEntry->getTableType() == common::TableType::REL) {
        auto directions = tableEntry->ptrCast<RelGroupCatalogEntry>()->getRelDataDirections();
        if (std::find(directions.begin(), directions.end(), common::RelDataDirection::FWD) ==
            directions.end()) {
            throw BinderException("CREATE CONSTRAINT is not supported on rel tables without "
                                  "forward storage direction.");
        }
    }
    if (tableEntry->getTableType() == common::TableType::NODE) {
        if (tableEntry->ptrCast<NodeTableCatalogEntry>()->getStorageFormat() !=
            common::StorageFormat::NONE) {
            throw BinderException("CREATE CONSTRAINT is only supported on native tables.");
        }
    } else {
        if (tableEntry->ptrCast<RelGroupCatalogEntry>()->getStorageFormat() !=
            common::StorageFormat::NONE) {
            throw BinderException("CREATE CONSTRAINT is only supported on native tables.");
        }
    }
    // Writes to a partitioned parent route to its partition subgraphs, so a constraint
    // bound to the parent (or to an individual child) would silently enforce nothing.
    if (tableEntry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
        auto* nodeEntry = tableEntry->ptrCast<NodeTableCatalogEntry>();
        if (nodeEntry->isPartitioned() || nodeEntry->isPartitionChild()) {
            throw BinderException("CREATE CONSTRAINT is not supported on partitioned node "
                                  "tables yet. Create the constraint on a non-partitioned "
                                  "table instead.");
        }
    }
    const auto isRelTable = tableEntry->getType() == CatalogEntryType::REL_GROUP_ENTRY;
    if (info.isRelConstraint != isRelTable) {
        throw BinderException(std::format("CREATE CONSTRAINT on {} must use a {} pattern.",
            info.tableName, isRelTable ? "relationship" : "node"));
    }
    if (info.onConflict == ConflictAction::ON_CONFLICT_THROW &&
        catalog->containsConstraint(transaction, info.constraintName)) {
        throw BinderException(std::format("Constraint {} already exists.", info.constraintName));
    }
    // Endpoint references (src/dst) are only meaningful on rel patterns. They resolve to
    // the edge's endpoints unless the table defines a real property with that name, in
    // which case the property wins and the endpoint is not referenceable.
    auto resolveEndpoint = [&](const std::string& propertyName,
                               std::optional<common::property_id_t>& endpointID) -> bool {
        if (!info.isRelConstraint) {
            return false;
        }
        if (common::StringUtils::caseInsensitiveEquals(propertyName, "src")) {
            endpointID = ConstraintCatalogEntry::SRC_ENDPOINT_ID;
        } else if (common::StringUtils::caseInsensitiveEquals(propertyName, "dst")) {
            endpointID = ConstraintCatalogEntry::DST_ENDPOINT_ID;
        } else {
            return false;
        }
        return !tableEntry->containsProperty(propertyName);
    };
    std::vector<common::property_id_t> propertyIDs;
    case_insensitve_set_t seenProperties;
    for (auto& propertyName : info.propertyNames) {
        std::optional<common::property_id_t> endpointID;
        if (resolveEndpoint(propertyName, endpointID)) {
            if (!seenProperties.insert("\x00endpoint:" + propertyName).second) {
                throw BinderException(
                    std::format("Duplicated property {} in CREATE CONSTRAINT.", propertyName));
            }
            propertyIDs.push_back(*endpointID);
            continue;
        }
        validateColumnExistence(tableEntry, propertyName);
        if (!seenProperties.insert(propertyName).second) {
            throw BinderException(
                std::format("Duplicated property {} in CREATE CONSTRAINT.", propertyName));
        }
        propertyIDs.push_back(tableEntry->getPropertyID(propertyName));
    }
    BoundCreateConstraintInfo boundInfo{info.constraintName, info.tableName,
        tableEntry->getTableID(), info.isRelConstraint, info.propertyNames, std::move(propertyIDs),
        info.onConflict};
    return std::make_unique<BoundCreateConstraint>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindDropConstraint(const Statement& statement) {
    auto& dropConstraint = statement.constCast<DropConstraint>();
    auto& info = dropConstraint.getInfo();
    if (info.onConflict == ConflictAction::ON_CONFLICT_THROW) {
        auto catalog = Catalog::Get(*clientContext);
        auto transaction = transaction::Transaction::Get(*clientContext);
        if (!catalog->containsConstraint(transaction, info.constraintName)) {
            throw BinderException(
                std::format("Constraint {} does not exist.", info.constraintName));
        }
    }
    return std::make_unique<BoundDropConstraint>(
        BoundDropConstraintInfo{info.constraintName, info.onConflict});
}

std::unique_ptr<BoundStatement> Binder::bindShowConstraints(const Statement& /*statement*/) {
    ParsedFunctionExpression funcExpr(std::string{function::ShowConstraintsFunction::name},
        false /* isDistinct */);
    auto boundTableFunction =
        bindTableFunc(funcExpr.getFunctionName(), funcExpr, {} /* yieldVariables */);
    // A bare SHOW CONSTRAINTS has no RETURN clause, so expose the table function's output
    // columns as the statement result (like CALL ... RETURN * would).
    auto result = std::make_unique<BoundStandaloneCallFunction>(std::move(boundTableFunction));
    auto statementResult = result->getStatementResultUnsafe();
    for (auto& column : result->getBindData()->columns) {
        auto name = column->getAlias();
        if (name.empty()) {
            name = column->toString();
        }
        statementResult->addColumn(name, column);
    }
    return result;
}

std::unique_ptr<BoundStatement> Binder::bindCreateTableAs(const Statement& statement) {
    auto& createTable = statement.constCast<CreateTable>();
    auto boundInnerQuery = bindQuery(*createTable.getSource()->statement.get());
    auto innerQueryResult = boundInnerQuery->getStatementResult();
    auto columnNames = innerQueryResult->getColumnNames();
    auto columnTypes = innerQueryResult->getColumnTypes();
    std::vector<PropertyDefinition> propertyDefinitions;
    propertyDefinitions.reserve(columnNames.size());
    for (size_t i = 0; i < columnNames.size(); ++i) {
        propertyDefinitions.emplace_back(
            ColumnDefinition(std::string(columnNames[i]), columnTypes[i].copy()));
    }
    if (columnNames.empty()) {
        throw BinderException("Subquery returns no columns");
    }
    auto createInfo = createTable.getInfo();
    switch (createInfo->type) {
    case TableType::NODE: {
        // first column is primary key column temporarily for now
        auto pkName = columnNames[0];
        validatePrimaryKey(pkName, propertyDefinitions);
        auto boundCopyFromInfo = bindCopyNodeFromInfo(createInfo->tableName, propertyDefinitions,
            createTable.getSource(), options_t{}, columnNames, columnTypes, false /* byColumn */);
        auto boundExtraInfo =
            std::make_unique<BoundExtraCreateNodeTableInfo>(pkName, std::move(propertyDefinitions));
        auto boundCreateInfo = BoundCreateTableInfo(CatalogEntryType::NODE_TABLE_ENTRY,
            createInfo->tableName, createInfo->onConflict, std::move(boundExtraInfo),
            clientContext->useInternalCatalogEntry());
        auto boundCreateTable = std::make_unique<BoundCreateTable>(std::move(boundCreateInfo),
            BoundStatementResult::createSingleStringColumnResult());
        boundCreateTable->setCopyInfo(std::move(boundCopyFromInfo));
        return boundCreateTable;
    }
    case TableType::REL: {
        auto& extraInfo = createInfo->extraInfo->constCast<ExtraCreateRelTableGroupInfo>();
        // Currently we don't support multiple from/to pairs for create rel table as
        if (extraInfo.connections.size() > 1) {
            throw BinderException(
                "Multiple FROM/TO pairs are not supported for CREATE REL TABLE AS.");
        }
        propertyDefinitions.insert(propertyDefinitions.begin(),
            PropertyDefinition(ColumnDefinition(InternalKeyword::ID, LogicalType::INTERNAL_ID())));
        auto catalog = Catalog::Get(*clientContext);
        auto transaction = transaction::Transaction::Get(*clientContext);
        auto fromTable =
            catalog->getTableCatalogEntry(transaction, extraInfo.connections[0].srcTableName)
                ->ptrCast<NodeTableCatalogEntry>();
        auto toTable =
            catalog->getTableCatalogEntry(transaction, extraInfo.connections[0].dstTableName)
                ->ptrCast<NodeTableCatalogEntry>();
        auto boundCreateInfo = bindCreateRelTableGroupInfo(createInfo);
        auto boundCopyFromInfo = bindCopyRelFromInfo(createInfo->tableName, propertyDefinitions,
            createTable.getSource(), options_t{}, columnNames, columnTypes, fromTable, toTable);
        boundCreateInfo.extraInfo->ptrCast<BoundExtraCreateTableInfo>()->propertyDefinitions =
            std::move(propertyDefinitions);
        auto boundCreateTable = std::make_unique<BoundCreateTable>(std::move(boundCreateInfo),
            BoundStatementResult::createSingleStringColumnResult());
        boundCreateTable->setCopyInfo(std::move(boundCopyFromInfo));
        return boundCreateTable;
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

std::unique_ptr<BoundStatement> Binder::bindCreateType(const Statement& statement) const {
    auto createType = statement.constPtrCast<CreateType>();
    auto name = createType->getName();
    LogicalType type = LogicalType::convertFromString(createType->getDataType(), clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    if (Catalog::Get(*clientContext)->containsType(transaction, name)) {
        throw BinderException{std::format("Duplicated type name: {}.", name)};
    }
    return std::make_unique<BoundCreateType>(std::move(name), std::move(type));
}

std::unique_ptr<BoundStatement> Binder::bindCreateSequence(const Statement& statement) const {
    auto& createSequence = statement.constCast<CreateSequence>();
    auto info = createSequence.getInfo();
    auto sequenceName = info.sequenceName;
    int64_t startWith = 0;
    int64_t increment = 0;
    int64_t minValue = 0;
    int64_t maxValue = 0;
    auto transaction = transaction::Transaction::Get(*clientContext);
    switch (info.onConflict) {
    case ConflictAction::ON_CONFLICT_THROW: {
        if (Catalog::Get(*clientContext)->containsSequence(transaction, sequenceName)) {
            throw BinderException(sequenceName + " already exists in catalog.");
        }
    } break;
    default:
        break;
    }
    auto literal = string_t{info.increment.c_str(), info.increment.length()};
    if (!function::CastString::tryCast(literal, increment)) {
        throw BinderException("Out of bounds: SEQUENCE accepts integers within INT64.");
    }
    if (increment == 0) {
        throw BinderException("INCREMENT must be non-zero.");
    }

    if (info.minValue == "") {
        minValue = increment > 0 ? 1 : std::numeric_limits<int64_t>::min();
    } else {
        literal = string_t{info.minValue.c_str(), info.minValue.length()};
        if (!function::CastString::tryCast(literal, minValue)) {
            throw BinderException("Out of bounds: SEQUENCE accepts integers within INT64.");
        }
    }
    if (info.maxValue == "") {
        maxValue = increment > 0 ? std::numeric_limits<int64_t>::max() : -1;
    } else {
        literal = string_t{info.maxValue.c_str(), info.maxValue.length()};
        if (!function::CastString::tryCast(literal, maxValue)) {
            throw BinderException("Out of bounds: SEQUENCE accepts integers within INT64.");
        }
    }
    if (info.startWith == "") {
        startWith = increment > 0 ? minValue : maxValue;
    } else {
        literal = string_t{info.startWith.c_str(), info.startWith.length()};
        if (!function::CastString::tryCast(literal, startWith)) {
            throw BinderException("Out of bounds: SEQUENCE accepts integers within INT64.");
        }
    }

    if (maxValue < minValue) {
        throw BinderException("SEQUENCE MAXVALUE should be greater than or equal to MINVALUE.");
    }
    if (startWith < minValue || startWith > maxValue) {
        throw BinderException("SEQUENCE START value should be between MINVALUE and MAXVALUE.");
    }

    auto boundInfo = BoundCreateSequenceInfo(sequenceName, startWith, increment, minValue, maxValue,
        info.cycle, info.onConflict, false /* isInternal */);
    return std::make_unique<BoundCreateSequence>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindDrop(const Statement& statement) const {
    auto& drop = statement.constCast<Drop>();
    auto dropInfo = drop.getDropInfo();
    if (dropInfo.dropType == DropType::TABLE) {
        auto target = resolveDDLTargetCatalog(clientContext, dropInfo.name);
        dropInfo.name = std::move(target.tableName);
        dropInfo.dbName = std::move(target.dbName);
    }
    return std::make_unique<BoundDrop>(std::move(dropInfo));
}

static void validateImmutableColumnarTable(main::ClientContext* clientContext,
    const DDLTargetCatalog& target) {
    auto catalog = target.catalog;
    auto transaction = transaction::Transaction::Get(*clientContext);

    if (!catalog->containsTable(transaction, target.tableName)) {
        return;
    }

    auto tableEntry = catalog->getTableCatalogEntry(transaction, target.tableName);
    StorageFormat storageFormat = StorageFormat::NONE;
    std::string storageFormatName;

    if (tableEntry->getTableType() == common::TableType::NODE) {
        auto* nodeEntry = tableEntry->ptrCast<NodeTableCatalogEntry>();
        storageFormat = nodeEntry->getStorageFormat();
        storageFormatName = nodeEntry->getStorageFormatName();
    } else if (tableEntry->getTableType() == common::TableType::REL) {
        auto* relEntry = tableEntry->ptrCast<RelGroupCatalogEntry>();
        storageFormat = relEntry->getStorageFormat();
        storageFormatName = relEntry->getStorageFormatName();
    }

    if (storageFormat != StorageFormat::NONE) {
        throw BinderException(std::format("Cannot alter table {}: {} tables are immutable.",
            target.tableName, StorageFormatUtils::displayName(storageFormat, storageFormatName)));
    }
}

std::unique_ptr<BoundStatement> Binder::bindAlter(const Statement& statement) {
    auto& alter = statement.constCast<Alter>();
    auto target = resolveDDLTargetCatalog(clientContext, alter.getInfo()->tableName);

    // we don't support alter operations on immutable columnar tables
    validateImmutableColumnarTable(clientContext, target);

    // Partitioned tables have restricted ALTER support until ALTER propagation to partition
    // subgraphs lands: only RENAME (which renames the <parent>_p<i> partitions along with the
    // parent) and COMMENT are accepted on the parent, and partitions cannot be altered
    // directly at all - they are managed by their partitioned parent.
    if (target.dbName.empty()) {
        auto* catalog = target.catalog;
        auto* transaction = transaction::Transaction::Get(*clientContext);
        const auto& tableName = target.tableName;
        if (catalog->containsTable(transaction, tableName)) {
            auto* entry = catalog->getTableCatalogEntry(transaction, tableName);
            if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
                auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
                if (nodeEntry->isPartitionChild()) {
                    auto* parent =
                        catalog->getTableCatalogEntry(transaction, nodeEntry->getParentTableID());
                    throw BinderException(std::format(
                        "Cannot ALTER partition {}: it is managed by partitioned table {}.",
                        tableName, parent->getName()));
                }
                if (nodeEntry->isPartitioned() && alter.getInfo()->type != AlterType::RENAME &&
                    alter.getInfo()->type != AlterType::COMMENT) {
                    throw BinderException(std::format(
                        "Cannot ALTER partitioned table {}: ALTER on a partitioned table is not "
                        "supported yet. Drop and recreate the table instead.",
                        tableName));
                }
            }
        }
    }

    switch (alter.getInfo()->type) {
    case AlterType::RENAME: {
        return bindRenameTable(statement);
    }
    case AlterType::ADD_PROPERTY: {
        return bindAddProperty(statement);
    }
    case AlterType::DROP_PROPERTY: {
        return bindDropProperty(statement);
    }
    case AlterType::RENAME_PROPERTY: {
        return bindRenameProperty(statement);
    }
    case AlterType::COMMENT: {
        return bindCommentOn(statement);
    }
    case AlterType::SET_SORTED_BY: {
        return bindSetSortedBy(statement);
    }
    case AlterType::ADD_FROM_TO_CONNECTION:
    case AlterType::DROP_FROM_TO_CONNECTION: {
        return bindAlterFromToConnection(statement);
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

std::unique_ptr<BoundStatement> Binder::bindRenameTable(const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = dynamic_cast_checked<ExtraRenameTableInfo*>(info->extraInfo.get());
    auto newName = extraInfo->newName;
    auto boundExtraInfo = std::make_unique<BoundExtraRenameTableInfo>(newName);
    auto boundInfo = BoundAlterInfo(AlterType::RENAME, target.tableName, std::move(boundExtraInfo),
        info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

// An endpoint key part (src/dst) is stored by REQUIRE name and resolved at bind time, with
// a real property of the same name winning. If the table later gains such a property via
// ADD or RENAME ... TO, the next bind (e.g. on IMPORT DATABASE, which replays the
// exported r.src spelling) would silently switch the constraint from the endpoint to the
// property. Keep the names unambiguous by rejecting those schema changes while an
// endpoint constraint exists on the table.
static void validateNoEndpointNameConflict(const main::ClientContext* clientContext,
    const DDLTargetCatalog& target, const std::string& propertyName) {
    if (!common::StringUtils::caseInsensitiveEquals(propertyName, "src") &&
        !common::StringUtils::caseInsensitiveEquals(propertyName, "dst")) {
        return;
    }
    auto* catalog = target.catalog;
    auto* transaction = transaction::Transaction::Get(*clientContext);
    if (!catalog->containsTable(transaction, target.tableName)) {
        return;
    }
    auto* tableEntry = catalog->getTableCatalogEntry(transaction, target.tableName);
    if (tableEntry->getType() != CatalogEntryType::REL_GROUP_ENTRY) {
        return;
    }
    for (auto* constraint : catalog->getConstraintEntries(transaction, tableEntry->getTableID())) {
        for (auto propertyID : constraint->getPropertyIDs()) {
            if (ConstraintCatalogEntry::isEndpointPropertyID(propertyID)) {
                throw BinderException(std::format(
                    "Cannot add or rename a property to {} in table {} because it conflicts "
                    "with the {} endpoint of unique constraint {}. Drop the constraint first "
                    "or choose a different name.",
                    propertyName, target.tableName, propertyName, constraint->getConstraintName()));
            }
        }
    }
}

std::unique_ptr<BoundStatement> Binder::bindAddProperty(const Statement& statement) {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->ptrCast<ExtraAddPropertyInfo>();
    auto propertyName = extraInfo->propertyName;
    validateNoEndpointNameConflict(clientContext, target, propertyName);
    auto type = LogicalType::convertFromString(extraInfo->dataType, clientContext);
    auto columnDefinition = ColumnDefinition(propertyName, type.copy());
    auto defaultExpr =
        resolvePropertyDefault(extraInfo->defaultValue.get(), type, target.tableName, propertyName);
    auto boundDefault = expressionBinder.bindExpression(*defaultExpr);
    boundDefault = expressionBinder.implicitCastIfNecessary(boundDefault, type);
    if (ConstantExpressionVisitor::needFold(*boundDefault)) {
        boundDefault = expressionBinder.foldExpression(boundDefault);
    }
    auto propertyDefinition =
        PropertyDefinition(std::move(columnDefinition), std::move(defaultExpr));
    auto boundExtraInfo = std::make_unique<BoundExtraAddPropertyInfo>(std::move(propertyDefinition),
        std::move(boundDefault));
    auto boundInfo = BoundAlterInfo(AlterType::ADD_PROPERTY, target.tableName,
        std::move(boundExtraInfo), info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindDropProperty(const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->constPtrCast<ExtraDropPropertyInfo>();
    auto propertyName = extraInfo->propertyName;
    auto catalog = target.catalog;
    auto transaction = transaction::Transaction::Get(*clientContext);
    if (catalog->containsTable(transaction, target.tableName)) {
        auto* tableEntry = catalog->getTableCatalogEntry(transaction, target.tableName);
        if (tableEntry->containsProperty(propertyName)) {
            const auto propertyID = tableEntry->getPropertyID(propertyName);
            for (auto* constraint :
                catalog->getConstraintEntries(transaction, tableEntry->getTableID())) {
                if (constraint->containsPropertyID(propertyID)) {
                    throw BinderException(std::format(
                        "Cannot drop property {} in table {} because it is used in unique "
                        "constraint {}. Drop the constraint first.",
                        propertyName, target.tableName, constraint->getConstraintName()));
                }
            }
        }
    }
    auto boundExtraInfo = std::make_unique<BoundExtraDropPropertyInfo>(propertyName);
    auto boundInfo = BoundAlterInfo(AlterType::DROP_PROPERTY, target.tableName,
        std::move(boundExtraInfo), info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindRenameProperty(const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->constPtrCast<ExtraRenamePropertyInfo>();
    auto propertyName = extraInfo->propertyName;
    auto newName = extraInfo->newName;
    validateNoEndpointNameConflict(clientContext, target, newName);
    auto boundExtraInfo = std::make_unique<BoundExtraRenamePropertyInfo>(newName, propertyName);
    auto boundInfo = BoundAlterInfo(AlterType::RENAME_PROPERTY, target.tableName,
        std::move(boundExtraInfo), info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindCommentOn(const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->constPtrCast<ExtraCommentInfo>();
    auto comment = extraInfo->comment;
    auto boundExtraInfo = std::make_unique<BoundExtraCommentInfo>(comment);
    auto boundInfo = BoundAlterInfo(AlterType::COMMENT, target.tableName, std::move(boundExtraInfo),
        info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindSetSortedBy(const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->constPtrCast<ExtraSetSortedByInfo>();
    auto tableName = target.tableName;
    auto catalog = target.catalog;
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto tableEntry = catalog->getTableCatalogEntry(transaction, tableName);
    std::vector<BoundSortedByProperty> properties;
    properties.reserve(extraInfo->properties.size());
    if (tableEntry->getTableType() == common::TableType::REL) {
        // Rel-table sorted-by is structural: the CSR adjacency lists must be
        // sorted by (FROM ASC, TO ASC), where FROM and TO are the source and
        // destination endpoints of the relation. They are reserved structural
        // names — they are NOT rel properties, so they bypass
        // validateColumnExistence. Only the CSR form is meaningful for rel
        // tables (the non-CSR sorted-by is a node-table feature).
        if (!extraInfo->csr) {
            throw BinderException(
                std::format("SORTED BY on rel table {} requires the CSR clause.", tableName));
        }
        if (extraInfo->properties.size() != 2 ||
            !common::StringUtils::caseInsensitiveEquals(extraInfo->properties[0].propertyName,
                "FROM") ||
            !extraInfo->properties[0].ascending ||
            !common::StringUtils::caseInsensitiveEquals(extraInfo->properties[1].propertyName,
                "TO") ||
            !extraInfo->properties[1].ascending) {
            throw BinderException(std::format(
                "CSR on rel table {} requires SORTED BY (FROM ASC, TO ASC).", tableName));
        }
        for (auto& property : extraInfo->properties) {
            properties.push_back(BoundSortedByProperty{property.propertyName, property.ascending});
        }
    } else {
        validateNodeTableType(tableEntry);
        for (auto& property : extraInfo->properties) {
            validateColumnExistence(tableEntry, property.propertyName);
            properties.push_back(BoundSortedByProperty{property.propertyName, property.ascending});
        }
    }
    auto boundExtraInfo =
        std::make_unique<BoundExtraSetSortedByInfo>(std::move(properties), extraInfo->csr);
    auto boundInfo = BoundAlterInfo(AlterType::SET_SORTED_BY, tableName, std::move(boundExtraInfo),
        info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

std::unique_ptr<BoundStatement> Binder::bindAlterFromToConnection(
    const Statement& statement) const {
    auto& alter = statement.constCast<Alter>();
    auto info = alter.getInfo();
    auto target = resolveDDLTargetCatalog(clientContext, info->tableName);
    auto extraInfo = info->extraInfo->constPtrCast<ExtraAddFromToConnection>();
    auto tableName = target.tableName;
    // Only a rel table has FROM/TO connections; Alter would cast any other entry to one.
    auto catalog = target.catalog;
    auto transaction = transaction::Transaction::Get(*clientContext);
    if (catalog->containsTable(transaction, tableName) &&
        catalog->getTableCatalogEntry(transaction, tableName)->getType() !=
            CatalogEntryType::REL_GROUP_ENTRY) {
        throw BinderException(std::format("{} is not of type REL.", tableName));
    }
    auto qualifyEndpoint = [&](const std::string& rawEndpoint) -> std::string {
        if (!target.dbName.empty() && rawEndpoint.find('.') == std::string::npos) {
            return target.dbName + "." + rawEndpoint;
        }
        return rawEndpoint;
    };
    auto [srcTableEntry, srcDbName] = bindNodeTableEntry(qualifyEndpoint(extraInfo->srcTableName));
    auto [dstTableEntry, dstDbName] = bindNodeTableEntry(qualifyEndpoint(extraInfo->dstTableName));
    if (!areRelEndpointDatabasesCompatible(clientContext, target, srcDbName, dstDbName)) {
        throw BinderException(
            std::format("Cannot alter relationship table '{}' in database '{}' with endpoints in "
                        "different databases ('{}', '{}').",
                target.tableName, target.dbName, srcDbName, dstDbName));
    }
    validateDailyRangeRelEndpoint(srcTableEntry);
    validateDailyRangeRelEndpoint(dstTableEntry);
    auto srcTableID = srcTableEntry->getTableID();
    auto dstTableID = dstTableEntry->getTableID();
    auto boundExtraInfo = std::make_unique<BoundExtraAlterFromToConnection>(srcTableID, dstTableID);
    auto boundInfo = BoundAlterInfo(info->type, tableName, std::move(boundExtraInfo),
        info->onConflict, target.dbName);
    return std::make_unique<BoundAlter>(std::move(boundInfo));
}

} // namespace binder
} // namespace lbug
