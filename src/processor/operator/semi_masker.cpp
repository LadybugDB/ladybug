#include "processor/operator/semi_masker.h"

#include "common/bitmap_mask.h"
#include "common/constants.h"
#include "common/roaring_mask.h"
#include "processor/execution_context.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace processor {

// A BitmapSemiMask takes nodes from several threads at once, so the masker fills one per table
// and hands its bits to the table's masks when it merges. SemiMaskUtil::createMask picks the
// class by the same test, which the casts to it rely on.
static bool isSharedByThreads(const SemiMask* mask) {
    return BitmapSemiMask::fits(mask->getMaxOffset());
}

SemiMask* SemiMaskerSharedState::getSharedMask(table_id_t tableID) {
    auto& mask = sharedMasks[tableID];
    if (mask == nullptr) {
        mask = SemiMaskUtil::createMask(masksPerTable.at(tableID).front()->getMaxOffset());
    }
    return mask.get();
}

SemiMaskerLocalState* SemiMaskerSharedState::appendLocalState() {
    auto localInfo = std::make_unique<SemiMaskerLocalState>();
    bool isSingle = masksPerTable.size() == 1;
    std::unique_lock lock{mtx};
    for (const auto& [tableID, vector] : masksPerTable) {
        auto& mask = vector.front();
        auto it = isSharedByThreads(mask) ?
                      localInfo->masksPerTable.try_emplace(tableID, getSharedMask(tableID)).first :
                      localInfo->masksPerTable
                          .try_emplace(tableID, SemiMaskUtil::createMask(mask->getMaxOffset()))
                          .first;
        if (isSingle) {
            localInfo->singleTableRef = &it->second;
            it->second.reserve();
        }
    }
    localInfos.push_back(std::move(localInfo));
    return localInfos[localInfos.size() - 1].get();
}

void SemiMaskerSharedState::mergeToGlobal() {
    // The masker's finalize calls this once every thread has stopped adding to its local state.
    for (const auto& localInfo : localInfos) {
        localInfo->flush();
    }
    for (const auto& [tableID, globalVector] : masksPerTable) {
        if (isSharedByThreads(globalVector.front())) {
            const auto sharedMask = static_cast<BitmapSemiMask*>(getSharedMask(tableID));
            for (const auto& item : globalVector) {
                static_cast<BitmapSemiMask*>(item)->shareBitsOf(*sharedMask);
            }
            continue;
        }
        if (globalVector.front()->getMaxOffset() > std::numeric_limits<uint32_t>::max()) {
            std::vector<roaring::Roaring64Map*> masks;
            for (const auto& localInfo : localInfos) {
                const auto mask = localInfo->masksPerTable.at(tableID).mask;
                auto mask64 = static_cast<Roaring64BitmapSemiMask*>(mask);
                if (!mask64->roaring->isEmpty()) {
                    masks.push_back(mask64->roaring.get());
                }
            }
            auto mergedMask = std::make_shared<roaring::Roaring64Map>(
                roaring::Roaring64Map::fastunion(masks.size(),
                    const_cast<const roaring::Roaring64Map**>(masks.data())));
            for (const auto& item : globalVector) {
                auto mask64 = static_cast<Roaring64BitmapSemiMask*>(item);
                mask64->roaring = mergedMask;
            }
        } else {
            std::vector<roaring::Roaring*> masks;
            std::vector<roaring::Roaring64Map*> overflowMasks;
            for (const auto& localInfo : localInfos) {
                const auto mask = localInfo->masksPerTable.at(tableID).mask;
                auto mask32 = static_cast<Roaring32BitmapSemiMask*>(mask);
                if (!mask32->roaring->isEmpty()) {
                    masks.push_back(mask32->roaring.get());
                }
                if (mask32->overflowRoaring != nullptr && !mask32->overflowRoaring->isEmpty()) {
                    overflowMasks.push_back(mask32->overflowRoaring.get());
                }
            }
            auto mergedMask = std::make_shared<roaring::Roaring>(roaring::Roaring::fastunion(
                masks.size(), const_cast<const roaring::Roaring**>(masks.data())));
            std::shared_ptr<roaring::Roaring64Map> mergedOverflow;
            if (!overflowMasks.empty()) {
                mergedOverflow = std::make_shared<roaring::Roaring64Map>(
                    roaring::Roaring64Map::fastunion(overflowMasks.size(),
                        const_cast<const roaring::Roaring64Map**>(overflowMasks.data())));
            }
            for (const auto& item : globalVector) {
                auto mask32 = static_cast<Roaring32BitmapSemiMask*>(item);
                mask32->roaring = mergedMask;
                mask32->overflowRoaring = mergedOverflow;
            }
        }
    }
}

std::string SemiMaskerPrintInfo::toString() const {
    std::string result = "Operators: ";
    for (const auto& op : operatorNames) {
        result += op;
        if (&op != &operatorNames.back()) {
            result += ", ";
        }
    }
    return result;
}

void BaseSemiMasker::initLocalStateInternal(ResultSet* resultSet, ExecutionContext*) {
    keyVector = resultSet->getValueVector(keyPos).get();
    localState = sharedState->appendLocalState();
}

void BaseSemiMasker::finalizeInternal(ExecutionContext* /*context*/) {
    sharedState->mergeToGlobal();
}

bool SingleTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = keyVector->state->getSelVector();
    for (auto i = 0u; i < selVector.getSelSize(); i++) {
        auto pos = selVector[i];
        auto nodeID = keyVector->getValue<nodeID_t>(pos);
        localState->maskSingleTable(nodeID.offset);
    }
    metrics->numOutputTuple.increase(selVector.getSelSize());
    return true;
}

