#pragma once

#include <memory>
#include <optional>
#include <unordered_set>
#include <vector>

#include "expression_evaluator/expression_evaluator.h"
#include "processor/execution_context.h"
#include "processor/result/result_set.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"

namespace lbug {
namespace processor {

struct DirtyColumnKey {
    common::table_id_t tableID;
    common::column_id_t columnID;

    bool operator==(const DirtyColumnKey& other) const = default;
};

struct DirtyColumnKeyHash {
    std::size_t operator()(const DirtyColumnKey& key) const noexcept {
        auto seed = std::hash<common::table_id_t>{}(key.tableID);
        seed ^= std::hash<common::column_id_t>{}(key.columnID) + 0x9e3779b97f4a7c15ULL +
                (seed << 6) + (seed >> 2);
        return seed;
    }
};

// Tracks which (tableID, columnID) pairs have been written during the current query execution so
// storage-backed property refreshes only perform lookups on columns that actually changed.
class DirtyColumnTracker {
public:
    void resetForQuery(uint64_t newQueryID) {
        if (queryID != newQueryID) {
            queryID = newQueryID;
            dirtyColumns.clear();
        }
    }

    void markDirty(common::table_id_t tableID, common::column_id_t columnID) {
        dirtyColumns.insert(DirtyColumnKey{tableID, columnID});
    }

    bool isDirty(common::table_id_t tableID, common::column_id_t columnID) const {
        return dirtyColumns.contains(DirtyColumnKey{tableID, columnID});
    }

    bool empty() const { return dirtyColumns.empty(); }

private:
    std::optional<uint64_t> queryID;
    std::unordered_set<DirtyColumnKey, DirtyColumnKeyHash> dirtyColumns;
};

// Refreshes a node or relationship property ValueVector directly from storage (NodeTable::lookup
// or RelTable::lookup) whenever its (tableID, columnID) has been modified in the current query.
struct StoragePropertyRefreshInfo {
    bool isRel = false;
    DataPos idPos;
    DataPos srcNodeIDPos;
    DataPos dstNodeIDPos;
    DataPos propertyPos;
    // When singleColumnID != INVALID_COLUMN_ID, every non-null entity uses this columnID (covers
    // single-label nodes/rels, rel groups, and RANGE_DAY partitioned tables).
    common::column_id_t singleColumnID = common::INVALID_COLUMN_ID;
    common::table_id_map_t<common::column_id_t> tableIDToColumnID;
    common::table_id_map_t<storage::NodeTable*> tableIDToNodeTable;
    common::table_id_map_t<storage::RelTable*> tableIDToRelTable;

    common::ValueVector* idVector = nullptr;
    common::ValueVector* srcNodeIDVector = nullptr;
    common::ValueVector* dstNodeIDVector = nullptr;
    common::ValueVector* propertyVector = nullptr;

    // Node property refresh constructors.
    StoragePropertyRefreshInfo(DataPos idPos, DataPos propertyPos,
        common::column_id_t singleColumnID,
        common::table_id_map_t<storage::NodeTable*> tableIDToNodeTable)
        : isRel{false}, idPos{idPos}, srcNodeIDPos{DataPos::getInvalidPos()},
          dstNodeIDPos{DataPos::getInvalidPos()}, propertyPos{propertyPos},
          singleColumnID{singleColumnID}, tableIDToNodeTable{std::move(tableIDToNodeTable)} {}
    StoragePropertyRefreshInfo(DataPos idPos, DataPos propertyPos,
        common::table_id_map_t<common::column_id_t> tableIDToColumnID,
        common::table_id_map_t<storage::NodeTable*> tableIDToNodeTable)
        : isRel{false}, idPos{idPos}, srcNodeIDPos{DataPos::getInvalidPos()},
          dstNodeIDPos{DataPos::getInvalidPos()}, propertyPos{propertyPos},
          tableIDToColumnID{std::move(tableIDToColumnID)},
          tableIDToNodeTable{std::move(tableIDToNodeTable)} {}

