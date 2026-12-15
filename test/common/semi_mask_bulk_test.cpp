#include <limits>
#include <numeric>
#include <vector>

#include "common/bitmap_mask.h"
#include "common/mask.h"
#include "gtest/gtest.h"
#include "processor/operator/semi_masker.h"

using namespace lbug::common;
using namespace lbug::processor;

namespace {

constexpr table_id_t TABLE = 3;
constexpr table_id_t OTHER_TABLE = 4;

// SemiMaskUtil::createMask picks one of three mask classes by the table's largest offset, which
// is the parameter: a bitmap, a 32-bit Roaring bitmap and a 64-bit one.
class SemiMaskBulkTest : public testing::TestWithParam<offset_t> {
protected:
    std::unique_ptr<SemiMask> createMask() const { return SemiMaskUtil::createMask(GetParam()); }

    // Offsets in several 65,536-offset containers, out of order and with a repeat; the last
    // one is the table's largest.
    std::vector<offset_t> offsets() const {
        return {70000, 3, 65536, 65535, 3, 200000, 131072, 4, GetParam()};
    }

    static std::vector<sel_t> selectMasked(const SemiMask& mask, table_id_t tableID,
        const std::vector<nodeID_t>& nodeIDs, std::vector<sel_t> positions) {
        // Filter in place, as a scan filters its selection vector.
        positions.resize(mask.selectMasked(tableID, nodeIDs.data(), positions, positions.data()));
        return positions;
    }
};

TEST_P(SemiMaskBulkTest, MaskManyMasksWhatMaskDoes) {
    auto bulk = createMask();
    auto single = createMask();
    const auto toMask = offsets();
    bulk->maskMany(toMask);
    bulk->maskMany({});
    for (auto offset : toMask) {
        single->mask(offset);
    }
    EXPECT_EQ(bulk->getNumMaskedNodes(), 8u);
    EXPECT_EQ(bulk->collectMaskedNodes(toMask.size()), single->collectMaskedNodes(toMask.size()));
    for (auto offset : toMask) {
        EXPECT_TRUE(bulk->isMasked(offset)) << offset;
    }
    EXPECT_FALSE(bulk->isMasked(5));
    EXPECT_FALSE(bulk->isMasked(65537));
}

TEST_P(SemiMaskBulkTest, SelectMaskedKeepsMaskedPositionsInOrder) {
    auto mask = createMask();
    mask->maskMany(offsets());
    std::vector<nodeID_t> nodeIDs;
    for (offset_t offset : {3, 5, 65535, 65536, 65537, 4, 200001, 200000}) {
        nodeIDs.emplace_back(offset, TABLE);
    }
    nodeIDs.emplace_back(GetParam(), TABLE);
    nodeIDs.emplace_back(GetParam() - 1, TABLE);
    std::vector<sel_t> all(nodeIDs.size());
    std::iota(all.begin(), all.end(), 0);
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, all), (std::vector<sel_t>{0, 2, 3, 5, 7, 8}));
    // Positions a filter before this one left.
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, {1, 2, 4, 7, 9}), (std::vector<sel_t>{2, 7}));
    // One position takes the single-lookup path.
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, {3}), (std::vector<sel_t>{3}));
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, {4}), (std::vector<sel_t>{}));
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, {}), (std::vector<sel_t>{}));
    // The positions are untouched when the result goes to another buffer.
    std::vector<sel_t> selected(all.size());
    selected.resize(mask->selectMasked(TABLE, nodeIDs.data(), all, selected.data()));
    EXPECT_EQ(selected, (std::vector<sel_t>{0, 2, 3, 5, 7, 8}));
    EXPECT_EQ(all[1], 1u);
}

TEST_P(SemiMaskBulkTest, SelectMaskedKeepsNodesOfOtherTables) {
    auto mask = createMask();
    mask->maskMany(std::vector<offset_t>{3, 65536});
    auto otherMask = createMask();
    otherMask->maskMany(std::vector<offset_t>{5});
    // Offsets 3 and 5 appear in both tables; each mask judges only its own table's nodes.
    const std::vector<nodeID_t> nodeIDs{{3, TABLE}, {3, OTHER_TABLE}, {5, TABLE}, {5, OTHER_TABLE},
        {65536, TABLE}, {65536, OTHER_TABLE}};
    const std::vector<sel_t> all{0, 1, 2, 3, 4, 5};
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, all), (std::vector<sel_t>{0, 1, 3, 4, 5}));
    EXPECT_EQ(selectMasked(*mask, TABLE, nodeIDs, {1}), (std::vector<sel_t>{1}));
    // One mask after the other, as a rel scan applies the masks of a multi-label neighbour.
    EXPECT_EQ(
        selectMasked(*otherMask, OTHER_TABLE, nodeIDs, selectMasked(*mask, TABLE, nodeIDs, all)),
        (std::vector<sel_t>{0, 3, 4}));
}

