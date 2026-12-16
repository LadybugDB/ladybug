#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "graph_test/private_graph_test.h"
#include "main/connection.h"
#include "storage/index/hash_index.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {

class CatalogMVCCIndexGCTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    static void execOK(Connection& c, const std::string& q) {
        auto res = c.query(q);
        ASSERT_TRUE(res->isSuccess()) << q << " failed: " << res->getErrorMessage();
    }

    static std::vector<std::string> queryStrings(Connection& c, const std::string& q) {
        auto res = c.query(q);
        EXPECT_TRUE(res->isSuccess()) << q << " failed: " << res->getErrorMessage();
        if (!res->isSuccess()) {
            return {};
        }
        return TestHelper::convertResultToString(*res, true /* checkOutputOrder */);
    }

    NodeTable* getNodeTable(const std::string& name) {
        auto* catalog = database->getCatalog();
        auto* entry = catalog->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, name);
        return database->getStorageManager()->getTable(entry->getTableID())->ptrCast<NodeTable>();
    }
};

TEST_F(CatalogMVCCIndexGCTest, RollbackCreateAndDropArtAndPKIndex) {
    execOK(*conn, "CREATE NODE TABLE T(id INT64 PRIMARY KEY, v INT64);");
    execOK(*conn, "CREATE (:T {id: 1, v: 10}), (:T {id: 2, v: 20}), (:T {id: 3, v: 30});");
    execOK(*conn, "CHECKPOINT;");

    auto& registry = database->getStorageManager()->getIndexRegistry();
    auto* table = getNodeTable("T");
    const auto baseTableIndexCount = registry.getTableIndexCount();
    ASSERT_NE(table->tryGetPKIndex(), nullptr);

    // 1. Rollback CREATE ART INDEX leaves zero catalog, NodeTable, or IndexRegistry orphans.
    execOK(*conn, "BEGIN TRANSACTION;");
    execOK(*conn, "CREATE ART INDEX idx_v FOR (t:T) ON (t.v);");
    EXPECT_EQ(registry.getTableIndexCount(), baseTableIndexCount + 1);
    EXPECT_EQ(queryStrings(*conn, "MATCH (t:T) WHERE t.v = 20 RETURN t.id;"),
        std::vector<std::string>{"2"});
    execOK(*conn, "ROLLBACK;");

    EXPECT_EQ(registry.getTableIndexCount(), baseTableIndexCount);
    EXPECT_FALSE(table->getIndex("idx_v").has_value());
    EXPECT_FALSE(database->getCatalog()->containsIndex(&DUMMY_CHECKPOINT_TRANSACTION,
        table->getTableID(), "idx_v"));

    // 2. Now commit CREATE ART INDEX, then roll back DROP INDEX on both idx_v and built-in _PK.
    execOK(*conn, "CREATE ART INDEX idx_v FOR (t:T) ON (t.v);");
    EXPECT_EQ(registry.getTableIndexCount(), baseTableIndexCount + 1);
    ASSERT_TRUE(table->getIndex("idx_v").has_value());

    execOK(*conn, "BEGIN TRANSACTION;");
    execOK(*conn, "DROP INDEX T.idx_v;");
    execOK(*conn, "DROP INDEX T._PK;");
    execOK(*conn, "ROLLBACK;");

    EXPECT_TRUE(table->getIndex("idx_v").has_value());
    EXPECT_NE(table->tryGetPKIndex(), nullptr);
    EXPECT_EQ(registry.getTableIndexCount(), baseTableIndexCount + 1);
    EXPECT_EQ(registry.getRetiredTableIndexCount(), 0u);
    EXPECT_EQ(queryStrings(*conn, "MATCH (t:T) WHERE t.id = 2 RETURN t.v;"),
        std::vector<std::string>{"20"});
    EXPECT_EQ(queryStrings(*conn, "MATCH (t:T) WHERE t.v = 30 RETURN t.id;"),
        std::vector<std::string>{"3"});

    // 3. Drop + recreate same-name index in one transaction, then roll back -> original restored.
    execOK(*conn, "BEGIN TRANSACTION;");
    execOK(*conn, "DROP INDEX T.idx_v;");
    execOK(*conn, "CREATE ART INDEX idx_v FOR (t:T) ON (t.v);");
    execOK(*conn, "ROLLBACK;");

    EXPECT_TRUE(table->getIndex("idx_v").has_value());
    EXPECT_EQ(registry.getTableIndexCount(), baseTableIndexCount + 1);
    EXPECT_EQ(queryStrings(*conn, "MATCH (t:T) WHERE t.v = 10 RETURN t.id;"),
        std::vector<std::string>{"1"});
}

