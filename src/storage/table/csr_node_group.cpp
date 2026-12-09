#include "storage/table/csr_node_group.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <vector>

#include "common/constants.h"
#include "common/exception/runtime.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/shadow_file.h"
#include "storage/storage_utils.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/csr_chunked_node_group.h"
#include "storage/table/lazy_segment_scanner.h"
#include "storage/table/rel_table.h"
#include "transaction/transaction.h"
#include <format>
#include <ranges>

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

namespace {
std::string describeException(const std::exception_ptr& error) {
    try {
        std::rethrow_exception(error);
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unknown exception";
    }
}
} // namespace

// Partial header decodes per node group before a scan decodes the group's whole CSR header.
static constexpr idx_t MAX_HEADER_SPANS_PER_GROUP = 16;
// After the first decode in a group, a batch with more bound nodes that are not spread thinly over
// their span decodes the whole header: such batches come from scans that walk the whole group,
// where one decode costs less than a span per batch.
static constexpr idx_t MAX_SPAN_BATCH_SIZE = DEFAULT_VECTOR_CAPACITY / 16;
// Bound nodes whose header entries are less than CLUSTER_GAP apart share one decode: starting a
// cluster costs more than decoding the entries in between.
static constexpr offset_t CLUSTER_GAP = 256;
static constexpr idx_t MAX_CLUSTERS_PER_BATCH = 256;
// A neighbour-cache refill stops before a bound node whose list starts REFILL_GAP or more rows
// past the lists before it: copying those rows costs more than another refill. Only the next
// REFILL_LOOKAHEAD bound nodes are checked, so dense batches don't pay a header read per node.
static constexpr row_idx_t REFILL_GAP = 256;
static constexpr idx_t REFILL_LOOKAHEAD = 4;

bool CSRNodeGroupScanState::tryScanCachedTuples(RelTableScanState& tableScanState) {
    if (numCachedRows == 0 ||
        tableScanState.currBoundNodeIdx >= tableScanState.cachedBoundNodeSelVector.getSelSize()) {
        return false;
    }
    const auto boundNodeOffset = tableScanState.nodeIDVector->readNodeOffset(
        tableScanState.cachedBoundNodeSelVector[tableScanState.currBoundNodeIdx]);
    const auto boundNodeOffsetInGroup = boundNodeOffset % StorageConfig::NODE_GROUP_SIZE;
    const auto startCSROffset = header->getStartCSROffset(boundNodeOffsetInGroup);
    const auto csrLength = header->getCSRLength(boundNodeOffsetInGroup);
    nextCachedRowToScan = std::max(nextCachedRowToScan, startCSROffset);
    if (nextCachedRowToScan >= nextRowToScan ||
        nextCachedRowToScan < nextRowToScan - numCachedRows) {
        // Out of the bound of cached rows.
        return false;
    }
    DASSERT(nextCachedRowToScan >= nextRowToScan - numCachedRows);
    const auto numRowsToScan =
        std::min(nextRowToScan, startCSROffset + csrLength) - nextCachedRowToScan;
    const auto startCachedRow = nextCachedRowToScan - (nextRowToScan - numCachedRows);
    if (cachedScannedVectorsSelBitset.has_value()) {
        auto cachedScannedVectorsSelBitset = *this->cachedScannedVectorsSelBitset;
        auto numSelected = 0u;
        tableScanState.outState->getSelVectorUnsafe().setToFiltered();
        for (auto i = 0u; i < numRowsToScan; i++) {
            const auto rowIdx = startCachedRow + i;
            tableScanState.outState->getSelVectorUnsafe()[numSelected] = rowIdx;
            numSelected += cachedScannedVectorsSelBitset[rowIdx];
        }
        tableScanState.outState->getSelVectorUnsafe().setSelSize(numSelected);
    } else {
        tableScanState.outState->getSelVectorUnsafe().setRange(startCachedRow, numRowsToScan);
    }
    tableScanState.setNodeIDVectorToFlat(
        tableScanState.cachedBoundNodeSelVector[tableScanState.currBoundNodeIdx]);
    nextCachedRowToScan += numRowsToScan;
    if ((startCSROffset + csrLength) == nextCachedRowToScan) {
        tableScanState.currBoundNodeIdx++;
        nextCachedRowToScan = 0;
    }
    return true;
}

bool CSRNodeGroupScanState::tryScanCachedTuplesPacked(RelTableScanState& tableScanState) {
    if (numCachedRows == 0 ||
        tableScanState.currBoundNodeIdx >= tableScanState.cachedBoundNodeSelVector.getSelSize()) {
        return false;
    }
    auto& outSelVector = tableScanState.outState->getSelVectorUnsafe();
    outSelVector.setToFiltered();
    auto& boundSelVector = tableScanState.nodeIDVector->state->getSelVectorUnsafe();
    boundSelVector.setToFiltered();
    auto& packedChildOffsets = tableScanState.packedChildOffsets;
    packedChildOffsets.clear();
    packedChildOffsets.push_back(0);
    sel_t numSelected = 0;
    sel_t numServedParents = 0;
    while (tableScanState.currBoundNodeIdx < tableScanState.cachedBoundNodeSelVector.getSelSize()) {
        const auto boundNodePos =
            tableScanState.cachedBoundNodeSelVector[tableScanState.currBoundNodeIdx];
        const auto boundNodeOffset = tableScanState.nodeIDVector->readNodeOffset(boundNodePos);
        const auto boundNodeOffsetInGroup = boundNodeOffset % StorageConfig::NODE_GROUP_SIZE;
        const auto startCSROffset = header->getStartCSROffset(boundNodeOffsetInGroup);
        const auto csrLength = header->getCSRLength(boundNodeOffsetInGroup);
        if (startCSROffset > nextCachedRowToScan) {
            // Jump forward to this parent's list. Parents are visited in CSR order, so this
            // only skips over rows of parents already fully consumed.
            nextCachedRowToScan = startCSROffset;
        }
        if (nextCachedRowToScan >= nextRowToScan ||
            nextCachedRowToScan < nextRowToScan - numCachedRows) {
            // This parent's list is outside the cached window. Return the batch accumulated so
            // far; the outer scan loop refreshes the cache and resumes with this parent.
            break;
        }
        const auto numRowsToScan =
            std::min(nextRowToScan, startCSROffset + csrLength) - nextCachedRowToScan;
        const auto numToScan =
            std::min<sel_t>(numRowsToScan, DEFAULT_VECTOR_CAPACITY - numSelected);
        const auto startCachedRow = nextCachedRowToScan - (nextRowToScan - numCachedRows);
        sel_t numSelectedForParent = 0;
        if (cachedScannedVectorsSelBitset.has_value()) {
            const auto& cachedScannedVectorsSelBitset = *this->cachedScannedVectorsSelBitset;
            for (auto i = 0u; i < numToScan; i++) {
                const auto rowIdx = startCachedRow + i;
                outSelVector[numSelected] = rowIdx;
                numSelected += cachedScannedVectorsSelBitset[rowIdx];
                numSelectedForParent += cachedScannedVectorsSelBitset[rowIdx];
            }
        } else {
            for (auto i = 0u; i < numToScan; i++) {
                outSelVector[numSelected++] = startCachedRow + i;
            }
            numSelectedForParent = numToScan;
        }
        nextCachedRowToScan += numToScan;
        if (numSelectedForParent > 0) {
            boundSelVector[numServedParents++] = boundNodePos;
            packedChildOffsets.push_back(numSelected);
        }
        if (numToScan < numRowsToScan) {
            // Output capacity reached mid-list (numToScan == 0 with rows remaining also lands
            // here): return the batch and let the next one continue with this parent.
            break;
        }
        if ((startCSROffset + csrLength) <= nextCachedRowToScan) {
            // Parent's list fully consumed (also covers zero-length lists); move on to the next
            // parent within this batch.
            tableScanState.currBoundNodeIdx++;
            nextCachedRowToScan = 0;
            continue;
        }
        // The parent's list continues beyond the cached window; return the batch and resume
        // this parent after the cache is refreshed.
        break;
    }
    if (numServedParents == 0) {
        packedChildOffsets.clear();
        return false;
    }
    if (numServedParents == 1) {
        // Preserve the one-parent-per-batch contract when only a single parent was served.
        tableScanState.setNodeIDVectorToFlat(boundSelVector[0]);
    } else {
        tableScanState.nodeIDVector->state->setToUnflat();
        boundSelVector.setSelSize(numServedParents);
    }
    outSelVector.setSelSize(numSelected);
    DASSERT(packedChildOffsets.size() == size_t(numServedParents) + 1);
    DASSERT(packedChildOffsets.back() == numSelected);
    return true;
}

void CSRNodeGroup::captureLiveScanPin(const SharedMutexUniqLock& lock,
    CSRNodeGroupScanPin& pin) const {
    if (!scanPagePin) {
        scanPagePin = PageReclaimDeferral::create();
    }
    pin.pages = scanPagePin;
    pin.index = csrIndex;
    const auto& groups = chunkedGroups.getAllGroups(lock);
    pin.inMemGroups.assign(groups.begin(), groups.end());
    // The live group itself, not a copy. A checkpoint that finds it pinned works on its own
    // copy and leaves this object to the scans that hold it (see CSRNodeGroup::checkpoint).
    pin.persistent = persistentChunkGroup;
}

void CSRNodeGroup::captureRoutedScanPin(const SharedMutexUniqLock& lock,
    const Transaction* transaction, CSRNodeGroupScanPin& pin) const {
    if (transaction != nullptr) {
        const auto startTS = transaction->getStartTS();
        for (const auto& entry : retainedSnapshots) {
            if (entry.floorTS <= startTS && startTS <= entry.snapshotTS) {
                pin.persistent = entry.persistent;
                pin.index = entry.index;
                pin.inMemGroups = entry.inMemGroups;
                pin.pages = entry.pages;
                return;
            }
        }
    }
    captureLiveScanPin(lock, pin);
}

CSRNodeGroupScanPin CSRNodeGroup::captureScanPin(const Transaction* transaction) const {
    CSRNodeGroupScanPin pin;
    const auto lock = chunkedGroups.lock();
    captureRoutedScanPin(lock, transaction, pin);
    return pin;
}

void CSRNodeGroup::pruneRetainedSnapshotsNoLock(const std::vector<transaction_t>& openStartTSs) {
    std::erase_if(retainedSnapshots, [&](const RetainedCSRSnapshot& entry) {
        for (const auto startTS : openStartTSs) {
            if (entry.floorTS <= startTS && startTS <= entry.snapshotTS) {
                return false;
            }
        }
        return true;
    });
}

bool CSRNodeGroup::needsRetainedSnapshotNoLock(
    const std::vector<transaction_t>& openStartTSs) const {
    // A new snapshot is needed when some open reader falls in no existing entry's
    // interval. Post-checkpoint live data serves no currently open reader (every open
    // startTS predates this checkpoint's snapshot), so uncovered readers must be covered
    // by a snapshot taken now. A reader whose startTS merely equals the floor still needs
    // coverage: the merge below resets the live state its snapshot would otherwise come
    // from.
    for (const auto startTS : openStartTSs) {
        auto covered = false;
        for (const auto& entry : retainedSnapshots) {
            if (entry.floorTS <= startTS && startTS <= entry.snapshotTS) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            return true;
        }
    }
    return false;
}

size_t CSRNodeGroup::getNumRetainedSnapshots() const {
    const auto lock = chunkedGroups.lock();
    return retainedSnapshots.size();
}

static std::pair<offset_t, offset_t> boundNodeOffsetRange(const RelTableScanState& relScanState) {
    offset_t minNode = StorageConfig::NODE_GROUP_SIZE;
    offset_t maxNode = 0;
    const auto& boundSel = relScanState.cachedBoundNodeSelVector;
    for (sel_t i = 0; i < boundSel.getSelSize(); i++) {
        const auto nodeOffset = relScanState.nodeIDVector->readNodeOffset(boundSel[i]);
        const auto offsetInGroup = nodeOffset % StorageConfig::NODE_GROUP_SIZE;
        if (offsetInGroup < minNode) {
            minNode = offsetInGroup;
        }
        if (offsetInGroup > maxNode) {
            maxNode = offsetInGroup;
        }
    }
    return {minNode, maxNode};
}

