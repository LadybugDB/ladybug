#include "printer/json_printer.h"

#include "common/data_chunk/data_chunk_state.h"
#include "common/json_utils.h"
#include "main/query_result/materialized_query_result.h"
#include "processor/result/factorized_table.h"
#include "storage/buffer_manager/memory_manager.h"
#include "yyjson.h"

namespace lbug {
namespace main {

using namespace common;
using namespace json_extension;
using namespace storage;

JsonPrinter::JsonPrinter(PrinterType type) : Printer{type} {}

std::string JsonPrinter::print(QueryResult& queryResult, storage::MemoryManager& mm) const {
    std::string result;
    result += printHeader();
    result += printBody(queryResult, mm);
    result += printFooter();
    return result;
}

static std::string jsonifyRow(const std::vector<std::shared_ptr<ValueVector>>& vectors,
    const std::vector<std::string>& names, const std::vector<uint32_t>& columnGroups,
    const std::vector<uint64_t>& groupPositions) {
    JsonMutWrapper row;
    auto root = yyjson_mut_obj(row.ptr);
    yyjson_mut_doc_set_root(row.ptr, root);
    for (auto i = 0u; i < vectors.size(); i++) {
        auto key = yyjson_mut_strncpy(row.ptr, names[i].c_str(), names[i].size());
        auto value = jsonify(row, *vectors[i], groupPositions[columnGroups[i]]);
        yyjson_mut_obj_add(root, key, value);
    }
    return jsonToString(JsonWrapper(yyjson_mut_doc_imut_copy(row.ptr, nullptr)));
}

// Columns of one group advance together and groups combine as a cross product, the lowest group
// varying fastest, which is the row order of the QueryResult iterator.
static void nextRow(std::vector<uint64_t>& groupPositions,
    const std::vector<uint64_t>& groupSizes) {
    for (auto i = 0u; i < groupPositions.size(); i++) {
        if (++groupPositions[i] < groupSizes[i]) {
            return;
        }
        groupPositions[i] = 0;
    }
}

// TODO(Ziyi): I'm inclined to move this as a QueryResult interface.
std::string JsonPrinter::printBody(QueryResult& queryResult, MemoryManager& mm) const {
    DASSERT(queryResult.getType() == QueryResultType::FTABLE);
    auto& table = queryResult.constCast<MaterializedQueryResult>().getFactorizedTable();
    auto names = queryResult.getColumnNames();
    auto types = queryResult.getColumnDataTypes();
    std::vector<std::shared_ptr<ValueVector>> vectors;
    std::vector<ValueVector*> scanVectors;
    std::vector<uint32_t> columnIdxes;
    std::vector<uint32_t> columnGroups;
    uint32_t numGroups = 0;
    DASSERT(names.size() <= table.getTableSchema()->getNumColumns());
    for (auto i = 0u; i < names.size(); i++) {
        // A tuple holds one value of a flat column and a group of values of an unflat one, so
        // each column needs its own state.
        auto state = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
        state->getSelVectorUnsafe().setToUnfiltered(DEFAULT_VECTOR_CAPACITY);
        vectors.push_back(std::make_shared<ValueVector>(types[i].copy(), &mm, std::move(state)));
        scanVectors.push_back(vectors.back().get());
        columnIdxes.push_back(i);
        columnGroups.push_back(table.getTableSchema()->getColumn(i)->getGroupID());
        DASSERT(columnGroups.back() != processor::INVALID_DATA_CHUNK_POS);
        numGroups = std::max(numGroups, columnGroups.back() + 1);
    }
    std::vector<uint64_t> groupSizes;
    std::vector<uint64_t> groupPositions;
    std::string result;
    uint64_t numRowsPrinted = 0;
    for (uint64_t tupleIdx = 0; tupleIdx < table.getNumTuples(); tupleIdx++) {
        auto tuple = table.getTuple(tupleIdx);
        table.lookup(scanVectors, columnIdxes, &tuple, 0 /* startPos */, 1 /* numTuplesToRead */);
        groupSizes.assign(numGroups, 1);
        for (auto i = 0u; i < vectors.size(); i++) {
            groupSizes[columnGroups[i]] = vectors[i]->state->getSelVector().getSelSize();
        }
        uint64_t numRows = 1;
        for (auto size : groupSizes) {
            numRows *= size;
        }
        groupPositions.assign(numGroups, 0);
        for (uint64_t row = 0; row < numRows; row++) {
            if (numRowsPrinted > 0) {
                result += printDelim();
                result += NEW_LINE;
            }
            result += jsonifyRow(vectors, names, columnGroups, groupPositions);
            numRowsPrinted++;
            nextRow(groupPositions, groupSizes);
        }
    }
    if (numRowsPrinted > 0) {
        result += NEW_LINE;
    }
    return result;
}

} // namespace main
} // namespace lbug
