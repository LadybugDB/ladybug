#include "storage/table/column_chunk.h"

#include <algorithm>
#include <memory>

#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "common/vector/value_vector.h"
#include "main/client_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/enums/residency_state.h"
#include "storage/page_allocator.h"
#include "storage/table/column.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/column_chunk_scanner.h"
#include "storage/table/combined_chunk_scanner.h"
#include "storage/table/dictionary_chunk.h"
#include "storage/table/list_chunk_data.h"
#include "storage/table/string_chunk_data.h"
#include "storage/table/struct_chunk_data.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::transaction;

namespace lbug {
namespace storage {

void ChunkState::reclaimAllocatedPages(PageAllocator& pageAllocator) const {
    for (auto& state : segmentStates) {
        state.reclaimAllocatedPages(pageAllocator);
    }
}

std::pair<const SegmentState*, common::offset_t> ChunkState::findSegment(
    common::offset_t offsetInChunk) const {
    auto [iter, offsetInSegment] = genericFindSegment(std::span(segmentStates), offsetInChunk);
    if (iter == std::span(segmentStates).end()) {
        return std::make_pair(nullptr, 0);
    }
    return std::make_pair(&*iter, offsetInSegment);
}

ColumnChunk::ColumnChunk(MemoryManager& mm, LogicalType&& dataType, uint64_t capacity,
    bool enableCompression, ResidencyState residencyState, bool initializeToZero)
    : enableCompression{enableCompression} {
    data.push_back(ColumnChunkFactory::createColumnChunkData(mm, std::move(dataType),
        enableCompression, capacity, residencyState, true, initializeToZero));
    DASSERT(residencyState != ResidencyState::ON_DISK);
}

ColumnChunk::ColumnChunk(MemoryManager& mm, LogicalType&& dataType, bool enableCompression,
    ColumnChunkMetadata metadata)
    : enableCompression{enableCompression} {
    data.push_back(ColumnChunkFactory::createColumnChunkData(mm, std::move(dataType),
        enableCompression, metadata, true, true));
}

ColumnChunk::ColumnChunk(bool enableCompression, std::unique_ptr<ColumnChunkData> data)
    : enableCompression{enableCompression}, data{} {
    this->data.push_back(std::move(data));
}
ColumnChunk::ColumnChunk(bool enableCompression,
    std::vector<std::unique_ptr<ColumnChunkData>> segments)
    : enableCompression{enableCompression}, data{std::move(segments)} {}

void ColumnChunk::initializeScanState(ChunkState& state, const Column* column) const {
    state.column = column;
    state.segmentStates.resize(data.size());
    for (size_t i = 0; i < data.size(); i++) {
        data[i]->initializeScanState(state.segmentStates[i], column);
    }
}

void ColumnChunk::scan(const Transaction* transaction, const ChunkState& state, ValueVector& output,
    offset_t offsetInChunk, length_t length) const {
    // Check if there is deletions or insertions. If so, update selVector based on transaction.
    switch (getResidencyState()) {
    case ResidencyState::IN_MEMORY: {
        rangeSegments(offsetInChunk, length,
            [&](auto& segment, auto offsetInSegment, auto lengthInSegment, auto dstOffset) {
                segment->scan(output, offsetInSegment, lengthInSegment, dstOffset);
            });
    } break;
    case ResidencyState::ON_DISK: {
        state.column->scan(state, offsetInChunk, length, &output, 0);
    } break;
    default: {
        UNREACHABLE_CODE;
    }
    }
    updateInfo->scan(transaction, output, offsetInChunk, length);
}

static void scanPersistentSegments(ChunkState& chunkState, ColumnChunkScanner& output,
    common::offset_t startRow, common::offset_t numRows) {
    [[maybe_unused]] const auto numValuesBefore = output.getNumValues();
    [[maybe_unused]] uint64_t numValuesScanned = chunkState.rangeSegments(startRow, numRows,
        [&](auto& segmentState, auto offsetInSegment, auto lengthInSegment, auto) {
            output.scanSegment(offsetInSegment, lengthInSegment,
                [&chunkState, &segmentState](ColumnChunkData& outputChunk, offset_t offsetInSegment,
                    offset_t lengthInSegment) {
                    chunkState.column->scanSegment(segmentState, &outputChunk, offsetInSegment,
                        lengthInSegment);
                });
        });
    DASSERT(output.getNumValues() == numValuesBefore + numValuesScanned);
}

void ColumnChunk::scanInMemSegments(ColumnChunkScanner& output, common::offset_t startRow,
    common::offset_t numRows) const {
    rangeSegments(startRow, numRows,
        [&](auto& segment, auto offsetInSegment, auto lengthInSegment, auto) {
            output.scanSegment(offsetInSegment, lengthInSegment,
                [&segment](ColumnChunkData& outputChunk, offset_t offsetInSegment,
                    offset_t lengthInSegment) {
                    outputChunk.append(segment.get(), offsetInSegment, lengthInSegment);
                });
        });
}

template<ResidencyState SCAN_RESIDENCY_STATE>
void ColumnChunk::scanCommitted(const Transaction* transaction, ChunkState& chunkState,
    ColumnChunkScanner& output, row_idx_t startRow, row_idx_t numRows) const {
    auto numValuesInChunk = getNumValues();
    if (numRows == INVALID_ROW_IDX || startRow + numRows > numValuesInChunk) {
        numRows = numValuesInChunk - startRow;
    }
    if (numRows == 0 || startRow >= numValuesInChunk) {
        return;
    }
    const auto residencyState = getResidencyState();
    if (SCAN_RESIDENCY_STATE == residencyState) {
        if constexpr (SCAN_RESIDENCY_STATE == ResidencyState::ON_DISK) {
            scanPersistentSegments(chunkState, output, startRow, numRows);
        } else {
            static_assert(SCAN_RESIDENCY_STATE == ResidencyState::IN_MEMORY);
            scanInMemSegments(output, startRow, numRows);
        }
        output.applyCommittedUpdates(*updateInfo, transaction, startRow, numRows);
    }
}

template void ColumnChunk::scanCommitted<ResidencyState::ON_DISK>(const Transaction* transaction,
    ChunkState& chunkState, ColumnChunkScanner& output, row_idx_t startRow,
    row_idx_t numRows) const;
template void ColumnChunk::scanCommitted<ResidencyState::IN_MEMORY>(const Transaction* transaction,
    ChunkState& chunkState, ColumnChunkScanner& output, row_idx_t startRow,
    row_idx_t numRows) const;

template<ResidencyState SCAN_RESIDENCY_STATE>
void ColumnChunk::scanCommitted(const Transaction* transaction, ChunkState& chunkState,
    ColumnChunkData& output, row_idx_t startRow, row_idx_t numRows) const {
    CombinedChunkScanner scanner{output};
    scanCommitted<SCAN_RESIDENCY_STATE>(transaction, chunkState, scanner, startRow, numRows);
}

template void ColumnChunk::scanCommitted<ResidencyState::ON_DISK>(const Transaction* transaction,
    ChunkState& chunkState, ColumnChunkData& output, row_idx_t startRow, row_idx_t numRows) const;
template void ColumnChunk::scanCommitted<ResidencyState::IN_MEMORY>(const Transaction* transaction,
    ChunkState& chunkState, ColumnChunkData& output, row_idx_t startRow, row_idx_t numRows) const;

bool ColumnChunk::hasUpdates(const Transaction* transaction, row_idx_t startRow,
    length_t numRows) const {
    return updateInfo->hasUpdates(transaction, startRow, numRows);
}

void ColumnChunk::lookup(const Transaction* transaction, const ChunkState& state,
    offset_t rowInChunk, ValueVector& output, sel_t posInOutputVector) const {
    switch (getResidencyState()) {
    case ResidencyState::IN_MEMORY: {
        rangeSegments(rowInChunk, 1, [&](auto& segment, auto offsetInSegment, auto, auto) {
            segment->lookup(offsetInSegment, output, posInOutputVector);
        });
    } break;
    case ResidencyState::ON_DISK: {
        state.column->lookupValue(state, rowInChunk, &output, posInOutputVector);
    } break;
    }
    updateInfo->lookup(transaction, rowInChunk, output, posInOutputVector);
}

void ColumnChunk::update(const Transaction* transaction, offset_t offsetInChunk,
    const ValueVector& values, const VersionRecordHandler* versionRecordHandler) {
    if (transaction->getType() == TransactionType::DUMMY) {
        rangeSegments(offsetInChunk, 1, [&](auto& segment, auto offsetInSegment, auto, auto) {
            segment->write(&values, values.state->getSelVector().getSelectedPositions()[0],
                offsetInSegment);
        });
        return;
    }

    const auto vectorIdx = offsetInChunk / DEFAULT_VECTOR_CAPACITY;
    const auto rowIdxInVector = offsetInChunk % DEFAULT_VECTOR_CAPACITY;
    auto& vectorUpdateInfo = updateInfo->update(data.front()->getMemoryManager(), transaction,
        vectorIdx, rowIdxInVector, values);
    transaction->pushVectorUpdateInfo(*updateInfo, vectorIdx, vectorUpdateInfo,
        transaction->getID(), versionRecordHandler);
}

MergedColumnChunkStats ColumnChunk::getMergedColumnChunkStats() const {
    DASSERT(!updateInfo->isSet());
    auto baseStats = MergedColumnChunkStats{ColumnChunkStats{}, true, true};
    for (auto& segment : data) {
        // TODO: Replace with a function that modifies the existing stats in-place?
        auto segmentStats = segment->getMergedColumnChunkStats();
        baseStats.merge(segmentStats, segment->getDataType().getPhysicalType());
    }
    return baseStats;
}

void ColumnChunk::serialize(Serializer& serializer) const {
    serializer.writeDebuggingInfo("enable_compression");
    serializer.write<bool>(enableCompression);
    serializer.write<uint64_t>(data.size());
    for (auto& segment : data) {
        segment->serialize(serializer);
    }
}

std::unique_ptr<ColumnChunk> ColumnChunk::deserialize(MemoryManager& mm, Deserializer& deSer) {
    std::string key;
    bool enableCompression = false;
    deSer.validateDebuggingInfo(key, "enable_compression");
    deSer.deserializeValue<bool>(enableCompression);
    uint64_t numSegments = 0;
    deSer.deserializeValue(numSegments);
    std::vector<std::unique_ptr<ColumnChunkData>> segments;
    for (uint64_t i = 0; i < numSegments; i++) {
        segments.push_back(ColumnChunkData::deserialize(mm, deSer));
    }
    return std::make_unique<ColumnChunk>(enableCompression, std::move(segments));
}

row_idx_t ColumnChunk::getNumUpdatedRows(const Transaction* transaction) const {
    return updateInfo->getNumUpdatedRows(transaction);
}

void ColumnChunk::reclaimStorage(PageAllocator& pageAllocator) const {
    for (const auto& segment : data) {
        segment->reclaimStorage(pageAllocator);
    }
}

void ColumnChunk::append(common::ValueVector* vector, const common::SelectionView& selView) {
    data.back()->append(vector, selView);
}

void ColumnChunk::append(const ColumnChunk* other, common::offset_t startPosInOtherChunk,
    uint32_t numValuesToAppend) {
    for (auto& otherSegment : other->data) {
        if (numValuesToAppend == 0) {
            return;
        }
        if (otherSegment->getNumValues() < startPosInOtherChunk) {
            startPosInOtherChunk -= otherSegment->getNumValues();
        } else {
            auto numValuesToAppendInSegment =
                std::min(otherSegment->getNumValues(), uint64_t{numValuesToAppend});
            append(otherSegment.get(), startPosInOtherChunk, numValuesToAppendInSegment);
            numValuesToAppend -= numValuesToAppendInSegment;
            startPosInOtherChunk = 0;
        }
    }
}

void ColumnChunk::append(const ColumnChunkData* other, common::offset_t startPosInOtherChunk,
    uint32_t numValuesToAppend) {
    data.back()->append(other, startPosInOtherChunk, numValuesToAppend);
}

void ColumnChunk::write(Column& column, ChunkState& state, offset_t dstOffset,
    const ColumnChunkData& dataToWrite, offset_t srcOffset, common::length_t numValues) {
    auto segment = data.begin();
    auto offsetInSegment = dstOffset;
    while (segment->get()->getNumValues() < offsetInSegment) {
        offsetInSegment -= segment->get()->getNumValues();
        segment++;
    }
    while (numValues > 0) {
        auto numValuesToWriteInSegment =
            std::min(numValues, segment->get()->getNumValues()) - offsetInSegment;
        column.write(*segment->get(), state, offsetInSegment, dataToWrite, srcOffset,
            numValuesToWriteInSegment);
        offsetInSegment = 0;
        numValues -= numValuesToWriteInSegment;
        srcOffset += numValuesToWriteInSegment;
    }
}

namespace {
constexpr uint64_t kSegmentBytesPageSize = static_cast<uint64_t>(common::LBUG_PAGE_SIZE);

uint64_t sumOnDiskChunkPages(const ColumnChunkData& chunk) {
    uint64_t pages = chunk.getMetadata().getNumPages();
    if (chunk.getNullData() != nullptr) {
        pages += chunk.getNullData()->getMetadata().getNumPages();
    }
    switch (chunk.getDataType().getPhysicalType()) {
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON: {
        const auto& strChunk = chunk.cast<StringChunkData>();
        pages += strChunk.getIndexColumnChunk()->getMetadata().getNumPages();
        pages += strChunk.getDictionaryChunk().getOffsetChunk()->getMetadata().getNumPages();
        pages += strChunk.getDictionaryChunk().getStringDataChunk()->getMetadata().getNumPages();
        break;
    }
    case PhysicalTypeID::ARRAY:
    case PhysicalTypeID::LIST: {
        const auto& listChunk = chunk.cast<ListChunkData>();
        pages += sumOnDiskChunkPages(*listChunk.getSizeColumnChunk());
        pages += sumOnDiskChunkPages(*listChunk.getOffsetColumnChunk());
        pages += sumOnDiskChunkPages(*listChunk.getDataColumnChunk());
        break;
    }
    case PhysicalTypeID::STRUCT: {
        const auto& structChunk = chunk.cast<StructChunkData>();
        for (common::idx_t i = 0; i < structChunk.getNumChildren(); i++) {
            pages += sumOnDiskChunkPages(structChunk.getChild(i));
        }
        break;
    }
    default:
        break;
    }
    return pages;
}
} // namespace

uint64_t GetOnDiskSegmentBytes(const ColumnChunkData& chunk) {
    return sumOnDiskChunkPages(chunk) * kSegmentBytesPageSize;
}

void ColumnChunk::checkpoint(Column& column,
    std::vector<ChunkCheckpointState>&& chunkCheckpointStates, PageAllocator& pageAllocator) {
    // Fast path: pure appends beyond existing data (no overwrites/updates) whose
    // rewrite would exceed kCheckpointExactRewriteMaxBytes. Appends the inserts as
    // new ON_DISK segments (split to the max segment size) instead of rewriting the
    // whole last segment out of place (which needs pool memory proportional to one
    // node group's data). Smaller appends fall through to the legacy exact path
    // below (in-place updates through the shadow file, merged segments), preserving
    // shadow-page and segmentation behavior bit-for-bit (gh-1678).
    if (!chunkCheckpointStates.empty() && !data.empty()) {
        offset_t totalPersistent = 0;
        for (auto& seg : data) {
            totalPersistent += seg->getNumValues();
        }
        bool pureAppend = true;
        for (auto& s : chunkCheckpointStates) {
            if (s.startRow < totalPersistent ||
                s.chunkData->getResidencyState() != ResidencyState::IN_MEMORY ||
                s.numRows != s.chunkData->getNumValues()) {
                pureAppend = false;
                break;
            }
        }
        if (pureAppend) {
            std::sort(chunkCheckpointStates.begin(), chunkCheckpointStates.end(),
                [](const ChunkCheckpointState& a, const ChunkCheckpointState& b) {
                    return a.startRow < b.startRow;
                });
            offset_t expected = totalPersistent;
            for (auto& s : chunkCheckpointStates) {
                if (s.startRow != expected) {
                    pureAppend = false;
                    break;
                }
                expected += s.numRows;
            }
        }
        if (pureAppend) {
            uint64_t rewriteBytes = GetOnDiskSegmentBytes(*data.back());
            for (auto& s : chunkCheckpointStates) {
                rewriteBytes += s.chunkData->getEstimatedMemoryUsage();
            }
            pureAppend = rewriteBytes > kCheckpointExactRewriteMaxBytes;
        }
        if (pureAppend) {
            // Collect locally first for atomicity: on injected page-alloc failure
            // (gh-1051 style recovery test), flushed pieces stay in newSegments
            // (local, reclaimed on unwind) and persistent `data` is untouched,
            // so reads stay correct and retry succeeds.
            std::vector<std::unique_ptr<ColumnChunkData>> newSegments;
            try {
                for (auto& s : chunkCheckpointStates) {
                    if (s.numRows == 0) {
                        continue;
                    }
                    auto& chunk = *s.chunkData;
                    chunk.finalize();
                    if (chunk.shouldSplit()) {
                        auto pieces = chunk.split(true /*targetMaxSize*/);
                        // Free the merged copy now; the pieces hold all rows.
                        s.chunkData.reset();
                        for (auto& piece : pieces) {
                            piece->finalize();
                            newSegments.push_back(Column::flushChunkData(*piece, pageAllocator));
                            piece.reset();
                        }
                    } else {
                        newSegments.push_back(Column::flushChunkData(chunk, pageAllocator));
                        s.chunkData.reset();
                    }
                }
            } catch (...) {
                for (auto& seg : newSegments) {
                    seg->reclaimStorage(pageAllocator);
                }
                throw;
            }
            data.reserve(data.size() + newSegments.size());
            for (auto& seg : newSegments) {
                data.push_back(std::move(seg));
            }
            return;
        }
    }
    offset_t segmentStart = 0;
    for (size_t i = 0; i < data.size(); i++) {
        std::vector<SegmentCheckpointState> segmentCheckpointStates;
        auto& segment = data[i];
        DASSERT(segment->getResidencyState() == ResidencyState::ON_DISK);
        for (auto& state : chunkCheckpointStates) {
            const bool isLastSegment = (i == data.size() - 1);
            if (state.startRow + state.numRows > segmentStart &&
                (isLastSegment || state.startRow < segmentStart + segment->getNumValues())) {
                const auto startOffset = std::max(state.startRow, segmentStart);
                // Generally, we only want to checkpoint the overlapping parts of the old segment
                // and the new chunk. This is to prevent having duplicate segments. However, for the
                // last old segment we allow extending it to account for any insertions we have made
                // in the current checkpoint.
                const auto endOffset = isLastSegment ? state.startRow + state.numRows :
                                                       std::min(state.startRow + state.numRows,
                                                           segmentStart + segment->getNumValues());

                const auto startOffsetInSegment = startOffset - segmentStart;
                const auto startRowInChunk = startOffset - state.startRow;
                segmentCheckpointStates.push_back({*state.chunkData, startRowInChunk,
                    startOffsetInSegment, endOffset - startOffset});
            }
        }
        auto segmentEnd = segmentStart + segment->getNumValues();
        // If the segment was rewritten out of place (and possibly split) during checkpointing we
        // need to replace it with the new segments in the ColumnChunk
        auto newSegments = column.checkpointSegment(
            ColumnCheckpointState(*segment, std::move(segmentCheckpointStates)), pageAllocator);
        if (!newSegments.empty()) {
            auto oldSize = data.size();
            data.resize(data.size() - 1 + newSegments.size());
            std::move_backward(data.begin() + i, data.begin() + oldSize, data.end());
            for (size_t j = 0; j < newSegments.size(); j++) {
                data[i + j] = std::move(newSegments[j]);
            }
            // We want to increment by a total of newSegments.size() but we increment i at the end
            // of each loop body
            i += newSegments.size() - 1;
        }
        segmentStart = segmentEnd;
    }
}

void ColumnChunk::readBaseValue(row_idx_t rowInChunk, ColumnChunkData& out,
    row_idx_t outPos) const {
    DASSERT(getResidencyState() == ResidencyState::IN_MEMORY);
    std::span<const std::unique_ptr<ColumnChunkData>> segments{data};
    auto [segment, offsetInSegment] = genericFindSegment(segments, rowInChunk);
    DASSERT(segment != segments.end());
    out.write(segment->get(), offsetInSegment, outPos, 1);
}

std::vector<VectorRetentionPlan> ColumnChunk::planUpdateRetention(transaction_t horizon) const {
    return updateInfo->planRetention(horizon);
}

bool ColumnChunk::hasRetainedUpdates(transaction_t horizon) const {
    return UpdateInfo::plansHaveKeptNodes(updateInfo->planRetention(horizon));
}

void ColumnChunk::applyUpdateRetention(UpdateRetentionCapture&& capture) {
    const bool exclusive = updateInfo.use_count() == 1;
    updateInfo->dropUnretainedNodes(capture.plans, exclusive);
    auto& mm = data.front()->getMemoryManager();
    for (auto i = 0u; i < capture.plans.size(); i++) {
        const auto& plan = capture.plans[i];
        if (!plan.hasKept() || capture.baseStaging[i] == nullptr) {
            continue;
        }
        const auto synthetic = plan.keptRows & ~plan.belowRows;
        if (synthetic.none()) {
            continue;
        }
        // Spliced below the kept nodes (never prepended): a prepended base node
        // would shadow newer updates for readers past their commit timestamps. The
        // row copy itself runs under the chain lock inside stageRetainedRow.
        updateInfo->insertRetainedBaseNode(mm, getDataType().copy(), plan.vectorIdx,
            capture.horizon);
        for (auto r = 0u; r < DEFAULT_VECTOR_CAPACITY; r++) {
            if (!synthetic.test(r)) {
                continue;
            }
            updateInfo->stageRetainedRow(mm, getDataType().copy(), plan.vectorIdx, capture.horizon,
                r, *capture.baseStaging[i], r);
        }
    }
}

bool ColumnChunk::vacuumInMemoryUpdates(transaction_t horizon) {
    if (getResidencyState() != ResidencyState::IN_MEMORY) {
        return false;
    }
    if (updateInfo.use_count() != 1) {
        return false;
    }
    if (!updateInfo->isSet()) {
        return false;
    }
    auto writeRow = [this](idx_t vectorIdx, sel_t rowInVector, const VectorUpdateInfo* srcNode,
                        idx_t srcPos) {
        const auto baseRow =
            static_cast<row_idx_t>(vectorIdx) * DEFAULT_VECTOR_CAPACITY + rowInVector;
        std::span<std::unique_ptr<ColumnChunkData>> segments{data};
        auto [segment, offsetInSegment] = genericFindSegment(segments, baseRow);
        DASSERT(segment != segments.end());
        (*segment)->write(srcNode->data.get(), srcPos, offsetInSegment, 1);
    };
    return updateInfo->vacuumCommitted(horizon, writeRow);
}

void ColumnChunk::transplantRetainedUpdates(const ColumnChunk& src, row_idx_t rowDelta,
    transaction_t horizon) {
    if (!src.updateInfo->isSet()) {
        return;
    }
    const auto plans = src.updateInfo->planRetention(horizon);
    if (!UpdateInfo::plansHaveKeptNodes(plans)) {
        return;
    }
    auto& mm = data.front()->getMemoryManager();
    // Staging is created lazily inside the synthetic branch below: instantiating it
    // unconditionally would also instantiate column types that never stage anything.
    std::unique_ptr<ColumnChunkData> staging;
    auto copyNodeRows = [&](const VectorUpdateInfo* node, idx_t srcVectorIdx) {
        for (auto i = 0u; i < node->numRowsUpdated; i++) {
            const auto srcRow = srcVectorIdx * DEFAULT_VECTOR_CAPACITY + node->rowsInVector[i];
            const auto tgtRow = srcRow + rowDelta;
            updateInfo->stageRetainedRow(mm, getDataType().copy(), tgtRow / DEFAULT_VECTOR_CAPACITY,
                node->version, tgtRow % DEFAULT_VECTOR_CAPACITY, *node->data, i);
        }
    };
    for (const auto& plan : plans) {
        if (!plan.hasKept()) {
            continue;
        }
        // Oldest-first so each staged node lands above the previous one: the retained
        // below-horizon node first, then the synthetic horizon base (via the splicing
        // insert, never a prepend), then the kept nodes oldest-first.
        if (plan.newestBelow != nullptr) {
            copyNodeRows(plan.newestBelow, plan.vectorIdx);
        }
        auto synthetic = plan.keptRows & ~plan.belowRows;
        // Rows whose kept update sits exactly at the horizon need no synthetic base: the
        // kept copy itself is visible to every reader the horizon retains (startTS >=
        // horizon). Staging a horizon-versioned base for them would collide with the kept
        // copy below (same version slot) and suppress the real update.
        for (const auto* kept : plan.kept) {
            if (kept->version == horizon) {
                for (auto i = 0u; i < kept->numRowsUpdated; i++) {
                    synthetic.reset(kept->rowsInVector[i]);
                }
            }
        }
        if (!synthetic.none()) {
            // Synthetic rows may fan out across target vectors when rowDelta misaligns
            // them; resolve the target vector per row.
            for (auto r = 0u; r < DEFAULT_VECTOR_CAPACITY; r++) {
                if (!synthetic.test(r)) {
                    continue;
                }
                const auto srcRow = plan.vectorIdx * DEFAULT_VECTOR_CAPACITY + r;
                const auto tgtRow = srcRow + rowDelta;
                const auto tgtVec = tgtRow / DEFAULT_VECTOR_CAPACITY;
                const auto tgtRowInVec = tgtRow % DEFAULT_VECTOR_CAPACITY;
                // Pre-staged below the kept copies that follow (never prepended over them).
                updateInfo->insertRetainedBaseNode(mm, getDataType().copy(), tgtVec, horizon);
                if (!staging) {
                    // Word-sized null mask: single-row capacities leave the mask
                    // narrower than the word the null copy asserts on.
                    staging = ColumnChunkFactory::createColumnChunkData(mm, getDataType().copy(),
                        false /*enableCompression*/, DEFAULT_VECTOR_CAPACITY,
                        ResidencyState::IN_MEMORY);
                }
                src.readBaseValue(srcRow, *staging, 0);
                updateInfo->stageRetainedRow(mm, getDataType().copy(), tgtVec, horizon, tgtRowInVec,
                    *staging, 0);
            }
        }
        for (auto k = plan.kept.size(); k > 0; k--) {
            copyNodeRows(plan.kept[k - 1], plan.vectorIdx);
        }
    }
}
} // namespace storage
} // namespace lbug
