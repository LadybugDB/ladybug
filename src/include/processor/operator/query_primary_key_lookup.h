#pragma once

#include "expression_evaluator/expression_evaluator.h"
#include "processor/operator/filtering_operator.h"
#include "processor/operator/physical_operator.h"
#include "processor/operator/scan/scan_node_table.h"

namespace lbug {
namespace processor {

struct QueryPrimaryKeyLookupPrintInfo final : OPPrintInfo {
    std::string tableName;
    std::string key;
    std::string alias;
    binder::expression_vector properties;

    QueryPrimaryKeyLookupPrintInfo(std::string tableName, std::string key, std::string alias,
        binder::expression_vector properties)
        : tableName{std::move(tableName)}, key{std::move(key)}, alias{std::move(alias)},
          properties{std::move(properties)} {}

    std::string toString() const override;

    std::unique_ptr<OPPrintInfo> copy() const override {
        return std::unique_ptr<QueryPrimaryKeyLookupPrintInfo>(
            new QueryPrimaryKeyLookupPrintInfo(*this));
    }

private:
    QueryPrimaryKeyLookupPrintInfo(const QueryPrimaryKeyLookupPrintInfo& other)
        : OPPrintInfo{other}, tableName{other.tableName}, key{other.key}, alias{other.alias},
          properties{other.properties} {}
};

class QueryPrimaryKeyLookup final : public PhysicalOperator, SelVectorOverWriter {
    static constexpr PhysicalOperatorType type_ = PhysicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP;

public:
    // Keys probed under one resolved index target and one ShadowFile::PairedReadScope.
    static constexpr common::sel_t PK_LOOKUP_CHUNK_SIZE = 256;

    QueryPrimaryKeyLookup(std::vector<storage::NodeTable*> tables, ScanOpInfo opInfo,
        std::vector<ScanNodeTableInfo> tableInfos,
        std::unique_ptr<evaluator::ExpressionEvaluator> keyEvaluator,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo, bool keepUnmatched = false)
        : PhysicalOperator{type_, std::move(child), id, std::move(printInfo)},
          tables{std::move(tables)}, opInfo{std::move(opInfo)}, tableInfos{std::move(tableInfos)},
          keyEvaluator{std::move(keyEvaluator)}, keepUnmatched{keepUnmatched} {
        DASSERT(!this->tables.empty());
        DASSERT(this->tables.size() == this->tableInfos.size());
    }

    void initGlobalStateInternal(ExecutionContext* context) override;
    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) override;
    bool getNextTuplesInternal(ExecutionContext* context) final;

    std::unique_ptr<PhysicalOperator> copy() final {
        return std::make_unique<QueryPrimaryKeyLookup>(tables, opInfo.copy(),
            copyVector(tableInfos), keyEvaluator->copy(), children[0]->copy(), getOperatorID(),
            printInfo->copy(), keepUnmatched);
    }

private:
    // Puts the rows without a match back into the selection, with NULL properties.
    void restoreUnmatched();

private:
    std::vector<storage::NodeTable*> tables;
    ScanOpInfo opInfo;
    std::vector<ScanNodeTableInfo> tableInfos;
    std::unique_ptr<evaluator::ExpressionEvaluator> keyEvaluator;
    common::ValueVector* nodeIDVector = nullptr;
    bool keyIsInternalID = false;
    // A row whose key has no match is kept, as in a left join.
    bool keepUnmatched;
    // The current batch's rows and those among them without a match, filled when keepUnmatched.
    std::vector<common::sel_t> inputPositions;
    std::vector<common::sel_t> unmatchedPositions;
    std::vector<common::ValueVector*> outVectors;
    // A cast resets its whole result vector. With several tables, one that casts therefore fills
    // vectors of its own, and its rows are copied to the out vectors. Empty for the others.
    std::vector<std::vector<std::shared_ptr<common::ValueVector>>> tableVectors;
    std::vector<std::unique_ptr<storage::TableScanState>> scanStates;
};

} // namespace processor
} // namespace lbug
