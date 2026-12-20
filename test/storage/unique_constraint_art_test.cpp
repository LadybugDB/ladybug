#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/constraint_catalog_entry.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/exception/runtime.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "common/types/interval_t.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "graph_test/private_graph_test.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/storage_manager.h"
#include "transaction/transaction.h"
#include <format>

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::storage;

namespace lbug {
namespace testing {

// Cypher single-quoted string literals treat backslash as an escape character, so Windows
// native paths (e.g. C:\...\file.csv) fail to parse. generic_string() always uses '/'
// separators, matching the convention in TestHelper::getTempDir/getTempDBPathStr.
static std::string toCypherPath(const std::filesystem::path& path) {
    return path.generic_string();
}

TEST(UniqueConstraintArtUnitTest, CompositeKeyEncodingAndArtOperations) {
    auto art = ArtPrimaryKeyIndex::createUniqueConstraintIndex("c_test", 1);
    EXPECT_TRUE(art->isEmpty());

    BufferManager bm(":memory:", "", 256 * 1024 * 1024 /*bufferPoolSize*/,
        512 * 1024 * 1024 /*maxDBSize*/, nullptr, true);
    MemoryManager mm(&bm, nullptr);

    auto state = std::make_shared<DataChunkState>();
    state->setToFlat();
    state->getSelVectorUnsafe().setToUnfiltered(1);

    ValueVector intVec(LogicalType::INT64(), &mm, state);
    ValueVector strVec(LogicalType::STRING(), &mm, state);
    ValueVector dblVec(LogicalType::DOUBLE(), &mm, state);

    // -0.0 and +0.0 encode identically for UNIQUE constraints.
    intVec.setValue<int64_t>(0, 42);
    strVec.setValue<std::string>(0, std::string("a\0b\1c", 5));
    dblVec.setValue<double>(0, -0.0);
    auto k1 = ArtKey::encodeCompositeSelected({&intVec, &strVec, &dblVec});
    ASSERT_TRUE(k1.has_value());

    dblVec.setValue<double>(0, 0.0);
    auto k2 = ArtKey::encodeCompositeSelected({&intVec, &strVec, &dblVec});
    ASSERT_TRUE(k2.has_value());
    EXPECT_EQ(*k1, *k2);

    // Embedded NULs vs boundary split never collide, and long (non-inlined) strings round-trip.
    strVec.setValue<std::string>(0, "a");
    auto k3 = ArtKey::encodeCompositeSelected({&intVec, &strVec, &dblVec});
    ASSERT_TRUE(k3.has_value());
    EXPECT_NE(*k1, *k3);

    strVec.setValue<std::string>(0, "long_non_inlined_string_key_value_0123456789");
    auto kLong = ArtKey::encodeCompositeSelected({&intVec, &strVec, &dblVec});
    ASSERT_TRUE(kLong.has_value());
    EXPECT_NE(*k1, *kLong);
    EXPECT_NE(*k3, *kLong);

    // NULL part yields nullopt.
    strVec.setNull(0, true);
    EXPECT_FALSE(ArtKey::encodeCompositeSelected({&intVec, &strVec, &dblVec}).has_value());
    strVec.setNull(0, false);

    // Equivalent intervals (1 month == 30 days) encode identically.
    ValueVector ivVec(LogicalType::INTERVAL(), &mm, state);
    ivVec.setValue<interval_t>(0, interval_t{1, 0, 0});
    auto iv1 = ArtKey::encodeCompositeSelected({&ivVec});
    ivVec.setValue<interval_t>(0, interval_t{0, 30, 0});
    auto iv2 = ArtKey::encodeCompositeSelected({&ivVec});
    ASSERT_TRUE(iv1.has_value() && iv2.has_value());
    EXPECT_EQ(*iv1, *iv2);

    // ART unique-key CRUD & stealTreeFrom.
    EXPECT_TRUE(art->insertUniqueKey(*k1));
    EXPECT_FALSE(art->insertUniqueKey(*k2));
    EXPECT_TRUE(art->containsKey(*k1));
    EXPECT_FALSE(art->containsKey(*k3));
    EXPECT_FALSE(art->isEmpty());
    EXPECT_TRUE(art->insertUniqueKey(*k3));

    std::vector<std::vector<uint8_t>> collected;
    art->forEachKey([&](const std::vector<uint8_t>& k) { collected.push_back(k); });
    EXPECT_EQ(collected.size(), 2u);

    auto target = ArtPrimaryKeyIndex::createUniqueConstraintIndex("c_target", 1);
    target->stealTreeFrom(*art);
    EXPECT_TRUE(art->isEmpty());
    EXPECT_TRUE(target->containsKey(*k1));
    EXPECT_TRUE(target->containsKey(*k3));
    EXPECT_TRUE(target->eraseUniqueKey(*k1));
    EXPECT_FALSE(target->eraseUniqueKey(*k1));
    EXPECT_FALSE(target->containsKey(*k1));
    EXPECT_TRUE(target->eraseUniqueKey(*k3));
    EXPECT_TRUE(target->isEmpty());
}

TEST(UniqueConstraintArtUnitTest, NodeReuseAcrossDeleteCycles) {
    auto art = ArtPrimaryKeyIndex::createUniqueConstraintIndex("c_reuse", 1);
    BufferManager bm(":memory:", "", 64 * 1024 * 1024, 128 * 1024 * 1024, nullptr, true);
    MemoryManager mm(&bm, nullptr);
    auto state = std::make_shared<DataChunkState>();
    state->setToFlat();
    state->getSelVectorUnsafe().setToUnfiltered(1);
    ValueVector intVec(LogicalType::INT64(), &mm, state);

    constexpr int64_t kKeysPerCycle = 20000;
    uint64_t allocatedAfterFirstCycle = 0;
    for (int64_t cycle = 0; cycle < 5; ++cycle) {
        std::vector<std::vector<uint8_t>> keys;
        keys.reserve(kKeysPerCycle);
        for (int64_t i = 0; i < kKeysPerCycle; ++i) {
            intVec.setValue<int64_t>(0, cycle * 1000000 + i);
            auto k = ArtKey::encodeCompositeSelected({&intVec});
            ASSERT_TRUE(k.has_value());
            ASSERT_TRUE(art->insertUniqueKey(*k));
            keys.push_back(std::move(*k));
        }
        if (cycle == 0) {
            allocatedAfterFirstCycle = art->getAllocatedNodeCount();
            ASSERT_GT(allocatedAfterFirstCycle, 1000u);
        }
        for (const auto& k : keys) {
            ASSERT_TRUE(art->eraseUniqueKey(k));
        }
        EXPECT_TRUE(art->isEmpty());
    }
    // Subsequent cycles reuse erased nodes from the free list instead of growing unboundedly.
    EXPECT_LE(art->getAllocatedNodeCount(), allocatedAfterFirstCycle * 2);
}

TEST(UniqueConstraintArtUnitTest, DeserializeConstraintIndexesRejectsCorruptedMetadata) {
    main::Database db("", main::SystemConfig{});
    auto* sm = db.getStorageManager();
    main::ClientContext ctx(&db);

    auto runDeserialize = [&](const BufferWriter& writer) {
        Deserializer deSer(std::make_unique<BufferReader>(writer.getBlobData(), writer.getSize()));
        sm->deserializeConstraintIndexes(&ctx, deSer);
    };

    // 1. Wrong indexType rejected.
    {
        auto writer = std::make_shared<BufferWriter>();
        Serializer ser(writer);
        ser.writeDebuggingInfo("num_constraint_indexes");
        ser.write<uint64_t>(1);
        ser.write<oid_t>(10);
        IndexInfo badInfo{"c_bad", "ART", 1, {}, {}, false, true};
        badInfo.serialize(ser);
        auto infoBuf = ArtPrimaryKeyIndexStorageInfo{}.serialize();
        ser.write<uint64_t>(infoBuf->getSize());
        ser.write(infoBuf->getData().data.get(), infoBuf->getSize());
        EXPECT_THROW(runDeserialize(*writer), RuntimeException);
    }

    // 2. Oversized storageInfoSize rejected before allocation.
    {
        auto writer = std::make_shared<BufferWriter>();
        Serializer ser(writer);
        ser.writeDebuggingInfo("num_constraint_indexes");
        ser.write<uint64_t>(1);
        ser.write<oid_t>(10);
        IndexInfo okInfo{"c_big", ArtPrimaryKeyIndex::UNIQUE_INDEX_TYPE_NAME, 1, {}, {}, false,
            true};
        okInfo.serialize(ser);
        ser.write<uint64_t>(100ULL * 1024 * 1024);
        EXPECT_THROW(runDeserialize(*writer), RuntimeException);
    }

    // 3. Duplicate constraint OID rejected.
    {
        auto writer = std::make_shared<BufferWriter>();
        Serializer ser(writer);
        ser.writeDebuggingInfo("num_constraint_indexes");
        ser.write<uint64_t>(2);
        auto idx = ArtPrimaryKeyIndex::createUniqueConstraintIndex("c_dup", 1);
        ser.write<oid_t>(7);
        idx->serialize(ser);
        ser.write<oid_t>(7);
        idx->serialize(ser);
        EXPECT_THROW(runDeserialize(*writer), RuntimeException);
    }

    // 4. Truncated storageInfo payload rejected.
    {
        auto writer = std::make_shared<BufferWriter>();
        Serializer ser(writer);
        ser.writeDebuggingInfo("num_constraint_indexes");
        ser.write<uint64_t>(1);
        ser.write<oid_t>(11);
        IndexInfo okInfo{"c_trunc", ArtPrimaryKeyIndex::UNIQUE_INDEX_TYPE_NAME, 1, {}, {}, false,
            true};
        okInfo.serialize(ser);
        ser.write<uint64_t>(24);
        uint64_t partial = 0;
        ser.write<uint64_t>(partial);
        EXPECT_THROW(runDeserialize(*writer), std::exception);
    }
}

class UniqueConstraintArtDBTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }
};

