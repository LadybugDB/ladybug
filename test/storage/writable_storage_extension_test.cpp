#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "binder/bound_attach_info.h"
#include "binder/copy/bound_copy_from.h"
#include "binder/ddl/bound_alter_info.h"
#include "binder/ddl/bound_create_table_info.h"
#include "binder/expression/node_expression.h"
#include "binder/expression/property_expression.h"
#include "binder/expression/rel_expression.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "common/enums/extend_direction.h"
#include "common/exception/runtime.h"
#include "common/string_utils.h"
#include "common/types/value/value.h"
#include "expression_evaluator/expression_evaluator.h"
#include "gtest/gtest.h"
#include "main/attached_database.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/lbug.h"
#include "main/query_result/materialized_query_result.h"
#include "parser/ddl/drop_info.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/persistent/logical_copy_from.h"
#include "planner/operator/persistent/logical_delete.h"
#include "planner/operator/persistent/logical_insert.h"
#include "planner/operator/persistent/logical_merge.h"
#include "planner/operator/persistent/logical_set.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "processor/execution_context.h"
#include "processor/expression_mapper.h"
#include "processor/operator/physical_operator.h"
#include "processor/operator/sink.h"
#include "processor/plan_mapper.h"
#include "processor/result/factorized_table_util.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/storage_extension.h"
#include "transaction/storage_transaction.h"
#include <format>