// The masker buffers a thread's offsets per table: full batches reach a mask while the thread
// runs, the rest when the masker merges.
TEST_P(SemiMaskBulkTest, MaskerMergesBufferedOffsetsOfEveryThread) {
    constexpr offset_t BATCH = SemiMaskerLocalState::BufferedMask::BATCH_SIZE;
    auto mask = createMask();
    auto otherMask = createMask();
    SemiMaskerSharedState sharedState{{{TABLE, {mask.get()}}, {OTHER_TABLE, {otherMask.get()}}}};
    auto first = sharedState.appendLocalState();
    auto second = sharedState.appendLocalState();
    // Alternate the tables, so that every node changes the mask it goes to.
    for (offset_t offset = 0; offset < BATCH + 10; ++offset) {
        first->maskMultiTable({offset, TABLE});
        first->maskMultiTable({2 * offset, OTHER_TABLE});
    }
    second->maskMultiTable({GetParam(), TABLE});
    sharedState.mergeToGlobal();
    EXPECT_EQ(mask->getNumMaskedNodes(), BATCH + 11);
    EXPECT_EQ(otherMask->getNumMaskedNodes(), BATCH + 10);
    EXPECT_TRUE(mask->isMasked(BATCH + 9));
    EXPECT_FALSE(mask->isMasked(BATCH + 10));
    EXPECT_TRUE(mask->isMasked(GetParam()));
    EXPECT_TRUE(otherMask->isMasked(2 * BATCH + 18));
    EXPECT_FALSE(otherMask->isMasked(2 * BATCH + 19));
}

// No table ID stands for "no node seen yet".
TEST_P(SemiMaskBulkTest, MaskerLooksUpTheTableOfItsFirstNode) {
    auto mask = createMask();
    auto otherMask = createMask();
    SemiMaskerSharedState sharedState{
        {{INVALID_TABLE_ID, {mask.get()}}, {TABLE, {otherMask.get()}}}};
    auto localState = sharedState.appendLocalState();
    localState->maskMultiTable({7, INVALID_TABLE_ID});
    sharedState.mergeToGlobal();
    EXPECT_TRUE(mask->isMasked(7));
    EXPECT_EQ(otherMask->getNumMaskedNodes(), 0u);
}

TEST_P(SemiMaskBulkTest, MaskerWithOneTableMergesBufferedOffsets) {
    constexpr offset_t BATCH = SemiMaskerLocalState::BufferedMask::BATCH_SIZE;
    auto mask = createMask();
    SemiMaskerSharedState sharedState{{{TABLE, {mask.get()}}}};
    auto localState = sharedState.appendLocalState();
    // The mask the thread adds to: its own, or the one the masker's threads share.
    const auto& target = *localState->masksPerTable.at(TABLE).mask;
    for (offset_t offset = 0; offset < BATCH; ++offset) {
        EXPECT_EQ(target.getNumMaskedNodes(), 0u);
        localState->maskSingleTable(3 * offset);
    }
    // A full batch reaches the mask at once.
    EXPECT_EQ(target.getNumMaskedNodes(), BATCH);
    for (offset_t offset = BATCH; offset < 2 * BATCH + 1; ++offset) {
        localState->maskSingleTable(3 * offset);
    }
    EXPECT_EQ(target.getNumMaskedNodes(), 2 * BATCH);
    sharedState.mergeToGlobal();
    EXPECT_EQ(mask->getNumMaskedNodes(), 2 * BATCH + 1);
    EXPECT_TRUE(mask->isMasked(6 * BATCH));
    EXPECT_FALSE(mask->isMasked(6 * BATCH + 1));
}

// A table's masks belong to the operators that the masker filters.
TEST_P(SemiMaskBulkTest, MaskerFillsEveryMaskOfATable) {
    auto mask = createMask();
    auto secondMask = createMask();
    SemiMaskerSharedState sharedState{{{TABLE, {mask.get(), secondMask.get()}}}};
    auto first = sharedState.appendLocalState();
    auto second = sharedState.appendLocalState();
    // The threads add to one bitmap, or to a Roaring bitmap each.
    EXPECT_EQ(first->masksPerTable.at(TABLE).mask == second->masksPerTable.at(TABLE).mask,
        BitmapSemiMask::fits(GetParam()));
    first->maskSingleTable(3);
    second->maskSingleTable(GetParam());
    second->maskSingleTable(3);
    sharedState.mergeToGlobal();
    for (auto* filled : {mask.get(), secondMask.get()}) {
        EXPECT_EQ(filled->getNumMaskedNodes(), 2u);
        EXPECT_TRUE(filled->isMasked(3));
        EXPECT_TRUE(filled->isMasked(GetParam()));
    }
}

// A cached plan runs its masker again.
TEST_P(SemiMaskBulkTest, MaskerDropsTheNodesOfItsPreviousRun) {
    auto mask = createMask();
    auto secondMask = createMask();
    SemiMaskerSharedState sharedState{{{TABLE, {mask.get(), secondMask.get()}}}};
    sharedState.appendLocalState()->maskSingleTable(3);
    sharedState.mergeToGlobal();
    sharedState.resetForReuse();
    sharedState.appendLocalState()->maskSingleTable(70000);
    sharedState.mergeToGlobal();
    for (auto* filled : {mask.get(), secondMask.get()}) {
        EXPECT_EQ(filled->getNumMaskedNodes(), 1u);
        EXPECT_FALSE(filled->isMasked(3));
        EXPECT_TRUE(filled->isMasked(70000));
    }
}

INSTANTIATE_TEST_SUITE_P(MaskWidths, SemiMaskBulkTest,
    testing::Values(offset_t{1} << 20, offset_t{std::numeric_limits<uint32_t>::max()},
        offset_t{std::numeric_limits<uint32_t>::max()} + (offset_t{1} << 20)));

} // namespace