TEST_F(UniqueConstraintArtDBTest, CopyFromNodeAndMultiPairRelConstraints) {
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE A(id INT64 PRIMARY KEY, email STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE B(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE C(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE REL TABLE R(FROM A TO B, FROM A TO C, tag STRING);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT a_email FOR (a:A) REQUIRE a.email IS UNIQUE;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE CONSTRAINT r_tag FOR ()-[r:R]-() REQUIRE r.tag IS UNIQUE;")
                    ->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE CONSTRAINT r_ep FOR ()-[r:R]-() REQUIRE (r.src, r.dst) IS UNIQUE;")
            ->isSuccess());

    const auto tmpDir = std::filesystem::path(databasePath).parent_path();
    const auto aGood = tmpDir / "a_good.csv";
    const auto aDup = tmpDir / "a_dup.csv";
    const auto bCsv = tmpDir / "b.csv";
    const auto cCsv = tmpDir / "c.csv";
    const auto rabGood = tmpDir / "rab_good.csv";
    const auto racDupTag = tmpDir / "rac_dup_tag.csv";
    const auto racGood = tmpDir / "rac_good.csv";
    {
        std::ofstream f(aGood);
        f << "id,email\n1,u1@x\n2,u2@x\n3,\n4,\n";
    }
    {
        std::ofstream f(aDup);
        f << "id,email\n5,u5@x\n6,u1@x\n";
    }
    {
        std::ofstream f(bCsv);
        f << "id\n10\n20\n";
    }
    {
        std::ofstream f(cCsv);
        f << "id\n100\n200\n";
    }
    {
        std::ofstream f(rabGood);
        f << "from,to,tag\n1,10,t1\n2,20,t2\n";
    }
    {
        std::ofstream f(racDupTag);
        f << "from,to,tag\n1,100,t1\n";
    }
    {
        std::ofstream f(racGood);
        f << "from,to,tag\n1,100,t3\n2,200,t4\n";
    }

    auto res = conn->query(std::format("COPY A FROM '{}';", toCypherPath(aGood)));
    ASSERT_TRUE(res->isSuccess()) << res->toString();
    ASSERT_TRUE(conn->query(std::format("COPY B FROM '{}';", toCypherPath(bCsv)))->isSuccess());
    ASSERT_TRUE(conn->query(std::format("COPY C FROM '{}';", toCypherPath(cCsv)))->isSuccess());

    // Duplicate against pre-existing node row aborts entire COPY cleanly.
    res = conn->query(std::format("COPY A FROM '{}';", toCypherPath(aDup)));
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("Unique constraint a_email violated: duplicate key."),
        std::string::npos);
    // Row 5 was rolled back, so inserting email 'u5@x' now succeeds.
    res = conn->query("CREATE (:A {id: 5, email: 'u5@x'});");
    ASSERT_TRUE(res->isSuccess()) << res->toString();

    // Rel COPY into (A->B) succeeds.
    res = conn->query(std::format("COPY R FROM '{}' (from='A', to='B');", toCypherPath(rabGood)));
    ASSERT_TRUE(res->isSuccess()) << res->toString();

    // Cross-pair duplicate COPY into (A->C) fails and rolls back cleanly.
    res = conn->query(std::format("COPY R FROM '{}' (from='A', to='C');", toCypherPath(racDupTag)));
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("Unique constraint r_tag violated: duplicate key."),
        std::string::npos);

    // Distinct COPY into (A->C) succeeds.
    res = conn->query(std::format("COPY R FROM '{}' (from='A', to='C');", toCypherPath(racGood)));
    ASSERT_TRUE(res->isSuccess()) << res->toString();

    // Single-row duplicate endpoint insert fails immediately via ART.
    res = conn->query("MATCH (a:A {id: 1}), (c:C {id: 100}) CREATE (a)-[:R {tag: 't99'}]->(c);");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("Unique constraint r_ep violated: duplicate key."),
        std::string::npos);
}

