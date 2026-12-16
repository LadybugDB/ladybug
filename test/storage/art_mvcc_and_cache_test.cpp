#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/vector/value_vector.h"
#include "graph_test/private_graph_test.h"
#include "main/connection.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/index/in_mem_hash_index.h"
#include "storage/overflow_file.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {

class ArtMVCCAndCacheTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    static std::vector<std::string> queryStrings(Connection& c, const std::string& q) {
        auto res = c.query(q);
        EXPECT_TRUE(res->isSuccess()) << q << " failed: " << res->getErrorMessage();
        if (!res->isSuccess()) {
            return {};
        }
        return TestHelper::convertResultToString(*res, true /* checkOutputOrder */);
    }

    static uint64_t countArtIntKey(ArtPrimaryKeyIndex& index, MemoryManager* mm, int64_t key) {
        ValueVector vec(LogicalType::INT64(), mm);
        vec.state = DataChunkState::getSingleValueDataChunkState();
        vec.setValue<int64_t>(0, key);
        return index.countKey(&vec, 0);
    }

    static uint64_t countArtStringKey(ArtPrimaryKeyIndex& index, MemoryManager* mm,
        const std::string& key) {
        ValueVector vec(LogicalType::STRING(), mm);
        vec.state = DataChunkState::getSingleValueDataChunkState();
        vec.setValue(0, key);
        return index.countKey(&vec, 0);
    }
};