    // Rel property refresh constructors.
    StoragePropertyRefreshInfo(DataPos srcNodeIDPos, DataPos dstNodeIDPos, DataPos relIDPos,
        DataPos propertyPos, common::column_id_t singleColumnID,
        common::table_id_map_t<storage::RelTable*> tableIDToRelTable)
        : isRel{true}, idPos{relIDPos}, srcNodeIDPos{srcNodeIDPos}, dstNodeIDPos{dstNodeIDPos},
          propertyPos{propertyPos}, singleColumnID{singleColumnID},
          tableIDToRelTable{std::move(tableIDToRelTable)} {}
    StoragePropertyRefreshInfo(DataPos srcNodeIDPos, DataPos dstNodeIDPos, DataPos relIDPos,
        DataPos propertyPos, common::table_id_map_t<common::column_id_t> tableIDToColumnID,
        common::table_id_map_t<storage::RelTable*> tableIDToRelTable)
        : isRel{true}, idPos{relIDPos}, srcNodeIDPos{srcNodeIDPos}, dstNodeIDPos{dstNodeIDPos},
          propertyPos{propertyPos}, tableIDToColumnID{std::move(tableIDToColumnID)},
          tableIDToRelTable{std::move(tableIDToRelTable)} {}

    EXPLICIT_COPY_DEFAULT_MOVE(StoragePropertyRefreshInfo);

    void init(const ResultSet& resultSet);
    void refresh(ExecutionContext* context, const DirtyColumnTracker& dirtyColumns) const;

private:
    StoragePropertyRefreshInfo(const StoragePropertyRefreshInfo& other)
        : isRel{other.isRel}, idPos{other.idPos}, srcNodeIDPos{other.srcNodeIDPos},
          dstNodeIDPos{other.dstNodeIDPos}, propertyPos{other.propertyPos},
          singleColumnID{other.singleColumnID}, tableIDToColumnID{other.tableIDToColumnID},
          tableIDToNodeTable{other.tableIDToNodeTable}, tableIDToRelTable{other.tableIDToRelTable} {
    }

    common::column_id_t resolveColumnID(common::table_id_t tableID) const;
    void refreshNode(ExecutionContext* context, const DirtyColumnTracker& dirtyColumns) const;
    void refreshRel(ExecutionContext* context, const DirtyColumnTracker& dirtyColumns) const;
};

struct PathFieldColumnMapping {
    common::struct_field_idx_t fieldIdx;
    common::column_id_t columnID;
};

// Refreshes node and relationship property fields stored inside a RECURSIVE_REL (PATH) ValueVector
// directly from storage whenever a matching (tableID, columnID) has been modified.
struct PathPropertyRefreshInfo {
    DataPos pathPos;
    common::table_id_map_t<std::vector<PathFieldColumnMapping>> nodeTableFields;
    common::table_id_map_t<std::vector<PathFieldColumnMapping>> relTableFields;
    common::table_id_map_t<storage::NodeTable*> tableIDToNodeTable;
    common::table_id_map_t<storage::RelTable*> tableIDToRelTable;

    common::ValueVector* pathVector = nullptr;
    common::ValueVector* pathNodesVector = nullptr;
    common::ValueVector* pathRelsVector = nullptr;
    common::ValueVector* pathNodeIDsDataVector = nullptr;
    common::ValueVector* pathRelIDsDataVector = nullptr;
    common::ValueVector* pathRelSrcIDsDataVector = nullptr;
    common::ValueVector* pathRelDstIDsDataVector = nullptr;
    common::ValueVector* nodesDataVector = nullptr;
    common::ValueVector* relsDataVector = nullptr;