TEST(UniqueConstraintConcurrencyTest, ConcurrentWritersCommitTimeRecheck) {
    SystemConfig cfg;
    cfg.enableMultiWrites = true;
    auto db = std::make_unique<Database>("", cfg);
    Connection c1(db.get());
    Connection c2(db.get());

    ASSERT_TRUE(c1.query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, k INT64);")->isSuccess());
    ASSERT_TRUE(c1.query("CREATE REL TABLE E(FROM N TO N, tag STRING);")->isSuccess());
    ASSERT_TRUE(c1.query("CREATE CONSTRAINT nk FOR (n:N) REQUIRE n.k IS UNIQUE;")->isSuccess());
    ASSERT_TRUE(
        c1.query("CREATE CONSTRAINT etag FOR ()-[r:E]-() REQUIRE r.tag IS UNIQUE;")->isSuccess());
    ASSERT_TRUE(c1.query("CREATE (:N {id: 1, k: 1}), (:N {id: 2, k: 2});")->isSuccess());

    // Node table race: both transactions insert k=99 before either commits.
    ASSERT_TRUE(c1.query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(c2.query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(c1.query("CREATE (:N {id: 10, k: 99});")->isSuccess());
    ASSERT_TRUE(c2.query("CREATE (:N {id: 11, k: 99});")->isSuccess());
    auto commit1 = c1.query("COMMIT;");
    ASSERT_TRUE(commit1->isSuccess()) << commit1->toString();
    auto commit2 = c2.query("COMMIT;");
    ASSERT_FALSE(commit2->isSuccess());
    EXPECT_NE(commit2->getErrorMessage().find("Unique constraint nk violated: duplicate key."),
        std::string::npos);

    // Rel table race: both transactions insert tag='dup' before either commits.
    ASSERT_TRUE(c1.query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(c2.query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(c1.query("MATCH (a:N {id: 1}), (b:N {id: 2}) CREATE (a)-[:E {tag: 'dup'}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(c2.query("MATCH (a:N {id: 2}), (b:N {id: 1}) CREATE (a)-[:E {tag: 'dup'}]->(b);")
                    ->isSuccess());
    auto rCommit1 = c1.query("COMMIT;");
    ASSERT_TRUE(rCommit1->isSuccess()) << rCommit1->toString();
    auto rCommit2 = c2.query("COMMIT;");
    ASSERT_FALSE(rCommit2->isSuccess());
    EXPECT_NE(rCommit2->getErrorMessage().find("Unique constraint etag violated: duplicate key."),
        std::string::npos);
}

TEST(UniqueConstraintPerfTest, LargeScaleSingleCreateAndCreateConstraint) {
    if (std::getenv("LBUG_RUN_CONSTRAINT_PERF") == nullptr) {
        GTEST_SKIP() << "Set LBUG_RUN_CONSTRAINT_PERF=1 to run 1M-node/1K-rel performance test.";
    }
    const auto measure = [](bool withConstraint, double& createConstraintMs, double& relCreateMs) {
        SystemConfig cfg;
        auto db = std::make_unique<Database>("", cfg);
        Connection conn(db.get());
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE N(id INT64 PRIMARY KEY, val INT64);")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE REL TABLE R(FROM N TO N, k INT64);")->isSuccess());

        const auto tmpCsv = std::filesystem::temp_directory_path() /
                            std::format("lbug_perf_nodes_{}.csv", withConstraint ? 1 : 0);
        {
            std::ofstream f(tmpCsv);
            f << "id,val\n";
            for (int64_t i = 0; i < 1000000; ++i) {
                f << i << "," << i << "\n";
            }
        }
        ASSERT_TRUE(
            conn.query(std::format("COPY N FROM '{}';", toCypherPath(tmpCsv)))->isSuccess());
        std::filesystem::remove(tmpCsv);

        createConstraintMs = 0.0;
        if (withConstraint) {
            auto t0 = std::chrono::steady_clock::now();
            auto r1 = conn.query("CREATE CONSTRAINT n_val FOR (n:N) REQUIRE n.val IS UNIQUE;");
            ASSERT_TRUE(r1->isSuccess()) << r1->toString();
            auto r2 = conn.query(
                "CREATE CONSTRAINT r_ep FOR ()-[r:R]-() REQUIRE (r.src, r.k, r.dst) IS UNIQUE;");
            ASSERT_TRUE(r2->isSuccess()) << r2->toString();
            auto t1 = std::chrono::steady_clock::now();
            createConstraintMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        }

        auto tStart = std::chrono::steady_clock::now();
        for (int64_t i = 0; i < 1000; ++i) {
            auto r = conn.query(std::format(
                "MATCH (a:N {{id: {}}}), (b:N {{id: {}}}) CREATE (a)-[:R {{k: {}}}]->(b);", i,
                i + 1, i));
            ASSERT_TRUE(r->isSuccess()) << r->toString();
        }
        auto tEnd = std::chrono::steady_clock::now();
        relCreateMs = std::chrono::duration<double, std::milli>(tEnd - tStart).count();
        std::fprintf(stderr,
            "[PERF] withConstraint=%d: createConstraint(1M nodes)=%.1f ms, 1K rel CREATEs=%.1f "
            "ms\n",
            withConstraint ? 1 : 0, createConstraintMs, relCreateMs);
    };

    double unusedCreateMs = 0.0;
    double unconstrainedRelMs = 0.0;
    measure(false, unusedCreateMs, unconstrainedRelMs);
    double createConstraintMs = 0.0;
    double constrainedRelMs = 0.0;
    measure(true, createConstraintMs, constrainedRelMs);
    EXPECT_LT(constrainedRelMs, unconstrainedRelMs * 2.5);
    EXPECT_GT(createConstraintMs, 0.0);
}

TEST(UniqueConstraintArtRegressionTest, FailedCheckpointWithCleanConstraintIndexPreservesPages) {
    // Regression test for PR #1722 blocker: failing a checkpoint while a constraint index is
    // clean must not roll it back to an already-freed page range from an earlier checkpoint.
    const auto tmpDir = std::filesystem::temp_directory_path() / "lbug_constraint_failed_ckpt_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const auto dbPath = (tmpDir / "test.db").string();
    const auto shadowPath = dbPath + ".shadow";

    {
        SystemConfig cfg;
        cfg.autoCheckpoint = false;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE U(id INT64, k INT64, PRIMARY KEY(id));")->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE V(id INT64, s STRING, PRIMARY KEY(id));")->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE W(id INT64, s STRING, PRIMARY KEY(id));")->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE CONSTRAINT uk FOR (u:U) REQUIRE u.k IS UNIQUE;")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:U {id: 1, k: 10});")->isSuccess());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:U {id: 2, k: 20});")->isSuccess());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:V {id: 1, s: 'v-one'});")->isSuccess());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());

        // Force a checkpoint failure while uk is clean by blocking the shadow file with a dir.
        std::filesystem::create_directory(shadowPath);
        ASSERT_TRUE(conn.query("CREATE (:W {id: 1, s: 'w-one'});")->isSuccess());
        auto failedCkpt = conn.query("CHECKPOINT;");
        EXPECT_FALSE(failedCkpt->isSuccess());
        std::filesystem::remove_all(shadowPath);

        // Retry checkpoint, write another row to W, and verify V.s was never overwritten.
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:W {id: 2, s: 'w-two-overwrites'});")->isSuccess());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());

        auto res = conn.query("MATCH (v:V) RETURN v.s;");
        ASSERT_TRUE(res->isSuccess()) << res->toString();
        ASSERT_EQ(res->getNumTuples(), 1u);
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), "v-one");
    }

    // Reopen and verify V.s and uk still intact.
    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        auto res = conn.query("MATCH (v:V) RETURN v.s;");
        ASSERT_TRUE(res->isSuccess()) << res->toString();
        ASSERT_EQ(res->getNumTuples(), 1u);
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), "v-one");
        EXPECT_FALSE(conn.query("CREATE (:U {id: 3, k: 10});")->isSuccess());
        EXPECT_FALSE(conn.query("CREATE (:U {id: 3, k: 20});")->isSuccess());
        EXPECT_TRUE(conn.query("CREATE (:U {id: 3, k: 30});")->isSuccess());
    }
    std::filesystem::remove_all(tmpDir);
}