TEST_F(ArtMVCCAndCacheTest, PKArtDeleteReinsertSnapshotIsolationAndCheckpointPruning) {
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE P(id INT64, val STRING, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX p_pk FOR (p:P) ON (p.id);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i "
                            "CREATE (:P {id: i, val: 'v' + cast(i AS STRING)});")
                    ->isSuccess());

    auto reader = std::make_unique<Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    EXPECT_EQ(queryStrings(*reader, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
        std::vector<std::string>{"v1"});
    EXPECT_EQ(queryStrings(*reader,
                  "MATCH (p:P) WHERE p.id >= 1 AND p.id <= 2 RETURN p.id, p.val ORDER BY p.id;"),
        (std::vector<std::string>{"1|v1", "2|v2"}));

    // Delete and reinsert PK=1 while reader holds an older snapshot.
    ASSERT_TRUE(conn->query("MATCH (p:P) WHERE p.id = 1 DELETE p;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 1, val: 'v1_new'});")->isSuccess());

    // Reader must still see the old row version via both PK lookup and PK range scan.
    EXPECT_EQ(queryStrings(*reader, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
        std::vector<std::string>{"v1"});
    EXPECT_EQ(queryStrings(*reader,
                  "MATCH (p:P) WHERE p.id >= 1 AND p.id <= 2 RETURN p.id, p.val ORDER BY p.id;"),
        (std::vector<std::string>{"1|v1", "2|v2"}));

    // New queries must see the reinserted row version.
    EXPECT_EQ(queryStrings(*conn, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
        std::vector<std::string>{"v1_new"});
    EXPECT_EQ(queryStrings(*conn,
                  "MATCH (p:P) WHERE p.id >= 1 AND p.id <= 2 RETURN p.id, p.val ORDER BY p.id;"),
        (std::vector<std::string>{"1|v1_new", "2|v2"}));

    auto getArtPKIndex = [&]() -> ArtPrimaryKeyIndex& {
        auto* ctx = getClientContext(*conn);
        EXPECT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* txn = Transaction::Get(*ctx);
        const auto tableID =
            catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "P")->getTableID();
        auto& table = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        auto& idx = table.getIndex("p_pk").value()->cast<ArtPrimaryKeyIndex>();
        EXPECT_TRUE(conn->query("COMMIT;")->isSuccess());
        return idx;
    };

    if (!inMemMode) {
        // Pinned checkpoint while reader is open must retain the older offset for reader.
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        EXPECT_EQ(queryStrings(*reader, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
            std::vector<std::string>{"v1"});
        EXPECT_EQ(queryStrings(*conn, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
            std::vector<std::string>{"v1_new"});
        auto* mm = MemoryManager::Get(*getClientContext(*conn));
        EXPECT_EQ(countArtIntKey(getArtPKIndex(), mm, 1), 2u);
    }

    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());

    if (!inMemMode) {
        // Unpinned checkpoint after reader drains must prune the dead offset.
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        auto* mm = MemoryManager::Get(*getClientContext(*conn));
        EXPECT_EQ(countArtIntKey(getArtPKIndex(), mm, 1), 1u);
        EXPECT_EQ(queryStrings(*conn, "MATCH (p:P) WHERE p.id = 1 RETURN p.val;"),
            std::vector<std::string>{"v1_new"});
    }
}

TEST_F(ArtMVCCAndCacheTest, SecondaryArtUpdateDeleteSnapshotIsolationAndCheckpointPruning) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE S(id INT64, tag STRING, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 500) AS i "
                            "CREATE (:S {id: i, tag: 't' + cast(i AS STRING)});")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX s_tag FOR (s:S) ON (s.tag);")->isSuccess());

    auto reader = std::make_unique<Connection>(database.get());
    auto writer = std::make_unique<Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(writer->query("BEGIN TRANSACTION;")->isSuccess());

    // Writer updates id=1, deletes id=2, and toggles id=3 ('t3' -> 'temp3' -> 't3').
    ASSERT_TRUE(writer->query("MATCH (s:S) WHERE s.id = 1 SET s.tag = 'u1';")->isSuccess());
    ASSERT_TRUE(writer->query("MATCH (s:S) WHERE s.id = 2 DELETE s;")->isSuccess());
    ASSERT_TRUE(writer->query("MATCH (s:S) WHERE s.id = 3 SET s.tag = 'temp3';")->isSuccess());
    ASSERT_TRUE(writer->query("MATCH (s:S) WHERE s.id = 3 SET s.tag = 't3';")->isSuccess());

    // While writer is uncommitted: reader suffers neither dirty erase nor dirty read.
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't1' RETURN s.id;"),
        std::vector<std::string>{"1"});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't2' RETURN s.id;"),
        std::vector<std::string>{"2"});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 'u1' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 'temp3' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't3' RETURN s.id;"),
        std::vector<std::string>{"3"});

    // Writer sees its own writes.
    EXPECT_EQ(queryStrings(*writer, "MATCH (s:S) WHERE s.tag = 'u1' RETURN s.id;"),
        std::vector<std::string>{"1"});
    EXPECT_EQ(queryStrings(*writer, "MATCH (s:S) WHERE s.tag = 't1' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*writer, "MATCH (s:S) WHERE s.tag = 't2' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*writer, "MATCH (s:S) WHERE s.tag = 't3' RETURN s.id;"),
        std::vector<std::string>{"3"});

    // Direct storage range lookup on secondary ART must deduplicate offsets and honor MVCC.
    auto checkRangeScan = [&](Connection& c, bool expectRow1UnderU1, bool expectRow2) {
        auto* ctx = getClientContext(c);
        auto* txn = Transaction::Get(*ctx);
        const auto tableID =
            catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "S")->getTableID();
        auto& table = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        auto* mm = MemoryManager::Get(*ctx);
        ValueVector lower(LogicalType::STRING(), mm);
        ValueVector upper(LogicalType::STRING(), mm);
        lower.state = DataChunkState::getSingleValueDataChunkState();
        upper.state = DataChunkState::getSingleValueDataChunkState();
        lower.setValue(0, std::string("t1"));
        upper.setValue(0, std::string("u9"));
        std::vector<offset_t> results;
        ASSERT_TRUE(table.lookupIndexRange(txn, "s_tag", &lower, 0, true, &upper, 0, true,
            std::numeric_limits<idx_t>::max(), results));
        // No duplicate offsets even though id=1 has both 't1' and 'u1' in the append-only tree.
        auto sorted = results;
        std::sort(sorted.begin(), sorted.end());
        EXPECT_EQ(std::unique(sorted.begin(), sorted.end()), sorted.end());
        // Row offsets for id=1,2,3 are 0,1,2.
        EXPECT_EQ(std::count(results.begin(), results.end(), offset_t{0}), 1);
        EXPECT_EQ(std::count(results.begin(), results.end(), offset_t{1}), expectRow2 ? 1 : 0);
        EXPECT_EQ(std::count(results.begin(), results.end(), offset_t{2}), 1);

        // Narrow range ['u0', 'u9'] should match id=1 only for snapshots that see 'u1'.
        lower.setValue(0, std::string("u0"));
        results.clear();
        table.lookupIndexRange(txn, "s_tag", &lower, 0, true, &upper, 0, true,
            std::numeric_limits<idx_t>::max(), results);
        EXPECT_EQ(results.size(), expectRow1UnderU1 ? 1u : 0u);
    };
    checkRangeScan(*reader, false /* expectRow1UnderU1 */, true /* expectRow2 */);
    checkRangeScan(*writer, true /* expectRow1UnderU1 */, false /* expectRow2 */);

    ASSERT_TRUE(writer->query("COMMIT;")->isSuccess());

    // After writer commits, reader STILL sees the pre-commit snapshot.
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't1' RETURN s.id;"),
        std::vector<std::string>{"1"});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't2' RETURN s.id;"),
        std::vector<std::string>{"2"});
    EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 'u1' RETURN s.id;"),
        std::vector<std::string>{});
    checkRangeScan(*reader, false /* expectRow1UnderU1 */, true /* expectRow2 */);

    // New reader sees committed writes.
    EXPECT_EQ(queryStrings(*conn, "MATCH (s:S) WHERE s.tag = 't1' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*conn, "MATCH (s:S) WHERE s.tag = 't2' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*conn, "MATCH (s:S) WHERE s.tag = 'u1' RETURN s.id;"),
        std::vector<std::string>{"1"});
    EXPECT_EQ(queryStrings(*conn, "MATCH (s:S) WHERE s.tag = 'temp3' RETURN s.id;"),
        std::vector<std::string>{});
    EXPECT_EQ(queryStrings(*conn, "MATCH (s:S) WHERE s.tag = 't3' RETURN s.id;"),
        std::vector<std::string>{"3"});

    if (!inMemMode) {
        // Pinned checkpoint while reader is open must preserve old keys for reader.
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't1' RETURN s.id;"),
            std::vector<std::string>{"1"});
        EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 't2' RETURN s.id;"),
            std::vector<std::string>{"2"});
        EXPECT_EQ(queryStrings(*reader, "MATCH (s:S) WHERE s.tag = 'u1' RETURN s.id;"),
            std::vector<std::string>{});
    }

    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());

    if (!inMemMode) {
        // Unpinned checkpoint prunes dead and superseded entries from the secondary ART.
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        auto* ctx = getClientContext(*conn);
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* txn = Transaction::Get(*ctx);
        const auto tableID =
            catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "S")->getTableID();
        auto& table = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        auto& artIndex = table.getIndex("s_tag").value()->cast<ArtPrimaryKeyIndex>();
        auto* mm = MemoryManager::Get(*ctx);
        EXPECT_EQ(countArtStringKey(artIndex, mm, "t1"), 0u);
        EXPECT_EQ(countArtStringKey(artIndex, mm, "t2"), 0u);
        EXPECT_EQ(countArtStringKey(artIndex, mm, "temp3"), 0u);
        EXPECT_EQ(countArtStringKey(artIndex, mm, "u1"), 1u);
        EXPECT_EQ(countArtStringKey(artIndex, mm, "t3"), 1u);
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    }
}

