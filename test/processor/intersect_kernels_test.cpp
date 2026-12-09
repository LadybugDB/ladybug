#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

#include "common/types/types.h"
#include "gtest/gtest.h"
#include "processor/operator/intersect/intersect_kernels.h"

using namespace lbug;

namespace {

void verifyMatchesScalar(std::vector<common::nodeID_t> left,
    const std::vector<common::nodeID_t>& right) {
    auto scalarLeft = left;
    auto batchedLeft = left;
    std::vector<common::sel_t> scalarLeftPositions(left.size());
    std::vector<common::sel_t> scalarRightPositions(left.size());
    std::vector<common::sel_t> fastLeftPositions(left.size());
    std::vector<common::sel_t> fastRightPositions(left.size());
    std::vector<common::sel_t> batchedLeftPositions(left.size());
    std::vector<common::sel_t> batchedRightPositions(left.size());

    const auto scalarCount = processor::intersectNodeIDsScalar(scalarLeft.data(), scalarLeft.size(),
        right.data(), right.size(), scalarLeftPositions.data(), scalarRightPositions.data());
    const auto fastCount = processor::intersectNodeIDs(left.data(), left.size(), right.data(),
        right.size(), fastLeftPositions.data(), fastRightPositions.data());
    const auto batchedCount =
        processor::intersectNodeIDsBatched(batchedLeft.data(), batchedLeft.size(), right.data(),
            right.size(), batchedLeftPositions.data(), batchedRightPositions.data());

    ASSERT_EQ(fastCount, scalarCount);
    EXPECT_TRUE(std::equal(left.begin(), left.begin() + fastCount, scalarLeft.begin()));
    EXPECT_TRUE(std::equal(fastLeftPositions.begin(), fastLeftPositions.begin() + fastCount,
        scalarLeftPositions.begin()));
    EXPECT_TRUE(std::equal(fastRightPositions.begin(), fastRightPositions.begin() + fastCount,
        scalarRightPositions.begin()));
    ASSERT_EQ(batchedCount, scalarCount);
    EXPECT_TRUE(
        std::equal(batchedLeft.begin(), batchedLeft.begin() + batchedCount, scalarLeft.begin()));
    EXPECT_TRUE(std::equal(batchedLeftPositions.begin(),
        batchedLeftPositions.begin() + batchedCount, scalarLeftPositions.begin()));
    EXPECT_TRUE(std::equal(batchedRightPositions.begin(),
        batchedRightPositions.begin() + batchedCount, scalarRightPositions.begin()));
}

std::vector<common::nodeID_t> makeSortedIDs(uint64_t count, uint64_t domain,
    common::table_id_t tableID, uint64_t seed) {
    std::mt19937_64 random{seed};
    std::vector<common::nodeID_t> result;
    result.reserve(count);
    for (auto i = 0u; i < count; ++i) {
        result.emplace_back(random() % domain, tableID);
    }
    std::sort(result.begin(), result.end());
    return result;
}

using Row = std::vector<uint64_t>;

// Rows (key offset, position on list 0, position on list 1, ...) of a nested-loop join.
std::vector<Row> joinByNestedLoops(const std::vector<std::vector<common::nodeID_t>>& lists) {
    std::vector<Row> rows;
    std::vector<common::sel_t> positions(lists.size(), 0);
    while (true) {
        bool isMatch = true;
        for (auto i = 1u; i < lists.size(); ++i) {
            isMatch = isMatch && lists[i][positions[i]] == lists[0][positions[0]];
        }
        if (isMatch) {
            Row row{lists[0][positions[0]].offset};
            row.insert(row.end(), positions.begin(), positions.end());
            rows.push_back(std::move(row));
        }
        auto i = lists.size();
        while (i > 0 && ++positions[i - 1] == lists[i - 1].size()) {
            positions[--i] = 0;
        }
        if (i == 0) {
            break;
        }
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Emits every row in batches of at most maxRows and returns them sorted.
std::vector<Row> emitAllRows(const std::vector<std::vector<common::nodeID_t>>& lists,
    common::sel_t maxRows) {
    processor::RepeatedKeyIntersect intersect;
    intersect.init(lists);
    std::vector<common::nodeID_t> keys(maxRows);
    std::vector<std::vector<common::sel_t>> positions(lists.size(),
        std::vector<common::sel_t>(maxRows));
    std::vector<common::sel_t*> positionPointers;
    for (auto& listPositions : positions) {
        positionPointers.push_back(listPositions.data());
    }
    std::vector<Row> rows;
    while (intersect.hasMoreRows()) {
        const auto numRows = intersect.emitRows(keys.data(), positionPointers, maxRows);
        EXPECT_GT(numRows, 0u);
        EXPECT_LE(numRows, maxRows);
        for (auto row = 0u; row < numRows; ++row) {
            Row result{keys[row].offset};
            for (auto i = 0u; i < lists.size(); ++i) {
                EXPECT_EQ(lists[i][positions[i][row]], keys[row]);
                result.push_back(positions[i][row]);
            }
            rows.push_back(std::move(result));
        }
    }
    std::sort(rows.begin(), rows.end());
    return rows;
}

// Sorted IDs over a small domain, so many of them repeat.
std::vector<common::nodeID_t> makeSortedIDsWithRepeats(uint64_t count, uint64_t domain,
    uint64_t seed) {
    std::mt19937_64 random{seed};
    std::vector<common::nodeID_t> result;
    for (auto i = 0u; i < count; ++i) {
        result.emplace_back(random() % domain, random() % 2);
    }
    std::sort(result.begin(), result.end());
    return result;
}

} // namespace

TEST(IntersectKernelsTest, MatchesScalarAcrossSizesAndSkews) {
    for (const auto& [leftCount, rightCount] :
        {std::pair{1u, 64u}, std::pair{8u, 8u}, std::pair{16u, 128u}, std::pair{32u, 2048u},
            std::pair{128u, 128u}, std::pair{256u, 2048u}}) {
        for (auto seed = 0u; seed < 20; ++seed) {
            const auto domain = std::max<uint64_t>(rightCount * 4, 1);
            verifyMatchesScalar(makeSortedIDs(leftCount, domain, 7, seed),
                makeSortedIDs(rightCount, domain, 7, seed + 1000));
        }
    }
}

TEST(IntersectKernelsTest, PreservesDuplicatePairing) {
    std::vector<common::nodeID_t> left = {{1, 7}, {1, 7}, {2, 7}, {8, 7}, {8, 7}, {8, 7}, {64, 7},
        {128, 7}};
    std::vector<common::nodeID_t> right(128, common::nodeID_t{3, 7});
    right[0] = {1, 7};
    right[1] = {1, 7};
    right[2] = {1, 7};
    right[60] = {8, 7};
    right[61] = {8, 7};
    right[126] = {128, 7};
    right[127] = {128, 7};
    std::sort(right.begin(), right.end());
    verifyMatchesScalar(left, right);
}

TEST(IntersectKernelsTest, StartsEachMatchAtTheFirstCopies) {
    // Intersect relies on this to detect repeated matches from the next value on each list.
    std::vector<common::nodeID_t> left = {{1, 7}, {1, 7}, {2, 7}, {8, 7}, {8, 7}, {8, 7}, {64, 7},
        {128, 7}};
    std::vector<common::nodeID_t> right(128, common::nodeID_t{3, 7});
    right[0] = {1, 7};
    right[1] = {1, 7};
    right[2] = {1, 7};
    right[60] = {8, 7};
    right[61] = {8, 7};
    right[126] = {128, 7};
    right[127] = {128, 7};
    std::sort(right.begin(), right.end());
    using Kernel = common::sel_t (*)(common::nodeID_t*, common::sel_t, const common::nodeID_t*,
        common::sel_t, common::sel_t*, common::sel_t*);
    for (Kernel kernel : {&processor::intersectNodeIDsScalar, &processor::intersectNodeIDs,
             &processor::intersectNodeIDsBatched}) {
        auto work = left;
        std::vector<common::sel_t> leftPositions(left.size()), rightPositions(left.size());
        const auto numMatches = kernel(work.data(), work.size(), right.data(), right.size(),
            leftPositions.data(), rightPositions.data());
        for (auto i = 0u; i < numMatches; ++i) {
            if (i > 0 && work[i - 1] == work[i]) {
                continue;
            }
            const auto firstLeft = std::lower_bound(left.begin(), left.end(), work[i]);
            const auto firstRight = std::lower_bound(right.begin(), right.end(), work[i]);
            EXPECT_EQ(leftPositions[i], firstLeft - left.begin());
            EXPECT_EQ(rightPositions[i], firstRight - right.begin());
        }
    }
}

TEST(IntersectKernelsTest, RepeatedKeyIntersectPairsEveryCopy) {
    // Two copies of 5 on each list are 2 * 2 rows; 9 is one row.
    const std::vector<std::vector<common::nodeID_t>> lists = {{{3, 7}, {5, 7}, {5, 7}, {9, 7}},
        {{5, 7}, {5, 7}, {8, 7}, {9, 7}}};
    const std::vector<Row> expected = {{5, 1, 0}, {5, 1, 1}, {5, 2, 0}, {5, 2, 1}, {9, 3, 3}};
    EXPECT_EQ(emitAllRows(lists, 2048), expected);
    EXPECT_EQ(emitAllRows(lists, 1), expected);
}

TEST(IntersectKernelsTest, RepeatedKeyIntersectMatchesNestedLoops) {
    for (auto numLists = 2u; numLists <= 4; ++numLists) {
        for (auto seed = 0u; seed < 30; ++seed) {
            std::vector<std::vector<common::nodeID_t>> lists;
            for (auto i = 0u; i < numLists; ++i) {
                lists.push_back(makeSortedIDsWithRepeats(5 + (seed + i) % 20, 8, seed * 10 + i));
            }
            const auto expected = joinByNestedLoops(lists);
            for (common::sel_t maxRows : {1u, 7u, 2048u}) {
                EXPECT_EQ(emitAllRows(lists, maxRows), expected)
                    << numLists << " lists, seed " << seed << ", maxRows " << maxRows;
            }
        }
    }
}

TEST(IntersectKernelsTest, RepeatedKeyIntersectSpansBatches) {
    // 50 * 50 rows of one key are more than one vector holds.
    const std::vector<std::vector<common::nodeID_t>> lists(2,
        std::vector<common::nodeID_t>(50, common::nodeID_t{5, 7}));
    processor::RepeatedKeyIntersect intersect;
    intersect.init(lists);
    std::vector<common::nodeID_t> keys(2048);
    std::vector<common::sel_t> left(2048), right(2048);
    std::vector<common::sel_t*> positions = {left.data(), right.data()};
    EXPECT_EQ(intersect.emitRows(keys.data(), positions, 2048), 2048u);
    EXPECT_TRUE(intersect.hasMoreRows());
    EXPECT_EQ(intersect.emitRows(keys.data(), positions, 2048), 452u);
    EXPECT_FALSE(intersect.hasMoreRows());
}

TEST(IntersectKernelsTest, FallsBackForMixedTableIDs) {
    std::vector<common::nodeID_t> left = {{0, 1}, {1, 1}, {0, 2}, {4, 2}};
    std::vector<common::nodeID_t> right;
    for (auto i = 0u; i < 128; ++i) {
        right.emplace_back(i, i < 64 ? 1 : 2);
    }
    std::sort(right.begin(), right.end());
    verifyMatchesScalar(left, right);
}

TEST(IntersectKernelsTest, HandlesEmptyLeftInput) {
    std::vector<common::nodeID_t> left;
    std::vector<common::nodeID_t> right = {{1, 7}, {2, 7}};
    verifyMatchesScalar(left, right);
}

namespace {

struct BenchmarkConfig {
    uint64_t leftCount;
    uint64_t rightCount;
    uint64_t domain;
    const char* label;
};

template<typename Kernel>
uint64_t timeKernel(Kernel kernel, const std::vector<common::nodeID_t>& left,
    const std::vector<common::nodeID_t>& right, int iterations) {
    std::vector<common::nodeID_t> workLeft(left.size());
    std::vector<common::sel_t> leftPositions(left.size());
    std::vector<common::sel_t> rightPositions(left.size());
    // Warm up.
    for (auto i = 0; i < 100; ++i) {
        std::copy(left.begin(), left.end(), workLeft.begin());
        kernel(workLeft.data(), workLeft.size(), right.data(), right.size(), leftPositions.data(),
            rightPositions.data());
    }
    volatile uint64_t sink = 0;
    const auto start = std::chrono::steady_clock::now();
    for (auto i = 0; i < iterations; ++i) {
        std::copy(left.begin(), left.end(), workLeft.begin());
        sink += kernel(workLeft.data(), workLeft.size(), right.data(), right.size(),
            leftPositions.data(), rightPositions.data());
    }
    const auto end = std::chrono::steady_clock::now();
    if (sink == UINT64_MAX) {
        std::printf("unreachable\n");
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count() / iterations;
}

} // namespace

TEST(IntersectKernelsTest, BenchmarkSkewedPaths) {
    constexpr int kIterations = 2000;
    constexpr uint64_t kRightCount = 2048;
    const BenchmarkConfig configs[] = {
        {8, kRightCount, kRightCount * 64, "sparse"},
        {32, kRightCount, kRightCount * 64, "sparse"},
        {256, kRightCount, kRightCount * 64, "sparse"},
        {8, kRightCount, kRightCount * 2, "dense"},
        {32, kRightCount, kRightCount * 2, "dense"},
        {256, kRightCount, kRightCount * 2, "dense"},
    };
    std::printf("\n%-16s %8s %12s %12s %12s %12s %12s\n", "config", "matches", "scalar(ns)",
        "gallop(ns)", "batched(ns)", "gallop/scal", "batch/scal");
    for (const auto& config : configs) {
        uint64_t scalarNs = 0, gallopNs = 0, batchedNs = 0, matches = 0;
        for (auto seed = 0u; seed < 3; ++seed) {
            const auto left = makeSortedIDs(config.leftCount, config.domain, 7, seed);
            const auto right = makeSortedIDs(config.rightCount, config.domain, 7, seed + 1000);
            verifyMatchesScalar(left, right);
            std::vector<common::nodeID_t> probe = left;
            std::vector<common::sel_t> lPos(left.size()), rPos(left.size());
            matches += processor::intersectNodeIDsScalar(probe.data(), probe.size(), right.data(),
                right.size(), lPos.data(), rPos.data());
            scalarNs += timeKernel(processor::intersectNodeIDsScalar, left, right, kIterations);
            gallopNs += timeKernel(processor::intersectNodeIDs, left, right, kIterations);
            batchedNs += timeKernel(processor::intersectNodeIDsBatched, left, right, kIterations);
        }
        std::printf("L=%-4llu R=%-4llu %-6s %8llu %12llu %12llu %12llu %11.2fx %11.2fx\n",
            static_cast<unsigned long long>(config.leftCount),
            static_cast<unsigned long long>(config.rightCount), config.label,
            static_cast<unsigned long long>(matches / 3),
            static_cast<unsigned long long>(scalarNs / 3),
            static_cast<unsigned long long>(gallopNs / 3),
            static_cast<unsigned long long>(batchedNs / 3),
            static_cast<double>(scalarNs) / gallopNs, static_cast<double>(scalarNs) / batchedNs);
    }
}