TEST(UniqueConstraintArtRegressionTest, CopyIgnoreErrorsDuplicatePKAndGeneral) {
    // Regression tests for PR #1723 IGNORE_ERRORS=true (DUPLICATE_PK_ONLY) and IGNORE_ERRORS=true.
    const auto tmpDir =
        std::filesystem::temp_directory_path() / "lbug_constraint_copy_ignore_errors_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);

    // Case 1: DUPLICATE_PK_ONLY with duplicate PK + duplicate constrained value must reject the
    // new row (10,'b') and NOT erase the live key 'b'.
    {
        const auto csvDupAndConflict = tmpDir / "u_dup_conflict.csv";
        {
            std::ofstream f(csvDupAndConflict);
            f << "id,email\n2,b\n10,b\n";
        }
        const auto csvDupOnly = tmpDir / "u_dup_only.csv";
        {
            std::ofstream f(csvDupOnly);
            f << "id,email\n2,b\n";
        }

        Database db("", SystemConfig{});
        Connection conn(&db);
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE U(id INT64 PRIMARY KEY, email STRING);")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE CONSTRAINT u_email FOR (u:U) REQUIRE u.email IS UNIQUE;")
                        ->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE (:U {id: 1, email: 'a'}), (:U {id: 2, email: 'b'});")->isSuccess());

        auto badCopy =
            conn.query(std::format("COPY U FROM '{}' (IGNORE_ERRORS=true (DUPLICATE_PK_ONLY));",
                toCypherPath(csvDupAndConflict)));
        ASSERT_FALSE(badCopy->isSuccess());
        EXPECT_NE(
            badCopy->getErrorMessage().find("Unique constraint u_email violated: duplicate key."),
            std::string::npos);

        // Reloading only the already-present row (2,'b') must skip it and keep 'b' enforced.
        auto okDupOnly =
            conn.query(std::format("COPY U FROM '{}' (IGNORE_ERRORS=true (DUPLICATE_PK_ONLY));",
                toCypherPath(csvDupOnly)));
        ASSERT_TRUE(okDupOnly->isSuccess()) << okDupOnly->toString();
        auto dupAfter = conn.query("CREATE (:U {id: 11, email: 'b'});");
        ASSERT_FALSE(dupAfter->isSuccess());
        EXPECT_NE(
            dupAfter->getErrorMessage().find("Unique constraint u_email violated: duplicate key."),
            std::string::npos);

        // General IGNORE_ERRORS=true reloading (2,'b') must also skip the duplicate-PK row
        // without failing on its own constrained value, and keep 'b' enforced.
        auto okGeneral = conn.query(
            std::format("COPY U FROM '{}' (IGNORE_ERRORS=true);", toCypherPath(csvDupOnly)));
        ASSERT_TRUE(okGeneral->isSuccess()) << okGeneral->toString();
        auto dupAfterGeneral = conn.query("CREATE (:U {id: 12, email: 'b'});");
        ASSERT_FALSE(dupAfterGeneral->isSuccess());
        EXPECT_NE(dupAfterGeneral->getErrorMessage().find(
                      "Unique constraint u_email violated: duplicate key."),
            std::string::npos);
    }
    std::filesystem::remove_all(tmpDir);
}

