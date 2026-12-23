#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "common/constants.h"
#include "common/types/types.h"
#include "graph_test/private_graph_test.h"
#include "gtest/gtest.h"
#include "main/client_context.h"
#include "main/connection.h"
#include "main/database.h"
#include "storage/index/index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "test_helper/test_helper.h"
#include "transaction/transaction.h"
#include "transaction/transaction_context.h"

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::storage;
using namespace lbug::transaction;

namespace lbug {
namespace testing {

namespace {

std::vector<std::string> queryRows(Connection& conn, const std::string& query) {
    auto res = conn.query(query);
    EXPECT_TRUE(res->isSuccess()) << query << " failed: " << res->getErrorMessage();
    if (!res->isSuccess()) {
        return {};
    }
    auto rows = TestHelper::convertResultToString(*res, false /* checkOutputOrder */);
    std::sort(rows.begin(), rows.end());
    return rows;
}

class LocalTableHardeningTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        systemConfig->enableMultiWrites = true;
        createDBAndConn();
    }
};

TEST_F(LocalTableHardeningTest, DisjointLocalNodeOffsetsAvoidCrossWriterCollision) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, tag STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE E(FROM N TO N, w INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:N {id: 0, tag: 'seed'});")->isSuccess());

    auto connA = std::make_unique<Connection>(database.get());
    auto connB = std::make_unique<Connection>(database.get());

    // Txn A inserts two local nodes and edges referencing uncommitted<->uncommitted and
    // committed<->uncommitted endpoints.
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(
        connA->query("CREATE (:N {id: 10, tag: 'A10'}), (:N {id: 11, tag: 'A11'});")->isSuccess());

