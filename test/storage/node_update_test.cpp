#include "catalog/catalog.h"
#include "graph_test/private_graph_test.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

namespace lbug {
namespace testing {

class NodeUpdateTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    void TearDown() override { EmptyDBTest::TearDown(); }
};

TEST_F(NodeUpdateTest, UpdateSameRow) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE IF NOT EXISTS Product (item STRING, price INT64, "
                            "PRIMARY KEY (item))")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (n:Product {item: 'watch'}) SET n.price = 100")->isSuccess());
    ASSERT_TRUE(
        conn->query("MATCH (n:Product) WHERE n.item = 'watch' SET n.price = 200")->isSuccess());
    ASSERT_TRUE(
        conn->query("MATCH (n:Product) WHERE n.item = 'watch' SET n.price = 300")->isSuccess());
    const auto res = conn->query("MATCH (n:Product) RETURN n.price");
    ASSERT_TRUE(res->isSuccess() && res->hasNext());
    ASSERT_EQ(res->getNext()->getValue(0)->val.int64Val, 300);
}

TEST_F(NodeUpdateTest, UpdateSameRowRedundantly) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE test (id SERIAL PRIMARY KEY, name STRING, prop STRING);")
            ->isSuccess());
    for (auto i = 0u; i < 100; i++) {
        ASSERT_TRUE(conn->query("MERGE (s:test {name: 'chunkFileNames'}) ON MATCH SET "
                                "s.prop=lpad('sss', 1000000, 'x');")
                        ->isSuccess());
    }
}

// Regression test for #1751: no-op property updates (direct self-assignment, computed equal
// values, constant equal values, NULL -> NULL, and MERGE ON MATCH SET) must not mark the table
// dirty or amplify checkpoint writes, while real updates still apply and bump changeEpoch.
TEST_F(NodeUpdateTest, NoOpPropertyUpdatesDoNotDirtyTable) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, payload STRING, tag INT64);")
                    ->isSuccess());
    const std::string pad(1024, 'x');
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 63) AS i CREATE (:N {id: i, payload: '" + pad +
                    "' + CAST(i AS STRING), tag: CASE WHEN i % 2 = 0 THEN NULL ELSE i END});")
            ->isSuccess());
    if (!inMemMode && systemConfig->checkpointThreshold != 0) {
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    }

    auto* context = getClientContext(*conn);
    const auto tableID = catalog::Catalog::Get(*context)
                             ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "N")
                             ->getTableID();
    auto* nodeTable =
        storage::StorageManager::Get(*context)->getTable(tableID)->ptrCast<storage::NodeTable>();
    const auto epochBefore = nodeTable->getChangeEpoch();

    // 1. Direct self-assignment.
    auto res =
        conn->query("MATCH (n:N) WHERE n.id % 4 = 0 SET n.payload = n.payload RETURN count(n);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 16);
    EXPECT_EQ(nodeTable->getChangeEpoch(), epochBefore);

    // 2. Computed no-op (exact DuckDB comparison query from #1751).
    res = conn->query("MATCH (n:N) WHERE n.id % 4 = 0 "
                      "SET n.payload = substring(n.payload, 1, size(n.payload)) RETURN count(n);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 16);
    EXPECT_EQ(nodeTable->getChangeEpoch(), epochBefore);

    // 3. Literal equal-value update and NULL -> NULL update.
    res = conn->query(
        "MATCH (n:N {id: 0}) SET n.payload = '" + pad + "0', n.tag = NULL RETURN count(n);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(nodeTable->getChangeEpoch(), epochBefore);

    // 4. MERGE ON MATCH SET with unchanged value.
    res =
        conn->query("MERGE (n:N {id: 1}) ON MATCH SET n.payload = '" + pad + "1' RETURN count(n);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(nodeTable->getChangeEpoch(), epochBefore);

    // 5. Real update (STRING change and NULL -> non-NULL) must apply and bump changeEpoch.
    res = conn->query(
        "MATCH (n:N {id: 0}) SET n.payload = 'updated', n.tag = 42 RETURN n.payload, n.tag;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    auto tuple = res->getNext();
    EXPECT_EQ(tuple->getValue(0)->getValue<std::string>(), "updated");
    EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 42);
    EXPECT_GT(nodeTable->getChangeEpoch(), epochBefore);

    // Verify persisted value after checkpoint (when disk-backed).
    if (!inMemMode && systemConfig->checkpointThreshold != 0) {
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    }
    res = conn->query("MATCH (n:N {id: 0}) RETURN n.payload, n.tag;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    tuple = res->getNext();
    EXPECT_EQ(tuple->getValue(0)->getValue<std::string>(), "updated");
    EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 42);
}

} // namespace testing
} // namespace lbug
