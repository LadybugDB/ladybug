#include <array>
#include <fstream>
#include <tuple>

#include "api_test/api_test.h"
#include "api_test/private_api_test.h"
#include "common/checksum.h"
#include "common/exception/connection.h"
#include "common/exception/runtime.h"
#include "common/exception/transaction_manager.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/serializer.h"
#include "graph_test/private_graph_test.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/storage_utils.h"
#include "storage/wal/wal.h"
#include "storage/wal/wal_record.h"
#include "transaction/transaction.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::common;
using namespace lbug::testing;
using namespace lbug::transaction;

TEST_F(PrivateApiTest, TransactionModes) {
    // Test initially connections are in AUTO_COMMIT mode.
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));
    // Test beginning a transaction (first in read-only mode) sets mode to MANUAL automatically.
    conn->query("BEGIN TRANSACTION READ ONLY;");
    ASSERT_EQ(TransactionMode::MANUAL, getTransactionMode(*conn));
    // Test commit automatically switches the mode to AUTO_COMMIT read transaction
    conn->query("COMMIT");
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));

    conn->query("BEGIN TRANSACTION READ ONLY;");
    ASSERT_EQ(TransactionMode::MANUAL, getTransactionMode(*conn));
    // Test rollback automatically switches the mode to AUTO_COMMIT for read transaction
    conn->query("ROLLBACK;");
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));

    // Test beginning a transaction (now in write mode) sets mode to MANUAL automatically.
    conn->query("BEGIN TRANSACTION;");
    ASSERT_EQ(TransactionMode::MANUAL, getTransactionMode(*conn));
    // Test commit automatically switches the mode to AUTO_COMMIT for write transaction
    conn->query("COMMIT;");
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));

    // Test beginning a transaction (now in write mode) sets mode to MANUAL automatically.
    conn->query("BEGIN TRANSACTION;");
    ASSERT_EQ(TransactionMode::MANUAL, getTransactionMode(*conn));
    // Test rollback automatically switches the mode to AUTO_COMMIT write transaction
    conn->query("ROLLBACK;");
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));
}

TEST_F(PrivateApiTest, RefusedBeginKeepsAutoMode) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=false;")->isSuccess());
    auto conn2 = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_FALSE(conn2->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn2));
    EXPECT_THROW(TransactionContext::Get(*getClientContext(*conn2))->beginRecoveryTransaction(),
        TransactionManagerException);
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn2));
    ASSERT_TRUE(conn2->query("RETURN 1;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
}

TEST_F(PrivateApiTest, RefusedPreparedAndMultiStatementBeginKeepAutoMode) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=false;")->isSuccess());
    auto conn2 = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    auto prepared = conn2->prepare("BEGIN TRANSACTION;");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    ASSERT_FALSE(conn2->execute(prepared.get())->isSuccess());
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn2));
    ASSERT_FALSE(conn2->query("BEGIN TRANSACTION; RETURN 1;")->isSuccess());
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn2));
    ASSERT_TRUE(conn2->query("RETURN 1;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
}

TEST_F(PrivateApiTest, BeginOnPoisonedWALKeepsAutoMode) {
    lbug::storage::WAL::Get(*getClientContext(*conn))->poison("test");
    auto result = conn->query("BEGIN TRANSACTION;");
    ASSERT_FALSE(result->isSuccess());
    EXPECT_NE(result->getErrorMessage().find("panic state"), std::string::npos)
        << result->getErrorMessage();
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn));
    ASSERT_TRUE(conn->query("RETURN 1;")->isSuccess());
}

TEST_F(PrivateApiTest, ReadOnlyBeginBesideWriterSwitchesToManual) {
    auto conn2 = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn2->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_EQ(TransactionMode::MANUAL, getTransactionMode(*conn2));
    ASSERT_TRUE(conn2->query("COMMIT;")->isSuccess());
    ASSERT_EQ(TransactionMode::AUTO, getTransactionMode(*conn2));
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
}

TEST_F(PrivateApiTest, MultipleCallsFromSameTransaction) {
    conn->query("BEGIN TRANSACTION READ ONLY;");
    auto activeTransactionID = getActiveTransactionID(*conn);
    conn->query("MATCH (a:person) RETURN COUNT(*)");
    ASSERT_EQ(activeTransactionID, getActiveTransactionID(*conn));
    conn->query("MATCH (a:person) RETURN COUNT(*)");
    ASSERT_EQ(activeTransactionID, getActiveTransactionID(*conn));
    auto preparedStatement =
        conn->prepare("MATCH (a:person) WHERE a.isStudent = $1 RETURN COUNT(*)");
    conn->execute(preparedStatement.get(), std::make_pair(std::string("1"), true));
    ASSERT_EQ(activeTransactionID, getActiveTransactionID(*conn));
    conn->query("COMMIT;");
    ASSERT_FALSE(hasActiveTransaction(*conn));
}

TEST_F(PrivateApiTest, CommitRollbackRemoveActiveTransaction) {
    conn->query("BEGIN TRANSACTION;");
    ASSERT_TRUE(hasActiveTransaction(*conn));
    conn->query("ROLLBACK;");
    ASSERT_FALSE(hasActiveTransaction(*conn));
    conn->query("BEGIN TRANSACTION READ ONLY;");
    ASSERT_TRUE(hasActiveTransaction(*conn));
    conn->query("COMMIT;");
    ASSERT_FALSE(hasActiveTransaction(*conn));
}

TEST_F(PrivateApiTest, DirectTransactionCommitRequiresCommitTimestamp) {
    Transaction transaction(TransactionType::WRITE);
    EXPECT_THROW(transaction.publishCommit(), lbug::common::RuntimeException);
}

TEST_F(PrivateApiTest, CloseConnectionWithActiveTransaction) {
    conn->query("BEGIN TRANSACTION;");
    ASSERT_TRUE(hasActiveTransaction(*conn));
    conn->query("MATCH (a:person) SET a.age=10;");
    conn.reset();
    conn = std::make_unique<lbug::main::Connection>(database.get());
    conn->query("BEGIN TRANSACTION;");
    auto res = conn->query("MATCH (a:person) WHERE a.age=10 RETURN COUNT(*) AS count;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, 0); // The previous transaction was rolled back.
}

TEST_F(PrivateApiTest, CloseDatabaseWithActiveTransaction) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn->query("BEGIN TRANSACTION;");
    ASSERT_TRUE(hasActiveTransaction(*conn));
    conn->query("MATCH (a:person) SET a.age=10;");
    conn.reset();
    database.reset();
    createDBAndConn();
    conn->query("BEGIN TRANSACTION;");
    auto res = conn->query("MATCH (a:person) WHERE a.age=10 RETURN COUNT(*) AS count;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, 0); // The previous transaction was rolled back.
}

class EmptyDBTransactionTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        systemConfig->maxDBSize = 1024ull * 1024 * 1024 * 1024;
        systemConfig->bufferPoolSize = 1024 * 1024 * 1024;
        createDBAndConn();
    }

    void TearDown() override { EmptyDBTest::TearDown(); }
};

TEST_F(EmptyDBTransactionTest, DatabaseFilesAfterCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getTmpFilePath(databasePath)));
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getShadowFilePath(databasePath)));
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getWALFilePath(databasePath)));
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    ASSERT_TRUE(std::filesystem::exists(lbug::storage::StorageUtils::getWALFilePath(databasePath)));
    conn->query("CHECKPOINT;");
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getTmpFilePath(databasePath)));
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getShadowFilePath(databasePath)));
    ASSERT_FALSE(
        std::filesystem::exists(lbug::storage::StorageUtils::getWALFilePath(databasePath)));
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
}

class CheckpointSchemaTest
    : public EmptyDBTransactionTest,
      public ::testing::WithParamInterface<std::tuple<unsigned, bool, bool, bool>> {};