    // Verify uncommitted local offsets live in the disjoint >= MAX_NUM_ROWS_IN_TABLE range.
    {
        auto res = connA->query("MATCH (n:N) WHERE n.id >= 10 RETURN ID(n) ORDER BY n.id;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_EQ(res->getNumTuples(), 2u);
        const auto id0 = res->getNext()->getValue(0)->getValue<internalID_t>();
        const auto id1 = res->getNext()->getValue(0)->getValue<internalID_t>();
        EXPECT_EQ(id0.offset, StorageConstants::MAX_NUM_ROWS_IN_TABLE);
        EXPECT_EQ(id1.offset, StorageConstants::MAX_NUM_ROWS_IN_TABLE + 1);
    }

    ASSERT_TRUE(connA
                    ->query("MATCH (a:N {id: 10}), (b:N {id: 11}), (s:N {id: 0}) "
                            "CREATE (a)-[:E {w: 1}]->(b), "
                            "(s)-[:E {w: 2}]->(a), "
                            "(b)-[:E {w: 3}]->(s);")
                    ->isSuccess());

    // Concurrently, Txn B inserts three nodes and commits BEFORE Txn A commits, shifting the
    // committed startNodeOffset that Txn A will receive at commit time.
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB
                    ->query("CREATE (:N {id: 20, tag: 'B20'}), (:N {id: 21, tag: 'B21'}), "
                            "(:N {id: 22, tag: 'B22'});")
                    ->isSuccess());
    ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());

    // Txn A must still see its own uncommitted edges accurately before commit (both directions
    // and source-mode rel scan).
    EXPECT_EQ(queryRows(*connA, "MATCH (u:N)-[r:E]->(v:N) RETURN u.tag + '->' + v.tag, r.w;"),
        (std::vector<std::string>{"A10->A11|1", "A11->seed|3", "seed->A10|2"}));
    EXPECT_EQ(queryRows(*connA, "MATCH ()-[r:E]->() RETURN r.w;"),
        (std::vector<std::string>{"1", "2", "3"}));

    // Commit Txn A: RelTable::commit must remap uncommitted node offsets to A's committed offsets
    // (NOT B's offsets 1..3).
    auto commitRes = connA->query("COMMIT;");
    ASSERT_TRUE(commitRes->isSuccess()) << commitRes->getErrorMessage();

    // Fresh reader verifies both forward and backward traversals resolve to A's nodes.
    EXPECT_EQ(queryRows(*conn, "MATCH (u:N)-[r:E]->(v:N) RETURN u.tag + '->' + v.tag, r.w;"),
        (std::vector<std::string>{"A10->A11|1", "A11->seed|3", "seed->A10|2"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (v:N)<-[r:E]-(u:N) WHERE v.id = 11 RETURN u.tag, r.w;"),
        (std::vector<std::string>{"A10|1"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (b:N)-[:E]->(x:N) WHERE b.id >= 20 RETURN x.id;"),
        (std::vector<std::string>{}));
}

TEST_F(LocalTableHardeningTest, ConcurrentMultiWriterRelUniqueConstraintEndpointRemap) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R(FROM N TO N, k INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT r_ep FOR ()-[r:R]-() REQUIRE (r.src, r.dst, r.k) IS UNIQUE;")
            ->isSuccess());

    auto connA = std::make_unique<Connection>(database.get());
    auto connB = std::make_unique<Connection>(database.get());

    // Txn A creates nodes 1, 2 and constrained edge (1)-[:R {k: 7}]->(2).
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connA->query("CREATE (:N {id: 1}), (:N {id: 2});")->isSuccess());
    ASSERT_TRUE(connA->query("MATCH (a:N {id: 1}), (b:N {id: 2}) CREATE (a)-[:R {k: 7}]->(b);")
                    ->isSuccess());

    // Txn B creates nodes 100, 101 and commits first so Txn A's committed offsets shift to 2, 3.
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:N {id: 100}), (:N {id: 101});")->isSuccess());
    ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());

    auto commitA = connA->query("COMMIT;");
    ASSERT_TRUE(commitA->isSuccess()) << commitA->getErrorMessage();

    // Duplicate on A's committed nodes (1 -> 2, k = 7) must be rejected by the remapped index key.
    auto dupRes = conn->query("MATCH (a:N {id: 1}), (b:N {id: 2}) CREATE (a)-[:R {k: 7}]->(b);");
    EXPECT_FALSE(dupRes->isSuccess());

    // Inserting (100 -> 101, k = 7) must succeed (proving A's key was remapped away from offsets
    // 0, 1).
    auto okRes = conn->query("MATCH (a:N {id: 100}), (b:N {id: 101}) CREATE (a)-[:R {k: 7}]->(b);");
    EXPECT_TRUE(okRes->isSuccess()) << okRes->getErrorMessage();
}