TEST_F(CatalogMVCCIndexGCTest, RollbackCreateAndDropUniqueConstraint) {
    execOK(*conn, "CREATE NODE TABLE U(id INT64 PRIMARY KEY, email STRING);");
    execOK(*conn, "CREATE (:U {id: 1, email: 'a@x'}), (:U {id: 2, email: 'b@x'});");
    auto& registry = database->getStorageManager()->getIndexRegistry();
    EXPECT_EQ(registry.getConstraintIndexCount(), 0u);

    // 1. Rollback CREATE CONSTRAINT removes physical index from IndexRegistry cleanly.
    execOK(*conn, "BEGIN TRANSACTION;");
    execOK(*conn, "CREATE CONSTRAINT u_email FOR (u:U) REQUIRE u.email IS UNIQUE;");
    EXPECT_EQ(registry.getConstraintIndexCount(), 1u);
    execOK(*conn, "ROLLBACK;");

    EXPECT_EQ(registry.getConstraintIndexCount(), 0u);
    EXPECT_FALSE(
        database->getCatalog()->containsConstraint(&DUMMY_CHECKPOINT_TRANSACTION, "u_email"));

    // 2. Commit CREATE CONSTRAINT, then roll back DROP CONSTRAINT -> duplicates still rejected.
    execOK(*conn, "CREATE CONSTRAINT u_email FOR (u:U) REQUIRE u.email IS UNIQUE;");
    EXPECT_EQ(registry.getConstraintIndexCount(), 1u);

    execOK(*conn, "BEGIN TRANSACTION;");
    execOK(*conn, "DROP CONSTRAINT u_email;");
    execOK(*conn, "ROLLBACK;");

    EXPECT_EQ(registry.getConstraintIndexCount(), 1u);
    auto dupRes = conn->query("CREATE (:U {id: 3, email: 'a@x'});");
    EXPECT_FALSE(dupRes->isSuccess());

    // 3. Commit DROP CONSTRAINT + CHECKPOINT -> reclaimed from IndexRegistry.
    execOK(*conn, "DROP CONSTRAINT u_email;");
    execOK(*conn, "CHECKPOINT;");
    EXPECT_EQ(registry.getConstraintIndexCount(), 0u);
    EXPECT_EQ(registry.getRetiredConstraintIndexCount(), 0u);
    execOK(*conn, "CREATE (:U {id: 3, email: 'a@x'});");
}