TEST(UniqueConstraintArtRegressionTest, OpenWithoutPersistedConstraintIndexesSupportsCopyFirst) {
    // Regression test for PR #1723 blocker: when opening a database whose constraints had no
    // persisted ART indexes (v52/v53 upgrade path), building missing indexes at open lets
    // COPY, CREATE, and DELETE work cleanly as the very first write.
    const auto tmpDir = std::filesystem::temp_directory_path() / "lbug_constraint_v53_upgrade_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const auto dbPath = (tmpDir / "test.db").string();
    const auto csvPath = tmpDir / "rows.csv";
    {
        std::ofstream f(csvPath);
        f << "id,k\n2,20\n3,30\n";
    }

    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        ASSERT_TRUE(
            conn.query("CREATE NODE TABLE T(id INT64, k INT64, PRIMARY KEY(id));")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:T {id: 1, k: 10});")->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE CONSTRAINT ck FOR (t:T) REQUIRE t.k IS UNIQUE;")->isSuccess());
        // Simulate a v53 checkpoint where the constraint catalog entry exists without a persisted
        // ART index by removing the constraint index from StorageManager before checkpointing.
        auto* catalog = db->getCatalog();
        auto constraints =
            catalog->getConstraintEntries(&transaction::DUMMY_CHECKPOINT_TRANSACTION);
        ASSERT_EQ(constraints.size(), 1u);
        db->getStorageManager()->removeConstraintIndex(constraints[0]->getOID());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
    }

    // Reopen: StorageManager::recover rebuilds missing constraint indexes once at open, so
    // COPY as the very first write succeeds and enforces uniqueness on both old and copied keys.
    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        auto copyRes = conn.query(std::format("COPY T FROM '{}';", toCypherPath(csvPath)));
        ASSERT_TRUE(copyRes->isSuccess()) << copyRes->toString();
        EXPECT_FALSE(conn.query("CREATE (:T {id: 4, k: 10});")->isSuccess());
        EXPECT_FALSE(conn.query("CREATE (:T {id: 4, k: 20});")->isSuccess());
        EXPECT_FALSE(conn.query("CREATE (:T {id: 4, k: 30});")->isSuccess());
        ASSERT_TRUE(conn.query("MATCH (t:T {id: 2}) DELETE t;")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:T {id: 5, k: 20});")->isSuccess());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
    }

    // Reopen again to verify persisted v54 constraint ART after upgrade.
    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        EXPECT_FALSE(conn.query("CREATE (:T {id: 6, k: 20});")->isSuccess());
        EXPECT_FALSE(conn.query("CREATE (:T {id: 6, k: 30});")->isSuccess());
        EXPECT_TRUE(conn.query("CREATE (:T {id: 6, k: 40});")->isSuccess());
    }
    std::filesystem::remove_all(tmpDir);
}