TEST_F(LocalTableHardeningTest, DropAndAddColumnUncommittedNodeAndRelOps) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, a INT64, b INT64, c INT64);")
                    ->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE REL TABLE R(FROM N TO N, x INT64, y INT64, z INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX n_c_idx FOR (n:N) ON (n.c);")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE N DROP a;")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE N ADD d INT64 DEFAULT 42;")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE R DROP x;")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE R ADD w INT64 DEFAULT 99;")->isSuccess());

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE (:N {id: 1, b: 10, c: 20, d: 30}), (:N {id: 2, b: 11, c: 21, d: 31}), "
                    "(:N {id: 3, b: 12, c: 22, d: 32});")
            ->isSuccess());
    ASSERT_TRUE(
        conn->query("MATCH (u:N {id: 1}), (v:N {id: 2}) CREATE (u)-[:R {y: 5, z: 6, w: 7}]->(v);")
            ->isSuccess());

    // Pre-commit reads via PK scan, full scan, secondary ART index lookup, and rel scan.
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N {id: 1}) RETURN n.b, n.c, n.d;"),
        (std::vector<std::string>{"10|20|30"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N) WHERE n.c = 20 RETURN n.id, n.b, n.d;"),
        (std::vector<std::string>{"1|10|30"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (u:N)-[r:R]->(v:N) RETURN u.id, v.id, r.y, r.z, r.w;"),
        (std::vector<std::string>{"1|2|5|6|7"}));

    // Pre-commit updates on both existing (post-DROP) and newly added columns for nodes and rels.
    ASSERT_TRUE(
        conn->query("MATCH (n:N {id: 1}) SET n.b = 100, n.c = 200, n.d = 300;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (:N {id: 1})-[r:R]->(:N {id: 2}) SET r.y = 50, r.z = 60, "
                            "r.w = 70;")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (n:N {id: 3}) DELETE n;")->isSuccess());

    EXPECT_EQ(queryRows(*conn, "MATCH (n:N {id: 1}) RETURN n.b, n.c, n.d;"),
        (std::vector<std::string>{"100|200|300"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N) WHERE n.c = 200 RETURN n.id, n.b, n.d;"),
        (std::vector<std::string>{"1|100|300"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N) WHERE n.c = 20 RETURN n.id;"),
        (std::vector<std::string>{}));
    EXPECT_EQ(queryRows(*conn, "MATCH (u:N)-[r:R]->(v:N) RETURN u.id, v.id, r.y, r.z, r.w;"),
        (std::vector<std::string>{"1|2|50|60|70"}));

    // Verify direct LocalNodeTable::update on a locally deleted row returns false cleanly.
    {
        auto* ctx = getClientContext(*conn);
        auto* txn = Transaction::Get(*ctx);
        const auto tableID =
            catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "N")->getTableID();
        auto& nodeTable = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        auto* localTable = txn->getLocalStorage()->getLocalTable(nodeTable);
        ASSERT_NE(localTable, nullptr);
        auto singleState = DataChunkState::getSingleValueDataChunkState();
        ValueVector nodeIDVec(LogicalType::INTERNAL_ID(), MemoryManager::Get(*ctx), singleState);
        // Row 2 in local table is node id=3 which was deleted above.
        nodeIDVec.setValue<nodeID_t>(0,
            nodeID_t{StorageConstants::MAX_NUM_ROWS_IN_TABLE + 2, tableID});
        ValueVector propVec(LogicalType::INT64(), MemoryManager::Get(*ctx), singleState);
        propVec.setValue<int64_t>(0, 999);
        const auto bColID =
            catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "N")->getColumnID("b");
        NodeTableUpdateState updateState(bColID, nodeIDVec, propVec);
        EXPECT_FALSE(localTable->update(&DUMMY_TRANSACTION, updateState));
    }

    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    // Post-commit verification across all access paths.
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N) RETURN n.id, n.b, n.c, n.d;"),
        (std::vector<std::string>{"1|100|200|300", "2|11|21|31"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (n:N) WHERE n.c = 200 RETURN n.id, n.b, n.d;"),
        (std::vector<std::string>{"1|100|300"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (u:N)-[r:R]->(v:N) RETURN u.id, v.id, r.y, r.z, r.w;"),
        (std::vector<std::string>{"1|2|50|60|70"}));
}

TEST_F(LocalTableHardeningTest,
    CreateRelEndpointUniqueConstraintWithUncommittedNodesRemapsOnCommit) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R(FROM N TO N);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:N {id: 1}), (:N {id: 2});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    // 1. In-transaction duplicate after CREATE CONSTRAINT on uncommitted endpoints must fail.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (a:N {id: 10})-[:R]->(b:N {id: 20});")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT r_pair FOR ()-[r:R]-() REQUIRE (r.src, r.dst) IS UNIQUE;")
            ->isSuccess());
    auto inTxnDup = conn->query("MATCH (a:N {id: 10}), (b:N {id: 20}) CREATE (a)-[:R]->(b);");
    EXPECT_FALSE(inTxnDup->isSuccess());
    // A failed statement inside a manual transaction automatically rolls back the transaction,
    // leaving no active transaction or staged nodes/constraint before phase 2 begins.
    ASSERT_FALSE(TransactionContext::Get(*getClientContext(*conn))->hasActiveTransaction());

    // 2. Commit uncommitted nodes + edge + CREATE CONSTRAINT in one txn, then verify the
    //    committed constraint index remapped local offsets so post-commit duplicates are rejected.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (a:N {id: 10})-[:R]->(b:N {id: 20});")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT r_pair FOR ()-[r:R]-() REQUIRE (r.src, r.dst) IS UNIQUE;")
            ->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    auto postCommitDup = conn->query("MATCH (a:N {id: 10}), (b:N {id: 20}) CREATE (a)-[:R]->(b);");
    EXPECT_FALSE(postCommitDup->isSuccess());
    ASSERT_TRUE(
        conn->query("MATCH (a:N {id: 1}), (b:N {id: 2}) CREATE (a)-[:R]->(b);")->isSuccess());
}

TEST_F(LocalTableHardeningTest, AddColumnAfterRolledBackDifferentTypeAddMatchesCommittedAndLocal) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY, b INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:T {id: 1, b: 10});")->isSuccess());

    // Rolled-back ADD leaves an inactive STRING storage column behind at catalog ID 2.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE T ADD e STRING DEFAULT 'rolled_back';")->isSuccess());
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());

    // Subsequent ADD of a different type (INT64) reuses catalog ID 2 while local rows already
    // exist. Both committed and local storage must align catalog ID 2 to the fresh INT64 column.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:T {id: 2, b: 20});")->isSuccess());
    ASSERT_TRUE(conn->query("ALTER TABLE T ADD z INT64 DEFAULT 9;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:T {id: 3, b: 30, z: 11});")->isSuccess());
    EXPECT_EQ(queryRows(*conn, "MATCH (t:T) RETURN t.id, t.z ORDER BY t.id;"),
        (std::vector<std::string>{"1|9", "2|9", "3|11"}));
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    EXPECT_EQ(queryRows(*conn, "MATCH (t:T) RETURN t.id, t.z ORDER BY t.id;"),
        (std::vector<std::string>{"1|9", "2|9", "3|11"}));
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_EQ(queryRows(*conn, "MATCH (t:T) RETURN t.id, t.z ORDER BY t.id;"),
        (std::vector<std::string>{"1|9", "2|9", "3|11"}));
}