// One [start, end) of header indices per run of bound nodes whose needed entries sit within
// CLUSTER_GAP of each other. RelTable::initScanState sorts bound nodes by offset; a batch out of
// order or past MAX_CLUSTERS_PER_BATCH clusters gets none and decodes a span instead. Fills the
// caller's vector so its capacity carries over between decodes.
static void clustersForBoundNodes(const RelTableScanState& relScanState, offset_t headerSize,
    std::vector<std::pair<offset_t, offset_t>>& clusters) {
    clusters.clear();
    const auto& boundSel = relScanState.cachedBoundNodeSelVector;
    for (sel_t i = 0; i < boundSel.getSelSize(); i++) {
        const auto n =
            relScanState.nodeIDVector->readNodeOffset(boundSel[i]) % StorageConfig::NODE_GROUP_SIZE;
        if (n >= headerSize) {
            continue;
        }
        const auto start = n == 0 ? offset_t{0} : n - 1;
        const auto end = n + 1;
        if (!clusters.empty() && start < clusters.back().first) {
            clusters.clear();
            return;
        }
        if (!clusters.empty() && start < clusters.back().second + CLUSTER_GAP) {
            clusters.back().second = std::max(clusters.back().second, end);
        } else if (clusters.size() < MAX_CLUSTERS_PER_BATCH) {
            clusters.emplace_back(start, end);
        } else {
            clusters.clear();
            return;
        }
    }
}

static offset_t clusterEntryCount(const std::vector<std::pair<offset_t, offset_t>>& clusters) {
    offset_t entries = 0;
    for (const auto& [start, end] : clusters) {
        entries += end - start;
    }
    return entries;
}

static bool headerCoversBatch(const InMemChunkedCSRHeader& header,
    const RelTableScanState& relScanState, offset_t numGroupEntries) {
    if (header.wholeHeader) {
        return true;
    }
    const auto& ranges = header.decodedRanges;
    if (ranges.empty()) {
        return false;
    }
    idx_t r = 0;
    const auto& boundSel = relScanState.cachedBoundNodeSelVector;
    for (sel_t i = 0; i < boundSel.getSelSize(); i++) {
        const auto n =
            relScanState.nodeIDVector->readNodeOffset(boundSel[i]) % StorageConfig::NODE_GROUP_SIZE;
        if (n >= numGroupEntries) {
            continue;
        }
        const auto first = n == 0 ? offset_t{0} : n - 1;
        const auto lastEx = n + 1;
        while (r < ranges.size() && ranges[r].second <= first) {
            r++;
        }
        if (r >= ranges.size() || ranges[r].first > first || ranges[r].second < lastEx) {
            return false;
        }
    }
    return true;
}

static void initDataColumnScanStates(const RelTableScanState& relScanState,
    CSRNodeGroupScanState& nodeGroupScanState, ChunkedNodeGroup& persistent) {
    for (auto i = 0u; i < relScanState.columnIDs.size(); i++) {
        if (relScanState.columnIDs[i] == INVALID_COLUMN_ID ||
            relScanState.columnIDs[i] == ROW_IDX_COLUMN_ID) {
            continue;
        }
        auto& chunk = persistent.getColumnChunk(relScanState.columnIDs[i]);
        chunk.initializeScanState(nodeGroupScanState.chunkStates[i], relScanState.columns[i]);
    }
}

#if defined(RUNTIME_CHECKS) || !defined(NDEBUG)
// Reads past numEntries clamp to the last entry, so only the first numEntries can be stale.
static void poisonHeaderCache(InMemChunkedCSRHeader& header, offset_t numEntries) {
    const auto num = std::min<offset_t>(numEntries, header.offset->getCapacity());
    std::fill(header.offset->getData<offset_t>(), header.offset->getData<offset_t>() + num,
        std::numeric_limits<offset_t>::max());
    std::fill(header.length->getData<length_t>(), header.length->getData<length_t>() + num,
        std::numeric_limits<length_t>::max());
}
#endif

void CSRNodeGroup::initializeScanState(const Transaction* transaction,
    TableScanState& state) const {
    auto& relScanState = state.cast<RelTableScanState>();
    DASSERT(relScanState.nodeGroupScanState);
    auto& nodeGroupScanState = relScanState.nodeGroupScanState->cast<CSRNodeGroupScanState>();
    if (relScanState.nodeGroupIdx != nodeGroupIdx || !nodeGroupScanState.pin.isHeld()) {
        relScanState.nodeGroupIdx = nodeGroupIdx;
        nodeGroupScanState.resetEarlyFilterBackoff();
        {
            // Checkpoint holds this lock for the whole operation, so the pin never names a
            // half-rewritten group, and a checkpoint sees every pin taken before it started.
            // Everything after the capture reads the pin, so the lock is not needed for it.
            const auto lock = chunkedGroups.lock();
            captureRoutedScanPin(lock, transaction, nodeGroupScanState.pin);
        }
        if (nodeGroupScanState.pin.persistent) {
            nodeGroupScanState.numHeaderEntriesDecoded = 0;
            nodeGroupScanState.numHeaderSpansDecoded = 0;
            initDataColumnScanStates(relScanState, nodeGroupScanState,
                *nodeGroupScanState.pin.persistent);
#if defined(RUNTIME_CHECKS) || !defined(NDEBUG)
            if (nodeGroupScanState.header) {
                poisonHeaderCache(*nodeGroupScanState.header,
                    nodeGroupScanState.pin.persistent->cast<ChunkedCSRNodeGroup>()
                        .getCSRHeader()
                        .offset->getNumValues());
            }
#endif
            initScanForCommittedPersistent(transaction, relScanState, nodeGroupScanState);
        }
    } else if (relScanState.randomLookup && nodeGroupScanState.pin.persistent) {
        // Same node group, new bound node: only the cached CSR header entry is stale. Read it
        // from the group this scan already pinned.
        initScanForCommittedPersistent(transaction, relScanState, nodeGroupScanState);
    } else if (nodeGroupScanState.pin.persistent &&
               relScanState.cachedBoundNodeSelVector.getSelSize() > 0) {
        // A later batch of bound nodes can fall outside the header ranges decoded for an
        // earlier one; decode again for it. Each batch is covered by this check or by the decode
        // run for it.
        const auto numGroupEntries = nodeGroupScanState.pin.persistent->cast<ChunkedCSRNodeGroup>()
                                         .getCSRHeader()
                                         .offset->getNumValues();
        const auto& header = *nodeGroupScanState.header;
        if (!headerCoversBatch(header, relScanState, numGroupEntries)) {
            initScanForCommittedPersistent(transaction, relScanState, nodeGroupScanState);
        }
    }
    // Switch to a new Vector of bound nodes (i.e., new csr lists) in the node group.
    // Use the pin, not the live group: a checkpoint may have replaced it since this scan
    // state was initialized.
    if (nodeGroupScanState.pin.persistent) {
        nodeGroupScanState.nextRowToScan = 0;
        nodeGroupScanState.numCachedRows = 0;
        nodeGroupScanState.nextCachedRowToScan = 0;
        nodeGroupScanState.source = CSRNodeGroupScanSource::COMMITTED_PERSISTENT;
    } else if (nodeGroupScanState.pin.index) {
        initScanForCommittedInMem(relScanState, nodeGroupScanState);
    } else {
        nodeGroupScanState.source = CSRNodeGroupScanSource::NONE;
        nodeGroupScanState.nextRowToScan = 0;
    }
}

void CSRNodeGroup::initScanForCommittedPersistent(const Transaction* transaction,
    RelTableScanState& relScanState, CSRNodeGroupScanState& nodeGroupScanState) const {
    // Scan the csr header chunks from disk.
    ChunkState offsetState, lengthState;
    // The pinned group, not the live one: this also runs without the group lock.
    auto& persistent = *nodeGroupScanState.pin.persistent;
    auto& csrChunkGroup = persistent.cast<ChunkedCSRNodeGroup>();
    const auto& csrHeader = csrChunkGroup.getCSRHeader();
    csrHeader.offset->initializeScanState(offsetState, relScanState.csrOffsetColumn);
    csrHeader.length->initializeScanState(lengthState, relScanState.csrLengthColumn);
    auto& outHeader = *nodeGroupScanState.header;
    outHeader.offset->setNumValues(0);
    outHeader.length->setNumValues(0);
    outHeader.indexBase = 0;
    outHeader.wholeHeader = false;
    outHeader.decodedRanges.clear();
    DASSERT(csrHeader.offset->getNumValues() == csrHeader.length->getNumValues());
    const auto numGroupEntries = csrHeader.offset->getNumValues();
    outHeader.headerLimit = numGroupEntries;
    if (relScanState.randomLookup) {
        auto pos = relScanState.nodeIDVector->state->getSelVector()[0];
        auto nodeOffset = relScanState.nodeIDVector->readNodeOffset(pos);
        auto offsetInGroup = nodeOffset % StorageConfig::NODE_GROUP_SIZE;
        auto offsetToScanFrom = offsetInGroup == 0 ? 0 : offsetInGroup - 1;
        csrHeader.offset->scanCommitted<ResidencyState::ON_DISK>(transaction, offsetState,
            *outHeader.offset, offsetToScanFrom, 1);
        csrHeader.length->scanCommitted<ResidencyState::ON_DISK>(transaction, lengthState,
            *outHeader.length, offsetInGroup, 1);
        outHeader.randomLookup = true;
        return;
    }
    outHeader.randomLookup = false;
    const auto numBatchNodes = relScanState.cachedBoundNodeSelVector.getSelSize();
    const auto [minNode, lastNode] = numBatchNodes > 0 ? boundNodeOffsetRange(relScanState) :
                                                         std::pair<offset_t, offset_t>{0, 0};
    const auto indexBase = minNode == 0 ? offset_t{0} : minNode - 1;
    const auto span = (numBatchNodes == 0 || lastNode >= numGroupEntries) ?
                          numGroupEntries :
                          lastNode - indexBase + 1;
    const bool sparse = numBatchNodes * 4 <= span;
    const bool laterOk = nodeGroupScanState.numHeaderSpansDecoded == 0 ||
                         numBatchNodes <= MAX_SPAN_BATCH_SIZE || sparse;
    const bool canPartial = numBatchNodes > 0 && lastNode < numGroupEntries &&
                            nodeGroupScanState.numHeaderSpansDecoded < MAX_HEADER_SPANS_PER_GROUP &&
                            laterOk;
    // Clusters beat the span only for bound nodes spread thinly over it.
    auto& clusters = outHeader.decodedRanges;
    if (canPartial && sparse) {
        clustersForBoundNodes(relScanState, numGroupEntries, clusters);
    }
    const auto clusterEntries = clusterEntryCount(clusters);
    const bool decodeClusters =
        canPartial && !clusters.empty() && clusters.size() * CLUSTER_GAP < span &&
        nodeGroupScanState.numHeaderEntriesDecoded + clusterEntries < numGroupEntries;
    if (!decodeClusters) {
        clusters.clear();
    }
    const bool decodeSpan = canPartial && !decodeClusters &&
                            nodeGroupScanState.numHeaderEntriesDecoded + span < numGroupEntries;
    if (decodeClusters) {
        nodeGroupScanState.numHeaderEntriesDecoded += clusterEntries;
        nodeGroupScanState.numHeaderSpansDecoded++;
        for (const auto& [start, end] : clusters) {
            outHeader.offset->setNumValues(start);
            outHeader.length->setNumValues(start);
            csrHeader.offset->scanCommitted<ResidencyState::ON_DISK>(transaction, offsetState,
                *outHeader.offset, start, end - start);
            csrHeader.length->scanCommitted<ResidencyState::ON_DISK>(transaction, lengthState,
                *outHeader.length, start, end - start);
        }
        outHeader.offset->setNumValues(outHeader.decodedRanges.back().second);
        outHeader.length->setNumValues(outHeader.decodedRanges.back().second);
        // Release builds check the clusters too, since an uncovered read returns stale bytes
        // instead of failing. If they miss a bound node, decode the whole header instead.
        const bool covered = headerCoversBatch(outHeader, relScanState, numGroupEntries);
        DASSERT(covered);
        if (covered) {
            nodeGroupScanState.numTotalRows = outHeader.getEndCSROffset(lastNode);
            return;
        }
        outHeader.decodedRanges.clear();
        outHeader.offset->setNumValues(0);
        outHeader.length->setNumValues(0);
    } else if (decodeSpan) {
        nodeGroupScanState.numHeaderEntriesDecoded += span;
        nodeGroupScanState.numHeaderSpansDecoded++;
        outHeader.indexBase = indexBase;
        outHeader.decodedRanges.emplace_back(indexBase, indexBase + span);
        csrHeader.offset->scanCommitted<ResidencyState::ON_DISK>(transaction, offsetState,
            *outHeader.offset, indexBase, span);
        csrHeader.length->scanCommitted<ResidencyState::ON_DISK>(transaction, lengthState,
            *outHeader.length, indexBase, span);
        nodeGroupScanState.numTotalRows = outHeader.getEndCSROffset(lastNode);
        return;
    }
    outHeader.wholeHeader = true;
    csrHeader.offset->scanCommitted<ResidencyState::ON_DISK>(transaction, offsetState,
        *outHeader.offset);
    csrHeader.length->scanCommitted<ResidencyState::ON_DISK>(transaction, lengthState,
        *outHeader.length);
    nodeGroupScanState.numTotalRows = outHeader.getStartCSROffset(numGroupEntries);
}