TEST_F(CatalogMVCCIndexGCTest, ConcurrentReaderSnapshotIsolationAcrossDropIndexAndConstraint) {
    execOK(*conn, "CREATE NODE TABLE S(id INT64 PRIMARY KEY, k INT64, tag STRING);");
    execOK(*conn, "CREATE (:S {id: 1, k: 100, tag: 't1'}), (:S {id: 2, k: 200, tag: 't2'}), "
                  "(:S {id: 3, k: 300, tag: 't3'});");
    execOK(*conn, "CREATE ART INDEX idx_k FOR (s:S) ON (s.k);");
    execOK(*conn, "CREATE CONSTRAINT s_tag FOR (s:S) REQUIRE s.tag IS UNIQUE;");
    execOK(*conn, "CHECKPOINT;");

    auto& registry = database->getStorageManager()->getIndexRegistry();
    ASSERT_EQ(registry.getConstraintIndexCount(), 1u);
    ASSERT_EQ(registry.getRetiredTableIndexCount(), 0u);

    // Open reader BEFORE DROP INDEX + DROP CONSTRAINT.
    Connection reader(database.get());
    execOK(reader, "BEGIN TRANSACTION READ ONLY;");
    EXPECT_EQ(queryStrings(reader, "MATCH (s:S) WHERE s.k = 200 RETURN s.id;"),
        std::vector<std::string>{"2"});

    // Writer drops both the ART index and the UNIQUE constraint, then runs a pinned CHECKPOINT.
    execOK(*conn, "DROP INDEX S.idx_k;");
    execOK(*conn, "DROP CONSTRAINT s_tag;");
    execOK(*conn, "CHECKPOINT;");

    // Retired indexes stay pinned while the older reader is open.
    EXPECT_GE(registry.getRetiredTableIndexCount(), 1u);
    EXPECT_GE(registry.getRetiredConstraintIndexCount(), 1u);

    // Reader continues querying through its snapshot safely without crashing.
    EXPECT_EQ(queryStrings(reader, "MATCH (s:S) WHERE s.k = 300 RETURN s.tag;"),
        std::vector<std::string>{"t3"});
    EXPECT_EQ(queryStrings(reader, "MATCH (s:S) WHERE s.k >= 100 AND s.k <= 200 RETURN s.id "
                                   "ORDER BY s.id;"),
        (std::vector<std::string>{"1", "2"}));
    execOK(reader, "COMMIT;");

    // Once the reader closes, an unpinned CHECKPOINT reclaims both retired indexes.
    execOK(*conn, "CHECKPOINT;");
    EXPECT_EQ(registry.getRetiredTableIndexCount(), 0u);
    EXPECT_EQ(registry.getRetiredConstraintIndexCount(), 0u);
    EXPECT_EQ(registry.getConstraintIndexCount(), 0u);
}

TEST_F(CatalogMVCCIndexGCTest, CatalogSetHorizonPruningBoundsVersionChains) {
    execOK(*conn, "CREATE NODE TABLE P(id INT64 PRIMARY KEY, x INT64);");
    execOK(*conn, "CHECKPOINT;");

    auto* catalog = database->getCatalog();
    const auto baselineNodes = catalog->getTotalVersionChainNodes();

    // Run 30 DDL cycles with checkpoints: pruned version chains must stay bounded, not grow
    // linearly with the number of DDL cycles.
    for (int i = 0; i < 30; ++i) {
        execOK(*conn, "ALTER TABLE P ADD tmp INT64 DEFAULT 0;");
        execOK(*conn, "CREATE ART INDEX idx_tmp FOR (p:P) ON (p.tmp);");
        execOK(*conn, "CREATE CONSTRAINT c_tmp FOR (p:P) REQUIRE p.tmp IS UNIQUE;");
        execOK(*conn, "DROP CONSTRAINT c_tmp;");
        execOK(*conn, "DROP INDEX P.idx_tmp;");
        execOK(*conn, "ALTER TABLE P DROP tmp;");
        execOK(*conn, "CHECKPOINT;");
    }
    const auto afterCyclesNodes = catalog->getTotalVersionChainNodes();
    EXPECT_LE(afterCyclesNodes, baselineNodes + 2)
        << "Expected CatalogSet horizon pruning to bound version chain nodes (baseline="
        << baselineNodes << ", afterCycles=" << afterCyclesNodes << ")";

    // Verify a pinning reader preserves its pre-DDL catalog version across a pinned CHECKPOINT,
    // and that a subsequent unpinned CHECKPOINT reclaims the obsolete versions.
    execOK(*conn, "CREATE (:P {id: 1, x: 7});");
    execOK(*conn, "CHECKPOINT;");

    Connection reader(database.get());
    execOK(reader, "BEGIN TRANSACTION READ ONLY;");
    EXPECT_EQ(queryStrings(reader, "MATCH (p:P) RETURN p.x;"), std::vector<std::string>{"7"});

    execOK(*conn, "ALTER TABLE P ADD y INT64 DEFAULT 99;");
    execOK(*conn, "ALTER TABLE P DROP y;");
    execOK(*conn, "CHECKPOINT;");
    const auto pinnedNodes = catalog->getTotalVersionChainNodes();
    EXPECT_GT(pinnedNodes, baselineNodes);

    // Reader still reads cleanly using its retained catalog snapshot.
    EXPECT_EQ(queryStrings(reader, "MATCH (p:P) RETURN p.x;"), std::vector<std::string>{"7"});
    execOK(reader, "COMMIT;");

    execOK(*conn, "CHECKPOINT;");
    EXPECT_LE(catalog->getTotalVersionChainNodes(), baselineNodes + 2);
}