    PathPropertyRefreshInfo(DataPos pathPos,
        common::table_id_map_t<std::vector<PathFieldColumnMapping>> nodeTableFields,
        common::table_id_map_t<std::vector<PathFieldColumnMapping>> relTableFields,
        common::table_id_map_t<storage::NodeTable*> tableIDToNodeTable,
        common::table_id_map_t<storage::RelTable*> tableIDToRelTable)
        : pathPos{pathPos}, nodeTableFields{std::move(nodeTableFields)},
          relTableFields{std::move(relTableFields)},
          tableIDToNodeTable{std::move(tableIDToNodeTable)},
          tableIDToRelTable{std::move(tableIDToRelTable)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(PathPropertyRefreshInfo);

    void init(const ResultSet& resultSet);
    void refresh(ExecutionContext* context, const DirtyColumnTracker& dirtyColumns) const;

private:
    PathPropertyRefreshInfo(const PathPropertyRefreshInfo& other)
        : pathPos{other.pathPos}, nodeTableFields{other.nodeTableFields},
          relTableFields{other.relTableFields}, tableIDToNodeTable{other.tableIDToNodeTable},
          tableIDToRelTable{other.tableIDToRelTable} {}
};

struct NodeSetInfo {
    DataPos nodeIDPos;
    DataPos columnVectorPos;

    std::unique_ptr<evaluator::ExpressionEvaluator> evaluator;

    common::ValueVector* nodeIDVector = nullptr;
    common::ValueVector* columnVector = nullptr;
    common::ValueVector* columnDataVector = nullptr;

    NodeSetInfo(DataPos nodeIDPos, DataPos columnVectorPos,
        std::unique_ptr<evaluator::ExpressionEvaluator> evaluator)
        : nodeIDPos{nodeIDPos}, columnVectorPos{columnVectorPos}, evaluator{std::move(evaluator)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(NodeSetInfo);

    void init(const ResultSet& resultSet, main::ClientContext* context);

private:
    NodeSetInfo(const NodeSetInfo& other)
        : nodeIDPos{other.nodeIDPos}, columnVectorPos{other.columnVectorPos},
          evaluator{other.evaluator->copy()} {}
};

struct NodeTableSetInfo {
    storage::NodeTable* table;
    common::column_id_t columnID;

    NodeTableSetInfo(storage::NodeTable* table, common::column_id_t columnID)
        : table{table}, columnID{columnID} {}
    EXPLICIT_COPY_DEFAULT_MOVE(NodeTableSetInfo);

private:
    NodeTableSetInfo(const NodeTableSetInfo& other)
        : table{other.table}, columnID{other.columnID} {}
};

class NodeSetExecutor {
public:
    explicit NodeSetExecutor(NodeSetInfo info) : info{std::move(info)} {}
    NodeSetExecutor(const NodeSetExecutor& other) : info{other.info.copy()} {}
    virtual ~NodeSetExecutor() = default;

    virtual void init(ResultSet* resultSet, ExecutionContext* context);

    virtual void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) = 0;

    virtual std::unique_ptr<NodeSetExecutor> copy() const = 0;

protected:
    NodeSetInfo info;
};

class SingleLabelNodeSetExecutor final : public NodeSetExecutor {
public:
    SingleLabelNodeSetExecutor(NodeSetInfo info, NodeTableSetInfo tableInfo)
        : NodeSetExecutor{std::move(info)}, tableInfo{std::move(tableInfo)} {}
    SingleLabelNodeSetExecutor(const SingleLabelNodeSetExecutor& other)
        : NodeSetExecutor{other}, tableInfo(other.tableInfo.copy()) {}

    void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) override;

    std::unique_ptr<NodeSetExecutor> copy() const override {
        return std::make_unique<SingleLabelNodeSetExecutor>(*this);
    }

private:
    NodeTableSetInfo tableInfo;
};

class MultiLabelNodeSetExecutor final : public NodeSetExecutor {
public:
    MultiLabelNodeSetExecutor(NodeSetInfo info, common::table_id_map_t<NodeTableSetInfo> tableInfos)
        : NodeSetExecutor{std::move(info)}, tableInfos{std::move(tableInfos)} {}
    MultiLabelNodeSetExecutor(const MultiLabelNodeSetExecutor& other)
        : NodeSetExecutor{other}, tableInfos{copyUnorderedMap(other.tableInfos)} {}

    void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) override;

