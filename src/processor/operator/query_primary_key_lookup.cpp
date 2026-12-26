#include "processor/operator/query_primary_key_lookup.h"

#include <algorithm>

#include "binder/expression/expression_util.h"
#include "common/assert.h"
#include "common/exception/internal.h"
#include "processor/execution_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/shadow_file.h"
#include "storage/table/node_table.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

std::string QueryPrimaryKeyLookupPrintInfo::toString() const {
    std::string result = "Table: " + tableName;
    result += ", Key: " + key;
    if (!alias.empty()) {
        result += ", Alias: " + alias;
    }
    if (!properties.empty()) {
        result += ", Properties: " + binder::ExpressionUtil::toString(properties);
    }
    return result;
}

void QueryPrimaryKeyLookup::initGlobalStateInternal(ExecutionContext* context) {
    if (tables.size() == 1) {
        auto* table = tables[0];
        auto* transaction = transaction::Transaction::Get(*context->clientContext);
        if (table->tryGetPrimaryKeyIndex(transaction) == nullptr && table->canUseInMemPKIndex()) {
            table->getOrBuildInMemPKIndex(transaction, context->clientContext);
        }
    }
}

void QueryPrimaryKeyLookup::initLocalStateInternal(ResultSet* resultSet,
    ExecutionContext* context) {
    nodeIDVector = resultSet->getValueVector(opInfo.nodeIDPos).get();
    // Clear for pooled-plan reuse (fresh operators start empty).
    outVectors.clear();
    for (auto& pos : opInfo.outVectorsPos) {
        outVectors.push_back(resultSet->getValueVector(pos).get());
    }
    scanStates.clear();
    scanStates.reserve(tables.size());
    tableVectors.clear();
    tableVectors.resize(tables.size());
    auto* mm = MemoryManager::Get(*context->clientContext);
    for (auto i = 0u; i < tables.size(); ++i) {
        auto vectors = outVectors;
        if (tables.size() > 1 && tableInfos[i].castsColumns()) {
            for (auto& vector : vectors) {
                auto& tableVector = tableVectors[i].emplace_back(
                    std::make_shared<ValueVector>(vector->dataType.copy(), mm));
                tableVector->setState(vector->state);
                vector = tableVector.get();
            }
        }
        auto state = createNodeTableScanState(tables[i], nodeIDVector, vectors, mm);
        tableInfos[i].initScanState(*state, vectors, context->clientContext);
        scanStates.push_back(std::move(state));
    }
    keyEvaluator->init(*resultSet, context->clientContext);
    keyIsInternalID =
        keyEvaluator->resultVector->dataType.getLogicalTypeID() == LogicalTypeID::INTERNAL_ID;
}

void QueryPrimaryKeyLookup::restoreUnmatched() {
    for (auto* outVector : outVectors) {
        for (auto pos : unmatchedPositions) {
            outVector->setNull(pos, true);
        }
    }
    auto& selVector = nodeIDVector->state->getSelVectorUnsafe();
    std::copy(inputPositions.begin(), inputPositions.end(), selVector.getMutableBuffer().begin());
    selVector.setToFiltered(inputPositions.size());
}