TEST_P(CheckpointSchemaTest, ReaderKeepsDroppedColumns) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto [scenario, persistent, copyCheckpoint, namedGraph] = GetParam();
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    if (namedGraph) {
        ASSERT_TRUE(conn->query("CREATE GRAPH g")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH g")->isSuccess());
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY, c0 INT64 DEFAULT 5, "
                            "c1 INT64 DEFAULT 6, c2 INT64 DEFAULT 7)")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R(FROM T TO T)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:T {id: 1})")->isSuccess());
    if (persistent) {
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    }
    auto reader = std::make_unique<lbug::main::Connection>(database.get());
    if (namedGraph) {
        ASSERT_TRUE(reader->query("USE GRAPH g")->isSuccess());
    }
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    const std::array<std::string, 4> ddl = {"ALTER TABLE T DROP c2", "ALTER TABLE T DROP c1",
        "ALTER TABLE T DROP c1", "ALTER TABLE T DROP c0; ALTER TABLE T ADD c0 INT64 DEFAULT -4"};
    ASSERT_TRUE(conn->query(ddl[scenario])->isSuccess());
    auto newerReader = std::make_unique<lbug::main::Connection>(database.get());
    if (namedGraph) {
        ASSERT_TRUE(newerReader->query("USE GRAPH g")->isSuccess());
    }
    ASSERT_TRUE(newerReader->query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    const auto oldQuery =
        scenario == 2 ? "MATCH (t:T) RETURN t.c1" : "MATCH (t:T) RETURN t.c0, t.c1, t.c2";
    const std::array<std::string, 4> newQueries = {"MATCH (t:T) RETURN t.c0, t.c1 ORDER BY t.id",
        "MATCH (t:T) RETURN t.c0, t.c2 ORDER BY t.id",
        "MATCH (t:T) RETURN t.c0, t.c2 ORDER BY t.id",
        "MATCH (t:T) RETURN t.c0, t.c1, t.c2 ORDER BY t.id"};
    if (copyCheckpoint) {
        // COPY only forces a checkpoint when automatic checkpointing is enabled.
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=true")->isSuccess());
    }
    for (auto round = 0; round < 2; ++round) {
        if (round == 1) {
            ASSERT_TRUE(conn->query("CREATE (:T {id: 2})")->isSuccess());
        }
        auto checkpoint = conn->query(
            copyCheckpoint ? "COPY R FROM (MATCH (t:T) RETURN t.id AS FROM, t.id AS TO)" :
                             "CHECKPOINT");
        ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->getErrorMessage();
        auto oldResult = reader->query(oldQuery);
        ASSERT_TRUE(oldResult->isSuccess()) << oldResult->getErrorMessage();
        ASSERT_EQ(oldResult->getNumTuples(), 1);
        auto oldRow = oldResult->getNext();
        if (scenario == 2) {
            EXPECT_EQ(oldRow->getValue(0)->getValue<int64_t>(), 6);
        } else {
            for (auto col = 0u; col < 3; ++col) {
                EXPECT_EQ(oldRow->getValue(col)->getValue<int64_t>(), 5 + col);
            }
        }
        for (auto* connection : {conn.get(), newerReader.get()}) {
            auto result = connection->query(newQueries[scenario]);
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
            auto row = result->getNext();
            EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), scenario == 3 ? -4 : 5);
            EXPECT_EQ(row->getValue(1)->getValue<int64_t>(),
                scenario == 1 || scenario == 2 ? 7 : 6);
            if (scenario == 3) {
                EXPECT_EQ(row->getValue(2)->getValue<int64_t>(), 7);
            }
        }
    }
    ASSERT_TRUE(reader->query("COMMIT")->isSuccess());
    ASSERT_TRUE(newerReader->query("COMMIT")->isSuccess());
    reader.reset();
    newerReader.reset();
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    createDBAndConn();
    if (namedGraph) {
        ASSERT_TRUE(conn->query("USE GRAPH g")->isSuccess());
    }
    auto result = conn->query(newQueries[scenario]);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNumTuples(), 2);
    while (result->hasNext()) {
        auto row = result->getNext();
        EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), scenario == 3 ? -4 : 5);
        EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), scenario == 1 || scenario == 2 ? 7 : 6);
        if (scenario == 3) {
            EXPECT_EQ(row->getValue(2)->getValue<int64_t>(), 7);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(DroppedColumns, CheckpointSchemaTest,
    ::testing::Combine(::testing::Values(0u, 1u, 2u, 3u), ::testing::Bool(), ::testing::Bool(),
        ::testing::Bool()));

TEST_F(EmptyDBTransactionTest, ReopenDroppedColumnsFromPinnedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto lastID = StorageConfig::NODE_GROUP_SIZE + 2;
    for (const bool empty : {false, true}) {
        const auto table = empty ? "EmptyT" : "PopulatedT";
        SCOPED_TRACE(table);
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
        ASSERT_TRUE(conn->query(std::format("CREATE NODE TABLE {}(id INT64 PRIMARY KEY, "
                                            "dropped STRING, dropped_list INT64[] DEFAULT [1, 2], "
                                            "dropped_struct STRUCT(x STRING) DEFAULT {{x: 'old'}}, "
                                            "kept INT64 DEFAULT 7)",
                                    table))
                        ->isSuccess());
        if (!empty) {
            ASSERT_TRUE(conn->query(std::format("CREATE (:{} {{id: 1, dropped: 'old'}})", table))
                            ->isSuccess());
        }
        auto reader = std::make_unique<lbug::main::Connection>(database.get());
        ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY")->isSuccess());
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
        ASSERT_TRUE(
            conn->query(
                    std::format("ALTER TABLE {} ADD rolled_back STRING DEFAULT 'unused'", table))
                ->isSuccess());
        ASSERT_TRUE(conn->query("ROLLBACK")->isSuccess());
        ASSERT_TRUE(conn->query(std::format("ALTER TABLE {} DROP dropped", table))->isSuccess());
        ASSERT_TRUE(
            conn->query(std::format("ALTER TABLE {} DROP dropped_list", table))->isSuccess());
        ASSERT_TRUE(
            conn->query(std::format("ALTER TABLE {} DROP dropped_struct", table))->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        auto result = reader->query(std::format("MATCH (t:{}) RETURN t.dropped, t.kept", table));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNumTuples(), empty ? 0 : 1);
        if (!empty) {
            auto row = result->getNext();
            EXPECT_EQ(row->getValue(0)->getValue<std::string>(), "old");
            EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), 7);
        }
        result.reset();
        ASSERT_TRUE(reader->query("COMMIT")->isSuccess());
        reader.reset();
        // Reopen the pinned checkpoint image without a final vacuum on close.
        createDBAndConn();
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
        reader = std::make_unique<lbug::main::Connection>(database.get());
        ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY")->isSuccess());
        ASSERT_TRUE(conn->query(std::format("ALTER TABLE {} ADD extra STRING DEFAULT 'new'", table))
                        ->isSuccess());
        ASSERT_TRUE(conn->query(std::format("UNWIND range(2, {}) AS id CREATE (:{} {{id: id}})",
                                    lastID, table))
                        ->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        ASSERT_TRUE(reader->query("COMMIT")->isSuccess());
        reader.reset();
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        createDBAndConn();
        result = conn->query(std::format("MATCH (t:{}) WHERE t.extra = 'new' AND t.kept = 7 "
                                         "RETURN count(*)",
            table));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), lastID - (empty ? 1 : 0));
    }
}

TEST_F(EmptyDBTransactionTest, ReopenRetypedColumnFromPinnedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY, c INT64)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:T {id: 1, c: 41})")->isSuccess());
    const auto query = "MATCH (t:T) RETURN t.c ORDER BY t.id";
    {
        lbug::main::Connection reader{database.get()};
        ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
        ASSERT_TRUE(conn->query("ALTER TABLE T DROP c")->isSuccess());
        ASSERT_TRUE(conn->query("ALTER TABLE T ADD c STRING DEFAULT 'new'")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:T {id: 2, c: 'written'})")->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
        auto old = reader.query(query);
        ASSERT_TRUE(old->isSuccess()) << old->getErrorMessage();
        ASSERT_EQ(old->getNumTuples(), 1u);
        EXPECT_EQ(old->getNext()->getValue(0)->getValue<int64_t>(), 41);
        ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    }
    createDBAndConn();
    auto result = conn->query(query);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getColumnDataTypes()[0].getLogicalTypeID(), LogicalTypeID::STRING);
    ASSERT_EQ(result->getNumTuples(), 2u);
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "new");
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "written");
}

TEST_F(EmptyDBTransactionTest, CheckpointOnReadOnlyDatabaseWritesNothing) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE ro(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:ro {id: 1});")->isSuccess());
    systemConfig->readOnly = true;
    createDBAndConn();
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto shadowPath = lbug::storage::StorageUtils::getShadowFilePath(databasePath);
    const auto walExisted = std::filesystem::exists(walPath);
    const auto walSize = walExisted ? std::filesystem::file_size(walPath) : 0;
    auto result = conn->query("CHECKPOINT;");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_EQ(result->getErrorMessage(),
        "Connection exception: Cannot execute write operations in a read-only database!");
    // A caller that skips ClientContext::validateTransaction is refused as well.
    auto* clientContext = getClientContext(*conn);
    EXPECT_THROW(TransactionManager::Get(*clientContext)->checkpoint(*clientContext),
        ConnectionException);
    ASSERT_FALSE(std::filesystem::exists(shadowPath));
    ASSERT_EQ(std::filesystem::exists(walPath), walExisted);
    if (walExisted) {
        ASSERT_EQ(std::filesystem::file_size(walPath), walSize);
    }
    ASSERT_EQ(
        conn->query("MATCH (n:ro) RETURN count(*);")->getNext()->getValue(0)->getValue<int64_t>(),
        1);
}