TEST(LocalTableHardeningWalTest, WalReplayPreservesMultiWriterNodeRelEndpoints) {
    const auto tmpDir =
        std::filesystem::temp_directory_path() / "lbug_local_table_hardening_wal_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const auto liveDbPath = (tmpDir / "live.db").string();
    const auto replayDbPath = (tmpDir / "replay.db").string();

    {
        SystemConfig cfg;
        cfg.autoCheckpoint = false;
        cfg.enableMultiWrites = true;
        auto db = std::make_unique<Database>(liveDbPath, cfg);
        Connection connA(db.get());
        Connection connB(db.get());

        ASSERT_TRUE(
            connA.query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
        ASSERT_TRUE(connA.query("CREATE REL TABLE E(FROM N TO N, tag STRING);")->isSuccess());
        ASSERT_TRUE(connA.query("CHECKPOINT;")->isSuccess());

        // Txn A inserts local nodes + incident edge, while Txn B commits nodes first.
        ASSERT_TRUE(connA.query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connA
                        .query("CREATE (a:N {id: 1, name: 'A1'})-[:E {tag: 'A_edge'}]->"
                               "(b:N {id: 2, name: 'A2'});")
                        ->isSuccess());

        ASSERT_TRUE(connB.query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB.query("CREATE (:N {id: 10, name: 'B1'}), (:N {id: 11, name: 'B2'});")
                        ->isSuccess());
        ASSERT_TRUE(connB.query("COMMIT;")->isSuccess());
        ASSERT_TRUE(connA.query("COMMIT;")->isSuccess());

        // Snapshot data + WAL files before close (simulating crash prior to checkpoint).
        std::filesystem::copy_file(liveDbPath, replayDbPath);
        ASSERT_TRUE(std::filesystem::exists(liveDbPath + ".wal"));
        std::filesystem::copy_file(liveDbPath + ".wal", replayDbPath + ".wal");
    }

    // Reopen snapshot and verify WAL replay remaps Txn A's edge endpoints accurately.
    {
        SystemConfig cfg;
        cfg.autoCheckpoint = false;
        auto recoveredDb = std::make_unique<Database>(replayDbPath, cfg);
        Connection conn(recoveredDb.get());
        EXPECT_EQ(queryRows(conn, "MATCH (u:N)-[r:E]->(v:N) RETURN u.name + '->' + v.name, r.tag;"),
            (std::vector<std::string>{"A1->A2|A_edge"}));
        EXPECT_EQ(queryRows(conn, "MATCH (n:N) RETURN n.id, n.name;"),
            (std::vector<std::string>{"10|B1", "11|B2", "1|A1", "2|A2"}));
    }

    std::filesystem::remove_all(tmpDir);
}

TEST_F(LocalTableHardeningTest, LocalNodeTableClearAndDirectInsertIndexCommit) {
    struct MockDirectInsertIndex final : Index {
        struct MockInsertState final : InsertState {};
        struct MockDeleteState final : DeleteState {};

        std::vector<offset_t>* insertedOffsets;
        std::vector<offset_t>* deletedOffsets;

        MockDirectInsertIndex(IndexInfo info, std::vector<offset_t>* insertedOffsets,
            std::vector<offset_t>* deletedOffsets)
            : Index{std::move(info), std::make_unique<IndexStorageInfo>()},
              insertedOffsets{insertedOffsets}, deletedOffsets{deletedOffsets} {}

        std::unique_ptr<InsertState> initInsertState(main::ClientContext*, visible_func) override {
            return std::make_unique<MockInsertState>();
        }
        void insert(Transaction*, const ValueVector& nodeIDVector, const std::vector<ValueVector*>&,
            InsertState&) override {
            const auto& sel = nodeIDVector.state->getSelVector();
            for (auto i = 0u; i < sel.getSelSize(); i++) {
                insertedOffsets->push_back(nodeIDVector.getValue<nodeID_t>(sel[i]).offset);
            }
        }
        std::unique_ptr<DeleteState> initDeleteState(const Transaction*, MemoryManager*,
            visible_func) override {
            return std::make_unique<MockDeleteState>();
        }
        void delete_(Transaction*, const ValueVector& nodeIDVector, DeleteState&) override {
            const auto& sel = nodeIDVector.state->getSelVector();
            for (auto i = 0u; i < sel.getSelSize(); i++) {
                deletedOffsets->push_back(nodeIDVector.getValue<nodeID_t>(sel[i]).offset);
            }
        }
        bool needCommitInsert() const override { return false; }
    };

    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Doc(id INT64 PRIMARY KEY, body STRING);")->isSuccess());

    // 1. Verify LocalNodeTable::clear() resets row count and stats while preserving
    // storageColumnIDs.
    table_id_t tableID = INVALID_TABLE_ID;
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Doc {id: 1, body: 'hello'}), (:Doc {id: 2, body: 'world'});")
                    ->isSuccess());
    {
        auto* ctx = getClientContext(*conn);
        auto* txn = Transaction::Get(*ctx);
        tableID = catalog::Catalog::Get(*ctx)->getTableCatalogEntry(txn, "Doc")->getTableID();
        auto& nodeTable = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        auto* localTable = txn->getLocalStorage()->getLocalTable(nodeTable);
        ASSERT_NE(localTable, nullptr);
        auto& localNodeTable = localTable->cast<LocalNodeTable>();
        ASSERT_EQ(localNodeTable.getNumTotalRows(), 2u);
        const auto expectedCols = localNodeTable.getStorageColumnIDs().size();
        ASSERT_EQ(expectedCols, nodeTable.getNumColumns());

        localNodeTable.clear(*MemoryManager::Get(*ctx));
        EXPECT_EQ(localNodeTable.getNumTotalRows(), 0u);
        EXPECT_EQ(localNodeTable.getNodeGroups().getStats().getTableCard(), 0u);
        EXPECT_EQ(localNodeTable.getStorageColumnIDs().size(), expectedCols);
        // Must not trigger TableStats::merge(columnIDs, other) column-count mismatch.
        EXPECT_EQ(nodeTable.getStats(txn).getTableCard(), 0u);
    }
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());

    // 2. Attach a direct-insert index (needCommitInsert() == false, like FTSIndex) and commit
    //    rows in both auto-commit and manual transactions. Pass 1 must commit the table once
    //    and Pass 2 must not re-commit it.
    std::vector<offset_t> insertedOffsets;
    std::vector<offset_t> deletedOffsets;
    {
        auto* ctx = getClientContext(*conn);
        auto& nodeTable = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        IndexInfo info{"mock_fts", "MOCK_FTS", tableID, {1}, {PhysicalTypeID::STRING},
            false /* isPrimary */, false /* isBuiltin */};
        nodeTable.addIndex(std::make_unique<MockDirectInsertIndex>(std::move(info),
            &insertedOffsets, &deletedOffsets));
    }

    ASSERT_TRUE(conn->query("CREATE (:Doc {id: 10, body: 'alpha'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Doc {id: 20, body: 'beta'});")->isSuccess());
    EXPECT_EQ(insertedOffsets, (std::vector<offset_t>{0, 1}));
    EXPECT_TRUE(deletedOffsets.empty());

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Doc {id: 30, body: 'gamma'});")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    EXPECT_EQ(queryRows(*conn, "MATCH (d:Doc) RETURN d.id, d.body;"),
        (std::vector<std::string>{"10|alpha", "20|beta", "30|gamma"}));
    EXPECT_EQ(deletedOffsets, (std::vector<offset_t>{StorageConstants::MAX_NUM_ROWS_IN_TABLE}));
    EXPECT_EQ(insertedOffsets,
        (std::vector<offset_t>{0, 1, StorageConstants::MAX_NUM_ROWS_IN_TABLE, 2}));
}

