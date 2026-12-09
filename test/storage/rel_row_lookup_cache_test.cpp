#include <vector>

#include "gtest/gtest.h"
#include "storage/table/rel_row_lookup_cache.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace testing {

using Cache = RelRowLookupCache;

static constexpr uint64_t HALF_CAP = Cache::MAX_NUM_CACHED_ROWS / 2;

static std::vector<Cache::Row> makeRows(uint64_t numRows) {
    std::vector<Cache::Row> rows(numRows);
    for (uint64_t i = 0; i < numRows; i++) {
        rows[i] = {i, i, CSRNodeGroupScanSource::COMMITTED_PERSISTENT};
    }
    return rows;
}

TEST(RelRowLookupCacheTest, SameNodeOfTwoTableDataHasTwoEntries) {
    Cache cache;
    const auto first = Cache::newTableDataID();
    const auto second = Cache::newTableDataID();
    ASSERT_NE(first, 0u);
    ASSERT_NE(first, second);
    auto& firstEntry = cache.getEntry(first, 7, 0);
    cache.setRows(firstEntry, makeRows(3));
    auto& secondEntry = cache.getEntry(second, 7, 0);
    EXPECT_NE(&secondEntry, &firstEntry);
    EXPECT_FALSE(secondEntry.built);
    EXPECT_EQ(&cache.getEntry(first, 7, 0), &firstEntry);
    EXPECT_TRUE(firstEntry.built);
}

TEST(RelRowLookupCacheTest, NewAppendVersionResetsEntry) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    auto& entry = cache.getEntry(id, 7, 0);
    entry.numLookups = 5;
    entry.numRowsScanned = 100;
    cache.setRows(entry, makeRows(3));
    auto& reset = cache.getEntry(id, 7, 1);
    EXPECT_EQ(&reset, &entry);
    EXPECT_FALSE(reset.built);
    EXPECT_TRUE(reset.rows.empty());
    EXPECT_EQ(reset.numLookups, 0u);
    EXPECT_EQ(reset.numRowsScanned, 0u);
    EXPECT_EQ(reset.appendVersion, 1u);
}

TEST(RelRowLookupCacheTest, FullCacheReusesLeastRecentlyUsedSlot) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    std::vector<Cache::Entry*> entries;
    for (offset_t node = 0; node < Cache::MAX_NUM_ENTRIES; node++) {
        entries.push_back(&cache.getEntry(id, node, 0));
    }
    cache.getEntry(id, 0, 0);
    EXPECT_EQ(&cache.getEntry(id, Cache::MAX_NUM_ENTRIES, 0), entries[1]);
    EXPECT_EQ(&cache.getEntry(id, 0, 0), entries[0]);
}

TEST(RelRowLookupCacheTest, RowCapEvictsLeastRecentlyUsedList) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    auto& first = cache.getEntry(id, 1, 0);
    cache.setRows(first, makeRows(HALF_CAP));
    auto& second = cache.getEntry(id, 2, 0);
    cache.setRows(second, makeRows(HALF_CAP));
    cache.getEntry(id, 1, 0);
    auto& third = cache.getEntry(id, 3, 0);
    cache.setRows(third, makeRows(HALF_CAP));
    EXPECT_TRUE(first.built);
    EXPECT_FALSE(second.built);
    EXPECT_TRUE(second.rows.empty());
    EXPECT_TRUE(third.built);
}

TEST(RelRowLookupCacheTest, EvictedListRestartsItsCounters) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    auto& first = cache.getEntry(id, 1, 0);
    first.numLookups = Cache::LOOKUPS_BEFORE_BUILD;
    first.numRowsScanned = Cache::ROWS_SCANNED_BEFORE_BUILD;
    cache.setRows(first, makeRows(HALF_CAP + 1));
    auto& second = cache.getEntry(id, 2, 0);
    cache.setRows(second, makeRows(HALF_CAP));
    EXPECT_FALSE(first.built);
    EXPECT_FALSE(first.shouldBuild());
    EXPECT_EQ(first.numLookups, 0u);
    EXPECT_EQ(first.numRowsScanned, 0u);
}

TEST(RelRowLookupCacheTest, RowCapEvictsListsUntilTheNewOneFits) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    std::vector<Cache::Entry*> quarters;
    for (offset_t node = 1; node <= 3; node++) {
        quarters.push_back(&cache.getEntry(id, node, 0));
        cache.setRows(*quarters.back(), makeRows(HALF_CAP / 2));
    }
    auto& threeQuarters = cache.getEntry(id, 4, 0);
    cache.setRows(threeQuarters, makeRows(HALF_CAP + HALF_CAP / 2));
    EXPECT_FALSE(quarters[0]->built);
    EXPECT_FALSE(quarters[1]->built);
    EXPECT_TRUE(quarters[2]->built);
    EXPECT_TRUE(threeQuarters.built);
}

TEST(RelRowLookupCacheTest, ResetEntryReleasesItsRowsFromTheCap) {
    Cache cache;
    const auto id = Cache::newTableDataID();
    auto& first = cache.getEntry(id, 1, 0);
    cache.setRows(first, makeRows(HALF_CAP));
    auto& second = cache.getEntry(id, 2, 0);
    cache.setRows(second, makeRows(HALF_CAP));
    cache.getEntry(id, 1, 1);
    auto& third = cache.getEntry(id, 3, 0);
    cache.setRows(third, makeRows(HALF_CAP));
    EXPECT_TRUE(second.built);
    EXPECT_TRUE(third.built);
}

} // namespace testing
} // namespace lbug