bool QueryPrimaryKeyLookup::getNextTuplesInternal(ExecutionContext* context) {
    auto transaction = transaction::Transaction::Get(*context->clientContext);
    if (tables.size() > 1) {
        DASSERT(keyIsInternalID);
        sel_t outputSize = 0;
        std::vector<std::vector<sel_t>> perTablePositions(tables.size());
        do {
            restoreSelVector(*nodeIDVector->state);
            if (!children[0]->getNextTuple(context)) {
                return false;
            }
            saveSelVector(*nodeIDVector->state);
            keyEvaluator->evaluate();
            auto* keyVector = keyEvaluator->resultVector.get();
            const auto& inputSelVector = nodeIDVector->state->getSelVector();
            const auto& keySelVector = keyVector->state->getSelVector();
            const auto numRows = inputSelVector.getSelSize();
            if (keySelVector.getSelSize() != numRows) [[unlikely]] {
                throw InternalException(
                    "Primary key lookup key selection size does not match its input rows.");
            }
            auto& outputSelVector = nodeIDVector->state->getSelVectorUnsafe();
            const auto outputBuffer = outputSelVector.getMutableBuffer();
            outputSize = 0;
            for (auto& positions : perTablePositions) {
                positions.clear();
            }
            inputPositions.clear();
            unmatchedPositions.clear();
            for (sel_t i = 0; i < numRows; ++i) {
                const auto inputPos = inputSelVector[i];
                const auto keyPos = keySelVector[i];
                if (keepUnmatched) {
                    inputPositions.push_back(inputPos);
                }
                auto matched = false;
                if (!keyVector->isNull(keyPos)) {
                    const auto nodeID = keyVector->getValue<nodeID_t>(keyPos);
                    for (auto t = 0u; t < tables.size(); ++t) {
                        if (tables[t]->getTableID() == nodeID.tableID) {
                            // A node this query deleted has no row to read.
                            offset_t offset = INVALID_OFFSET;
                            if (keepUnmatched && !tables[t]->lookupPKWithTarget(transaction, {},
                                                     keyVector, keyPos, offset)) {
                                break;
                            }
                            nodeIDVector->setValue<nodeID_t>(inputPos, nodeID);
                            outputBuffer[outputSize++] = inputPos;
                            perTablePositions[t].push_back(inputPos);
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched && keepUnmatched) {
                    unmatchedPositions.push_back(inputPos);
                }
            }
            outputSelVector.setToFiltered(outputSize);
        } while (outputSize == 0 && (!keepUnmatched || inputPositions.empty()));
        for (auto* outVector : outVectors) {
            outVector->resetAuxiliaryBuffer();
        }
        // Save the full compacted selection and look up each table's subset of rows.
        auto& outputSelVector = nodeIDVector->state->getSelVectorUnsafe();
        std::vector<sel_t> allOutputPositions(outputSize);
        for (sel_t i = 0; i < outputSize; ++i) {
            allOutputPositions[i] = outputSelVector[i];
        }
        const auto outputBuffer = outputSelVector.getMutableBuffer();
        for (auto t = 0u; t < tables.size(); ++t) {
            if (perTablePositions[t].empty()) {
                continue;
            }
            const auto count = static_cast<sel_t>(perTablePositions[t].size());
            for (sel_t i = 0; i < count; ++i) {
                outputBuffer[i] = perTablePositions[t][i];
            }
            outputSelVector.setToFiltered(count);
            for (auto& tableVector : tableVectors[t]) {
                tableVector->resetAuxiliaryBuffer();
            }
            tables[t]->lookupMultiple(transaction, *scanStates[t]);
            tableInfos[t].castColumns();
            for (auto c = 0u; c < tableVectors[t].size(); ++c) {
                for (auto pos : perTablePositions[t]) {
                    outVectors[c]->copyFromVectorData(pos, tableVectors[t][c].get(), pos);
                }
            }
        }
        for (sel_t i = 0; i < outputSize; ++i) {
            outputBuffer[i] = allOutputPositions[i];
        }
        outputSelVector.setToFiltered(outputSize);
        if (!unmatchedPositions.empty()) {
            restoreUnmatched();
            outputSize = static_cast<sel_t>(inputPositions.size());
        }
        metrics->numOutputTuple.increase(outputSize);
        return true;
    }

    auto* table = tables[0];
    auto& tableInfo = tableInfos[0];
    auto& scanState = scanStates[0];
    sel_t outputSize = 0;
    do {
        // The node-id vector shares its DataChunkState with the child (the key expression lives
        // in the same group). Restoring the saved selection vector hands control back to the
        // child so it can advance, and saving afterwards swaps in a private selection vector we
        // are free to rewrite. Without this restore/save dance, filtering the selection vector
        // here would clobber the child's state (e.g. Flatten's currentSelVector) and leave it
        // reporting an empty selection on the next call.
        restoreSelVector(*nodeIDVector->state);
        if (!children[0]->getNextTuple(context)) {
            return false;
        }
        saveSelVector(*nodeIDVector->state);
        keyEvaluator->evaluate();
        auto* keyVector = keyEvaluator->resultVector.get();
        // The key group may be unflat, so one call probes up to a whole vector of keys. The input
        // selection vector and the key's are zipped by index: the evaluator contract aligns the
        // i-th selected entry of a result with the i-th selected entry of each operand. When the
        // key shares the node-id state (a direct reference or a function over the group) both are
        // the same object. When it does not (e.g. a CAST over an already-flat child gets a fresh
        // state pinned at position 0) it is only valid for a single input row.
        const auto& inputSelVector = nodeIDVector->state->getSelVector();
        const auto& keySelVector = keyVector->state->getSelVector();
        const auto numRows = inputSelVector.getSelSize();
        // Invariant, not an input check: the planner gives the key exactly one dependent group,
        // so its evaluator either shares this state or both sides are a single flat row.
        if (keySelVector.getSelSize() != numRows) [[unlikely]] {
            throw InternalException(
                "Primary key lookup key selection size does not match its input rows.");
        }
        // Compact the surviving positions in place. Input and output are the same selection
        // vector (and the key's may be too), so every read of position i must happen before a
        // write at an index <= i, and the vector is only switched to its mutable buffer after the
        // loop: switching earlier would make inputSelVector[i] read stale buffer contents when the
        // input was unfiltered.
        auto& outputSelVector = nodeIDVector->state->getSelVectorUnsafe();
        const auto outputBuffer = outputSelVector.getMutableBuffer();
        outputSize = 0;
        inputPositions.clear();
        unmatchedPositions.clear();
        // Probe in chunks. Each chunk resolves the primary-key index afresh and holds one
        // ShadowFile::PairedReadScope, so the hash index takes its paired-read lock once per chunk
        // instead of once per key. Chunking shortens how long a pending checkpoint apply waits
        // for this reader (it blocks all new paired readers while it waits) and how long one
        // resolved index pointer is used, but it does not make that pointer safe: NodeTable's
        // indexes have no mutex and reclaimDroppedIndexes runs outside applyMtx, so a concurrent
        // DROP INDEX + CHECKPOINT can still free the index while a chunk probes it.
        // The target and scope never outlive this loop: neither spans a getNextTuple call or the
        // return, and lookupMultiple below runs outside any scope.
        for (sel_t chunkStart = 0; chunkStart < numRows; chunkStart += PK_LOOKUP_CHUNK_SIZE) {
            const auto chunkEnd = std::min<sel_t>(numRows, chunkStart + PK_LOOKUP_CHUNK_SIZE);
            // An internal-ID key resolves to the offset without an index probe.
            const auto target = keyIsInternalID ? storage::NodeTable::PKLookupTarget{} :
                                                  table->getPKLookupTarget(transaction);
            storage::ShadowFile::PairedReadScope pkReads{target.pairedReadShadowFile};
            for (auto i = chunkStart; i < chunkEnd; ++i) {
                const auto inputPos = inputSelVector[i];
                const auto keyPos = keySelVector[i];
                if (keepUnmatched) {
                    inputPositions.push_back(inputPos);
                }
                offset_t offset;
                if (keyVector->isNull(keyPos) ||
                    !table->lookupPKWithTarget(transaction, target, keyVector, keyPos, offset)) {
                    if (keepUnmatched) {
                        unmatchedPositions.push_back(inputPos);
                    }
                    continue;
                }
                nodeIDVector->setValue<nodeID_t>(inputPos, {offset, table->getTableID()});
                outputBuffer[outputSize++] = inputPos;
            }
        }
        outputSelVector.setToFiltered(outputSize);
    } while (outputSize == 0 && (!keepUnmatched || inputPositions.empty()));
    // The out vectors are reused across batches; drop the previous batch's string/list data so the
    // auxiliary buffers do not grow for the whole query (NodeTable::scanInternal does the same).
    // Not resetOutVectors(): its setToUnfiltered would discard the compacted selection.
    for (auto* outVector : scanState->outputVectors) {
        outVector->resetAuxiliaryBuffer();
    }
    if (outputSize > 0) {
        table->lookupMultiple(transaction, *scanState);
        tableInfo.castColumns();
    }
    if (!unmatchedPositions.empty()) {
        restoreUnmatched();
        outputSize = static_cast<sel_t>(inputPositions.size());
    }
    // The out vectors live in the same group as the node-id vector, whose state is the one the
    // child drives, and the scan state's out state is that same state. The group's flatness is
    // managed by the operators below us: marking it unflat here would leak into the child's next
    // batch (e.g. a hash join probe expecting flat keys).
    DASSERT(scanState->outState == nodeIDVector->state);
    metrics->numOutputTuple.increase(outputSize);
    return true;
}

} // namespace processor
} // namespace lbug