#ifndef __SINGLE_THREADED__
static void insertNodes(uint64_t startID, uint64_t num, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (uint64_t i = 0; i < num; ++i) {
        auto id = startID + i;
        auto res = conn->query(std::format("CREATE (:test {{id: {}, name: 'Person{}'}});", id, id));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to insert test" << id << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyRejected) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    auto connA = std::make_unique<lbug::main::Connection>(database.get());
    auto connB = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connA->query("CREATE (:Event {id: 1, detail: 'A'});")->isSuccess());
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 1, detail: 'B'});")->isSuccess());
    ASSERT_TRUE(connA->query("COMMIT;")->isSuccess());
    auto commitB = connB->query("COMMIT;");
    ASSERT_FALSE(commitB->isSuccess());
    EXPECT_NE(commitB->getErrorMessage().find("Found duplicated primary key value 1"),
        std::string::npos)
        << commitB->getErrorMessage();

    auto checkSingleRow = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.detail;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 1u);
        auto scanRow = scan->getNext();
        EXPECT_EQ(scanRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(scanRow->getValue(1)->getValue<std::string>(), "A");
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        auto lookupRow = lookup->getNext();
        EXPECT_EQ(lookupRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow->getValue(1)->getValue<std::string>(), "A");
    };
    checkSingleRow(*conn);
    connA.reset();
    connB.reset();
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        checkSingleRow(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyRejectedWithInMemoryHashIndex) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    auto connA = std::make_unique<lbug::main::Connection>(database.get());
    auto connB = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connA->query("CREATE (:Event {id: 1, detail: 'A'});")->isSuccess());
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 1, detail: 'B'});")->isSuccess());
    ASSERT_TRUE(connA->query("COMMIT;")->isSuccess());
    auto commitB = connB->query("COMMIT;");
    ASSERT_FALSE(commitB->isSuccess());
    EXPECT_NE(commitB->getErrorMessage().find("Found duplicated primary key value 1"),
        std::string::npos)
        << commitB->getErrorMessage();

    auto checkSingleRow = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.detail;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 1u);
        auto scanRow = scan->getNext();
        EXPECT_EQ(scanRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(scanRow->getValue(1)->getValue<std::string>(), "A");
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        auto lookupRow = lookup->getNext();
        EXPECT_EQ(lookupRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow->getValue(1)->getValue<std::string>(), "A");
    };
    checkSingleRow(*conn);
    connA.reset();
    connB.reset();
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        checkSingleRow(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyRejectedWithoutHashIndex) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    auto connA = std::make_unique<lbug::main::Connection>(database.get());
    auto connB = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connA->query("CREATE (:Event {id: 1, detail: 'A'});")->isSuccess());
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 1, detail: 'B'});")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 2, detail: 'B2'});")->isSuccess());
    ASSERT_TRUE(connA->query("COMMIT;")->isSuccess());
    auto commitB = connB->query("COMMIT;");
    ASSERT_FALSE(commitB->isSuccess());
    EXPECT_NE(commitB->getErrorMessage().find("Found duplicated primary key value 1"),
        std::string::npos)
        << commitB->getErrorMessage();

    auto checkSingleRow = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 1u);
        auto scanRow = scan->getNext();
        EXPECT_EQ(scanRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(scanRow->getValue(1)->getValue<std::string>(), "A");
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        auto lookupRow = lookup->getNext();
        EXPECT_EQ(lookupRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow->getValue(1)->getValue<std::string>(), "A");
    };
    checkSingleRow(*conn);
    connA.reset();
    connB.reset();
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
        checkSingleRow(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyCopyThenCreateRejected) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    {
        auto connA = std::make_unique<lbug::main::Connection>(database.get());
        auto connB = std::make_unique<lbug::main::Connection>(database.get());
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyA =
            connA->query("COPY Event FROM (UNWIND [1, 2] AS i RETURN i, 'A' + CAST(i AS STRING));");
        ASSERT_TRUE(copyA->isSuccess()) << copyA->getErrorMessage();

        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB->query("CREATE (:Event {id: 1, detail: 'B'});")->isSuccess());
        ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());

        auto commitA = connA->query("COMMIT;");
        ASSERT_FALSE(commitA->isSuccess());
        EXPECT_NE(commitA->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << commitA->getErrorMessage();
    }

    auto checkSingleRow = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 1u);
        auto scanRow = scan->getNext();
        EXPECT_EQ(scanRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(scanRow->getValue(1)->getValue<std::string>(), "B");
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        auto lookupRow = lookup->getNext();
        EXPECT_EQ(lookupRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow->getValue(1)->getValue<std::string>(), "B");
        auto absent = queryConn.query("MATCH (n:Event {id: 2}) RETURN n.id;");
        ASSERT_TRUE(absent->isSuccess()) << absent->getErrorMessage();
        ASSERT_EQ(absent->getNumTuples(), 0u);
    };
    checkSingleRow(*conn);
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        checkSingleRow(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyCopyVsCopyRejected) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    {
        auto connA = std::make_unique<lbug::main::Connection>(database.get());
        auto connB = std::make_unique<lbug::main::Connection>(database.get());
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyA =
            connA->query("COPY Event FROM (UNWIND [1, 2] AS i RETURN i, 'A' + CAST(i AS STRING));");
        ASSERT_TRUE(copyA->isSuccess()) << copyA->getErrorMessage();

        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyB =
            connB->query("COPY Event FROM (UNWIND [1, 3] AS i RETURN i, 'B' + CAST(i AS STRING));");
        ASSERT_TRUE(copyB->isSuccess()) << copyB->getErrorMessage();

        ASSERT_TRUE(connA->query("COMMIT;")->isSuccess());
        auto commitB = connB->query("COMMIT;");
        ASSERT_FALSE(commitB->isSuccess());
        EXPECT_NE(commitB->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << commitB->getErrorMessage();
    }

    auto checkWinningCopy = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 2u);
        auto row1 = scan->getNext();
        EXPECT_EQ(row1->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(row1->getValue(1)->getValue<std::string>(), "A1");
        auto row2 = scan->getNext();
        EXPECT_EQ(row2->getValue(0)->getValue<int64_t>(), 2);
        EXPECT_EQ(row2->getValue(1)->getValue<std::string>(), "A2");

        auto lookup1 = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup1->isSuccess()) << lookup1->getErrorMessage();
        ASSERT_EQ(lookup1->getNumTuples(), 1u);
        auto lookupRow1 = lookup1->getNext();
        EXPECT_EQ(lookupRow1->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow1->getValue(1)->getValue<std::string>(), "A1");

        auto lookup3 = queryConn.query("MATCH (n:Event {id: 3}) RETURN n.id;");
        ASSERT_TRUE(lookup3->isSuccess()) << lookup3->getErrorMessage();
        ASSERT_EQ(lookup3->getNumTuples(), 0u);
    };
    checkWinningCopy(*conn);
    if (!inMemMode) {
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        conn.reset();
        database.reset();
        createDBAndConn();
        checkWinningCopy(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyCopyThenCreateWithoutHashIndex) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    {
        auto connA = std::make_unique<lbug::main::Connection>(database.get());
        auto connB = std::make_unique<lbug::main::Connection>(database.get());
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyA =
            connA->query("COPY Event FROM (UNWIND [1, 2] AS i RETURN i, 'A' + CAST(i AS STRING));");
        ASSERT_TRUE(copyA->isSuccess()) << copyA->getErrorMessage();

        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB->query("CREATE (:Event {id: 1, detail: 'B'});")->isSuccess());
        ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());

        auto commitA = connA->query("COMMIT;");
        ASSERT_FALSE(commitA->isSuccess());
        EXPECT_NE(commitA->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << commitA->getErrorMessage();
    }

    auto checkSingleRow = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 1u);
        auto scanRow = scan->getNext();
        EXPECT_EQ(scanRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(scanRow->getValue(1)->getValue<std::string>(), "B");
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.id, n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        auto lookupRow = lookup->getNext();
        EXPECT_EQ(lookupRow->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(lookupRow->getValue(1)->getValue<std::string>(), "B");
    };
    checkSingleRow(*conn);
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
        checkSingleRow(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicateStringPrimaryKeyWithoutHashIndexAndReinsert) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=false;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id STRING PRIMARY KEY, detail STRING);")->isSuccess());

    // Exercises the staged-key-set branch (numStagedRows <= numOtherRows) with STRING PKs.
    auto connA = std::make_unique<lbug::main::Connection>(database.get());
    auto connB = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    for (int i = 1; i <= 5; ++i) {
        ASSERT_TRUE(connA->query(std::format("CREATE (:Event {{id: 'k{}', detail: 'A{}'}});", i, i))
                        ->isSuccess());
    }
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 'k3', detail: 'B3'});")->isSuccess());
    ASSERT_TRUE(connA->query("COMMIT;")->isSuccess());
    auto commitB = connB->query("COMMIT;");
    ASSERT_FALSE(commitB->isSuccess());
    EXPECT_NE(commitB->getErrorMessage().find("Found duplicated primary key value k3"),
        std::string::npos)
        << commitB->getErrorMessage();

    // Deleting a committed key and re-inserting it in the same transaction must still commit
    // even when another writer commits an unrelated key concurrently (commitTS > startTS + 1).
    ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connA->query("MATCH (n:Event {id: 'k1'}) DELETE n;")->isSuccess());
    ASSERT_TRUE(connA->query("CREATE (:Event {id: 'k1', detail: 'A1_new'});")->isSuccess());
    ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(connB->query("CREATE (:Event {id: 'k6', detail: 'B6'});")->isSuccess());
    ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());
    auto commitA = connA->query("COMMIT;");
    ASSERT_TRUE(commitA->isSuccess()) << commitA->getErrorMessage();

    auto lookupK1 = conn->query("MATCH (n:Event {id: 'k1'}) RETURN n.detail;");
    ASSERT_TRUE(lookupK1->isSuccess()) << lookupK1->getErrorMessage();
    ASSERT_EQ(lookupK1->getNumTuples(), 1u);
    EXPECT_EQ(lookupK1->getNext()->getValue(0)->getValue<std::string>(), "A1_new");

    auto countRes = conn->query("MATCH (n:Event) RETURN count(n);");
    ASSERT_TRUE(countRes->isSuccess()) << countRes->getErrorMessage();
    EXPECT_EQ(countRes->getNext()->getValue(0)->getValue<int64_t>(), 6);
}