    std::unique_ptr<NodeSetExecutor> copy() const override {
        return std::make_unique<MultiLabelNodeSetExecutor>(*this);
    }

private:
    common::table_id_map_t<NodeTableSetInfo> tableInfos;
};

struct RelSetInfo {
    DataPos srcNodeIDPos;
    DataPos dstNodeIDPos;
    DataPos relIDPos;
    DataPos columnVectorPos;
    std::unique_ptr<evaluator::ExpressionEvaluator> evaluator;

    common::ValueVector* srcNodeIDVector = nullptr;
    common::ValueVector* dstNodeIDVector = nullptr;
    common::ValueVector* relIDVector = nullptr;
    common::ValueVector* columnVector = nullptr;
    common::ValueVector* columnDataVector = nullptr;

    RelSetInfo(DataPos srcNodeIDPos, DataPos dstNodeIDPos, DataPos relIDPos,
        DataPos columnVectorPos, std::unique_ptr<evaluator::ExpressionEvaluator> evaluator)
        : srcNodeIDPos{srcNodeIDPos}, dstNodeIDPos{dstNodeIDPos}, relIDPos{relIDPos},
          columnVectorPos{columnVectorPos}, evaluator{std::move(evaluator)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(RelSetInfo);

    void init(const ResultSet& resultSet, main::ClientContext* context);

private:
    RelSetInfo(const RelSetInfo& other)
        : srcNodeIDPos{other.srcNodeIDPos}, dstNodeIDPos{other.dstNodeIDPos},
          relIDPos{other.relIDPos}, columnVectorPos{other.columnVectorPos},
          evaluator{other.evaluator->copy()} {}
};

struct RelTableSetInfo {
    storage::RelTable* table;
    common::column_id_t columnID;

    RelTableSetInfo(storage::RelTable* table, common::column_id_t columnID)
        : table{table}, columnID{columnID} {}
    EXPLICIT_COPY_DEFAULT_MOVE(RelTableSetInfo);

private:
    RelTableSetInfo(const RelTableSetInfo& other) : table{other.table}, columnID{other.columnID} {}
};

class RelSetExecutor {
public:
    explicit RelSetExecutor(RelSetInfo info) : info{std::move(info)} {}
    RelSetExecutor(const RelSetExecutor& other) : info{other.info.copy()} {}
    virtual ~RelSetExecutor() = default;

    void init(ResultSet* resultSet, ExecutionContext* context);

    virtual void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) = 0;

    virtual std::unique_ptr<RelSetExecutor> copy() const = 0;

protected:
    RelSetInfo info;
};

class SingleLabelRelSetExecutor final : public RelSetExecutor {
public:
    SingleLabelRelSetExecutor(RelSetInfo info, RelTableSetInfo tableInfo)
        : RelSetExecutor{std::move(info)}, tableInfo{std::move(tableInfo)} {}
    SingleLabelRelSetExecutor(const SingleLabelRelSetExecutor& other)
        : RelSetExecutor{other}, tableInfo{other.tableInfo.copy()} {}

    void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) override;

    std::unique_ptr<RelSetExecutor> copy() const override {
        return std::make_unique<SingleLabelRelSetExecutor>(*this);
    }

private:
    RelTableSetInfo tableInfo;
};

class MultiLabelRelSetExecutor final : public RelSetExecutor {
public:
    MultiLabelRelSetExecutor(RelSetInfo info, common::table_id_map_t<RelTableSetInfo> tableInfos)
        : RelSetExecutor{std::move(info)}, tableInfos{std::move(tableInfos)} {}
    MultiLabelRelSetExecutor(const MultiLabelRelSetExecutor& other)
        : RelSetExecutor{other}, tableInfos{copyUnorderedMap(other.tableInfos)} {}

    void set(ExecutionContext* context, DirtyColumnTracker* dirtyColumns = nullptr) override;

    std::unique_ptr<RelSetExecutor> copy() const override {
        return std::make_unique<MultiLabelRelSetExecutor>(*this);
    }

private:
    common::table_id_map_t<RelTableSetInfo> tableInfos;
};

} // namespace processor
} // namespace lbug
