#pragma once

#include "processor/operator/hash_join/hash_join_build.h"
#include "processor/operator/intersect/intersect_kernels.h"
#include "processor/operator/physical_operator.h"

namespace lbug {
namespace processor {

struct IntersectDataInfo {
    DataPos keyDataPos;
    // TODO(Xiyang): payload is not an accurate name for intersect.
    std::vector<DataPos> payloadsDataPos;
};

struct IntersectPrintInfo final : OPPrintInfo {
    std::shared_ptr<binder::Expression> key;

    explicit IntersectPrintInfo(std::shared_ptr<binder::Expression> key) : key{std::move(key)} {}

    std::string toString() const override;
    std::unique_ptr<OPPrintInfo> copy() const override {
        return std::unique_ptr<IntersectPrintInfo>(new IntersectPrintInfo(*this));
    }

private:
    IntersectPrintInfo(const IntersectPrintInfo& other) : OPPrintInfo{other}, key{other.key} {}
};

class Intersect : public PhysicalOperator {
    static constexpr PhysicalOperatorType type_ = PhysicalOperatorType::INTERSECT;

public:
    Intersect(const DataPos& outputDataPos, std::vector<IntersectDataInfo> intersectDataInfos,
        std::vector<std::shared_ptr<HashJoinSharedState>> sharedHTs,
        std::unique_ptr<PhysicalOperator> probeChild, uint32_t id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{type_, std::move(probeChild), id, std::move(printInfo)},
          outputDataPos{outputDataPos}, intersectDataInfos{std::move(intersectDataInfos)},
          sharedHTs{std::move(sharedHTs)} {
        tupleIdxPerBuildSide.resize(this->sharedHTs.size(), 0);
        carryBuildSideIdx = -1u;
        probedFlatTuples.resize(this->sharedHTs.size());
    }

    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) override;

    bool getNextTuplesInternal(ExecutionContext* context) override;

    std::unique_ptr<PhysicalOperator> copy() override {
        auto result = std::make_unique<Intersect>(outputDataPos, intersectDataInfos, sharedHTs,
            children[0]->copy(), id, printInfo->copy());
        for (auto i = 1u; i < children.size(); ++i) {
            result->addChild(children[i]->copy());
        }
        return result;
    }

private:
    // For each build side, probe its HT and return a vector of matched flat tuples.
    void probeHTs();
    // Left is always the one with less num of values. leftList is the left list as it was before
    // the kernel compacted it, or nullptr when it holds no repeated node IDs. Returns false when a
    // match is one of several copies of its node ID on either list, which the kernels pair one to
    // one; the lists then go through RepeatedKeyIntersect.
    static bool twoWayIntersect(common::nodeID_t* leftNodeIDs, common::SelectionVector& lSelVector,
        const uint8_t* leftList, common::nodeID_t* rightNodeIDs,
        common::SelectionVector& rSelVector);
    bool intersectLists();
    void startRepeatedKeyIntersect();
    void emitRepeatedKeyRows();
    void populatePayloads();
    bool hasNextTuplesToIntersect();

    uint32_t getNumBuilds() { return sharedHTs.size(); }

private:
    DataPos outputDataPos;
    std::vector<IntersectDataInfo> intersectDataInfos;
    // payloadColumnIdxesToScanFrom and payloadVectorsToScanInto are organized by each build child.
    std::vector<std::vector<uint32_t>> payloadColumnIdxesToScanFrom;
    std::vector<std::vector<common::ValueVector*>> payloadVectorsToScanInto;
    std::shared_ptr<common::ValueVector> outKeyVector;
    std::vector<std::shared_ptr<common::ValueVector>> probeKeyVectors;
    std::vector<std::unique_ptr<common::SelectionVector>> intersectSelVectors;
    std::vector<std::shared_ptr<HashJoinSharedState>> sharedHTs;
    std::vector<bool> isIntersectListAFlatValue;
    std::vector<std::vector<uint8_t*>> probedFlatTuples;
    // Keep track of the tuple to intersect for each build side.
    std::vector<uint32_t> tupleIdxPerBuildSide;
    // This is used to indicate which build side to increment the tuple idx for.
    uint32_t carryBuildSideIdx;
    // Aligned copy of the right-hand list being intersected (see intersectLists).
    std::vector<common::nodeID_t> alignedRightList;
    // Per-tuple scratch, so probing does not allocate. The vectors hold one entry per build side
    // and are sized in initLocalStateInternal; leftSelVector has DEFAULT_VECTOR_CAPACITY.
    std::vector<uint8_t*> flatTuplesToIntersect;
    std::vector<common::overflow_value_t> listsToIntersect;
    std::vector<uint32_t> listIdxes;
    std::vector<common::SelectionVector*> selVectorsForIntersectedLists;
    common::SelectionVector leftSelVector;
    // Used only when a matched node ID repeats; rows of one tuple combination can span calls.
    RepeatedKeyIntersect repeatedKeyIntersect;
    std::vector<std::vector<common::nodeID_t>> alignedLists;
    std::vector<common::sel_t*> repeatedKeyPositions;
};

} // namespace processor
} // namespace lbug
