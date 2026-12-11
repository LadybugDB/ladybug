#include "common/mask.h"
#include "function/gds/gds_frontier.h"
#include "gtest/gtest.h"

using namespace lbug::common;
using namespace lbug::function;

namespace {

class NoOpEdgeCompute final : public SPEdgeCompute {
public:
    using SPEdgeCompute::SPEdgeCompute;

    std::vector<nodeID_t> edgeCompute(nodeID_t, lbug::graph::NbrScanState::Chunk&, bool) override {
        return {};
    }
    std::unique_ptr<EdgeCompute> copy() override {
        return std::make_unique<NoOpEdgeCompute>(frontierPair);
    }
};

std::unique_ptr<SemiMask> maskEveryThird(offset_t numNodes) {
    auto mask = SemiMaskUtil::createMask(numNodes);
    for (offset_t offset = 0; offset < numNodes; offset += 3) {
        mask->mask(offset);
    }
    mask->enable();
    return mask;
}

std::unique_ptr<SemiMask> emptyMask(offset_t numNodes) {
    auto mask = SemiMaskUtil::createMask(numNodes);
    mask->enable();
    return mask;
}

std::unique_ptr<SemiMask> maskNode(offset_t numNodes, offset_t offset) {
    auto mask = SemiMaskUtil::createMask(numNodes);
    mask->mask(offset);
    mask->enable();
    return mask;
}

// One iteration of a search that reaches the nodes [begin, end) of the table. Returns what
// terminate() says before it, as GDSUtils::runRecursiveJoinEdgeCompute asks.
bool terminatesBeforeVisiting(SPFrontierPair& frontierPair, SPEdgeCompute& edgeCompute,
    NodeOffsetMaskMap& targets, table_id_t tableID, offset_t begin, offset_t end) {
    frontierPair.beginNewIteration();
    if (edgeCompute.terminate(targets)) {
        return true;
    }
    frontierPair.pinNextFrontier(tableID);
    for (auto offset = begin; offset < end; ++offset) {
        frontierPair.addNodeToNextFrontier(offset);
    }
    return false;
}

} // namespace

// 300 targets, visited over three iterations.
TEST(ShortestPathTerminationTest, StopsOnceEveryTargetIsVisited) {
    table_id_map_t<offset_t> numNodes{{0, 900}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(900));
    ASSERT_EQ(300u, targets.getNumMaskedNode());

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 450));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 450, 897));
    // Target 897 is the only one left.
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 897, 898));
    EXPECT_TRUE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 898, 900));
}

// 300 targets in each table: the search goes on to the second mask once the first is done.
TEST(ShortestPathTerminationTest, StopsWithManyTargetsInEveryTable) {
    table_id_map_t<offset_t> numNodes{{0, 900}, {1, 900}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(900));
    targets.addMask(1, maskEveryThird(900));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 900));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 1, 0, 450));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 1, 450, 900));
    EXPECT_TRUE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// A mask that is not enabled admits every node of its table, so its being empty stops nothing.
TEST(ShortestPathTerminationTest, MaskNotEnabled) {
    table_id_map_t<offset_t> numNodes{{0, 90}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, SemiMaskUtil::createMask(90));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 90));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// Guards: the cases below have at most 100 targets or never stop, so they pass with or without a
// stop for more targets than that.
TEST(ShortestPathTerminationTest, KeepsSearchingForAnUnvisitedTarget) {
    table_id_map_t<offset_t> numNodes{{0, 900}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(900));

    edgeCompute.resetSingleThreadState();
    // Target 300 stays unvisited.
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 300));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 301, 900));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// The first search stops at offset 450 of its mask; the second one starts at offset 0 of its own.
TEST(ShortestPathTerminationTest, ResetForgetsTheOffset) {
    table_id_map_t<offset_t> numNodes{{0, 900}, {1, 900}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(900));
    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 450));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));

    NodeOffsetMaskMap nextTargets;
    nextTargets.addMask(1, maskNode(900, 3));
    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, nextTargets, 0, 0, 0));
}

// The first search is done with its only mask; the second one starts at its own first mask.
TEST(ShortestPathTerminationTest, ResetForgetsTheMasks) {
    table_id_map_t<offset_t> numNodes{{0, 900}, {1, 900}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskNode(900, 3));
    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 10));
    EXPECT_TRUE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));

    NodeOffsetMaskMap nextTargets;
    nextTargets.addMask(1, maskNode(900, 3));
    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, nextTargets, 0, 0, 0));
}

TEST(ShortestPathTerminationTest, StopsWithFewTargetsInEveryTable) {
    table_id_map_t<offset_t> numNodes{{0, 90}, {1, 90}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(90));
    targets.addMask(1, maskEveryThird(90));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 90));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 1, 0, 90));
    EXPECT_TRUE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// The search tracks table 0 only, so a target in table 1 is never visited; without the offset
// check the first call would read table 0's frontier, or one that is not pinned, for table 1. An
// offset past a tracked table's end, as in the next case, is unvisited on a sparse frontier
// anyway: that check matters on a dense one, which needs a graph to build.
TEST(ShortestPathTerminationTest, TargetInATableOutsideTheSearch) {
    table_id_map_t<offset_t> numNodes{{0, 90}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(90));
    targets.addMask(1, maskEveryThird(90));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 90));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// The mask covers 120 offsets and the search tracks 90 of them.
TEST(ShortestPathTerminationTest, TargetPastTheTrackedNodes) {
    table_id_map_t<offset_t> numNodes{{0, 90}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(120));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 90));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));
}

// A mask without nodes asks for nothing, also for a table outside the search.
TEST(ShortestPathTerminationTest, EmptyMask) {
    table_id_map_t<offset_t> numNodes{{0, 90}};
    SPFrontierPair frontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute edgeCompute{&frontierPair};
    NodeOffsetMaskMap targets;
    targets.addMask(0, maskEveryThird(90));
    targets.addMask(1, emptyMask(90));

    edgeCompute.resetSingleThreadState();
    EXPECT_FALSE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 90));
    EXPECT_TRUE(terminatesBeforeVisiting(frontierPair, edgeCompute, targets, 0, 0, 0));

    SPFrontierPair unstartedFrontierPair{std::make_unique<DenseFrontier>(numNodes)};
    NoOpEdgeCompute unstartedEdgeCompute{&unstartedFrontierPair};
    NodeOffsetMaskMap noTargets;
    noTargets.addMask(0, emptyMask(90));
    unstartedEdgeCompute.resetSingleThreadState();
    EXPECT_TRUE(
        terminatesBeforeVisiting(unstartedFrontierPair, unstartedEdgeCompute, noTargets, 0, 0, 0));
}