void CSRNodeGroup::initScanForCommittedInMem(RelTableScanState& relScanState,
    CSRNodeGroupScanState& nodeGroupScanState) {
    relScanState.currBoundNodeIdx = 0;
    nodeGroupScanState.source = CSRNodeGroupScanSource::COMMITTED_IN_MEMORY;
    nodeGroupScanState.nextRowToScan = 0;
    nodeGroupScanState.numCachedRows = 0;
    nodeGroupScanState.inMemCSRList.clear();
}

NodeGroupScanResult CSRNodeGroup::scan(const Transaction* transaction,
    TableScanState& state) const {
    auto& relScanState = state.cast<RelTableScanState>();
    auto& nodeGroupScanState = relScanState.nodeGroupScanState->cast<CSRNodeGroupScanState>();
    while (true) {
        switch (nodeGroupScanState.source) {
        case CSRNodeGroupScanSource::COMMITTED_PERSISTENT: {
            auto result = scanCommittedPersistent(transaction, relScanState, nodeGroupScanState);
            if (result == NODE_GROUP_SCAN_EMPTY_RESULT && nodeGroupScanState.pin.index) {
                initScanForCommittedInMem(relScanState, nodeGroupScanState);
                continue;
            }
            return result;
        }
        case CSRNodeGroupScanSource::COMMITTED_IN_MEMORY: {
            relScanState.resetOutVectors();
            const auto result = scanCommittedInMem(transaction, relScanState, nodeGroupScanState);
            if (result == NODE_GROUP_SCAN_EMPTY_RESULT) {
                relScanState.outState->getSelVectorUnsafe().setSelSize(0);
                return NODE_GROUP_SCAN_EMPTY_RESULT;
            }
            return result;
        }
        case CSRNodeGroupScanSource::NONE: {
            relScanState.outState->getSelVectorUnsafe().setSelSize(0);
            return NODE_GROUP_SCAN_EMPTY_RESULT;
        }
        default: {
            UNREACHABLE_CODE;
        }
        }
    }
}

