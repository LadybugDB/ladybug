#include <algorithm>
#include <cmath>
#include <optional>
#include <random>

#include "common/data_chunk/data_chunk_state.h"
#include "common/system_config.h"
#include "common/vector/value_vector.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "processor/operator/order_by/top_k.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace lbug;
using namespace lbug::common;
using namespace lbug::processor;

namespace {

struct Row {
    std::optional<int64_t> a;
    std::optional<double> b;
};

// ORDER BY order of one key: NULL after every value, NaN after every other value, -0.0 = 0.0.
template<typename T>
int compareAsc(const std::optional<T>& left, const std::optional<T>& right) {
    if (!left || !right) {
        return static_cast<int>(!left) - static_cast<int>(!right);
    }
    if constexpr (std::is_floating_point_v<T>) {
        if (std::isnan(*left) || std::isnan(*right)) {
            return static_cast<int>(std::isnan(*left)) - static_cast<int>(std::isnan(*right));
        }
    }
    return (*left > *right) - (*left < *right);
}

bool sortsBefore(const Row& left, const Row& right, bool ascA, bool ascB) {
    auto a = compareAsc(left.a, right.a) * (ascA ? 1 : -1);
    if (a != 0) {
        return a < 0;
    }
    return compareAsc(left.b, right.b) * (ascB ? 1 : -1) < 0;
}

Row randomRow(std::mt19937& rng) {
    static const double specials[] = {NAN, INFINITY, -INFINITY, 0.0, -0.0, 1.5, -1.5};
    Row row;
    if (rng() % 10 != 0) {
        row.a = static_cast<int64_t>(rng() % 41) - 20;
    }
    if (rng() % 10 != 0) {
        row.b = rng() % 3 == 0 ? specials[rng() % 7] : static_cast<double>(rng() % 21) - 10;
    }
    return row;
}

void setRow(ValueVector& a, ValueVector& b, const Row& row) {
    auto pos = a.state->getSelVector()[0];
    a.setNull(pos, !row.a);
    if (row.a) {
        a.setValue(pos, *row.a);
    }
    b.setNull(pos, !row.b);
    if (row.b) {
        b.setValue(pos, *row.b);
    }
}

} // namespace

// Every answer of tryInsert must match a sorted list of the rows seen so far: a row gets in
// exactly when it sorts before the capacity-th best of them.
TEST(TopKKeyHeapTest, AdmitsExactlyTheRowsBeforeTheKthBest) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    auto state = DataChunkState::getSingleValueDataChunkState();
    ValueVector a(LogicalType::INT64(), mm);
    ValueVector b(LogicalType::DOUBLE(), mm);
    a.setState(state);
    b.setState(state);
    std::vector<ValueVector*> keyVectors{&a, &b};
    std::vector<LogicalType> keyTypes;
    keyTypes.push_back(LogicalType::INT64());
    keyTypes.push_back(LogicalType::DOUBLE());
    for (auto ascA : {true, false}) {
        for (auto ascB : {true, false}) {
            for (uint64_t capacity : {1, 2, 3, 7, 64}) {
                TopKKeyHeap heap(keyTypes, {ascA, ascB}, capacity);
                std::vector<Row> seen;
                std::mt19937 rng(capacity);
                for (auto i = 0u; i < 3000; i++) {
                    auto row = randomRow(rng);
                    auto isBefore = [&](const Row& left, const Row& right) {
                        return sortsBefore(left, right, ascA, ascB);
                    };
                    auto expected = seen.size() < capacity || isBefore(row, seen[capacity - 1]);
                    setRow(a, b, row);
                    ASSERT_EQ(heap.tryInsert(keyVectors), expected)
                        << "ascA " << ascA << " ascB " << ascB << " capacity " << capacity
                        << " row " << i;
                    seen.insert(std::upper_bound(seen.begin(), seen.end(), row, isBefore), row);
                }
            }
        }
    }
}

TEST(TopKKeyHeapTest, OnlyFixedSizeKeysAndSmallLimits) {
    std::vector<LogicalType> fixed;
    fixed.push_back(LogicalType::INT64());
    fixed.push_back(LogicalType::TIMESTAMP());
    std::vector<LogicalType> withString;
    withString.push_back(LogicalType::INT64());
    withString.push_back(LogicalType::STRING());
    EXPECT_TRUE(TopKKeyHeap::canUse(fixed, 0 /* skip */, 20 /* limit */));
    EXPECT_FALSE(TopKKeyHeap::canUse(withString, 0, 20));
    EXPECT_FALSE(TopKKeyHeap::canUse(fixed, 0, 0));
    EXPECT_FALSE(TopKKeyHeap::canUse({} /* keyTypes */, 0, 20));
    constexpr auto maxCapacity = OrderByConfig::MIN_SIZE_TO_REDUCE;
    EXPECT_TRUE(TopKKeyHeap::canUse(fixed, maxCapacity - 20, 20));
    EXPECT_FALSE(TopKKeyHeap::canUse(fixed, maxCapacity - 20, 21));
    EXPECT_FALSE(TopKKeyHeap::canUse(fixed, UINT64_MAX, 20));
}
