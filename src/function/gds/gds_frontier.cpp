#include "function/gds/gds_frontier.h"

#include <algorithm>

#include "function/gds/gds_utils.h"
#include "processor/execution_context.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::graph;
using namespace lbug::processor;

namespace lbug {
namespace function {

SparseFrontier::SparseFrontier(const table_id_map_t<offset_t>& nodeMaxOffsetMap)
    : sparseObjects{nodeMaxOffsetMap} {
    for (const auto& [_, maxOffset] : nodeMaxOffsetMap) {
        minDenseSize += maxOffset;
    }
    // Dense traversal scans every node offset at each hop, including isolated nodes.
    // Keep sparse frontiers until they represent at least 1% of that scan space as well
    // as exceeding the configured absolute threshold.
    minDenseSize /= 100;
}

bool SparseFrontier::sizeExceedsDenseThreshold(uint64_t threshold) const {
    auto numNodes = size();
    // Preserve zero as a way to force dense execution for testing and tuning.
    return numNodes > threshold && (threshold == 0 || numNodes > minDenseSize);
}

void SparseFrontier::pinTableID(table_id_t tableID) {
    curData = sparseObjects.getData(tableID);
}

void SparseFrontier::addNode(nodeID_t nodeID, iteration_t iter) {
    DASSERT(curData);
    addNode(nodeID.offset, iter);
}

void SparseFrontier::addNode(offset_t offset, iteration_t iter) {
    DASSERT(curData);
    // The underlying map can be mutated from multiple worker threads (e.g. parallel
    // frontier tasks adding to a sparse next frontier), so map operations must be
    // serialized. Concurrent unsynchronized mutations can rehash the map while other
    // threads iterate/insert into it, corrupting the heap.
    std::lock_guard lck{sparseObjects.getMtx()};
    (*curData)[offset] = iter;
}

void SparseFrontier::addNodes(const std::vector<nodeID_t>& nodeIDs, iteration_t iter) {
    DASSERT(curData);
    for (auto& nodeID : nodeIDs) {
        addNode(nodeID.offset, iter);
    }
}

iteration_t SparseFrontier::getIteration(offset_t offset) const {
    DASSERT(curData);
    // See SparseFrontier::addNode. Readers must be synchronized against concurrent
    // rehashes of the underlying map.
    std::lock_guard lck{sparseObjects.getMtx()};
    if (!curData->contains(offset)) {
        return FRONTIER_UNVISITED;
    }
    return curData->at(offset);
}

void SparseFrontierReference::pinTableID(table_id_t tableID) {
    curData = sparseObjects.getData(tableID);
}

void SparseFrontierReference::addNode(offset_t offset, iteration_t iter) {
    DASSERT(curData);
    // See SparseFrontier::addNode.
    std::lock_guard lck{sparseObjects.getMtx()};
    (*curData)[offset] = iter;
}

void SparseFrontierReference::addNode(nodeID_t nodeID, iteration_t iter) {
    DASSERT(curData);
    addNode(nodeID.offset, iter);
}

void SparseFrontierReference::addNodes(const std::vector<nodeID_t>& nodeIDs, iteration_t iter) {
    DASSERT(curData);
    for (auto nodeID : nodeIDs) {
        addNode(nodeID.offset, iter);
    }
}

iteration_t SparseFrontierReference::getIteration(offset_t offset) const {
    DASSERT(curData);
    // See SparseFrontier::getIteration.
    std::lock_guard lck{sparseObjects.getMtx()};
    if (!curData->contains(offset)) {
        return FRONTIER_UNVISITED;
    }
    return curData->at(offset);
}

class DenseFrontierInitVertexCompute : public VertexCompute {
public:
    DenseFrontierInitVertexCompute(DenseFrontier& frontier, iteration_t val)
        : frontier{frontier}, val{val} {}

    bool beginOnTable(table_id_t tableID) override {
        frontier.pinTableID(tableID);
        return true;
    }

    void vertexCompute(offset_t startOffset, offset_t endOffset, table_id_t tableID) override {
        // The morsel range is derived from a re-read of the table's total row count,
        // which is not snapshot-isolated: a concurrent committing transaction can grow
        // the table after the frontier buffer was allocated. Clamp the range to the
        // allocated size so we never write past the end of the frontier buffer.
        const auto allocatedSize = frontier.nodeMaxOffsetMap.at(tableID);
        endOffset = std::min(endOffset, allocatedSize);
        for (auto i = startOffset; i < endOffset; ++i) {
            frontier.addNode(i, val);
        }
    }