TEST_F(ArtMVCCAndCacheTest, UpdateRegistersTableWriterAgainstCreateConstraint) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE U(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:U {id: 1, v: 10}), (:U {id: 2, v: 20});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE E(FROM U TO U, w INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:U {id: 1}), (b:U {id: 2}) "
                            "CREATE (a)-[:E {w: 10}]->(b), (b)-[:E {w: 20}]->(a);")
                    ->isSuccess());

    auto writer = std::make_unique<Connection>(database.get());
    auto ddlConn = std::make_unique<Connection>(database.get());

    // Concurrent NodeTable::update + CREATE CONSTRAINT must conflict.
    ASSERT_TRUE(writer->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(writer->query("MATCH (u:U {id: 1}) SET u.v = 20;")->isSuccess());
    auto nodeConstraintRes =
        ddlConn->query("CREATE CONSTRAINT u_v FOR (u:U) REQUIRE u.v IS UNIQUE;");
    EXPECT_FALSE(nodeConstraintRes->isSuccess());
    ASSERT_TRUE(writer->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(
        ddlConn->query("CREATE CONSTRAINT u_v FOR (u:U) REQUIRE u.v IS UNIQUE;")->isSuccess());

    // Concurrent RelTable::update + CREATE CONSTRAINT must conflict.
    ASSERT_TRUE(writer->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(writer->query("MATCH (:U {id: 1})-[e:E]->(:U {id: 2}) SET e.w = 20;")->isSuccess());
    auto relConstraintRes =
        ddlConn->query("CREATE CONSTRAINT e_w FOR ()-[e:E]-() REQUIRE e.w IS UNIQUE;");
    EXPECT_FALSE(relConstraintRes->isSuccess());
    ASSERT_TRUE(writer->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(ddlConn->query("CREATE CONSTRAINT e_w FOR ()-[e:E]-() REQUIRE e.w IS UNIQUE;")
                    ->isSuccess());
}

TEST_F(ArtMVCCAndCacheTest, LocalNodeTableUpdateAfterDropColumn) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE D(id INT64 PRIMARY KEY, a INT64, b INT64, c INT64);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE D DROP a;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:D {id: 1, b: 10, c: 20});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (d:D {id: 1}) SET d.c = 99;")->isSuccess());
    EXPECT_EQ(queryStrings(*conn, "MATCH (d:D {id: 1}) RETURN d.b, d.c;"),
        std::vector<std::string>{"10|99"});
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    EXPECT_EQ(queryStrings(*conn, "MATCH (d:D {id: 1}) RETURN d.b, d.c;"),
        std::vector<std::string>{"10|99"});
}

TEST_F(ArtMVCCAndCacheTest, PlannerStatsCacheNeverExposesUncommittedOrRolledBackState) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE PS(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:PS {id: i, v: i});")->isSuccess());
    ASSERT_TRUE(conn->query("ANALYZE;")->isSuccess());

    auto* ctx = getClientContext(*conn);
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto tableID = catalog::Catalog::Get(*ctx)
                             ->getTableCatalogEntry(Transaction::Get(*ctx), "PS")
                             ->getTableID();
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    auto* sm = StorageManager::Get(*ctx);
    auto baseline = sm->getCachedPlannerTableStats(tableID);
    ASSERT_TRUE(baseline.has_value());
    ASSERT_TRUE(baseline->storageStats.has_value());
    EXPECT_EQ(baseline->storageStats->getTableCard(), 5u);
    const auto baselineIndexCount = baseline->indexStats.size();

    auto writer = std::make_unique<Connection>(database.get());
    ASSERT_TRUE(writer->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(
        writer->query("UNWIND range(101, 150) AS i CREATE (:PS {id: i, v: i});")->isSuccess());
    ASSERT_TRUE(writer->query("CREATE ART INDEX ps_v FOR (p:PS) ON (p.v);")->isSuccess());
    // Trigger planner stats lookup and explicit ANALYZE inside the uncommitted write txn.
    EXPECT_EQ(queryStrings(*writer, "MATCH (p:PS) WHERE p.v = 105 RETURN p.id;"),
        std::vector<std::string>{"105"});
    ASSERT_TRUE(writer->query("ANALYZE;")->isSuccess());

    // Global cache must still reflect only committed state (5 rows, baseline indexes).
    auto duringWrite = sm->getCachedPlannerTableStats(tableID);
    ASSERT_TRUE(duringWrite.has_value());
    ASSERT_TRUE(duringWrite->storageStats.has_value());
    EXPECT_EQ(duringWrite->storageStats->getTableCard(), 5u);
    EXPECT_EQ(duringWrite->indexStats.size(), baselineIndexCount);

    ASSERT_TRUE(writer->query("ROLLBACK;")->isSuccess());

    // After rollback, planning a query must still see committed stats only.
    EXPECT_EQ(queryStrings(*conn, "MATCH (p:PS) WHERE p.v = 3 RETURN p.id;"),
        std::vector<std::string>{"3"});
    auto afterRollback = sm->getCachedPlannerTableStats(tableID);
    ASSERT_TRUE(afterRollback.has_value());
    ASSERT_TRUE(afterRollback->storageStats.has_value());
    EXPECT_EQ(afterRollback->storageStats->getTableCard(), 5u);
    EXPECT_EQ(afterRollback->indexStats.size(), baselineIndexCount);

    // Committing new rows bumps committedChangeEpoch and refreshes cached stats.
    ASSERT_TRUE(
        writer->query("UNWIND range(201, 203) AS i CREATE (:PS {id: i, v: i});")->isSuccess());
    EXPECT_EQ(queryStrings(*conn, "MATCH (p:PS) WHERE p.v = 202 RETURN p.id;"),
        std::vector<std::string>{"202"});
    auto afterCommit = sm->getCachedPlannerTableStats(tableID);
    ASSERT_TRUE(afterCommit.has_value());
    ASSERT_TRUE(afterCommit->storageStats.has_value());
    EXPECT_EQ(afterCommit->storageStats->getTableCard(), 8u);
}

TEST_F(ArtMVCCAndCacheTest, MultiGraphUseGraphAndDDLInvalidatesCachedPreparedStatement) {
    ASSERT_TRUE(conn->query("CREATE GRAPH g1;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH g2;")->isSuccess());

    ASSERT_TRUE(conn->query("USE GRAPH g1;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Item(id INT64 PRIMARY KEY, val STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, val: 'from_g1'});")->isSuccess());

    ASSERT_TRUE(conn->query("USE GRAPH g2;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Item(id INT64 PRIMARY KEY, val STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Item {id: 1, val: 'from_g2'});")->isSuccess());

    ASSERT_TRUE(conn->query("USE GRAPH g1;")->isSuccess());
    auto prepared = conn->prepare("MATCH (i:Item) WHERE i.id = $id RETURN i.val;");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto r1 = conn->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(r1->isSuccess()) << r1->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*r1), std::vector<std::string>{"from_g1"});

    // Switching graphs must invalidate the cached plan and rebind against g2.
    ASSERT_TRUE(conn->query("USE GRAPH g2;")->isSuccess());
    auto r2 = conn->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(r2->isSuccess()) << r2->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*r2), std::vector<std::string>{"from_g2"});

    // DDL inside named graph g2 must advance globalCatalogPlanVersion and invalidate cached plans.
    auto preparedSchema = conn->prepare("CALL table_info('Item') RETURN name ORDER BY name;");
    ASSERT_TRUE(preparedSchema->isSuccess()) << preparedSchema->getErrorMessage();
    auto s1 = conn->execute(preparedSchema.get());
    ASSERT_TRUE(s1->isSuccess()) << s1->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*s1, true),
        (std::vector<std::string>{"id", "val"}));

    ASSERT_TRUE(conn->query("ALTER TABLE Item ADD extra INT64 DEFAULT 42;")->isSuccess());
    auto s2 = conn->execute(preparedSchema.get());
    ASSERT_TRUE(s2->isSuccess()) << s2->getErrorMessage();
    EXPECT_EQ(TestHelper::convertResultToString(*s2, true),
        (std::vector<std::string>{"extra", "id", "val"}));

    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
}