TEST_F(CatalogMVCCIndexGCTest, HashIndexCheckpointVacuumsDeletedPKEntriesPastHorizon) {
    execOK(*conn, "CREATE NODE TABLE H(id INT64 PRIMARY KEY, val INT64);");
    execOK(*conn, "UNWIND range(0, 199) AS i CREATE (:H {id: i, val: i * 10});");
    execOK(*conn, "CHECKPOINT;");

    auto* table = getNodeTable("H");
    auto* pkIndex = table->tryGetPKIndex();
    ASSERT_NE(pkIndex, nullptr);
    EXPECT_EQ(pkIndex->getTotalPersistentEntries(), 200u);

    // Pin a reader before deleting 100 rows.
    Connection reader(database.get());
    execOK(reader, "BEGIN TRANSACTION READ ONLY;");
    EXPECT_EQ(queryStrings(reader, "MATCH (h:H {id: 42}) RETURN h.val;"),
        std::vector<std::string>{"420"});

    execOK(*conn, "MATCH (h:H) WHERE h.id < 100 DELETE h;");
    execOK(*conn, "CHECKPOINT;");

    // While reader is open, deleted PK entries must remain in persistent hash slots.
    EXPECT_EQ(pkIndex->getTotalPersistentEntries(), 200u);
    EXPECT_EQ(queryStrings(reader, "MATCH (h:H {id: 42}) RETURN h.val;"),
        std::vector<std::string>{"420"});
    EXPECT_EQ(queryStrings(reader, "MATCH (h:H) RETURN count(h);"),
        std::vector<std::string>{"200"});
    execOK(reader, "COMMIT;");

    // Now run an unpinned CHECKPOINT with no new mutations: dead PK entries must be vacuumed.
    execOK(*conn, "CHECKPOINT;");
    EXPECT_EQ(pkIndex->getTotalPersistentEntries(), 100u);
    EXPECT_EQ(queryStrings(*conn, "MATCH (h:H {id: 42}) RETURN h.val;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*conn, "MATCH (h:H {id: 150}) RETURN h.val;"),
        std::vector<std::string>{"1500"});
    EXPECT_EQ(queryStrings(*conn, "MATCH (h:H) RETURN count(h);"), std::vector<std::string>{"100"});

    // Reopen database from disk to verify vacuumed persistent hash index survives restart.
    conn.reset();
    database.reset();
    createDBAndConn();
    auto* reopenedTable = getNodeTable("H");
    auto* reopenedPK = reopenedTable->tryGetPKIndex();
    ASSERT_NE(reopenedPK, nullptr);
    EXPECT_EQ(reopenedPK->getTotalPersistentEntries(), 100u);
    EXPECT_EQ(queryStrings(*conn, "MATCH (h:H {id: 199}) RETURN h.val;"),
        std::vector<std::string>{"1990"});
    EXPECT_EQ(queryStrings(*conn, "MATCH (h:H {id: 0}) RETURN h.val;"), std::vector<std::string>{});
}

} // namespace testing
} // namespace lbug