    std::unique_ptr<VertexCompute> copy() override {
        return std::make_unique<DenseFrontierInitVertexCompute>(frontier, val);
    }

private:
    DenseFrontier& frontier;
    iteration_t val;
};

void DenseFrontier::init(ExecutionContext* context, Graph* graph, iteration_t val) {
    auto mm = storage::MemoryManager::Get(*context->clientContext);
    for (const auto& [tableID, maxOffset] : nodeMaxOffsetMap) {
        denseObjects.allocate(tableID, maxOffset, mm);
    }
    resetValue(context, graph, val);
}

void DenseFrontier::resetValue(ExecutionContext* context, Graph* graph, iteration_t val) {
    auto vc = DenseFrontierInitVertexCompute(*this, val);
    GDSUtils::runVertexCompute(context, GDSDensityState::DENSE, graph, vc);
}

void DenseFrontier::pinTableID(table_id_t tableID) {
    curData = denseObjects.getData(tableID);
}

void DenseFrontier::addNode(nodeID_t nodeID, iteration_t iter) {
    DASSERT(curData);
    curData[nodeID.offset].store(iter, std::memory_order_relaxed);
}

void DenseFrontier::addNode(offset_t offset, iteration_t iter) {
    DASSERT(curData);
    curData[offset].store(iter, std::memory_order_relaxed);
}

void DenseFrontier::addNodes(const std::vector<nodeID_t>& nodeIDs, iteration_t iter) {
    DASSERT(curData);
    for (auto nodeID : nodeIDs) {
        curData[nodeID.offset].store(iter, std::memory_order_relaxed);
    }
}

iteration_t DenseFrontier::getIteration(offset_t offset) const {
    DASSERT(curData);
    return curData[offset].load(std::memory_order_relaxed);
}

std::unique_ptr<DenseFrontier> DenseFrontier::getUninitializedFrontier(ExecutionContext* context,
    Graph* graph) {
    auto transaction = transaction::Transaction::Get(*context->clientContext);
    return std::make_unique<DenseFrontier>(graph->getMaxOffsetMap(transaction));
}

std::unique_ptr<DenseFrontier> DenseFrontier::getUnvisitedFrontier(ExecutionContext* context,
    Graph* graph) {
    auto transaction = transaction::Transaction::Get(*context->clientContext);
    auto frontier = std::make_unique<DenseFrontier>(graph->getMaxOffsetMap(transaction));
    frontier->init(context, graph, FRONTIER_UNVISITED);
    return frontier;
}

std::unique_ptr<DenseFrontier> DenseFrontier::getVisitedFrontier(ExecutionContext* context,
    Graph* graph) {
    auto transaction = transaction::Transaction::Get(*context->clientContext);
    auto frontier = std::make_unique<DenseFrontier>(graph->getMaxOffsetMap(transaction));
    frontier->init(context, graph, FRONTIER_INITIAL_VISITED);
    return frontier;
}

std::unique_ptr<DenseFrontier> DenseFrontier::getVisitedFrontier(ExecutionContext* context,
    Graph* graph, NodeOffsetMaskMap* maskMap) {
    if (maskMap == nullptr) {
        return getVisitedFrontier(context, graph);
    }
    auto transaction = transaction::Transaction::Get(*context->clientContext);
    auto frontier = std::make_unique<DenseFrontier>(graph->getMaxOffsetMap(transaction));
    frontier->init(context, graph, FRONTIER_INITIAL_VISITED);
    for (auto [tableID, numNodes] : graph->getMaxOffsetMap(transaction)) {
        // numNodes comes from a re-read of the (non-snapshot-isolated) total row count and
        // can exceed the allocated frontier size if the table grew in between. Clamp to the
        // allocated size to avoid writing past the end of the frontier buffer.
        if (!frontier->nodeMaxOffsetMap.contains(tableID)) {
            continue;
        }
        numNodes = std::min(numNodes, frontier->nodeMaxOffsetMap.at(tableID));
        frontier->pinTableID(tableID);
        if (maskMap->containsTableID(tableID)) {
            auto mask = maskMap->getOffsetMask(tableID);
            for (auto i = 0u; i < numNodes; ++i) {
                if (!mask->isMasked(i)) {
                    frontier->curData[i].store(FRONTIER_UNVISITED);
                }
            }
        }
    }
    return frontier;
}

void DenseFrontierReference::pinTableID(table_id_t tableID) {
    curData = denseObjects.getData(tableID);
}

void DenseFrontierReference::addNode(nodeID_t nodeID, iteration_t iter) {
    DASSERT(curData);
    curData[nodeID.offset].store(iter, std::memory_order_relaxed);
}

void DenseFrontierReference::addNode(offset_t offset, iteration_t iter) {
    DASSERT(curData);
    curData[offset].store(iter, std::memory_order_relaxed);
}

void DenseFrontierReference::addNodes(const std::vector<nodeID_t>& nodeIDs, iteration_t iter) {
    DASSERT(curData);
    for (auto nodeID : nodeIDs) {
        curData[nodeID.offset].store(iter, std::memory_order_relaxed);
    }
}

iteration_t DenseFrontierReference::getIteration(offset_t offset) const {
    DASSERT(curData);
    return curData[offset].load(std::memory_order_relaxed);
}

void FrontierPair::beginNewIteration() {
    std::unique_lock<std::mutex> lck{mtx};
    curIter++;
    hasActiveNodesForNextIter_.store(false);
    beginNewIterationInternalNoLock();
}

void FrontierPair::beginFrontierComputeBetweenTables(table_id_t curTableID,
    table_id_t nextTableID) {
    pinCurrentFrontier(curTableID);
    pinNextFrontier(nextTableID);
}

void FrontierPair::pinCurrentFrontier(table_id_t tableID) {
    currentFrontier->pinTableID(tableID);
}

void FrontierPair::pinNextFrontier(table_id_t tableID) {
    nextFrontier->pinTableID(tableID);
}

void FrontierPair::addNodeToNextFrontier(nodeID_t nodeID) {
    nextFrontier->addNode(nodeID, curIter);
}

void FrontierPair::addNodeToNextFrontier(offset_t offset) {
    nextFrontier->addNode(offset, curIter);
}

void FrontierPair::addNodesToNextFrontier(const std::vector<nodeID_t>& nodeIDs) {
    nextFrontier->addNodes(nodeIDs, curIter);
}

iteration_t FrontierPair::getNextFrontierValue(offset_t offset) {
    return nextFrontier->getIteration(offset);
}

bool FrontierPair::isActiveOnCurrentFrontier(offset_t offset) {
    return currentFrontier->getIteration(offset) == curIter - 1;
}

Frontier* SPFrontierPair::getFrontier() {
    switch (state) {
    case GDSDensityState::SPARSE: {
        return sparseFrontier.get();
    }
    case GDSDensityState::DENSE: {
        return denseFrontier.get();
    }
    default:
        UNREACHABLE_CODE;
    }
}

SPFrontierPair::SPFrontierPair(std::unique_ptr<DenseFrontier> denseFrontier)
    : state{GDSDensityState::SPARSE}, denseFrontier{std::move(denseFrontier)} {
    curDenseFrontier = std::make_unique<DenseFrontierReference>(*this->denseFrontier);
    nextDenseFrontier = std::make_unique<DenseFrontierReference>(*this->denseFrontier);
    sparseFrontier = std::make_unique<SparseFrontier>(this->denseFrontier->nodeMaxOffsetMap);
    curSparseFrontier = std::make_unique<SparseFrontierReference>(*this->sparseFrontier);
    nextSparseFrontier = std::make_unique<SparseFrontierReference>(*this->sparseFrontier);
    currentFrontier = curSparseFrontier.get();
    nextFrontier = nextSparseFrontier.get();
}

void SPFrontierPair::beginNewIterationInternalNoLock() {
    switch (state) {
    case GDSDensityState::SPARSE: {
        std::swap(curSparseFrontier, nextSparseFrontier);
        currentFrontier = curSparseFrontier.get();
        nextFrontier = nextSparseFrontier.get();
    } break;
    case GDSDensityState::DENSE: {
        std::swap(curDenseFrontier, nextDenseFrontier);
        currentFrontier = curDenseFrontier.get();
        nextFrontier = nextDenseFrontier.get();
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

std::unordered_set<offset_t> SPFrontierPair::getActiveNodesOnCurrentFrontier() {
    DASSERT(state == GDSDensityState::SPARSE);
    std::unordered_set<offset_t> result;
    for (auto& [offset, iter] : curSparseFrontier->getCurrentData()) {
        if (iter != curIter - 1) {
            continue;
        }
        result.insert(offset);
    }
    return result;
}

void SPFrontierPair::switchToDense(ExecutionContext* context, graph::Graph* graph) {
    DASSERT(state == GDSDensityState::SPARSE);
    state = GDSDensityState::DENSE;
    denseFrontier->init(context, graph, FRONTIER_UNVISITED);
    for (auto& [tableID, map] : sparseFrontier->sparseObjects.getData()) {
        nextDenseFrontier->pinTableID(tableID);
        for (auto [offset, iter] : map) {
            nextDenseFrontier->curData[offset].store(iter);
        }
    }
}

DenseSparseDynamicFrontierPair::DenseSparseDynamicFrontierPair(
    std::unique_ptr<DenseFrontier> curDenseFrontier,
    std::unique_ptr<DenseFrontier> nextDenseFrontier)
    : state{GDSDensityState::SPARSE}, curDenseFrontier{std::move(curDenseFrontier)},
      nextDenseFrontier{std::move(nextDenseFrontier)} {
    curSparseFrontier = std::make_unique<SparseFrontier>(this->curDenseFrontier->nodeMaxOffsetMap);
    nextSparseFrontier =
        std::make_unique<SparseFrontier>(this->nextDenseFrontier->nodeMaxOffsetMap);
    currentFrontier = curSparseFrontier.get();
    nextFrontier = nextSparseFrontier.get();
}

void DenseSparseDynamicFrontierPair::beginNewIterationInternalNoLock() {
    switch (state) {
    case GDSDensityState::SPARSE: {
        std::swap(curSparseFrontier, nextSparseFrontier);
        currentFrontier = curSparseFrontier.get();
        nextFrontier = nextSparseFrontier.get();
    } break;
    case GDSDensityState::DENSE: {
        std::swap(curDenseFrontier, nextDenseFrontier);
        currentFrontier = curDenseFrontier.get();
        nextFrontier = nextDenseFrontier.get();
    } break;
    default:
        UNREACHABLE_CODE;
    }
}

std::unordered_set<offset_t> DenseSparseDynamicFrontierPair::getActiveNodesOnCurrentFrontier() {
    DASSERT(state == GDSDensityState::SPARSE);
    std::unordered_set<offset_t> result;
    for (auto& [offset, iter] : *curSparseFrontier->curData) {
        if (iter != curIter - 1) {
            continue;
        }
        result.insert(offset);
    }
    return result;
}

void DenseSparseDynamicFrontierPair::switchToDense(ExecutionContext* context, Graph* graph) {
    DASSERT(state == GDSDensityState::SPARSE);
    state = GDSDensityState::DENSE;
    curDenseFrontier->init(context, graph, FRONTIER_UNVISITED);
    nextDenseFrontier->init(context, graph, FRONTIER_UNVISITED);
    for (auto& [tableID, map] : nextSparseFrontier->sparseObjects.getData()) {
        nextDenseFrontier->pinTableID(tableID);
        for (auto [offset, iter] : map) {
            nextDenseFrontier->curData[offset].store(iter);
        }
    }
}

DenseFrontierPair::DenseFrontierPair(std::unique_ptr<DenseFrontier> curDenseFrontier,
    std::unique_ptr<DenseFrontier> nextDenseFrontier)
    : curDenseFrontier{std::move(curDenseFrontier)},
      nextDenseFrontier{std::move(nextDenseFrontier)} {
    currentFrontier = this->curDenseFrontier.get();
    nextFrontier = this->nextDenseFrontier.get();
}

void DenseFrontierPair::beginNewIterationInternalNoLock() {
    std::swap(curDenseFrontier, nextDenseFrontier);
    currentFrontier = curDenseFrontier.get();
    nextFrontier = nextDenseFrontier.get();
}

void DenseFrontierPair::resetValue(ExecutionContext* context, Graph* graph, iteration_t val) {
    curDenseFrontier->resetValue(context, graph, val);
    nextDenseFrontier->resetValue(context, graph, val);
}

bool SPEdgeCompute::terminate(NodeOffsetMaskMap& maskMap) {
    if (targetMasks.empty()) {
        targetMasks = maskMap.getMaskList();
    }
    for (; targetMaskIdx < targetMasks.size(); ++targetMaskIdx) {
        const auto& target = targetMasks[targetMaskIdx];
        const auto tableID = target.first;
        const auto* mask = target.second;
        if (!mask->isEnabled()) {
            // A mask that is not enabled admits every node of its table.
            return false;
        }
        const auto maxOffset = frontierPair->getMaxOffset(tableID);
        if (maxOffset > 0) {
            frontierPair->pinCurrentFrontier(tableID);
        }
        // The search never visits a node past the offsets its frontier tracks, and a dense
        // frontier holds no iteration number for one.
        const auto isUnvisited = [&](offset_t offset) {
            return offset >= maxOffset || !frontierPair->isVisited(offset);
        };
        firstUncheckedOffset = mask->findMaskedNode(firstUncheckedOffset, isUnvisited);
        if (firstUncheckedOffset != INVALID_OFFSET) {
            return false;
        }
        firstUncheckedOffset = 0;
    }
    return true;
}

} // namespace function
} // namespace lbug
