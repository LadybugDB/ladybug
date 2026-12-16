#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/query/query_graph_label_analyzer.h"
#include "binder/query/updating_clause/bound_delete_clause.h"
#include "binder/query/updating_clause/bound_insert_clause.h"
#include "binder/query/updating_clause/bound_merge_clause.h"
#include "binder/query/updating_clause/bound_set_clause.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/assert.h"
#include "common/exception/binder.h"
#include "common/json.h"
#include "common/json_utils.h"
#include "common/string_utils.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "main/database_manager.h"
#include "parser/expression/parsed_property_expression.h"
#include "parser/query/updating_clause/delete_clause.h"
#include "parser/query/updating_clause/insert_clause.h"
#include "parser/query/updating_clause/merge_clause.h"
#include "parser/query/updating_clause/set_clause.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::parser;
using namespace lbug::catalog;

namespace lbug {
namespace binder {

std::unique_ptr<BoundUpdatingClause> Binder::bindUpdatingClause(
    const UpdatingClause& updatingClause) {
    switch (updatingClause.getClauseType()) {
    case ClauseType::INSERT: {
        return bindInsertClause(updatingClause);
    }
    case ClauseType::MERGE: {
        return bindMergeClause(updatingClause);
    }
    case ClauseType::SET: {
        return bindSetClause(updatingClause);
    }
    case ClauseType::DELETE_: {
        return bindDeleteClause(updatingClause);
    }
    default:
        UNREACHABLE_CODE;
    }
}

static std::unordered_set<std::string> populatePatternsScope(const BinderScope& scope) {
    std::unordered_set<std::string> result;
    for (auto& expression : scope.getExpressions()) {
        if (ExpressionUtil::isNodePattern(*expression) ||
            ExpressionUtil::isRelPattern(*expression)) {
            result.insert(expression->toString());
        } else if (expression->expressionType == ExpressionType::VARIABLE) {
            if (scope.hasNodeReplacement(expression->toString())) {
                result.insert(expression->toString());
            }
        }
    }
    return result;
}

std::unique_ptr<BoundUpdatingClause> Binder::bindInsertClause(
    const UpdatingClause& updatingClause) {
    auto& insertClause = updatingClause.constCast<InsertClause>();
    auto patternsScope = populatePatternsScope(scope);
    // bindGraphPattern will update scope.
    auto boundGraphPattern = bindGraphPattern(insertClause.getPatternElementsRef());
    auto insertInfos = bindInsertInfos(boundGraphPattern.queryGraphCollection, patternsScope);
    return std::make_unique<BoundInsertClause>(std::move(insertInfos));
}

static expression_vector getColumnDataExprs(QueryGraphCollection& collection) {
    expression_vector exprs;
    for (auto i = 0u; i < collection.getNumQueryGraphs(); ++i) {
        auto queryGraph = collection.getQueryGraph(i);
        for (auto& pattern : queryGraph->getAllPatterns()) {
            for (auto& [_, rhs] : pattern->getPropertyDataExprRef()) {
                exprs.push_back(rhs);
            }
        }
    }
    return exprs;
}

static std::vector<std::shared_ptr<RelExpression>> getSelfLoopRels(
    const QueryGraphCollection& collection) {
    std::vector<std::shared_ptr<RelExpression>> rels;
    for (auto& rel : collection.getQueryRels()) {
        if (rel->isSelfLoop()) {
            rels.push_back(rel);
        }
    }
    return rels;
}

// Puts the node itself back as the end node of each self-loop rel after
// Binder::rewriteMatchPattern, and returns the copies the match needs.
static std::vector<BoundMergeClause::SelfLoopRel> takeMatchEndNodes(
    const std::vector<std::shared_ptr<RelExpression>>& selfLoopRels) {
    std::vector<BoundMergeClause::SelfLoopRel> result;
    for (auto& rel : selfLoopRels) {
        result.push_back({rel, rel->getDstNode()});
        rel->setDstNode(rel->getSrcNode());
    }
    return result;
}

std::unique_ptr<BoundUpdatingClause> Binder::bindMergeClause(const UpdatingClause& updatingClause) {
    auto& mergeClause = updatingClause.constCast<MergeClause>();
    auto patternsScope = populatePatternsScope(scope);
    // bindGraphPattern will update scope.
    auto boundGraphPattern = bindGraphPattern(mergeClause.getPatternElementsRef());
    auto columnDataExprs = getColumnDataExprs(boundGraphPattern.queryGraphCollection);
    auto selfLoopRels = getSelfLoopRels(boundGraphPattern.queryGraphCollection);
    // Rewrite key value pairs in MATCH clause as predicate
    rewriteMatchPattern(boundGraphPattern);
    auto matchEndNodes = takeMatchEndNodes(selfLoopRels);
    auto existenceMark =
        expressionBinder.createVariableExpression(LogicalType::BOOL(), std::string("__existence"));
    auto distinctMark =
        expressionBinder.createVariableExpression(LogicalType::BOOL(), std::string("__distinct"));
    auto createInfos = bindInsertInfos(boundGraphPattern.queryGraphCollection, patternsScope);
    auto boundMergeClause =
        std::make_unique<BoundMergeClause>(columnDataExprs, std::move(existenceMark),
            std::move(distinctMark), std::move(boundGraphPattern.queryGraphCollection),
            std::move(boundGraphPattern.where), std::move(createInfos));
    boundMergeClause->setSelfLoopRels(std::move(matchEndNodes));
    for (auto& setPropertyInfo : bindSetItems(mergeClause.getOnMatchSetItemsRef())) {
        boundMergeClause->addOnMatchSetPropertyInfo(std::move(setPropertyInfo));
    }
    for (auto& setPropertyInfo : bindSetItems(mergeClause.getOnCreateSetItemsRef())) {
        boundMergeClause->addOnCreateSetPropertyInfo(std::move(setPropertyInfo));
    }
    return boundMergeClause;
}

std::vector<BoundInsertInfo> Binder::bindInsertInfos(QueryGraphCollection& queryGraphCollection,
    const std::unordered_set<std::string>& patternsInScope_) {
    auto patternsInScope = patternsInScope_;
    std::vector<BoundInsertInfo> result;
    auto analyzer = QueryGraphLabelAnalyzer(*clientContext, true /* throwOnViolate */);
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraphUnsafe(i);
        // Ensure query graph does not violate declared schema.
        analyzer.pruneLabel(*queryGraph);
        for (auto j = 0u; j < queryGraph->getNumQueryNodes(); ++j) {
            auto node = queryGraph->getQueryNode(j);
            if (node->getVariableName().empty()) { // Always create anonymous node.
                bindInsertNode(node, result);
                continue;
            }
            if (patternsInScope.contains(node->getVariableName())) {
                continue;
            }
            patternsInScope.insert(node->getVariableName());
            bindInsertNode(node, result);
        }
        for (auto j = 0u; j < queryGraph->getNumQueryRels(); ++j) {
            auto rel = queryGraph->getQueryRel(j);
            if (rel->getVariableName().empty()) { // Always create anonymous rel.
                bindInsertRel(rel, result);
                continue;
            }
            if (patternsInScope.contains(rel->getVariableName())) {
                continue;
            }
            patternsInScope.insert(rel->getVariableName());
            bindInsertRel(rel, result);
        }
    }
    if (result.empty()) {
        throw BinderException("Cannot resolve any node or relationship to create.");
    }
    return result;
}

static void validatePrimaryKeyExistence(const NodeTableCatalogEntry* nodeTableEntry,
    const NodeExpression& node, const expression_vector& defaultExprs) {
    auto primaryKeyName = nodeTableEntry->getPrimaryKeyName();
    auto pkeyDefaultExpr = defaultExprs.at(nodeTableEntry->getPrimaryKeyID());
    if (!node.hasPropertyDataExpr(primaryKeyName) &&
        ExpressionUtil::isNullLiteral(*pkeyDefaultExpr)) {
        throw BinderException(std::format("Create node {} expects primary key {} as input.",
            node.toString(), primaryKeyName));
    }
}

void Binder::bindInsertNode(std::shared_ptr<NodeExpression> node,
    std::vector<BoundInsertInfo>& infos) {
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto useInternal = clientContext->useInternalCatalogEntry();
    auto dbManager = main::DatabaseManager::Get(*clientContext);
    auto defaultGraphCatalog = dbManager->getDefaultGraphCatalog();
    if (node->isEmpty()) {
        throw BinderException(
            "Create node " + node->toString() + " with empty node labels is not supported.");
    }
    if (node->getOriginalLabels().empty() && node->isMultiLabeled()) {
        // A bare identifier (e.g. CREATE (docs {id: 1})) parses as a variable name with zero
        // labels and binds against every node table. With more than one table this used to
        // fail with a misleading "multiple node labels" error even though no labels were
        // written; require an explicit label instead. A single table keeps the legacy
        // behavior of inserting into that table, which label-optional Cypher (e.g. the TCK
        // suite, where bare CREATE creates an unlabeled node) depends on.
        auto varName = node->getVariableName();
        if (varName.empty()) {
            throw BinderException("Create node requires exactly one label: use CREATE "
                                  "(:MyLabel {...}).");
        }
        throw BinderException("Create node " + varName +
                              " requires exactly one label: use CREATE (" + varName +
                              ":MyLabel {...}).");
    }
    if (node->isMultiLabeled()) {
        // A partitioned parent is resolved into its partition subgraphs for scanning. A write to
        // the parent therefore arrives here as a multi-labeled node whose entries are exactly the
        // partition subgraphs of one parent; keep it multi-labeled and route the row into the
        // correct partition at runtime (see NodeInsertExecutor). Any other multi-label write is
        // rejected.
        std::optional<common::table_id_t> parentTableID;
        bool onlyPartitionsOfSingleParent = true;
        for (auto i = 0u; i < node->getNumEntries(); i++) {
            auto* e = node->getEntry(i);
            if (e->getType() != CatalogEntryType::NODE_TABLE_ENTRY) {
                onlyPartitionsOfSingleParent = false;
                break;
            }
            auto parentID = e->ptrCast<NodeTableCatalogEntry>()->getParentTableID();
            if (parentID == common::INVALID_TABLE_ID) {
                onlyPartitionsOfSingleParent = false;
                break;
            }
            if (!parentTableID.has_value()) {
                parentTableID = parentID;
            } else if (*parentTableID != parentID) {
                onlyPartitionsOfSingleParent = false;
                break;
            }
        }
        if (!onlyPartitionsOfSingleParent) {
            throw BinderException(
                "Create node " + node->toString() + " with multiple node labels is not supported.");
        }
    }
    DASSERT(node->getNumEntries() >= 1);
    auto entry = node->getEntry(0);
    DASSERT(entry->getTableType() == TableType::NODE);
    bool isAnyGraph = false;
    if (defaultGraphCatalog != nullptr &&
        defaultGraphCatalog->containsTable(transaction, "_nodes", useInternal)) {
        isAnyGraph = entry->getTableID() ==
                     defaultGraphCatalog->getTableCatalogEntry(transaction, "_nodes", useInternal)
                         ->getTableID();
    }

    auto insertInfo = BoundInsertInfo(TableType::NODE, node);
    for (auto& property : node->getPropertyExpressions()) {
        if (property->hasProperty(entry->getTableID())) {
            insertInfo.columnExprs.push_back(property);
        }
    }

    if (isAnyGraph) {
        // For ANY graphs, the _nodes table has columns: id (SERIAL), label (STRING[]), data
        // (JSON)
        // The id is auto-populated by the serial default
        // We need to build columnDataExprs for: [id_default, label, data]

        // Property expressions are already bound - just reference them
        const auto& boundPropertyExprs = node->getPropertyDataExprRef();

        // Build columnDataExprs for _nodes table: [id, label, data]
        insertInfo.columnDataExprs.clear();

        // id column: use default (SERIAL)
        auto props = entry->getProperties();
        auto idDefaultExpr = expressionBinder.bindExpression(*props[0].defaultExpr);
        insertInfo.columnDataExprs.push_back(
            expressionBinder.implicitCastIfNecessary(idDefaultExpr, props[0].getType()));

        // label column (STRING[])
        auto originalLabels = node->getOriginalLabels();
        std::vector<std::unique_ptr<Value>> labels;
        if (!originalLabels.empty()) {
            labels.reserve(originalLabels.size());
            for (const auto& label : originalLabels) {
                labels.push_back(std::make_unique<Value>(LogicalType::STRING(), label));
            }
        } else {
            labels.push_back(std::make_unique<Value>(LogicalType::STRING(), entry->getName()));
        }
        auto labelValue = Value(LogicalType::LIST(LogicalType::STRING()), std::move(labels));
        auto boundLabelExpr = expressionBinder.createLiteralExpression(std::move(labelValue));
        insertInfo.columnDataExprs.push_back(boundLabelExpr);

        // data column: build JSON from bound property expressions
        json_extension::JsonMutWrapper mutWrapper;
        yyjson_mut_val* root = yyjson_mut_obj(mutWrapper.ptr);

        for (const auto& [propertyName, boundExpr] : boundPropertyExprs) {
            const LiteralExpression* literalExpr = nullptr;
            if (boundExpr->expressionType == common::ExpressionType::FUNCTION) {
                auto* scalarFunc = dynamic_cast<ScalarFunctionExpression*>(boundExpr.get());
                if (scalarFunc &&
                    (scalarFunc->getFunction().name == "CAST" ||
                        scalarFunc->getFunction().name == "CAST_TO_JSON") &&
                    !scalarFunc->getChildren().empty()) {
                    auto const& children = scalarFunc->getChildren();
                    literalExpr = dynamic_cast<LiteralExpression*>(children[0].get());
                } else {
                    literalExpr = dynamic_cast<LiteralExpression*>(boundExpr.get());
                }
            } else {
                literalExpr = dynamic_cast<LiteralExpression*>(boundExpr.get());
            }

            yyjson_mut_val* jsonVal = nullptr;
            if (literalExpr && !literalExpr->isNull()) {
                auto val = literalExpr->getValue();
                // Create a temporary ValueVector of size 1 and reuse json_extension::jsonify
                auto mm = storage::MemoryManager::Get(*clientContext);
                ValueVector tempVec(val.getDataType().copy(), mm);
                tempVec.state = DataChunkState::getSingleValueDataChunkState();
                tempVec.copyFromValue(0, val);
                jsonVal = json_extension::jsonify(mutWrapper, tempVec, 0);
            } else {
                jsonVal = yyjson_mut_null(mutWrapper.ptr);
            }
            auto key = yyjson_mut_strcpy(mutWrapper.ptr, propertyName.c_str());
            yyjson_mut_obj_add(root, key, jsonVal);
        }

        yyjson_mut_doc_set_root(mutWrapper.ptr, root);
        auto jsonStr = json_extension::jsonToString(
            json_extension::JsonWrapper(yyjson_mut_doc_imut_copy(mutWrapper.ptr, nullptr)));
        auto dataExpr =
            expressionBinder.createLiteralExpression(Value(LogicalType::JSON(), jsonStr));
        insertInfo.columnDataExprs.push_back(dataExpr);
    } else {
        // For regular node tables, match input properties against table schema
        insertInfo.columnDataExprs =
            bindInsertColumnDataExprs(node->getPropertyDataExprRef(), entry->getProperties());
        auto nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
        validatePrimaryKeyExistence(nodeEntry, *node, insertInfo.columnDataExprs);
    }

    // Check extension secondary index loaded
    auto* catalog =
        entry->getOwningCatalog() ? entry->getOwningCatalog() : Catalog::Get(*clientContext);
    for (auto indexEntry : catalog->getIndexEntries(transaction, entry->getTableID())) {
        if (!indexEntry->isLoaded()) {
            throw BinderException(std::format(
                "Trying to insert into an index on table {} but its extension is not loaded.",
                entry->getName()));
        }
    }
    infos.push_back(std::move(insertInfo));
}

static TableCatalogEntry* tryPruneMultiLabeled(const RelExpression& rel,
    const TableCatalogEntry& srcEntry, const TableCatalogEntry& dstEntry) {
    std::vector<TableCatalogEntry*> candidates;
    for (auto& entry : rel.getEntries()) {
        DASSERT(entry->getType() == CatalogEntryType::REL_GROUP_ENTRY);
        auto& relEntry = entry->constCast<RelGroupCatalogEntry>();
        if (relEntry.hasRelEntryInfo(srcEntry.getTableID(), dstEntry.getTableID())) {
            candidates.push_back(entry);
        }
    }
    if (candidates.size() > 1) {
        throw BinderException(std::format(
            "Create rel {} with multiple rel labels is not supported.", rel.toString()));
    }
    if (candidates.size() == 0) {
        throw BinderException(
            std::format("Cannot find a valid label in {} that connects {} and {}.", rel.toString(),
                srcEntry.getName(), dstEntry.getName()));
    }
    return candidates[0];
}

void Binder::bindInsertRel(std::shared_ptr<RelExpression> rel,
    std::vector<BoundInsertInfo>& infos) {
    if (rel->isBoundByMultiLabeledNode()) {
        // If the multi-label comes from expanding a partitioned parent, point the user at the
        // supported path: relationships attach to individual partition subgraphs.
        std::string partitionedHint;
        for (auto& endpoint :
            std::vector<std::shared_ptr<NodeExpression>>{rel->getSrcNode(), rel->getDstNode()}) {
            if (!endpoint->isMultiLabeled() || endpoint->getNumEntries() == 0) {
                continue;
            }
            std::optional<common::table_id_t> parentTableID;
            bool allPartitionsOfOneParent = true;
            for (auto i = 0u; i < endpoint->getNumEntries(); i++) {
                auto* e = endpoint->getEntry(i);
                if (e->getType() != CatalogEntryType::NODE_TABLE_ENTRY) {
                    allPartitionsOfOneParent = false;
                    break;
                }
                auto parentID = e->ptrCast<NodeTableCatalogEntry>()->getParentTableID();
                if (parentID == common::INVALID_TABLE_ID) {
                    allPartitionsOfOneParent = false;
                    break;
                }
                if (!parentTableID.has_value()) {
                    parentTableID = parentID;
                } else if (*parentTableID != parentID) {
                    allPartitionsOfOneParent = false;
                    break;
                }
            }
            if (allPartitionsOfOneParent) {
                auto* catalog = Catalog::Get(*clientContext);
                auto* transaction = transaction::Transaction::Get(*clientContext);
                const auto* parent = catalog->getTableCatalogEntry(transaction, *parentTableID);
                partitionedHint = std::format(
                    " Node table {} is partitioned; create the relationship against one of its "
                    "partitions ({}_<i>) instead.",
                    parent->getName(), parent->getName());
            }
        }
        throw BinderException(
            std::format("Create rel {} bound by multiple node labels is not supported.{}",
                rel->toString(), partitionedHint));
    }
    if (rel->getDirectionType() == RelDirectionType::BOTH) {
        throw BinderException(std::format("Create undirected relationship is not supported. "
                                          "Try create 2 directed relationships instead."));
    }
    if (ExpressionUtil::isRecursiveRelPattern(*rel)) {
        throw BinderException(std::format("Cannot create recursive rel {}.", rel->toString()));
    }
    TableCatalogEntry* entry = nullptr;
    if (!rel->isMultiLabeled()) {
        DASSERT(rel->getNumEntries() == 1);
        entry = rel->getEntry(0);
    } else {
        auto srcEntry = rel->getSrcNode()->getEntry(0);
        auto dstEntry = rel->getDstNode()->getEntry(0);
        entry = tryPruneMultiLabeled(*rel, *srcEntry, *dstEntry);
    }
    rel->setEntries(std::vector{entry});
    auto insertInfo = BoundInsertInfo(TableType::REL, rel);
    // Because we might prune entries, some property exprs may belong to pruned entry
    for (auto& p : entry->getProperties()) {
        insertInfo.columnExprs.push_back(rel->getPropertyExpression(p.getName()));
    }

    // Check if this is an ANY graph (_edges table)
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto useInternal = clientContext->useInternalCatalogEntry();
    auto dbManager = main::DatabaseManager::Get(*clientContext);
    auto defaultGraphCatalog = dbManager->getDefaultGraphCatalog();
    bool isAnyGraph = false;
    if (defaultGraphCatalog != nullptr &&
        defaultGraphCatalog->containsTable(transaction, "_edges", useInternal)) {
        isAnyGraph = entry->getTableID() ==
                     defaultGraphCatalog->getTableCatalogEntry(transaction, "_edges", useInternal)
                         ->getTableID();
    }

    if (isAnyGraph) {
        // For ANY graphs, the _edges table has columns: _id (INTERNAL_ID), label (STRING), data
        // (JSON) Build columnDataExprs for these three columns

        // Property expressions are already bound - just reference them
        const auto& boundPropertyExprs = rel->getPropertyDataExprRef();

        // Build columnDataExprs for _edges table: [_id, label, data]
        insertInfo.columnDataExprs.clear();

        // _id column: use default
        auto props = entry->getProperties();
        auto idDefaultExpr = expressionBinder.bindExpression(*props[0].defaultExpr);
        insertInfo.columnDataExprs.push_back(
            expressionBinder.implicitCastIfNecessary(idDefaultExpr, props[0].getType()));

        // label column
        auto originalLabels = rel->getOriginalLabels();
        std::shared_ptr<Expression> boundLabelExpr;
        if (!originalLabels.empty()) {
            boundLabelExpr = expressionBinder.createLiteralExpression(originalLabels[0]);
        } else {
            boundLabelExpr = expressionBinder.createLiteralExpression(entry->getName());
        }
        insertInfo.columnDataExprs.push_back(boundLabelExpr);

        // data column: build JSON from bound property expressions
        json_extension::JsonMutWrapper mutWrapper;
        yyjson_mut_val* root = yyjson_mut_obj(mutWrapper.ptr);

        for (const auto& [propertyName, boundExpr] : boundPropertyExprs) {
            const LiteralExpression* literalExpr = nullptr;
            if (boundExpr->expressionType == common::ExpressionType::FUNCTION) {
                auto* scalarFunc = dynamic_cast<ScalarFunctionExpression*>(boundExpr.get());
                if (scalarFunc &&
                    (scalarFunc->getFunction().name == "CAST" ||
                        scalarFunc->getFunction().name == "CAST_TO_JSON") &&
                    !scalarFunc->getChildren().empty()) {
                    auto const& children = scalarFunc->getChildren();
                    literalExpr = dynamic_cast<LiteralExpression*>(children[0].get());
                } else {
                    literalExpr = dynamic_cast<LiteralExpression*>(boundExpr.get());
                }
            } else {
                literalExpr = dynamic_cast<LiteralExpression*>(boundExpr.get());
            }

            yyjson_mut_val* jsonVal = nullptr;
            if (literalExpr && !literalExpr->isNull()) {
                auto val = literalExpr->getValue();
                // Create a temporary ValueVector of size 1 and reuse json_extension::jsonify
                auto mm = storage::MemoryManager::Get(*clientContext);
                ValueVector tempVec(val.getDataType().copy(), mm);
                tempVec.state = DataChunkState::getSingleValueDataChunkState();
                tempVec.copyFromValue(0, val);
                jsonVal = json_extension::jsonify(mutWrapper, tempVec, 0);
            } else {
                jsonVal = yyjson_mut_null(mutWrapper.ptr);
            }
            auto key = yyjson_mut_strcpy(mutWrapper.ptr, propertyName.c_str());
            yyjson_mut_obj_add(root, key, jsonVal);
        }

        yyjson_mut_doc_set_root(mutWrapper.ptr, root);
        auto jsonStr = json_extension::jsonToString(
            json_extension::JsonWrapper(yyjson_mut_doc_imut_copy(mutWrapper.ptr, nullptr)));
        auto dataExpr =
            expressionBinder.createLiteralExpression(Value(LogicalType::JSON(), jsonStr));
        insertInfo.columnDataExprs.push_back(dataExpr);
    } else {
        // For regular rel tables, match input properties against table schema
        insertInfo.columnDataExprs =
            bindInsertColumnDataExprs(rel->getPropertyDataExprRef(), entry->getProperties());
    }

    infos.push_back(std::move(insertInfo));
}

expression_vector Binder::bindInsertColumnDataExprs(
    const case_insensitive_map_t<std::shared_ptr<Expression>>& propertyDataExprs,
    const std::vector<PropertyDefinition>& propertyDefinitions) {
    expression_vector result;
    for (auto& definition : propertyDefinitions) {
        std::shared_ptr<Expression> rhs;
        if (propertyDataExprs.contains(definition.getName())) {
            rhs = propertyDataExprs.at(definition.getName());
        } else {
            rhs = expressionBinder.bindExpression(*definition.defaultExpr);
        }
        rhs = expressionBinder.implicitCastIfNecessary(rhs, definition.getType());
        result.push_back(std::move(rhs));
    }
    return result;
}

std::unique_ptr<BoundUpdatingClause> Binder::bindSetClause(const UpdatingClause& updatingClause) {
    auto& setClause = updatingClause.constCast<SetClause>();
    auto boundSetClause = std::make_unique<BoundSetClause>();
    for (auto& info : bindSetItems(setClause.getSetItemsRef())) {
        boundSetClause->addInfo(std::move(info));
    }
    return boundSetClause;
}

std::vector<BoundSetPropertyInfo> Binder::bindSetItems(
    const std::vector<parsed_expr_pair>& setItems) {
    std::vector<BoundSetPropertyInfo> infos;
    for (auto& [lhs, rhs] : setItems) {
        if (lhs->getExpressionType() == ExpressionType::PROPERTY) {
            infos.push_back(bindSetPropertyInfo(lhs.get(), rhs.get()));
            continue;
        }
        DASSERT(lhs->getExpressionType() == ExpressionType::VARIABLE);
        for (auto& info : bindSetPropertyInfos(*lhs, *rhs)) {
            infos.push_back(std::move(info));
        }
    }
    return infos;
}

BoundSetPropertyInfo Binder::bindSetPropertyInfo(const ParsedExpression* column,
    const ParsedExpression* columnData) {
    auto expr = bindSetPattern(*column->getChild(0));
    auto boundSetItem = bindSetItem(column, columnData);
    return createSetPropertyInfo(std::move(expr), boundSetItem.first, boundSetItem.second);
}

// `type` with each untyped part replaced by the part of `target` at the same place.
static LogicalType fillAny(const LogicalType& type, const LogicalType& target) {
    if (type.getLogicalTypeID() == LogicalTypeID::ANY) {
        return target.copy();
    }
    if (type.getLogicalTypeID() == LogicalTypeID::LIST &&
        (target.getLogicalTypeID() == LogicalTypeID::LIST ||
            target.getLogicalTypeID() == LogicalTypeID::ARRAY)) {
        return LogicalType::LIST(
            fillAny(ListType::getChildType(type), ListType::getChildType(target)));
    }
    if (type.getLogicalTypeID() == LogicalTypeID::STRUCT &&
        target.getLogicalTypeID() == LogicalTypeID::STRUCT &&
        StructType::getNumFields(type) == StructType::getNumFields(target)) {
        std::vector<StructField> fields;
        for (auto i = 0u; i < StructType::getNumFields(type); i++) {
            auto& field = StructType::getField(type, i);
            fields.emplace_back(field.getName(),
                fillAny(field.getType(), StructType::getField(target, i).getType()));
        }
        return LogicalType::STRUCT(std::move(fields));
    }
    return type.copy();
}

// `SET n += properties` sets one property of n per field of the STRUCT, so the field names must
// be known here: a MAP, whose keys are data, cannot be used. A changed set of fields in a
// parameter is a changed parameter type, which binds a prepared statement again.
std::vector<BoundSetPropertyInfo> Binder::bindSetPropertyInfos(const ParsedExpression& pattern,
    const ParsedExpression& properties) {
    auto expr = bindSetPattern(pattern);
    auto boundProperties = expressionBinder.bindExpression(properties);
    std::vector<BoundSetPropertyInfo> infos;
    const auto& type = boundProperties->getDataType();
    // An untyped NULL, or a parameter of a statement prepared without values: that statement is
    // bound again with the value's type before it first runs. The two cannot be told apart here,
    // so an untyped NULL sets nothing instead of being an error.
    if (type.getLogicalTypeID() == LogicalTypeID::ANY) {
        return infos;
    }
    if (type.getLogicalTypeID() != LogicalTypeID::STRUCT) {
        throw BinderException(std::format(
            "Cannot set properties of {} from expression {} with data type {}. Expect STRUCT.",
            expr->toString(), boundProperties->toString(), type.toString()));
    }
    const auto fieldNames = StructType::getFieldNames(type);
    expression_vector boundColumns;
    std::vector<StructField> typedFields;
    for (auto& field : StructType::getFields(type)) {
        auto column = ParsedPropertyExpression(field.getName(), pattern.copy(),
            pattern.toString() + "." + field.getName());
        auto boundColumn = expressionBinder.bindExpression(column);
        auto fieldType = fillAny(field.getType(), boundColumn->getDataType());
        // A field shaped unlike its property keeps untyped parts: the cast to the property type
        // then reports the mismatch.
        typedFields.emplace_back(field.getName(),
            fieldType.containsAny() ? boundColumn->getDataType().copy() : std::move(fieldType));
        boundColumns.push_back(std::move(boundColumn));
    }
    // An untyped NULL or an empty list in a field has no type of its own to cast from, e.g. in a
    // parameter built from a Python dict with None values: it takes the type its property has
    // there. The typed parts keep their types and are cast per field below.
    if (type.containsAny()) {
        boundProperties = expressionBinder.implicitCastIfNecessary(boundProperties,
            LogicalType::STRUCT(std::move(typedFields)));
    }
    for (auto i = 0u; i < fieldNames.size(); i++) {
        auto boundColumnData =
            expressionBinder.bindStructPropertyExpression(boundProperties, fieldNames[i]);
        boundColumnData =
            expressionBinder.implicitCastIfNecessary(boundColumnData, boundColumns[i]->dataType);
        infos.push_back(createSetPropertyInfo(expr, boundColumns[i], std::move(boundColumnData)));
    }
    return infos;
}

std::shared_ptr<Expression> Binder::bindSetPattern(const ParsedExpression& pattern) {
    auto expr = expressionBinder.bindExpression(pattern);
    if (!ExpressionUtil::isNodePattern(*expr) && !ExpressionUtil::isRelPattern(*expr)) {
        throw BinderException(
            std::format("Cannot set expression {} with type {}. Expect node or rel pattern.",
                expr->toString(), ExpressionTypeUtil::toString(expr->expressionType)));
    }
    return expr;
}

BoundSetPropertyInfo Binder::createSetPropertyInfo(std::shared_ptr<Expression> expr,
    std::shared_ptr<Expression> boundColumn, std::shared_ptr<Expression> boundColumnData) {
    auto isNode = ExpressionUtil::isNodePattern(*expr);
    // n.rowid binds to a function over the internal ID, not to a stored property.
    if (boundColumn->expressionType != ExpressionType::PROPERTY) {
        throw BinderException(std::format(
            "Cannot set expression {} with type {}. Expect node or rel property.",
            boundColumn->toString(), ExpressionTypeUtil::toString(boundColumn->expressionType)));
    }
    auto& nodeOrRel = expr->constCast<NodeOrRelExpression>();
    auto& property = boundColumn->constCast<PropertyExpression>();
    // Check secondary index constraint
    auto defaultCatalog = Catalog::Get(*clientContext);
    auto transaction = transaction::Transaction::Get(*clientContext);
    auto resolveEntryCatalog = [&](TableCatalogEntry* entry) -> Catalog* {
        return entry->getOwningCatalog() ? entry->getOwningCatalog() : defaultCatalog;
    };
    for (auto entry : nodeOrRel.getEntries()) {
        // When setting multi labeled node, skip checking if property is not in current table.
        if (!property.hasProperty(entry->getTableID())) {
            continue;
        }
        auto propertyID = entry->getPropertyID(property.getPropertyName());
        if (resolveEntryCatalog(entry)->containsUnloadedIndex(transaction, entry->getTableID(),
                propertyID)) {
            throw BinderException(
                std::format("Cannot set property {} in table {} because it is used in one or more "
                            "indexes which is unloaded.",
                    property.getPropertyName(), entry->getName()));
        }
    }
    // Check unique constraint: SET on a constrained property could silently create
    // duplicates, and per-row revalidation is not implemented yet. Refuse with a clear
    // error rather than risk violating the constraint.
    for (auto entry : nodeOrRel.getEntries()) {
        if (!property.hasProperty(entry->getTableID())) {
            continue;
        }
        auto propertyID = entry->getPropertyID(property.getPropertyName());
        for (auto* constraint :
            resolveEntryCatalog(entry)->getConstraintEntries(transaction, entry->getTableID())) {
            if (constraint->containsPropertyID(propertyID)) {
                throw BinderException(std::format(
                    "Cannot set property {} in table {} because it is used in unique "
                    "constraint {}. Try delete and then insert with the new value.",
                    property.getPropertyName(), entry->getName(), constraint->getConstraintName()));
            }
        }
    }
    // Check primary key constraint
    if (isNode) {
        for (auto entry : nodeOrRel.getEntries()) {
            if (property.isPrimaryKey(entry->getTableID())) {
                throw BinderException(
                    std::format("Cannot set property {} in table {} because it is used as primary "
                                "key. Try delete and then insert.",
                        property.getPropertyName(), entry->getName()));
            }
        }
        // Check partition-key constraint. A row's partition subgraph is decided by its
        // partition-key value at write time; updating the key would require moving the row to a
        // different subgraph, which we don't support (node offsets are referenced by rel tables,
        // so a move is semantically delete + insert). Refuse rather than silently leave the row
        // in a partition that no longer matches its key.
        for (auto entry : nodeOrRel.getEntries()) {
            auto* nodeEntry = entry->ptrCast<NodeTableCatalogEntry>();
            const NodeTableCatalogEntry* partitionedOwner = nullptr;
            if (nodeEntry->isPartitioned()) {
                partitionedOwner = nodeEntry;
            } else if (nodeEntry->isPartitionChild()) {
                partitionedOwner =
                    resolveEntryCatalog(entry)
                        ->getTableCatalogEntry(transaction, nodeEntry->getParentTableID())
                        ->ptrCast<NodeTableCatalogEntry>();
            }
            if (partitionedOwner != nullptr &&
                StringUtils::caseInsensitiveEquals(property.getPropertyName(),
                    partitionedOwner->getPartitionColumnName())) {
                throw BinderException(std::format(
                    "Cannot set property {} in table {} because it is the partition column of "
                    "partitioned table {}. Updating the partition key would move the row to "
                    "another partition, which is not supported. Try delete and then insert with "
                    "the new value.",
                    property.getPropertyName(), entry->getName(), partitionedOwner->getName()));
            }
        }
        return BoundSetPropertyInfo(TableType::NODE, expr, boundColumn, boundColumnData);
    }
    return BoundSetPropertyInfo(TableType::REL, expr, boundColumn, boundColumnData);
}

expression_pair Binder::bindSetItem(const ParsedExpression* column,
    const ParsedExpression* columnData) {
    auto boundColumn = expressionBinder.bindExpression(*column);
    auto boundColumnData = expressionBinder.bindExpression(*columnData);
    boundColumnData =
        expressionBinder.implicitCastIfNecessary(boundColumnData, boundColumn->dataType);
    return make_pair(std::move(boundColumn), std::move(boundColumnData));
}

std::unique_ptr<BoundUpdatingClause> Binder::bindDeleteClause(
    const UpdatingClause& updatingClause) {
    auto& deleteClause = updatingClause.constCast<DeleteClause>();
    auto deleteType = deleteClause.getDeleteClauseType();
    auto boundDeleteClause = std::make_unique<BoundDeleteClause>();
    for (auto i = 0u; i < deleteClause.getNumExpressions(); ++i) {
        auto pattern = expressionBinder.bindExpression(*deleteClause.getExpression(i));
        if (ExpressionUtil::isNodePattern(*pattern)) {
            auto deleteNodeInfo = BoundDeleteInfo(deleteType, TableType::NODE, pattern);
            auto& node = pattern->constCast<NodeExpression>();
            auto defaultCatalog = Catalog::Get(*clientContext);
            auto transaction = transaction::Transaction::Get(*clientContext);
            for (auto entry : node.getEntries()) {
                auto* entryCatalog =
                    entry->getOwningCatalog() ? entry->getOwningCatalog() : defaultCatalog;
                for (auto index : entryCatalog->getIndexEntries(transaction, entry->getTableID())) {
                    if (!index->isLoaded()) {
                        throw BinderException(
                            std::format("Trying to delete from an index on table {} but its "
                                        "extension is not loaded.",
                                entry->getName()));
                    }
                }
            }
            boundDeleteClause->addInfo(std::move(deleteNodeInfo));
        } else if (ExpressionUtil::isRelPattern(*pattern)) {
            // LCOV_EXCL_START
            if (deleteClause.getDeleteClauseType() == DeleteNodeType::DETACH_DELETE) {
                throw BinderException("Detach delete on rel tables is not supported.");
            }
            // LCOV_EXCL_STOP
            auto rel = pattern->constPtrCast<RelExpression>();
            if (rel->getDirectionType() == RelDirectionType::BOTH) {
                throw BinderException("Delete undirected rel is not supported.");
            }
            auto deleteRel = BoundDeleteInfo(deleteType, TableType::REL, pattern);
            boundDeleteClause->addInfo(std::move(deleteRel));
        } else {
            throw BinderException(
                std::format("Cannot delete expression {} with type {}. Expect node or rel pattern.",
                    pattern->toString(), ExpressionTypeUtil::toString(pattern->expressionType)));
        }
    }
    return boundDeleteClause;
}

} // namespace binder
} // namespace lbug