TEST_F(LocalTableHardeningTest, CommitDeferredIndexSkipsUpdateOfUncommittedRow) {
    struct MockCommitInsertIndex final : Index {
        struct MockInsertState final : InsertState {};
        struct MockDeleteState final : DeleteState {};
        struct MockUpdateState final : UpdateState {};

        std::vector<offset_t>* updateOffsets;
        std::vector<offset_t>* commitOffsets;
        std::vector<std::string>* commitValues;

        MockCommitInsertIndex(IndexInfo info, std::vector<offset_t>* updateOffsets,
            std::vector<offset_t>* commitOffsets, std::vector<std::string>* commitValues)
            : Index{std::move(info), std::make_unique<IndexStorageInfo>()},
              updateOffsets{updateOffsets}, commitOffsets{commitOffsets},
              commitValues{commitValues} {}

        std::unique_ptr<InsertState> initInsertState(main::ClientContext*, visible_func) override {
            return std::make_unique<MockInsertState>();
        }
        void insert(Transaction*, const ValueVector&, const std::vector<ValueVector*>&,
            InsertState&) override {}
        std::unique_ptr<DeleteState> initDeleteState(const Transaction*, MemoryManager*,
            visible_func) override {
            return std::make_unique<MockDeleteState>();
        }
        void delete_(Transaction*, const ValueVector&, DeleteState&) override {}
        std::unique_ptr<UpdateState> initUpdateState(main::ClientContext*, column_id_t,
            visible_func) override {
            return std::make_unique<MockUpdateState>();
        }
        void update(Transaction*, const ValueVector& nodeIDVector, ValueVector&,
            UpdateState&) override {
            const auto& sel = nodeIDVector.state->getSelVector();
            for (auto i = 0u; i < sel.getSelSize(); i++) {
                updateOffsets->push_back(nodeIDVector.getValue<nodeID_t>(sel[i]).offset);
            }
        }
        bool needCommitInsert() const override { return true; }
        void commitInsert(Transaction*, const ValueVector& nodeIDVector,
            const std::vector<ValueVector*>& dataVectors, InsertState&) override {
            const auto& sel = nodeIDVector.state->getSelVector();
            for (auto i = 0u; i < sel.getSelSize(); i++) {
                commitOffsets->push_back(nodeIDVector.getValue<nodeID_t>(sel[i]).offset);
                commitValues->push_back(
                    dataVectors[0]
                        ->getValue<string_t>(dataVectors[0]->state->getSelVector()[i])
                        .getAsString());
            }
        }
    };

    ASSERT_TRUE(conn->query("CREATE NODE TABLE K(id INT64 PRIMARY KEY, emb STRING);")->isSuccess());
    table_id_t tableID = INVALID_TABLE_ID;
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    {
        auto* ctx = getClientContext(*conn);
        tableID = catalog::Catalog::Get(*ctx)
                      ->getTableCatalogEntry(Transaction::Get(*ctx), "K")
                      ->getTableID();
    }
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());

    std::vector<offset_t> updateOffsets;
    std::vector<offset_t> commitOffsets;
    std::vector<std::string> commitValues;
    {
        auto* ctx = getClientContext(*conn);
        auto& nodeTable = StorageManager::Get(*ctx)->getTable(tableID)->cast<NodeTable>();
        IndexInfo info{"mock_commit_insert", "MOCK_COMMIT_INSERT", tableID, {1},
            {PhysicalTypeID::STRING}, false /* isPrimary */, false /* isBuiltin */};
        nodeTable.addIndex(std::make_unique<MockCommitInsertIndex>(std::move(info), &updateOffsets,
            &commitOffsets, &commitValues));
    }

    ASSERT_TRUE(conn->query("CREATE (:K {id: 1, emb: 'seed'});")->isSuccess());
    EXPECT_EQ(updateOffsets, (std::vector<offset_t>{}));
    EXPECT_EQ(commitOffsets, (std::vector<offset_t>{0}));
    EXPECT_EQ(commitValues, (std::vector<std::string>{"seed"}));
    updateOffsets.clear();
    commitOffsets.clear();
    commitValues.clear();

    // MERGE on a new node updates only the local row; the commit scan must be the sole
    // insertion into the commit-deferred index, using the committed offset and final value.
    ASSERT_TRUE(conn->query("MERGE (k:K {id: 2}) SET k.emb = 'merged';")->isSuccess());
    EXPECT_EQ(updateOffsets, (std::vector<offset_t>{}));
    EXPECT_EQ(commitOffsets, (std::vector<offset_t>{1}));
    EXPECT_EQ(commitValues, (std::vector<std::string>{"merged"}));

    // Updating a committed row still updates the index immediately and does not re-insert it.
    ASSERT_TRUE(conn->query("MERGE (k:K {id: 1}) SET k.emb = 'updated';")->isSuccess());
    EXPECT_EQ(updateOffsets, (std::vector<offset_t>{0}));
    EXPECT_EQ(commitOffsets, (std::vector<offset_t>{1}));
    EXPECT_EQ(commitValues, (std::vector<std::string>{"merged"}));
    updateOffsets.clear();
    commitOffsets.clear();
    commitValues.clear();

    // Manual transactions also defer insertion of the new row to commit.
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("MERGE (k:K {id: 3}) ON CREATE SET k.emb = 'tx';")->isSuccess());
    EXPECT_EQ(updateOffsets, (std::vector<offset_t>{}));
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    EXPECT_EQ(updateOffsets, (std::vector<offset_t>{}));
    EXPECT_EQ(commitOffsets, (std::vector<offset_t>{2}));
    EXPECT_EQ(commitValues, (std::vector<std::string>{"tx"}));
    EXPECT_EQ(queryRows(*conn, "MATCH (k:K) RETURN k.id, k.emb;"),
        (std::vector<std::string>{"1|updated", "2|merged", "3|tx"}));
}

} // namespace
} // namespace testing
} // namespace lbug