using namespace lbug::binder;
using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::evaluator;
using namespace lbug::main;
using namespace lbug::parser;
using namespace lbug::planner;
using namespace lbug::processor;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {
namespace {

// ---------------------------------------------------------------------------
// In-memory snapshot-versioned graph storage extension (reference test engine)
// Models DuckDB / Iceberg / GraphAr snapshot isolation:
// - Immutable snapshots with atomic HEAD swap on commit (conflict detection)
// - Extension-owned Catalog (node & rel tables, DDL)
// - Extension-owned StorageTransactionManager & StorageTransaction
// - Scans & rel extends receiving the extension's transaction (RYW + isolation)
// - DML operators for CREATE, SET, DELETE, DETACH DELETE, MERGE, COPY FROM
// ---------------------------------------------------------------------------

struct MockNodeRow {
    offset_t offset = 0;
    bool deleted = false;
    std::vector<Value> props;

    MockNodeRow copy() const {
        MockNodeRow r;
        r.offset = offset;
        r.deleted = deleted;
        r.props.reserve(props.size());
        for (const auto& v : props) {
            r.props.push_back(v);
        }
        return r;
    }
};

struct MockRelRow {
    offset_t offset = 0;
    offset_t srcOffset = 0;
    offset_t dstOffset = 0;
    table_id_t srcTableID = INVALID_TABLE_ID;
    table_id_t dstTableID = INVALID_TABLE_ID;
    bool deleted = false;
    std::vector<Value> props; // excludes internal _ID at index 0

    MockRelRow copy() const {
        MockRelRow r;
        r.offset = offset;
        r.srcOffset = srcOffset;
        r.dstOffset = dstOffset;
        r.srcTableID = srcTableID;
        r.dstTableID = dstTableID;
        r.deleted = deleted;
        r.props.reserve(props.size());
        for (const auto& v : props) {
            r.props.push_back(v);
        }
        return r;
    }
};

struct MockNodeTableData {
    std::unique_ptr<NodeTableCatalogEntry> entry;
    std::vector<MockNodeRow> rows;
    std::unordered_map<std::string, offset_t> pkToOffset;

    MockNodeTableData copy(Catalog* owningCatalog) const {
        MockNodeTableData out;
        auto cloned = entry->copy();
        out.entry = std::unique_ptr<NodeTableCatalogEntry>(
            static_cast<NodeTableCatalogEntry*>(cloned.release()));
        out.entry->setOID(entry->getOID());
        out.entry->setOwningCatalog(owningCatalog);
        out.rows.reserve(rows.size());
        for (const auto& r : rows) {
            out.rows.push_back(r.copy());
        }
        out.pkToOffset = pkToOffset;
        return out;
    }
};

struct MockRelTableData {
    std::unique_ptr<RelGroupCatalogEntry> entry;
    std::vector<MockRelRow> rows;

    MockRelTableData copy(Catalog* owningCatalog) const {
        MockRelTableData out;
        auto cloned = entry->copy();
        out.entry = std::unique_ptr<RelGroupCatalogEntry>(
            static_cast<RelGroupCatalogEntry*>(cloned.release()));
        out.entry->setOID(entry->getOID());
        out.entry->setOwningCatalog(owningCatalog);
        out.rows.reserve(rows.size());
        for (const auto& r : rows) {
            out.rows.push_back(r.copy());
        }
        return out;
    }
};

struct MockSnapshot {
    uint64_t version = 0;
    table_id_t nextTableID = 0;
    std::unordered_map<table_id_t, MockNodeTableData> nodeTables;
    std::unordered_map<table_id_t, MockRelTableData> relTables;

    std::shared_ptr<MockSnapshot> clone(Catalog* owningCatalog) const {
        auto snap = std::make_shared<MockSnapshot>();
        snap->version = version;
        snap->nextTableID = nextTableID;
        for (const auto& [id, t] : nodeTables) {
            snap->nodeTables.emplace(id, t.copy(owningCatalog));
        }
        for (const auto& [id, t] : relTables) {
            snap->relTables.emplace(id, t.copy(owningCatalog));
        }
        return snap;
    }

    TableCatalogEntry* findTableByName(const std::string& name) const {
        for (const auto& [_, t] : nodeTables) {
            if (StringUtils::caseInsensitiveEquals(t.entry->getName(), name)) {
                return t.entry.get();
            }
        }
        for (const auto& [_, t] : relTables) {
            if (StringUtils::caseInsensitiveEquals(t.entry->getName(), name)) {
                return t.entry.get();
            }
        }
        return nullptr;
    }

    TableCatalogEntry* findTableByID(table_id_t id) const {
        if (auto it = nodeTables.find(id); it != nodeTables.end()) {
            return it->second.entry.get();
        }
        if (auto it = relTables.find(id); it != relTables.end()) {
            return it->second.entry.get();
        }
        return nullptr;
    }
};

struct MockStoreMetrics {
    std::atomic<uint64_t> beginCount{0};
    std::atomic<uint64_t> commitCount{0};
    std::atomic<uint64_t> rollbackCount{0};
    std::atomic<uint64_t> checkpointCount{0};
    std::atomic<uint64_t> detachCount{0};
};

class MockGraphStore {
public:
    MockGraphStore() : head{std::make_shared<MockSnapshot>()} {}

    std::shared_ptr<const MockSnapshot> pinSnapshot() const {
        std::lock_guard lck{mtx};
        return head;
    }

    uint64_t currentVersion() const {
        std::lock_guard lck{mtx};
        return head->version;
    }

    void atomicSwap(uint64_t expectedBaseVersion, std::shared_ptr<MockSnapshot> nextSnapshot) {
        std::lock_guard lck{mtx};
        if (head->version != expectedBaseVersion) {
            throw RuntimeException(std::format(
                "Snapshot commit conflict: expected base version {}, current version is {}.",
                expectedBaseVersion, head->version));
        }
        nextSnapshot->version = head->version + 1;
        head = std::move(nextSnapshot);
    }

    MockStoreMetrics metrics;

private:
    mutable std::mutex mtx;
    std::shared_ptr<const MockSnapshot> head;
};

struct MockExtensionInfo final : StorageExtensionInfo {
    std::mutex mtx;
    std::unordered_map<std::string, std::shared_ptr<MockGraphStore>> stores;

    std::shared_ptr<MockGraphStore> getOrCreateStore(const std::string& path) {
        std::lock_guard lck{mtx};
        auto& ptr = stores[path];
        if (!ptr) {
            ptr = std::make_shared<MockGraphStore>();
        }
        return ptr;
    }
};

class MockStorageTransaction final : public StorageTransaction {
public:
    MockStorageTransaction(StorageTransactionManager& manager, ClientContext& context,
        Catalog* catalog, std::shared_ptr<const MockSnapshot> base)
        : StorageTransaction{manager, context}, owningCatalog{catalog},
          baseSnapshot{std::move(base)} {}

    void setReadWrite() override {
        StorageTransaction::setReadWrite();
        if (!workingSnapshot) {
            workingSnapshot = baseSnapshot->clone(owningCatalog);
        }
    }

    void setModification(DatabaseModificationType mod) override { modifications.push_back(mod); }

    const MockSnapshot& getActiveSnapshot() const {
        return workingSnapshot ? *workingSnapshot : *baseSnapshot;
    }

    MockSnapshot& getMutableSnapshot() {
        if (!workingSnapshot) {
            setReadWrite();
        }
        return *workingSnapshot;
    }

    uint64_t getBaseVersion() const { return baseSnapshot->version; }
    std::shared_ptr<MockSnapshot> takeWorkingSnapshot() { return std::move(workingSnapshot); }

    std::vector<DatabaseModificationType> modifications;

private:
    Catalog* owningCatalog;
    std::shared_ptr<const MockSnapshot> baseSnapshot;
    std::shared_ptr<MockSnapshot> workingSnapshot;
};

class MockStorageTransactionManager final : public StorageTransactionManager {
public:
    MockStorageTransactionManager(AttachedDatabase& db, Catalog& catalog,
        std::shared_ptr<MockGraphStore> store)
        : StorageTransactionManager{db}, catalog{catalog}, store{std::move(store)} {}

    std::unique_ptr<StorageTransaction> startTransaction(ClientContext& context) override {
        store->metrics.beginCount.fetch_add(1);
        return std::make_unique<MockStorageTransaction>(*this, context, &catalog,
            store->pinSnapshot());
    }

    void commitTransaction(ClientContext& /*context*/, StorageTransaction& transaction) override {
        auto& mockTx = transaction.cast<MockStorageTransaction>();
        if (!mockTx.isReadOnly()) {
            auto nextSnap = mockTx.takeWorkingSnapshot();
            if (nextSnap) {
                store->atomicSwap(mockTx.getBaseVersion(), std::move(nextSnap));
            }
        }
        store->metrics.commitCount.fetch_add(1);
    }

    void rollbackTransaction(StorageTransaction& /*transaction*/) override {
        store->metrics.rollbackCount.fetch_add(1);
    }

    void checkpoint(ClientContext& /*context*/, bool /*force*/) override {
        store->metrics.checkpointCount.fetch_add(1);
    }

private:
    Catalog& catalog;
    std::shared_ptr<MockGraphStore> store;
};

// Helper to serialize a PK value for uniqueness indexing inside MockNodeTableData.
static std::string valueKey(const Value& v) {
    return v.toString();
}

static Value readValueFromVector(const ValueVector& vec, sel_t pos) {
    if (vec.isNull(pos)) {
        return Value::createNullValue(vec.dataType);
    }
    return *vec.getAsValue(pos);
}

static void writeValueToVector(ValueVector& vec, sel_t pos, const Value& val) {
    if (val.isNull()) {
        vec.setNull(pos, true);
    } else {
        vec.setNull(pos, false);
        vec.copyFromValue(pos, val);
    }
}

static Value evaluateSingleValue(ExpressionEvaluator& evaluator) {
    evaluator.evaluate();
    auto& vec = *evaluator.resultVector;
    auto pos = vec.state->getSelVector()[0];
    return readValueFromVector(vec, pos);
}

static Value evaluateValueAt(ExpressionEvaluator& evaluator, sel_t pos) {
    auto& vec = *evaluator.resultVector;
    auto actualPos = vec.state->isFlat() ? vec.state->getSelVector()[0] : pos;
    return readValueFromVector(vec, actualPos);
}

// ---------------------------------------------------------------------------
// Custom Physical Operators for MockStorageCatalog
// ---------------------------------------------------------------------------

class MockNodeScanOperator final : public PhysicalOperator {
public:
    MockNodeScanOperator(AttachedDatabase* db, std::vector<table_id_t> tableIDs, DataPos nodeIDPos,
        std::vector<std::string> propNames, std::vector<DataPos> propPositions, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::SCAN_NODE_TABLE, id, std::move(printInfo)}, db{db},
          tableIDs{std::move(tableIDs)}, nodeIDPos{nodeIDPos}, propNames{std::move(propNames)},
          propPositions{std::move(propPositions)} {}

    bool isSource() const override { return true; }
    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* /*context*/) override {
        outNodeIDVector = resultSet->getValueVector(nodeIDPos).get();
        outPropVectors.clear();
        for (const auto& pos : propPositions) {
            outPropVectors.push_back(resultSet->getValueVector(pos).get());
        }
        tableIdx = 0;
        rowIdx = 0;
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        const auto& snap = tx.getActiveSnapshot();
        auto& outState = outNodeIDVector->state;
        while (tableIdx < tableIDs.size()) {
            auto tableID = tableIDs[tableIdx];
            auto it = snap.nodeTables.find(tableID);
            if (it == snap.nodeTables.end()) {
                ++tableIdx;
                rowIdx = 0;
                continue;
            }
            const auto& tableData = it->second;
            sel_t outCount = 0;
            while (rowIdx < tableData.rows.size() && outCount < DEFAULT_VECTOR_CAPACITY) {
                const auto& row = tableData.rows[rowIdx++];
                if (row.deleted) {
                    continue;
                }
                outNodeIDVector->setValue<nodeID_t>(outCount, nodeID_t{row.offset, tableID});
                for (size_t i = 0; i < propNames.size(); ++i) {
                    if (tableData.entry->containsProperty(propNames[i])) {
                        auto propID = tableData.entry->getPropertyID(propNames[i]);
                        writeValueToVector(*outPropVectors[i], outCount, row.props[propID]);
                    } else {
                        outPropVectors[i]->setNull(outCount, true);
                    }
                }
                ++outCount;
            }
            if (outCount > 0) {
                outState->getSelVectorUnsafe().setSelSize(outCount);
                return true;
            }
            ++tableIdx;
            rowIdx = 0;
        }
        outState->getSelVectorUnsafe().setSelSize(0);
        return false;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        return std::make_unique<MockNodeScanOperator>(db, tableIDs, nodeIDPos, propNames,
            propPositions, id, printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::vector<table_id_t> tableIDs;
    DataPos nodeIDPos;
    std::vector<std::string> propNames;
    std::vector<DataPos> propPositions;
    ValueVector* outNodeIDVector = nullptr;
    std::vector<ValueVector*> outPropVectors;
    size_t tableIdx = 0;
    size_t rowIdx = 0;
};

class MockExtendOperator final : public PhysicalOperator {
public:
    MockExtendOperator(AttachedDatabase* db, std::vector<table_id_t> relTableIDs,
        ExtendDirection direction, DataPos inNodeIDPos, DataPos outNbrIDPos,
        std::vector<std::string> propNames, std::vector<bool> propIsInternalID,
        std::vector<DataPos> propPositions, std::unique_ptr<PhysicalOperator> child,
        physical_op_id id, std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::SCAN_REL_TABLE, std::move(child), id,
              std::move(printInfo)},
          db{db}, relTableIDs{std::move(relTableIDs)}, direction{direction},
          inNodeIDPos{inNodeIDPos}, outNbrIDPos{outNbrIDPos}, propNames{std::move(propNames)},
          propIsInternalID{std::move(propIsInternalID)}, propPositions{std::move(propPositions)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* /*context*/) override {
        inNodeIDVector = resultSet->getValueVector(inNodeIDPos).get();
        outNbrIDVector = resultSet->getValueVector(outNbrIDPos).get();
        outPropVectors.clear();
        for (const auto& pos : propPositions) {
            outPropVectors.push_back(resultSet->getValueVector(pos).get());
        }
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        const auto& snap = tx.getActiveSnapshot();
        auto& outState = outNbrIDVector->state;
        while (children[0]->getNextTuple(context)) {
            auto inPos = inNodeIDVector->state->getSelVector()[0];
            auto boundID = inNodeIDVector->getValue<nodeID_t>(inPos);
            sel_t outCount = 0;
            for (auto relTableID : relTableIDs) {
                auto it = snap.relTables.find(relTableID);
                if (it == snap.relTables.end()) {
                    continue;
                }
                const auto& relData = it->second;
                for (const auto& row : relData.rows) {
                    if (row.deleted) {
                        continue;
                    }
                    auto emitMatch = [&](nodeID_t nbrID) {
                        outNbrIDVector->setValue<nodeID_t>(outCount, nbrID);
                        for (size_t i = 0; i < propNames.size(); ++i) {
                            if (propIsInternalID[i]) {
                                outPropVectors[i]->setValue<internalID_t>(outCount,
                                    internalID_t{row.offset, relTableID});
                            } else if (relData.entry->containsProperty(propNames[i])) {
                                // RelGroupCatalogEntry property 0 is internal _ID; user props start
                                // at 1.
                                auto propID = relData.entry->getPropertyID(propNames[i]);
                                writeValueToVector(*outPropVectors[i], outCount,
                                    row.props[propID - 1]);
                            } else {
                                outPropVectors[i]->setNull(outCount, true);
                            }
                        }
                        ++outCount;
                    };
                    if ((direction == ExtendDirection::FWD || direction == ExtendDirection::BOTH) &&
                        row.srcTableID == boundID.tableID && row.srcOffset == boundID.offset) {
                        emitMatch(nodeID_t{row.dstOffset, row.dstTableID});
                    }
                    if ((direction == ExtendDirection::BWD || direction == ExtendDirection::BOTH) &&
                        row.dstTableID == boundID.tableID && row.dstOffset == boundID.offset) {
                        emitMatch(nodeID_t{row.srcOffset, row.srcTableID});
                    }
                }
            }
            if (outCount > 0) {
                outState->getSelVectorUnsafe().setSelSize(outCount);
                return true;
            }
        }
        outState->getSelVectorUnsafe().setSelSize(0);
        return false;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        return std::make_unique<MockExtendOperator>(db, relTableIDs, direction, inNodeIDPos,
            outNbrIDPos, propNames, propIsInternalID, propPositions, children[0]->copy(), id,
            printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::vector<table_id_t> relTableIDs;
    ExtendDirection direction;
    DataPos inNodeIDPos;
    DataPos outNbrIDPos;
    std::vector<std::string> propNames;
    std::vector<bool> propIsInternalID;
    std::vector<DataPos> propPositions;
    ValueVector* inNodeIDVector = nullptr;
    ValueVector* outNbrIDVector = nullptr;
    std::vector<ValueVector*> outPropVectors;
};

struct MockNodeInsertSpec {
    table_id_t tableID;
    DataPos nodeIDPos;
    std::vector<DataPos> returnPositions;
    std::vector<std::unique_ptr<ExpressionEvaluator>> evaluators;

    MockNodeInsertSpec copy() const {
        MockNodeInsertSpec out;
        out.tableID = tableID;
        out.nodeIDPos = nodeIDPos;
        out.returnPositions = returnPositions;
        for (const auto& e : evaluators) {
            out.evaluators.push_back(e->copy());
        }
        return out;
    }
};

struct MockRelInsertSpec {
    table_id_t relTableID;
    DataPos srcNodeIDPos;
    DataPos dstNodeIDPos;
    DataPos relIDPos;
    std::vector<DataPos> returnPositions;
    std::vector<std::unique_ptr<ExpressionEvaluator>> evaluators; // aligns with LogicalInsertInfo

    MockRelInsertSpec copy() const {
        MockRelInsertSpec out;
        out.relTableID = relTableID;
        out.srcNodeIDPos = srcNodeIDPos;
        out.dstNodeIDPos = dstNodeIDPos;
        out.relIDPos = relIDPos;
        out.returnPositions = returnPositions;
        for (const auto& e : evaluators) {
            out.evaluators.push_back(e->copy());
        }
        return out;
    }
};

static nodeID_t executeMockNodeInsert(MockSnapshot& snap, MockNodeInsertSpec& spec,
    ResultSet* resultSet) {
    auto& tableData = snap.nodeTables.at(spec.tableID);
    auto pkID = tableData.entry->getPrimaryKeyID();
    MockNodeRow row;
    row.offset = tableData.rows.size();
    row.props.reserve(spec.evaluators.size());
    for (auto& eval : spec.evaluators) {
        row.props.push_back(evaluateSingleValue(*eval));
    }
    auto pkKey = valueKey(row.props[pkID]);
    if (tableData.pkToOffset.contains(pkKey)) {
        throw RuntimeException(std::format("Duplicate primary key '{}' in table '{}'.", pkKey,
            tableData.entry->getName()));
    }
    tableData.pkToOffset.emplace(std::move(pkKey), row.offset);
    nodeID_t nodeID{row.offset, spec.tableID};
    if (spec.nodeIDPos.isValid()) {
        auto vec = resultSet->getValueVector(spec.nodeIDPos);
        auto pos = vec->state->getSelVector()[0];
        vec->setNull(pos, false);
        vec->setValue<nodeID_t>(pos, nodeID);
    }
    for (size_t i = 0; i < spec.returnPositions.size(); ++i) {
        if (spec.returnPositions[i].isValid()) {
            auto vec = resultSet->getValueVector(spec.returnPositions[i]);
            auto pos = vec->state->getSelVector()[0];
            writeValueToVector(*vec, pos, row.props[i]);
        }
    }
    tableData.rows.push_back(std::move(row));
    return nodeID;
}

static internalID_t executeMockRelInsert(MockSnapshot& snap, MockRelInsertSpec& spec,
    ResultSet* resultSet) {
    auto& relData = snap.relTables.at(spec.relTableID);
    auto srcVec = resultSet->getValueVector(spec.srcNodeIDPos);
    auto dstVec = resultSet->getValueVector(spec.dstNodeIDPos);
    auto srcID = srcVec->getValue<nodeID_t>(srcVec->state->getSelVector()[0]);
    auto dstID = dstVec->getValue<nodeID_t>(dstVec->state->getSelVector()[0]);
    MockRelRow row;
    row.offset = relData.rows.size();
    row.srcOffset = srcID.offset;
    row.dstOffset = dstID.offset;
    row.srcTableID = srcID.tableID;
    row.dstTableID = dstID.tableID;
    // Evaluators[0] corresponds to internal _ID (skip), evaluators[1..] are user properties.
    for (size_t i = 1; i < spec.evaluators.size(); ++i) {
        row.props.push_back(evaluateSingleValue(*spec.evaluators[i]));
    }
    internalID_t relID{row.offset, spec.relTableID};
    if (spec.relIDPos.isValid()) {
        auto vec = resultSet->getValueVector(spec.relIDPos);
        auto pos = vec->state->getSelVector()[0];
        vec->setNull(pos, false);
        vec->setValue<internalID_t>(pos, relID);
    }
    for (size_t i = 1; i < spec.returnPositions.size(); ++i) {
        if (spec.returnPositions[i].isValid()) {
            auto vec = resultSet->getValueVector(spec.returnPositions[i]);
            auto pos = vec->state->getSelVector()[0];
            writeValueToVector(*vec, pos, row.props[i - 1]);
        }
    }
    relData.rows.push_back(std::move(row));
    return relID;
}

class MockInsertOperator final : public PhysicalOperator {
public:
    MockInsertOperator(AttachedDatabase* db, std::vector<MockNodeInsertSpec> nodeSpecs,
        std::vector<MockRelInsertSpec> relSpecs, std::unique_ptr<PhysicalOperator> child,
        physical_op_id id, std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::INSERT, std::move(child), id,
              std::move(printInfo)},
          db{db}, nodeSpecs{std::move(nodeSpecs)}, relSpecs{std::move(relSpecs)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* context) override {
        this->resultSet = resultSet_;
        for (auto& spec : nodeSpecs) {
            for (auto& eval : spec.evaluators) {
                eval->init(*resultSet_, context->clientContext);
            }
        }
        for (auto& spec : relSpecs) {
            for (auto& eval : spec.evaluators) {
                eval->init(*resultSet_, context->clientContext);
            }
        }
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        if (!children[0]->getNextTuple(context)) {
            return false;
        }
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        auto& snap = tx.getMutableSnapshot();
        for (auto& spec : nodeSpecs) {
            executeMockNodeInsert(snap, spec, resultSet);
        }
        for (auto& spec : relSpecs) {
            executeMockRelInsert(snap, spec, resultSet);
        }
        return true;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        std::vector<MockNodeInsertSpec> nc;
        for (const auto& s : nodeSpecs) {
            nc.push_back(s.copy());
        }
        std::vector<MockRelInsertSpec> rc;
        for (const auto& s : relSpecs) {
            rc.push_back(s.copy());
        }
        return std::make_unique<MockInsertOperator>(db, std::move(nc), std::move(rc),
            children[0]->copy(), id, printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::vector<MockNodeInsertSpec> nodeSpecs;
    std::vector<MockRelInsertSpec> relSpecs;
};

struct MockSetSpec {
    TableType tableType;
    DataPos idPos;
    DataPos propVecPos;
    std::string propName;
    std::unique_ptr<ExpressionEvaluator> evaluator;

    MockSetSpec copy() const { return {tableType, idPos, propVecPos, propName, evaluator->copy()}; }
};

static void executeMockSet(MockSnapshot& snap, MockSetSpec& spec, ResultSet* resultSet) {
    auto idVec = resultSet->getValueVector(spec.idPos);
    auto idPos = idVec->state->getSelVector()[0];
    if (idVec->isNull(idPos)) {
        return;
    }
    auto val = evaluateSingleValue(*spec.evaluator);
    if (spec.tableType == TableType::NODE) {
        auto nodeID = idVec->getValue<nodeID_t>(idPos);
        auto& tableData = snap.nodeTables.at(nodeID.tableID);
        auto propID = tableData.entry->getPropertyID(spec.propName);
        tableData.rows[nodeID.offset].props[propID].copyValueFrom(val);
    } else {
        auto relID = idVec->getValue<internalID_t>(idPos);
        auto& relData = snap.relTables.at(relID.tableID);
        auto propID = relData.entry->getPropertyID(spec.propName);
        relData.rows[relID.offset].props[propID - 1].copyValueFrom(val);
    }
    if (spec.propVecPos.isValid()) {
        auto vec = resultSet->getValueVector(spec.propVecPos);
        auto pos = vec->state->getSelVector()[0];
        writeValueToVector(*vec, pos, val);
    }
}

class MockSetPropertyOperator final : public PhysicalOperator {
public:
    MockSetPropertyOperator(AttachedDatabase* db, std::vector<MockSetSpec> specs,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::SET_PROPERTY, std::move(child), id,
              std::move(printInfo)},
          db{db}, specs{std::move(specs)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* context) override {
        this->resultSet = resultSet_;
        for (auto& spec : specs) {
            spec.evaluator->init(*resultSet_, context->clientContext);
        }
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        if (!children[0]->getNextTuple(context)) {
            return false;
        }
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        auto& snap = tx.getMutableSnapshot();
        for (auto& spec : specs) {
            executeMockSet(snap, spec, resultSet);
        }
        return true;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        std::vector<MockSetSpec> copied;
        for (const auto& s : specs) {
            copied.push_back(s.copy());
        }
        return std::make_unique<MockSetPropertyOperator>(db, std::move(copied), children[0]->copy(),
            id, printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::vector<MockSetSpec> specs;
};

struct MockDeleteSpec {
    TableType tableType;
    DeleteNodeType deleteType;
    DataPos idPos;
};

class MockDeleteOperator final : public PhysicalOperator {
public:
    MockDeleteOperator(AttachedDatabase* db, std::vector<MockDeleteSpec> specs,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::DELETE_, std::move(child), id,
              std::move(printInfo)},
          db{db}, specs{std::move(specs)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* /*context*/) override {
        this->resultSet = resultSet_;
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        if (!children[0]->getNextTuple(context)) {
            return false;
        }
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        auto& snap = tx.getMutableSnapshot();
        for (const auto& spec : specs) {
            auto idVec = resultSet->getValueVector(spec.idPos);
            auto pos = idVec->state->getSelVector()[0];
            if (idVec->isNull(pos)) {
                continue;
            }
            if (spec.tableType == TableType::NODE) {
                auto nodeID = idVec->getValue<nodeID_t>(pos);
                auto& tableData = snap.nodeTables.at(nodeID.tableID);
                auto& row = tableData.rows[nodeID.offset];
                if (row.deleted) {
                    continue;
                }
                for (auto& [_, relData] : snap.relTables) {
                    for (auto& relRow : relData.rows) {
                        if (relRow.deleted) {
                            continue;
                        }
                        const bool touches = (relRow.srcTableID == nodeID.tableID &&
                                                 relRow.srcOffset == nodeID.offset) ||
                                             (relRow.dstTableID == nodeID.tableID &&
                                                 relRow.dstOffset == nodeID.offset);
                        if (touches) {
                            if (spec.deleteType == DeleteNodeType::DETACH_DELETE) {
                                relRow.deleted = true;
                            } else {
                                throw RuntimeException(std::format(
                                    "Cannot delete node with offset {} because it still has "
                                    "connected relationships. Use DETACH DELETE.",
                                    nodeID.offset));
                            }
                        }
                    }
                }
                auto pkID = tableData.entry->getPrimaryKeyID();
                tableData.pkToOffset.erase(valueKey(row.props[pkID]));
                row.deleted = true;
            } else {
                auto relID = idVec->getValue<internalID_t>(pos);
                snap.relTables.at(relID.tableID).rows[relID.offset].deleted = true;
            }
        }
        return true;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        return std::make_unique<MockDeleteOperator>(db, specs, children[0]->copy(), id,
            printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::vector<MockDeleteSpec> specs;
};

class MockMergeOperator final : public PhysicalOperator {
public:
    MockMergeOperator(AttachedDatabase* db, DataPos existenceMarkPos,
        std::vector<MockNodeInsertSpec> nodeInserts, std::vector<MockRelInsertSpec> relInserts,
        std::vector<MockSetSpec> onCreateSets, std::vector<MockSetSpec> onMatchSets,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{PhysicalOperatorType::MERGE, std::move(child), id, std::move(printInfo)},
          db{db}, existenceMarkPos{existenceMarkPos}, nodeInserts{std::move(nodeInserts)},
          relInserts{std::move(relInserts)}, onCreateSets{std::move(onCreateSets)},
          onMatchSets{std::move(onMatchSets)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* context) override {
        this->resultSet = resultSet_;
        existenceMarkVec = resultSet_->getValueVector(existenceMarkPos).get();
        for (auto& spec : nodeInserts) {
            for (auto& e : spec.evaluators) {
                e->init(*resultSet_, context->clientContext);
            }
        }
        for (auto& spec : relInserts) {
            for (auto& e : spec.evaluators) {
                e->init(*resultSet_, context->clientContext);
            }
        }
        for (auto& spec : onCreateSets) {
            spec.evaluator->init(*resultSet_, context->clientContext);
        }
        for (auto& spec : onMatchSets) {
            spec.evaluator->init(*resultSet_, context->clientContext);
        }
    }

    bool getNextTuplesInternal(ExecutionContext* context) override {
        if (!children[0]->getNextTuple(context)) {
            return false;
        }
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        auto& snap = tx.getMutableSnapshot();
        auto markPos = existenceMarkVec->state->getSelVector()[0];
        bool exists =
            !existenceMarkVec->isNull(markPos) && existenceMarkVec->getValue<bool>(markPos);
        if (!exists) {
            for (auto& spec : nodeInserts) {
                executeMockNodeInsert(snap, spec, resultSet);
            }
            for (auto& spec : relInserts) {
                executeMockRelInsert(snap, spec, resultSet);
            }
            for (auto& spec : onCreateSets) {
                executeMockSet(snap, spec, resultSet);
            }
        } else {
            for (auto& spec : onMatchSets) {
                executeMockSet(snap, spec, resultSet);
            }
        }
        return true;
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        std::vector<MockNodeInsertSpec> nc;
        for (const auto& s : nodeInserts) {
            nc.push_back(s.copy());
        }
        std::vector<MockRelInsertSpec> rc;
        for (const auto& s : relInserts) {
            rc.push_back(s.copy());
        }
        std::vector<MockSetSpec> oc;
        for (const auto& s : onCreateSets) {
            oc.push_back(s.copy());
        }
        std::vector<MockSetSpec> om;
        for (const auto& s : onMatchSets) {
            om.push_back(s.copy());
        }
        return std::make_unique<MockMergeOperator>(db, existenceMarkPos, std::move(nc),
            std::move(rc), std::move(oc), std::move(om), children[0]->copy(), id,
            printInfo->copy());
    }

private:
    AttachedDatabase* db;
    DataPos existenceMarkPos;
    ValueVector* existenceMarkVec = nullptr;
    std::vector<MockNodeInsertSpec> nodeInserts;
    std::vector<MockRelInsertSpec> relInserts;
    std::vector<MockSetSpec> onCreateSets;
    std::vector<MockSetSpec> onMatchSets;
};

class MockCopyFromSink final : public Sink {
public:
    MockCopyFromSink(AttachedDatabase* db, std::string tableName, TableType tableType,
        std::string fromTableName, std::string toTableName,
        std::vector<std::unique_ptr<ExpressionEvaluator>> evaluators,
        std::shared_ptr<FactorizedTable> fTable, std::unique_ptr<PhysicalOperator> child,
        physical_op_id id, std::unique_ptr<OPPrintInfo> printInfo)
        : Sink{PhysicalOperatorType::BATCH_INSERT, std::move(child), id, std::move(printInfo)},
          db{db}, tableName{std::move(tableName)}, tableType{tableType},
          fromTableName{std::move(fromTableName)}, toTableName{std::move(toTableName)},
          evaluators{std::move(evaluators)}, fTable{std::move(fTable)} {}

    bool isParallel() const override { return false; }

    void initLocalStateInternal(ResultSet* resultSet_, ExecutionContext* context) override {
        this->resultSet = resultSet_;
        for (auto& eval : evaluators) {
            eval->init(*resultSet_, context->clientContext);
        }
    }

    void executeInternal(ExecutionContext* context) override {
        auto& tx =
            StorageTransaction::get(*context->clientContext, *db).cast<MockStorageTransaction>();
        auto& snap = tx.getMutableSnapshot();
        uint64_t numCopied = 0;
        while (children[0]->getNextTuple(context)) {
            for (auto& eval : evaluators) {
                eval->evaluate();
            }
            // Determine number of rows in the current chunk from the first unflat evaluator.
            sel_t numRows = 1;
            const SelectionVector* selVec = nullptr;
            for (auto& eval : evaluators) {
                if (!eval->resultVector->state->isFlat()) {
                    selVec = &eval->resultVector->state->getSelVector();
                    numRows = selVec->getSelSize();
                    break;
                }
            }
            for (sel_t i = 0; i < numRows; ++i) {
                sel_t pos = selVec ? (*selVec)[i] : 0;
                if (tableType == TableType::NODE) {
                    auto* entry = snap.findTableByName(tableName);
                    auto& tableData = snap.nodeTables.at(entry->getTableID());
                    auto pkID = tableData.entry->getPrimaryKeyID();
                    MockNodeRow row;
                    row.offset = tableData.rows.size();
                    for (auto& eval : evaluators) {
                        row.props.push_back(evaluateValueAt(*eval, pos));
                    }
                    auto pkKey = valueKey(row.props[pkID]);
                    if (tableData.pkToOffset.contains(pkKey)) {
                        throw RuntimeException(std::format(
                            "Duplicate primary key '{}' in table '{}'.", pkKey, tableName));
                    }
                    tableData.pkToOffset.emplace(std::move(pkKey), row.offset);
                    tableData.rows.push_back(std::move(row));
                    ++numCopied;
                } else {
                    auto* relEntry = snap.findTableByName(tableName);
                    auto* fromEntry = snap.findTableByName(fromTableName);
                    auto* toEntry = snap.findTableByName(toTableName);
                    auto& relData = snap.relTables.at(relEntry->getTableID());
                    auto& fromData = snap.nodeTables.at(fromEntry->getTableID());
                    auto& toData = snap.nodeTables.at(toEntry->getTableID());
                    auto srcKey = valueKey(evaluateValueAt(*evaluators[0], pos));
                    auto dstKey = valueKey(evaluateValueAt(*evaluators[1], pos));
                    if (!fromData.pkToOffset.contains(srcKey) ||
                        !toData.pkToOffset.contains(dstKey)) {
                        throw RuntimeException(
                            std::format("Cannot find endpoint key '{}' or '{}' during COPY FROM.",
                                srcKey, dstKey));
                    }
                    MockRelRow row;
                    row.offset = relData.rows.size();
                    row.srcTableID = fromEntry->getTableID();
                    row.dstTableID = toEntry->getTableID();
                    row.srcOffset = fromData.pkToOffset.at(srcKey);
                    row.dstOffset = toData.pkToOffset.at(dstKey);
                    for (size_t c = 2; c < evaluators.size(); ++c) {
                        row.props.push_back(evaluateValueAt(*evaluators[c], pos));
                    }
                    relData.rows.push_back(std::move(row));
                    ++numCopied;
                }
            }
        }
        auto* mm = MemoryManager::Get(*context->clientContext);
        auto msg = std::format("{} tuples have been copied to the {} table.", numCopied, tableName);
        if (tableType == TableType::NODE) {
            FactorizedTableUtils::appendNodeCopyResultToTable(fTable.get(), msg, 0, {}, mm);
        } else {
            FactorizedTableUtils::appendStringToTable(fTable.get(), msg, mm);
        }
    }

    std::shared_ptr<FactorizedTable> getResultFTable() const override { return fTable; }

    std::unique_ptr<QueryResult> getQueryResult() const override {
        return std::make_unique<MaterializedQueryResult>(fTable);
    }

    std::unique_ptr<PhysicalOperator> copy() override {
        std::vector<std::unique_ptr<ExpressionEvaluator>> copied;
        for (const auto& e : evaluators) {
            copied.push_back(e->copy());
        }
        return std::make_unique<MockCopyFromSink>(db, tableName, tableType, fromTableName,
            toTableName, std::move(copied), fTable, children[0]->copy(), id, printInfo->copy());
    }

private:
    AttachedDatabase* db;
    std::string tableName;
    TableType tableType;
    std::string fromTableName;
    std::string toTableName;
    std::vector<std::unique_ptr<ExpressionEvaluator>> evaluators;
    std::shared_ptr<FactorizedTable> fTable;
};

// ---------------------------------------------------------------------------
// Extension-owned Catalog subclass
// ---------------------------------------------------------------------------

class MockStorageCatalog final : public Catalog {
public:
    explicit MockStorageCatalog(std::shared_ptr<MockGraphStore> store) : store{std::move(store)} {}

    bool containsTable(const Transaction* transaction, const std::string& tableName,
        bool /*useInternal*/ = true) const override {
        return activeSnapshot(transaction).findTableByName(tableName) != nullptr;
    }

    bool containsTable(const Transaction* transaction, table_id_t tableID,
        bool /*useInternal*/ = true) const override {
        return activeSnapshot(transaction).findTableByID(tableID) != nullptr;
    }

    TableCatalogEntry* getTableCatalogEntry(const Transaction* transaction,
        const std::string& tableName, bool /*useInternal*/ = true) const override {
        auto* entry = activeSnapshot(transaction).findTableByName(tableName);
        if (!entry) {
            throw RuntimeException(std::format("Table '{}' does not exist.", tableName));
        }
        entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
        return entry;
    }

    TableCatalogEntry* getTableCatalogEntry(const Transaction* transaction,
        table_id_t tableID) const override {
        auto* entry = activeSnapshot(transaction).findTableByID(tableID);
        if (!entry) {
            throw RuntimeException(std::format("Table ID {} does not exist.", tableID));
        }
        entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
        return entry;
    }

    std::vector<NodeTableCatalogEntry*> getNodeTableEntries(const Transaction* transaction,
        bool /*useInternal*/ = true) const override {
        std::vector<NodeTableCatalogEntry*> result;
        const auto& snap = activeSnapshot(transaction);
        for (const auto& [_, t] : snap.nodeTables) {
            t.entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
            result.push_back(t.entry.get());
        }
        return result;
    }

    std::vector<RelGroupCatalogEntry*> getRelGroupEntries(const Transaction* transaction,
        bool /*useInternal*/ = true) const override {
        std::vector<RelGroupCatalogEntry*> result;
        const auto& snap = activeSnapshot(transaction);
        for (const auto& [_, t] : snap.relTables) {
            t.entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
            result.push_back(t.entry.get());
        }
        return result;
    }

    std::vector<TableCatalogEntry*> getTableEntries(const Transaction* transaction,
        bool /*useInternal*/ = true) const override {
        std::vector<TableCatalogEntry*> result;
        const auto& snap = activeSnapshot(transaction);
        for (const auto& [_, t] : snap.nodeTables) {
            t.entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
            result.push_back(t.entry.get());
        }
        for (const auto& [_, t] : snap.relTables) {
            t.entry->setOwningCatalog(const_cast<MockStorageCatalog*>(this));
            result.push_back(t.entry.get());
        }
        return result;
    }

    CatalogEntry* createTable(ClientContext& /*context*/, StorageTransaction& transaction,
        const BoundCreateTableInfo& info) override {
        auto& snap = transaction.cast<MockStorageTransaction>().getMutableSnapshot();
        auto tid = snap.nextTableID++;
        if (info.type == CatalogEntryType::NODE_TABLE_ENTRY) {
            auto& extra = *info.extraInfo->constPtrCast<BoundExtraCreateNodeTableInfo>();
            auto entry =
                std::make_unique<NodeTableCatalogEntry>(info.tableName, extra.primaryKeyName);
            entry->setOID(tid);
            entry->setOwningCatalog(this);
            for (const auto& def : extra.propertyDefinitions) {
                entry->addProperty(def);
            }
            auto* raw = entry.get();
            MockNodeTableData data;
            data.entry = std::move(entry);
            snap.nodeTables.emplace(tid, std::move(data));
            return raw;
        } else if (info.type == CatalogEntryType::REL_GROUP_ENTRY) {
            auto& extra = *info.extraInfo->constPtrCast<BoundExtraCreateRelTableGroupInfo>();
            std::vector<RelTableCatalogInfo> relInfos;
            for (const auto& ri : extra.relTableInfos) {
                relInfos.emplace_back(ri.nodePair, tid, ri.srcMultiplicity, ri.dstMultiplicity);
            }
            auto entry =
                std::make_unique<RelGroupCatalogEntry>(info.tableName, extra.srcMultiplicity,
                    extra.dstMultiplicity, extra.storageDirection, std::move(relInfos));
            entry->setOID(tid);
            entry->setOwningCatalog(this);
            for (const auto& def : extra.propertyDefinitions) {
                entry->addProperty(def);
            }
            auto* raw = entry.get();
            MockRelTableData data;
            data.entry = std::move(entry);
            snap.relTables.emplace(tid, std::move(data));
            return raw;
        }
        throw RuntimeException("Unsupported table entry type.");
    }

    void dropTable(ClientContext& /*context*/, StorageTransaction& transaction,
        const DropInfo& dropInfo) override {
        auto& snap = transaction.cast<MockStorageTransaction>().getMutableSnapshot();
        auto* entry = snap.findTableByName(dropInfo.name);
        if (!entry) {
            throw RuntimeException(std::format("Table '{}' does not exist.", dropInfo.name));
        }
        auto tid = entry->getTableID();
        if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
            for (const auto& [_, relData] : snap.relTables) {
                if (relData.entry->isParent(tid)) {
                    throw RuntimeException(
                        std::format("Cannot drop node table '{}': referenced by rel table '{}'.",
                            dropInfo.name, relData.entry->getName()));
                }
            }
            snap.nodeTables.erase(tid);
        } else {
            snap.relTables.erase(tid);
        }
    }

    void alterTable(ClientContext& context, StorageTransaction& transaction,
        const BoundAlterInfo& alterInfo) override {
        auto& snap = transaction.cast<MockStorageTransaction>().getMutableSnapshot();
        auto* entry = snap.findTableByName(alterInfo.tableName);
        if (!entry) {
            throw RuntimeException(std::format("Table '{}' does not exist.", alterInfo.tableName));
        }
        auto tid = entry->getTableID();
        switch (alterInfo.alterType) {
        case AlterType::ADD_PROPERTY: {
            auto& extra = alterInfo.extraInfo->constCast<BoundExtraAddPropertyInfo>();
            auto defaultVal = Value::createNullValue(extra.propertyDefinition.getType());
            if (extra.boundDefault != nullptr) {
                ExpressionMapper mapper;
                auto eval = mapper.getConstantEvaluator(extra.boundDefault);
                ResultSet emptyRS;
                eval->init(emptyRS, &context);
                defaultVal = evaluateSingleValue(*eval);
            }
            entry->addProperty(extra.propertyDefinition);
            if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
                for (auto& row : snap.nodeTables.at(tid).rows) {
                    row.props.push_back(defaultVal);
                }
            } else {
                for (auto& row : snap.relTables.at(tid).rows) {
                    row.props.push_back(defaultVal);
                }
            }
        } break;
        case AlterType::DROP_PROPERTY: {
            auto& extra = alterInfo.extraInfo->constCast<BoundExtraDropPropertyInfo>();
            auto propID = entry->getPropertyID(extra.propertyName);
            entry->dropProperty(extra.propertyName);
            if (entry->getType() == CatalogEntryType::NODE_TABLE_ENTRY) {
                for (auto& row : snap.nodeTables.at(tid).rows) {
                    row.props.erase(row.props.begin() + propID);
                }
            } else {
                for (auto& row : snap.relTables.at(tid).rows) {
                    row.props.erase(row.props.begin() + (propID - 1));
                }
            }
        } break;
        case AlterType::RENAME_PROPERTY: {
            auto& extra = alterInfo.extraInfo->constCast<BoundExtraRenamePropertyInfo>();
            entry->renameProperty(extra.oldName, extra.newName);
        } break;
        case AlterType::RENAME: {
            auto& extra = alterInfo.extraInfo->constCast<BoundExtraRenameTableInfo>();
            entry->rename(extra.newName);
        } break;
        case AlterType::COMMENT: {
            auto& extra = alterInfo.extraInfo->constCast<BoundExtraCommentInfo>();
            entry->setComment(extra.comment);
        } break;
        default:
            throw RuntimeException("Unsupported ALTER operation on mock storage extension.");
        }
    }

    std::unique_ptr<PhysicalOperator> planScanNodeTable(PlanMapper& mapper,
        const LogicalScanNodeTable& scan) override {
        const auto* outSchema = scan.getSchema();
        auto nodeIDPos = mapper.getDataPos(*scan.getNodeID(), *outSchema);
        std::vector<std::string> propNames;
        std::vector<DataPos> propPositions;
        for (const auto& expr : scan.getProperties()) {
            propNames.push_back(expr->constCast<PropertyExpression>().getPropertyName());
            propPositions.push_back(mapper.getDataPos(*expr, *outSchema));
        }
        return std::make_unique<MockNodeScanOperator>(getAttachedDatabase(), scan.getTableIDs(),
            nodeIDPos, std::move(propNames), std::move(propPositions), mapper.getOperatorID(),
            std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planExtend(PlanMapper& mapper, const LogicalExtend& extend,
        std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* inSchema = extend.getChild(0)->getSchema();
        const auto* outSchema = extend.getSchema();
        auto inNodeIDPos = mapper.getDataPos(*extend.getBoundNode()->getInternalID(), *inSchema);
        auto outNbrIDPos = mapper.getDataPos(*extend.getNbrNode()->getInternalID(), *outSchema);
        std::vector<std::string> propNames;
        std::vector<bool> propIsInternalID;
        std::vector<DataPos> propPositions;
        for (const auto& expr : extend.getProperties()) {
            auto& prop = expr->constCast<PropertyExpression>();
            propNames.push_back(prop.getPropertyName());
            propIsInternalID.push_back(prop.isInternalID());
            propPositions.push_back(mapper.getDataPos(*expr, *outSchema));
        }
        return std::make_unique<MockExtendOperator>(getAttachedDatabase(),
            extend.getRel()->getTableIDs(), extend.getDirection(), inNodeIDPos, outNbrIDPos,
            std::move(propNames), std::move(propIsInternalID), std::move(propPositions),
            std::move(prevOperator), mapper.getOperatorID(), std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planInsert(PlanMapper& mapper, const LogicalInsert& insert,
        std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* inSchema = insert.getChild(0)->getSchema();
        const auto* outSchema = insert.getSchema();
        std::vector<MockNodeInsertSpec> nodeSpecs;
        std::vector<MockRelInsertSpec> relSpecs;
        for (const auto& info : insert.getInfos()) {
            if (info.tableType == TableType::NODE) {
                nodeSpecs.push_back(buildNodeInsertSpec(mapper, info, *inSchema, *outSchema));
            } else {
                relSpecs.push_back(buildRelInsertSpec(mapper, info, *inSchema, *outSchema));
            }
        }
        return std::make_unique<MockInsertOperator>(getAttachedDatabase(), std::move(nodeSpecs),
            std::move(relSpecs), std::move(prevOperator), mapper.getOperatorID(),
            std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planSetProperty(PlanMapper& mapper,
        const LogicalSetProperty& setProperty,
        std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* inSchema = setProperty.getChild(0)->getSchema();
        std::vector<MockSetSpec> specs;
        for (const auto& info : setProperty.getInfos()) {
            specs.push_back(buildSetSpec(mapper, info, *inSchema));
        }
        return std::make_unique<MockSetPropertyOperator>(getAttachedDatabase(), std::move(specs),
            std::move(prevOperator), mapper.getOperatorID(), std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planDelete(PlanMapper& mapper, const LogicalDelete& del,
        std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* inSchema = del.getChild(0)->getSchema();
        std::vector<MockDeleteSpec> specs;
        for (const auto& info : del.getInfos()) {
            auto& pattern = info.pattern->constCast<NodeOrRelExpression>();
            specs.push_back(MockDeleteSpec{info.tableType, info.deleteType,
                mapper.getDataPos(*pattern.getInternalID(), *inSchema)});
        }
        return std::make_unique<MockDeleteOperator>(getAttachedDatabase(), std::move(specs),
            std::move(prevOperator), mapper.getOperatorID(), std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planMerge(PlanMapper& mapper, const LogicalMerge& merge,
        std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* inSchema = merge.getChild(0)->getSchema();
        const auto* outSchema = merge.getSchema();
        auto existenceMarkPos = mapper.getDataPos(*merge.getExistenceMark(), *inSchema);
        std::vector<MockNodeInsertSpec> nodeInserts;
        for (const auto& info : merge.getInsertNodeInfos()) {
            nodeInserts.push_back(buildNodeInsertSpec(mapper, info, *inSchema, *outSchema));
        }
        std::vector<MockRelInsertSpec> relInserts;
        for (const auto& info : merge.getInsertRelInfos()) {
            relInserts.push_back(buildRelInsertSpec(mapper, info, *inSchema, *outSchema));
        }
        std::vector<MockSetSpec> onCreateSets;
        for (const auto& info : merge.getOnCreateSetNodeInfos()) {
            onCreateSets.push_back(buildSetSpec(mapper, info, *inSchema));
        }
        for (const auto& info : merge.getOnCreateSetRelInfos()) {
            onCreateSets.push_back(buildSetSpec(mapper, info, *inSchema));
        }
        std::vector<MockSetSpec> onMatchSets;
        for (const auto& info : merge.getOnMatchSetNodeInfos()) {
            onMatchSets.push_back(buildSetSpec(mapper, info, *inSchema));
        }
        for (const auto& info : merge.getOnMatchSetRelInfos()) {
            onMatchSets.push_back(buildSetSpec(mapper, info, *inSchema));
        }
        return std::make_unique<MockMergeOperator>(getAttachedDatabase(), existenceMarkPos,
            std::move(nodeInserts), std::move(relInserts), std::move(onCreateSets),
            std::move(onMatchSets), std::move(prevOperator), mapper.getOperatorID(),
            std::make_unique<OPPrintInfo>());
    }

    std::unique_ptr<PhysicalOperator> planCopyFrom(PlanMapper& mapper,
        const LogicalCopyFrom& copyFrom, std::unique_ptr<PhysicalOperator> prevOperator) override {
        const auto* info = copyFrom.getInfo();
        const auto* schema = copyFrom.getSchema();
        auto* mm = MemoryManager::Get(*mapper.getClientContext());
        auto fTable = info->tableType == TableType::NODE ?
                          FactorizedTableUtils::getNodeCopyResultFTable(mm) :
                          FactorizedTableUtils::getSingleStringColumnFTable(mm);
        ExpressionMapper exprMapper(schema);
        std::vector<std::unique_ptr<ExpressionEvaluator>> evaluators;
        for (const auto& expr : info->columnExprs) {
            evaluators.push_back(exprMapper.getEvaluator(expr));
        }
        std::string fromTable, toTable;
        if (info->tableType == TableType::REL) {
            auto& extra = info->extraInfo->constCast<ExtraBoundCopyRelInfo>();
            fromTable = extra.fromTableName;
            toTable = extra.toTableName;
        }
        auto sink = std::make_unique<MockCopyFromSink>(getAttachedDatabase(), info->tableName,
            info->tableType, std::move(fromTable), std::move(toTable), std::move(evaluators),
            std::move(fTable), std::move(prevOperator), mapper.getOperatorID(),
            std::make_unique<OPPrintInfo>());
        sink->setDescriptor(std::make_unique<ResultSetDescriptor>(copyFrom.getSchema()));
        return sink;
    }

private:
    const MockSnapshot& activeSnapshot(const Transaction* transaction) const {
        if (auto* stx = tryGetStorageTransaction(transaction)) {
            return stx->cast<MockStorageTransaction>().getActiveSnapshot();
        }
        // Fallback for non-transactional metadata inspection (e.g. DUMMY_TRANSACTION).
        fallbackSnap = store->pinSnapshot();
        return *fallbackSnap;
    }

    static MockNodeInsertSpec buildNodeInsertSpec(PlanMapper& mapper, const LogicalInsertInfo& info,
        const Schema& inSchema, const Schema& outSchema) {
        auto& node = info.pattern->constCast<NodeExpression>();
        MockNodeInsertSpec spec;
        spec.tableID = node.getEntry(0)->getTableID();
        spec.nodeIDPos = outSchema.isExpressionInScope(*node.getInternalID()) ?
                             mapper.getDataPos(*node.getInternalID(), outSchema) :
                             DataPos::getInvalidPos();
        for (size_t i = 0; i < info.columnDataExprs.size(); ++i) {
            if (info.isReturnColumnExprs[i]) {
                spec.returnPositions.push_back(mapper.getDataPos(*info.columnExprs[i], outSchema));
            } else {
                spec.returnPositions.push_back(DataPos::getInvalidPos());
            }
        }
        ExpressionMapper exprMapper(&inSchema);
        for (const auto& expr : info.columnDataExprs) {
            spec.evaluators.push_back(exprMapper.getEvaluator(expr));
        }
        return spec;
    }

    static MockRelInsertSpec buildRelInsertSpec(PlanMapper& mapper, const LogicalInsertInfo& info,
        const Schema& inSchema, const Schema& outSchema) {
        auto& rel = info.pattern->constCast<RelExpression>();
        MockRelInsertSpec spec;
        spec.relTableID = rel.getEntry(0)->getTableID();
        spec.srcNodeIDPos = mapper.getDataPos(*rel.getSrcNode()->getInternalID(), inSchema);
        spec.dstNodeIDPos = mapper.getDataPos(*rel.getDstNode()->getInternalID(), inSchema);
        if (outSchema.isExpressionInScope(*rel.getInternalID())) {
            spec.relIDPos = mapper.getDataPos(*rel.getInternalID(), outSchema);
        } else if (inSchema.isExpressionInScope(*rel.getInternalID())) {
            spec.relIDPos = mapper.getDataPos(*rel.getInternalID(), inSchema);
        } else {
            spec.relIDPos = DataPos::getInvalidPos();
        }
        for (size_t i = 0; i < info.columnDataExprs.size(); ++i) {
            if (info.isReturnColumnExprs[i]) {
                spec.returnPositions.push_back(mapper.getDataPos(*info.columnExprs[i], outSchema));
            } else {
                spec.returnPositions.push_back(DataPos::getInvalidPos());
            }
        }
        ExpressionMapper exprMapper(&outSchema);
        for (const auto& expr : info.columnDataExprs) {
            spec.evaluators.push_back(exprMapper.getEvaluator(expr));
        }
        return spec;
    }

    static MockSetSpec buildSetSpec(PlanMapper& mapper, const BoundSetPropertyInfo& info,
        const Schema& schema) {
        auto& pattern = info.pattern->constCast<NodeOrRelExpression>();
        auto& prop = info.column->constCast<PropertyExpression>();
        auto idPos = mapper.getDataPos(*pattern.getInternalID(), schema);
        auto propPos = schema.isExpressionInScope(prop) ? mapper.getDataPos(prop, schema) :
                                                          DataPos::getInvalidPos();
        ExpressionMapper exprMapper(&schema);
        return MockSetSpec{info.tableType, idPos, propPos, prop.getPropertyName(),
            exprMapper.getEvaluator(info.columnData)};
    }

    std::shared_ptr<MockGraphStore> store;
    mutable std::shared_ptr<const MockSnapshot> fallbackSnap;
};

} // namespace

class WritableStorageExtensionTest : public ::testing::Test {
protected:
    void SetUp() override {
        systemConfig = SystemConfig(1ull << 28);
        database = std::make_unique<Database>("", systemConfig);
        extInfo = std::make_shared<MockExtensionInfo>();
        database->registerStorageExtension("mockgraph",
            std::make_unique<TestStorageExtension>(extInfo));
        conn1 = std::make_unique<Connection>(database.get());
        conn2 = std::make_unique<Connection>(database.get());
    }

    void TearDown() override {
        conn2.reset();
        conn1.reset();
        database.reset();
        for (const auto& path : tempFiles) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    }

    class TestStorageExtension final : public StorageExtension {
    public:
        explicit TestStorageExtension(std::shared_ptr<MockExtensionInfo> info)
            : StorageExtension{attachCatalog, createTxnManager, std::move(info)} {}

        bool canHandleDB(std::string dbType) const override {
            return StringUtils::caseInsensitiveEquals(dbType, "mockgraph");
        }

        static std::unique_ptr<Catalog> attachCatalog(StorageExtensionInfo* storageInfo,
            ClientContext& /*context*/, AttachedDatabase& db, const std::string& /*dbName*/,
            const std::string& dbPath, const AttachOption& /*options*/) {
            auto* info = dynamic_cast<MockExtensionInfo*>(storageInfo);
            auto store = info->getOrCreateStore(dbPath);
            // Record path -> store for createTxnManager via dbName map.
            std::lock_guard lck{lastAttachedMtx};
            dbToStore[&db] = store;
            return std::make_unique<MockStorageCatalog>(std::move(store));
        }

        static std::unique_ptr<StorageTransactionManager> createTxnManager(
            StorageExtensionInfo* /*storageInfo*/, AttachedDatabase& db, Catalog& catalog) {
            std::shared_ptr<MockGraphStore> store;
            {
                std::lock_guard lck{lastAttachedMtx};
                store = dbToStore.at(&db);
                dbToStore.erase(&db);
            }
            return std::make_unique<MockStorageTransactionManager>(db, catalog, std::move(store));
        }

        inline static std::mutex lastAttachedMtx;
        inline static std::unordered_map<AttachedDatabase*, std::shared_ptr<MockGraphStore>>
            dbToStore;
    };

    std::unique_ptr<QueryResult> exec(Connection& conn, const std::string& query) {
        auto res = conn.query(query);
        EXPECT_TRUE(res->isSuccess())
            << "Query failed: " << query << "\nError: " << res->getErrorMessage();
        return res;
    }

    std::string execExpectError(Connection& conn, const std::string& query) {
        auto res = conn.query(query);
        EXPECT_FALSE(res->isSuccess()) << "Expected query to fail: " << query;
        return res->getErrorMessage();
    }

    std::string writeTempCSV(const std::string& filename, const std::string& content) {
        auto path = (std::filesystem::temp_directory_path() / filename).string();
        std::ofstream out(path);
        out << content;
        out.close();
        tempFiles.push_back(path);
        return path;
    }

    SystemConfig systemConfig;
    std::unique_ptr<Database> database;
    std::shared_ptr<MockExtensionInfo> extInfo;
    std::unique_ptr<Connection> conn1;
    std::unique_ptr<Connection> conn2;
    std::vector<std::string> tempFiles;
};

TEST_F(WritableStorageExtensionTest, AttachUseDetachAndCatalogInspection) {
    exec(*conn1, "ATTACH 'store_a' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING, age INT64)");
    exec(*conn1, "CREATE REL TABLE ext.Knows (FROM ext.Person TO ext.Person, since INT64)");

    // CALL show_tables() surfaces tables from the extension catalog.
    auto tablesRes =
        exec(*conn1, "CALL show_tables() RETURN name, type, `database name` ORDER BY name");
    ASSERT_EQ(tablesRes->getNumTuples(), 2u);
    auto row0 = tablesRes->getNext();
    EXPECT_EQ(row0->getValue(0)->toString(), "Knows");
    EXPECT_EQ(row0->getValue(1)->toString(), "REL");
    EXPECT_EQ(row0->getValue(2)->toString(), "ext(mockgraph)");
    auto row1 = tablesRes->getNext();
    EXPECT_EQ(row1->getValue(0)->toString(), "Person");
    EXPECT_EQ(row1->getValue(1)->toString(), "NODE");

    // CALL table_info('ext.Person') returns full node property metadata.
    auto infoRes = exec(*conn1, "CALL table_info('ext.Person') RETURN name, type, `primary key`");
    ASSERT_EQ(infoRes->getNumTuples(), 3u);
    EXPECT_EQ(infoRes->getNext()->getValue(2)->getValue<bool>(), true);

    // USE ext enables unqualified DDL, DML, and queries.
    exec(*conn1, "USE ext");
    exec(*conn1, "CREATE (:Person {id: 1, name: 'Alice', age: 30})");
    auto scanRes = exec(*conn1, "MATCH (p:Person) RETURN p.id, p.name, p.age");
    ASSERT_EQ(scanRes->getNumTuples(), 1u);
    auto r = scanRes->getNext();
    EXPECT_EQ(r->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(r->getValue(1)->toString(), "Alice");
    EXPECT_EQ(r->getValue(2)->getValue<int64_t>(), 30);

    // USE main switches the default database back to native.
    exec(*conn1, "USE main");
    exec(*conn1, "CREATE NODE TABLE NativeOnly (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE (:NativeOnly {id: 7})");
    auto nativeOnlyRes = exec(*conn1, "MATCH (n:NativeOnly) RETURN n.id");
    ASSERT_EQ(nativeOnlyRes->getNumTuples(), 1u);
    EXPECT_EQ(nativeOnlyRes->getNext()->getValue(0)->getValue<int64_t>(), 7);

    // Cannot DETACH while the attached database has an active transaction in this connection.
    exec(*conn1, "USE ext");
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "MATCH (p:Person) RETURN p.name");
    auto err = execExpectError(*conn1, "DETACH ext");
    EXPECT_NE(err.find("active transaction"), std::string::npos);

    // After rollback/end of transaction, DETACH succeeds.
    exec(*conn1, "DETACH ext");
    execExpectError(*conn1, "MATCH (p:ext.Person) RETURN p.name");
}

TEST_F(WritableStorageExtensionTest, DetachFailsWhileAnotherConnectionHasActiveTransaction) {
    exec(*conn1, "ATTACH 'store_detach_other' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING)");

    // conn1 lazily starts an attached StorageTransaction on first access.
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "MATCH (p:ext.Person) RETURN p.name");

    // Detaching from another connection must not destroy the AttachedDatabase while conn1
    // still holds a raw pointer to it through its attached transaction entry.
    auto err = execExpectError(*conn2, "DETACH ext");
    EXPECT_NE(err.find("active transaction"), std::string::npos);

    // Refused detach must leave the attached database intact and usable.
    auto scanRes = exec(*conn1, "MATCH (p:ext.Person) RETURN p.name");
    EXPECT_EQ(scanRes->getNumTuples(), 0u);

    // Once the transaction ends, detach succeeds.
    exec(*conn1, "ROLLBACK");
    exec(*conn2, "DETACH ext");
    execExpectError(*conn2, "MATCH (p:ext.Person) RETURN p.name");
}

TEST_F(WritableStorageExtensionTest, FullDMLAndGraphTraversal) {
    exec(*conn1, "ATTACH 'store_dml' AS g (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE g.Person (id INT64 PRIMARY KEY, name STRING, age INT64)");
    exec(*conn1, "CREATE REL TABLE g.Knows (FROM g.Person TO g.Person, weight INT64)");

    // CREATE nodes and rels (with RETURN).
    auto createRes =
        exec(*conn1, "CREATE (p:g.Person {id: 1, name: 'Alice', age: 30}) RETURN p.name, p.age");
    ASSERT_EQ(createRes->getNumTuples(), 1u);
    EXPECT_EQ(createRes->getNext()->getValue(0)->toString(), "Alice");

    exec(*conn1, "CREATE (:g.Person {id: 2, name: 'Bob', age: 25})");
    exec(*conn1, "CREATE (:g.Person {id: 3, name: 'Carol', age: 35})");
    exec(*conn1,
        "MATCH (a:g.Person {id: 1}), (b:g.Person {id: 2}) CREATE (a)-[:g.Knows {weight: 10}]->(b)");
    exec(*conn1,
        "MATCH (b:g.Person {id: 2}), (c:g.Person {id: 3}) CREATE (b)-[:g.Knows {weight: 20}]->(c)");

    // Forward traversal with inferred rel context (unqualified Knows) and filter/order.
    auto fwdRes = exec(*conn1, "MATCH (a:g.Person)-[r:Knows]->(b:g.Person) RETURN a.name, "
                               "r.weight, b.name ORDER BY r.weight");
    ASSERT_EQ(fwdRes->getNumTuples(), 2u);
    auto e0 = fwdRes->getNext();
    EXPECT_EQ(e0->getValue(0)->toString(), "Alice");
    EXPECT_EQ(e0->getValue(1)->getValue<int64_t>(), 10);
    EXPECT_EQ(e0->getValue(2)->toString(), "Bob");
    auto e1 = fwdRes->getNext();
    EXPECT_EQ(e1->getValue(0)->toString(), "Bob");
    EXPECT_EQ(e1->getValue(1)->getValue<int64_t>(), 20);
    EXPECT_EQ(e1->getValue(2)->toString(), "Carol");

    // Backward traversal & COUNT(*) (must not hit native CountRelTableOptimizer!).
    auto countRes = exec(*conn1, "MATCH (a:g.Person)<-[:Knows]-(b:g.Person) RETURN COUNT(*)");
    ASSERT_EQ(countRes->getNumTuples(), 1u);
    EXPECT_EQ(countRes->getNext()->getValue(0)->getValue<int64_t>(), 2);

    // SET node property and rel property.
    exec(*conn1, "MATCH (p:g.Person {id: 2}) SET p.age = 26");
    exec(*conn1, "MATCH (a:g.Person {id: 1})-[r:g.Knows]->(b:g.Person {id: 2}) SET r.weight = 15");
    auto afterSet = exec(*conn1,
        "MATCH (a:g.Person {id: 1})-[r:g.Knows]->(b:g.Person {id: 2}) RETURN b.age, r.weight");
    ASSERT_EQ(afterSet->getNumTuples(), 1u);
    auto sr = afterSet->getNext();
    EXPECT_EQ(sr->getValue(0)->getValue<int64_t>(), 26);
    EXPECT_EQ(sr->getValue(1)->getValue<int64_t>(), 15);

    // MERGE: ON MATCH updates existing node; ON CREATE inserts new node.
    exec(*conn1, "MERGE (p:g.Person {id: 2}) ON MATCH SET p.name = 'Robert' ON CREATE SET p.name = "
                 "'New', p.age = 1");
    exec(*conn1, "MERGE (p:g.Person {id: 4}) ON MATCH SET p.name = 'Existing' ON CREATE SET p.name "
                 "= 'Dave', p.age = 40");
    auto afterMerge = exec(*conn1,
        "MATCH (p:g.Person) WHERE p.id IN [2, 4] RETURN p.id, p.name, p.age ORDER BY p.id");
    ASSERT_EQ(afterMerge->getNumTuples(), 2u);
    auto m0 = afterMerge->getNext();
    EXPECT_EQ(m0->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_EQ(m0->getValue(1)->toString(), "Robert");
    auto m1 = afterMerge->getNext();
    EXPECT_EQ(m1->getValue(0)->getValue<int64_t>(), 4);
    EXPECT_EQ(m1->getValue(1)->toString(), "Dave");
    EXPECT_EQ(m1->getValue(2)->getValue<int64_t>(), 40);

    // DELETE node with connected edges fails; DETACH DELETE removes node and incident edges.
    execExpectError(*conn1, "MATCH (p:g.Person {id: 2}) DELETE p");
    exec(*conn1, "MATCH (p:g.Person {id: 2}) DETACH DELETE p");
    auto remainingNodes = exec(*conn1, "MATCH (p:g.Person) RETURN p.id ORDER BY p.id");
    ASSERT_EQ(remainingNodes->getNumTuples(), 3u);
    EXPECT_EQ(remainingNodes->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(remainingNodes->getNext()->getValue(0)->getValue<int64_t>(), 3);
    EXPECT_EQ(remainingNodes->getNext()->getValue(0)->getValue<int64_t>(), 4);
    auto remainingRels = exec(*conn1, "MATCH (:g.Person)-[r:g.Knows]->(:g.Person) RETURN COUNT(*)");
    EXPECT_EQ(remainingRels->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

TEST_F(WritableStorageExtensionTest, CopyFromCSVAndNativeQuery) {
    exec(*conn1, "ATTACH 'store_copy' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE REL TABLE ext.Knows (FROM ext.Person TO ext.Person, weight INT64)");

    auto nodesCSV = writeTempCSV("wse_nodes.csv", "1,Alice\n2,Bob\n3,Carol\n");
    auto relsCSV = writeTempCSV("wse_rels.csv", "1,2,100\n2,3,200\n");

    exec(*conn1, std::format("COPY ext.Person FROM '{}'", nodesCSV));
    exec(*conn1, std::format("COPY ext.Knows FROM '{}'", relsCSV));

    // Also COPY FROM a native database query into the attached database.
    exec(*conn1, "CREATE NODE TABLE NativeUser (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE (:NativeUser {id: 4, name: 'Dave'})");
    exec(*conn1, "COPY ext.Person FROM (MATCH (u:NativeUser) RETURN u.id, u.name)");

    auto nodeRes = exec(*conn1, "MATCH (p:ext.Person) RETURN p.id, p.name ORDER BY p.id");
    ASSERT_EQ(nodeRes->getNumTuples(), 4u);
    EXPECT_EQ(nodeRes->getNext()->getValue(1)->toString(), "Alice");
    EXPECT_EQ(nodeRes->getNext()->getValue(1)->toString(), "Bob");
    EXPECT_EQ(nodeRes->getNext()->getValue(1)->toString(), "Carol");
    EXPECT_EQ(nodeRes->getNext()->getValue(1)->toString(), "Dave");

    auto relRes = exec(*conn1, "MATCH (a:ext.Person)-[r:Knows]->(b:ext.Person) RETURN a.name, "
                               "b.name, r.weight ORDER BY r.weight");
    ASSERT_EQ(relRes->getNumTuples(), 2u);
    auto r0 = relRes->getNext();
    EXPECT_EQ(r0->getValue(0)->toString(), "Alice");
    EXPECT_EQ(r0->getValue(1)->toString(), "Bob");
    EXPECT_EQ(r0->getValue(2)->getValue<int64_t>(), 100);
}

TEST_F(WritableStorageExtensionTest, TransactionalDDLAndRollback) {
    exec(*conn1, "ATTACH 'store_ddl' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE (:ext.Person {id: 1, name: 'Alice'})");

    // Transactional CREATE TABLE + INSERT rolled back leaves catalog untouched.
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE NODE TABLE ext.Temp (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE (:ext.Temp {id: 42})");
    auto inTx = exec(*conn1, "MATCH (t:ext.Temp) RETURN t.id");
    ASSERT_EQ(inTx->getNumTuples(), 1u);
    exec(*conn1, "ROLLBACK");
    execExpectError(*conn1, "MATCH (t:ext.Temp) RETURN t.id");

    // ALTER TABLE ADD / RENAME / DROP COLUMN and RENAME TABLE.
    exec(*conn1, "ALTER TABLE ext.Person ADD score INT64 DEFAULT 10");
    auto afterAdd = exec(*conn1, "MATCH (p:ext.Person) RETURN p.name, p.score");
    ASSERT_EQ(afterAdd->getNumTuples(), 1u);
    EXPECT_EQ(afterAdd->getNext()->getValue(1)->getValue<int64_t>(), 10);

    exec(*conn1, "ALTER TABLE ext.Person RENAME score TO points");
    auto afterRenameProp = exec(*conn1, "MATCH (p:ext.Person) RETURN p.points");
    EXPECT_EQ(afterRenameProp->getNext()->getValue(0)->getValue<int64_t>(), 10);

    exec(*conn1, "ALTER TABLE ext.Person DROP points");
    execExpectError(*conn1, "MATCH (p:ext.Person) RETURN p.points");

    exec(*conn1, "ALTER TABLE ext.Person RENAME TO Member");
    auto afterRenameTable = exec(*conn1, "MATCH (m:ext.Member) RETURN m.name");
    ASSERT_EQ(afterRenameTable->getNumTuples(), 1u);
    EXPECT_EQ(afterRenameTable->getNext()->getValue(0)->toString(), "Alice");

    // DROP TABLE IF EXISTS (existing + non-existing).
    exec(*conn1, "DROP TABLE ext.Member");
    exec(*conn1, "DROP TABLE IF EXISTS ext.Member");
    execExpectError(*conn1, "DROP TABLE ext.Member");
}

TEST_F(WritableStorageExtensionTest, AlterAddFromToRejectsCrossDatabaseEndpoints) {
    exec(*conn1, "ATTACH 'store_alter_cross' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "ATTACH 'store_alter_cross_other' AS ext2 (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE NODE TABLE ext2.Person (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE REL TABLE ext.Knows (FROM ext.Person TO ext.Person)");

    auto err = execExpectError(*conn1, "ALTER TABLE ext.Knows ADD FROM ext2.Person TO ext.Person");
    EXPECT_NE(err.find("different databases"), std::string::npos);
}

TEST_F(WritableStorageExtensionTest, LocalTargetRelEndpointsRejectCatalogOwningDatabases) {
    exec(*conn1, "ATTACH 'store_local_cross' AS ext (DBTYPE mockgraph)");
    exec(*conn1, "ATTACH 'store_local_cross_other' AS ext2 (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE NODE TABLE ext2.Person (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE NODE TABLE LocalPerson (id INT64 PRIMARY KEY)");

    // A local target cannot use endpoints from catalog-owning attached databases.
    auto createErr =
        execExpectError(*conn1, "CREATE REL TABLE LocalKnows (FROM ext.Person TO ext2.Person)");
    EXPECT_NE(createErr.find("different databases"), std::string::npos);
    auto sameDbCreateErr =
        execExpectError(*conn1, "CREATE REL TABLE LocalKnows2 (FROM ext.Person TO ext.Person)");
    EXPECT_NE(sameDbCreateErr.find("different databases"), std::string::npos);

    // Local+local endpoints remain valid.
    exec(*conn1, "CREATE REL TABLE LocalKnows (FROM LocalPerson TO LocalPerson)");

    // ALTER on a local target rejects catalog-owning attached endpoints as well.
    auto alterErr =
        execExpectError(*conn1, "ALTER TABLE LocalKnows ADD FROM ext.Person TO LocalPerson");
    EXPECT_NE(alterErr.find("different databases"), std::string::npos);
}

TEST_F(WritableStorageExtensionTest, LazyBeginRYWSnapshotIsolationRollbackAndConflict) {
    exec(*conn1, "ATTACH 'store_txn' AS ext (DBTYPE mockgraph)");
    auto store = extInfo->getOrCreateStore("store_txn");
    exec(*conn1, "CREATE NODE TABLE NativeT (id INT64 PRIMARY KEY)");
    exec(*conn1, "CREATE NODE TABLE ext.Person (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE (:ext.Person {id: 1, name: 'Alice'})");

    const uint64_t beginsBefore = store->metrics.beginCount.load();
    // 1. Lazy begin: touching only the native DB does NOT start a transaction on `ext`.
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:NativeT {id: 1})");
    exec(*conn1, "MATCH (n:NativeT) RETURN n.id");
    exec(*conn1, "COMMIT");
    EXPECT_EQ(store->metrics.beginCount.load(), beginsBefore);

    // 2. Snapshot isolation + Read-Your-Own-Writes.
    exec(*conn2, "BEGIN TRANSACTION READ ONLY");
    auto c2Initial = exec(*conn2, "MATCH (p:ext.Person) RETURN p.name");
    ASSERT_EQ(c2Initial->getNumTuples(), 1u);

    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:ext.Person {id: 2, name: 'Bob'})");
    // Conn1 sees its own uncommitted insert.
    auto c1RYW = exec(*conn1, "MATCH (p:ext.Person) RETURN p.name ORDER BY p.name");
    ASSERT_EQ(c1RYW->getNumTuples(), 2u);
    // Conn2 still sees its pinned snapshot (only Alice).
    auto c2During = exec(*conn2, "MATCH (p:ext.Person) RETURN p.name");
    ASSERT_EQ(c2During->getNumTuples(), 1u);

    exec(*conn1, "COMMIT");
    // Conn2's pinned snapshot STILL sees only Alice until Conn2 ends its transaction.
    auto c2StillPinned = exec(*conn2, "MATCH (p:ext.Person) RETURN p.name");
    ASSERT_EQ(c2StillPinned->getNumTuples(), 1u);
    exec(*conn2, "COMMIT");

    // A fresh transaction on Conn2 now sees the newly published snapshot (Alice & Bob).
    auto c2After = exec(*conn2, "MATCH (p:ext.Person) RETURN p.name ORDER BY p.name");
    ASSERT_EQ(c2After->getNumTuples(), 2u);

    // 3. Rollback discards uncommitted writes and does not advance snapshot version.
    const uint64_t versionBeforeRollback = store->currentVersion();
    const uint64_t rollbacksBefore = store->metrics.rollbackCount.load();
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:ext.Person {id: 3, name: 'Ghost'})");
    exec(*conn1, "MATCH (p:ext.Person {id: 1}) SET p.name = 'Changed'");
    exec(*conn1, "ROLLBACK");
    EXPECT_EQ(store->currentVersion(), versionBeforeRollback);
    EXPECT_EQ(store->metrics.rollbackCount.load(), rollbacksBefore + 1);
    auto afterRollback = exec(*conn1, "MATCH (p:ext.Person) RETURN p.name ORDER BY p.name");
    ASSERT_EQ(afterRollback->getNumTuples(), 2u);
    EXPECT_EQ(afterRollback->getNext()->getValue(0)->toString(), "Alice");
    EXPECT_EQ(afterRollback->getNext()->getValue(0)->toString(), "Bob");

    // 4. Optimistic commit conflict (e.g. concurrent HEAD swap).
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:ext.Person {id: 10, name: 'Writer1'})");
    exec(*conn2, "BEGIN TRANSACTION");
    exec(*conn2, "CREATE (:ext.Person {id: 11, name: 'Writer2'})");
    exec(*conn1, "COMMIT"); // publishes next snapshot
    auto conflictErr = execExpectError(*conn2, "COMMIT");
    EXPECT_NE(conflictErr.find("Snapshot commit conflict"), std::string::npos);

    // After failed commit, conn2 is cleanly back in auto-commit and only Writer1 survived.
    auto afterConflict = exec(*conn2, "MATCH (p:ext.Person) RETURN p.id ORDER BY p.id");
    ASSERT_EQ(afterConflict->getNumTuples(), 3u);
    EXPECT_EQ(afterConflict->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(afterConflict->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_EQ(afterConflict->getNext()->getValue(0)->getValue<int64_t>(), 10);
}

TEST_F(WritableStorageExtensionTest, CrossDBReadOnlyJoinsAndSingleWriterRule) {
    exec(*conn1, "ATTACH 'store_1' AS ext1 (DBTYPE mockgraph)");
    exec(*conn1, "ATTACH 'store_2' AS ext2 (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE NativePerson (id INT64 PRIMARY KEY, tag STRING)");
    exec(*conn1, "CREATE NODE TABLE ext1.Person (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE NODE TABLE ext2.Score (id INT64 PRIMARY KEY, score INT64)");

    exec(*conn1, "CREATE (:NativePerson {id: 1, tag: 'vip'})");
    exec(*conn1, "CREATE (:ext1.Person {id: 1, name: 'Alice'})");
    exec(*conn1, "CREATE (:ext2.Score {id: 1, score: 99})");

    // Read-only join across native + ext1 + ext2 works!
    auto joinRes = exec(*conn1, "MATCH (n:NativePerson), (p:ext1.Person), (s:ext2.Score) "
                                "WHERE n.id = p.id AND p.id = s.id "
                                "RETURN n.tag, p.name, s.score");
    ASSERT_EQ(joinRes->getNumTuples(), 1u);
    auto jr = joinRes->getNext();
    EXPECT_EQ(jr->getValue(0)->toString(), "vip");
    EXPECT_EQ(jr->getValue(1)->toString(), "Alice");
    EXPECT_EQ(jr->getValue(2)->getValue<int64_t>(), 99);

    // Reading native and writing to ext1 in the same transaction is allowed.
    exec(*conn1, "MATCH (n:NativePerson) CREATE (:ext1.Person {id: n.id + 10, name: n.tag})");
    auto copied = exec(*conn1, "MATCH (p:ext1.Person {id: 11}) RETURN p.name");
    ASSERT_EQ(copied->getNumTuples(), 1u);
    EXPECT_EQ(copied->getNext()->getValue(0)->toString(), "vip");

    // Reading ext1 and writing to native in the same transaction is allowed.
    exec(*conn1, "MATCH (p:ext1.Person {id: 1}) CREATE (:NativePerson {id: 2, tag: p.name})");
    auto nativeRes = exec(*conn1, "MATCH (n:NativePerson {id: 2}) RETURN n.tag");
    ASSERT_EQ(nativeRes->getNumTuples(), 1u);
    EXPECT_EQ(nativeRes->getNext()->getValue(0)->toString(), "Alice");

    // Writing to ext1 then ext2 in one manual transaction is REJECTED (and rolls back ext1).
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:ext1.Person {id: 100, name: 'RolledBack'})");
    auto err1 = execExpectError(*conn1, "CREATE (:ext2.Score {id: 100, score: 1})");
    EXPECT_NE(err1.find("single database"), std::string::npos);
    auto check1 = exec(*conn1, "MATCH (p:ext1.Person {id: 100}) RETURN p.name");
    EXPECT_EQ(check1->getNumTuples(), 0u);

    // Writing to native then ext1 in one manual transaction is REJECTED (and rolls back native).
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:NativePerson {id: 200, tag: 'RolledBack'})");
    auto err2 = execExpectError(*conn1, "CREATE (:ext1.Person {id: 200, name: 'Nope'})");
    EXPECT_NE(err2.find("single database"), std::string::npos);
    auto check2 = exec(*conn1, "MATCH (n:NativePerson {id: 200}) RETURN n.tag");
    EXPECT_EQ(check2->getNumTuples(), 0u);

    // Writing to ext1 then native in one manual transaction is REJECTED (and rolls back ext1).
    exec(*conn1, "BEGIN TRANSACTION");
    exec(*conn1, "CREATE (:ext1.Person {id: 300, name: 'RolledBack'})");
    auto err3 = execExpectError(*conn1, "CREATE (:NativePerson {id: 300, tag: 'Nope'})");
    EXPECT_NE(err3.find("single database"), std::string::npos);
    auto check3 = exec(*conn1, "MATCH (p:ext1.Person {id: 300}) RETURN p.name");
    EXPECT_EQ(check3->getNumTuples(), 0u);

    // Single statement attempting to write to both native and ext1 is REJECTED.
    auto err4 = execExpectError(*conn1,
        "CREATE (:NativePerson {id: 400, tag: 'x'}), (:ext1.Person {id: 400, name: 'y'})");
    EXPECT_NE(err4.find("single database"), std::string::npos);
}

TEST_F(WritableStorageExtensionTest, ReadOnlyEnforcementPreparedStatementsAndCheckpoint) {
    exec(*conn1, "ATTACH 'store_ro' AS rw_ext (DBTYPE mockgraph)");
    exec(*conn1, "CREATE NODE TABLE rw_ext.Person (id INT64 PRIMARY KEY, name STRING)");
    exec(*conn1, "CREATE (:rw_ext.Person {id: 1, name: 'Alice'})");

    // Attach the same backing store read-only under another alias.
    exec(*conn1, "ATTACH 'store_ro' AS ro_ext (DBTYPE mockgraph, read_only = true)");
    auto roRead = exec(*conn1, "MATCH (p:ro_ext.Person) RETURN p.name");
    ASSERT_EQ(roRead->getNumTuples(), 1u);
    EXPECT_EQ(roRead->getNext()->getValue(0)->toString(), "Alice");

    // All writes against ro_ext are rejected.
    auto roErr1 = execExpectError(*conn1, "CREATE (:ro_ext.Person {id: 2, name: 'Blocked'})");
    EXPECT_NE(roErr1.find("read-only"), std::string::npos);
    auto roErr2 = execExpectError(*conn1, "DROP TABLE ro_ext.Person");
    EXPECT_NE(roErr2.find("read-only"), std::string::npos);

    // Writes inside BEGIN TRANSACTION READ ONLY are rejected.
    exec(*conn1, "BEGIN TRANSACTION READ ONLY");
    auto roTxnErr = execExpectError(*conn1, "CREATE (:rw_ext.Person {id: 2, name: 'Blocked'})");
    EXPECT_NE(roTxnErr.find("read-only"), std::string::npos);
    exec(*conn1, "COMMIT");

    // Prepared statements over attached tables rebind cleanly across commits and ALTER TABLE.
    auto ps = conn1->prepare("MATCH (p:rw_ext.Person) WHERE p.id = $id RETURN p.name");
    ASSERT_TRUE(ps->isSuccess()) << ps->getErrorMessage();
    auto r1 = conn1->execute(ps.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(r1->isSuccess()) << r1->getErrorMessage();
    EXPECT_EQ(r1->getNext()->getValue(0)->toString(), "Alice");

    exec(*conn1, "CREATE (:rw_ext.Person {id: 2, name: 'Bob'})");
    exec(*conn1, "ALTER TABLE rw_ext.Person ADD extra STRING DEFAULT 'ok'");
    auto r2 = conn1->execute(ps.get(), std::make_pair(std::string("id"), int64_t{2}));
    ASSERT_TRUE(r2->isSuccess()) << r2->getErrorMessage();
    ASSERT_EQ(r2->getNumTuples(), 1u);
    EXPECT_EQ(r2->getNext()->getValue(0)->toString(), "Bob");

    // CHECKPOINT invokes checkpoint hook on writable attached DBs (not read-only ones).
    auto store = extInfo->getOrCreateStore("store_ro");
    const uint64_t ckptsBefore = store->metrics.checkpointCount.load();
    exec(*conn1, "CHECKPOINT");
    EXPECT_EQ(store->metrics.checkpointCount.load(), ckptsBefore + 1);
}

TEST_F(WritableStorageExtensionTest, DottedTableNamesInTableInfoAndCopyFrom) {
    exec(*conn1, "ATTACH 'store_dots' AS ext (DBTYPE mockgraph)");

    // Local backtick-quoted dot-containing table when no attached DB matches the prefix.
    exec(*conn1, "CREATE NODE TABLE `a.b` (id INT64 PRIMARY KEY, val STRING)");
    auto csvPath = writeTempCSV("wse_dotted_local.csv", "1,hello\n2,world\n");
    auto copyRes = exec(*conn1, std::format("COPY `a.b` FROM '{}'", csvPath));
    ASSERT_EQ(copyRes->getNumTuples(), 1u);
    EXPECT_NE(copyRes->getNext()->getValue(0)->toString().find("2 tuples have been copied"),
        std::string::npos);

    // COPY into a missing dotted table with no matching attached DB throws BinderException
    // rather than RuntimeException("No database named ...").
    auto missingCopyErr =
        execExpectError(*conn1, std::format("COPY `no_db.no_tbl` FROM '{}'", csvPath));
    EXPECT_NE(missingCopyErr.find("Binder exception"), std::string::npos);
    EXPECT_EQ(missingCopyErr.find("No database named"), std::string::npos);

    // table_info on local dotted table resolves cleanly.
    auto localInfo = exec(*conn1, "CALL table_info('a.b') RETURN name ORDER BY name");
    ASSERT_EQ(localInfo->getNumTuples(), 2u);
    EXPECT_EQ(localInfo->getNext()->getValue(0)->toString(), "id");
    EXPECT_EQ(localInfo->getNext()->getValue(0)->toString(), "val");

    // table_info on multi-dot attached table 'ext.b.c' resolves 'b.c', not 'b'.
    exec(*conn1, "USE ext");
    exec(*conn1, "CREATE NODE TABLE b (id INT64 PRIMARY KEY, wrong_col STRING)");
    exec(*conn1, "CREATE NODE TABLE `b.c` (id INT64 PRIMARY KEY, right_col STRING)");
    exec(*conn1, "USE main");
    auto multiDotInfo = exec(*conn1, "CALL table_info('ext.b.c') RETURN name ORDER BY name");
    ASSERT_EQ(multiDotInfo->getNumTuples(), 2u);
    EXPECT_EQ(multiDotInfo->getNext()->getValue(0)->toString(), "id");
    EXPECT_EQ(multiDotInfo->getNext()->getValue(0)->toString(), "right_col");

    // table_info on nonexistent dotted name with unattached prefix throws CatalogException.
    auto missingErr = execExpectError(*conn1, "CALL table_info('unknown_prefix.tbl') RETURN *");
    EXPECT_NE(missingErr.find("Catalog exception"), std::string::npos);
    EXPECT_NE(missingErr.find("unknown_prefix.tbl does not exist in catalog."), std::string::npos);
}

} // namespace testing
} // namespace lbug