TEST(UniqueConstraintArtRegressionTest, OpenWithoutPersistedRelConstraintIndexRebuildsIndex) {
    // Issue #1994: opening a pre-v54 database with a UNIQUE constraint on a rel table rebuilds
    // the missing constraint ART index at open. The rebuild scans the rel table with the
    // checkpoint transaction, which has no local storage, and must not dereference a null
    // LocalStorage.
    const auto tmpDir = std::filesystem::temp_directory_path() / "lbug_issue1994_rel_constraint_test";
    std::filesystem::remove_all(tmpDir);
    std::filesystem::create_directories(tmpDir);
    const auto dbPath = (tmpDir / "test.db").string();
    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        ASSERT_TRUE(conn.query("CREATE NODE TABLE A(id STRING PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(
            conn.query("CREATE REL TABLE R(FROM A TO A, n STRING);")->isSuccess());
        ASSERT_TRUE(conn.query("CREATE (:A {id: 'a'}), (:A {id: 'b'});")->isSuccess());
        ASSERT_TRUE(
            conn.query("MATCH (a:A {id: 'a'}), (b:A {id: 'b'}) CREATE (a)-[:R {n: 'x'}]->(b);")
                ->isSuccess());
        ASSERT_TRUE(conn.query("CREATE CONSTRAINT r_n FOR ()-[r:R]-() REQUIRE r.n IS UNIQUE;")
                        ->isSuccess());
        // Simulate a v52/v53 checkpoint whose constraint catalog entry has no persisted ART index.
        auto* catalog = db->getCatalog();
        auto constraints =
            catalog->getConstraintEntries(&transaction::DUMMY_CHECKPOINT_TRANSACTION);
        ASSERT_EQ(constraints.size(), 1u);
        db->getStorageManager()->removeConstraintIndex(constraints[0]->getOID());
        ASSERT_TRUE(conn.query("CHECKPOINT;")->isSuccess());
    }
    {
        SystemConfig cfg;
        auto db = std::make_unique<Database>(dbPath, cfg);
        Connection conn(db.get());
        auto res = conn.query("MATCH ()-[r:R]->() RETURN r.n;");
        ASSERT_TRUE(res->isSuccess()) << res->toString();
        ASSERT_TRUE(res->hasNext());
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), "x");
        res = conn.query("MATCH (a:A {id: 'a'}), (b:A {id: 'b'}) CREATE (a)-[:R {n: 'x'}]->(b);");
        ASSERT_FALSE(res->isSuccess());
        EXPECT_NE(
            res->getErrorMessage().find("Unique constraint r_n violated: duplicate key."),
            std::string::npos);
        ASSERT_TRUE(
            conn.query("MATCH (a:A {id: 'a'}), (b:A {id: 'b'}) CREATE (a)-[:R {n: 'y'}]->(b);")
                ->isSuccess());
    }
    std::filesystem::remove_all(tmpDir);
}

} // namespace testing
} // namespace lbug
