#include "common/mask.h"
#include "gtest/gtest.h"

using namespace lbug::common;

namespace {

bool anyNode(offset_t) {
    return true;
}

} // namespace

// Offsets 10 and 70,000 lie in different containers of the bitmap.
TEST(SemiMaskTest, FindMaskedNode) {
    auto mask = SemiMaskUtil::createMask(100000);
    for (const auto offset : {10, 11, 70000}) {
        mask->mask(offset);
    }
    EXPECT_EQ(10u, mask->findMaskedNode(0, anyNode));
    EXPECT_EQ(10u, mask->findMaskedNode(10, anyNode));
    EXPECT_EQ(70000u, mask->findMaskedNode(12, anyNode));
    EXPECT_EQ(70000u, mask->findMaskedNode(0, [](offset_t offset) { return offset > 11; }));
    EXPECT_EQ(INVALID_OFFSET, mask->findMaskedNode(70001, anyNode));
    EXPECT_EQ(INVALID_OFFSET, mask->findMaskedNode(0, [](offset_t) { return false; }));
    EXPECT_EQ(INVALID_OFFSET, mask->findMaskedNode(offset_t{1} << 33, anyNode));
    EXPECT_EQ(INVALID_OFFSET, SemiMaskUtil::createMask(100000)->findMaskedNode(0, anyNode));
}

// A table with more than 2^32 nodes gets the 64-bit bitmap, which keeps one bucket per upper half
// of the offsets.
TEST(SemiMaskTest, FindMaskedNodePast32Bits) {
    const auto bucket = offset_t{1} << 32;
    auto mask = SemiMaskUtil::createMask(4 * bucket);
    for (const auto offset : {offset_t{5}, bucket + 3, 2 * bucket}) {
        mask->mask(offset);
    }
    EXPECT_EQ(5u, mask->findMaskedNode(0, anyNode));
    EXPECT_EQ(bucket + 3, mask->findMaskedNode(6, anyNode));
    EXPECT_EQ(2 * bucket, mask->findMaskedNode(bucket + 4, anyNode));
    EXPECT_EQ(2 * bucket,
        mask->findMaskedNode(0, [&](offset_t offset) { return offset > bucket + 3; }));
    EXPECT_EQ(INVALID_OFFSET, mask->findMaskedNode(2 * bucket + 1, anyNode));
    EXPECT_EQ(INVALID_OFFSET, SemiMaskUtil::createMask(4 * bucket)->findMaskedNode(0, anyNode));
}
