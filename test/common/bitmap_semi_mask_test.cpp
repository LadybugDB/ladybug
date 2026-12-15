#include <atomic>
#include <thread>
#include <vector>

#include "common/bitmap_mask.h"
#include "gtest/gtest.h"

using namespace lbug::common;

namespace {

constexpr offset_t MAX_OFFSET = 300000;
// The bits of a chunk cover 16,384 offsets.
constexpr offset_t CHUNK = 16384;

TEST(BitmapSemiMaskTest, CreateMaskPicksTheBitmapUpToItsLimit) {
    const auto largest = SemiMaskUtil::createMask(BitmapSemiMask::MAX_NUM_NODES);
    EXPECT_NE(dynamic_cast<BitmapSemiMask*>(largest.get()), nullptr);
    const auto tooLarge = SemiMaskUtil::createMask(BitmapSemiMask::MAX_NUM_NODES + 1);
    EXPECT_EQ(dynamic_cast<BitmapSemiMask*>(tooLarge.get()), nullptr);
}

TEST(BitmapSemiMaskTest, RangeListsMaskedOffsetsInOrder) {
    BitmapSemiMask mask{MAX_OFFSET};
    EXPECT_EQ(mask.range(0, MAX_OFFSET), offset_vec_t{});
    // Around word and chunk boundaries; the third chunk stays without bits.
    const offset_vec_t offsets{0, 63, 64, CHUNK - 1, CHUNK, 2 * CHUNK - 1, 3 * CHUNK + 5,
        MAX_OFFSET};
    mask.maskMany(std::vector<offset_t>{MAX_OFFSET, 64, 0, 3 * CHUNK + 5, CHUNK, 63, CHUNK - 1,
        2 * CHUNK - 1, 64});
    EXPECT_EQ(mask.getNumMaskedNodes(), offsets.size());
    EXPECT_EQ(mask.range(0, MAX_OFFSET + 1), offsets);
    // The end is exclusive and may lie past the table.
    EXPECT_EQ(mask.range(0, MAX_OFFSET),
        (offset_vec_t{0, 63, 64, CHUNK - 1, CHUNK, 2 * CHUNK - 1, 3 * CHUNK + 5}));
    EXPECT_EQ(mask.range(3 * CHUNK + 5, UINT32_MAX), (offset_vec_t{3 * CHUNK + 5, MAX_OFFSET}));
    EXPECT_EQ(mask.range(63, 65), (offset_vec_t{63, 64}));
    EXPECT_EQ(mask.range(63, 64), (offset_vec_t{63}));
    EXPECT_EQ(mask.range(64, 64), offset_vec_t{});
    EXPECT_EQ(mask.range(1, 63), offset_vec_t{});
    EXPECT_EQ(mask.range(CHUNK - 1, CHUNK + 1), (offset_vec_t{CHUNK - 1, CHUNK}));
    EXPECT_EQ(mask.range(2 * CHUNK, 3 * CHUNK), offset_vec_t{});
    EXPECT_EQ(mask.collectMaskedNodes(3), (offset_vec_t{0, 63, 64}));
    EXPECT_EQ(mask.collectMaskedNodes(100), offsets);
}

TEST(BitmapSemiMaskTest, MaskRangeCountsEachNodeOnce) {
    BitmapSemiMask mask{MAX_OFFSET};
    mask.maskRange(60, CHUNK + 70);
    EXPECT_EQ(mask.getNumMaskedNodes(), CHUNK + 10);
    EXPECT_FALSE(mask.isMasked(59));
    EXPECT_TRUE(mask.isMasked(60));
    EXPECT_TRUE(mask.isMasked(CHUNK + 69));
    EXPECT_FALSE(mask.isMasked(CHUNK + 70));
    // Overlaps the first range by 40 nodes.
    mask.maskRange(0, 100);
    EXPECT_EQ(mask.getNumMaskedNodes(), CHUNK + 70);
    mask.maskRange(200000, 200000);
    mask.mask(60);
    EXPECT_EQ(mask.getNumMaskedNodes(), CHUNK + 70);
    EXPECT_EQ(mask.range(CHUNK + 60, 200001),
        (offset_vec_t{CHUNK + 60, CHUNK + 61, CHUNK + 62, CHUNK + 63, CHUNK + 64, CHUNK + 65,
            CHUNK + 66, CHUNK + 67, CHUNK + 68, CHUNK + 69}));
}

// A cached plan keeps its masks while the table grows.
TEST(BitmapSemiMaskTest, HoldsNodesAddedAfterItWasCreated) {
    // A table of chunks covers 512 chunks.
    constexpr offset_t TABLE = 512 * CHUNK;
    BitmapSemiMask mask{1000};
    const offset_vec_t offsets{7, 1000, CHUNK, TABLE - 1, TABLE + 1, 3 * TABLE + 5, UINT32_MAX - 1};
    mask.maskMany(offsets);
    EXPECT_EQ(mask.getNumMaskedNodes(), offsets.size());
    EXPECT_EQ(mask.range(0, UINT32_MAX), offsets);
    EXPECT_EQ(mask.range(TABLE, 4 * TABLE), (offset_vec_t{TABLE + 1, 3 * TABLE + 5}));
    EXPECT_EQ(mask.collectMaskedNodes(offsets.size()), offsets);
    for (auto offset : offsets) {
        EXPECT_TRUE(mask.isMasked(offset)) << offset;
        EXPECT_FALSE(mask.isMasked(offset + 1)) << offset;
    }
    const std::vector<nodeID_t> nodeIDs{{TABLE + 1, 0}, {TABLE + 2, 0}, {3 * TABLE + 5, 0},
        {UINT32_MAX - 1, 0}, {UINT32_MAX, 0}};
    std::vector<sel_t> selected{0, 1, 2, 3, 4};
    selected.resize(mask.selectMasked(0, nodeIDs.data(), selected, selected.data()));
    EXPECT_EQ(selected, (std::vector<sel_t>{0, 2, 3}));
    // The last offset that fits 32 bits ends a range.
    mask.maskRange(UINT32_MAX - 2, offset_t{UINT32_MAX} + 10);
    EXPECT_TRUE(mask.isMasked(UINT32_MAX));
    EXPECT_EQ(mask.getNumMaskedNodes(), offsets.size() + 2);
    const auto all = mask.collectMaskedNodes(offsets.size() + 2);
    EXPECT_EQ(all.size(), offsets.size() + 2);
    EXPECT_EQ(all.back(), UINT32_MAX);
}

TEST(BitmapSemiMaskTest, ThreadsMaskOverlappingNodes) {
    constexpr uint64_t NUM_THREADS = 8;
    constexpr offset_t NUM_OFFSETS = 200000;
    constexpr uint64_t NUM_ROUNDS = 20;
    // The threads of a round start together, so that they reach the same nodes at the same time.
    for (uint64_t round = 0; round < NUM_ROUNDS; ++round) {
        BitmapSemiMask mask{MAX_OFFSET};
        std::atomic<bool> started{false};
        std::vector<std::thread> threads;
        for (uint64_t t = 0; t < NUM_THREADS; ++t) {
            threads.emplace_back([&mask, &started, t] {
                while (!started.load()) {}
                // Every thread masks the even offsets, and thread t the odd ones of its residue.
                std::vector<offset_t> batch;
                for (offset_t offset = 0; offset < NUM_OFFSETS; ++offset) {
                    if (offset % 2 == 0 || offset % (2 * NUM_THREADS) == 2 * t + 1) {
                        batch.push_back(offset);
                    }
                    if (batch.size() == 512) {
                        mask.maskMany(batch);
                        batch.clear();
                    }
                }
                mask.maskMany(batch);
            });
        }
        started = true;
        for (auto& thread : threads) {
            thread.join();
        }
        ASSERT_EQ(mask.getNumMaskedNodes(), NUM_OFFSETS);
        ASSERT_EQ(mask.range(0, MAX_OFFSET).size(), NUM_OFFSETS);
        ASSERT_FALSE(mask.isMasked(NUM_OFFSETS));
    }
}

TEST(BitmapSemiMaskTest, ShareBitsOfReplacesTheNodes) {
    BitmapSemiMask first{MAX_OFFSET};
    BitmapSemiMask second{MAX_OFFSET};
    first.mask(5);
    second.mask(9);
    second.shareBitsOf(first);
    EXPECT_FALSE(second.isMasked(9));
    first.mask(CHUNK + 6);
    second.mask(7);
    for (auto* mask : {&first, &second}) {
        EXPECT_EQ(mask->getNumMaskedNodes(), 3u);
        EXPECT_EQ(mask->range(0, MAX_OFFSET), (offset_vec_t{5, 7, CHUNK + 6}));
    }
}

} // namespace
