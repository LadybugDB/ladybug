#include <limits>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/vector/value_vector.h"
#include "graph_test/private_graph_test.h"
#include "main/connection.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {

class NodeTableArtLookupTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }
};

// Queries never pass a NULL bound or a result limit, so the table is called directly.
TEST_F(NodeTableArtLookupTest, UncommittedRowsHonourNullBoundsAndMaxResults) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX p_v FOR (p:P) ON (p.v);")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: i});")->isSuccess());
    auto* context = getClientContext(*conn);
    auto* transaction = Transaction::Get(*context);
    const auto tableID =
        catalog::Catalog::Get(*context)->getTableCatalogEntry(transaction, "P")->getTableID();
    auto& table = StorageManager::Get(*context)->getTable(tableID)->cast<NodeTable>();
    ValueVector bound(LogicalType::INT64(), MemoryManager::Get(*context));
    bound.state = DataChunkState::getSingleValueDataChunkState();
    constexpr auto noLimit = std::numeric_limits<idx_t>::max();
    std::vector<offset_t> results;

    bound.setValue<int64_t>(0, 2);
    EXPECT_TRUE(table.lookupIndexRange(transaction, "p_v", &bound, 0, true, nullptr, 0, false,
        noLimit, results));
    EXPECT_EQ(results.size(), 4u);
    results.clear();
    EXPECT_TRUE(table.lookupIndexRange(transaction, "p_v", &bound, 0, true, nullptr, 0, false,
        2 /* maxResults */, results));
    EXPECT_EQ(results.size(), 2u);
    results.clear();

    bound.setNull(0, true);
    EXPECT_FALSE(table.lookupIndexRange(transaction, "p_v", &bound, 0, true, nullptr, 0, false,
        noLimit, results));
    EXPECT_FALSE(table.lookupIndexRange(transaction, "p_v", nullptr, 0, false, &bound, 0, true,
        noLimit, results));
    EXPECT_FALSE(table.lookupIndex(transaction, "p_v", &bound, 0, results));
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
}

} // namespace testing
} // namespace lbug