TEST_F(ArtMVCCAndCacheTest, ConstraintTableNameRenameIsMVCCVersioned) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE C1(id INT64 PRIMARY KEY, u INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT c_u FOR (n:C1) REQUIRE n.u IS UNIQUE;")->isSuccess());

    auto reader = std::make_unique<Connection>(database.get());
    auto writer = std::make_unique<Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(writer->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(writer->query("ALTER TABLE C1 RENAME TO C2;")->isSuccess());

    auto* catalog = database->getCatalog();
    auto* readerTxn = Transaction::Get(*getClientContext(*reader));
    auto* writerTxn = Transaction::Get(*getClientContext(*writer));
    EXPECT_EQ(catalog->getConstraint(readerTxn, "c_u")->getTableName(), "C1");
    EXPECT_EQ(catalog->getConstraint(writerTxn, "c_u")->getTableName(), "C2");

    // Rolling back rename must restore C1 on the constraint entry.
    ASSERT_TRUE(writer->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    EXPECT_EQ(
        catalog->getConstraint(Transaction::Get(*getClientContext(*conn)), "c_u")->getTableName(),
        "C1");
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    // Committing rename must keep reader on C1 while new readers see C2.
    ASSERT_TRUE(writer->query("ALTER TABLE C1 RENAME TO C2;")->isSuccess());
    EXPECT_EQ(catalog->getConstraint(readerTxn, "c_u")->getTableName(), "C1");
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    EXPECT_EQ(
        catalog->getConstraint(Transaction::Get(*getClientContext(*conn)), "c_u")->getTableName(),
        "C2");
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
}

TEST_F(ArtMVCCAndCacheTest, IndexIsExtensionAndInMemHashIndexDeleteKeyNumEntries) {
    auto artIndex = ArtPrimaryKeyIndex::createUniqueConstraintIndex("u_test", 0);
    EXPECT_FALSE(artIndex->isExtension());

    struct DummyExtIndex final : Index {
        explicit DummyExtIndex(IndexInfo info)
            : Index{std::move(info), std::make_unique<IndexStorageInfo>()} {}
        std::unique_ptr<InsertState> initInsertState(main::ClientContext*, visible_func) override {
            return std::make_unique<InsertState>();
        }
        std::unique_ptr<DeleteState> initDeleteState(const Transaction*, MemoryManager*,
            visible_func) override {
            return std::make_unique<DeleteState>();
        }
        void delete_(Transaction*, const ValueVector&, DeleteState&) override {}
    };
    DummyExtIndex extIdx{
        IndexInfo{"ext_idx", "EXT", 0, {0}, {PhysicalTypeID::INT64}, false, false /* isBuiltin */}};
    EXPECT_TRUE(extIdx.isExtension());

    BufferManager bm(":memory:", "", 64 * 1024 * 1024, 128 * 1024 * 1024, nullptr, true);
    MemoryManager mm(&bm, nullptr);
    InMemHashIndex<int64_t> hashIndex(mm, nullptr);
    hashIndex.reserve(100);
    auto alwaysVisible = [](offset_t) { return true; };
    for (int64_t i = 0; i < 100; ++i) {
        ASSERT_TRUE(hashIndex.append(int64_t{i}, static_cast<offset_t>(i), alwaysVisible));
    }
    EXPECT_EQ(hashIndex.getIndexHeader().numEntries, 100u);
    for (int64_t i = 0; i < 40; ++i) {
        ASSERT_TRUE(hashIndex.deleteKey(i));
    }
    EXPECT_EQ(hashIndex.getIndexHeader().numEntries, 60u);
    EXPECT_FALSE(hashIndex.deleteKey(0));
    EXPECT_EQ(hashIndex.getIndexHeader().numEntries, 60u);
    for (int64_t i = 40; i < 100; ++i) {
        ASSERT_TRUE(hashIndex.deleteKey(i));
    }
    EXPECT_EQ(hashIndex.getIndexHeader().numEntries, 0u);
}

TEST_F(ArtMVCCAndCacheTest, SecondaryArtPagedRangeScanHonorsLimitWithoutFullMaterialization) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE R(id INT64 PRIMARY KEY, score INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX r_score FOR (r:R) ON (r.score);")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 499) AS i CREATE (:R {id: i, score: i});")->isSuccess());
    // Move the first 100 rows out of [0, 500) so their old ART entries are stale and must be
    // skipped incrementally across pages before collecting the next 10 live rows.
    ASSERT_TRUE(
        conn->query("MATCH (r:R) WHERE r.id < 100 SET r.score = 10000 + r.id;")->isSuccess());

    auto* ctx = getClientContext(*conn);
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    auto* txn = Transaction::Get(*ctx);
    const auto tableID = catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "R")->getTableID();
    auto& table = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
    auto& artIndex = table.getIndex("r_score").value()->cast<ArtPrimaryKeyIndex>();
    auto* mm = MemoryManager::Get(*ctx);

    ValueVector loVec(LogicalType::INT64(), mm);
    loVec.state = DataChunkState::getSingleValueDataChunkState();
    loVec.setValue<int64_t>(0, 0);
    ValueVector hiVec(LogicalType::INT64(), mm);
    hiVec.state = DataChunkState::getSingleValueDataChunkState();
    hiVec.setValue<int64_t>(0, 500);

    // lookupIndexRange with maxResults=10 returns exact rows 100..109 in index order.
    std::vector<offset_t> results;
    ASSERT_TRUE(
        table.lookupIndexRange(txn, "r_score", &loVec, 0, true, &hiVec, 0, false, 10, results));
    ASSERT_EQ(results.size(), 10u);
    for (idx_t i = 0; i < 10; ++i) {
        EXPECT_EQ(results[i], static_cast<offset_t>(100 + i));
    }

    // Verify scanPrimaryKeyRangePaged stops early instead of materializing all 500 candidates.
    idx_t candidatesVisited = 0;
    idx_t verifiedCount = 0;
    artIndex.scanPrimaryKeyRangePaged(
        &loVec, 0, true, &hiVec, 0, false, 64, [&](offset_t) { return true; },
        [&](std::vector<offset_t>& page) {
            candidatesVisited += page.size();
            for (const auto offset : page) {
                if (offset >= 100) {
                    ++verifiedCount;
                }
            }
            return verifiedCount < 10;
        });
    EXPECT_GE(verifiedCount, 10u);
    EXPECT_LT(candidatesVisited, 200u);
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
}

