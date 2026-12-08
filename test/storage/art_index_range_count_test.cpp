#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/vector/value_vector.h"
#include "graph_test/private_graph_test.h"
#include "main/connection.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {

class ArtIndexRangeCountTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    struct Bound {
        double value;
        bool inclusive;
        bool isNull = false;
    };

    // Checks that counting each range gives what scanning it returns, whole and up to a limit.
    void checkCountsMatchScans() {
        auto* context = getClientContext(*conn);
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* transaction = Transaction::Get(*context);
        const auto tableID =
            catalog::Catalog::Get(*context)->getTableCatalogEntry(transaction, "d")->getTableID();
        auto& table = StorageManager::Get(*context)->getTable(tableID)->cast<NodeTable>();
        auto& index = table.getIndex("d_v").value()->cast<ArtPrimaryKeyIndex>();
        auto* memoryManager = MemoryManager::Get(*context);
        const auto inf = std::numeric_limits<double>::infinity();
        const auto nan = std::numeric_limits<double>::quiet_NaN();
        const std::vector<std::pair<std::optional<Bound>, std::optional<Bound>>> ranges{
            {Bound{0.0, true}, std::nullopt}, {Bound{0.0, false}, std::nullopt},
            {std::nullopt, Bound{-0.0, true}}, {std::nullopt, Bound{-0.0, false}},
            {Bound{-0.0, true}, Bound{0.0, true}}, {Bound{-inf, true}, std::nullopt},
            {Bound{inf, false}, std::nullopt}, {std::nullopt, Bound{inf, true}},
            {Bound{nan, true}, std::nullopt}, {Bound{1.5, true}, Bound{-1.5, false}},
            {Bound{0.0, true, true /* isNull */}, std::nullopt},
            {std::nullopt, Bound{0.0, true, true /* isNull */}}};
        for (const auto& [lower, upper] : ranges) {
            ValueVector lowerVector(LogicalType::DOUBLE(), memoryManager);
            ValueVector upperVector(LogicalType::DOUBLE(), memoryManager);
            for (auto [vector, bound] : {std::pair{&lowerVector, lower}, {&upperVector, upper}}) {
                vector->state = DataChunkState::getSingleValueDataChunkState();
                if (bound.has_value()) {
                    vector->setNull(0, bound->isNull);
                    vector->setValue<double>(0, bound->value);
                }
            }
            auto* lowerArg = lower.has_value() ? &lowerVector : nullptr;
            auto* upperArg = upper.has_value() ? &upperVector : nullptr;
            const auto lowerInclusive = lower.has_value() && lower->inclusive;
            const auto upperInclusive = upper.has_value() && upper->inclusive;
            std::vector<offset_t> scanned;
            index.scanPrimaryKeyRange(lowerArg, 0, lowerInclusive, upperArg, 0, upperInclusive,
                std::numeric_limits<idx_t>::max(), scanned, [](offset_t) { return true; });
            EXPECT_EQ(index.countPrimaryKeyRange(lowerArg, 0, lowerInclusive, upperArg, 0,
                          upperInclusive, std::numeric_limits<uint64_t>::max()),
                scanned.size());
            EXPECT_EQ(index.countPrimaryKeyRange(lowerArg, 0, lowerInclusive, upperArg, 0,
                          upperInclusive, 2 /* limit */),
                std::min<uint64_t>(scanned.size(), 2));
        }
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    }
};

TEST_F(ArtIndexRangeCountTest, CountsWhatTheScanReturns) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE d(id INT64, v DOUBLE, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX d_v FOR (x:d) ON (x.v);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND [[1, cast('-inf' AS DOUBLE)], [2, -1.5], [3, -0.0], [4, 0.0], "
                            "[5, 0.0], [6, 1.5], [7, cast('inf' AS DOUBLE)], "
                            "[8, cast('nan' AS DOUBLE)], [9, NULL]] AS r "
                            "CREATE (:d {id: cast(r[1] AS INT64), v: r[2]});")
                    ->isSuccess());
    checkCountsMatchScans();
    if (inMemMode) {
        return;
    }
    // After a reopen the index reads its tree from disk.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    createDBAndConn();
    checkCountsMatchScans();
}

} // namespace testing
} // namespace lbug