bool MultiTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = keyVector->state->getSelVector();
    for (auto i = 0u; i < selVector.getSelSize(); i++) {
        auto pos = selVector[i];
        auto nodeID = keyVector->getValue<nodeID_t>(pos);
        localState->maskMultiTable(nodeID);
    }
    metrics->numOutputTuple.increase(selVector.getSelSize());
    return true;
}

void NodeIDsSemiMask::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    BaseSemiMasker::initLocalStateInternal(resultSet, context);
    srcNodeIDVector = resultSet->getValueVector(srcNodeIDPos).get();
    dstNodeIDVector = resultSet->getValueVector(dstNodeIDPos).get();
}

bool NodeIDsSingleTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = keyVector->state->getSelVector();
    DASSERT(keyVector->state == srcNodeIDVector->state);
    DASSERT(keyVector->state == dstNodeIDVector->state);
    auto keyDataVector = ListVector::getDataVector(keyVector);
    for (auto i = 0u; i < selVector.getSelSize(); ++i) {
        auto pos = selVector[i];
        localState->maskSingleTable(srcNodeIDVector->getValue<nodeID_t>(pos).offset);
        localState->maskSingleTable(dstNodeIDVector->getValue<nodeID_t>(pos).offset);
        auto [offset, size] = keyVector->getValue<list_entry_t>(pos);
        for (auto j = 0u; j < size; ++j) {
            localState->maskSingleTable(keyDataVector->getValue<nodeID_t>(offset + j).offset);
        }
    }
    return true;
}

bool NodeIDsMultipleTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = keyVector->state->getSelVector();
    DASSERT(keyVector->state == srcNodeIDVector->state);
    DASSERT(keyVector->state == dstNodeIDVector->state);
    auto keyDataVector = ListVector::getDataVector(keyVector);
    for (auto i = 0u; i < selVector.getSelSize(); ++i) {
        auto pos = selVector[i];
        localState->maskMultiTable(srcNodeIDVector->getValue<nodeID_t>(pos));
        localState->maskMultiTable(dstNodeIDVector->getValue<nodeID_t>(pos));
        auto [offset, size] = keyVector->getValue<list_entry_t>(pos);
        for (auto j = 0u; j < size; ++j) {
            localState->maskMultiTable(keyDataVector->getValue<nodeID_t>(offset + j));
        }
    }
    return true;
}

void PathSemiMasker::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    BaseSemiMasker::initLocalStateInternal(resultSet, context);
    auto pathRelsFieldIdx = StructType::getFieldIdx(keyVector->dataType, InternalKeyword::RELS);
    pathRelsVector = StructVector::getFieldVector(keyVector, pathRelsFieldIdx).get();
    auto pathRelsDataVector = ListVector::getDataVector(pathRelsVector);
    auto pathRelsSrcIDFieldIdx =
        StructType::getFieldIdx(pathRelsDataVector->dataType, InternalKeyword::SRC);
    pathRelsSrcIDDataVector =
        StructVector::getFieldVector(pathRelsDataVector, pathRelsSrcIDFieldIdx).get();
    auto pathRelsDstIDFieldIdx =
        StructType::getFieldIdx(pathRelsDataVector->dataType, InternalKeyword::DST);
    pathRelsDstIDDataVector =
        StructVector::getFieldVector(pathRelsDataVector, pathRelsDstIDFieldIdx).get();
}

bool PathSingleTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = keyVector->state->getSelVector();
    // for both direction, we should deal with direction based on the actual direction of the edge
    for (auto i = 0u; i < selVector.getSelSize(); i++) {
        auto [offset, size] = pathRelsVector->getValue<list_entry_t>(selVector[i]);
        for (auto j = 0u; j < size; ++j) {
            auto pos = offset + j;
            if (direction == ExtendDirection::FWD || direction == ExtendDirection::BOTH) {
                auto srcNodeID = pathRelsSrcIDDataVector->getValue<nodeID_t>(pos);
                localState->maskSingleTable(srcNodeID.offset);
            }
            if (direction == ExtendDirection::BWD || direction == ExtendDirection::BOTH) {
                auto dstNodeID = pathRelsDstIDDataVector->getValue<nodeID_t>(pos);
                localState->maskSingleTable(dstNodeID.offset);
            }
        }
    }
    return true;
}

bool PathMultipleTableSemiMasker::getNextTuplesInternal(ExecutionContext* context) {
    if (!children[0]->getNextTuple(context)) {
        return false;
    }
    auto& selVector = pathRelsVector->state->getSelVector();
    for (auto i = 0u; i < selVector.getSelSize(); i++) {
        auto [offset, size] = pathRelsVector->getValue<list_entry_t>(selVector[i]);
        for (auto j = 0u; j < size; ++j) {
            auto pos = offset + j;
            if (direction == ExtendDirection::FWD || direction == ExtendDirection::BOTH) {
                auto srcNodeID = pathRelsSrcIDDataVector->getValue<nodeID_t>(pos);
                localState->maskMultiTable(srcNodeID);
            }
            if (direction == ExtendDirection::BWD || direction == ExtendDirection::BOTH) {
                auto dstNodeID = pathRelsDstIDDataVector->getValue<nodeID_t>(pos);
                localState->maskMultiTable(dstNodeID);
            }
        }
    }
    return true;
}

} // namespace processor
} // namespace lbug