NodeGroupScanResult CSRNodeGroup::scanCommittedPersistent(const Transaction* transaction,
    RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const {
    if (tableState.cachedBoundNodeSelVector.getSelSize() == 1) {
        // Note that we don't apply cache when there is only one bound node.
        return scanCommittedPersistentWithoutCache(transaction, tableState, nodeGroupScanState);
    }
    return scanCommittedPersistentWithCache(transaction, tableState, nodeGroupScanState);
}

// End of a refill that starts in the current bound node's list. Without a gap among the next
// REFILL_LOOKAHEAD lists it fills the window, but never past the batch's last list.
static row_idx_t refillEnd(const RelTableScanState& tableState, const InMemChunkedCSRHeader& header,
    row_idx_t listEnd, row_idx_t windowEnd) {
    if (listEnd >= windowEnd) {
        return windowEnd;
    }
    const auto& boundSel = tableState.cachedBoundNodeSelVector;
    const auto offsetInGroup = [&](idx_t i) {
        return tableState.nodeIDVector->readNodeOffset(boundSel[i]) %
               StorageConfig::NODE_GROUP_SIZE;
    };
    const idx_t numBound = boundSel.getSelSize();
    auto end = listEnd;
    auto i = tableState.currBoundNodeIdx + 1;
    for (; i < numBound && i <= tableState.currBoundNodeIdx + REFILL_LOOKAHEAD; i++) {
        const auto node = offsetInGroup(i);
        const auto start = header.getStartCSROffset(node);
        if (start >= std::min(windowEnd, end + REFILL_GAP)) {
            return std::min(end, windowEnd);
        }
        end = std::max(end, start + header.getCSRLength(node));
    }
    if (i >= numBound) {
        return std::min(end, windowEnd);
    }
    const auto lastNode = offsetInGroup(numBound - 1);
    const auto lastEnd = header.getStartCSROffset(lastNode) + header.getCSRLength(lastNode);
    return std::min(windowEnd, std::max(end, lastEnd));
}

NodeGroupScanResult CSRNodeGroup::scanCommittedPersistentWithCache(const Transaction* transaction,
    RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const {
    while (true) {
        while (tableState.packedMultiParentScan ?
                   nodeGroupScanState.tryScanCachedTuplesPacked(tableState) :
                   nodeGroupScanState.tryScanCachedTuples(tableState)) {
            if (tableState.outState->getSelVector().getSelSize() > 0) {
                // Note: This is a dummy return value.
                return NodeGroupScanResult{nodeGroupScanState.nextRowToScan,
                    tableState.outState->getSelVector().getSelSize()};
            }
        }
        if (!nodeGroupScanState.refillCache(transaction, tableState)) {
            return NODE_GROUP_SCAN_EMPTY_RESULT;
        }
    }
}

bool CSRNodeGroupScanState::refillCache(const Transaction* transaction,
    RelTableScanState& tableScanState) {
    if (nextRowToScan == numTotalRows ||
        tableScanState.currBoundNodeIdx >= tableScanState.cachedBoundNodeSelVector.getSelSize()) {
        return false;
    }
    const auto currNodeOffset = tableScanState.nodeIDVector->readNodeOffset(
        tableScanState.cachedBoundNodeSelVector[tableScanState.currBoundNodeIdx]);
    const auto offsetInGroup = currNodeOffset % StorageConfig::NODE_GROUP_SIZE;
    const auto csrLength = header->getCSRLength(offsetInGroup);
    if (csrLength == 0) {
        tableScanState.currBoundNodeIdx++;
        return true;
    }
    const auto startCSROffset = header->getStartCSROffset(offsetInGroup);
    if (startCSROffset > nextRowToScan) {
        nextRowToScan = startCSROffset;
    }
    DASSERT(nextRowToScan <= numTotalRows);
    const auto listEnd = startCSROffset + csrLength;
    if (listEnd <= nextRowToScan) {
        tableScanState.currBoundNodeIdx++;
        return true;
    }
    const auto windowEnd =
        nextRowToScan + std::min(numTotalRows - nextRowToScan, DEFAULT_VECTOR_CAPACITY);
    const auto numToScan = refillEnd(tableScanState, *header, listEnd, windowEnd) - nextRowToScan;
    pin.persistent->scan(transaction, tableScanState, *this, nextRowToScan, numToScan);
    numCachedRows = numToScan;
    nextRowToScan += numToScan;
    if (tableScanState.outState->getSelVector().isUnfiltered()) {
        cachedScannedVectorsSelBitset.reset();
    } else {
        cachedScannedVectorsSelBitset = std::bitset<DEFAULT_VECTOR_CAPACITY>();
        for (auto i = 0u; i < tableScanState.outState->getSelVector().getSelSize(); i++) {
            cachedScannedVectorsSelBitset->set(tableScanState.outState->getSelVector()[i], true);
        }
    }
    return true;
}

NodeGroupScanResult CSRNodeGroup::scanCommittedPersistentWithoutCache(
    const Transaction* transaction, RelTableScanState& tableState,
    CSRNodeGroupScanState& nodeGroupScanState) const {
    const auto currNodeOffset = tableState.nodeIDVector->readNodeOffset(
        tableState.cachedBoundNodeSelVector[tableState.currBoundNodeIdx]);
    const auto offsetInGroup = currNodeOffset % StorageConfig::NODE_GROUP_SIZE;
    const auto csrListLength = nodeGroupScanState.header->getCSRLength(offsetInGroup);
    if (nodeGroupScanState.nextRowToScan == csrListLength) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    const auto startRow = nodeGroupScanState.header->getStartCSROffset(offsetInGroup) +
                          nodeGroupScanState.nextRowToScan;
    const auto numToScan =
        std::min(csrListLength - nodeGroupScanState.nextRowToScan, DEFAULT_VECTOR_CAPACITY);
    nodeGroupScanState.pin.persistent->scan(transaction, tableState, nodeGroupScanState, startRow,
        numToScan);
    nodeGroupScanState.nextRowToScan += numToScan;
    tableState.setNodeIDVectorToFlat(
        tableState.cachedBoundNodeSelVector[tableState.currBoundNodeIdx]);
    return NodeGroupScanResult{startRow, numToScan};
}

NodeGroupScanResult CSRNodeGroup::scanCommittedInMem(const Transaction* transaction,
    RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const {
    while (true) {
        if (tableState.currBoundNodeIdx >= tableState.cachedBoundNodeSelVector.getSelSize()) {
            return NODE_GROUP_SCAN_EMPTY_RESULT;
        }
        if (nodeGroupScanState.inMemCSRList.rowIndices.empty()) {
            const auto boundNodePos =
                tableState.cachedBoundNodeSelVector[tableState.currBoundNodeIdx];
            const auto boundNodeOffset = tableState.nodeIDVector->readNodeOffset(boundNodePos);
            const auto offsetInGroup = boundNodeOffset % StorageConfig::NODE_GROUP_SIZE;
            nodeGroupScanState.inMemCSRList = nodeGroupScanState.pin.index->indices[offsetInGroup];
        }
        if (!nodeGroupScanState.inMemCSRList.isSequential) {
            DASSERT(std::ranges::is_sorted(nodeGroupScanState.inMemCSRList.rowIndices |
                                           std::views::filter([](common::row_idx_t row) {
                                               return row != common::INVALID_ROW_IDX;
                                           })));
        }
        auto scanResult =
            nodeGroupScanState.inMemCSRList.isSequential ?
                scanCommittedInMemSequential(transaction, tableState, nodeGroupScanState) :
                scanCommittedInMemRandom(transaction, tableState, nodeGroupScanState);
        if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
            tableState.currBoundNodeIdx++;
            nodeGroupScanState.nextRowToScan = 0;
            nodeGroupScanState.inMemCSRList.clear();
        } else {
            tableState.setNodeIDVectorToFlat(
                tableState.cachedBoundNodeSelVector[tableState.currBoundNodeIdx]);
            return scanResult;
        }
    }
}

NodeGroupScanResult CSRNodeGroup::scanCommittedInMemSequential(const Transaction* transaction,
    const RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const {
    const auto startRow =
        nodeGroupScanState.inMemCSRList.rowIndices[0] + nodeGroupScanState.nextRowToScan;
    auto numRows =
        std::min(nodeGroupScanState.inMemCSRList.rowIndices[1] - nodeGroupScanState.nextRowToScan,
            DEFAULT_VECTOR_CAPACITY);
    auto [chunkIdx, startRowInChunk] =
        StorageUtils::getQuotientRemainder(startRow, StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
    numRows = std::min(numRows, StorageConfig::CHUNKED_NODE_GROUP_CAPACITY - startRowInChunk);
    if (numRows == 0) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    const auto& inMemGroups = nodeGroupScanState.pin.inMemGroups;
    // A stale CSR index entry (e.g. an INVALID_ROW_IDX sentinel) can yield an
    // out-of-range chunk group index. Guard against it instead of dereferencing
    // a null/out-of-bounds group. See LadybugDB/ladybug#611.
    if (chunkIdx >= inMemGroups.size() || !inMemGroups[chunkIdx]) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    inMemGroups[chunkIdx]->scan(transaction, tableState, nodeGroupScanState, startRowInChunk,
        numRows);
    nodeGroupScanState.nextRowToScan += numRows;
    return NodeGroupScanResult{startRow, numRows};
}

NodeGroupScanResult CSRNodeGroup::scanCommittedInMemRandom(const Transaction* transaction,
    const RelTableScanState& tableState, CSRNodeGroupScanState& nodeGroupScanState) const {
    const auto numRows = std::min(nodeGroupScanState.inMemCSRList.rowIndices.size() -
                                      nodeGroupScanState.nextRowToScan,
        DEFAULT_VECTOR_CAPACITY);
    if (numRows == 0) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    row_idx_t nextRow = 0;
    ChunkedNodeGroup* chunkedGroup = nullptr;
    node_group_idx_t currentChunkIdx = INVALID_NODE_GROUP_IDX;
    sel_t numSelected = 0;
    const auto& inMemGroups = nodeGroupScanState.pin.inMemGroups;
    while (nextRow < numRows) {
        const auto rowIdx =
            nodeGroupScanState.inMemCSRList.rowIndices[nextRow + nodeGroupScanState.nextRowToScan];
        auto [chunkIdx, rowInChunk] =
            StorageUtils::getQuotientRemainder(rowIdx, StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
        if (chunkIdx != currentChunkIdx) {
            // A stale CSR index entry (e.g. an INVALID_ROW_IDX sentinel) can yield an
            // out-of-range chunk group index. Skip such rows instead of dereferencing
            // a null/out-of-bounds group. See LadybugDB/ladybug#611.
            if (chunkIdx >= inMemGroups.size() || !inMemGroups[chunkIdx]) {
                nextRow++;
                continue;
            }
            currentChunkIdx = chunkIdx;
            chunkedGroup = inMemGroups[chunkIdx].get();
        }
        DASSERT(chunkedGroup);
        numSelected += chunkedGroup->lookup(transaction, tableState, nodeGroupScanState, rowInChunk,
            numSelected);
        nextRow++;
    }
    nodeGroupScanState.nextRowToScan += numRows;
    tableState.outState->getSelVectorUnsafe().setSelSize(numSelected);
    return NodeGroupScanResult{0, numRows};
}

void CSRNodeGroup::rollbackInsert(row_idx_t startRow) {
    NodeGroup::rollbackInsert(startRow);
    // append / appendChunkedCSRGroup mutates csrIndex outside versioned storage.
    // Drop or truncate csrIndex entries >= startRow so later appends cannot collide
    // with rolled-back row ranges or leave rowIndices unsorted.
    const auto lock = chunkedGroups.lock();
    if (!csrIndex) {
        return;
    }
    if (startRow == 0) {
        csrIndex.reset();
        return;
    }
    auto& index = getCSRIndexForAppend(lock);
    for (auto& nodeCSRIndex : index.indices) {
        if (nodeCSRIndex.rowIndices.empty()) {
            continue;
        }
        if (nodeCSRIndex.isSequential) {
            const auto seqStart = nodeCSRIndex.rowIndices[0];
            const auto seqLen = nodeCSRIndex.rowIndices[1];
            if (seqStart >= startRow) {
                nodeCSRIndex.clear();
            } else if (seqStart + seqLen > startRow) {
                nodeCSRIndex.rowIndices[1] = startRow - seqStart;
            }
        } else {
            std::erase_if(nodeCSRIndex.rowIndices,
                [startRow](row_idx_t row) { return row != INVALID_ROW_IDX && row >= startRow; });
        }
    }
}

void CSRNodeGroup::appendChunkedCSRGroup(const Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, InMemChunkedCSRNodeGroup& chunkedGroup) {
    // COPY visits all bound-node partitions, including those with no new rels. Do not
    // allocate an in-memory chunk or CSR index for an empty partition.
    if (chunkedGroup.getNumRows() == 0) {
        return;
    }
    const auto& csrHeader = chunkedGroup.getCSRHeader();
    std::vector<const ColumnChunkData*> chunkedGroupForProperties(chunkedGroup.getNumColumns());
    for (auto i = 0u; i < chunkedGroup.getNumColumns(); i++) {
        chunkedGroupForProperties[i] = &chunkedGroup.getColumnChunk(i);
    }
    auto startRow = NodeGroup::append(transaction, columnIDs, chunkedGroupForProperties, 0,
        chunkedGroup.getNumRows());
    const auto lock = chunkedGroups.lock();
    auto& index = getCSRIndexForAppend(lock);
    for (auto i = 0u; i < csrHeader.offset->getNumValues(); i++) {
        const auto length = csrHeader.length->getValue<length_t>(i);
        updateCSRIndex(index, i, startRow, length);
        startRow += length;
    }
}

void CSRNodeGroup::append(const Transaction* transaction, const std::vector<column_id_t>& columnIDs,
    offset_t boundOffsetInGroup, std::span<const ColumnChunk*> chunks, row_idx_t startRowInChunks,
    row_idx_t numRows) {
    const auto startRow =
        NodeGroup::append(transaction, columnIDs, chunks, startRowInChunks, numRows);
    const auto lock = chunkedGroups.lock();
    updateCSRIndex(getCSRIndexForAppend(lock), boundOffsetInGroup, startRow, 1 /*length*/);
}

// A scan pins the index under the group lock (captureLiveScanPin) and reads it without the lock,
// so an append edits it under the lock, and edits a copy when a scan holds it.
CSRIndex& CSRNodeGroup::getCSRIndexForAppend(const SharedMutexUniqLock& /*lock*/) {
    if (!csrIndex) {
        csrIndex = std::make_shared<CSRIndex>();
    } else if (csrIndex.use_count() > 1) {
        csrIndex = std::make_shared<CSRIndex>(*csrIndex);
    }
    return *csrIndex;
}

void CSRNodeGroup::updateCSRIndex(CSRIndex& index, offset_t boundNodeOffsetInGroup,
    row_idx_t startRow, length_t length) {
    // A CSR header contains entries for nodes with no insertions too. Leave their
    // row vectors empty instead of allocating a [startRow, 0] pair.
    if (length == 0) {
        return;
    }
    auto& nodeCSRIndex = index.indices[boundNodeOffsetInGroup];
    const auto isEmptyCSR = nodeCSRIndex.rowIndices.empty();
    const auto appendToEndOfCSR =
        !isEmptyCSR && nodeCSRIndex.isSequential &&
        (nodeCSRIndex.rowIndices[0] + nodeCSRIndex.rowIndices[1] == startRow);
    const bool sequential = isEmptyCSR || appendToEndOfCSR;
    if (nodeCSRIndex.isSequential && !sequential) {
        // Expand rowIndices for the node.
        const auto csrListStartRow = nodeCSRIndex.rowIndices[0];
        const auto csrListLength = nodeCSRIndex.rowIndices[1];
        nodeCSRIndex.rowIndices.clear();
        nodeCSRIndex.rowIndices.reserve(csrListLength + length);
        for (auto j = 0u; j < csrListLength; j++) {
            nodeCSRIndex.rowIndices.push_back(csrListStartRow + j);
        }
    }
    if (sequential) {
        nodeCSRIndex.isSequential = true;
        if (!nodeCSRIndex.rowIndices.empty()) {
            DASSERT(appendToEndOfCSR);
            nodeCSRIndex.rowIndices[1] += length;
        } else {
            nodeCSRIndex.rowIndices.resize(2);
            nodeCSRIndex.rowIndices[0] = startRow;
            nodeCSRIndex.rowIndices[1] = length;
        }
    } else {
        // In the common single-writer append path, startRow exceeds all existing
        // rowIndices, so push_back preserves sorted order in O(length) time instead
        // of re-sorting on every append (which made N appends to one node O(N^2 log N);
        // see #1750). Fall back to sorting only if an out-of-order append occurs (e.g.
        // concurrent writers acquiring chunkedGroups.lock() out of startRow order).
        nodeCSRIndex.isSequential = false;
        const bool alreadySorted =
            nodeCSRIndex.rowIndices.empty() || nodeCSRIndex.rowIndices.back() < startRow;
        for (auto j = 0u; j < length; j++) {
            nodeCSRIndex.rowIndices.push_back(startRow + j);
        }
        if (!alreadySorted) {
            std::sort(nodeCSRIndex.rowIndices.begin(), nodeCSRIndex.rowIndices.end());
        }
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void CSRNodeGroup::update(const Transaction* transaction, CSRNodeGroupScanSource source,
    row_idx_t rowIdxInGroup, column_id_t columnID, const ValueVector& propertyVector,
    const VersionRecordHandler* versionRecordHandler) {
    switch (source) {
    case CSRNodeGroupScanSource::COMMITTED_PERSISTENT: {
        DASSERT(persistentChunkGroup);
        return persistentChunkGroup->update(transaction, rowIdxInGroup, columnID, propertyVector,
            versionRecordHandler);
    }
    case CSRNodeGroupScanSource::COMMITTED_IN_MEMORY: {
        DASSERT(csrIndex);
        auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(rowIdxInGroup,
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
        const auto lock = chunkedGroups.lock();
        // A stale CSR index entry can yield an out-of-range chunk group index; treat
        // the update as a no-op in that case. See LadybugDB/ladybug#611.
        if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
            return;
        }
        const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
        return chunkedGroup->update(transaction, rowInChunk, columnID, propertyVector,
            versionRecordHandler);
    }
    default: {
        UNREACHABLE_CODE;
    }
    }
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
bool CSRNodeGroup::lookupRow(const Transaction* transaction, CSRNodeGroupScanSource source,
    row_idx_t rowIdxInGroup, const TableScanState& state, NodeGroupScanState& nodeGroupScanState,
    sel_t posInOutput) const {
    switch (source) {
    case CSRNodeGroupScanSource::COMMITTED_PERSISTENT: {
        DASSERT(persistentChunkGroup);
        for (auto i = 0u; i < state.columnIDs.size(); ++i) {
            if (state.columnIDs[i] == INVALID_COLUMN_ID ||
                state.columnIDs[i] == ROW_IDX_COLUMN_ID) {
                continue;
            }
            persistentChunkGroup->getColumnChunk(state.columnIDs[i])
                .initializeScanState(nodeGroupScanState.chunkStates[i], state.columns[i]);
        }
        return persistentChunkGroup->lookup(transaction, state, nodeGroupScanState, rowIdxInGroup,
            posInOutput);
    }
    case CSRNodeGroupScanSource::COMMITTED_IN_MEMORY: {
        auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(rowIdxInGroup,
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
        const auto lock = chunkedGroups.lock();
        if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
            return false;
        }
        const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
        return chunkedGroup->lookup(transaction, state, nodeGroupScanState, rowInChunk,
            posInOutput);
    }
    default: {
        return false;
    }
    }
}

bool CSRNodeGroup::delete_(const Transaction* transaction, CSRNodeGroupScanSource source,
    row_idx_t rowIdxInGroup) {
    switch (source) {
    case CSRNodeGroupScanSource::COMMITTED_PERSISTENT: {
        DASSERT(persistentChunkGroup);
        return persistentChunkGroup->delete_(transaction, rowIdxInGroup);
    }
    case CSRNodeGroupScanSource::COMMITTED_IN_MEMORY: {
        DASSERT(csrIndex);
        auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(rowIdxInGroup,
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
        const auto lock = chunkedGroups.lock();
        // A stale CSR index entry can yield an out-of-range chunk group index; treat
        // the delete as a no-op in that case. See LadybugDB/ladybug#611.
        if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
            return false;
        }
        const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
        return chunkedGroup->delete_(transaction, rowInChunk);
    }
    default: {
        return false;
    }
    }
}

bool CSRNodeGroup::isCommittedRowDeleted(const Transaction* transaction,
    CSRNodeGroupScanSource source, row_idx_t rowIdxInGroup) const {
    switch (source) {
    case CSRNodeGroupScanSource::COMMITTED_PERSISTENT: {
        DASSERT(persistentChunkGroup);
        return persistentChunkGroup->isDeleted(transaction, rowIdxInGroup);
    }
    case CSRNodeGroupScanSource::COMMITTED_IN_MEMORY: {
        auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(rowIdxInGroup,
            StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
        const auto lock = chunkedGroups.lock();
        // Like delete_ and update, treat a stale index as a missing row (#611).
        if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
            return true;
        }
        return chunkedGroups.getGroup(lock, chunkIdx)->isDeleted(transaction, rowInChunk);
    }
    case CSRNodeGroupScanSource::UNCOMMITTED:
    case CSRNodeGroupScanSource::NONE: {
        UNREACHABLE_CODE;
    }
    }
    UNREACHABLE_CODE;
}

void CSRNodeGroup::addColumn(TableAddColumnState& addColumnState, PageAllocator* pageAllocator,
    ColumnStats* newColumnStats) {
    if (persistentChunkGroup) {
        persistentChunkGroup->addColumn(mm, addColumnState, enableCompression, pageAllocator,
            newColumnStats);
    }
    NodeGroup::addColumn(addColumnState, pageAllocator, newColumnStats);
}

void CSRNodeGroup::serialize(Serializer& serializer) {
    serializer.writeDebuggingInfo("node_group_idx");
    serializer.write<node_group_idx_t>(nodeGroupIdx);
    serializer.writeDebuggingInfo("enable_compression");
    serializer.write<bool>(enableCompression);
    serializer.writeDebuggingInfo("format");
    serializer.write<NodeGroupDataFormat>(format);
    serializer.writeDebuggingInfo("has_checkpointed_data");
    serializer.write<bool>(persistentChunkGroup != nullptr);
    if (persistentChunkGroup) {
        serializer.writeDebuggingInfo("checkpointed_data");
        persistentChunkGroup->serialize(serializer);
    }
}

void CSRNodeGroup::checkpoint(MemoryManager&, NodeGroupCheckpointState& state) {
    const auto lock = chunkedGroups.lock();
    auto& csrState = state.cast<CSRNodeGroupCheckpointState>();
    // Parked-reader retention runs on the snapshot path only: without a snapshot timestamp
    // there is no coverage interval to reason about, so legacy checkpoints behave exactly
    // as before (no prune, no capture, no floor update).
    const auto snapshotTS =
        state.transaction != nullptr ? state.transaction->getStartTS() : INVALID_TRANSACTION;
    const auto retentionPath = state.transaction != nullptr;
    if (retentionPath) {
        // Prune first: dropping unneeded snapshots frees their pages immediately, outside
        // the checkpoint's own deferral scope, exactly like a scan releasing its pin.
        pruneRetainedSnapshotsNoLock(csrState.openStartTSs);
    }
    // With no in-memory rels and no persistent group there are no tuples to retain;
    // the in-mem-only checkpoint only clears empty bookkeeping, so only prune there.
    auto numInMemRels = 0u;
    if (retentionPath && persistentChunkGroup == nullptr) {
        for (const auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
            numInMemRels += chunkedGroup->getNumRows();
        }
    }
    const auto inMemNoop = persistentChunkGroup == nullptr && numInMemRels == 0;

    // A pending pre-checkpoint snapshot, appended to the retained set only if the merge
    // below succeeds. Holding the pre-checkpoint objects before the copy checks elevates
    // their use_counts, so the checkpoint works on its own copies while the entry keeps
    // the pristine originals — the same sharing the pinned-scan path relies on.
    RetainedCSRSnapshot pending;
    // An in-flight scan pins the live objects via the pin machinery (private copies plus
    // page deferral) and protects its own re-reads, but parked readers hold nothing: a
    // single scan must not disable retention for every parked reader of the group. The
    // checkpoint cannot tell scanning from parked transactions, so a pinned group still
    // retains when multiple readers are open (a lone scanning transaction needs no
    // snapshot and would only stall page reclamation past its pin release); the
    // copy-on-write below keeps the retained entry pristine while working on copies.
    const auto freshlyPinned = scanPagePin && scanPagePin.use_count() > 1;
    const auto wantRetain = retentionPath && !inMemNoop &&
                            (!freshlyPinned || csrState.openStartTSs.size() > 1) &&
                            needsRetainedSnapshotNoLock(csrState.openStartTSs);
    if (wantRetain) {
        if (!scanPagePin) {
            scanPagePin = PageReclaimDeferral::create();
        }
        pending.floorTS = lastCollapseTS;
        pending.snapshotTS = snapshotTS;
        pending.pages = scanPagePin;
        pending.index = csrIndex;
        const auto& groups = chunkedGroups.getAllGroups(lock);
        pending.inMemGroups.assign(groups.begin(), groups.end());
        pending.persistent = persistentChunkGroup;
    }
    // A scan holds the index object itself. setInvalid during this checkpoint must not
    // change the row lists that scan is still walking.
    if (csrIndex && csrIndex.use_count() > 1) {
        csrIndex = std::make_shared<CSRIndex>(*csrIndex);
    }
    std::shared_ptr<PageReclaimDeferral> deferredPages;
    if (scanPagePin && scanPagePin.use_count() > 1) {
        deferredPages = scanPagePin;
    }
    // A checkpoint that throws mid-group, after the rel data columns were checkpointed but
    // before the CSR header, would otherwise leave the live persistent chunks describing the
    // new data layout under the old header. Reads then return rels attached to the wrong
    // source nodes, and the next checkpoint persists the corruption (see #1051). Snapshot
    // the persistent group (chunk metadata only; the group version info is transplanted on
    // restore) and the shadow file so the group's work can be undone if any step below
    // throws. Page allocations are rewound separately by PageManager::rollbackCheckpoint,
    // and the in-memory CSR index and chunked groups are only consumed on success (see
    // finalizeCheckpoint), so they need no restore.
    std::shared_ptr<common::BufferWriter> persistentSnapshot;
    if (persistentChunkGroup != nullptr) {
        persistentSnapshot = std::make_shared<common::BufferWriter>();
        common::Serializer serializer{persistentSnapshot};
        persistentChunkGroup->cast<ChunkedCSRNodeGroup>().serializeForCheckpointRollback(
            serializer);
    }
    if (persistentChunkGroup != nullptr && persistentChunkGroup.use_count() > 1) {
        // A scan holds the group object itself. Checkpoint rewrites the group's chunks in
        // place, so it takes its own copy (chunk metadata from the snapshot above, version
        // info and pending updates shared) and the scans keep the object they started with.
        common::Deserializer deserializer{std::make_unique<common::BufferReader>(
            persistentSnapshot->getBlobData(), persistentSnapshot->getSize())};
        std::shared_ptr<ChunkedNodeGroup> ownGroup =
            ChunkedCSRNodeGroup::deserializeForCheckpointRollback(*state.mm, deserializer);
        ownGroup->setVersionInfo(persistentChunkGroup->getVersionInfo());
        DASSERT(ownGroup->getNumColumns() == persistentChunkGroup->getNumColumns());
        for (auto i = 0u; i < ownGroup->getNumColumns(); i++) {
            ownGroup->getColumnChunk(i).shareUpdateInfo(persistentChunkGroup->getColumnChunk(i));
        }
        persistentChunkGroup = std::move(ownGroup);
    }
    auto* shadowFile = state.columns.empty() ? nullptr : state.columns[0]->getShadowFile();
    const auto shadowSavepoint =
        shadowFile == nullptr ? ShadowFile::ShadowSavepoint{0} : shadowFile->createSavepoint();
    try {
        PageReclaimDeferralScope deferralScope{deferredPages.get()};
        if (!persistentChunkGroup) {
            checkpointInMemOnly(lock, state);
        } else {
            checkpointInMemAndOnDisk(lock, state);
        }
        checkpointDataTypesNoLock(state);
    } catch (...) {
        if (deferredPages) {
            deferredPages->discard();
        }
        // Undo this group's shadow pages, then restore the pre-checkpoint persistent chunks,
        // so both reads and a retried checkpoint see the old data under the old header. The
        // shadow rollback runs first and cannot be skipped by a failing metadata restore; it
        // always releases the savepoint, even if a page restore fails.
        std::exception_ptr shadowRollbackError;
        if (shadowFile != nullptr) {
            try {
                shadowFile->rollbackToSavepoint(shadowSavepoint);
            } catch (...) {
                shadowRollbackError = std::current_exception();
                // Record it before the metadata restore below, which can throw too: the
                // record is what makes Checkpointer::rollback poison the WAL. The combined
                // message replaces it once both errors are known.
                shadowFile->recordSavepointRollbackFailure(describeException(shadowRollbackError));
            }
        }
        if (persistentSnapshot != nullptr) {
            common::Deserializer deserializer{std::make_unique<common::BufferReader>(
                persistentSnapshot->getBlobData(), persistentSnapshot->getSize())};
            auto restoredGroup =
                ChunkedCSRNodeGroup::deserializeForCheckpointRollback(*state.mm, deserializer);
            // Serialization covers chunk metadata but neither the group version info (whose
            // serialization only supports clean post-checkpoint state) nor the per-chunk
            // pending updates. Checkpoint only reads both (they are reset on success), so
            // the live chunks still hold the pre-checkpoint state: move them into the
            // restored chunks so a retry re-applies them. The column set only changes on
            // success, so the chunk counts must match here.
            restoredGroup->setVersionInfo(persistentChunkGroup->moveVersionInfo());
            DASSERT(restoredGroup->getNumColumns() == persistentChunkGroup->getNumColumns());
            if (restoredGroup->getNumColumns() == persistentChunkGroup->getNumColumns()) {
                for (auto i = 0u; i < restoredGroup->getNumColumns(); i++) {
                    restoredGroup->getColumnChunk(i).adoptUpdateInfo(
                        persistentChunkGroup->getColumnChunk(i));
                }
            }
            persistentChunkGroup = std::move(restoredGroup);
        }
        if (shadowRollbackError) {
            // A shadow page that predates the savepoint may still hold this attempt's bytes.
            // Record both errors on the shadow file: Checkpointer::rollback poisons the WAL with
            // them, and its error is the one the caller sees.
            auto message = std::format(
                "Checkpoint of a rel table node group failed: {} Restoring its shadow pages also "
                "failed: {}",
                describeException(std::current_exception()),
                describeException(shadowRollbackError));
            shadowFile->recordSavepointRollbackFailure(message);
            throw common::RuntimeException(std::move(message));
        }
        throw;
    }
    if (shadowFile != nullptr) {
        shadowFile->releaseSavepoint();
    }
    if (retentionPath && !inMemNoop) {
        // Every merge path above resets version state, so the floor advances here. The
        // pending entry (if any) covers readers down to the previous floor.
        lastCollapseTS = snapshotTS;
        if (wantRetain) {
            retainedSnapshots.push_back(std::move(pending));
        }
    }
    if (deferredPages) {
        scanPagePin = PageReclaimDeferral::create();
        deferredPages->commit(scanPagePin);
    }
}

void CSRNodeGroup::reclaimStorage(PageAllocator& pageAllocator,
    const SharedMutexUniqLock& lock) const {
    NodeGroup::reclaimStorage(pageAllocator, lock);
    if (persistentChunkGroup) {
        persistentChunkGroup->reclaimStorage(pageAllocator);
    }
}

bool CSRNodeGroup::vacuumInMemoryUpdates(transaction_t horizon) {
    bool didWork = NodeGroup::vacuumInMemoryUpdates(horizon);
    const auto lock = chunkedGroups.lock();
    if (persistentChunkGroup && persistentChunkGroup->vacuumInMemoryUpdates(horizon)) {
        didWork = true;
    }
    return didWork;
}

static std::unique_ptr<ChunkedCSRNodeGroup> createNewPersistentChunkGroup(
    ChunkedCSRNodeGroup& oldPersistentChunkGroup, CSRNodeGroupCheckpointState& csrState) {
    auto newGroup =
        std::make_unique<ChunkedCSRNodeGroup>(oldPersistentChunkGroup, csrState.columnIDs);
    // checkpointed columns have been moved to the new group, reclaim storage for dropped column
    oldPersistentChunkGroup.reclaimStorage(csrState.pageAllocator);
    return newGroup;
}

void CSRNodeGroup::checkpointInMemAndOnDisk(const SharedMutexUniqLock& lock,
    NodeGroupCheckpointState& state) {
    // TODO(Guodong): Should skip early here if no changes in the node group, so we avoid scanning
    // the csr header. Case: No insertions/deletions in persistent chunk and no in-mem chunks.
    auto& csrState = state.cast<CSRNodeGroupCheckpointState>();
    // Scan old csr header from disk and construct new csr header.
    persistentChunkGroup->cast<ChunkedCSRNodeGroup>().scanCSRHeader(*state.mm, csrState);
    csrState.newHeader =
        std::make_unique<InMemChunkedCSRHeader>(*state.mm, false, StorageConfig::NODE_GROUP_SIZE);
    // TODO(Guodong): Find max node offset in the node group.
    csrState.newHeader->setNumValues(StorageConfig::NODE_GROUP_SIZE);
    csrState.newHeader->copyFrom(*csrState.oldHeader);
    auto leafRegions = collectLeafRegionsAndCSRLength(lock, csrState);
    DASSERT(std::is_sorted(leafRegions.begin(), leafRegions.end(),
        [](const auto& a, const auto& b) { return a.regionIdx < b.regionIdx; }));
    const auto regionsToCheckpoint = mergeRegionsToCheckpoint(csrState, leafRegions);
    if (regionsToCheckpoint.empty()) {
        // No csr regions need to be checkpointed, meaning nothing is updated or deleted.
        // We should reset the version and update info of the persistent chunked group.
        persistentChunkGroup->resetVersionAndUpdateInfo();
        if (csrState.columnIDs.size() != persistentChunkGroup->getNumColumns()) {
            // The column set of the node group has changed. We need to re-create the persistent
            // chunked group.
            persistentChunkGroup = createNewPersistentChunkGroup(
                persistentChunkGroup->cast<ChunkedCSRNodeGroup>(), csrState);
        }
        // Empty appends from an earlier COPY may have left an index and empty chunks.
        // Do not discard physical rows that may still be needed by versions/readers.
        if (getNumRows() == 0) {
            finalizeCheckpoint(lock);
        }
        return;
    }
    if (regionsToCheckpoint.size() == 1 &&
        regionsToCheckpoint[0].level > DEFAULT_PACKED_CSR_INFO.calibratorTreeHeight) {
        // Need to re-distribute all CSR regions in the node group.
        redistributeCSRRegions(csrState, leafRegions);
    } else {
        for (auto& region : regionsToCheckpoint) {
            csrState.newHeader->populateRegionCSROffsets(region, *csrState.oldHeader);
            // The left node offset of a region should always maintain stable across length and
            // offset changes.
            DASSERT(csrState.oldHeader->getStartCSROffset(region.leftNodeOffset) ==
                    csrState.newHeader->getStartCSROffset(region.leftNodeOffset));
        }
    }

    // Count tuples across ALL node offsets, not just the regions being checkpointed.
    // A region may have no changes (so it is not in regionsToCheckpoint) yet still hold tuples.
    // If we only count tuples in regionsToCheckpoint we may incorrectly conclude that the node
    // group is empty and set persistentChunkGroup to nullptr, losing those untouched tuples.
    uint64_t numTuplesAfterCheckpoint = 0;
    const auto numNodeOffsets = csrState.newHeader->length->getNumValues();
    for (auto i = 0u; i < numNodeOffsets; ++i) {
        numTuplesAfterCheckpoint += csrState.newHeader->getCSRLength(i);
    }
    if (numTuplesAfterCheckpoint == 0) {
        reclaimStorage(csrState.pageAllocator, lock);
        persistentChunkGroup = nullptr;
    } else {
        DASSERT(csrState.newHeader->sanityCheck());
        for (auto i = 0u; i < csrState.columnIDs.size(); i++) {
            checkpointColumn(lock, i, csrState, regionsToCheckpoint);
        }
        checkpointCSRHeaderColumns(csrState);
        persistentChunkGroup = createNewPersistentChunkGroup(
            persistentChunkGroup->cast<ChunkedCSRNodeGroup>(), csrState);
    }
    finalizeCheckpoint(lock);
}

std::vector<CSRRegion> CSRNodeGroup::collectLeafRegionsAndCSRLength(const SharedMutexUniqLock& lock,
    const CSRNodeGroupCheckpointState& csrState) const {
    std::vector<CSRRegion> leafRegions;
    constexpr auto numLeafRegions =
        StorageConfig::NODE_GROUP_SIZE / StorageConfig::CSR_LEAF_REGION_SIZE;
    leafRegions.reserve(numLeafRegions);
    for (auto leafRegionIdx = 0u; leafRegionIdx < numLeafRegions; leafRegionIdx++) {
        CSRRegion region(leafRegionIdx, 0 /*level*/);
        collectRegionChangesAndUpdateHeaderLength(lock, region, csrState);
        leafRegions.push_back(std::move(region));
    }
    return leafRegions;
}

void CSRNodeGroup::redistributeCSRRegions(const CSRNodeGroupCheckpointState& csrState,
    const std::vector<CSRRegion>& leafRegions) {
    DASSERT(std::is_sorted(leafRegions.begin(), leafRegions.end(),
        [](const auto& a, const auto& b) { return a.regionIdx < b.regionIdx; }));
    DASSERT(std::all_of(leafRegions.begin(), leafRegions.end(),
        [](const CSRRegion& region) { return region.level == 0; }));
    UNUSED(leafRegions);
    const auto rightCSROffsetOfRegions =
        csrState.newHeader->populateStartCSROffsetsFromLength(true /* leaveGaps */);
    csrState.newHeader->populateEndCSROffsetFromStartAndLength();
    csrState.newHeader->finalizeCSRRegionEndOffsets(rightCSROffsetOfRegions);
}

// Repacking may move a gap, but no list may change its rows.
[[maybe_unused]] static bool keepsCSRLists(const InMemChunkedCSRHeader& oldHeader,
    const InMemChunkedCSRHeader& newHeader, const CSRRegion& region) {
    for (auto nodeOffset = region.leftNodeOffset; nodeOffset <= region.rightNodeOffset;
         nodeOffset++) {
        const auto length = oldHeader.getCSRLength(nodeOffset);
        if (length != newHeader.getCSRLength(nodeOffset)) {
            return false;
        }
        if (length > 0 &&
            oldHeader.getStartCSROffset(nodeOffset) != newHeader.getStartCSROffset(nodeOffset)) {
            return false;
        }
    }
    return true;
}

void CSRNodeGroup::checkpointColumn(const SharedMutexUniqLock& lock, idx_t columnIdx,
    const CSRNodeGroupCheckpointState& csrState, const std::vector<CSRRegion>& regions) const {
    // csrState.columns and CSRRegion::hasUpdates are positional; the persistent group is indexed
    // by column ID.
    const auto columnID = csrState.columnIDs[columnIdx];
    auto* column = csrState.columns[columnIdx];
    std::vector<ChunkCheckpointState> chunkCheckpointStates;
    chunkCheckpointStates.reserve(regions.size());
    for (auto& region : regions) {
        if (!region.needCheckpointColumn(columnIdx)) {
            // Skip checkpoint for the column if it has no changes in the region. Its rows stay
            // where they are, so the region's lists must not have moved.
            DASSERT(keepsCSRLists(*csrState.oldHeader, *csrState.newHeader, region));
            continue;
        }
        auto regionCheckpointStates =
            checkpointColumnInRegion(lock, columnID, column, csrState, region);
        // If there are no rows to write for the region, we don't aggressively reclaim the space in
        // the region, but keep deleted rows as gaps. This can happen when all rows are deleted
        // within the region.
        for (auto& regionCheckpointState : regionCheckpointStates) {
            chunkCheckpointStates.push_back(std::move(regionCheckpointState));
        }
    }
    persistentChunkGroup->getColumnChunk(columnID).checkpoint(*column,
        std::move(chunkCheckpointStates), csrState.pageAllocator);
}

struct SegmentCursor {
    SegmentCursor(LazySegmentScanner& scanner, offset_t leftCSROffset)
        : scanner(scanner), it(scanner.begin()), curCSROffset(leftCSROffset) {}

    void advance(offset_t n) {
        curCSROffset += n;
        it.advance(n);
    }
    void operator++() { advance(1); }

    LazySegmentScanner& scanner;
    LazySegmentScanner::Iterator it;
    offset_t curCSROffset;
};

struct CheckpointReadCursor {
    CheckpointReadCursor(LazySegmentScanner& scanner, offset_t leftCSROffset)
        : cursor(scanner, leftCSROffset) {}

    void advance(offset_t n) { cursor.advance(n); }
    void operator++() { cursor.operator++(); }
    offset_t getCSROffset() const { return cursor.curCSROffset; }

    std::pair<ColumnChunkData*, offset_t> getDataToRead() {
        if (cursor.it->segmentData == nullptr) {
            cursor.scanner.scanSegmentIfNeeded(cursor.it.segmentIdx);
        }
        return {cursor.it->segmentData.get(), cursor.it.offsetInSegment};
    }

    bool canSkipRead() const { return cursor.it->segmentData == nullptr; }

    template<typename Func>
    void rangeSegments(common::length_t length, Func func) const {
        cursor.scanner.rangeSegments(cursor.it, length, std::move(func));
    }

    SegmentCursor cursor;
};

/**
 * Writes output into multiple "segments"
 * Note that the segments in the output won't necessarily match the segments being read from the
 * column chunk
 * Lazy writes are supported:
 * - when the cursor is advanced and we haven't written to the current position a "gap" is left
 * - if there is currently a gap and we perform a write we start a new segment to be written to
 */
class CheckpointWriteCursor {
public:
    CheckpointWriteCursor(offset_t leftCSROffset, MemoryManager& memoryManager,
        LogicalType& columnType, std::vector<ChunkCheckpointState>& outputSegments)
        : segmentStartOffset(leftCSROffset), curCSROffset(leftCSROffset),
          memoryManager(memoryManager), columnType(columnType), outputSegments(outputSegments) {
        resetOutputChunk();
    }

    void advance(offset_t n) { curCSROffset += n; }
    void operator++() { advance(1); }
    offset_t getCSROffset() const { return curCSROffset; }

    void finalize() {
        if (currentOutputSegment->getNumValues() > 0) {
            appendCurrentSegmentToOutput();
        }
    }

    ColumnChunkData& getCurrentSegmentForWrite(offset_t numValuesToWrite) {
        if (segmentStartOffset + currentOutputSegment->getNumValues() < curCSROffset) {
            startNewSegment();
        }
        if (currentOutputSegment->getNumValues() + numValuesToWrite >
            currentOutputSegment->getCapacity()) {
            currentOutputSegment->resize(
                std::bit_ceil(currentOutputSegment->getNumValues() + numValuesToWrite));
        }
        return *currentOutputSegment;
    }

    void appendToCurrentSegment(ColumnChunkData* data, offset_t srcOffset,
        offset_t numValuesToAppend) {
        getCurrentSegmentForWrite(numValuesToAppend).append(data, srcOffset, numValuesToAppend);
    }

private:
    offset_t getInitChunkCapacity() const { return DEFAULT_VECTOR_CAPACITY; }

    void resetOutputChunk() {
        currentOutputSegment = ColumnChunkFactory::createColumnChunkData(memoryManager,
            columnType.copy(), false, getInitChunkCapacity(), ResidencyState::IN_MEMORY);
    }

    void appendCurrentSegmentToOutput() {
        outputSegments.emplace_back(std::move(currentOutputSegment), segmentStartOffset,
            currentOutputSegment->getNumValues());
    }

    void startNewSegment() {
        if (currentOutputSegment->getNumValues() > 0) {
            appendCurrentSegmentToOutput();
            resetOutputChunk();
        }
        segmentStartOffset = curCSROffset;
    }

    offset_t segmentStartOffset;
    std::unique_ptr<ColumnChunkData> currentOutputSegment;
    offset_t curCSROffset;

    MemoryManager& memoryManager;
    LogicalType& columnType;
    std::vector<ChunkCheckpointState>& outputSegments;
};

static bool canSkipWrite(CheckpointReadCursor& readCursor, CheckpointWriteCursor& writeCursor) {
    return readCursor.getCSROffset() == writeCursor.getCSROffset() && readCursor.canSkipRead();
}

static ChunkState scanCommittedUpdates(const Transaction* transaction, ColumnChunk& persistentChunk,
    Column* column, LazySegmentScanner& scanner, offset_t startCSROffset, offset_t numRowsToScan) {
    ChunkState chunkState;
    persistentChunk.initializeScanState(chunkState, column);
    persistentChunk.scanCommitted<ResidencyState::ON_DISK>(transaction, chunkState, scanner,
        startCSROffset, numRowsToScan);
    return chunkState;
}

static void writeCSRListNoPersistentDeletions(CheckpointReadCursor& readCursor,
    CheckpointWriteCursor& writeCursor, offset_t oldCSRLength) {
    readCursor.rangeSegments(oldCSRLength,
        [&](auto& segmentData, auto offsetInSegment, auto lengthInSegment, auto) {
            if (!canSkipWrite(readCursor, writeCursor)) {
                [[maybe_unused]] auto [readSegmentData, readOffsetInSegment] =
                    readCursor.getDataToRead();
                DASSERT(readSegmentData == segmentData.segmentData.get() &&
                        readOffsetInSegment == offsetInSegment);
                writeCursor.appendToCurrentSegment(segmentData.segmentData.get(), offsetInSegment,
                    lengthInSegment);
            }
            readCursor.advance(lengthInSegment);
            writeCursor.advance(lengthInSegment);
        });
}

static void writeCSRListWithPersistentDeletions(const Transaction* transaction,
    CheckpointReadCursor& readCursor, CheckpointWriteCursor& writeCursor, offset_t oldCSRLength,
    const ChunkedNodeGroup& persistentChunkGroup) {
    // TODO(Guodong): Optimize the for loop away by appending in batch
    for (auto i = 0u; i < oldCSRLength; i++) {
        if (!persistentChunkGroup.isDeleted(transaction, readCursor.getCSROffset())) {
            if (!canSkipWrite(readCursor, writeCursor)) {
                auto [segmentData, offsetInSegment] = readCursor.getDataToRead();
                writeCursor.appendToCurrentSegment(segmentData, offsetInSegment, 1);
            }
            ++writeCursor;
        }
        ++readCursor;
    }
}

static void writeInMemoryCSRInsertion(const Transaction* transaction,
    CheckpointWriteCursor& writeCursor, const ChunkedNodeGroup& chunkedGroup, row_idx_t rowInChunk,
    column_id_t columnID, ChunkState& chunkState) {
    DASSERT(!chunkedGroup.isDeleted(transaction, rowInChunk));
    chunkedGroup.getColumnChunk(columnID).scanCommitted<ResidencyState::IN_MEMORY>(transaction,
        chunkState, writeCursor.getCurrentSegmentForWrite(1), rowInChunk, 1);
    ++writeCursor;
}

static void fillCSRGaps(CheckpointReadCursor& readCursor, CheckpointWriteCursor& writeCursor,
    ColumnChunkData* dummyChunkForNulls, length_t numOldGaps, length_t numGaps) {
    auto numOldGapsRemaining = numOldGaps;
    auto numGapsRemaining = numGaps;
    if (readCursor.getCSROffset() < writeCursor.getCSROffset()) {
        // Try to advance read cursor to write cursor (if num old gaps is large enough)
        const auto numGapsToAdvance =
            std::min(numOldGapsRemaining, writeCursor.getCSROffset() - readCursor.getCSROffset());
        readCursor.advance(numGapsToAdvance);
        numOldGapsRemaining -= numGapsToAdvance;
    }

    // We can skip writes for any new gaps whose CSR offset also corresponds to an old gap
    if (readCursor.getCSROffset() == writeCursor.getCSROffset()) {
        auto numSkippableGaps = std::min(numGapsRemaining, numOldGapsRemaining);
        numGapsRemaining -= numSkippableGaps;
        writeCursor.advance(numSkippableGaps);
    }

    while (numGapsRemaining > 0) {
        const auto numGapsToFill =
            std::min(numGapsRemaining, static_cast<length_t>(DEFAULT_VECTOR_CAPACITY));
        dummyChunkForNulls->setNumValues(numGapsToFill);
        writeCursor.appendToCurrentSegment(dummyChunkForNulls, 0, numGapsToFill);
        writeCursor.advance(numGapsToFill);
        numGapsRemaining -= numGapsToFill;
    }

    readCursor.advance(numOldGapsRemaining);
}

std::vector<ChunkCheckpointState> CSRNodeGroup::checkpointColumnInRegion(
    const SharedMutexUniqLock& lock, column_id_t columnID, Column* column,
    const CSRNodeGroupCheckpointState& csrState, const CSRRegion& region) const {
    const auto* txn = csrState.transaction ? csrState.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    const auto leftCSROffset = csrState.oldHeader->getStartCSROffset(region.leftNodeOffset);
    DASSERT(leftCSROffset == csrState.newHeader->getStartCSROffset(region.leftNodeOffset));
    const auto rightCSROffset = csrState.oldHeader->getEndCSROffset(region.rightNodeOffset);
    const auto numOldRowsInRegion = rightCSROffset - leftCSROffset;

    LazySegmentScanner oldChunkScanner{*csrState.mm, column->getDataType().copy(),
        enableCompression};
    auto chunkState = scanCommittedUpdates(txn, persistentChunkGroup->getColumnChunk(columnID),
        column, oldChunkScanner, leftCSROffset, numOldRowsInRegion);

    const auto dummyChunkForNulls = ColumnChunkFactory::createColumnChunkData(*csrState.mm,
        dataTypes[columnID].copy(), false, DEFAULT_VECTOR_CAPACITY, ResidencyState::IN_MEMORY);
    dummyChunkForNulls->resetToAllNull();

    std::vector<ChunkCheckpointState> ret;

    CheckpointReadCursor readCursor{oldChunkScanner, leftCSROffset};
    CheckpointWriteCursor writeCursor{leftCSROffset, *csrState.mm, column->getDataType(), ret};

    // Copy per csr list from old chunk and merge with new insertions into the newChunkData.
    for (auto nodeOffset = region.leftNodeOffset; nodeOffset <= region.rightNodeOffset;
         nodeOffset++) {
        const auto oldCSRLength = csrState.oldHeader->getCSRLength(nodeOffset);

        DASSERT(csrState.newHeader->getStartCSROffset(nodeOffset) == writeCursor.getCSROffset());
        DASSERT(csrState.oldHeader->getStartCSROffset(nodeOffset) == readCursor.getCSROffset());

        // Copy old csr list with updates into the new chunk.
        if (!region.hasPersistentDeletions) {
            writeCSRListNoPersistentDeletions(readCursor, writeCursor, oldCSRLength);
        } else {
            writeCSRListWithPersistentDeletions(txn, readCursor, writeCursor, oldCSRLength,
                *persistentChunkGroup);
        }
        // Merge in-memory insertions into the new chunk.
        if (csrIndex) {
            auto rows = csrIndex->indices[nodeOffset].getRows();
            // TODO(Guodong): Optimize here. if no deletions and has sequential rows, scan in
            // range.
            for (const auto row : rows) {
                if (row == INVALID_ROW_IDX) {
                    continue;
                }
                auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(row,
                    StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
                const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
                writeInMemoryCSRInsertion(txn, writeCursor, *chunkedGroup, rowInChunk, columnID,
                    chunkState);
            }
        }

        const length_t numGaps = csrState.newHeader->getGapSize(nodeOffset);
        const length_t numOldGaps = csrState.oldHeader->getGapSize(nodeOffset);
        // Gaps should only happen at the end of the CSR region.
        DASSERT(numGaps == 0 || (nodeOffset == region.rightNodeOffset - 1) ||
                (nodeOffset + 1) % StorageConfig::CSR_LEAF_REGION_SIZE == 0);
        fillCSRGaps(readCursor, writeCursor, dummyChunkForNulls.get(), numOldGaps, numGaps);
    }
    writeCursor.finalize();
    DASSERT(readCursor.getCSROffset() - leftCSROffset == numOldRowsInRegion);
    DASSERT(
        writeCursor.getCSROffset() == csrState.newHeader->getEndCSROffset(region.rightNodeOffset));
    // We can't skip writing appends as they need to be flushed to disk
    DASSERT(readCursor.getCSROffset() == writeCursor.getCSROffset() || ret.empty() ||
            ret.back().startRow + ret.back().numRows == writeCursor.getCSROffset());
    return ret;
}

void CSRNodeGroup::checkpointCSRHeaderColumns(const CSRNodeGroupCheckpointState& csrState) const {
    std::vector<ChunkCheckpointState> csrOffsetChunkCheckpointStates;
    const auto numNodes = csrState.newHeader->offset->getNumValues();
    DASSERT(numNodes == csrState.newHeader->length->getNumValues());
    csrOffsetChunkCheckpointStates.push_back(
        ChunkCheckpointState{std::move(csrState.newHeader->offset), 0, numNodes});
    persistentChunkGroup->cast<ChunkedCSRNodeGroup>().getCSRHeader().offset->checkpoint(
        *csrState.csrOffsetColumn, std::move(csrOffsetChunkCheckpointStates),
        csrState.pageAllocator);
    std::vector<ChunkCheckpointState> csrLengthChunkCheckpointStates;
    csrLengthChunkCheckpointStates.push_back(
        ChunkCheckpointState{std::move(csrState.newHeader->length), 0, numNodes});
    persistentChunkGroup->cast<ChunkedCSRNodeGroup>().getCSRHeader().length->checkpoint(
        *csrState.csrLengthColumn, std::move(csrLengthChunkCheckpointStates),
        csrState.pageAllocator);
}

void CSRNodeGroup::collectRegionChangesAndUpdateHeaderLength(const SharedMutexUniqLock& lock,
    CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const {
    collectInMemRegionChangesAndUpdateHeaderLength(lock, region, csrState);
    collectOnDiskRegionChangesAndUpdateHeaderLength(lock, region, csrState);
}

void CSRNodeGroup::collectInMemRegionChangesAndUpdateHeaderLength(const SharedMutexUniqLock& lock,
    CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const {
    const auto* txn = csrState.transaction ? csrState.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    row_idx_t numInsertionsInRegion = 0u;
    if (csrIndex) {
        for (auto nodeOffset = region.leftNodeOffset; nodeOffset <= region.rightNodeOffset;
             nodeOffset++) {
            auto rows = csrIndex->indices[nodeOffset].getRows();
            row_idx_t numInsertedRows = rows.size();
            row_idx_t numInMemDeletionsInCSR = 0;
            for (auto i = 0u; i < rows.size(); i++) {
                const auto row = rows[i];
                auto [chunkIdx, rowInChunk] = StorageUtils::getQuotientRemainder(row,
                    StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
                // A stale CSR index entry (e.g. an INVALID_ROW_IDX sentinel from a
                // prior checkpoint pass) can yield an out-of-range chunk group index.
                // Treat it as already deleted and skip. See LadybugDB/ladybug#611.
                if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
                    csrIndex->indices[nodeOffset].turnToNonSequential();
                    csrIndex->indices[nodeOffset].setInvalid(i);
                    numInMemDeletionsInCSR++;
                    continue;
                }
                const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
                if (chunkedGroup->isDeleted(txn, rowInChunk)) {
                    csrIndex->indices[nodeOffset].turnToNonSequential();
                    csrIndex->indices[nodeOffset].setInvalid(i);
                    numInMemDeletionsInCSR++;
                }
            }
            DASSERT(numInMemDeletionsInCSR <= numInsertedRows);
            numInsertedRows -= numInMemDeletionsInCSR;
            const auto oldLength = csrState.oldHeader->getCSRLength(nodeOffset);
            const auto newLength = oldLength + numInsertedRows;
            csrState.newHeader->length->setValue<length_t>(newLength, nodeOffset);
            numInsertionsInRegion += numInsertedRows;
        }
    }
    region.hasInsertions = numInsertionsInRegion > 0;
    region.sizeChange += static_cast<int64_t>(numInsertionsInRegion);
}

void CSRNodeGroup::collectOnDiskRegionChangesAndUpdateHeaderLength(const SharedMutexUniqLock&,
    CSRRegion& region, const CSRNodeGroupCheckpointState& csrState) const {
    collectPersistentUpdatesInRegion(region, csrState);
    int64_t numDeletionsInRegion = 0u;
    if (persistentChunkGroup) {
        for (auto nodeOffset = region.leftNodeOffset; nodeOffset <= region.rightNodeOffset;
             nodeOffset++) {
            const auto numDeletedRows =
                getNumDeletionsForNodeInPersistentData(nodeOffset, csrState);
            if (numDeletedRows == 0) {
                continue;
            }
            numDeletionsInRegion += numDeletedRows;
            const auto currentLength = csrState.newHeader->getCSRLength(nodeOffset);
            DASSERT(currentLength >= numDeletedRows);
            csrState.newHeader->length->setValue<length_t>(currentLength - numDeletedRows,
                nodeOffset);
        }
    }
    region.hasPersistentDeletions = numDeletionsInRegion > 0;
    region.sizeChange -= numDeletionsInRegion;
}

void CSRNodeGroup::collectPersistentUpdatesInRegion(CSRRegion& region,
    const CSRNodeGroupCheckpointState& csrState) const {
    const auto* txn = csrState.transaction ? csrState.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    const auto leftCSROffset = csrState.oldHeader->getStartCSROffset(region.leftNodeOffset);
    const auto rightCSROffset = csrState.oldHeader->getEndCSROffset(region.rightNodeOffset);
    region.hasUpdates.resize(csrState.columnIDs.size(), false);
    for (auto i = 0u; i < csrState.columnIDs.size(); i++) {
        auto columnID = csrState.columnIDs[i];
        if (persistentChunkGroup->hasAnyUpdates(txn, columnID, leftCSROffset,
                rightCSROffset - leftCSROffset)) {
            region.hasUpdates[i] = true;
        }
    }
}

row_idx_t CSRNodeGroup::getNumDeletionsForNodeInPersistentData(offset_t nodeOffset,
    const CSRNodeGroupCheckpointState& csrState) const {
    const auto* txn = csrState.transaction ? csrState.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    const auto length = csrState.oldHeader->getCSRLength(nodeOffset);
    const auto startRow = csrState.oldHeader->getStartCSROffset(nodeOffset);
    return persistentChunkGroup->getNumDeletions(txn, startRow, length);
}

static DataChunk initScanDataChunk(const CSRNodeGroupCheckpointState& csrState,
    const std::vector<LogicalType>& dataTypes) {
    const auto scanChunkState = std::make_shared<DataChunkState>();
    DataChunk dataChunk(csrState.columnIDs.size(), scanChunkState);
    for (auto i = 0u; i < csrState.columnIDs.size(); i++) {
        const auto columnID = csrState.columnIDs[i];
        DASSERT(columnID < dataTypes.size());
        const auto valueVector =
            std::make_shared<ValueVector>(dataTypes[columnID].copy(), csrState.mm);
        dataChunk.insert(i, valueVector);
    }
    return dataChunk;
}

void CSRNodeGroup::checkpointInMemOnly(const SharedMutexUniqLock& lock,
    NodeGroupCheckpointState& state) {
    const auto* txn = state.transaction ? state.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    auto numRels = 0u;
    for (auto& chunkedGroup : chunkedGroups.getAllGroups(lock)) {
        numRels += chunkedGroup->getNumRows();
    }
    if (numRels == 0) {
        // No tuples are left to publish; release any empty in-memory bookkeeping.
        finalizeCheckpoint(lock);
        return;
    }
    // Construct in-mem csr header chunks.
    auto& csrState = state.cast<CSRNodeGroupCheckpointState>();
    csrState.newHeader = std::make_unique<InMemChunkedCSRHeader>(*state.mm,
        false /*enableCompression*/, StorageConfig::NODE_GROUP_SIZE);
    const auto numNodes = csrIndex->getMaxOffsetWithRels() + 1;
    csrState.newHeader->setNumValues(numNodes);
    populateCSRLengthInMemOnly(lock, numNodes, csrState);
    const auto rightCSROffsetsOfRegions =
        csrState.newHeader->populateStartCSROffsetsFromLength(true /* leaveGap */);
    csrState.newHeader->populateEndCSROffsetFromStartAndLength();
    csrState.newHeader->finalizeCSRRegionEndOffsets(rightCSROffsetsOfRegions);

    // Init scan chunk and scan state.
    const auto numColumnsToCheckpoint = csrState.columnIDs.size();
    auto scanChunk = initScanDataChunk(csrState, dataTypes);
    std::vector<const Column*> columns(numColumnsToCheckpoint);
    for (auto i = 0u; i < numColumnsToCheckpoint; i++) {
        columns[i] = csrState.columns[i];
    }
    std::vector<ValueVector*> outVectors;
    for (auto i = 0u; i < numColumnsToCheckpoint; i++) {
        outVectors.push_back(scanChunk.valueVectors[i].get());
    }
    auto scanState = std::make_unique<TableScanState>(nullptr, outVectors, scanChunk.state);
    scanState->columnIDs = csrState.columnIDs;
    scanState->columns = columns;
    scanState->nodeGroupScanState =
        std::make_unique<CSRNodeGroupScanState>(csrState.columnIDs.size());

    auto dummyChunk = initScanDataChunk(csrState, dataTypes);
    for (auto i = 0u; i < dummyChunk.getNumValueVectors(); i++) {
        dummyChunk.getValueVectorMutable(i).setAllNull();
    }

    // Init data chunks to be appended and flushed.
    auto chunkCapacity = rightCSROffsetsOfRegions.back() + 1;
    std::vector<std::unique_ptr<ColumnChunk>> dataChunksToFlush(numColumnsToCheckpoint);
    for (auto i = 0u; i < numColumnsToCheckpoint; i++) {
        const auto columnID = csrState.columnIDs[i];
        DASSERT(columnID < dataTypes.size());
        dataChunksToFlush[i] = std::make_unique<ColumnChunk>(*state.mm, dataTypes[columnID].copy(),
            chunkCapacity, enableCompression, ResidencyState::IN_MEMORY);
    }

    // Scan tuples from in mem node groups and append to data chunks to flush.
    for (auto offset = 0u; offset < numNodes; offset++) {
        const auto numRows = csrIndex->getNumRows(offset);
        auto rows = csrIndex->indices[offset].getRows();
        auto numRowsTryAppended = 0u;
        while (numRowsTryAppended < numRows) {
            const auto maxNumRowsToAppend =
                std::min(numRows - numRowsTryAppended, DEFAULT_VECTOR_CAPACITY);
            auto numRowsToAppend = 0u;
            for (auto i = 0u; i < maxNumRowsToAppend; i++) {
                const auto row = rows[numRowsTryAppended + i];
                // TODO(Guodong): Should skip deleted rows here.
                if (row == INVALID_ROW_IDX) {
                    continue;
                }
                scanState->rowIdxVector->setValue<row_idx_t>(numRowsToAppend++, row);
            }
            scanChunk.state->getSelVectorUnsafe().setSelSize(numRowsToAppend);
            if (numRowsToAppend > 0) {
                [[maybe_unused]] auto res = lookupMultiple(lock, txn, *scanState);
                for (auto idx = 0u; idx < numColumnsToCheckpoint; idx++) {
                    dataChunksToFlush[idx]->append(scanChunk.valueVectors[idx].get(),
                        scanChunk.state->getSelVector());
                }
            }
            numRowsTryAppended += maxNumRowsToAppend;
        }
        auto gapSize = csrState.newHeader->getGapSize(offset);
        while (gapSize > 0) {
            // Gaps should only happen at the end of the CSR region.
            DASSERT((offset == numNodes - 1) ||
                    (offset + 1) % StorageConfig::CSR_LEAF_REGION_SIZE == 0);
            const auto numGapsToAppend = std::min(gapSize, DEFAULT_VECTOR_CAPACITY);
            DASSERT(dummyChunk.state->getSelVector().isUnfiltered());
            dummyChunk.state->getSelVectorUnsafe().setSelSize(numGapsToAppend);
            for (auto columnID = 0u; columnID < numColumnsToCheckpoint; columnID++) {
                dataChunksToFlush[columnID]->append(dummyChunk.valueVectors[columnID].get(),
                    dummyChunk.state->getSelVector());
            }
            gapSize -= numGapsToAppend;
        }
    }

    // FIXME(bmwinger): this needs segmentation. Maybe this should use (or share code with)
    // checkpointOutOfPlace Flush data chunks to disk.
    for (const auto& chunk : dataChunksToFlush) {
        chunk->flush(csrState.pageAllocator);
    }
    csrState.newHeader->offset->flush(csrState.pageAllocator);
    csrState.newHeader->length->flush(csrState.pageAllocator);
    persistentChunkGroup = std::make_unique<ChunkedCSRNodeGroup>(
        ChunkedCSRHeader(false /*enableCompression*/, std::move(*csrState.newHeader)),
        std::move(dataChunksToFlush), 0);
    // TODO(Guodong): Use `finalizeCheckpoint`.
    chunkedGroups.clear(lock);
    // Set `numRows` back to 0 is to reflect that the in mem part of the node group is empty.
    numRows = 0;
    csrIndex.reset();
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void CSRNodeGroup::populateCSRLengthInMemOnly(const SharedMutexUniqLock& lock, offset_t numNodes,
    const CSRNodeGroupCheckpointState& csrState) {
    const auto* txn = csrState.transaction ? csrState.transaction : &DUMMY_CHECKPOINT_TRANSACTION;
    for (auto offset = 0u; offset < numNodes; offset++) {
        auto rows = csrIndex->indices[offset].getRows();
        const length_t length = rows.size();
        auto lengthAfterDelete = length;
        for (auto i = 0u; i < rows.size(); i++) {
            const auto row = rows[i];
            auto [chunkIdx, rowInChunk] =
                StorageUtils::getQuotientRemainder(row, StorageConfig::CHUNKED_NODE_GROUP_CAPACITY);
            // A stale CSR index entry (e.g. an INVALID_ROW_IDX sentinel from a prior
            // checkpoint pass) can yield an out-of-range chunk group index. Treat it
            // as already deleted. See LadybugDB/ladybug#611.
            if (chunkIdx >= chunkedGroups.getNumGroups(lock)) {
                csrIndex->indices[offset].turnToNonSequential();
                csrIndex->indices[offset].setInvalid(i);
                lengthAfterDelete--;
                continue;
            }
            const auto chunkedGroup = chunkedGroups.getGroup(lock, chunkIdx);
            const auto isDeleted = chunkedGroup->isDeleted(txn, rowInChunk);
            if (isDeleted) {
                csrIndex->indices[offset].turnToNonSequential();
                csrIndex->indices[offset].setInvalid(i);
                lengthAfterDelete--;
            }
        }
        DASSERT(lengthAfterDelete <= length);
        csrState.newHeader->length->setValue<length_t>(lengthAfterDelete, offset);
    }
}

std::vector<CSRRegion> CSRNodeGroup::mergeRegionsToCheckpoint(
    const CSRNodeGroupCheckpointState& csrState, const std::vector<CSRRegion>& leafRegions) {
    DASSERT(std::all_of(leafRegions.begin(), leafRegions.end(),
        [](const CSRRegion& region) { return region.level == 0; }));
    DASSERT(std::is_sorted(leafRegions.begin(), leafRegions.end(),
        [](const CSRRegion& a, const CSRRegion& b) { return a.regionIdx < b.regionIdx; }));
    constexpr auto numLeafRegions =
        StorageConfig::NODE_GROUP_SIZE / StorageConfig::CSR_LEAF_REGION_SIZE;
    DASSERT(leafRegions.size() == numLeafRegions);
    std::vector<CSRRegion> mergedRegions;
    idx_t leafRegionIdx = 0u;
    while (leafRegionIdx < numLeafRegions) {
        auto region = leafRegions[leafRegionIdx];
        if (!region.needCheckpoint()) {
            leafRegionIdx++;
            continue;
        }
        if (!region.hasDeletionsOrInsertions()) {
            // Updates don't change the region's size, so it never needs a wider region, and its
            // lists must keep their rows: checkpointColumn rewrites only its updated columns. A
            // later region that does grow may still absorb it below, with every column rewritten.
            mergedRegions.push_back(region);
            leafRegionIdx++;
            continue;
        }
        while (!isWithinDensityBound(*csrState.oldHeader, leafRegions, region)) {
            region = CSRRegion::upgradeLevel(leafRegions, region);
            if (region.level > DEFAULT_PACKED_CSR_INFO.calibratorTreeHeight) {
                // Hit the top level already. Need to re-distribute.
                return {region};
            }
        }
        // Skip to the next right leaf region of the found region.
        leafRegionIdx = region.getRightLeafRegionIdx() + 1;
        // Loop through found regions and eliminate the ones that are under the realm of the
        // currently found region.
        std::erase_if(mergedRegions, [&](const CSRRegion& r) { return r.isWithin(region); });
        mergedRegions.push_back(region);
    }
    std::sort(mergedRegions.begin(), mergedRegions.end(),
        [](const CSRRegion& a, const CSRRegion& b) {
            return a.getLeftLeafRegionIdx() < b.getLeftLeafRegionIdx();
        });
    return mergedRegions;
}

static double getHighDensity(uint64_t level) {
    DASSERT(level <= CSRNodeGroup::DEFAULT_PACKED_CSR_INFO.calibratorTreeHeight);
    if (level == 0) {
        return StorageConstants::LEAF_HIGH_CSR_DENSITY;
    }
    return StorageConstants::PACKED_CSR_DENSITY +
           CSRNodeGroup::DEFAULT_PACKED_CSR_INFO.highDensityStep *
               static_cast<double>(
                   CSRNodeGroup::DEFAULT_PACKED_CSR_INFO.calibratorTreeHeight - level);
}

bool CSRNodeGroup::isWithinDensityBound(const InMemChunkedCSRHeader& header,
    const std::vector<CSRRegion>& leafRegions, const CSRRegion& region) {
    int64_t oldSize = 0;
    for (auto offset = region.leftNodeOffset; offset <= region.rightNodeOffset; offset++) {
        oldSize += header.getCSRLength(offset);
    }
    int64_t sizeChange = 0;
    const idx_t leftRegionIdx = region.getLeftLeafRegionIdx();
    const idx_t rightRegionIdx = region.getRightLeafRegionIdx();
    for (auto regionIdx = leftRegionIdx; regionIdx <= rightRegionIdx; regionIdx++) {
        sizeChange += leafRegions[regionIdx].sizeChange;
    }
    DASSERT(sizeChange >= 0 || sizeChange < oldSize);
    const auto newSize = oldSize + sizeChange;
    const auto capacity = header.getEndCSROffset(region.rightNodeOffset) -
                          header.getStartCSROffset(region.leftNodeOffset);
    const double ratio = static_cast<double>(newSize) / static_cast<double>(capacity);
    return ratio <= getHighDensity(region.level);
}

void CSRNodeGroup::finalizeCheckpoint(const SharedMutexUniqLock& lock) {
    // Clean up versions and in mem chunked groups.
    if (persistentChunkGroup) {
        persistentChunkGroup->resetNumRowsFromChunks();
        persistentChunkGroup->resetVersionAndUpdateInfo();
    }
    chunkedGroups.clear(lock);
    // Set `numRows` back to 0 is to reflect that the in mem part of the node group is empty.
    numRows = 0;
    csrIndex.reset();
}

} // namespace storage
} // namespace lbug