TEST_F(ArtMVCCAndCacheTest, RetiredScanEntriesAreReclaimedBySnapshotHorizon) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE RS(id INT64 PRIMARY KEY);")->isSuccess());
    auto* ctx = getClientContext(*conn);
    std::unique_ptr<catalog::TableCatalogEntry> protoEntry;
    {
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* txn = Transaction::Get(*ctx);
        protoEntry = catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "RS")->copy();
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    }

    int token = 0;
    // With no active reader pinning the horizon, retired entries are reclaimed immediately.
    for (int i = 0; i < 20; ++i) {
        database->bumpGlobalCatalogPlanVersion();
        auto* retained = database->retainPartitionedScanEntry(protoEntry->copy(), &token);
        ASSERT_NE(retained, nullptr);
    }
    EXPECT_EQ(database->getRetiredScanEntryCount(), 0u);

    // With an open reader pinning the snapshot horizon, retired entries must stay alive across
    // arbitrarily many plan-version bumps (never evicted while pinned) so the reader's raw
    // TableCatalogEntry* never dangles.
    auto reader = std::make_unique<Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    auto* pinnedEntry = database->retainPartitionedScanEntry(protoEntry->copy(), &token);
    ASSERT_NE(pinnedEntry, nullptr);
    constexpr int numChurnIterations = 300;
    for (int i = 0; i < numChurnIterations; ++i) {
        database->bumpGlobalCatalogPlanVersion();
        auto* retained = database->retainPartitionedScanEntry(protoEntry->copy(), &token);
        ASSERT_NE(retained, nullptr);
    }
    EXPECT_EQ(database->getRetiredScanEntryCount(), static_cast<size_t>(numChurnIterations));
    EXPECT_EQ(pinnedEntry->getName(), "RS");

    // Once the pinning reader finishes, the next retain reclaims all retired entries.
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    database->bumpGlobalCatalogPlanVersion();
    ASSERT_NE(database->retainPartitionedScanEntry(protoEntry->copy(), &token), nullptr);
    EXPECT_EQ(database->getRetiredScanEntryCount(), 0u);
}

} // namespace testing
} // namespace lbug