TEST_F(EmptyDBTransactionTest,
    CopyCommitWithInMemoryHashIndexAfterConcurrentCommitVisibleToLookups) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE EventMixed(id INT64 PRIMARY KEY, detail STRING);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE Other(id INT64 PRIMARY KEY);")->isSuccess());

    auto checkEventRows = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 2u);
        auto r1 = scan->getNext();
        EXPECT_EQ(r1->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(r1->getValue(1)->getValue<std::string>(), "A1");
        auto r2 = scan->getNext();
        EXPECT_EQ(r2->getValue(0)->getValue<int64_t>(), 2);
        EXPECT_EQ(r2->getValue(1)->getValue<std::string>(), "A2");

        for (int64_t id : {1, 2}) {
            auto lookup =
                queryConn.query(std::format("MATCH (n:Event {{id: {}}}) RETURN n.detail;", id));
            ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
            ASSERT_EQ(lookup->getNumTuples(), 1u);
            EXPECT_EQ(lookup->getNext()->getValue(0)->getValue<std::string>(),
                std::format("A{}", id));
        }
    };

    {
        auto connA = std::make_unique<lbug::main::Connection>(database.get());
        auto connB = std::make_unique<lbug::main::Connection>(database.get());

        // 1. COPY-only commit with commitTS > startTS + 1 (due to concurrent commit on Other).
        // Validation must not publish a stale shared InMemPKHashIndex that misses the COPY rows.
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyA =
            connA->query("COPY Event FROM (UNWIND [1, 2] AS i RETURN i, 'A' + CAST(i AS STRING));");
        ASSERT_TRUE(copyA->isSuccess()) << copyA->getErrorMessage();
        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB->query("CREATE (:Other {id: 100});")->isSuccess());
        ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());
        auto commitA = connA->query("COMMIT;");
        ASSERT_TRUE(commitA->isSuccess()) << commitA->getErrorMessage();

        checkEventRows(*conn);
        auto dupInsert = conn->query("CREATE (:Event {id: 1, detail: 'dup'});");
        ASSERT_FALSE(dupInsert->isSuccess());
        EXPECT_NE(dupInsert->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << dupInsert->getErrorMessage();

        // 2. Mixed COPY + CREATE commit with commitTS > startTS + 1: withAppendedLocalTable must
        // not preserve a cached index that omits the COPY rows.
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyMixed = connA->query(
            "COPY EventMixed FROM (UNWIND [1, 2] AS i RETURN i, 'M' + CAST(i AS STRING));");
        ASSERT_TRUE(copyMixed->isSuccess()) << copyMixed->getErrorMessage();
        ASSERT_TRUE(connA->query("CREATE (:EventMixed {id: 3, detail: 'M3'});")->isSuccess());
        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB->query("CREATE (:Other {id: 200});")->isSuccess());
        ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());
        auto commitMixed = connA->query("COMMIT;");
        ASSERT_TRUE(commitMixed->isSuccess()) << commitMixed->getErrorMessage();

        for (int64_t id : {1, 2, 3}) {
            auto lookup =
                conn->query(std::format("MATCH (n:EventMixed {{id: {}}}) RETURN n.detail;", id));
            ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
            ASSERT_EQ(lookup->getNumTuples(), 1u);
            EXPECT_EQ(lookup->getNext()->getValue(0)->getValue<std::string>(),
                std::format("M{}", id));
        }
        auto dupMixed = conn->query("CREATE (:EventMixed {id: 1, detail: 'dup'});");
        ASSERT_FALSE(dupMixed->isSuccess());
        EXPECT_NE(dupMixed->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << dupMixed->getErrorMessage();
    }
    if (!inMemMode) {
        conn.reset();
        database.reset();
        createDBAndConn();
        checkEventRows(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyCopyAndCreateWithInMemoryHashIndex) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event1(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event2(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    {
        auto connA = std::make_unique<lbug::main::Connection>(database.get());
        auto connB = std::make_unique<lbug::main::Connection>(database.get());

        // Case 1: COPY starts first, CREATE commits first -> COPY rejected at commit.
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyA = connA->query(
            "COPY Event1 FROM (UNWIND [1, 2] AS i RETURN i, 'A' + CAST(i AS STRING));");
        ASSERT_TRUE(copyA->isSuccess()) << copyA->getErrorMessage();
        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connB->query("CREATE (:Event1 {id: 1, detail: 'B'});")->isSuccess());
        ASSERT_TRUE(connB->query("COMMIT;")->isSuccess());
        auto commitA = connA->query("COMMIT;");
        ASSERT_FALSE(commitA->isSuccess());
        EXPECT_NE(commitA->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << commitA->getErrorMessage();

        // Case 2: CREATE stages first, COPY runs & commits first -> CREATE rejected at commit.
        // Disable auto_checkpoint so COPY commits without waiting for connA's open write txn.
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
        ASSERT_TRUE(connA->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(connA->query("CREATE (:Event2 {id: 1, detail: 'A'});")->isSuccess());
        ASSERT_TRUE(connB->query("BEGIN TRANSACTION;")->isSuccess());
        auto copyB = connB->query(
            "COPY Event2 FROM (UNWIND [1, 2] AS i RETURN i, 'B' + CAST(i AS STRING));");
        ASSERT_TRUE(copyB->isSuccess()) << copyB->getErrorMessage();
        auto commitB = connB->query("COMMIT;");
        ASSERT_TRUE(commitB->isSuccess()) << commitB->getErrorMessage();
        auto commitA2 = connA->query("COMMIT;");
        ASSERT_FALSE(commitA2->isSuccess());
        EXPECT_NE(commitA2->getErrorMessage().find("Found duplicated primary key value 1"),
            std::string::npos)
            << commitA2->getErrorMessage();
    }

    auto verifyTables = [&](lbug::main::Connection& queryConn) {
        auto scan1 = queryConn.query("MATCH (n:Event1) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan1->isSuccess()) << scan1->getErrorMessage();
        ASSERT_EQ(scan1->getNumTuples(), 1u);
        auto r1 = scan1->getNext();
        EXPECT_EQ(r1->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(r1->getValue(1)->getValue<std::string>(), "B");
        auto lookup1 = queryConn.query("MATCH (n:Event1 {id: 1}) RETURN n.detail;");
        ASSERT_TRUE(lookup1->isSuccess()) << lookup1->getErrorMessage();
        ASSERT_EQ(lookup1->getNumTuples(), 1u);
        EXPECT_EQ(lookup1->getNext()->getValue(0)->getValue<std::string>(), "B");

        auto scan2 = queryConn.query("MATCH (n:Event2) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan2->isSuccess()) << scan2->getErrorMessage();
        ASSERT_EQ(scan2->getNumTuples(), 2u);
        auto r2a = scan2->getNext();
        EXPECT_EQ(r2a->getValue(0)->getValue<int64_t>(), 1);
        EXPECT_EQ(r2a->getValue(1)->getValue<std::string>(), "B1");
        auto r2b = scan2->getNext();
        EXPECT_EQ(r2b->getValue(0)->getValue<int64_t>(), 2);
        EXPECT_EQ(r2b->getValue(1)->getValue<std::string>(), "B2");
        auto lookup2 = queryConn.query("MATCH (n:Event2 {id: 1}) RETURN n.detail;");
        ASSERT_TRUE(lookup2->isSuccess()) << lookup2->getErrorMessage();
        ASSERT_EQ(lookup2->getNumTuples(), 1u);
        EXPECT_EQ(lookup2->getNext()->getValue(0)->getValue<std::string>(), "B1");
    };
    verifyTables(*conn);
    if (!inMemMode) {
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        conn.reset();
        database.reset();
        createDBAndConn();
        verifyTables(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDuplicatePrimaryKeyCopyVsCopyWithInMemoryHashIndex) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_default_hash_index=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_in_memory_hash_index=true;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());

    std::atomic<bool> start{false};
    std::atomic<int> succeeded{0};
    auto runCopy = [&](const std::string& tag) {
        auto workerConn = std::make_unique<lbug::main::Connection>(database.get());
        while (!start.load(std::memory_order_acquire)) {}
        if (!workerConn->query("BEGIN TRANSACTION;")->isSuccess()) {
            return;
        }
        auto copyRes = workerConn->query(std::format(
            "COPY Event FROM (UNWIND [1, 2] AS i RETURN i, '{}' + CAST(i AS STRING));", tag));
        if (!copyRes->isSuccess()) {
            workerConn->query("ROLLBACK;");
            return;
        }
        if (workerConn->query("COMMIT;")->isSuccess()) {
            succeeded.fetch_add(1, std::memory_order_acq_rel);
        }
    };
    std::thread tA(runCopy, "A");
    std::thread tB(runCopy, "B");
    start.store(true, std::memory_order_release);
    tA.join();
    tB.join();

    ASSERT_EQ(succeeded.load(), 1);
    auto checkCommitted = [&](lbug::main::Connection& queryConn) {
        auto scan = queryConn.query("MATCH (n:Event) RETURN n.id, n.detail ORDER BY n.id;");
        ASSERT_TRUE(scan->isSuccess()) << scan->getErrorMessage();
        ASSERT_EQ(scan->getNumTuples(), 2u);
        auto r1 = scan->getNext();
        EXPECT_EQ(r1->getValue(0)->getValue<int64_t>(), 1);
        const auto winnerDetail = r1->getValue(1)->getValue<std::string>();
        EXPECT_TRUE(winnerDetail == "A1" || winnerDetail == "B1") << winnerDetail;
        auto lookup = queryConn.query("MATCH (n:Event {id: 1}) RETURN n.detail;");
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_EQ(lookup->getNumTuples(), 1u);
        EXPECT_EQ(lookup->getNext()->getValue(0)->getValue<std::string>(), winnerDetail);
    };
    checkCommitted(*conn);
    if (!inMemMode) {
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        conn.reset();
        database.reset();
        createDBAndConn();
        checkCommitted(*conn);
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentDropGraphDuringStagedNodeInsertCommitFailsCleanly) {
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    auto dropConn = std::make_unique<lbug::main::Connection>(database.get());

    // 1. Graph is dropped before the writer commits its staged node insert.
    ASSERT_TRUE(conn->query("CREATE GRAPH drop_race_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Event {id: 1, detail: 'A'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    ASSERT_TRUE(dropConn->query("DROP GRAPH drop_race_graph;")->isSuccess());

    auto commitRes = conn->query("COMMIT;");
    ASSERT_FALSE(commitRes->isSuccess());
    EXPECT_NE(commitRes->getErrorMessage().find("No graph named drop_race_graph"),
        std::string::npos)
        << commitRes->getErrorMessage();
    auto probe = conn->query("RETURN 1;");
    ASSERT_TRUE(probe->isSuccess()) << probe->getErrorMessage();

    // 2. Graph is dropped AND recreated under the same name before the writer commits: catalog
    // identity check must still reject the stale writer cleanly without touching the new graph.
    ASSERT_TRUE(conn->query("CREATE GRAPH drop_race_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Event {id: 1, detail: 'stale'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    ASSERT_TRUE(dropConn->query("DROP GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(dropConn->query("CREATE GRAPH drop_race_graph ANY;")->isSuccess());
    ASSERT_TRUE(dropConn->query("USE GRAPH drop_race_graph;")->isSuccess());
    ASSERT_TRUE(dropConn->query("CREATE NODE TABLE Event(id INT64 PRIMARY KEY, detail STRING);")
                    ->isSuccess());
    ASSERT_TRUE(dropConn->query("USE GRAPH main;")->isSuccess());

    auto commitRecreated = conn->query("COMMIT;");
    ASSERT_FALSE(commitRecreated->isSuccess());
    EXPECT_NE(commitRecreated->getErrorMessage().find("No graph named drop_race_graph"),
        std::string::npos)
        << commitRecreated->getErrorMessage();

    ASSERT_TRUE(dropConn->query("USE GRAPH drop_race_graph;")->isSuccess());
    auto countRes = dropConn->query("MATCH (n:Event) RETURN count(n);");
    ASSERT_TRUE(countRes->isSuccess()) << countRes->getErrorMessage();
    EXPECT_EQ(countRes->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

TEST_F(EmptyDBTransactionTest, ConcurrentNodeInsertions) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    // Disable auto-checkpoint so checkpoint overhead doesn't interfere with
    // concurrent write throughput measurements. Explicit CHECKPOINT at end.
    conn->query("CALL auto_checkpoint=false;");
    auto numThreads = 4;
    auto numInsertsPerThread = 1000;
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(insertNodes, i * numInsertsPerThread, numInsertsPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    conn->query("CHECKPOINT;");
    auto numTotalInsertions = numThreads * numInsertsPerThread;
    auto res = conn->query("MATCH (a:test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, numTotalInsertions);
    res = conn->query("MATCH (a:test) RETURN SUM(a.id) AS SUM_ID;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto sumID = res->getNext()->getValue(0)->getValue<int128_t>();
    ASSERT_EQ(sumID, (numTotalInsertions * (numTotalInsertions - 1)) / 2);
}

TEST_F(EmptyDBTransactionTest, ConcurrentNodeInsertionsRecoverFromWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    auto numThreads = 8;
    auto numInsertsPerThread = 200;
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CHECKPOINT;");

    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(insertNodes, i * numInsertsPerThread, numInsertsPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }

    conn.reset();
    database.reset();
    createDBAndConn();

    auto numTotalInsertions = numThreads * numInsertsPerThread;
    auto res = conn->query("MATCH (a:test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, numTotalInsertions);
    res = conn->query("MATCH (a:test) RETURN SUM(a.id) AS SUM_ID;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNumTuples(), 1);
    auto sumID = res->getNext()->getValue(0)->getValue<int128_t>();
    ASSERT_EQ(sumID, (numTotalInsertions * (numTotalInsertions - 1)) / 2);
}

static void insertNodesWithMixedTypes(uint64_t startID, uint64_t num,
    lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (auto i = 0u; i < num; ++i) {
        auto id = startID + i;
        auto score = 95.5 + (id % 10);
        auto isActive = (id % 2 == 0) ? "true" : "false";
        auto res = conn->query(
            std::format("CREATE (:mixed_test {{id: {}, score: {}, active: {}, name: 'User{}'}});",
                id, score, isActive, id));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to insert mixed_test" << id << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentNodeInsertionsMixedTypes) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    auto numThreads = 4;
    auto numInsertsPerThread = 1000;
    conn->query("CREATE NODE TABLE mixed_test(id INT64 PRIMARY KEY, score DOUBLE, active BOOLEAN, "
                "name STRING);");
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(insertNodesWithMixedTypes, i * numInsertsPerThread,
            numInsertsPerThread, std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    auto numTotalInsertions = numThreads * numInsertsPerThread;
    auto res = conn->query("MATCH (a:mixed_test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, numTotalInsertions);

    res =
        conn->query("MATCH (a:mixed_test) WHERE a.active = true RETURN COUNT(a) AS ACTIVE_COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto activeCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(activeCount, numTotalInsertions / 2);
}

static void insertRelationships(uint64_t startID, uint64_t num, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (auto i = 0u; i < num; ++i) {
        auto fromID = startID + i;
        auto toID = (startID + i + 1) % (num * 4);
        auto weight = 1.0 + (i % 10) * 0.1;
        auto res = conn->query(std::format("MATCH (a:person), (b:person) WHERE a.id = {} AND b.id "
                                           "= {} CREATE (a)-[:knows {{weight: {}}}]->(b);",
            fromID, toID, weight));
        ASSERT_TRUE(res->isSuccess()) << "Failed to insert relationship from " << fromID << " to "
                                      << toID << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentRelationshipInsertions) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    // Disable auto-checkpoint so checkpoint overhead doesn't interfere with
    // concurrent write throughput measurements. Explicit CHECKPOINT at end.
    conn->query("CALL auto_checkpoint=false;");
    auto numThreads = 4;
    auto numInsertsPerThread = 2000;
    auto numTotalInsertions = numThreads * numInsertsPerThread;

    conn->query("CREATE NODE TABLE person(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE REL TABLE knows(FROM person TO person, weight DOUBLE);");

    conn->query("BEGIN TRANSACTION;");
    for (auto i = 0; i < numTotalInsertions; ++i) {
        auto res = conn->query(std::format("CREATE (:person {{id: {}, name: 'Person{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }
    conn->query("COMMIT;");
    // Flush setup data before the concurrent phase so WAL is clean.
    conn->query("CHECKPOINT;");

    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(insertRelationships, i * numInsertsPerThread, numInsertsPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    conn->query("CHECKPOINT;");

    auto res = conn->query("MATCH ()-[r:knows]->() RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, numTotalInsertions);

    res = conn->query("MATCH ()-[r:knows]->() RETURN AVG(r.weight) AS AVG_WEIGHT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto avgWeight = res->getNext()->getValue(0)->getValue<double>();
    ASSERT_GT(avgWeight, 1.0);
    ASSERT_LT(avgWeight, 2.0);
}

static void insertComplexRelationships(uint64_t startID, uint64_t num,
    lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (auto i = 0u; i < num; ++i) {
        auto userID = startID + i;
        auto productID = (startID + i) % (num * 2);
        auto rating = 1 + (i % 5);
        auto isVerified = (i % 3 == 0) ? "true" : "false";
        auto res =
            conn->query(std::format("MATCH (u:user), (p:product) WHERE u.id = {} AND p.id = {} "
                                    "CREATE (u)-[:rates {{rating: {}, verified: {}}}]->(p);",
                userID, productID, rating, isVerified));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to insert rating from user " << userID << " to product " << productID << ": "
            << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentComplexRelationshipInsertions) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    auto numThreads = 3;
    auto numInsertsPerThread = 1500;
    auto numTotalInsertions = numThreads * numInsertsPerThread;

    conn->query("CREATE NODE TABLE user(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE NODE TABLE product(id INT64 PRIMARY KEY, title STRING);");
    conn->query("CREATE REL TABLE rates(FROM user TO product, rating INT64, verified BOOLEAN);");

    conn->query("BEGIN TRANSACTION;");
    for (auto i = 0; i < numTotalInsertions; ++i) {
        auto res = conn->query(std::format("CREATE (:user {{id: {}, name: 'User{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }
    for (auto i = 0; i < numTotalInsertions * 2; ++i) {
        auto res =
            conn->query(std::format("CREATE (:product {{id: {}, title: 'Product{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }
    conn->query("COMMIT;");

    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(insertComplexRelationships, i * numInsertsPerThread,
            numInsertsPerThread, std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }

    auto res = conn->query("MATCH ()-[r:rates]->() RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, numTotalInsertions);

    res = conn->query(
        "MATCH ()-[r:rates]->() WHERE r.verified = true RETURN COUNT(r) AS VERIFIED_COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto verifiedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(verifiedCount, numTotalInsertions / 3);
}

static void updateNodes(uint64_t startID, uint64_t num, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (uint64_t i = 0; i < num; ++i) {
        auto id = startID + i;
        auto newName = std::format("UPerson{}", id);
        auto res = conn->query(
            std::format("MATCH (n:test) WHERE n.id = {} SET n.name = '{}';", id, newName));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to update test" << id << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentNodeUpdates) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    // Disable auto-checkpoint so checkpoint overhead doesn't interfere with
    // concurrent write throughput measurements. Explicit CHECKPOINT at end.
    conn->query("CALL auto_checkpoint=false;");
    auto numThreads = 4;
    auto numUpdatesPerThread = 3000;
    auto numTotalNodes = numThreads * numUpdatesPerThread;

    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");

    // First insert all nodes
    for (auto i = 0; i < numTotalNodes; ++i) {
        auto res = conn->query(std::format("CREATE (:test {{id: {}, name: 'Person{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }

    // Verify initial state
    auto res = conn->query("MATCH (a:test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto initialCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(initialCount, numTotalNodes);
    // Flush setup data before the concurrent phase so WAL is clean.
    conn->query("CHECKPOINT;");

    // Update concurrently
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(updateNodes, i * numUpdatesPerThread, numUpdatesPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    conn->query("CHECKPOINT;");

    // Verify all nodes were updated
    res =
        conn->query("MATCH (a:test) WHERE a.name STARTS WITH 'UPerson' RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto updatedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(updatedCount, numTotalNodes);
}

static void updateMixedTypeNodes(uint64_t startID, uint64_t num, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (auto i = 0u; i < num; ++i) {
        auto id = startID + i;
        auto newScore = 100.0 + (id % 20);
        auto newActive = (id % 3 == 0) ? "false" : "true";
        auto newName = std::format("UpdatedUser{}", id);
        auto res = conn->query(std::format(
            "MATCH (n:mixed_test) WHERE n.id = {} SET n.score = {}, n.active = {}, n.name = '{}';",
            id, newScore, newActive, newName));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to update mixed_test" << id << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentMixedTypeUpdates) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    auto numThreads = 4;
    auto numUpdatesPerThread = 2500;
    auto numTotalNodes = numThreads * numUpdatesPerThread;

    conn->query("CREATE NODE TABLE mixed_test(id INT64 PRIMARY KEY, score DOUBLE, active BOOLEAN, "
                "name STRING);");

    // First insert all nodes with initial values
    for (auto i = 0; i < numTotalNodes; ++i) {
        auto score = 95.5 + (i % 10);
        auto isActive = (i % 2 == 0) ? "true" : "false";
        auto res = conn->query(
            std::format("CREATE (:mixed_test {{id: {}, score: {}, active: {}, name: 'User{}'}});",
                i, score, isActive, i));
        ASSERT_TRUE(res->isSuccess());
    }

    // Verify initial state
    auto res = conn->query("MATCH (a:mixed_test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto initialCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(initialCount, numTotalNodes);

    // Update concurrently
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(updateMixedTypeNodes, i * numUpdatesPerThread, numUpdatesPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }

    // Verify all nodes were updated
    res = conn->query(
        "MATCH (a:mixed_test) WHERE a.name STARTS WITH 'UpdatedUser' RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto updatedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(updatedCount, numTotalNodes);

    // Verify score updates (all should be >= 100.0)
    res = conn->query("MATCH (a:mixed_test) WHERE a.score >= 100.0 RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto scoreUpdatedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(scoreUpdatedCount, numTotalNodes);

    // Verify boolean updates (distribution should be different from initial)
    res =
        conn->query("MATCH (a:mixed_test) WHERE a.active = false RETURN COUNT(a) AS FALSE_COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto falseCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(falseCount, 3334);
}

static void updateRelationships(uint64_t startID, uint64_t num, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    for (auto i = 0u; i < num; ++i) {
        auto fromID = startID + i;
        auto toID = (startID + i + 1) % (num * 4);
        auto newWeight = 10.0 + (i % 5) * 2.0;
        auto res = conn->query(std::format("MATCH (a:person)-[r:knows]->(b:person) WHERE a.id = "
                                           "{} AND b.id = {} SET r.weight = {};",
            fromID, toID, newWeight));
        ASSERT_TRUE(res->isSuccess()) << "Failed to update relationship from " << fromID << " to "
                                      << toID << ": " << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentRelationshipUpdates) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    // Disable auto-checkpoint so checkpoint overhead doesn't interfere with
    // concurrent write throughput measurements. Explicit CHECKPOINT at end.
    conn->query("CALL auto_checkpoint=false;");
    auto numThreads = 4;
    auto numUpdatesPerThread = 1500;
    auto numTotalUpdates = numThreads * numUpdatesPerThread;

    conn->query("CREATE NODE TABLE person(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE REL TABLE knows(FROM person TO person, weight DOUBLE);");

    // Create nodes
    for (auto i = 0; i < numTotalUpdates; ++i) {
        auto res = conn->query(std::format("CREATE (:person {{id: {}, name: 'Person{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }

    // Create relationships
    for (auto i = 0; i < numTotalUpdates; ++i) {
        auto fromID = i;
        auto toID = (i + 1) % numTotalUpdates;
        auto weight = 1.0 + (i % 10) * 0.1;
        auto res = conn->query(std::format("MATCH (a:person), (b:person) WHERE a.id = {} AND b.id "
                                           "= {} CREATE (a)-[:knows {{weight: {}}}]->(b);",
            fromID, toID, weight));
        ASSERT_TRUE(res->isSuccess());
    }

    // Verify initial relationships
    auto res = conn->query("MATCH ()-[r:knows]->() RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto initialCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(initialCount, numTotalUpdates);
    // Flush setup data before the concurrent phase so WAL is clean.
    conn->query("CHECKPOINT;");

    // Update relationships concurrently
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        threads.emplace_back(updateRelationships, i * numUpdatesPerThread, numUpdatesPerThread,
            std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    conn->query("CHECKPOINT;");

    // Verify all relationships were updated (all weights should be >= 10.0)
    res = conn->query("MATCH ()-[r:knows]->() WHERE r.weight >= 10.0 RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto updatedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(updatedCount, numTotalUpdates);
}

static void updateNodesWithMixedTransactions(uint64_t startID, uint64_t num, bool shouldCommit,
    lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    conn->query("BEGIN TRANSACTION;");
    for (uint64_t i = 0; i < num; ++i) {
        auto id = startID + i;
        auto newName = std::format("TxPerson{}", id);
        auto res = conn->query(
            std::format("MATCH (n:test) WHERE n.id = {} SET n.name = '{}';", id, newName));
        ASSERT_TRUE(res->isSuccess())
            << "Failed to update test" << id << ": " << res->getErrorMessage();
    }
    if (shouldCommit) {
        auto res = conn->query("COMMIT;");
        ASSERT_TRUE(res->isSuccess()) << "Failed to update commit:" << res->getErrorMessage();
    } else {
        auto res = conn->query("ROLLBACK;");
        ASSERT_TRUE(res->isSuccess()) << "Failed to update rollback:" << res->getErrorMessage();
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentNodeUpdatesWithMixedTransactions) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    auto numThreads = 4;
    auto numUpdatesPerThread = 100;
    auto numTotalNodes = numThreads * numUpdatesPerThread;

    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");

    // Insert initial nodes
    for (auto i = 0; i < numTotalNodes; ++i) {
        auto res = conn->query(std::format("CREATE (:test {{id: {}, name: 'Person{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }

    // Verify initial state
    auto res = conn->query("MATCH (a:test) RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto initialCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(initialCount, numTotalNodes);

    // Update concurrently with mixed transactions (half commit, half rollback)
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        bool shouldCommit = (i % 2 == 0); // Even threads commit, odd threads rollback
        threads.emplace_back(updateNodesWithMixedTransactions, i * numUpdatesPerThread,
            numUpdatesPerThread, shouldCommit, std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }

    // Verify only committed transactions persisted (half of the updates)
    res =
        conn->query("MATCH (a:test) WHERE a.name STARTS WITH 'TxPerson' RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto committedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(committedCount, 200);

    // Verify rollback transactions didn't persist
    res = conn->query("MATCH (a:test) WHERE a.name STARTS WITH 'Person' RETURN COUNT(a) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto originalCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(originalCount, 200);
}

static void updateRelationshipsWithMixedTransactions(uint64_t startID, uint64_t num,
    bool shouldCommit, lbug::main::Database& database) {
    auto conn = std::make_unique<lbug::main::Connection>(&database);
    conn->query("BEGIN TRANSACTION;");
    for (auto i = 0u; i < num; ++i) {
        auto fromID = startID + i;
        auto toID = startID + i;
        auto newWeight = 200.0;
        auto res = conn->query(std::format("MATCH (a:person)-[r:knows]->(b:person) WHERE a.id = "
                                           "{} AND b.id = {} SET r.weight = {};",
            fromID, toID, newWeight));
        ASSERT_TRUE(res->isSuccess()) << "Failed to update relationship from " << fromID << " to "
                                      << toID << ": " << res->getErrorMessage();
    }
    if (shouldCommit) {
        conn->query("COMMIT;");
    } else {
        conn->query("ROLLBACK;");
    }
}

TEST_F(EmptyDBTransactionTest, ConcurrentRelationshipUpdatesWithMixedTransactions) {
    if (systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL enable_multi_writes=true;");
    auto numThreads = 4;
    auto numUpdatesPerThread = 1000;
    auto numTotalUpdates = numThreads * numUpdatesPerThread;

    conn->query("CREATE NODE TABLE person(id INT64 PRIMARY KEY, name STRING);");
    conn->query("CREATE REL TABLE knows(FROM person TO person, weight DOUBLE);");

    // Create nodes
    for (auto i = 0; i < numTotalUpdates; ++i) {
        auto res = conn->query(std::format("CREATE (:person {{id: {}, name: 'Person{}'}});", i, i));
        ASSERT_TRUE(res->isSuccess());
    }

    // Create relationships with initial weights
    for (auto i = 0; i < numTotalUpdates; ++i) {
        auto fromID = i;
        auto toID = i;
        auto weight = 20.0;
        auto res = conn->query(std::format("MATCH (a:person), (b:person) WHERE a.id = {} AND b.id "
                                           "= {} CREATE (a)-[:knows {{weight: {}}}]->(b);",
            fromID, toID, weight));
        ASSERT_TRUE(res->isSuccess());
    }

    // Verify initial relationships
    auto res = conn->query("MATCH ()-[r:knows]->() RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto initialCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(initialCount, numTotalUpdates);

    // Update relationships with mixed transactions
    std::vector<std::thread> threads;
    for (auto i = 0; i < numThreads; ++i) {
        bool shouldCommit = (i % 3 != 0);
        threads.emplace_back(updateRelationshipsWithMixedTransactions, i * numUpdatesPerThread,
            numUpdatesPerThread, shouldCommit, std::ref(*database));
    }
    for (auto& thread : threads) {
        thread.join();
    }

    res = conn->query("MATCH ()-[r:knows]->() WHERE r.weight = 200.0 RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto committedCount = res->getNext()->getValue(0)->getValue<int64_t>();
    auto expectedCommitted = numTotalUpdates / 2;
    ASSERT_EQ(committedCount, expectedCommitted);

    res = conn->query("MATCH ()-[r:knows]->() WHERE r.weight = 20.0 RETURN COUNT(r) AS COUNT;");
    ASSERT_TRUE(res->isSuccess());
    ASSERT_EQ(res->getNumTuples(), 1);
    auto originalCount = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(originalCount, numTotalUpdates / 2);
}
#endif

namespace {
// Fails the first buffer reservation of the next commit's publish step, after its WAL record.
class FailOnceInCommitBufferManager final : public lbug::storage::BufferManager {
public:
    using lbug::storage::BufferManager::BufferManager;

    bool reserve(uint64_t sizeToReserve) override {
        auto* transaction = ctx ? Transaction::Get(*ctx) : nullptr;
        if (transaction && transaction->getCommitTS() != INVALID_TRANSACTION &&
            failNextCommit.exchange(false)) {
            if (failAbortToo) {
                // Logging the ABORT record then fails as well.
                lbug::storage::WAL::Get(*ctx)->poison("injected failure");
            }
            return false;
        }
        return lbug::storage::BufferManager::reserve(sizeToReserve);
    }

    lbug::main::ClientContext* ctx = nullptr;
    std::atomic<bool> failNextCommit = false;
    bool failAbortToo = false;
};

// The bytes of one framed WAL record, with its checksum when the WAL has them.
static std::vector<char> walRecordBytes(const lbug::storage::WALRecord& record,
    bool enableChecksums) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    lbug::storage::WALRecord::serializeWithLength(serializer, record);
    auto data = writer->getData();
    std::vector<char> bytes(data.data.get(), data.data.get() + data.size);
    if (enableChecksums) {
        const auto recordChecksum = checksum(data.data.get(), data.size);
        const auto* checksumBytes = reinterpret_cast<const char*>(&recordChecksum);
        bytes.insert(bytes.end(), checksumBytes, checksumBytes + sizeof(recordChecksum));
    }
    return bytes;
}

class FailedCommitTest : public EmptyDBTest {
public:
    void TearDown() override {
        // The connection goes before the database, which checkpoints on close.
        if (bm) {
            bm->ctx = nullptr;
        }
        EmptyDBTest::TearDown();
    }

    void constructFailingDB() {
        auto constructBM = [&](const lbug::main::Database& db) {
            auto manager = std::make_unique<FailOnceInCommitBufferManager>(databasePath,
                databasePath + ".tmp", systemConfig->bufferPoolSize, systemConfig->maxDBSize,
                getFileSystem(db), systemConfig->readOnly);
            bm = manager.get();
            return manager;
        };
        database = BaseGraphTest::constructDB(databasePath, *systemConfig, constructBM);
        conn = std::make_unique<lbug::main::Connection>(database.get());
        bm->ctx = conn->getClientContext();
        query("CALL force_checkpoint_on_close=false");
        query("CALL auto_checkpoint=false");
    }

    void query(const std::string& statement) {
        auto result = conn->query(statement);
        ASSERT_TRUE(result->isSuccess()) << statement << ": " << result->getErrorMessage();
    }

    void commitFailingOnce() {
        getMemoryManager(*database)->releaseReusableBuffers();
        bm->failNextCommit = true;
        auto commit = conn->query("COMMIT");
        ASSERT_FALSE(commit->isSuccess());
        ASSERT_FALSE(hasActiveTransaction(*conn));
    }

    // Tears down without a closing checkpoint, as when the process dies, and reopens with the
    // default buffer manager.
    void crashAndReopen() {
        if (bm) {
            bm->ctx = nullptr;
            bm = nullptr;
        }
        conn.reset();
        database.reset();
        createDBAndConn();
    }

    void appendAbort(const std::string& walPath, uint64_t abortedStart, uint64_t bytesToDrop) {
        const auto bytes =
            walRecordBytes(lbug::storage::AbortRecord{abortedStart}, systemConfig->enableChecksums);
        std::ofstream wal{walPath, std::ios::binary | std::ios::app};
        wal.write(bytes.data(), static_cast<std::streamsize>(bytes.size() - bytesToDrop));
    }

    void crashAndReopenWithAbort(const std::string& walPath, uint64_t abortedStart,
        uint64_t bytesToDrop) {
        conn.reset();
        database.reset();
        appendAbort(walPath, abortedStart, bytesToDrop);
        createDBAndConn();
    }

    int64_t count(const std::string& query) {
        auto result = conn->query(query);
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->isSuccess() ? result->getNext()->getValue(0)->getValue<int64_t>() : -1;
    }

    void expectFailedCommitNotAppliedAfterCrash() {
        constructFailingDB();
        query("CREATE NODE TABLE A(id INT64 PRIMARY KEY, b INT64)");
        query("CREATE REL TABLE T(FROM A TO A)");
        query("CREATE (:A {id: 0, b: 0}), (:A {id: 1, b: 0})");
        const auto insert = "MATCH (a:A {id: 0}), (c:A {id: 1}) CREATE (a)-[:T]->(c)";
        query(insert);
        query("CHECKPOINT");
        query("BEGIN TRANSACTION");
        query("MATCH (a:A {id: 0}) SET a.b = 1");
        query(insert);
        commitFailingOnce();
        crashAndReopen();
        EXPECT_EQ(count("MATCH (:A)-[t:T]->(:A) RETURN count(t)"), 1);
        EXPECT_EQ(count("MATCH (a:A) WHERE a.b = 1 RETURN count(a)"), 0);
    }

    FailOnceInCommitBufferManager* bm = nullptr;
};

class FailedCommitWithoutChecksumsTest : public FailedCommitTest {
public:
    void SetUp() override {
        FailedCommitTest::SetUp();
        systemConfig->enableChecksums = false;
    }
};

} // namespace

// The COMMIT record is in the WAL when applying the transaction fails, so without its ABORT
// record recovery applied what the connection had rolled back.
TEST_F(FailedCommitTest, FailedCommitIsNotAppliedAfterCrash) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    expectFailedCommitNotAppliedAfterCrash();
}

// Without per-record checksums the transaction's records start at other offsets, which the ABORT
// record must still name.
TEST_F(FailedCommitWithoutChecksumsTest, FailedCommitIsNotAppliedAfterCrash) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    expectFailedCommitNotAppliedAfterCrash();
}

// A client retrying the failed insert of a primary key left a database that no longer opened.
TEST_F(FailedCommitTest, RetriedPrimaryKeyInsertReopensAfterCrash) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    constructFailingDB();
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CREATE (:A {id: 1})");
    query("CHECKPOINT");
    query("BEGIN TRANSACTION");
    query("CREATE (:A {id: 2})");
    commitFailingOnce();
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 2 RETURN count(a)"), 0);
    query("CREATE (:A {id: 2})");
    crashAndReopen();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 2);
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 2 RETURN count(a)"), 1);
}

TEST_F(FailedCommitTest, FailedCommitOfTwoTablesLeavesNeither) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    constructFailingDB();
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CREATE NODE TABLE B(id INT64 PRIMARY KEY)");
    query("CREATE REL TABLE T(FROM A TO B)");
    query("CREATE (:A {id: 0}), (:B {id: 0})");
    query("CHECKPOINT");
    query("BEGIN TRANSACTION");
    query("CREATE (:A {id: 1})");
    query("MATCH (a:A {id: 0}), (b:B {id: 0}) CREATE (a)-[:T]->(b)");
    commitFailingOnce();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 1);
    EXPECT_EQ(count("MATCH ()-[t:T]->() RETURN count(t)"), 0);
    crashAndReopen();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 1);
    EXPECT_EQ(count("MATCH ()-[t:T]->() RETURN count(t)"), 0);
}

// An ABORT record skips exactly the transaction whose records start at the offset it names, not
// the ones around it.
TEST_F(FailedCommitTest, AbortRecordSkipsOnlyTheNamedTransaction) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false");
    query("CALL auto_checkpoint=false");
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    query("CREATE (:A {id: 0})");
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto abortedStart = std::filesystem::file_size(walPath);
    query("CREATE (:A {id: 1})");
    query("CREATE (:A {id: 2})");
    crashAndReopenWithAbort(walPath, abortedStart, 0 /* bytesToDrop */);
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 1 RETURN count(a)"), 0);
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 2);
}

// The other writer's commits before and after the failed one stay: the ABORT names only its block.
TEST_F(FailedCommitTest, FailedCommitLeavesOtherWritersCommits) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    constructFailingDB();
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    auto other = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(other->query("CREATE (:A {id: 1})")->isSuccess());
    ASSERT_TRUE(other->query("BEGIN TRANSACTION")->isSuccess());
    ASSERT_TRUE(other->query("CREATE (:A {id: 3})")->isSuccess());
    query("BEGIN TRANSACTION");
    query("CREATE (:A {id: 2})");
    commitFailingOnce();
    ASSERT_TRUE(other->query("COMMIT")->isSuccess());
    other.reset();
    crashAndReopen();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 2);
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 2 RETURN count(a)"), 0);
}

// A crash while the ABORT record was being written leaves it torn: the transaction stands, as
// after any crash during its COMMIT.
TEST_F(FailedCommitTest, TornAbortRecordLeavesTheTransaction) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false");
    query("CALL auto_checkpoint=false");
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    query("CREATE (:A {id: 0})");
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto abortedStart = std::filesystem::file_size(walPath);
    query("CREATE (:A {id: 1})");
    crashAndReopenWithAbort(walPath, abortedStart, 3 /* bytesToDrop */);
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 2);
}

// When even the ABORT record cannot be logged, the WAL refuses writes and the next open applies
// the transaction, as the error says.
TEST_F(FailedCommitTest, FailedAbortLeavesTheTransactionToRecovery) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    constructFailingDB();
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    query("BEGIN TRANSACTION");
    query("CREATE (:A {id: 1})");
    getMemoryManager(*database)->releaseReusableBuffers();
    bm->failAbortToo = true;
    bm->failNextCommit = true;
    auto commit = conn->query("COMMIT");
    ASSERT_FALSE(commit->isSuccess());
    EXPECT_NE(commit->getErrorMessage().find("logging its abort failed"), std::string::npos)
        << commit->getErrorMessage();
    auto write = conn->query("CREATE (:A {id: 2})");
    ASSERT_FALSE(write->isSuccess());
    EXPECT_NE(write->getErrorMessage().find("refuses further writes"), std::string::npos)
        << write->getErrorMessage();
    crashAndReopen();
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 1 RETURN count(a)"), 1);
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 2 RETURN count(a)"), 0);
}

// A crash after a checkpoint rotated the WAL leaves the ABORT in the frozen WAL, whose recovery
// finishes the interrupted checkpoint; the transaction stays skipped across both opens.
TEST_F(FailedCommitTest, AbortRecordSkipsTheTransactionInAFrozenWAL) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false");
    query("CALL auto_checkpoint=false");
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    query("CREATE (:A {id: 0})");
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto abortedStart = std::filesystem::file_size(walPath);
    query("CREATE (:A {id: 1})");
    conn.reset();
    database.reset();
    appendAbort(walPath, abortedStart, 0 /* bytesToDrop */);
    std::filesystem::rename(walPath,
        lbug::storage::StorageUtils::getCheckpointWALFilePath(databasePath));
    createDBAndConn();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 1);
    conn.reset();
    database.reset();
    createDBAndConn();
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 1);
    EXPECT_EQ(count("MATCH (a:A) WHERE a.id = 0 RETURN count(a)"), 1);
}

TEST_F(FailedCommitTest, AbortRecordNamingNoTransactionIsIgnored) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false");
    query("CALL auto_checkpoint=false");
    query("CREATE NODE TABLE A(id INT64 PRIMARY KEY)");
    query("CHECKPOINT");
    query("CREATE (:A {id: 0})");
    const auto walPath = lbug::storage::StorageUtils::getWALFilePath(databasePath);
    const auto middleOfARecord = std::filesystem::file_size(walPath) - 1;
    query("CREATE (:A {id: 1})");
    crashAndReopenWithAbort(walPath, middleOfARecord, 0 /* bytesToDrop */);
    EXPECT_EQ(count("MATCH (a:A) RETURN count(a)"), 2);
}

TEST_F(FailedCommitTest, KeepsCheckpointedRels) {
    auto constructBM = [&](const lbug::main::Database& db) {
        auto manager = std::make_unique<FailOnceInCommitBufferManager>(databasePath,
            databasePath + ".tmp", systemConfig->bufferPoolSize, systemConfig->maxDBSize,
            getFileSystem(db), systemConfig->readOnly);
        bm = manager.get();
        return manager;
    };
    database = BaseGraphTest::constructDB(databasePath, *systemConfig, constructBM);
    conn = std::make_unique<lbug::main::Connection>(database.get());
    bm->ctx = conn->getClientContext();
    auto countRels = [&]() {
        return conn->query("MATCH (:A)-[t:T]->(:A) RETURN count(t)")
            ->getNext()
            ->getValue(0)
            ->getValue<int64_t>();
    };
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE A(id INT64 PRIMARY KEY, b INT64)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE T(FROM A TO A)")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:A {id: 0, b: 0}), (:A {id: 1, b: 0})")->isSuccess());
    const auto insert = "MATCH (a:A {id: 0}), (c:A {id: 1}) CREATE (a)-[:T]->(c)";
    ASSERT_TRUE(conn->query(insert)->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    // The SET pre-allocates the undo buffer, so the first reservation during COMMIT is the
    // relationship append.
    ASSERT_TRUE(conn->query("MATCH (a:A {id: 0}) SET a.b = 1")->isSuccess());
    ASSERT_TRUE(conn->query(insert)->isSuccess());
    // A buffer kept for reuse would be released to retry the failed reservation.
    getMemoryManager(*database)->releaseReusableBuffers();
    bm->failNextCommit = true;
    auto commit = conn->query("COMMIT");
    ASSERT_FALSE(commit->isSuccess());
    ASSERT_FALSE(hasActiveTransaction(*conn));
    EXPECT_EQ(countRels(), 1);

    ASSERT_TRUE(conn->query(insert)->isSuccess());
    EXPECT_EQ(countRels(), 2);
    ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    EXPECT_EQ(countRels(), 2);
}
