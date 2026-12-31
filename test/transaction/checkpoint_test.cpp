#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "api_test/private_api_test.h"
#include "binder/ddl/bound_alter_info.h"
#include "binder/ddl/bound_create_sequence_info.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/sequence_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/checksum.h"
#include "common/exception/internal.h"
#include "common/exception/io.h"
#include "common/exception/runtime.h"
#include "common/file_system/virtual_file_system.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/in_mem_file_writer.h"
#include "common/serializer/serializer.h"
#include "common/vector/value_vector.h"
#include "main/database_manager.h"
#include "main/db_config.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/checkpointer.h"
#include "storage/database_header.h"
#include "storage/index/index.h"
#include "storage/optimistic_allocator.h"
#include "storage/page_allocator.h"
#include "storage/page_manager.h"
#include "storage/shadow_file.h"
#include "storage/storage_manager.h"
#include "storage/table/csr_chunked_node_group.h"
#include "storage/table/csr_node_group.h"
#include "storage/table/node_table.h"
#include "storage/table/rel_table.h"
#include "storage/table/rel_table_data.h"
#include "storage/table/string_chunk_data.h"
#include "storage/wal/checksum_writer.h"
#include "storage/wal/wal.h"
#include "test_env.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace lbug::common;
using namespace lbug::testing;
using namespace lbug::transaction;
using namespace lbug::storage;

namespace lbug {
namespace testing {

class FlakyCheckpointer {
public:
    explicit FlakyCheckpointer(TransactionManager::init_checkpointer_func_t initFunc)
        : initFunc(std::move(initFunc)) {}

    void setCheckpointer(main::ClientContext& context) const {
        TransactionManager::Get(context)->initCheckpointerFunc = initFunc;
    }

    static void resetCheckpointer(main::ClientContext& context) {
        TransactionManager::Get(context)->initCheckpointerFunc =
            TransactionManager::initCheckpointer;
    }

    // Returns whether a COPY or CREATE INDEX commit started waiting for other writers to leave
    // within 10 s.
    static bool waitForForcedCheckpointPending(main::ClientContext& context) {
        auto* transactionManager = TransactionManager::Get(context);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::unique_lock lck{transactionManager->mtxForSerializingPublicFunctionCalls};
                if (transactionManager->forcedCheckpointPending) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // Returns whether a checkpoint closed the write gate within 10 s. A BEGIN holds the gate's
    // mutex only briefly, so it counts as closed once it stays held across a 20 ms gap.
    static bool waitForWriteGateClosed(main::ClientContext& context) {
        auto* transactionManager = TransactionManager::Get(context);
        const auto isHeld = [transactionManager]() {
            std::unique_lock lck{transactionManager->mtxForStartingNewTransactions,
                std::try_to_lock};
            return !lck.owns_lock();
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            const bool held = isHeld();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (held && isHeld()) {
                return true;
            }
        }
        return false;
    }

    static std::unique_lock<std::mutex> lockWriteGate(main::ClientContext& context) {
        return std::unique_lock{TransactionManager::Get(context)->mtxForStartingNewTransactions};
    }

    static void ageAutoCheckpointDeferral(main::ClientContext& context) {
        auto* manager = TransactionManager::Get(context);
        std::lock_guard lock{manager->mtxForCheckpoint};
        manager->firstAutoCheckpointSkip -= std::chrono::minutes(1);
    }

    // Holds the mutex that every begin, commit and rollback takes for 100 ms on a new thread, and
    // returns once it is held.
    static std::thread holdPublicMutexBriefly(main::ClientContext& context) {
        auto* transactionManager = TransactionManager::Get(context);
        std::promise<void> held;
        auto heldFuture = held.get_future();
        std::thread holder([transactionManager, held = std::move(held)]() mutable {
            std::unique_lock lck{transactionManager->mtxForSerializingPublicFunctionCalls};
            held.set_value();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        });
        heldFuture.wait();
        return holder;
    }

private:
    TransactionManager::init_checkpointer_func_t initFunc;
};

class FlakyCheckpointerTest : public PrivateApiTest {
public:
    std::string getInputDir() override { return "empty"; }

    void runFlakyCheckpoint(const FlakyCheckpointer& flakyCheckpointer,
        std::string* errorMessage = nullptr, bool resetWALBeforeCheckpoint = false) {
        conn->query("CALL force_checkpoint_on_close=false;");
        conn->query("CALL auto_checkpoint=false");
        conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");
        for (auto i = 0; i < 5000; i++) {
            conn->query(std::format("CREATE (a:test {{id: {}, name: 'name_{}'}});", i, i));
        }
        auto context = getClientContext(*conn);
        if (resetWALBeforeCheckpoint) {
            WAL::Get(*context)->reset();
        }
        flakyCheckpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        ASSERT_FALSE(res->isSuccess());
        if (errorMessage != nullptr) {
            *errorMessage = res->getErrorMessage();
        }
    }

    void runTest(const FlakyCheckpointer& flakyCheckpointer) {
        runFlakyCheckpoint(flakyCheckpointer);
        createDBAndConn();
        auto res = conn->query("MATCH (a:test) RETURN COUNT(a);");
        ASSERT_TRUE(res->isSuccess());
        ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 5000);
    }
};

class FlakyCheckpointerFailsOnCheckpointStorage final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnCheckpointStorage(main::ClientContext& clientContext)
        : Checkpointer(clientContext) {}

    bool checkpointStorage() override { throw RuntimeException("checkpoint failed."); }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointStorageFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnCheckpointStorage>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

// Simulates SIGKILL after the checkpoint storage phase but before the commit point (the WAL
// checkpoint record): the storage phase runs to completion, so any pages it wrote to the
// database file stay there, while recovery finds no commit record and must come back to the
// pre-checkpoint state.
class FlakyCheckpointerKilledAfterCheckpointStorage final : public Checkpointer {
public:
    explicit FlakyCheckpointerKilledAfterCheckpointStorage(main::ClientContext& clientContext)
        : Checkpointer(clientContext) {}

protected:
    bool checkpointStorage() override {
        Checkpointer::checkpointStorage();
        throw RuntimeException("simulated crash after checkpoint storage phase.");
    }
};

static std::map<page_idx_t, std::vector<uint8_t>> readPKIndexPages(main::Database* database,
    const std::string& tableName) {
    auto* entry = database->getCatalog()
                      ->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, tableName)
                      ->ptrCast<catalog::NodeTableCatalogEntry>();
    auto& nodeTable =
        database->getStorageManager()->getTable(entry->getTableID())->cast<NodeTable>();
    auto* dataFH = database->getStorageManager()->getDataFH();
    std::map<page_idx_t, std::vector<uint8_t>> pages;
    for (const auto& storageEntry : nodeTable.getPKIndex()->getStorageEntries()) {
        for (auto i = 0u; i < storageEntry.pageRange.numPages; i++) {
            const auto pageIdx = storageEntry.pageRange.startPageIdx + i;
            std::vector<uint8_t> bytes(common::LBUG_PAGE_SIZE);
            dataFH->getFileInfo()->readFromFile(bytes.data(), common::LBUG_PAGE_SIZE,
                static_cast<uint64_t>(pageIdx) * common::LBUG_PAGE_SIZE);
            pages.emplace(pageIdx, std::move(bytes));
        }
    }
    return pages;
}

TEST_F(FlakyCheckpointerTest, InterruptedCopyCheckpointKeepsPKIndexUsable) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    // Process death is modeled by tearing down without checkpointing: disable every
    // automatic persistence path so only explicit CHECKPOINT statements persist.
    auto disableAutoPersistence = [&]() {
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    };
    createDBAndConn();
    disableAutoPersistence();
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY, name STRING, age INT64);")
            ->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 40) AS i CREATE (:Person {id: i, name: 'n', age: i});")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    const auto baselineIndexPages = readPKIndexPages(database.get(), "Person");
    ASSERT_FALSE(baselineIndexPages.empty());
    // A bulk COPY logs no row data to the WAL; its durability rides entirely on the next
    // checkpoint, so an interruption before the commit point must lose the COPY without
    // modifying the committed index pages.
    auto res = conn->query(
        "COPY Person FROM (UNWIND RANGE(1000000, 1019999) AS i RETURN i, 'n', i % 1000);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    FlakyCheckpointer killer([](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerKilledAfterCheckpointStorage>(context);
    });
    auto context = getClientContext(*conn);
    killer.setCheckpointer(*context);
    res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    ASSERT_NE(res->getErrorMessage().find("simulated crash"), std::string::npos)
        << res->getErrorMessage();
    FlakyCheckpointer::resetCheckpointer(*context);
    // The interrupted checkpoint wrote no commit record, so every committed index page must be
    // byte-identical: any difference is payload that outlived its headers and corrupts probes.
    const auto interruptedIndexPages = readPKIndexPages(database.get(), "Person");
    for (const auto& [pageIdx, baselineBytes] : baselineIndexPages) {
        ASSERT_TRUE(interruptedIndexPages.contains(pageIdx))
            << "committed index page " << pageIdx << " went missing";
        EXPECT_EQ(interruptedIndexPages.at(pageIdx), baselineBytes)
            << "committed index page " << pageIdx << " changed without a commit record";
    }
    // Tear down without checkpointing: the in-memory post-storage state dies with the process,
    // exactly as with SIGKILL. The interrupted COPY must be entirely absent afterwards.
    res.reset();
    createDBAndConn();
    disableAutoPersistence();
    res = conn->query("MATCH (p:Person) WHERE p.id >= 1000000 RETURN COUNT(p);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
    // Mirror the crash loop: several rounds of COPY + interruption + reopen + small write.
    // Every round must come back to the rows committed so far.
    auto countRows = [&](int64_t round) -> int64_t {
        auto countRes = conn->query("MATCH (p:Person) RETURN COUNT(p);");
        if (!countRes->isSuccess()) {
            ADD_FAILURE() << "round " << round << ": " << countRes->getErrorMessage();
            return -1;
        }
        return countRes->getNext()->getValue(0)->getValue<int64_t>();
    };
    // Every round reuses the same key range: with the rows always lost (never checkpointed),
    // any probe that still finds one of these keys - or walks a chain they left behind - is
    // reading payload from an interrupted checkpoint.
    for (auto round = 0; round < 6; round++) {
        res = conn->query(
            "COPY Person FROM (UNWIND RANGE(2000000, 2019999) AS i RETURN i, 'n', i % 1000);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        FlakyCheckpointer roundKiller([](main::ClientContext& context) {
            return std::make_unique<FlakyCheckpointerKilledAfterCheckpointStorage>(context);
        });
        auto roundContext = getClientContext(*conn);
        roundKiller.setCheckpointer(*roundContext);
        res = conn->query("CHECKPOINT;");
        ASSERT_FALSE(res->isSuccess());
        ASSERT_NE(res->getErrorMessage().find("simulated crash"), std::string::npos)
            << res->getErrorMessage();
        FlakyCheckpointer::resetCheckpointer(*roundContext);
        // Process death: drop everything without checkpointing. Live results must die
        // with their connection, otherwise their later destruction corrupts the heap.
        res.reset();
        createDBAndConn();
        disableAutoPersistence();
        // Round 0 still has all 41 baseline rows; each round deletes id 5 once, so later
        // rounds expect 40.
        EXPECT_EQ(countRows(round), round == 0 ? 41 : 40)
            << "round " << round << " adopted uncommitted rows";
        // Small write + explicit checkpoint, like the reopen/delete/close between kills.
        // Teardowns never checkpoint (process death); only this statement persists.
        res = conn->query("MATCH (p:Person {id: 5}) DETACH DELETE p;");
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        res = conn->query("CHECKPOINT;");
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        res.reset();
        createDBAndConn();
        disableAutoPersistence();
    }
    res = conn->query("MATCH (p:Person) WHERE p.id >= 1000000 RETURN COUNT(p);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
    res = conn->query(
        "COPY Person FROM (UNWIND RANGE(9000000, 9000999) AS i RETURN i, 'n', i % 1000);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    res = conn->query("MATCH (p:Person) RETURN COUNT(p);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 1040);
}

class CheckpointRetryAfterFailureTest : public FlakyCheckpointerTest {
public:
    void SetUp() override {
        FlakyCheckpointerTest::SetUp();
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
        ASSERT_TRUE(
            conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    }

    void insertNodes(int64_t begin, int64_t end) const {
        for (auto i = begin; i < end; i++) {
            auto res =
                conn->query(std::format("CREATE (a:test {{id: {}, name: 'name_{}'}});", i, i));
            ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        }
    }

    // Runs one CHECKPOINT with the given failing checkpointer, then restores the default one.
    template<typename FAILING_CHECKPOINTER>
    void failCheckpointWith() const {
        FlakyCheckpointer flakyCheckpointer([](main::ClientContext& context) {
            return std::make_unique<FAILING_CHECKPOINTER>(context);
        });
        auto context = getClientContext(*conn);
        flakyCheckpointer.setCheckpointer(*context);
        ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
        FlakyCheckpointer::resetCheckpointer(*context);
    }

    void failCheckpoint() const { failCheckpointWith<FlakyCheckpointerFailsOnCheckpointStorage>(); }

    void checkpoint() const {
        auto res = conn->query("CHECKPOINT;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }

    void checkNodes(int64_t expectedCount) const {
        auto res = conn->query("MATCH (a:test) RETURN COUNT(a), MIN(a.id), MAX(a.id);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        auto tuple = res->getNext();
        ASSERT_EQ(tuple->getValue(0)->getValue<int64_t>(), expectedCount);
        ASSERT_EQ(tuple->getValue(1)->getValue<int64_t>(), 0);
        ASSERT_EQ(tuple->getValue(2)->getValue<int64_t>(), expectedCount - 1);
    }
};

TEST_F(CheckpointRetryAfterFailureTest, RetrySucceedsWithoutNewWrites) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpoint();
    checkpoint();
    EXPECT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));
    createDBAndConn();
    checkNodes(100);
}

TEST_F(CheckpointRetryAfterFailureTest, RetrySucceedsWithNewWrites) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpoint();
    insertNodes(100, 200);
    checkpoint();
    EXPECT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));
    createDBAndConn();
    checkNodes(200);
}

TEST_F(CheckpointRetryAfterFailureTest, RetryFailsWithNewWritesThenReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpoint();
    insertNodes(100, 200);
    failCheckpoint();
    // Close without checkpointing, as a crash would.
    createDBAndConn();
    checkNodes(200);
}

class FlakyCheckpointerFailsOnRollback final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnRollback(main::ClientContext& context)
        : Checkpointer(context) {}

protected:
    bool checkpointStorage() override { throw RuntimeException("checkpoint failed."); }
    void beforeRollback() override { throw RuntimeException("rollback failed."); }
};

TEST_F(CheckpointRetryAfterFailureTest, FailedRollbackPoisonsWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    FlakyCheckpointer flakyCheckpointer([](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnRollback>(context);
    });
    flakyCheckpointer.setCheckpointer(*getClientContext(*conn));
    auto res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("refuses further writes until restart"),
        std::string::npos)
        << res->getErrorMessage();
    checkNodes(100);
    res = conn->query("CREATE (a:test {id: 100, name: 'name_100'});");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("panic state"), std::string::npos)
        << res->getErrorMessage();
    EXPECT_NE(res->getErrorMessage().find("Checkpoint rollback failed"), std::string::npos)
        << res->getErrorMessage();
    res.reset();
    createDBAndConn();
    checkNodes(100);
}

// A node group whose shadow savepoint restore failed records that on the shadow file (see
// CSRNodeGroup::checkpoint). The failed checkpoint's rollback must then poison the WAL with the
// recorded errors, so no later checkpoint or write builds on the affected shadow pages.
class FlakyCheckpointerWithFailedSavepointRestore final : public Checkpointer {
public:
    explicit FlakyCheckpointerWithFailedSavepointRestore(main::ClientContext& context)
        : Checkpointer(context) {}

protected:
    bool checkpointStorage() override {
        mainStorageManager->getShadowFile().recordSavepointRollbackFailure(
            "injected page restore failure");
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(CheckpointRetryAfterFailureTest, FailedSavepointRestorePoisonsWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    FlakyCheckpointer flakyCheckpointer([](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerWithFailedSavepointRestore>(context);
    });
    flakyCheckpointer.setCheckpointer(*getClientContext(*conn));
    auto res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("refuses further writes until restart"),
        std::string::npos)
        << res->getErrorMessage();
    EXPECT_NE(res->getErrorMessage().find("injected page restore failure"), std::string::npos)
        << res->getErrorMessage();
    FlakyCheckpointer::resetCheckpointer(*getClientContext(*conn));
    // Neither a retried checkpoint nor a write may build on the shadow pages.
    res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("panic state"), std::string::npos)
        << res->getErrorMessage();
    res = conn->query("CREATE (a:test {id: 100, name: 'name_100'});");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("injected page restore failure"), std::string::npos)
        << res->getErrorMessage();
    res.reset();
    // Reopening discards the uncommitted shadow file and replays the WAL.
    createDBAndConn();
    checkNodes(100);
}

class FlakyCheckpointerFailsOnSerialization final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnSerialization(main::ClientContext& context)
        : Checkpointer(context) {}

    void serializeCatalogAndMetadata(DatabaseHeader&, bool) override {
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointSerializeFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnSerialization>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

class FlakyCheckpointerFailsOnWritingHeader final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnWritingHeader(main::ClientContext& context)
        : Checkpointer(context) {}

    void writeDatabaseHeader(const DatabaseHeader&) override {
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointWriteHeaderFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnWritingHeader>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

class FlakyCheckpointerFailsOnFlushingShadow final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnFlushingShadow(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool /*walRotated*/) override {
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointFlushingShadowFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnFlushingShadow>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

class FlakyCheckpointerFailsOnLoggingCheckpoint final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnLoggingCheckpoint(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool /*walRotated*/) override {
        const auto storageManager = mainStorageManager;
        auto& shadowFile = storageManager->getShadowFile();
        shadowFile.flushAll(storageManager->getOrInitDatabaseID(clientContext));
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointLoggingCheckpointFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnLoggingCheckpoint>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

class FlakyCheckpointerFailsOnApplyingShadow final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnApplyingShadow(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        const auto storageManager = mainStorageManager;
        auto& shadowFile = storageManager->getShadowFile();
        shadowFile.flushAll(storageManager->getOrInitDatabaseID(clientContext));
        auto wal = WAL::Get(clientContext);
        if (walRotated) {
            wal->logAndFlushCheckpointToFrozen(&clientContext);
        } else {
            wal->logAndFlushCheckpoint(&clientContext);
        }
        throw RuntimeException("checkpoint failed.");
    }
};

class PartitionChildShadowApplier final : public Checkpointer {
public:
    explicit PartitionChildShadowApplier(main::ClientContext& context) : Checkpointer(context) {}

    void applyPartitionChildShadowPages() { applyShadowPagesForPartitionChildren(); }
};

static void rewriteCheckpointRecordAsLegacy(main::ClientContext& context,
    const std::string& walPath, std::optional<bool> enableChecksumsOverride = std::nullopt);
static void writeShadowDatabaseID(main::ClientContext& context, const std::string& shadowPath,
    uuid databaseID);

static std::vector<uint8_t> readFile(const std::string& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointApplyingShadowFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnApplyingShadow>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

TEST_F(CheckpointRetryAfterFailureTest, RetryAfterFailureWithDurableCheckpointRecord) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();
    auto rejectedWrite = conn->query("CREATE (:test {id: 100, name: 'rejected'});");
    ASSERT_FALSE(rejectedWrite->isSuccess());
    ASSERT_NE(rejectedWrite->getErrorMessage().find("panic state"), std::string::npos);
    EXPECT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
    createDBAndConn();
    checkNodes(100);
}

// Injects an I/O error during apply while leaving the durable shadow file intact for recovery.
class FailSecondShadowRead final : public FileSystem {
public:
    FailSecondShadowRead(FileInfo& shadow, std::unique_ptr<FileInfo> delegate)
        : shadow{shadow}, delegate{std::move(delegate)}, original{shadow.fileSystem} {
        shadow.fileSystem = this;
    }

    ~FailSecondShadowRead() override { shadow.fileSystem = original; }

    void syncFile(const FileInfo&) const override { delegate->syncFile(); }

protected:
    void readFromFile(FileInfo&, void* buffer, uint64_t numBytes,
        uint64_t position) const override {
        if (++numReads == 2) {
            throw IOException{"Injected failure reading the second checkpoint shadow page."};
        }
        delegate->readFromFile(buffer, numBytes, position);
    }

    int64_t readFile(FileInfo&, void* buffer, size_t numBytes) const override {
        return delegate->readFile(buffer, numBytes);
    }

    void writeFile(FileInfo&, const uint8_t* buffer, uint64_t numBytes,
        uint64_t offset) const override {
        delegate->writeFile(buffer, numBytes, offset);
    }

    int64_t seek(FileInfo&, uint64_t offset, int whence) const override {
        return delegate->seek(offset, whence);
    }

    uint64_t getFileSize(const FileInfo&) const override { return delegate->getFileSize(); }

private:
    FileInfo& shadow;
    std::unique_ptr<FileInfo> delegate;
    FileSystem* original;
    mutable size_t numReads = 0;
};

class CheckpointerFailsDuringShadowApply final : public Checkpointer {
public:
    explicit CheckpointerFailsDuringShadowApply(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        auto& shadow = *mainStorageManager->getShadowFile().getShadowingFH().getFileInfo();
        auto* vfs = VirtualFileSystem::GetUnsafe(clientContext);
        FailSecondShadowRead failure{shadow,
            vfs->openFile(shadow.path, FileOpenFlags{FileFlags::READ_ONLY | FileFlags::WRITE},
                &clientContext)};
        Checkpointer::logCheckpointAndApplyShadowPages(walRotated);
    }
};

// Keeps a copy of a data file as of its last sync, which is all that a power loss is sure to leave.
class SyncedCopyFileSystem final : public FileSystem {
public:
    SyncedCopyFileSystem(FileInfo& file, std::unique_ptr<FileInfo> delegate)
        : file{file}, delegate{std::move(delegate)}, original{file.fileSystem} {
        file.fileSystem = this;
        copySynced();
    }

    ~SyncedCopyFileSystem() override { file.fileSystem = original; }

    static std::string getSyncedPath(const std::string& path) { return path + ".synced"; }

    void syncFile(const FileInfo&) const override {
        delegate->syncFile();
        copySynced();
    }

    // Later syncs belong to a time after the simulated power loss.
    void stop() { stopped = true; }

protected:
    void readFromFile(FileInfo&, void* buffer, uint64_t numBytes,
        uint64_t position) const override {
        delegate->readFromFile(buffer, numBytes, position);
    }

    int64_t readFile(FileInfo&, void* buffer, size_t numBytes) const override {
        return delegate->readFile(buffer, numBytes);
    }

    void writeFile(FileInfo&, const uint8_t* buffer, uint64_t numBytes,
        uint64_t offset) const override {
        delegate->writeFile(buffer, numBytes, offset);
    }

    int64_t seek(FileInfo&, uint64_t offset, int whence) const override {
        return delegate->seek(offset, whence);
    }

    void truncate(FileInfo&, uint64_t size) const override { delegate->truncate(size); }

    uint64_t getFileSize(const FileInfo&) const override { return delegate->getFileSize(); }

private:
    void copySynced() const {
        if (!stopped) {
            std::filesystem::copy_file(file.path, getSyncedPath(file.path),
                std::filesystem::copy_options::overwrite_existing);
        }
    }

    FileInfo& file;
    std::unique_ptr<FileInfo> delegate;
    FileSystem* original;
    bool stopped = false;
};

// Fails after the CHECKPOINT record is durable, and tracks what was synced in every data file.
class CheckpointerLosesPowerAfterRecord final : public Checkpointer {
public:
    explicit CheckpointerLosesPowerAfterRecord(main::ClientContext& context)
        : Checkpointer(context) {}

    bool checkpointStorage() override {
        for (const auto& target : checkpointTargets) {
            track(*target.storageManager);
        }
        for (auto* child : main::DatabaseManager::Get(clientContext)
                               ->getPartitionStorageRegistry()
                               ->getAllManagers()) {
            track(*child);
        }
        return Checkpointer::checkpointStorage();
    }

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        auto& shadow = *mainStorageManager->getShadowFile().getShadowingFH().getFileInfo();
        FailSecondShadowRead failure{shadow, open(shadow.path)};
        try {
            Checkpointer::logCheckpointAndApplyShadowPages(walRotated);
        } catch (...) {
            for (auto& file : trackedFiles) {
                file->stop();
            }
            throw;
        }
    }

private:
    std::unique_ptr<FileInfo> open(const std::string& path) const {
        return VirtualFileSystem::GetUnsafe(clientContext)
            ->openFile(path, FileOpenFlags{FileFlags::READ_ONLY | FileFlags::WRITE},
                &clientContext);
    }

    void track(StorageManager& storageManager) {
        auto& file = *storageManager.getDataFH()->getFileInfo();
        trackedFiles.push_back(std::make_unique<SyncedCopyFileSystem>(file, open(file.path)));
    }

    std::vector<std::unique_ptr<SyncedCopyFileSystem>> trackedFiles;
};

class PowerLossAfterCheckpointRecordTest : public CheckpointRetryAfterFailureTest {
public:
    void run(const std::string& query) const {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    }

    void insertRows(const std::string& table, int64_t begin, int64_t end) const {
        run(std::format("UNWIND range({}, {}) AS i CREATE (:{} {{id: i, name: 'name_' + "
                        "CAST(i, 'STRING')}});",
            begin, end - 1, table));
    }

    void checkRows(const std::string& table, int64_t count) const {
        auto res =
            conn->query(std::format("MATCH (n:{}) RETURN n.id, n.name ORDER BY n.id;", table));
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        for (auto i = 0; i < count; i++) {
            ASSERT_TRUE(res->hasNext()) << i;
            auto row = res->getNext();
            ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), i);
            ASSERT_EQ(row->getValue(1)->getValue<std::string>(), std::format("name_{}", i));
        }
        ASSERT_FALSE(res->hasNext());
    }

    // Reopens the database with only the synced content of each data file.
    void losePowerAndReopen() {
        failCheckpointWith<CheckpointerLosesPowerAfterRecord>();
        conn.reset();
        database.reset();
        const auto directory = std::filesystem::path{databasePath}.parent_path();
        std::vector<std::filesystem::path> syncedFiles;
        for (const auto& entry : std::filesystem::directory_iterator{directory}) {
            if (entry.path().extension() == ".synced") {
                syncedFiles.push_back(entry.path());
            }
        }
        ASSERT_FALSE(syncedFiles.empty());
        for (const auto& synced : syncedFiles) {
            auto dataFile = synced;
            std::filesystem::rename(synced, dataFile.replace_extension());
        }
        createDBAndConn();
    }
};

TEST_F(PowerLossAfterCheckpointRecordTest, MainDataFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRows("test", 0, 1000);
    checkpoint();
    insertRows("test", 1000, 3000);
    losePowerAndReopen();
    checkRows("test", 3000);
}

TEST_F(PowerLossAfterCheckpointRecordTest, PartitionDataFiles) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    run("CREATE NODE TABLE parted(id INT64 PRIMARY KEY, name STRING) PARTITION BY HASH(id) "
        "PARTITIONS 3;");
    insertRows("parted", 0, 1000);
    checkpoint();
    insertRows("parted", 1000, 3000);
    losePowerAndReopen();
    checkRows("parted", 3000);
}

TEST_F(PowerLossAfterCheckpointRecordTest, GraphDataFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    run("CREATE GRAPH other ANY;");
    run("USE GRAPH other;");
    run("CREATE NODE TABLE inner(id INT64 PRIMARY KEY, name STRING);");
    insertRows("inner", 0, 1000);
    checkpoint();
    insertRows("inner", 1000, 3000);
    losePowerAndReopen();
    run("USE GRAPH other;");
    checkRows("inner", 3000);
}

TEST_F(CheckpointRetryAfterFailureTest, PartialShadowApplyRejectsPKReadsUntilReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    checkpoint();
    insertNodes(100, 200);

    auto* context = getClientContext(*conn);
    FlakyCheckpointer failingCheckpoint([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsDuringShadowApply>(clientContext);
    });
    failingCheckpoint.setCheckpointer(*context);
    auto result = conn->query("CHECKPOINT;");
    FlakyCheckpointer::resetCheckpointer(*context);
    ASSERT_FALSE(result->isSuccess());
    ASSERT_NE(result->getErrorMessage().find("Injected failure reading the second checkpoint"),
        std::string::npos);

    const auto oldKeyQuery = "MATCH (t:test) WHERE t.id = 0 RETURN t.name;";
    auto rejectedRead = conn->query(oldKeyQuery);
    ASSERT_FALSE(rejectedRead->isSuccess());
    EXPECT_NE(rejectedRead->getErrorMessage().find("Primary key index is unavailable"),
        std::string::npos);

    createDBAndConn();
    checkNodes(200);
    for (const auto key : {0, 100, 199}) {
        auto lookup =
            conn->query(std::format("MATCH (t:test) WHERE t.id = {} RETURN t.name;", key));
        ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
        ASSERT_TRUE(lookup->hasNext()) << key;
        EXPECT_EQ(lookup->getNext()->getValue(0)->getValue<std::string>(),
            std::format("name_{}", key));
        EXPECT_FALSE(lookup->hasNext()) << key;
    }
}

// The batched variant: a lookup of more keys than a vector holds reads the unavailable index
// through the same guarded path and fails the same way, and works after the reopen.
TEST_F(CheckpointRetryAfterFailureTest, PartialShadowApplyRejectsBatchedPKReadsUntilReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    checkpoint();
    insertNodes(100, 200);

    auto* context = getClientContext(*conn);
    FlakyCheckpointer failingCheckpoint([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsDuringShadowApply>(clientContext);
    });
    failingCheckpoint.setCheckpointer(*context);
    auto result = conn->query("CHECKPOINT;");
    FlakyCheckpointer::resetCheckpointer(*context);
    ASSERT_FALSE(result->isSuccess());
    ASSERT_NE(result->getErrorMessage().find("Injected failure reading the second checkpoint"),
        std::string::npos);

    // Keys 0 to 199 exist; the range has leading and trailing misses and spans several vectors.
    const auto batchedQuery = "UNWIND range(-3000, 5999) AS k MATCH (t:test) WHERE t.id = k "
                              "RETURN count(*), count(CASE WHEN t.name = 'name_' + string(k) "
                              "THEN 1 ELSE NULL END);";
    auto rejectedRead = conn->query(batchedQuery);
    ASSERT_FALSE(rejectedRead->isSuccess());
    EXPECT_NE(rejectedRead->getErrorMessage().find("Primary key index is unavailable"),
        std::string::npos);

    createDBAndConn();
    checkNodes(200);
    auto lookup = conn->query(batchedQuery);
    ASSERT_TRUE(lookup->isSuccess()) << lookup->getErrorMessage();
    ASSERT_TRUE(lookup->hasNext());
    auto tuple = lookup->getNext();
    EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), 200);
    EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), 200);
    EXPECT_FALSE(lookup->hasNext());
}

TEST_F(CheckpointRetryAfterFailureTest, FailedRetryKeepsDurableCheckpointRecord) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(frozenWALPath));
    auto retry = conn->query("CHECKPOINT;");
    ASSERT_FALSE(retry->isSuccess());
    ASSERT_NE(retry->getErrorMessage().find("panic state"), std::string::npos);
    ASSERT_TRUE(std::filesystem::exists(frozenWALPath));
    createDBAndConn();
    checkNodes(100);
}

TEST_F(CheckpointRetryAfterFailureTest, FailedCheckpointRollsBackOverClosedPartitionShadows) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    // The first checkpoint leaves each partition's shadow file closed; a checkpoint that fails
    // before reopening them must still roll back over them (#1396).
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    checkpoint();
    insertNodes(0, 100);
    failCheckpoint();
    checkpoint();
    checkNodes(100);
    createDBAndConn();
    checkNodes(100);
    auto result = conn->query("MATCH (n:partitioned) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(CheckpointRetryAfterFailureTest, MainMarkerRecoversLegacyPartitionShadows) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto parentDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto activeWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    rewriteCheckpointRecordAsLegacy(*context,
        vfs->fileOrPathExists(frozenWALPath, context) ? frozenWALPath : activeWALPath);
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        parentDatabaseID);
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    for (auto* childManager : childManagers) {
        const auto shadowPath = StorageUtils::getShadowFilePath(childManager->getDatabasePath());
        ASSERT_TRUE(std::filesystem::exists(shadowPath));
        writeShadowDatabaseID(*context, shadowPath, parentDatabaseID);
    }

    createDBAndConn();
    auto result = conn->query("MATCH (n:partitioned) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:partitioned_p1) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(CheckpointRetryAfterFailureTest, LegacyMarkerRecoversAppliedChildrenWithoutShadows) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto parentDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto activeWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    rewriteCheckpointRecordAsLegacy(*context,
        vfs->fileOrPathExists(frozenWALPath, context) ? frozenWALPath : activeWALPath);
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        parentDatabaseID);
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    std::vector<std::string> childShadowPaths;
    for (auto* childManager : childManagers) {
        childShadowPaths.push_back(
            StorageUtils::getShadowFilePath(childManager->getDatabasePath()));
        ASSERT_TRUE(std::filesystem::exists(childShadowPaths.back()));
    }
    // The legacy protocol applied and removed each child's shadow before the checkpoint
    // committed, so simulate a crash in that window: children applied, shadows gone.
    PartitionChildShadowApplier applier(*context);
    applier.applyPartitionChildShadowPages();
    conn.reset();
    database.reset();
    for (const auto& childShadowPath : childShadowPaths) {
        std::filesystem::remove(childShadowPath);
    }

    createDBAndConn();
    auto result = conn->query("MATCH (n:partitioned) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:partitioned_p1) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(CheckpointRetryAfterFailureTest, BundleMarkerRequiresEveryChildShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    std::vector<std::string> childShadowPaths;
    for (auto* childManager : childManagers) {
        childShadowPaths.push_back(
            StorageUtils::getShadowFilePath(childManager->getDatabasePath()));
        ASSERT_TRUE(std::filesystem::exists(childShadowPaths.back()));
    }
    conn.reset();
    database.reset();
    std::filesystem::remove(childShadowPaths[0]);
    try {
        createDBAndConn();
        FAIL() << "Expected a missing partition shadow to block bundle recovery.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("partition shadow file"), std::string::npos)
            << e.what();
        EXPECT_NE(std::string{e.what()}.find("is missing"), std::string::npos) << e.what();
    }
}

TEST_F(CheckpointRetryAfterFailureTest, MissingMainMarkerDiscardsPartitionShadows) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());

    auto* context = getClientContext(*conn);
    auto stagedCheckpoint = std::make_unique<Checkpointer>(*context);
    stagedCheckpoint->beginCheckpoint(0);
    stagedCheckpoint->checkpointStoragePhase();
    stagedCheckpoint->persistPartitionChildFiles();
    stagedCheckpoint.reset();
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    std::vector<std::string> childShadowPaths;
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    for (auto* childManager : childManagers) {
        childShadowPaths.push_back(
            StorageUtils::getShadowFilePath(childManager->getDatabasePath()));
        ASSERT_TRUE(std::filesystem::exists(childShadowPaths.back()));
        auto shadowFile = vfs->openFile(childShadowPaths.back(),
            FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
        ShadowFileHeader header;
        shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
        header.numShadowPages = INVALID_PAGE_IDX;
        shadowFile->writeFile(reinterpret_cast<const uint8_t*>(&header), sizeof(header), 0);
        shadowFile->syncFile();
    }
    createDBAndConn();
    for (const auto& childShadowPath : childShadowPaths) {
        ASSERT_FALSE(std::filesystem::exists(childShadowPath));
    }
    auto result = conn->query("MATCH (n:partitioned) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:partitioned_p1) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(CheckpointRetryAfterFailureTest, ReadOnlyOpenPreservesOrphanPartitionShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();

    const auto childManagers = main::DatabaseManager::Get(*getClientContext(*conn))
                                   ->getPartitionStorageRegistry()
                                   ->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    const auto shadowPath =
        StorageUtils::getShadowFilePath(childManagers.front()->getDatabasePath());
    const std::string shadowContents = "orphan partition shadow";
    std::ofstream{shadowPath, std::ios::binary}.write(shadowContents.data(), shadowContents.size());
    ASSERT_TRUE(std::filesystem::exists(shadowPath));

    conn.reset();
    database.reset();
    systemConfig->readOnly = true;
    EXPECT_THROW(createDBAndConn(), RuntimeException);
    std::ifstream shadowStream{shadowPath, std::ios::binary};
    const std::string persistedShadow{std::istreambuf_iterator<char>{shadowStream},
        std::istreambuf_iterator<char>{}};
    EXPECT_EQ(persistedShadow, shadowContents);
}

TEST_F(CheckpointRetryAfterFailureTest, ReadOnlyOpenPreservesOrphanGraphShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE GRAPH orphan_shadow_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH orphan_shadow_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:orphan {name: 'x'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    checkpoint();

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "orphan_shadow_graph");
    const auto shadowPath = StorageUtils::getShadowFilePath(graphPath);
    const std::string shadowContents = "orphan graph shadow";
    std::ofstream{shadowPath, std::ios::binary}.write(shadowContents.data(), shadowContents.size());
    ASSERT_TRUE(std::filesystem::exists(shadowPath));

    conn.reset();
    database.reset();
    systemConfig->readOnly = true;
    EXPECT_THROW(createDBAndConn(), RuntimeException);
    std::ifstream shadowStream{shadowPath, std::ios::binary};
    const std::string persistedShadow{std::istreambuf_iterator<char>{shadowStream},
        std::istreambuf_iterator<char>{}};
    EXPECT_EQ(persistedShadow, shadowContents);
}

class CheckpointerFailsBeforeWALRetirement final : public Checkpointer {
public:
    explicit CheckpointerFailsBeforeWALRetirement(main::ClientContext& context)
        : Checkpointer(context) {}

    void beforeWALRetirement(bool) override {
        throw RuntimeException("checkpoint interrupted before WAL retirement");
    }
};

TEST_F(CheckpointRetryAfterFailureTest, PartitionShadowsSurviveUntilMainWALRetirement) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());
    failCheckpointWith<CheckpointerFailsBeforeWALRetirement>();

    auto* context = getClientContext(*conn);
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    for (auto* childManager : childManagers) {
        const auto childShadowPath =
            StorageUtils::getShadowFilePath(childManager->getDatabasePath());
        ASSERT_TRUE(std::filesystem::exists(childShadowPath));
        ShadowFile::replayShadowPageRecordsForStorageManager(*context, *childManager,
            ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID);
        ASSERT_TRUE(std::filesystem::exists(childShadowPath));
    }
    auto retry = conn->query("CHECKPOINT;");
    ASSERT_FALSE(retry->isSuccess());
    ASSERT_NE(retry->getErrorMessage().find("panic state"), std::string::npos);
    for (auto* childManager : childManagers) {
        ASSERT_TRUE(std::filesystem::exists(
            StorageUtils::getShadowFilePath(childManager->getDatabasePath())));
    }

    createDBAndConn();
    auto result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:partitioned_p1) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// Checkpoints automatically after every commit.
class PostCommitCheckpointFailureTest : public CheckpointRetryAfterFailureTest {
public:
    void SetUp() override {
        CheckpointRetryAfterFailureTest::SetUp();
        checkpointAfterEveryCommit();
    }

    void checkpointAfterEveryCommit() const {
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=true;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL checkpoint_threshold=0;")->isSuccess());
    }

    // Counts checkpoint attempts; each one fails while failCheckpoints is set.
    template<typename FAILING_CHECKPOINTER>
    void countCheckpoints() {
        FlakyCheckpointer counting(
            [this](main::ClientContext& context) -> std::unique_ptr<Checkpointer> {
                numCheckpoints++;
                if (failCheckpoints) {
                    return std::make_unique<FAILING_CHECKPOINTER>(context);
                }
                return std::make_unique<Checkpointer>(context);
            });
        counting.setCheckpointer(*getClientContext(*conn));
    }

    uint64_t numCheckpoints = 0;
    bool failCheckpoints = true;
};

TEST_F(PostCommitCheckpointFailureTest, FailedAutoCheckpointDoesNotFailCommit) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    ::testing::internal::CaptureStderr();
    insertNodes(0, 1);
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    insertNodes(1, 2);
    auto res = conn->query("COMMIT;");
    const auto warnings = ::testing::internal::GetCapturedStderr();
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(numCheckpoints, 2u);
    EXPECT_NE(warnings.find("Warning: automatic checkpoint after a commit failed, WAL "),
        std::string::npos)
        << warnings;
    EXPECT_NE(warnings.find("checkpoint failed."), std::string::npos) << warnings;
    // Reopen without checkpointing: the WAL alone recovers both commits.
    res.reset();
    createDBAndConn();
    checkNodes(2);
}

TEST_F(PostCommitCheckpointFailureTest, NextCommitRetriesFailedAutoCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    insertNodes(0, 1);
    EXPECT_GT(WAL::Get(*getClientContext(*conn))->getFileSize(), 0u);
    failCheckpoints = false;
    insertNodes(1, 2);
    ASSERT_EQ(numCheckpoints, 2u);
    EXPECT_EQ(WAL::Get(*getClientContext(*conn))->getFileSize(), 0u);
    createDBAndConn();
    checkNodes(2);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointSkipsOpenWriter) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn.reset();
    createDB(2000000 /* checkpoint wait timeout in microseconds */);
    conn = std::make_unique<main::Connection>(database.get());
    checkpointAfterEveryCommit();
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    auto context = getClientContext(*conn);
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    failCheckpoints = false;
    {
        main::Connection other{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(other.query("CREATE (a:test {id: 3, name: 'name_3'});")->isSuccess());
        ::testing::internal::CaptureStderr();
        const auto start = std::chrono::steady_clock::now();
        for (auto i = 0; i < 3; ++i) {
            insertNodes(i, i + 1);
        }
        const auto waited = std::chrono::steady_clock::now() - start;
        const auto log = ::testing::internal::GetCapturedStderr();
        EXPECT_LT(waited, std::chrono::seconds(1));
        const auto first = log.find("Automatic checkpoint deferred for writers");
        ASSERT_NE(first, std::string::npos) << log;
        EXPECT_EQ(log.find("Automatic checkpoint deferred for writers", first + 1),
            std::string::npos)
            << log;
        EXPECT_EQ(log.find("Warning:"), std::string::npos) << log;
        EXPECT_EQ(numCheckpoints, 0u);
        EXPECT_GT(WAL::Get(*context)->getFileSize(), 0u);
        ::testing::internal::CaptureStderr();
        auto res = other.query("COMMIT;");
        const auto completion = ::testing::internal::GetCapturedStderr();
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_NE(completion.find("automatic checkpoint deferrals = 3"), std::string::npos)
            << completion;
        EXPECT_EQ(numCheckpoints, 1u);
        EXPECT_EQ(WAL::Get(*context)->getFileSize(), 0u);
    }
    createDBAndConn();
    checkNodes(4);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointDrainsWritersAfterDeferralExpires) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true")->isSuccess());
    auto context = getClientContext(*conn);
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    failCheckpoints = false;
    {
        main::Connection other{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION")->isSuccess());
        ASSERT_TRUE(other.query("CREATE (:test {id: 2})")->isSuccess());
        insertNodes(0, 1);
        FlakyCheckpointer::ageAutoCheckpointDeferral(*context);
        std::unique_ptr<main::QueryResult> result;
        std::thread committing([&] { result = conn->query("CREATE (:test {id: 1})"); });
        const bool gateClosed = FlakyCheckpointer::waitForWriteGateClosed(*context);
        auto otherResult = other.query("COMMIT");
        committing.join();
        ASSERT_TRUE(gateClosed);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_TRUE(otherResult->isSuccess()) << otherResult->getErrorMessage();
        EXPECT_EQ(numCheckpoints, 1u);
        EXPECT_EQ(WAL::Get(*context)->getFileSize(), 0u);
    }
    createDBAndConn();
    checkNodes(3);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointRetriesAtWALGrowthLimit) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn.reset();
    createDB(10000 /* checkpoint wait timeout in microseconds */);
    conn = std::make_unique<main::Connection>(database.get());
    checkpointAfterEveryCommit();
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true")->isSuccess());
    {
        main::Connection other{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION")->isSuccess());
        ASSERT_TRUE(other.query("CREATE (:test {id: 9})")->isSuccess());
        insertNodes(0, 1);
        ::testing::internal::CaptureStderr();
        auto result = conn->query("CREATE (:test {id: 1, name: repeat('x', 1100000)})");
        const auto log = ::testing::internal::GetCapturedStderr();
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_NE(log.find("Automatic checkpoint waiting for writers"), std::string::npos) << log;
        EXPECT_NE(log.find("Timeout waiting for active write transactions"), std::string::npos)
            << log;
        EXPECT_GE(WAL::Get(*getClientContext(*conn))->getFileSize(), 1100000u);
        // The already oversized WAL must not make the next small commit wait again.
        ::testing::internal::CaptureStderr();
        insertNodes(2, 3);
        const auto nextLog = ::testing::internal::GetCapturedStderr();
        EXPECT_NE(nextLog.find("Automatic checkpoint deferred for writers"), std::string::npos)
            << nextLog;
        EXPECT_EQ(nextLog.find("waiting for writers"), std::string::npos) << nextLog;
        ASSERT_TRUE(other.query("ROLLBACK")->isSuccess());
    }
    createDBAndConn();
    checkNodes(3);
    auto result = conn->query("MATCH (n:test {id: 1}) RETURN n.name");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), std::string(1100000, 'x'));
}

TEST_F(PostCommitCheckpointFailureTest, PinnedWALDoesNotRepeatDrainForSameBytes) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true")->isSuccess());
    auto wal = WAL::Get(*getClientContext(*conn));
    {
        main::Connection reader{database.get()};
        main::Connection writer{database.get()};
        ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
        auto result = conn->query("CREATE (:test {id: 0, name: repeat('x', 1100000)})");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_GE(wal->getFileSize(), 1100000u);
        ASSERT_TRUE(writer.query("BEGIN TRANSACTION")->isSuccess());
        ::testing::internal::CaptureStderr();
        insertNodes(1, 2);
        const auto log = ::testing::internal::GetCapturedStderr();
        EXPECT_NE(log.find("Automatic checkpoint deferred for writers"), std::string::npos) << log;
        EXPECT_EQ(log.find("waiting for writers"), std::string::npos) << log;
        ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
        ASSERT_TRUE(writer.query("COMMIT")->isSuccess());
        EXPECT_EQ(wal->getFileSize(), 0u);
    }
    createDBAndConn();
    checkNodes(2);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointSkipsBusyWriteGate) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    auto context = getClientContext(*conn);
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    failCheckpoints = false;
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    insertNodes(0, 1);
    auto gate = FlakyCheckpointer::lockWriteGate(*context);
    std::unique_ptr<main::QueryResult> res;
    std::promise<void> committed;
    auto finished = committed.get_future();
    std::thread committing([&]() {
        res = conn->query("COMMIT;");
        committed.set_value();
    });
    const auto status = finished.wait_for(std::chrono::seconds(1));
    gate.unlock();
    committing.join();
    ASSERT_EQ(status, std::future_status::ready);
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(numCheckpoints, 0u);
    EXPECT_GT(WAL::Get(*context)->getFileSize(), 0u);
    res.reset();
    createDBAndConn();
    checkNodes(1);
    context = getClientContext(*conn);
    checkpointAfterEveryCommit();
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    insertNodes(1, 2);
    EXPECT_EQ(numCheckpoints, 1u);
    EXPECT_EQ(WAL::Get(*context)->getFileSize(), 0u);
    createDBAndConn();
    checkNodes(2);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointRunsBesideOpenReader) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    failCheckpoints = false;
    {
        main::Connection reader{database.get()};
        ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        insertNodes(0, 1);
        EXPECT_EQ(numCheckpoints, 1u);
        auto res = reader.query("MATCH (a:test) RETURN COUNT(a);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
        ASSERT_TRUE(reader.query("COMMIT;")->isSuccess());
    }
    insertNodes(1, 2);
    EXPECT_EQ(numCheckpoints, 2u);
    EXPECT_EQ(WAL::Get(*getClientContext(*conn))->getFileSize(), 0u);
    createDBAndConn();
    checkNodes(2);
}

// A writer waiting at an explicit checkpoint's gate must let readers and active writers finish.
TEST_F(PostCommitCheckpointFailureTest, WriterWaitingBehindExplicitCheckpointLetsOthersThrough) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn.reset();
    createDB(10000000 /* checkpoint wait timeout in microseconds */);
    conn = std::make_unique<main::Connection>(database.get());
    checkpointAfterEveryCommit();
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    main::Connection openWriter{database.get()};
    main::Connection waitingWriter{database.get()};
    main::Connection reader{database.get()};
    insertNodes(0, 1);
    ASSERT_TRUE(openWriter.query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(openWriter.query("CREATE (a:test {id: 1, name: 'name_1'});")->isSuccess());
    std::unique_ptr<main::QueryResult> checkpointRes;
    std::thread checkpointing([&]() { checkpointRes = conn->query("CHECKPOINT;"); });
    const bool gateClosed = FlakyCheckpointer::waitForWriteGateClosed(*getClientContext(*conn));
    std::unique_ptr<main::QueryResult> waitingRes;
    std::promise<void> waitingStarted;
    std::thread waiting([&waitingWriter, &waitingRes, &waitingStarted]() {
        waitingStarted.set_value();
        waitingRes = waitingWriter.query("CREATE (a:test {id: 2, name: 'name_2'});");
    });
    waitingStarted.get_future().wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto start = std::chrono::steady_clock::now();
    auto readRes = reader.query("MATCH (a:test) RETURN COUNT(a);");
    auto commitRes = openWriter.query("COMMIT;");
    const auto waited = std::chrono::steady_clock::now() - start;
    checkpointing.join();
    waiting.join();
    ASSERT_TRUE(gateClosed);
    ASSERT_TRUE(checkpointRes->isSuccess()) << checkpointRes->getErrorMessage();
    ASSERT_TRUE(readRes->isSuccess()) << readRes->getErrorMessage();
    ASSERT_TRUE(commitRes->isSuccess()) << commitRes->getErrorMessage();
    ASSERT_TRUE(waitingRes->isSuccess()) << waitingRes->getErrorMessage();
    EXPECT_LT(waited, std::chrono::seconds(5));
    checkNodes(3);
}

TEST_F(PostCommitCheckpointFailureTest, WriterWaitingAtWriteGateDoesNotPinCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    auto context = getClientContext(*conn);
    main::Connection waitingWriter{database.get()};
    std::thread waiting;
    // Checkpointers are created with the write gate closed.
    FlakyCheckpointer writerArrives(
        [&waiting, &waitingWriter](main::ClientContext& ctx) -> std::unique_ptr<Checkpointer> {
            std::promise<void> started;
            auto startedFuture = started.get_future();
            waiting = std::thread([&waitingWriter, started = std::move(started)]() mutable {
                started.set_value();
                waitingWriter.query("BEGIN TRANSACTION;");
            });
            startedFuture.wait();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            return std::make_unique<Checkpointer>(ctx);
        });
    writerArrives.setCheckpointer(*context);
    insertNodes(0, 1);
    FlakyCheckpointer::resetCheckpointer(*context);
    waiting.join();
    EXPECT_EQ(WAL::Get(*context)->getFileSize(), 0u);
    ASSERT_TRUE(waitingWriter.query("COMMIT;")->isSuccess());
    checkNodes(1);
}

TEST_F(PostCommitCheckpointFailureTest, BusyPublicMutexDoesNotPinCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    auto context = getClientContext(*conn);
    std::thread holder;
    // Checkpointers are created with the write gate closed.
    FlakyCheckpointer publicMutexBusy(
        [&holder](main::ClientContext& ctx) -> std::unique_ptr<Checkpointer> {
            holder = FlakyCheckpointer::holdPublicMutexBriefly(ctx);
            return std::make_unique<Checkpointer>(ctx);
        });
    publicMutexBusy.setCheckpointer(*context);
    insertNodes(0, 1);
    FlakyCheckpointer::resetCheckpointer(*context);
    holder.join();
    EXPECT_EQ(WAL::Get(*context)->getFileSize(), 0u);
    checkNodes(1);
}

TEST_F(PostCommitCheckpointFailureTest, CopyBesideOpenWriterCommitsNothing) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn.reset();
    createDB(10000 /* checkpoint wait timeout in microseconds */);
    conn = std::make_unique<main::Connection>(database.get());
    checkpointAfterEveryCommit();
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    {
        main::Connection other{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(other.query("CREATE (a:test {id: 10, name: 'name_10'});")->isSuccess());
        auto res = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
        ASSERT_FALSE(res->isSuccess());
        EXPECT_NE(res->getErrorMessage().find("The transaction was rolled back"), std::string::npos)
            << res->getErrorMessage();
        res = conn->query("MATCH (a:test) RETURN COUNT(a);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
        res = other.query("COMMIT;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }
    auto res = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    // Reopen without checkpointing on close: the COPY's own checkpoint made it durable.
    res.reset();
    createDBAndConn();
    checkNodes(11);
}

TEST_F(PostCommitCheckpointFailureTest, CopyWaitsForOpenWriterToFinish) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    {
        main::Connection other{database.get()};
        main::Connection late{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(other.query("CREATE (a:test {id: 10, name: 'name_10'});")->isSuccess());
        std::atomic<bool> copyDone{false};
        auto* context = getClientContext(*conn);
        std::thread rollbackLater([&other, context]() {
            ASSERT_TRUE(FlakyCheckpointer::waitForForcedCheckpointPending(*context));
            // Leave the late writer time to reach its BEGIN first.
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ASSERT_TRUE(other.query("ROLLBACK;")->isSuccess());
        });
        // A writer that begins while the COPY waits must not start until the COPY has
        // checkpointed; if it did, it would hold the COPY past the timeout.
        std::thread beginWhileCopyWaits([&late, &copyDone, context]() {
            ASSERT_TRUE(FlakyCheckpointer::waitForForcedCheckpointPending(*context));
            ASSERT_TRUE(late.query("BEGIN TRANSACTION;")->isSuccess());
            while (!copyDone) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ASSERT_TRUE(late.query("ROLLBACK;")->isSuccess());
        });
        const auto start = std::chrono::steady_clock::now();
        auto res = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
        const auto waited = std::chrono::steady_clock::now() - start;
        copyDone = true;
        rollbackLater.join();
        beginWhileCopyWaits.join();
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        // The rollback wakes the COPY; it does not sit out the 5 s checkpoint wait timeout.
        EXPECT_LT(waited, std::chrono::seconds(3));
    }
    createDBAndConn();
    checkNodes(10);
}

// Two COPYs committing together cannot both wait for the other to leave; the second gives way
// at once rather than both sitting out the checkpoint wait timeout.
TEST_F(PostCommitCheckpointFailureTest, ConcurrentCopiesDoNotWaitForEachOther) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test2(id INT64 PRIMARY KEY);")->isSuccess());
    {
        main::Connection second{database.get()};
        ASSERT_TRUE(second.query("BEGIN TRANSACTION;")->isSuccess());
        auto res = second.query("COPY test2 FROM (UNWIND range(0, 4) AS i RETURN i);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        const auto start = std::chrono::steady_clock::now();
        std::unique_ptr<main::QueryResult> firstRes;
        std::thread first([this, &firstRes]() {
            firstRes = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
        });
        // The first COPY now waits for the second transaction, which commits next.
        const bool firstPending =
            FlakyCheckpointer::waitForForcedCheckpointPending(*getClientContext(*conn));
        res = second.query("COMMIT;");
        first.join();
        const auto waited = std::chrono::steady_clock::now() - start;
        ASSERT_TRUE(firstPending);
        ASSERT_TRUE(firstRes->isSuccess()) << firstRes->getErrorMessage();
        ASSERT_FALSE(res->isSuccess());
        EXPECT_NE(res->getErrorMessage().find("The transaction was rolled back"), std::string::npos)
            << res->getErrorMessage();
        EXPECT_LT(waited, std::chrono::seconds(3));
    }
    createDBAndConn();
    checkNodes(10);
    auto res = conn->query("MATCH (a:test2) RETURN COUNT(a);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

class ConcurrentCopyRollbackTest
    : public PostCommitCheckpointFailureTest,
      public ::testing::WithParamInterface<std::tuple<bool, unsigned, bool, bool>> {};

TEST_P(ConcurrentCopyRollbackTest, PreservesOtherCopy) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto [rel, rollbackMode, existingRows, largeCopy] = GetParam();
    const auto rejectedCommit = rollbackMode == 1;
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY)")->isSuccess());
    if (rel) {
        ASSERT_TRUE(conn->query("CREATE (:N {id: 0}), (:N {id: 1})")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE REL TABLE K(FROM N TO N, value INT64)")->isSuccess());
    }
    const auto copy = [rel](int64_t first, int64_t last) {
        return rel ? std::format("COPY K FROM (UNWIND range({}, {}) AS i "
                                 "RETURN 0 AS FROM, 1 AS TO, i AS value)",
                         first, last) :
                     std::format("COPY N FROM (UNWIND range({}, {}) AS i RETURN i)", first, last);
    };
    if (existingRows) {
        ASSERT_TRUE(conn->query(copy(-5, -1))->isSuccess());
    }
    if (rollbackMode == 2) {
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false")->isSuccess());
    }
    const auto checkRows = [&](bool reusedKeys) {
        auto result = conn->query(rel ? "MATCH ()-[r:K]->() RETURN r.value ORDER BY r.value" :
                                        "MATCH (n:N) RETURN n.id ORDER BY n.id");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNumTuples(), 100 + (existingRows ? 5 : 0) + (reusedKeys ? 3 : 0));
        if (existingRows) {
            for (auto id = -5; id < 0; ++id) {
                EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), id);
            }
        }
        for (auto id = 1; id <= 100; ++id) {
            EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), id);
        }
        if (reusedKeys) {
            for (auto id = 1000; id <= 1002; ++id) {
                EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), id);
            }
        }
    };
    {
        main::Connection other{database.get()};
        ASSERT_TRUE(other.query("BEGIN TRANSACTION")->isSuccess());
        const auto numRows = largeCopy ? StorageConfig::NODE_GROUP_SIZE + 1 : 100;
        auto result = other.query(copy(1000, 999 + numRows));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        std::unique_ptr<main::QueryResult> committedCopy;
        std::thread writer([&]() { committedCopy = conn->query(copy(1, 100)); });
        bool pending = true;
        if (rollbackMode == 2) {
            writer.join();
        } else {
            pending = FlakyCheckpointer::waitForForcedCheckpointPending(*getClientContext(*conn));
        }
        result = other.query(rejectedCommit ? "COMMIT" : "ROLLBACK");
        if (writer.joinable()) {
            writer.join();
        }
        ASSERT_TRUE(pending);
        ASSERT_TRUE(committedCopy->isSuccess()) << committedCopy->getErrorMessage();
        if (rejectedCommit) {
            ASSERT_FALSE(result->isSuccess());
            EXPECT_NE(result->getErrorMessage().find("The transaction was rolled back"),
                std::string::npos);
        } else {
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
        checkRows(false);
    }
    if (rollbackMode == 2) {
        ASSERT_TRUE(conn->query("CHECKPOINT")->isSuccess());
    }
    // The successful COPY must survive reopening without another checkpoint on close.
    createDBAndConn();
    checkRows(false);
    // Rolled-back primary keys and CSR row ranges must remain usable by later COPYs.
    ASSERT_TRUE(conn->query(copy(1000, 1002))->isSuccess());
    checkRows(true);
    createDBAndConn();
    checkRows(true);
}

INSTANTIATE_TEST_SUITE_P(NodeAndRel, ConcurrentCopyRollbackTest,
    ::testing::Combine(::testing::Bool(), ::testing::Values(0u, 1u, 2u), ::testing::Bool(),
        ::testing::Bool()));

// A rollback erases the trailing node groups a COPY appended. A pin taken before the rollback
// keeps the group alive (and the scan of a cleared group reports no rows), while a lookup by
// index after the rollback finds nothing.
TEST_F(PostCommitCheckpointFailureTest, PinnedTrailingNodeGroupSurvivesRollback) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY)")->isSuccess());
    ASSERT_TRUE(conn->query("COPY N FROM (UNWIND range(0, 9) AS i RETURN i)")->isSuccess());
    auto* context = getClientContext(*conn);
    auto& nodeTable = [&]() -> NodeTable& {
        main::Connection lookupConn{database.get()};
        EXPECT_TRUE(lookupConn.query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* lookupContext = getClientContext(lookupConn);
        const auto* tableEntry = catalog::Catalog::Get(*lookupContext)
                                     ->getTableCatalogEntry(Transaction::Get(*lookupContext), "N");
        auto& table =
            StorageManager::Get(*context)->getTable(tableEntry->getTableID())->cast<NodeTable>();
        EXPECT_TRUE(lookupConn.query("COMMIT;")->isSuccess());
        return table;
    }();
    ASSERT_EQ(nodeTable.getNumNodeGroups(), 1u);

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION")->isSuccess());
    auto copyResult = conn->query(std::format("COPY N FROM (UNWIND range(1000, {}) AS i RETURN i)",
        1000 + StorageConfig::NODE_GROUP_SIZE));
    ASSERT_TRUE(copyResult->isSuccess()) << copyResult->getErrorMessage();
    ASSERT_EQ(nodeTable.getNumNodeGroups(), 2u);
    const auto pinnedGroup = nodeTable.getNodeGroupShared(1);
    ASSERT_NE(pinnedGroup, nullptr);
    ASSERT_EQ(nodeTable.getNodeGroupShared(2), nullptr);
    ASSERT_TRUE(conn->query("ROLLBACK")->isSuccess());

    // The rollback dropped the trailing group from the collection; our pin keeps it alive.
    ASSERT_EQ(nodeTable.getNumNodeGroups(), 1u);
    EXPECT_EQ(nodeTable.getNodeGroupShared(1), nullptr);
    EXPECT_NE(nodeTable.getNodeGroupShared(0), nullptr);
    EXPECT_EQ(pinnedGroup->getNodeGroupIdx(), 1u);
    EXPECT_EQ(pinnedGroup->getNumChunkedGroups(), 0u);

    // Scanning the cleared group, as a scan that raced the rollback would, reports no rows.
    main::Connection readConn{database.get()};
    ASSERT_TRUE(readConn.query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    auto* readContext = getClientContext(readConn);
    auto* transaction = Transaction::Get(*readContext);
    auto* memoryManager = MemoryManager::Get(*readContext);
    std::vector<LogicalType> types;
    types.push_back(LogicalType::INT64());
    auto dataChunk = Table::constructDataChunk(memoryManager, std::move(types));
    std::vector<ValueVector*> outVectors{&dataChunk.getValueVectorMutable(0)};
    NodeTableScanState scanState(nullptr, outVectors, dataChunk.state);
    scanState.source = TableScanSource::COMMITTED;
    scanState.setToTable(transaction, &nodeTable, {nodeTable.getPKColumnID()}, {});
    scanState.nodeGroup = pinnedGroup.get();
    scanState.nodeGroupIdx = 1;
    pinnedGroup->initializeScanState(transaction, scanState);
    EXPECT_EQ(pinnedGroup->scan(transaction, scanState), NODE_GROUP_SCAN_EMPTY_RESULT);
    ASSERT_TRUE(readConn.query("COMMIT;")->isSuccess());

    auto res = conn->query("MATCH (n:N) RETURN count(*)");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 10);
}

TEST_F(PostCommitCheckpointFailureTest, AutoCheckpointThatPoisonsWALFailsNextWrite) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnApplyingShadow>();
    insertNodes(0, 1);
    ASSERT_EQ(numCheckpoints, 1u);
    auto res = conn->query("CREATE (a:test {id: 1, name: 'name_1'});");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("refuses further writes until restart"),
        std::string::npos)
        << res->getErrorMessage();
    res.reset();
    createDBAndConn();
    checkNodes(1);
}

TEST_F(PostCommitCheckpointFailureTest, FailedForcedCheckpointFailsCopy) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    auto res = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(
        res->getErrorMessage().find("may be lost on restart unless a later CHECKPOINT succeeds"),
        std::string::npos)
        << res->getErrorMessage();
    ASSERT_EQ(numCheckpoints, 1u);
    failCheckpoints = false;
    checkpoint();
    createDBAndConn();
    checkNodes(10);
}

TEST_F(PostCommitCheckpointFailureTest, ForcedCheckpointFailingAfterItsRecordRefusesWrites) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<FlakyCheckpointerFailsOnApplyingShadow>();
    auto res = conn->query("COPY test FROM (UNWIND range(0, 9) AS i RETURN i, 'n');");
    ASSERT_FALSE(res->isSuccess());
    const auto error = res->getErrorMessage();
    // A later CHECKPOINT cannot run: the failure after the record poisoned the WAL.
    EXPECT_NE(error.find("refuses further writes until restart"), std::string::npos) << error;
    EXPECT_EQ(error.find("unless a later CHECKPOINT succeeds"), std::string::npos) << error;
    res.reset();
    createDBAndConn();
    checkNodes(10);
}

TEST_F(PostCommitCheckpointFailureTest, FailedForcedCheckpointFailsCreateIndex) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    insertNodes(0, 2);
    countCheckpoints<FlakyCheckpointerFailsOnCheckpointStorage>();
    setenv("LBUG_CREATE_INDEX_WAL_THRESHOLD", "1", 1);
    auto res = conn->query("CREATE ART INDEX test_name_idx FOR (n:test) ON (n.name);");
    unsetenv("LBUG_CREATE_INDEX_WAL_THRESHOLD");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(
        res->getErrorMessage().find("may be lost on restart unless a later CHECKPOINT succeeds"),
        std::string::npos)
        << res->getErrorMessage();
    ASSERT_EQ(numCheckpoints, 1u);
    failCheckpoints = false;
    checkpoint();
    createDBAndConn();
    res = conn->query("CALL SHOW_INDEXES() WHERE index_name = 'test_name_idx' RETURN count(*);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(PostCommitCheckpointFailureTest, FailedCheckpointCleanupFailsNextWrite) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    countCheckpoints<CheckpointerFailsBeforeWALRetirement>();
    insertNodes(0, 1);
    ASSERT_EQ(numCheckpoints, 1u);
    auto res = conn->query("CREATE (a:test {id: 1, name: 'name_1'});");
    ASSERT_FALSE(res->isSuccess());
    EXPECT_NE(res->getErrorMessage().find("checkpoint interrupted before WAL retirement"),
        std::string::npos)
        << res->getErrorMessage();
    res.reset();
    createDBAndConn();
    checkNodes(1);
}

class CommittedPartitionMissingBaseTest : public CheckpointRetryAfterFailureTest,
                                          public ::testing::WithParamInterface<bool> {};

TEST_P(CommittedPartitionMissingBaseTest, RejectsWithoutRecreatingFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const bool walRotated = GetParam();
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    auto* context = getClientContext(*conn);
    if (!walRotated) {
        WAL::Get(*context)->reset();
    }
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();
    ASSERT_EQ(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)),
        walRotated);

    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    const auto missingPath = childManagers.front()->getDatabasePath();
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::remove(missingPath));
    try {
        createDBAndConn();
        FAIL() << "Expected committed recovery to reject a missing partition file.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("partition file"), std::string::npos) << e.what();
    }
    EXPECT_FALSE(std::filesystem::exists(missingPath));
}

INSTANTIATE_TEST_SUITE_P(WALRotation, CommittedPartitionMissingBaseTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Frozen" : "Active"; });

TEST_F(CheckpointRetryAfterFailureTest, CommittedPartitionRecoveryRejectsMissingShadowFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto childManagers =
        main::DatabaseManager::Get(*context)->getPartitionStorageRegistry()->getAllManagers();
    ASSERT_EQ(childManagers.size(), 2);
    const auto missingPath =
        StorageUtils::getShadowFilePath(childManagers.front()->getDatabasePath());
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::remove(missingPath));
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

// A dropped or renamed-away partition child keeps its data file until the next checkpoint
// retires it. A partitioned table created under the same name before then used to open that same
// file for writing; the checkpoint then deleted it, and the database no longer opened.
class PartitionChildFileReuseTest : public CheckpointRetryAfterFailureTest {
public:
    void run(const std::string& query) const {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    }

    std::vector<int64_t> ids(const std::string& table) const {
        auto res = conn->query(std::format("MATCH (n:{}) RETURN n.id ORDER BY n.id;", table));
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<int64_t> out;
        while (res->isSuccess() && res->hasNext()) {
            out.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
        }
        return out;
    }

    static std::vector<int64_t> range(int64_t begin, int64_t end) {
        std::vector<int64_t> out;
        for (auto i = begin; i < end; i++) {
            out.push_back(i);
        }
        return out;
    }

    void createPartitioned(const std::string& table, int64_t begin, int64_t end) const {
        run(std::format("CREATE NODE TABLE {}(id INT64 PRIMARY KEY, k INT64) PARTITION BY "
                        "HASH(k) PARTITIONS 3;",
            table));
        run(std::format("UNWIND range({}, {}) AS i CREATE (:{} {{id: i, k: i}});", begin, end - 1,
            table));
    }

    void reopen() {
        conn.reset();
        database.reset();
        createDBAndConn();
    }
};

TEST_F(PartitionChildFileReuseTest, RecreatedBeforeCheckpointKeepsItsRows) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    createPartitioned("P", 0, 100);
    checkpoint();
    run("DROP TABLE P;");
    createPartitioned("P", 1000, 1200);
    checkpoint();
    EXPECT_EQ(ids("P"), range(1000, 1200));
    reopen();
    EXPECT_EQ(ids("P"), range(1000, 1200));
    // The child keeps its table-ID file across further checkpoints and reopens.
    run("UNWIND range(1200, 1210) AS i CREATE (:P {id: i, k: i});");
    checkpoint();
    reopen();
    EXPECT_EQ(ids("P"), range(1000, 1211));
}

TEST_F(PartitionChildFileReuseTest, RecreatedBeforeCheckpointRecoversFromWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    createPartitioned("P", 0, 100);
    checkpoint();
    run("DROP TABLE P;");
    createPartitioned("P", 1000, 1200);
    // No checkpoint: recovery opens the dropped child from the checkpointed catalog, then
    // replays the drop and the new table from the WAL.
    reopen();
    EXPECT_EQ(ids("P"), range(1000, 1200));
    checkpoint();
    reopen();
    EXPECT_EQ(ids("P"), range(1000, 1200));
}

// The checkpoint that moves a renamed child's files used to replace the child's FileHandle,
// leaving its columns reading through the old, closed one until the database was reopened.
TEST_F(PartitionChildFileReuseTest, RenamedChildIsReadableAfterCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    createPartitioned("P", 0, 100);
    checkpoint();
    run("ALTER TABLE P RENAME TO Q;");
    checkpoint();
    EXPECT_EQ(ids("Q"), range(0, 100));
    run("UNWIND range(100, 110) AS i CREATE (:Q {id: i, k: i});");
    checkpoint();
    EXPECT_EQ(ids("Q"), range(0, 111));
    reopen();
    EXPECT_EQ(ids("Q"), range(0, 111));
}

TEST_F(PartitionChildFileReuseTest, CreatedUnderRenamedAwayNameBeforeCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    createPartitioned("P", 0, 100);
    checkpoint();
    run("ALTER TABLE P RENAME TO Q;");
    createPartitioned("P", 1000, 1200);
    checkpoint();
    EXPECT_EQ(ids("Q"), range(0, 100));
    EXPECT_EQ(ids("P"), range(1000, 1200));
    reopen();
    EXPECT_EQ(ids("Q"), range(0, 100));
    EXPECT_EQ(ids("P"), range(1000, 1200));
}

TEST_F(PartitionChildFileReuseTest, SwappedNamesDoNotOverwriteEachOther) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    createPartitioned("P", 0, 100);
    createPartitioned("Q", 1000, 1050);
    checkpoint();
    run("ALTER TABLE P RENAME TO T;");
    run("ALTER TABLE Q RENAME TO P;");
    run("ALTER TABLE T RENAME TO Q;");
    checkpoint();
    EXPECT_EQ(ids("Q"), range(0, 100));
    EXPECT_EQ(ids("P"), range(1000, 1050));
    reopen();
    EXPECT_EQ(ids("Q"), range(0, 100));
    EXPECT_EQ(ids("P"), range(1000, 1050));
}

TEST_F(CheckpointRetryAfterFailureTest, CommittedRecoveryReplaysChildShadowBeforeParsingChildFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    // Power loss during the child's shadow-page apply can persist the child's new header page
    // while the pages it references — including the page-manager metadata — are still torn or
    // missing. Recovery must replay the committed child shadow before parsing the child file,
    // the same repair-then-parse order the main file already follows.
    const auto childPath = StorageUtils::getGraphPath(databasePath, "partitioned_p0");
    const auto childShadowPath = StorageUtils::getShadowFilePath(childPath);
    conn.reset();
    database.reset();

    const auto shadowBytes = readFile(childShadowPath);
    ASSERT_GE(shadowBytes.size(), LBUG_PAGE_SIZE + sizeof(uint64_t));
    ShadowFileHeader shadowHeader;
    std::memcpy(&shadowHeader, shadowBytes.data(), sizeof(shadowHeader));
    ASSERT_GT(shadowHeader.numShadowPages, 0u);
    const auto recordsOffset =
        (static_cast<uint64_t>(shadowHeader.numShadowPages) + 1) * LBUG_PAGE_SIZE;
    uint64_t numRecords = 0;
    ASSERT_GE(shadowBytes.size(), recordsOffset + sizeof(numRecords));
    std::memcpy(&numRecords, shadowBytes.data() + recordsOffset, sizeof(numRecords));
    ASSERT_EQ(numRecords, shadowHeader.numShadowPages);
    std::optional<uint64_t> headerPageOffset;
    for (auto i = 0u; i < numRecords; ++i) {
        const auto recordOffset =
            recordsOffset + sizeof(uint64_t) + i * (sizeof(file_idx_t) + sizeof(page_idx_t));
        page_idx_t pageIdx = INVALID_PAGE_IDX;
        std::memcpy(&pageIdx, shadowBytes.data() + recordOffset + sizeof(file_idx_t),
            sizeof(pageIdx));
        if (pageIdx == common::StorageConstants::DB_HEADER_PAGE_IDX) {
            headerPageOffset = (i + 1) * LBUG_PAGE_SIZE;
        }
    }
    ASSERT_TRUE(headerPageOffset.has_value());
    ASSERT_GE(shadowBytes.size(), *headerPageOffset + LBUG_PAGE_SIZE);

    auto headerPage = std::make_unique<uint8_t[]>(LBUG_PAGE_SIZE);
    std::memcpy(headerPage.get(), shadowBytes.data() + *headerPageOffset, LBUG_PAGE_SIZE);
    common::Deserializer headerDeserializer{
        std::make_unique<common::BufferReader>(headerPage.get(), LBUG_PAGE_SIZE)};
    const auto childHeader = DatabaseHeader::deserialize(headerDeserializer);
    ASSERT_NE(childHeader.metadataPageRange.startPageIdx, INVALID_PAGE_IDX);

    const auto poisonOffset = childHeader.metadataPageRange.startPageIdx * LBUG_PAGE_SIZE;
    auto childBytes = readFile(childPath);
    childBytes.resize(std::max<size_t>(childBytes.size(), poisonOffset + LBUG_PAGE_SIZE), 0);
    std::memcpy(childBytes.data(), shadowBytes.data() + *headerPageOffset, LBUG_PAGE_SIZE);
    std::fill_n(childBytes.begin() + poisonOffset, LBUG_PAGE_SIZE, 0xFF);
    {
        std::ofstream stream{childPath, std::ios::binary};
        stream.write(reinterpret_cast<const char*>(childBytes.data()), childBytes.size());
    }

    createDBAndConn();
    auto result = conn->query("MATCH (a:partitioned_p0) RETURN COUNT(a);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);

    // The recovered page manager must be usable: allocate and durably checkpoint on top of it.
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 2, amount: 20});")->isSuccess());
    checkpoint();
    conn.reset();
    database.reset();
    createDBAndConn();
    result = conn->query("MATCH (a:partitioned_p0) RETURN COUNT(a);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

TEST_F(CheckpointRetryAfterFailureTest, CommittedRecoverySurvivesRetriesThatAdvanceExtent) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE partitioned(id INT64 PRIMARY KEY, amount INT64) "
                            "PARTITION BY HASH(amount) PARTITIONS 2;")
                    ->isSuccess());
    checkpoint();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 1, amount: 10});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnLoggingCheckpoint>();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p1 {id: 2, amount: 6});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnLoggingCheckpoint>();
    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 3, amount: 30});")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    // Each failed attempt allocates pages it never applies, so the committed checkpoint's
    // page extent recorded in the shadow's header page reaches beyond the physical files.
    // Recovery must still accept every page that extent covers.
    createDBAndConn();
    auto result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    result = conn->query("MATCH (n:partitioned_p1) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);

    ASSERT_TRUE(conn->query("CREATE (:partitioned_p0 {id: 4, amount: 40});")->isSuccess());
    checkpoint();
    conn.reset();
    database.reset();
    createDBAndConn();
    result = conn->query("MATCH (n:partitioned_p0) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 3);
}

TEST_F(CheckpointRetryAfterFailureTest, CommittedRecoveryRejectsOversizedShadowPageCount) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto shadowPath = StorageUtils::getShadowFilePath(databasePath);
    auto shadowFile =
        vfs->openFile(shadowPath, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    ShadowFileHeader header;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    header.numShadowPages = systemConfig->maxDBSize / LBUG_PAGE_SIZE + 1;
    shadowFile->writeFile(reinterpret_cast<const uint8_t*>(&header), sizeof(header), 0);
    shadowFile->syncFile();
    shadowFile.reset();
    conn.reset();
    database.reset();
    try {
        createDBAndConn();
        FAIL() << "Expected oversized shadow page count to be rejected.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("invalid shadow page count"), std::string::npos);
    }
}

TEST_F(CheckpointRetryAfterFailureTest, CommittedRecoveryRejectsInvalidShadowTargetPage) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto shadowPath = StorageUtils::getShadowFilePath(databasePath);
    auto shadowFile =
        vfs->openFile(shadowPath, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    ShadowFileHeader header;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    ASSERT_GT(header.numShadowPages, 0);
    const auto targetPageOffset =
        (static_cast<uint64_t>(header.numShadowPages) + 1) * LBUG_PAGE_SIZE + sizeof(uint64_t) +
        sizeof(file_idx_t);
    const page_idx_t invalidTarget = INVALID_PAGE_IDX;
    shadowFile->writeFile(reinterpret_cast<const uint8_t*>(&invalidTarget), sizeof(invalidTarget),
        targetPageOffset);
    shadowFile->syncFile();
    shadowFile.reset();
    conn.reset();
    database.reset();
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

class ShadowTargetPageBoundaryTest : public CheckpointRetryAfterFailureTest,
                                     public ::testing::WithParamInterface<bool> {};

TEST_P(ShadowTargetPageBoundaryTest, AcceptsOnlyPagesBelowCheckpointedExtent) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const bool targetIsFirstPagePastExtent = GetParam();
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* storageManager = StorageManager::Get(*context);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    auto shadowFile = vfs->openFile(StorageUtils::getShadowFilePath(databasePath),
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    ShadowFileHeader header;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    ASSERT_GT(header.numShadowPages, 0);

    // The committed checkpoint's page extent is the one recorded in the shadow's embedded
    // database header page, not the physical file size plus the shadow page count.
    const auto recordsOffset = (static_cast<uint64_t>(header.numShadowPages) + 1) * LBUG_PAGE_SIZE;
    std::optional<uint64_t> headerRecordIdx;
    for (auto i = 0u; i < header.numShadowPages; ++i) {
        const auto recordOffset =
            recordsOffset + sizeof(uint64_t) + i * (sizeof(file_idx_t) + sizeof(page_idx_t));
        page_idx_t pageIdx = INVALID_PAGE_IDX;
        shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&pageIdx), sizeof(pageIdx),
            recordOffset + sizeof(file_idx_t));
        if (pageIdx == StorageConstants::DB_HEADER_PAGE_IDX) {
            headerRecordIdx = i;
        }
    }
    ASSERT_TRUE(headerRecordIdx.has_value());
    auto headerPage = std::make_unique<uint8_t[]>(LBUG_PAGE_SIZE);
    shadowFile->readFromFile(headerPage.get(), LBUG_PAGE_SIZE,
        (*headerRecordIdx + 1) * LBUG_PAGE_SIZE);
    common::Deserializer headerDeserializer{
        std::make_unique<common::BufferReader>(headerPage.get(), LBUG_PAGE_SIZE)};
    const auto checkpointHeader = DatabaseHeader::deserialize(headerDeserializer);
    const auto extentPages = static_cast<page_idx_t>(checkpointHeader.dataFileNumPages);
    ASSERT_GT(extentPages, 0);
    const auto target =
        static_cast<page_idx_t>(targetIsFirstPagePastExtent ? extentPages : extentPages - 1);
    const auto targetPageOffset =
        (static_cast<uint64_t>(header.numShadowPages) + 1) * LBUG_PAGE_SIZE + sizeof(uint64_t) +
        sizeof(file_idx_t);
    page_idx_t originalTarget = INVALID_PAGE_IDX;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&originalTarget), sizeof(originalTarget),
        targetPageOffset);
    ASSERT_NE(originalTarget, StorageConstants::DB_HEADER_PAGE_IDX);
    shadowFile->writeFile(reinterpret_cast<const uint8_t*>(&target), sizeof(target),
        targetPageOffset);
    shadowFile->syncFile();
    shadowFile.reset();

    const auto databaseBeforeReplay = readFile(databasePath);
    const auto replay = [&] {
        ShadowFile::replayShadowPageRecordsForStorageManager(*context, *storageManager,
            ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID);
    };
    if (!targetIsFirstPagePastExtent) {
        EXPECT_NO_THROW(replay());
        return;
    }
    try {
        replay();
        FAIL() << "Expected the first page past the checkpointed extent to be rejected.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("invalid target page"), std::string::npos) << e.what();
    }
    EXPECT_EQ(readFile(databasePath), databaseBeforeReplay);
}

INSTANTIATE_TEST_SUITE_P(Extent, ShadowTargetPageBoundaryTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
        return info.param ? "FirstPagePastExtent" : "LastPageInExtent";
    });

class FlakyCheckpointerFailsOnClearingFiles final : public Checkpointer {
public:
    explicit FlakyCheckpointerFailsOnClearingFiles(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        const auto storageManager = mainStorageManager;
        auto& shadowFile = storageManager->getShadowFile();
        shadowFile.flushAll(storageManager->getOrInitDatabaseID(clientContext));
        auto wal = WAL::Get(clientContext);
        if (walRotated) {
            wal->logAndFlushCheckpointToFrozen(&clientContext);
        } else {
            wal->logAndFlushCheckpoint(&clientContext);
        }
        shadowFile.applyShadowPages(*storageManager, clientContext);
        throw RuntimeException("checkpoint failed.");
    }
};

TEST_F(FlakyCheckpointerTest, RecoverFromCheckpointClearingFilesFailure) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnClearingFiles>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runTest(flakyCheckpointer);
}

class FlakyCheckpointerFailsAfterRetiringWAL final : public Checkpointer {
public:
    FlakyCheckpointerFailsAfterRetiringWAL(main::ClientContext& context, bool expectedWalRotated,
        bool& reachedExpectedTarget)
        : Checkpointer(context), expectedWalRotated{expectedWalRotated},
          reachedExpectedTarget{reachedExpectedTarget} {}

    void onWALRetired(bool walRotated) override {
        ASSERT_EQ(walRotated, expectedWalRotated);
        reachedExpectedTarget = true;
        throw RuntimeException("checkpoint interrupted after retiring the WAL.");
    }

private:
    bool expectedWalRotated;
    bool& reachedExpectedTarget;
};

class MainWALRetirementTest : public FlakyCheckpointerTest,
                              public ::testing::WithParamInterface<bool> {};

TEST_P(MainWALRetirementTest, RecoverAfterRetiringWALBeforeRemovingShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto expectedWalRotated = GetParam();
    bool reachedExpectedTarget = false;
    auto initFlakyCheckpointer = [expectedWalRotated, &reachedExpectedTarget](
                                     main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsAfterRetiringWAL>(context, expectedWalRotated,
            reachedExpectedTarget);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    std::string checkpointError;
    runFlakyCheckpoint(flakyCheckpointer, &checkpointError,
        !expectedWalRotated /* resetWALBeforeCheckpoint */);

    ASSERT_TRUE(reachedExpectedTarget);
    ASSERT_NE(checkpointError.find("refuses further writes until restart"), std::string::npos);
    ASSERT_NE(checkpointError.find("checkpoint interrupted after retiring the WAL"),
        std::string::npos);
    const auto activeWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto checkpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    ASSERT_FALSE(std::filesystem::exists(activeWALPath));
    ASSERT_FALSE(std::filesystem::exists(checkpointWALPath));
    ASSERT_TRUE(std::filesystem::exists(StorageUtils::getShadowFilePath(databasePath)));
    auto rejectedWrite = conn->query("CREATE (:test {id: 5000, name: 'rejected'});");
    ASSERT_FALSE(rejectedWrite->isSuccess());
    ASSERT_NE(rejectedWrite->getErrorMessage().find("panic state"), std::string::npos);

    createDBAndConn();
    auto result = conn->query("MATCH (a:test) RETURN COUNT(a);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 5000);
    ASSERT_FALSE(std::filesystem::exists(activeWALPath));
    ASSERT_FALSE(std::filesystem::exists(checkpointWALPath));
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getShadowFilePath(databasePath)));
    ASSERT_TRUE(conn->query("CREATE (:test {id: 5000, name: 'after-recovery'});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    createDBAndConn();
    result = conn->query("MATCH (a:test) RETURN COUNT(a);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 5001);
}

INSTANTIATE_TEST_SUITE_P(ActiveAndFrozen, MainWALRetirementTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Frozen" : "Active"; });

class CheckpointerFailsBeforeGraphShadowApply final : public Checkpointer {
public:
    explicit CheckpointerFailsBeforeGraphShadowApply(main::ClientContext& context)
        : Checkpointer(context) {}

    void beforeGraphShadowApply(StorageManager&) override {
        throw RuntimeException("checkpoint interrupted before graph shadow apply");
    }
};

class LegacyCheckpointRecord final : public WALRecord {
public:
    LegacyCheckpointRecord() : WALRecord{WALRecordType::CHECKPOINT_RECORD} {}

    void serialize(Serializer& serializer) const override { WALRecord::serialize(serializer); }
};

static BinaryData serializeCheckpointRecord(const WALRecord& record) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    WALRecord::serializeWithLength(serializer, record);
    return writer->getData();
}

// The pre-owner-tagging WAL record layout: a length-prefixed payload with no owner suffix.
static BinaryData serializeLegacyFormatRecord(const WALRecord& record) {
    auto recordBufferWriter = std::make_shared<BufferWriter>();
    Serializer recordSerializer{recordBufferWriter};
    record.serialize(recordSerializer);
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    const auto recordLength = recordBufferWriter->getSize();
    serializer.write(recordLength);
    serializer.write(recordBufferWriter->getBlobData(), recordLength);
    return writer->getData();
}

static void rewriteCheckpointRecord(main::ClientContext& context, const std::string& walPath,
    BinaryData replacementRecord, std::optional<bool> enableChecksumsOverride = std::nullopt) {
    const auto currentRecord =
        serializeCheckpointRecord(CheckpointRecord{WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION});
    const auto enableChecksums =
        enableChecksumsOverride.value_or(context.getDBConfig()->enableChecksums);
    const auto checksumSize = enableChecksums ? sizeof(uint64_t) : 0;
    auto fileInfo = VirtualFileSystem::GetUnsafe(context)->openFile(walPath,
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), &context);
    const auto fileSize = fileInfo->getFileSize();
    if (fileSize < currentRecord.size + checksumSize) {
        throw RuntimeException("Checkpoint WAL does not contain the current checkpoint record.");
    }
    const auto recordOffset = fileSize - currentRecord.size - checksumSize;
    auto actualRecord = std::make_unique<uint8_t[]>(currentRecord.size);
    fileInfo->readFromFile(actualRecord.get(), currentRecord.size, recordOffset);
    if (std::memcmp(actualRecord.get(), currentRecord.data.get(), currentRecord.size) != 0) {
        throw RuntimeException("Checkpoint WAL does not end with the current checkpoint record.");
    }
    if (enableChecksums) {
        uint64_t storedChecksum;
        fileInfo->readFromFile(reinterpret_cast<uint8_t*>(&storedChecksum), sizeof(storedChecksum),
            recordOffset + currentRecord.size);
        if (storedChecksum != checksum(currentRecord.data.get(), currentRecord.size)) {
            throw RuntimeException("Current checkpoint record checksum does not match.");
        }
    }
    fileInfo->truncate(recordOffset);
    fileInfo->writeFile(replacementRecord.data.get(), replacementRecord.size, recordOffset);
    if (enableChecksums) {
        const auto replacementChecksum =
            checksum(replacementRecord.data.get(), replacementRecord.size);
        fileInfo->writeFile(reinterpret_cast<const uint8_t*>(&replacementChecksum),
            sizeof(replacementChecksum), recordOffset + replacementRecord.size);
    }
    fileInfo->syncFile();
}

static void rewriteCheckpointRecordAsLegacy(main::ClientContext& context,
    const std::string& walPath, std::optional<bool> enableChecksumsOverride) {
    rewriteCheckpointRecord(context, walPath, serializeLegacyFormatRecord(LegacyCheckpointRecord{}),
        enableChecksumsOverride);
}

static void writeShadowDatabaseID(main::ClientContext& context, const std::string& shadowPath,
    uuid databaseID) {
    auto fileInfo = VirtualFileSystem::GetUnsafe(context)->openFile(shadowPath,
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), &context);
    ShadowFileHeader header;
    fileInfo->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    header.databaseID = databaseID;
    fileInfo->writeFile(reinterpret_cast<const uint8_t*>(&header), sizeof(header), 0);
    fileInfo->syncFile();
}

static void writeWALHeaderDatabaseID(main::ClientContext& context, const std::string& walPath,
    uuid expectedDatabaseID, uuid databaseID, bool enableChecksums) {
    auto fileInfo = VirtualFileSystem::GetUnsafe(context)->openFile(walPath,
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), &context);
    std::array<uint8_t, sizeof(uuid) + sizeof(uint8_t)> header{};
    fileInfo->readFromFile(header.data(), header.size(), 0);
    uuid currentDatabaseID;
    std::memcpy(&currentDatabaseID, header.data(), sizeof(uuid));
    if (currentDatabaseID.value != expectedDatabaseID.value) {
        throw RuntimeException("WAL header does not hold the expected database ID.");
    }
    std::memcpy(header.data(), &databaseID, sizeof(uuid));
    fileInfo->writeFile(header.data(), header.size(), 0);
    if (enableChecksums) {
        const auto headerChecksum = checksum(header.data(), header.size());
        fileInfo->writeFile(reinterpret_cast<const uint8_t*>(&headerChecksum),
            sizeof(headerChecksum), header.size());
    }
    fileInfo->syncFile();
}

static uuid foreignDatabaseID(uuid databaseID, uint64_t flippedBits = 1) {
    databaseID.value.low ^= flippedBits;
    return databaseID;
}

TEST_F(CheckpointRetryAfterFailureTest, NonStrictRecoveryDiscardsCheckpointWithTrailingRecord) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 1);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto walPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    auto fileInfo =
        vfs->openFile(walPath, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    const auto trailingRecord = serializeCheckpointRecord(CommitRecord{});
    auto offset = fileInfo->getFileSize();
    fileInfo->writeFile(trailingRecord.data.get(), trailingRecord.size, offset);
    offset += trailingRecord.size;
    if (context->getDBConfig()->enableChecksums) {
        const auto recordChecksum = checksum(trailingRecord.data.get(), trailingRecord.size);
        fileInfo->writeFile(reinterpret_cast<const uint8_t*>(&recordChecksum),
            sizeof(recordChecksum), offset);
    }
    fileInfo->syncFile();
    fileInfo.reset();
    const auto shadowPath = StorageUtils::getShadowFilePath(databasePath);
    writeShadowDatabaseID(*context, shadowPath,
        foreignDatabaseID(StorageManager::Get(*context)->getOrInitDatabaseID(*context)));

    systemConfig->throwOnWalReplayFailure = false;
    conn.reset();
    database.reset();
    createDBAndConn();
    checkNodes(1);
    EXPECT_FALSE(std::filesystem::exists(walPath));
    EXPECT_FALSE(std::filesystem::exists(shadowPath));
}

enum class LegacyShadowID : uint8_t { MatchesDatabase, MatchesWAL, MatchesNeither };

class LegacyMainWALDatabaseIDTest : public CheckpointRetryAfterFailureTest,
                                    public ::testing::WithParamInterface<LegacyShadowID> {};

TEST_P(LegacyMainWALDatabaseIDTest, RecoversWithSelectedGraphIDs) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto walPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(walPath));
    const auto databaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    const auto walDatabaseID = foreignDatabaseID(databaseID);
    rewriteCheckpointRecordAsLegacy(*context, walPath);
    writeWALHeaderDatabaseID(*context, walPath, databaseID, walDatabaseID,
        context->getDBConfig()->enableChecksums);
    uuid shadowDatabaseID = databaseID;
    switch (GetParam()) {
    case LegacyShadowID::MatchesDatabase:
        break;
    case LegacyShadowID::MatchesWAL:
        shadowDatabaseID = walDatabaseID;
        break;
    case LegacyShadowID::MatchesNeither:
        shadowDatabaseID = foreignDatabaseID(databaseID, 2);
        break;
    }
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        shadowDatabaseID);

    createDBAndConn();
    checkNodes(100);
    EXPECT_FALSE(std::filesystem::exists(walPath));
}

INSTANTIATE_TEST_SUITE_P(ShadowID, LegacyMainWALDatabaseIDTest,
    ::testing::Values(LegacyShadowID::MatchesDatabase, LegacyShadowID::MatchesWAL,
        LegacyShadowID::MatchesNeither),
    [](const ::testing::TestParamInfo<LegacyShadowID>& info) {
        switch (info.param) {
        case LegacyShadowID::MatchesDatabase:
            return std::string{"ShadowMatchesDatabase"};
        case LegacyShadowID::MatchesWAL:
            return std::string{"ShadowMatchesWAL"};
        case LegacyShadowID::MatchesNeither:
            return std::string{"ShadowMatchesNeither"};
        }
        return std::string{};
    });

// An ABORT record only ever follows its own COMMIT, with no CHECKPOINT between them. One that
// names no such block is ignored and does not end the WAL: a WAL that ends in a CHECKPOINT whose
// shadow is not applied yet still recovers through that shadow, instead of replaying the records
// before an earlier pinned CHECKPOINT a second time.
TEST_F(CheckpointRetryAfterFailureTest, StrayAbortRecordAfterCheckpointIsIgnored) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 50);
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    checkpoint();
    const auto walPath = StorageUtils::getWALFilePath(databasePath);
    const auto blockBeforeLastCheckpoint = std::filesystem::file_size(walPath);
    insertNodes(50, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();
    const bool enableChecksums = getClientContext(*conn)->getDBConfig()->enableChecksums;
    reader.reset();
    conn.reset();
    database.reset();
    std::ofstream wal{walPath, std::ios::binary | std::ios::app};
    for (const auto start : {uint64_t{1}, static_cast<uint64_t>(blockBeforeLastCheckpoint)}) {
        const auto record = serializeCheckpointRecord(AbortRecord{start});
        wal.write(reinterpret_cast<const char*>(record.data.get()), record.size);
        if (enableChecksums) {
            const auto recordChecksum = checksum(record.data.get(), record.size);
            wal.write(reinterpret_cast<const char*>(&recordChecksum), sizeof(recordChecksum));
        }
    }
    wal.close();
    createDBAndConn();
    checkNodes(100);
}

TEST_F(CheckpointRetryAfterFailureTest, LegacyMainShadowRejectsReplacementDatabase) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* storageManager = StorageManager::Get(*context);
    const auto databaseID = storageManager->getOrInitDatabaseID(*context);
    rewriteCheckpointRecordAsLegacy(*context, StorageUtils::getCheckpointWALFilePath(databasePath));
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath), databaseID);

    const auto replacementPath = databasePath + ".replacement";
    {
        main::Database replacementDatabase{replacementPath, *systemConfig};
        main::Connection replacementConnection{&replacementDatabase};
        ASSERT_TRUE(
            replacementConnection.query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(
            replacementConnection.query("CREATE NODE TABLE replacement(id INT64 PRIMARY KEY);")
                ->isSuccess());
        ASSERT_TRUE(replacementConnection.query("CHECKPOINT;")->isSuccess());
    }
    const auto replacementHeader = readFile(replacementPath);
    ASSERT_GE(replacementHeader.size(), LBUG_PAGE_SIZE);
    storageManager->getDataFH()->getFileInfo()->writeFile(replacementHeader.data(), LBUG_PAGE_SIZE,
        0);
    storageManager->getDataFH()->getFileInfo()->syncFile();

    conn.reset();
    database.reset();
    const auto databaseBeforeRecovery = readFile(databasePath);
    try {
        createDBAndConn();
        FAIL() << "Expected a legacy main shadow to reject a replacement database file.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("Database ID"), std::string::npos) << e.what();
    }
    EXPECT_EQ(readFile(databasePath), databaseBeforeRecovery);
}

TEST_F(CheckpointRetryAfterFailureTest, BundleRejectsForeignMainWALDatabaseID) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    const auto databaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    writeWALHeaderDatabaseID(*context, StorageUtils::getCheckpointWALFilePath(databasePath),
        databaseID, foreignDatabaseID(databaseID), context->getDBConfig()->enableChecksums);
    conn.reset();
    database.reset();
    const auto databaseBeforeRecovery = readFile(databasePath);
    try {
        createDBAndConn();
        FAIL() << "Expected a bundled checkpoint with a foreign WAL to be rejected.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("Database ID"), std::string::npos) << e.what();
        EXPECT_NE(std::string{e.what()}.find("Do not delete"), std::string::npos) << e.what();
    }
    EXPECT_EQ(readFile(databasePath), databaseBeforeRecovery);
}

TEST_F(CheckpointRetryAfterFailureTest, BundleRejectsShadowWithoutCompatibilityGuard) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        StorageManager::Get(*context)->getOrInitDatabaseID(*context));
    conn.reset();
    database.reset();
    const auto databaseBeforeRecovery = readFile(databasePath);
    try {
        createDBAndConn();
        FAIL() << "Expected a bundled checkpoint without its shadow guard to be rejected.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find("compatibility guard"), std::string::npos) << e.what();
    }
    EXPECT_EQ(readFile(databasePath), databaseBeforeRecovery);
}

TEST_F(CheckpointRetryAfterFailureTest, RejectsNewerCheckpointFormatVersion) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    rewriteCheckpointRecord(*context, StorageUtils::getCheckpointWALFilePath(databasePath),
        serializeCheckpointRecord(CheckpointRecord{WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION + 1}));
    conn.reset();
    database.reset();
    const auto databaseBeforeRecovery = readFile(databasePath);
    try {
        createDBAndConn();
        FAIL() << "Expected a newer checkpoint format version to be rejected.";
    } catch (const RuntimeException& e) {
        EXPECT_NE(std::string{e.what()}.find(std::format("unsupported checkpoint format version {}",
                      WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION + 1)),
            std::string::npos)
            << e.what();
    }
    EXPECT_EQ(readFile(databasePath), databaseBeforeRecovery);
}

// A checkpoint bundle persisted by an earlier bundle-format version (e.g. 1) must recover
// through the bundle path, not the pre-bundle legacy path that discards graph shadows.
TEST_F(CheckpointRetryAfterFailureTest, RecoversOlderCheckpointBundleFormatVersion) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    ASSERT_TRUE(conn->query("CREATE GRAPH bundle_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH bundle_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    rewriteCheckpointRecord(*context, StorageUtils::getCheckpointWALFilePath(databasePath),
        serializeCheckpointRecord(CheckpointRecord{1}));
    conn.reset();
    database.reset();
    createDBAndConn();

    checkNodes(100);
    ASSERT_TRUE(conn->query("USE GRAPH bundle_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User {name: 'Alice'}) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

TEST_F(CheckpointRetryAfterFailureTest, BundledShadowUsesCompatibilityGuardAndRecovers) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto shadowPath = StorageUtils::getShadowFilePath(databasePath);
    auto shadowFile = vfs->openFile(shadowPath, FileOpenFlags(FileFlags::READ_ONLY), context);
    ShadowFileHeader shadowHeader;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&shadowHeader), sizeof(shadowHeader), 0);
    const auto databaseHeader = DatabaseHeader::readDatabaseHeader(
        *StorageManager::Get(*context)->getDataFH()->getFileInfo());
    ASSERT_TRUE(databaseHeader.has_value());
    EXPECT_EQ(shadowHeader.databaseID.value, ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value);
    EXPECT_NE(shadowHeader.databaseID.value, databaseHeader->databaseID.value);
    shadowFile.reset();

    createDBAndConn();
    checkNodes(100);
}

TEST_F(CheckpointRetryAfterFailureTest, FinalDuplicateDatabaseHeaderIsValidatedBeforeReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();

    auto* context = getClientContext(*conn);
    auto* storageManager = StorageManager::Get(*context);
    auto* dataFile = storageManager->getDataFH()->getFileInfo();
    const auto databaseBeforeReplay = readFile(databasePath);
    auto corruptHeader = DatabaseHeader::readDatabaseHeader(*dataFile);
    ASSERT_TRUE(corruptHeader.has_value());
    corruptHeader->databaseID.value.low ^= 1;

    auto headerWriter = std::make_shared<BufferWriter>(LBUG_PAGE_SIZE);
    Serializer headerSerializer{headerWriter};
    corruptHeader->serialize(headerSerializer);
    ASSERT_LE(headerWriter->getSize(), LBUG_PAGE_SIZE);
    std::vector<uint8_t> corruptHeaderPage(LBUG_PAGE_SIZE);
    std::memcpy(corruptHeaderPage.data(), headerWriter->getBlobData(), headerWriter->getSize());

    auto* vfs = VirtualFileSystem::GetUnsafe(*context);
    const auto shadowPath = StorageUtils::getShadowFilePath(databasePath);
    auto shadowFile =
        vfs->openFile(shadowPath, FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), context);
    ShadowFileHeader shadowHeader;
    shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&shadowHeader), sizeof(shadowHeader), 0);
    ASSERT_GT(shadowHeader.numShadowPages, 0);
    const auto oldRecordsOffset =
        (static_cast<uint64_t>(shadowHeader.numShadowPages) + 1) * LBUG_PAGE_SIZE;
    const auto oldRecordsSize = shadowFile->getFileSize() - oldRecordsOffset;
    auto oldRecords = std::make_unique<uint8_t[]>(oldRecordsSize);
    shadowFile->readFromFile(oldRecords.get(), oldRecordsSize, oldRecordsOffset);
    Deserializer recordDeserializer{
        std::make_unique<BufferReader>(oldRecords.get(), oldRecordsSize)};
    std::vector<ShadowPageRecord> records;
    recordDeserializer.deserializeVector(records);
    const auto pageZeroRecord =
        std::find_if(records.rbegin(), records.rend(), [](const auto& record) {
            return record.originalPageIdx == StorageConstants::DB_HEADER_PAGE_IDX;
        });
    ASSERT_NE(pageZeroRecord, records.rend());
    records.push_back({pageZeroRecord->originalFileIdx, StorageConstants::DB_HEADER_PAGE_IDX});

    auto recordsWriter = std::make_shared<BufferWriter>();
    Serializer recordsSerializer{recordsWriter};
    recordsSerializer.serializeVector(records);
    shadowFile->writeFile(corruptHeaderPage.data(), corruptHeaderPage.size(), oldRecordsOffset);
    const auto newRecordsOffset = oldRecordsOffset + LBUG_PAGE_SIZE;
    shadowFile->writeFile(recordsWriter->getBlobData(), recordsWriter->getSize(), newRecordsOffset);
    shadowFile->truncate(newRecordsOffset + recordsWriter->getSize());
    shadowHeader.numShadowPages++;
    shadowFile->writeFile(reinterpret_cast<const uint8_t*>(&shadowHeader), sizeof(shadowHeader), 0);
    shadowFile->syncFile();
    shadowFile.reset();

    EXPECT_THROW(ShadowFile::replayShadowPageRecordsForStorageManager(*context, *storageManager,
                     ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID),
        RuntimeException);
    EXPECT_EQ(readFile(databasePath), databaseBeforeReplay);
}

struct GraphCheckpointRecoveryParam {
    bool walRotated;
    bool graphShadowAlreadyApplied;
    bool legacySelectedGraphID;
};

class GraphCheckpointRecoveryTest
    : public FlakyCheckpointerTest,
      public ::testing::WithParamInterface<GraphCheckpointRecoveryParam> {};

TEST_P(GraphCheckpointRecoveryTest, MainMarkerRecoversGraphShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    if (GetParam().legacySelectedGraphID) {
        ASSERT_TRUE(conn->query("CREATE GRAPH selector_graph ANY;")->isSuccess());
    }
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());
    if (GetParam().legacySelectedGraphID) {
        ASSERT_TRUE(conn->query("USE GRAPH selector_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:Selector {name: 'Bob'});")->isSuccess());
    }
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    auto* context = getClientContext(*conn);
    if (!GetParam().walRotated) {
        WAL::Get(*context)->reset();
    }
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    auto result = conn->query("CHECKPOINT;");
    ASSERT_FALSE(result->isSuccess());
    ASSERT_NE(result->getErrorMessage().find("before graph shadow apply"), std::string::npos);
    auto rejectedWrite = conn->query("CREATE (:main_test {id: 2});");
    ASSERT_FALSE(rejectedWrite->isSuccess());
    ASSERT_NE(rejectedWrite->getErrorMessage().find("panic state"), std::string::npos);

    const auto mainWALPath = GetParam().walRotated ?
                                 StorageUtils::getCheckpointWALFilePath(databasePath) :
                                 StorageUtils::getWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_TRUE(std::filesystem::exists(mainWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    if (GetParam().legacySelectedGraphID) {
        rewriteCheckpointRecordAsLegacy(*context, mainWALPath);
        const auto selectedDatabaseID = main::DatabaseManager::Get(*context)
                                            ->getGraphCatalog("selector_graph")
                                            ->getStorageManager()
                                            ->getOrInitDatabaseID(*context);
        graphStorageManager->getWAL().reset();
        ASSERT_TRUE(conn->query("USE GRAPH selector_graph;")->isSuccess());
        graphStorageManager->getWAL().logAndFlushCheckpoint(context);
        const auto graphWALPath =
            StorageUtils::getWALFilePath(graphStorageManager->getDatabasePath());
        rewriteCheckpointRecordAsLegacy(*context, graphWALPath,
            false /* enableChecksumsOverride */);
        writeWALHeaderDatabaseID(*context, graphWALPath,
            graphStorageManager->getOrInitDatabaseID(*context), selectedDatabaseID,
            false /* enableChecksums */);
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        const auto selectorGraphPath = StorageUtils::getGraphPath(databasePath, "selector_graph");
        for (const auto& path : {StorageUtils::getShadowFilePath(databasePath), graphShadowPath,
                 StorageUtils::getShadowFilePath(selectorGraphPath)}) {
            writeShadowDatabaseID(*context, path, selectedDatabaseID);
        }
    }
    if (GetParam().graphShadowAlreadyApplied) {
        ShadowFile::replayShadowPageRecordsForStorageManager(*context, *graphStorageManager,
            ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID);
        ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    }

    createDBAndConn();
    result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    if (GetParam().legacySelectedGraphID) {
        ASSERT_TRUE(conn->query("USE GRAPH selector_graph;")->isSuccess());
        result = conn->query("MATCH (n:Selector) RETURN COUNT(n);");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 0);
        ASSERT_FALSE(std::filesystem::exists(StorageUtils::getShadowFilePath(
            StorageUtils::getGraphPath(databasePath, "selector_graph"))));
    }
    ASSERT_FALSE(std::filesystem::exists(mainWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphShadowPath));
}

TEST_F(FlakyCheckpointerTest, LegacyGraphShadowRejectsReplacementBaseBeforeReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH selector_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    auto* context = getClientContext(*conn);
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());

    const auto mainWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    rewriteCheckpointRecordAsLegacy(*context, mainWALPath);
    const auto selectedDatabaseID = main::DatabaseManager::Get(*context)
                                        ->getGraphCatalog("selector_graph")
                                        ->getStorageManager()
                                        ->getOrInitDatabaseID(*context);
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        selectedDatabaseID);
    writeShadowDatabaseID(*context, graphShadowPath, selectedDatabaseID);

    const auto replacementPath = databasePath + ".replacement";
    {
        main::Database replacementDatabase{replacementPath, *systemConfig};
        main::Connection replacementConnection{&replacementDatabase};
        ASSERT_TRUE(
            replacementConnection.query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(replacementConnection.query("CALL auto_checkpoint=false;")->isSuccess());
        ASSERT_TRUE(
            replacementConnection.query("CREATE NODE TABLE replacement(id INT64 PRIMARY KEY);")
                ->isSuccess());
        ASSERT_TRUE(replacementConnection.query("CHECKPOINT;")->isSuccess());
    }
    const auto replacementHeader = readFile(replacementPath);
    ASSERT_GE(replacementHeader.size(), LBUG_PAGE_SIZE);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    graphStorageManager->getWAL().reset();
    std::filesystem::remove(StorageUtils::getCheckpointWALFilePath(graphPath));
    graphStorageManager->getWAL().logAndFlushCheckpoint(context);
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    rewriteCheckpointRecordAsLegacy(*context, graphWALPath, false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*context, graphWALPath,
        graphStorageManager->getOrInitDatabaseID(*context), selectedDatabaseID,
        false /* enableChecksums */);
    graphStorageManager->getDataFH()->getFileInfo()->writeFile(replacementHeader.data(),
        LBUG_PAGE_SIZE, 0);
    graphStorageManager->getDataFH()->getFileInfo()->syncFile();

    conn.reset();
    database.reset();
    const auto graphBeforeRecovery = readFile(graphPath);
    try {
        createDBAndConn();
        FAIL() << "Expected legacy graph shadow to reject a replacement graph file.";
    } catch (const RuntimeException& e) {
        const std::string message = TestHelper::normalizeForFind(e.what());
        EXPECT_NE(message.find("Database ID"), std::string::npos) << message;
        EXPECT_NE(message.find(TestHelper::normalizeForFind(graphShadowPath)), std::string::npos)
            << message;
    }
    EXPECT_EQ(readFile(graphPath), graphBeforeRecovery);
}

static void writeShadowPageZeroDatabaseID(main::ClientContext& context,
    const std::string& shadowPath, uuid databaseID) {
    auto fileInfo = VirtualFileSystem::GetUnsafe(context)->openFile(shadowPath,
        FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE), &context);
    ShadowFileHeader header;
    fileInfo->readFromFile(reinterpret_cast<uint8_t*>(&header), sizeof(header), 0);
    const auto recordsOffset = (static_cast<uint64_t>(header.numShadowPages) + 1) * LBUG_PAGE_SIZE;
    const auto recordsSize = fileInfo->getFileSize() - recordsOffset;
    auto recordsData = std::make_unique<uint8_t[]>(recordsSize);
    fileInfo->readFromFile(recordsData.get(), recordsSize, recordsOffset);
    Deserializer recordsDeserializer{
        std::make_unique<BufferReader>(recordsData.get(), recordsSize)};
    std::vector<ShadowPageRecord> records;
    recordsDeserializer.deserializeVector(records);
    const auto headerRecord =
        std::find_if(records.rbegin(), records.rend(), [](const auto& record) {
            return record.originalPageIdx == StorageConstants::DB_HEADER_PAGE_IDX;
        });
    if (headerRecord == records.rend()) {
        throw RuntimeException("Shadow file has no database header page.");
    }
    const auto shadowPageOffset =
        (records.size() - static_cast<size_t>(std::distance(records.rbegin(), headerRecord))) *
        LBUG_PAGE_SIZE;
    std::vector<uint8_t> page(LBUG_PAGE_SIZE);
    fileInfo->readFromFile(page.data(), page.size(), shadowPageOffset);
    Deserializer headerDeserializer{std::make_unique<BufferReader>(page.data(), page.size())};
    auto databaseHeader = DatabaseHeader::deserialize(headerDeserializer);
    databaseHeader.databaseID = databaseID;
    auto headerWriter = std::make_shared<BufferWriter>(LBUG_PAGE_SIZE);
    Serializer headerSerializer{headerWriter};
    databaseHeader.serialize(headerSerializer);
    std::fill(page.begin(), page.end(), 0);
    std::memcpy(page.data(), headerWriter->getBlobData(), headerWriter->getSize());
    fileInfo->writeFile(page.data(), page.size(), shadowPageOffset);
    fileInfo->syncFile();
}

enum class LegacyGraphShadowArtifact : uint8_t {
    MainStamped,
    ReplacementGraphBase,
    ForeignPageZero,
    UncommittedBundle
};

class LegacyGraphMarkerAfterMainCheckpointTest
    : public FlakyCheckpointerTest,
      public ::testing::WithParamInterface<LegacyGraphShadowArtifact> {};

TEST_P(LegacyGraphMarkerAfterMainCheckpointTest, ValidatesGraphShadowByPageZero) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto artifact = GetParam();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());

    auto* context = getClientContext(*conn);
    WAL::Get(*context)->reset();
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());

    const auto mainWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto mainShadowPath = StorageUtils::getShadowFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_TRUE(std::filesystem::exists(mainWALPath));
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphDatabaseID = graphStorageManager->getOrInitDatabaseID(*context);
    graphStorageManager->getWAL().reset();
    graphStorageManager->getWAL().logAndFlushCheckpoint(context);
    rewriteCheckpointRecordAsLegacy(*context, graphWALPath, false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*context, graphWALPath, graphDatabaseID, mainDatabaseID,
        false /* enableChecksums */);
    switch (artifact) {
    case LegacyGraphShadowArtifact::MainStamped:
        writeShadowDatabaseID(*context, graphShadowPath, mainDatabaseID);
        break;
    case LegacyGraphShadowArtifact::ReplacementGraphBase: {
        writeShadowDatabaseID(*context, graphShadowPath, mainDatabaseID);
        const auto replacementPath = databasePath + ".replacement";
        {
            main::Database replacementDatabase{replacementPath, *systemConfig};
            main::Connection replacementConnection{&replacementDatabase};
            ASSERT_TRUE(
                replacementConnection.query("CALL force_checkpoint_on_close=false;")->isSuccess());
            ASSERT_TRUE(
                replacementConnection.query("CREATE NODE TABLE replacement(id INT64 PRIMARY KEY);")
                    ->isSuccess());
            ASSERT_TRUE(replacementConnection.query("CHECKPOINT;")->isSuccess());
        }
        const auto replacementHeader = readFile(replacementPath);
        ASSERT_GE(replacementHeader.size(), LBUG_PAGE_SIZE);
        graphStorageManager->getDataFH()->getFileInfo()->writeFile(replacementHeader.data(),
            LBUG_PAGE_SIZE, 0);
        graphStorageManager->getDataFH()->getFileInfo()->syncFile();
    } break;
    case LegacyGraphShadowArtifact::ForeignPageZero:
        writeShadowDatabaseID(*context, graphShadowPath, graphDatabaseID);
        writeShadowPageZeroDatabaseID(*context, graphShadowPath,
            foreignDatabaseID(graphDatabaseID));
        break;
    case LegacyGraphShadowArtifact::UncommittedBundle:
        break;
    }
    conn.reset();
    database.reset();
    std::filesystem::resize_file(mainWALPath, 0);
    ASSERT_TRUE(std::filesystem::remove(mainShadowPath));

    if (artifact != LegacyGraphShadowArtifact::MainStamped) {
        const auto graphBeforeRecovery = readFile(graphPath);
        try {
            createDBAndConn();
            FAIL() << "Expected the legacy graph shadow to be rejected.";
        } catch (const RuntimeException& e) {
            const std::string message = TestHelper::normalizeForFind(e.what());
            const auto expectedPath = TestHelper::normalizeForFind(graphShadowPath);
            EXPECT_NE(message.find(expectedPath), std::string::npos) << message;
            if (artifact == LegacyGraphShadowArtifact::UncommittedBundle) {
                EXPECT_NE(message.find("never committed"), std::string::npos) << message;
            } else {
                EXPECT_NE(message.find("Database ID"), std::string::npos) << message;
            }
        }
        EXPECT_EQ(readFile(graphPath), graphBeforeRecovery);
        return;
    }
    createDBAndConn();
    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_FALSE(std::filesystem::exists(graphWALPath));
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
}

INSTANTIATE_TEST_SUITE_P(Artifact, LegacyGraphMarkerAfterMainCheckpointTest,
    ::testing::Values(LegacyGraphShadowArtifact::MainStamped,
        LegacyGraphShadowArtifact::ReplacementGraphBase, LegacyGraphShadowArtifact::ForeignPageZero,
        LegacyGraphShadowArtifact::UncommittedBundle),
    [](const ::testing::TestParamInfo<LegacyGraphShadowArtifact>& info) {
        switch (info.param) {
        case LegacyGraphShadowArtifact::MainStamped:
            return std::string{"MainStamped"};
        case LegacyGraphShadowArtifact::ReplacementGraphBase:
            return std::string{"ReplacementGraphBase"};
        case LegacyGraphShadowArtifact::ForeignPageZero:
            return std::string{"ForeignPageZero"};
        case LegacyGraphShadowArtifact::UncommittedBundle:
            return std::string{"UncommittedBundle"};
        }
        return std::string{};
    });

struct LegacyGraphMarkerRecoveryFixture {
    void setUp(main::Connection* connection) {
        ASSERT_TRUE(connection->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(connection->query("CALL auto_checkpoint=false;")->isSuccess());
        ASSERT_TRUE(
            connection->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(connection->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
        ASSERT_TRUE(connection->query("USE GRAPH recovery_graph;")->isSuccess());
        ASSERT_TRUE(connection->query("CREATE (:User {name: 'Alice'});")->isSuccess());
        ASSERT_TRUE(connection->query("USE GRAPH main;")->isSuccess());
        ASSERT_TRUE(connection->query("CREATE (:main_test {id: 1});")->isSuccess());
        ASSERT_TRUE(connection->query("CHECKPOINT;")->isSuccess());
    }
};

TEST_F(FlakyCheckpointerTest, RecoversLegacyFrozenGraphMarkerWithActiveWALCommits) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    // Current builds log graph-table commits to the main WAL, so a graph WAL holding real
    // commit records can only be produced by opening the graph data file as a standalone
    // database. The standalone session commits Carol and then fails its checkpoint after the
    // shadow is flushed but before the marker is logged, so Carol's pages live only in the
    // shadow; the later legacy marker subsumes her frozen-WAL records, so recovery replays
    // only the active WAL on top of the shadow. Carol is therefore recoverable only by
    // replaying the shadow, which distinguishes shadow replay from shadow skip, while Bob's
    // active-WAL commit must still be replayed on top. A standalone session has no default
    // graph, so the ANY-graph insert rewrite does not fire there and the committed rows are
    // written with null label/data columns (the serial ids are still assigned and logged), so
    // the replayed rows are asserted by id.
    auto* context = getClientContext(*conn);
    const auto mainWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto mainShadowPath = StorageUtils::getShadowFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_FALSE(std::filesystem::exists(mainWALPath));
    ASSERT_FALSE(std::filesystem::exists(mainShadowPath));
    ASSERT_FALSE(std::filesystem::exists(graphWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphCheckpointWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphShadowPath));
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphDatabaseID = graphStorageManager->getOrInitDatabaseID(*context);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    graphConfig.enableChecksums = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Carol'});")->isSuccess());
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnLoggingCheckpoint>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    // The failed checkpoint undid its WAL rotation, so Carol's commit is back in the active
    // WAL and the frozen WAL is gone.
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphCheckpointWALPath));

    auto& graphWAL = graphDatabase->getStorageManager()->getWAL();
    graphWAL.logAndFlushCheckpoint(graphContext);
    rewriteCheckpointRecordAsLegacy(*graphContext, graphWALPath,
        false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*graphContext, graphWALPath, graphDatabaseID, mainDatabaseID,
        false /* enableChecksums */);
    writeShadowDatabaseID(*graphContext, graphShadowPath, mainDatabaseID);
    std::filesystem::rename(graphWALPath, graphCheckpointWALPath);
    graphWAL.reset();

    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));

    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:User {name: 'Alice'}) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n) WHERE n.id = 1 RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1)
        << "Carol is recoverable only by replaying the interrupted checkpoint's shadow.";
    result = conn->query("MATCH (n) WHERE n.id = 2 RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1)
        << "Bob's active-WAL commit must be replayed on top of the recovered shadow state.";
    result = conn->query("MATCH (n) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 3);
    EXPECT_FALSE(std::filesystem::exists(graphCheckpointWALPath));
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
}

// Graph commits go to the main WAL, so only a standalone session on the graph's file leaves commits
// in a graph WAL. The ABORT stands in for a failed publish's, behind a later commit, which another
// writer can put there. The rows are asserted by id: a standalone session leaves their label and
// data columns null.
TEST_F(FlakyCheckpointerTest, AbortRecordSkipsTheTransactionInAGraphWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    graphConfig.enableChecksums = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Carol'});")->isSuccess());
    const auto abortedStart = std::filesystem::file_size(graphWALPath);
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Dave'});")->isSuccess());
    graphConnection.reset();
    graphDatabase.reset();
    const auto abortRecord = serializeCheckpointRecord(AbortRecord{abortedStart});
    std::ofstream{graphWALPath, std::ios::binary | std::ios::app}.write(
        reinterpret_cast<const char*>(abortRecord.data.get()), abortRecord.size);

    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    const auto count = [&](const std::string& statement) {
        auto result = conn->query(statement);
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->isSuccess() ? result->getNext()->getValue(0)->getValue<int64_t>() : -1;
    };
    EXPECT_EQ(count("MATCH (n) RETURN COUNT(n);"), 3);
    EXPECT_EQ(count("MATCH (n) WHERE n.id = 2 RETURN COUNT(n);"), 0);
    EXPECT_EQ(count("MATCH (n) WHERE n.id = 3 RETURN COUNT(n);"), 1);
}

TEST_F(FlakyCheckpointerTest, RejectsActiveGraphMarkerWithNonCheckpointFrozenWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    auto* context = getClientContext(*conn);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphDatabaseID = graphStorageManager->getOrInitDatabaseID(*context);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    graphConfig.enableChecksums = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnLoggingCheckpoint>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));

    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    std::filesystem::copy_file(graphWALPath, graphCheckpointWALPath);
    auto& graphWAL = graphDatabase->getStorageManager()->getWAL();
    graphWAL.reset();
    graphWAL.logAndFlushCheckpoint(graphContext);
    rewriteCheckpointRecordAsLegacy(*graphContext, graphWALPath,
        false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*graphContext, graphWALPath, graphDatabaseID, mainDatabaseID,
        false /* enableChecksums */);
    writeShadowDatabaseID(*graphContext, graphShadowPath, mainDatabaseID);

    graphConnection.reset();
    graphDatabase.reset();

    try {
        createDBAndConn();
        FAIL() << "Expected an active-WAL graph checkpoint marker to conflict with a "
                  "non-checkpoint frozen graph WAL.";
    } catch (const RuntimeException& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("an active-WAL checkpoint marker conflicts with a non-checkpoint "
                               "frozen WAL"),
            std::string::npos)
            << message;
    }
    EXPECT_TRUE(std::filesystem::exists(graphWALPath));
    EXPECT_TRUE(std::filesystem::exists(graphCheckpointWALPath));
}

TEST_F(FlakyCheckpointerTest, RecoversInterruptedStandaloneGraphBundleCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    // A standalone session that has already committed an insert rotates the graph WAL at its
    // next checkpoint and appends a version 1 CHECKPOINT record to the frozen WAL. A crash
    // after that record is durable — with the graph shadow flushed but not yet applied —
    // leaves the checkpoint's committed pages only in the shadow, so the parent reopen must
    // accept the bundle-format marker and replay the sentinel-stamped shadow. The graph WAL
    // keeps the standalone session's own checksum setting, so recovery must take the checksum
    // flag from the WAL header; this test runs with the harness's default checksums enabled.
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    // A standalone session has no default graph, so the ANY-graph insert rewrite does not
    // fire there and the committed row is written with null label/data columns (the serial
    // id is still assigned). The row is therefore asserted by its id after recovery.
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnApplyingShadow>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    ASSERT_TRUE(std::filesystem::exists(graphCheckpointWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));

    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User {name: 'Alice'}) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n) WHERE n.id = 1 RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1)
        << "Bob is recoverable only by applying the interrupted checkpoint's shadow.";
    result = conn->query("MATCH (n) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_FALSE(std::filesystem::exists(graphWALPath));
    EXPECT_FALSE(std::filesystem::exists(graphCheckpointWALPath));
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
}

TEST_F(FlakyCheckpointerTest, BundleRejectsForeignGraphCheckpointWALDatabaseID) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    // RecoversInterruptedStandaloneGraphBundleCheckpoint is the positive row: the parent
    // reopen recovers a standalone session's interrupted bundle checkpoint. Here the same
    // bundle's graph WAL header is rewritten to the parent's database ID. A version 1 marker
    // must still be checked against the graph data file's identity, so the reopen is
    // rejected before the sentinel-stamped shadow is applied and every recovery artifact is
    // left untouched.
    auto* context = getClientContext(*conn);
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphDatabaseID = graphStorageManager->getOrInitDatabaseID(*context);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnApplyingShadow>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    ASSERT_TRUE(std::filesystem::exists(graphCheckpointWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));

    writeWALHeaderDatabaseID(*graphContext, graphCheckpointWALPath, graphDatabaseID, mainDatabaseID,
        graphContext->getDBConfig()->enableChecksums);

    graphConnection.reset();
    graphDatabase.reset();

    const auto graphDataBefore = readFile(graphPath);
    const auto graphCheckpointWALBefore = readFile(graphCheckpointWALPath);
    const auto graphShadowBefore = readFile(graphShadowPath);
    try {
        createDBAndConn();
        FAIL() << "Expected a bundled graph checkpoint with a foreign WAL to be rejected.";
    } catch (const RuntimeException& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("Database ID"), std::string::npos) << message;
        EXPECT_NE(message.find("Do not delete the WAL or shadow files"), std::string::npos)
            << message;
        EXPECT_NE(message.find("Restore the database file they were written for"),
            std::string::npos)
            << message;
    }
    EXPECT_EQ(readFile(graphPath), graphDataBefore);
    EXPECT_EQ(readFile(graphCheckpointWALPath), graphCheckpointWALBefore);
    EXPECT_EQ(readFile(graphShadowPath), graphShadowBefore);
}

TEST_F(FlakyCheckpointerTest, StandaloneGraphOpenPreservesParentOwnedBundle) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    // The parent's bundle checkpoint commits its marker, then crashes before applying the
    // graph shadow. Bob's committed pages then live only in a bundle whose fate only the
    // parent's WAL can decide, so a standalone open of the graph must neither replay that
    // bundle nor discard its shadow: it must refuse and leave every recovery artifact
    // untouched.
    auto* context = getClientContext(*conn);
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*context);

    const auto mainCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_TRUE(std::filesystem::exists(mainCheckpointWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    {
        auto vfs = VirtualFileSystem::GetUnsafe(*context);
        auto shadowFile =
            vfs->openFile(graphShadowPath, FileOpenFlags(FileFlags::READ_ONLY), context);
        ShadowFileHeader shadowHeader;
        shadowFile->readFromFile(reinterpret_cast<uint8_t*>(&shadowHeader), sizeof(shadowHeader),
            0);
        ASSERT_EQ(shadowHeader.databaseID.value, ShadowFile::CHECKPOINT_BUNDLE_DATABASE_ID.value);
        ASSERT_EQ(shadowHeader.ownerDatabaseID.value, mainDatabaseID.value);
    }

    conn.reset();
    database.reset();
    const auto graphDataBefore = readFile(graphPath);
    const auto graphShadowBefore = readFile(graphShadowPath);

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    try {
        auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
        FAIL() << "Expected a standalone open of a graph with a parent-owned pending bundle to "
                  "be refused.";
    } catch (const RuntimeException& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("pending checkpoint bundle owned by another database"),
            std::string::npos)
            << message;
    }
    EXPECT_EQ(readFile(graphPath), graphDataBefore);
    EXPECT_EQ(readFile(graphShadowPath), graphShadowBefore);
    EXPECT_TRUE(std::filesystem::exists(mainCheckpointWALPath));

    createDBAndConn();
    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User {name: 'Bob'}) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1)
        << "Bob is recoverable only through the preserved parent-owned bundle.";
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
}

TEST_F(FlakyCheckpointerTest, RejectsNewerGraphCheckpointFormatVersion) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    // A standalone session's bundle checkpoint is interrupted after its version 1 marker
    // commits. Rewriting that marker to a newer format version must make the parent reopen
    // reject the graph WAL before the graph shadow is applied or removed, leaving every
    // recovery artifact untouched.
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnApplyingShadow>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    ASSERT_TRUE(std::filesystem::exists(graphCheckpointWALPath));
    rewriteCheckpointRecord(*graphContext, graphCheckpointWALPath,
        serializeCheckpointRecord(CheckpointRecord{WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION + 1}));

    graphConnection.reset();
    graphDatabase.reset();

    const auto graphDataBefore = readFile(graphPath);
    const auto graphCheckpointWALBefore = readFile(graphCheckpointWALPath);
    const auto graphShadowBefore = readFile(graphShadowPath);
    try {
        createDBAndConn();
        FAIL() << "Expected a newer graph checkpoint format version to be rejected.";
    } catch (const RuntimeException& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("Cannot recover graph WAL"), std::string::npos) << message;
        EXPECT_NE(message.find(std::format("unsupported checkpoint format version {}",
                      WAL::CHECKPOINT_BUNDLE_FORMAT_VERSION + 1)),
            std::string::npos)
            << message;
    }
    EXPECT_EQ(readFile(graphPath), graphDataBefore);
    EXPECT_EQ(readFile(graphCheckpointWALPath), graphCheckpointWALBefore);
    EXPECT_EQ(readFile(graphShadowPath), graphShadowBefore);
}

TEST_F(FlakyCheckpointerTest, RejectsGraphBundleShadowWithoutCompatibilityGuard) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    LegacyGraphMarkerRecoveryFixture{}.setUp(conn.get());

    // Same interrupted state as RecoversInterruptedStandaloneGraphBundleCheckpoint, except the
    // graph shadow's sentinel is replaced with the graph's real database ID. A version 1
    // checkpoint only commits a sentinel-stamped shadow, so recovery must reject the shadow
    // instead of applying it, and must leave every recovery artifact untouched.
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto* graphContext = getClientContext(*graphConnection);
    ASSERT_TRUE(graphConnection->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<FlakyCheckpointerFailsOnApplyingShadow>(clientContext);
    }).setCheckpointer(*graphContext);
    ASSERT_FALSE(graphConnection->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*graphContext);
    const auto graphDatabaseID =
        graphDatabase->getStorageManager()->getOrInitDatabaseID(*graphContext);
    writeShadowDatabaseID(*graphContext, graphShadowPath, graphDatabaseID);

    graphConnection.reset();
    graphDatabase.reset();

    const auto graphDataBefore = readFile(graphPath);
    const auto graphCheckpointWALBefore = readFile(graphCheckpointWALPath);
    const auto graphShadowBefore = readFile(graphShadowPath);
    try {
        createDBAndConn();
        FAIL() << "Expected a version 1 graph checkpoint whose shadow is not sentinel-stamped "
                  "to be rejected.";
    } catch (const RuntimeException& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("is missing its checkpoint-bundle compatibility guard"),
            std::string::npos)
            << message;
    }
    EXPECT_EQ(readFile(graphPath), graphDataBefore);
    EXPECT_EQ(readFile(graphCheckpointWALPath), graphCheckpointWALBefore);
    EXPECT_EQ(readFile(graphShadowPath), graphShadowBefore);
}

class CheckpointerObservesWALRetirement final : public Checkpointer {
public:
    CheckpointerObservesWALRetirement(main::ClientContext& context, std::function<void()> observe)
        : Checkpointer(context), observe{std::move(observe)} {}

    void beforeWALRetirement(bool) override {
        observe();
        throw RuntimeException("checkpoint interrupted before retiring the main WAL.");
    }

private:
    std::function<void()> observe;
};

TEST_F(FlakyCheckpointerTest, GraphWALRetiresBeforeMainMarker) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    const auto mainCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    std::ofstream(graphWALPath).close();
    std::ofstream(graphCheckpointWALPath).close();

    bool reachedBeforeMainRetirement = false;
    bool graphWALsRetiredFirst = false;
    FlakyCheckpointer([&](main::ClientContext& context) {
        return std::make_unique<CheckpointerObservesWALRetirement>(context, [&] {
            reachedBeforeMainRetirement = true;
            graphWALsRetiredFirst = !std::filesystem::exists(graphWALPath) &&
                                    !std::filesystem::exists(graphCheckpointWALPath) &&
                                    std::filesystem::exists(mainCheckpointWALPath);
        });
    }).setCheckpointer(*getClientContext(*conn));
    const auto checkpointResult = conn->query("CHECKPOINT;");
    ASSERT_FALSE(checkpointResult->isSuccess());
    ASSERT_TRUE(reachedBeforeMainRetirement);
    EXPECT_TRUE(graphWALsRetiredFirst);
    ASSERT_TRUE(std::filesystem::exists(mainCheckpointWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphCheckpointWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));

    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_FALSE(std::filesystem::exists(graphWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphCheckpointWALPath));
    ASSERT_FALSE(std::filesystem::exists(graphShadowPath));
}

class TornGraphWALHeaderTest : public FlakyCheckpointerTest,
                               public ::testing::WithParamInterface<bool> {};

TEST_P(TornGraphWALHeaderTest, FollowsReplayFailureMode) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const bool throwOnWalReplayFailure = GetParam();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    conn.reset();
    database.reset();

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    ASSERT_FALSE(std::filesystem::exists(graphWALPath));
    {
        std::ofstream torn{graphWALPath, std::ios::binary};
        const std::string partialHeader(sizeof(uuid) / 2, '\xAB');
        torn.write(partialHeader.data(), static_cast<std::streamsize>(partialHeader.size()));
    }

    systemConfig->throwOnWalReplayFailure = throwOnWalReplayFailure;
    if (throwOnWalReplayFailure) {
        EXPECT_ANY_THROW(createDBAndConn());
        EXPECT_TRUE(std::filesystem::exists(graphWALPath));
        return;
    }
    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_FALSE(std::filesystem::exists(graphWALPath));
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

INSTANTIATE_TEST_SUITE_P(ReplayFailureMode, TornGraphWALHeaderTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Strict" : "NonStrict"; });

// Graph-table commits are logged to the main WAL. Replaying that WAL must route each record
// through its owning graph's catalog: table IDs are per-catalog, so resolving a graph's row
// against main's catalog misroutes it into a same-ID main table.
TEST_F(FlakyCheckpointerTest, ReplaysGraphOwnedRecordsIntoOwnerCatalog) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH owner_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH owner_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    EXPECT_FALSE(result->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH owner_graph;")->isSuccess());
    result = conn->query("MATCH (n:User {name: 'Alice'}) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);

    ASSERT_TRUE(conn->query("CREATE (:User {id: 2, name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    conn.reset();
    database.reset();
    createDBAndConn();
    ASSERT_TRUE(conn->query("USE GRAPH owner_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

// A manual transaction that inserts into two graphs stages both graphs' local tables in one
// local storage and commits all its records into one WAL. The per-owner local-storage key
// keeps the two inserts distinct at commit, and the per-record owner tags route replay of
// the single WAL into each graph's catalog.
TEST_F(FlakyCheckpointerTest, ReplaysCrossGraphTransactionIntoEachOwnerCatalog) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH left_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH right_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'A'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'B'});")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 2, name: 'C'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 2, name: 'D'});")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User) RETURN n.name ORDER BY n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    std::vector<std::string> names;
    while (result->hasNext()) {
        names.push_back(result->getNext()->getValue(0)->getValue<std::string>());
    }
    ASSERT_EQ(names, (std::vector<std::string>{"A", "C"}));

    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN n.name ORDER BY n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    names.clear();
    while (result->hasNext()) {
        names.push_back(result->getNext()->getValue(0)->getValue<std::string>());
    }
    ASSERT_EQ(names, (std::vector<std::string>{"B", "D"}));
}

// A manual transaction that stages rel inserts for two graphs routes each rel to its own
// graph's rel table at commit, even though both graphs' rel tables share the same table ID.
// The two rels use different directions (left: L3->L4, right: R4->R3) so a swapped owner
// replay is detectable instead of producing an isomorphic end state.
TEST_F(FlakyCheckpointerTest, ReplaysCrossGraphRelTransactionIntoEachOwnerCatalog) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH left_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH right_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE Follows(FROM User TO User);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE Follows(FROM User TO User);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'L3'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 2, name: 'L4'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'R3'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 2, name: 'R4'});")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:User {name: 'L3'}), (b:User {name: 'L4'}) "
                            "CREATE (a)-[:Follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:User {name: 'R4'}), (b:User {name: 'R3'}) "
                            "CREATE (a)-[:Follows]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH left_graph;")->isSuccess());
    auto result = conn->query("MATCH (:User {name: 'L3'})-[:Follows]->(b:User) RETURN b.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "L4");
    ASSERT_FALSE(result->hasNext());
    result = conn->query("MATCH (:User {name: 'L4'})-[:Follows]->(b:User) RETURN COUNT(b);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 0);

    ASSERT_TRUE(conn->query("USE GRAPH right_graph;")->isSuccess());
    result = conn->query("MATCH (:User {name: 'R4'})-[:Follows]->(b:User) RETURN b.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "R3");
    ASSERT_FALSE(result->hasNext());
    result = conn->query("MATCH (:User {name: 'R3'})-[:Follows]->(b:User) RETURN COUNT(b);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

// CREATE GRAPH and the graph's first table and row all commit into the main WAL before any
// checkpoint. Replaying the WAL must rebuild the graph's catalog entry and load the row
// through the freshly created entry.
TEST_F(FlakyCheckpointerTest, ReplaysGraphDDLAndDataInOneWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH ddl_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH ddl_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Person {id: 1, name: 'Alice'});")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH ddl_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:Person {id: 1}) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "Alice");
    result = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    result = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    EXPECT_FALSE(result->isSuccess());
}

// A graph created and used inside one committed transaction also recovers: during replay
// the graph's catalog entry lives in the still-active recovery transaction, so graph
// materialization triggered by the transaction's own tagged records must see it.
TEST_F(FlakyCheckpointerTest, ReplaysGraphCreatedAndUsedInOneTransaction) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH same_txn_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH same_txn_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE User(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {id: 1, name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH same_txn_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User {id: 1}) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "Alice");
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    EXPECT_FALSE(result->isSuccess());
}

// A sequence advance records the owning catalog for a version bump at commit. If the same
// transaction later drops that graph, the catalog is destroyed before commit, and the
// commit's version pass must not touch the destroyed catalog.
TEST_F(FlakyCheckpointerTest, CommitSkipsCatalogDroppedLaterInTransaction) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH seq_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH seq_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH seq_graph;")->isSuccess());
    auto result = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP GRAPH seq_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    result = conn->query("USE GRAPH seq_graph;");
    EXPECT_FALSE(result->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    result = conn->query("MATCH (n:T) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

// Parallel evaluators of nextval share one transaction, so catalog-change recording from
// concurrent threads must be synchronized. Each thread advances the same sequence through
// the active transaction; every advance must survive commit exactly once.
TEST_F(FlakyCheckpointerTest, ConcurrentNextvalRecordsCatalogChangesWithoutRacing) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    auto* context = getClientContext(*conn);
    auto* transaction = Transaction::Get(*context);
    auto* catalog = context->getDatabase()->getCatalog();
    const auto catalogVersion0 = catalog->getVersion();
    auto* sequenceEntry = catalog->getSequenceEntry(transaction, "s", false);
    constexpr auto threadCount = 8;
    constexpr auto callsPerThread = 500;
    std::vector<std::thread> threads;
    for (auto t = 0; t < threadCount; ++t) {
        threads.emplace_back([&] {
            for (auto i = 0; i < callsPerThread; ++i) {
                sequenceEntry->nextKVal(transaction, 1);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    ASSERT_EQ(catalog->getVersion(), catalogVersion0 + 1)
        << "commit must advance the changed catalog's version exactly once";
    auto result = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(),
        threadCount * callsPerThread + 1);
}

// A transaction's catalog-version bump at commit must land on exactly the catalogs it
// changed, regardless of which graph is current when the transaction commits.
TEST_F(FlakyCheckpointerTest, CommitBumpsVersionOnlyOfChangedGraphCatalog) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH version_graph_a ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH version_graph_a;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH version_graph_b ANY;")->isSuccess());
    auto* context = getClientContext(*conn);
    auto* dbManager = main::DatabaseManager::Get(*context);
    const auto mainVersion0 = context->getDatabase()->getCatalog()->getVersion();
    const auto graphAVersion0 = dbManager->getGraphCatalog("version_graph_a")->getVersion();
    const auto graphBVersion0 = dbManager->getGraphCatalog("version_graph_b")->getVersion();
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH version_graph_a;")->isSuccess());
    auto result = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH version_graph_b;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    ASSERT_EQ(dbManager->getGraphCatalog("version_graph_a")->getVersion(), graphAVersion0 + 1)
        << "commit must advance the changed graph's catalog version exactly once";
    ASSERT_EQ(dbManager->getGraphCatalog("version_graph_b")->getVersion(), graphBVersion0);
    ASSERT_EQ(context->getDatabase()->getCatalog()->getVersion(), mainVersion0);
}

// DROP GRAPH reclaims the graph's files immediately, while the owner-tagged records its
// earlier committed transactions logged stay in the main WAL until the next checkpoint.
// Recovery must skip those records instead of failing to reopen the database forever.
TEST_F(FlakyCheckpointerTest, DroppedGraphRecordsDoNotBlockRecovery) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH drop_recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH drop_recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH keep_recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH keep_recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE k;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    for (auto i = 0; i < 3; ++i) {
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH drop_recovery_graph;")->isSuccess());
        auto droppedResult = conn->query("RETURN nextval('s');");
        ASSERT_TRUE(droppedResult->isSuccess()) << droppedResult->getErrorMessage();
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH keep_recovery_graph;")->isSuccess());
        auto keptResult = conn->query("RETURN nextval('k');");
        ASSERT_TRUE(keptResult->isSuccess()) << keptResult->getErrorMessage();
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    }
    ASSERT_TRUE(conn->query("DROP GRAPH drop_recovery_graph;")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH keep_recovery_graph;")->isSuccess());
    auto keptResult = conn->query("RETURN nextval('k');");
    ASSERT_TRUE(keptResult->isSuccess()) << keptResult->getErrorMessage();
    ASSERT_EQ(keptResult->getNext()->getValue(0)->getValue<int64_t>(), 4);
    auto useResult = conn->query("USE GRAPH drop_recovery_graph;");
    EXPECT_FALSE(useResult->isSuccess());
}

// A commit bumping a graph catalog's version must not touch a catalog that a concurrent
// DROP GRAPH on another connection destroys mid-commit. The registry lock serializes
// the commit-time bump against the drop's removal.
TEST_F(FlakyCheckpointerTest, ConcurrentDropGraphDuringCommitKeepsCatalogsAlive) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    main::Connection dropConn(database.get());
    constexpr auto iterations = 100;
    for (auto i = 0; i < iterations; ++i) {
        ASSERT_TRUE(conn->query("CREATE GRAPH race_graph ANY;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH race_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH race_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("RETURN nextval('s');")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        bool dropSucceeded = false;
        std::thread dropper(
            [&] { dropSucceeded = dropConn.query("DROP GRAPH race_graph;")->isSuccess(); });
        auto commitResult = conn->query("COMMIT;");
        dropper.join();
        ASSERT_TRUE(commitResult->isSuccess())
            << "iteration " << i << ": " << commitResult->getErrorMessage();
        ASSERT_TRUE(dropSucceeded) << "iteration " << i;
    }
    auto result = conn->query("RETURN 1;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// A standalone session opened directly on a graph's data file commits into the graph's own
// WAL. Replaying the main WAL hits owner-tagged records for that graph, which must
// materialize only the named graph and defer its WAL replay to the enclosing transaction's
// commit instead of forcing a full catalog load inside the active recovery transaction. The
// standalone session writes catalog-entry DDL only: a node table it creates has a plain
// schema that no longer matches the ANY-graph catalog the records replay into. Its
// UPDATE_SEQUENCE record addresses the sequence by the standalone catalog's ID space, which
// the ANY-graph infrastructure shifts here, so replay must translate it through the entry-ID
// mapping the CREATE record recorded: the standalone session's acknowledged nextval of 1
// must not be handed out twice after the parent reopen.
TEST_F(FlakyCheckpointerTest, StandaloneGraphFileCommitDoesNotWedgeMainWALReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH wedge_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH wedge_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE parent_seq;")->isSuccess());
    auto nextResult = conn->query("RETURN nextval('parent_seq');");
    ASSERT_TRUE(nextResult->isSuccess()) << nextResult->getErrorMessage();
    ASSERT_EQ(nextResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "wedge_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_FALSE(std::filesystem::exists(graphWALPath));

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto tableResult = graphConnection->query("CREATE SEQUENCE carol_seq;");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();
    auto standaloneNextResult = graphConnection->query("RETURN nextval('carol_seq');");
    ASSERT_TRUE(standaloneNextResult->isSuccess()) << standaloneNextResult->getErrorMessage();
    ASSERT_EQ(standaloneNextResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    // DDL results hold empty-schema factorized tables, which must be destroyed while their
    // database is still open.
    tableResult.reset();
    standaloneNextResult.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();

    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH wedge_graph;")->isSuccess());
    nextResult = conn->query("RETURN nextval('parent_seq');");
    ASSERT_TRUE(nextResult->isSuccess()) << nextResult->getErrorMessage();
    ASSERT_EQ(nextResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    nextResult = conn->query("RETURN nextval('carol_seq');");
    ASSERT_TRUE(nextResult->isSuccess()) << nextResult->getErrorMessage();
    ASSERT_EQ(nextResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
}

// A standalone session's graph WAL records entry IDs from that session's catalog, which
// lacks the ANY-graph infrastructure entries the graph materializes with, so raw
// recorded IDs can point at infrastructure entries here. Replay must translate the
// DROP SEQUENCE ID to the entry the standalone CREATE installed; resolving it raw
// drops the graph's infra serial, the following CREATE SEQUENCE record then fails on
// the name collision, and every later open wedges. The nextval results also pin the
// translation: both sequences replay fresh here, so any value other than 1 means a
// replay targeted the wrong entry.
TEST_F(FlakyCheckpointerTest, StandaloneSequenceDropRecreateDoesNotPoisonRecovery) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH wedge_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH wedge_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE parent_seq;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "wedge_graph");
    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl1 = graphConnection->query("CREATE SEQUENCE carol_seq;");
    ASSERT_TRUE(ddl1->isSuccess()) << ddl1->getErrorMessage();
    auto ddl2 = graphConnection->query("DROP SEQUENCE carol_seq;");
    ASSERT_TRUE(ddl2->isSuccess()) << ddl2->getErrorMessage();
    auto ddl3 = graphConnection->query("CREATE SEQUENCE carol_seq;");
    ASSERT_TRUE(ddl3->isSuccess()) << ddl3->getErrorMessage();
    ddl1.reset();
    ddl2.reset();
    ddl3.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH wedge_graph;")->isSuccess());
    auto parentResult = conn->query("RETURN nextval('parent_seq');");
    ASSERT_TRUE(parentResult->isSuccess()) << parentResult->getErrorMessage();
    ASSERT_EQ(parentResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto carolResult = conn->query("RETURN nextval('carol_seq');");
    ASSERT_TRUE(carolResult->isSuccess()) << carolResult->getErrorMessage();
    ASSERT_EQ(carolResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// A standalone session's CREATE NODE TABLE with a SERIAL column creates the column's
// sequence implicitly, and implicit sequence creates are deliberately not WAL-logged,
// so replay has no create record from which to translate the recorded sequence entry
// ID. The graph materializes the ANY-graph infrastructure before replaying the
// standalone WAL, shifting entry IDs, so the raw-ID fallback advances an infrastructure
// sequence instead: the table's own serial stays unadvanced, the next generated id
// repeats the committed id, and the insert fails on the duplicate primary key. The
// UPDATE_SEQUENCE record's name field resolves the sequence across the shift.
TEST_F(FlakyCheckpointerTest, StandaloneSerialTableSurvivesParentReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH serial_graph ANY;")->isSuccess());
    conn.reset();
    database.reset();

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "serial_graph");
    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto tableResult =
        graphConnection->query("CREATE NODE TABLE P(id SERIAL, name STRING, PRIMARY KEY(id));");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();
    auto insertResult = graphConnection->query("CREATE (:P {name: 'a'});");
    ASSERT_TRUE(insertResult->isSuccess()) << insertResult->getErrorMessage();
    tableResult.reset();
    insertResult.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH serial_graph;")->isSuccess());
    insertResult = conn->query("CREATE (:P {name: 'b'});");
    ASSERT_TRUE(insertResult->isSuccess()) << insertResult->getErrorMessage();
    auto idsResult = conn->query("MATCH (p:P) RETURN p.id ORDER BY p.id;");
    ASSERT_TRUE(idsResult->isSuccess()) << idsResult->getErrorMessage();
    ASSERT_TRUE(idsResult->hasNext());
    ASSERT_EQ(idsResult->getNext()->getValue(0)->getValue<int64_t>(), 0);
    ASSERT_TRUE(idsResult->hasNext());
    ASSERT_EQ(idsResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_FALSE(idsResult->hasNext());
}

// A pre-named-format binary logged sequence advances as UPDATE_SEQUENCE records carrying no
// sequence name, so replay must resolve their recorded entry ID through the create-replay ID
// map. The crafted transaction appended below reproduces the shift that map exists for: its
// CREATE record claims the entry ID of the table's SERIAL-column sequence (implicit serials
// have no create record, so replay cannot re-derive their IDs), and replay assigns the new
// sequence the next ID. Reading the recorded ID raw would advance the serial instead; the
// translated path must advance the crafted sequence and leave the serial untouched.
TEST_F(FlakyCheckpointerTest, LegacyUpdateSequenceReplayResolvesRecordedEntryID) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    auto tableResult = conn->query("CREATE NODE TABLE T(id SERIAL, name STRING, PRIMARY KEY(id));");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();
    tableResult.reset();

    auto& context = *conn->getClientContext();
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    const auto recordedSequenceID =
        catalog::Catalog::Get(context)
            ->getSequenceEntry(transaction::Transaction::Get(context), "T_id_serial")
            ->getOID();
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer;
        if (systemConfig->enableChecksums) {
            writer = std::make_shared<ChecksumWriter>(inMemWriter, *memoryManager);
        } else {
            writer = inMemWriter;
        }
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        {
            binder::BoundCreateSequenceInfo sequenceInfo("s", 1 /* startWith */, 1 /* increment */,
                1 /* minValue */, std::numeric_limits<int64_t>::max(), false /* cycle */,
                ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
            catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
            sequenceEntry.setOID(recordedSequenceID);
            CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
            appendRecord(createRecord);
        }
        appendRecord(UpdateSequenceRecord{recordedSequenceID, 42});
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    conn.reset();
    database.reset();

    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto serialResult = conn->query("RETURN nextval('T_id_serial');");
    ASSERT_TRUE(serialResult->isSuccess()) << serialResult->getErrorMessage();
    ASSERT_EQ(serialResult->getNext()->getValue(0)->getValue<int64_t>(), 0);
    auto sequenceResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(sequenceResult->isSuccess()) << sequenceResult->getErrorMessage();
    ASSERT_EQ(sequenceResult->getNext()->getValue(0)->getValue<int64_t>(), 43);
}

// The committed sentinel appended after the frame under test. A scanner that accepts
// the preceding frame reaches this commit and replays the sequence it creates; a
// scanner that rejects the frame truncates recovery before it and the sequence stays
// absent.
static BinaryData craftPostFrameSentinelWAL(main::ClientContext& context) {
    auto* memoryManager = MemoryManager::Get(context);
    auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
    std::shared_ptr<Writer> writer = inMemWriter;
    Serializer serializer{writer};
    const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
        writer->onObjectBegin();
        WALRecord::serializeWithLength(serializer, record);
        writer->onObjectEnd();
    };
    appendRecord(BeginTransactionRecord{});
    {
        binder::BoundCreateSequenceInfo sequenceInfo("post_torn", 1 /* startWith */,
            1 /* increment */, 1 /* minValue */, std::numeric_limits<int64_t>::max(),
            false /* cycle */, ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
        catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
        sequenceEntry.setOID(101);
        CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
        appendRecord(createRecord);
    }
    appendRecord(CommitRecord{});
    auto bufferWriter = std::make_shared<BufferWriter>();
    inMemWriter->flush(*bufferWriter);
    return bufferWriter->getData();
}

// The owner trailer's declared length must stay inside the record's WAL frame. A torn
// trailer whose length field overruns the frame used to zero-fill the name silently, so
// the record replayed into whichever catalog the garbage name selected. The strict
// length check must reject the record so the scan truncates at the last committed
// record instead. Checksummed WALs reject any physical tear at the checksum layer
// before this check can fire, so this exercises the checksum-less configuration.
TEST_F(FlakyCheckpointerTest, TornOwnerTrailerOverrunTruncatesAtLastCommit) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    // A committed record leaves a WAL file with a database-ID header to append to.
    auto tableResult = conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();

    auto& context = *conn->getClientContext();
    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        {
            binder::BoundCreateSequenceInfo sequenceInfo("s", 1 /* startWith */, 1 /* increment */,
                1 /* minValue */, std::numeric_limits<int64_t>::max(), false /* cycle */,
                ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
            catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
            sequenceEntry.setOID(100);
            CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
            appendRecord(createRecord);
        }
        appendRecord(CommitRecord{});
        UpdateSequenceRecord tornRecord{100, 43};
        tornRecord.ownerCatalogName = "ABCD";
        appendRecord(tornRecord);
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    // The trailer's 8-byte length field sits directly before the 4-byte name.
    std::memset(craftedWAL.data.get() + craftedWAL.size - 12, 0xFF, 8);
    auto sentinelWAL = craftPostFrameSentinelWAL(context);

    conn.reset();
    database.reset();
    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.write(reinterpret_cast<const char*>(sentinelWAL.data.get()),
        static_cast<std::streamsize>(sentinelWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto sequenceResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(sequenceResult->isSuccess()) << sequenceResult->getErrorMessage();
    ASSERT_EQ(sequenceResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // The scan must stop at the torn frame: the committed sentinel behind it never
    // replays, so the sequence it creates stays absent.
    auto sentinelResult = conn->query("RETURN nextval('post_torn');");
    EXPECT_FALSE(sentinelResult->isSuccess()) << sentinelResult->getErrorMessage();
}

// A frame that still has bytes left after a fully decoded owner trailer is torn the
// same way: the old reader skipped the leftovers, so a record could carry a valid
// name plus trailing garbage and still replay. The trailer must consume the frame
// exactly or the record is rejected.
TEST_F(FlakyCheckpointerTest, TornOwnerTrailerTrailingBytesTruncatesAtLastCommit) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    // A committed record leaves a WAL file with a database-ID header to append to.
    auto tableResult = conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();

    auto& context = *conn->getClientContext();
    BinaryData goodWAL, tornWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        {
            binder::BoundCreateSequenceInfo sequenceInfo("s", 1 /* startWith */, 1 /* increment */,
                1 /* minValue */, std::numeric_limits<int64_t>::max(), false /* cycle */,
                ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
            catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
            sequenceEntry.setOID(100);
            CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
            appendRecord(createRecord);
        }
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        goodWAL = bufferWriter->getData();
    }
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        writer->onObjectBegin();
        UpdateSequenceRecord tornRecord{100, 43};
        tornRecord.ownerCatalogName = "ABCD";
        WALRecord::serializeWithLength(serializer, tornRecord);
        writer->onObjectEnd();
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        tornWAL = bufferWriter->getData();
    }
    // Grow the torn record's frame by 8 so it covers 8 bytes of trailing garbage
    // written after the (empty) trailer.
    uint64_t frameLength = 0;
    std::memcpy(&frameLength, tornWAL.data.get(), sizeof(frameLength));
    frameLength += 8;
    std::memcpy(tornWAL.data.get(), &frameLength, sizeof(frameLength));
    auto sentinelWAL = craftPostFrameSentinelWAL(context);

    conn.reset();
    database.reset();
    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(goodWAL.data.get()),
        static_cast<std::streamsize>(goodWAL.size));
    walFile.write(reinterpret_cast<const char*>(tornWAL.data.get()),
        static_cast<std::streamsize>(tornWAL.size));
    const uint8_t trailing[8] = {0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE};
    walFile.write(reinterpret_cast<const char*>(trailing), sizeof(trailing));
    walFile.write(reinterpret_cast<const char*>(sentinelWAL.data.get()),
        static_cast<std::streamsize>(sentinelWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto sequenceResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(sequenceResult->isSuccess()) << sequenceResult->getErrorMessage();
    ASSERT_EQ(sequenceResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // The scan must stop at the torn frame: the committed sentinel behind it never
    // replays, so the sequence it creates stays absent.
    auto sentinelResult = conn->query("RETURN nextval('post_torn');");
    EXPECT_FALSE(sentinelResult->isSuccess()) << sentinelResult->getErrorMessage();
}

// A zero byte inside a decoded owner name is the signature of a payload torn from
// zeroed file blocks: real catalog names are identifiers and never contain NUL. The
// strict decode must reject such a record rather than route it to a bogus owner.
TEST_F(FlakyCheckpointerTest, TornOwnerTrailerNullByteTruncatesAtLastCommit) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    // A committed record leaves a WAL file with a database-ID header to append to.
    auto tableResult = conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();

    auto& context = *conn->getClientContext();
    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        {
            binder::BoundCreateSequenceInfo sequenceInfo("s", 1 /* startWith */, 1 /* increment */,
                1 /* minValue */, std::numeric_limits<int64_t>::max(), false /* cycle */,
                ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
            catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
            sequenceEntry.setOID(100);
            CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
            appendRecord(createRecord);
        }
        appendRecord(CommitRecord{});
        UpdateSequenceRecord tornRecord{100, 43};
        tornRecord.ownerCatalogName = "ABCD";
        appendRecord(tornRecord);
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    craftedWAL.data.get()[craftedWAL.size - 4 + 1] = 0x00;
    auto sentinelWAL = craftPostFrameSentinelWAL(context);

    conn.reset();
    database.reset();
    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.write(reinterpret_cast<const char*>(sentinelWAL.data.get()),
        static_cast<std::streamsize>(sentinelWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto sequenceResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(sequenceResult->isSuccess()) << sequenceResult->getErrorMessage();
    ASSERT_EQ(sequenceResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // The scan must stop at the torn frame: the committed sentinel behind it never
    // replays, so the sequence it creates stays absent.
    auto sentinelResult = conn->query("RETURN nextval('post_torn');");
    EXPECT_FALSE(sentinelResult->isSuccess()) << sentinelResult->getErrorMessage();
}

// The control for the three torn-trailer tests: the identical frame left well formed
// decodes and the scanner walks on to the committed sentinel behind it, so the sentinel
// sequence replays. Its absence in the torn tests is therefore the torn frames' doing.
TEST_F(FlakyCheckpointerTest, WellFormedOwnerTrailerFrameReachesLaterCommit) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    // A committed record leaves a WAL file with a database-ID header to append to.
    auto tableResult = conn->query("CREATE NODE TABLE T(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();

    auto& context = *conn->getClientContext();
    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        {
            binder::BoundCreateSequenceInfo sequenceInfo("s", 1 /* startWith */, 1 /* increment */,
                1 /* minValue */, std::numeric_limits<int64_t>::max(), false /* cycle */,
                ConflictAction::ON_CONFLICT_THROW, false /* isInternal */);
            catalog::SequenceCatalogEntry sequenceEntry(sequenceInfo);
            sequenceEntry.setOID(100);
            CreateCatalogEntryRecord createRecord(&sequenceEntry, false);
            appendRecord(createRecord);
        }
        appendRecord(CommitRecord{});
        UpdateSequenceRecord updateRecord{100, 43};
        updateRecord.ownerCatalogName = "ABCD";
        appendRecord(updateRecord);
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    auto sentinelWAL = craftPostFrameSentinelWAL(context);

    conn.reset();
    database.reset();
    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.write(reinterpret_cast<const char*>(sentinelWAL.data.get()),
        static_cast<std::streamsize>(sentinelWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto sequenceResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(sequenceResult->isSuccess()) << sequenceResult->getErrorMessage();
    ASSERT_EQ(sequenceResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // The well-formed frame lets the scan reach the sentinel commit; the update itself
    // routes to the unknown ABCD graph, so sequence s stays untouched.
    auto sentinelResult = conn->query("RETURN nextval('post_torn');");
    ASSERT_TRUE(sentinelResult->isSuccess()) << sentinelResult->getErrorMessage();
    ASSERT_EQ(sentinelResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// A standalone session's graph WAL addresses rel data by the per-direction physical
// rel-table ID and binds a rel group through its endpoint node-table IDs, all recorded
// in that session's plain catalog, which lacks the ANY-graph infrastructure entries
// the graph materializes with. Replayed raw, the physical ID can land on a node table
// (the cast to RelTable fails and wedges every later open), and the recorded endpoints
// bind the group to infrastructure tables instead of the replayed node tables. CREATE
// replay must translate the group's endpoints and record the physical-table IDs so rel
// data replays against the tables this recovery created.
TEST_F(FlakyCheckpointerTest, StandaloneRelTableReplayDoesNotPoisonRecovery) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH rel_graph ANY;")->isSuccess());
    conn.reset();
    database.reset();

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "rel_graph");
    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl1 = graphConnection->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(ddl1->isSuccess()) << ddl1->getErrorMessage();
    auto ddl2 = graphConnection->query("CREATE REL TABLE Knows(FROM Person TO Person);");
    ASSERT_TRUE(ddl2->isSuccess()) << ddl2->getErrorMessage();
    auto nodeInsert = graphConnection->query("CREATE (:Person {id: 1});");
    ASSERT_TRUE(nodeInsert->isSuccess()) << nodeInsert->getErrorMessage();
    nodeInsert = graphConnection->query("CREATE (:Person {id: 2});");
    ASSERT_TRUE(nodeInsert->isSuccess()) << nodeInsert->getErrorMessage();
    auto relInsert = graphConnection->query(
        "MATCH (a:Person {id: 1}), (b:Person {id: 2}) CREATE (a)-[:Knows]->(b);");
    ASSERT_TRUE(relInsert->isSuccess()) << relInsert->getErrorMessage();
    ddl1.reset();
    ddl2.reset();
    nodeInsert.reset();
    relInsert.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH rel_graph;")->isSuccess());
    auto nodeResult = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    ASSERT_TRUE(nodeResult->isSuccess()) << nodeResult->getErrorMessage();
    ASSERT_EQ(nodeResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto relResult = conn->query("MATCH (:Person)-[k:Knows]->(:Person) RETURN COUNT(k);");
    ASSERT_TRUE(relResult->isSuccess()) << relResult->getErrorMessage();
    ASSERT_EQ(relResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// One graph written from two namespaces: the main session logs owner-tagged records
// into the main WAL, then a standalone session on the graph file logs plain records
// into the graph's own WAL. Both WALs replay in a single reopen — the main pass first,
// then the graph pass — and both namespaces recorded their table IDs against the same
// persisted catalog counter, so their recorded IDs overlap. The rolled-back DDL in the
// main session exercises the counter rewind in the same WAL. Each table's data must
// still land in that table after the reopen.
TEST_F(FlakyCheckpointerTest, TwoNamespaceReopenKeepsPerTableData) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH two_ns;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    ASSERT_TRUE(conn->query("USE GRAPH two_ns;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE consumed(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);")->isSuccess());
    for (auto id = 1; id <= 2; id++) {
        auto insert = conn->query(std::format("CREATE (:Person {{id: {}}});", id));
        ASSERT_TRUE(insert->isSuccess()) << insert->getErrorMessage();
    }
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    conn.reset();
    database.reset();

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "two_ns");
    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl = graphConnection->query("CREATE NODE TABLE Bookstand(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(ddl->isSuccess()) << ddl->getErrorMessage();
    for (auto id = 10; id <= 12; id++) {
        auto insert = graphConnection->query(std::format("CREATE (:Bookstand {{id: {}}});", id));
        ASSERT_TRUE(insert->isSuccess()) << insert->getErrorMessage();
    }
    ddl.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH two_ns;")->isSuccess());
    auto personResult = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    ASSERT_TRUE(personResult->isSuccess()) << personResult->getErrorMessage();
    ASSERT_EQ(personResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto bookstandResult = conn->query("MATCH (n:Bookstand) RETURN COUNT(n);");
    ASSERT_TRUE(bookstandResult->isSuccess()) << bookstandResult->getErrorMessage();
    ASSERT_EQ(bookstandResult->getNext()->getValue(0)->getValue<int64_t>(), 3);
}

// A standalone session's graph WAL records index operations in the standalone catalog's own
// index-ID space, which starts empty because the parent session's graph-owned records live in
// the main WAL. Parent recovery installs those parent-created indexes first, so replaying the
// standalone DROP INDEX by its recorded raw ID drops a parent-created index instead. CREATE
// INDEX replay must record the recorded-to-replayed index-ID mapping for the DROP to resolve.
TEST_F(FlakyCheckpointerTest, StandaloneIndexReplayDoesNotDropParentIndex) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH idx_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH idx_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE ParentT(id INT64 PRIMARY KEY, val INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX parent_idx FOR (p:ParentT) ON (p.val);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "idx_graph");
    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl1 =
        graphConnection->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY, val INT64);");
    ASSERT_TRUE(ddl1->isSuccess()) << ddl1->getErrorMessage();
    auto ddl2 = graphConnection->query("CREATE ART INDEX person_idx FOR (p:Person) ON (p.val);");
    ASSERT_TRUE(ddl2->isSuccess()) << ddl2->getErrorMessage();
    auto ddl3 = graphConnection->query("DROP INDEX Person.person_idx;");
    ASSERT_TRUE(ddl3->isSuccess()) << ddl3->getErrorMessage();
    auto ddl4 = graphConnection->query("CREATE ART INDEX person_idx FOR (p:Person) ON (p.val);");
    ASSERT_TRUE(ddl4->isSuccess()) << ddl4->getErrorMessage();
    ddl1.reset();
    ddl2.reset();
    ddl3.reset();
    ddl4.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_EQ(openResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH idx_graph;")->isSuccess());
    auto parentIdxResult =
        conn->query("CALL SHOW_INDEXES() WHERE index_name = 'parent_idx' RETURN count(*);");
    ASSERT_TRUE(parentIdxResult->isSuccess()) << parentIdxResult->getErrorMessage();
    ASSERT_EQ(parentIdxResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    parentIdxResult.reset();
    auto personIdxResult =
        conn->query("CALL SHOW_INDEXES() WHERE index_name = 'person_idx' RETURN count(*);");
    ASSERT_TRUE(personIdxResult->isSuccess()) << personIdxResult->getErrorMessage();
    ASSERT_EQ(personIdxResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    personIdxResult.reset();
    auto dropParentResult = conn->query("DROP INDEX ParentT.parent_idx;");
    ASSERT_TRUE(dropParentResult->isSuccess()) << dropParentResult->getErrorMessage();
    auto dropPersonResult = conn->query("DROP INDEX Person.person_idx;");
    ASSERT_TRUE(dropPersonResult->isSuccess()) << dropPersonResult->getErrorMessage();
}

// A standalone session on a graph file is that file's main session: its records go to
// the graph's own WAL untagged, and the graph's WAL pass runs after the main pass has
// already replayed tagged records into the graph's catalog. If that pass captured its
// graph-ID floor lazily at that point, an untagged subgraph drop recorded at or above
// the persisted counter — but below the post-main-pass counter — would identity-match
// a main-pass-created subgraph and drop it. The floor must come from the persisted
// counter captured when the graph's catalog loaded. The graph is never checkpointed,
// so the main recovery pass materializes it mid-replay and defers its WAL pass.
TEST_F(FlakyCheckpointerTest, DeferredGraphWALFloorSkipsReplayCreatedSubgraphs) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH floor_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH floor_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE ExtraT(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "floor_graph");
    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl1 = graphConnection->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(ddl1->isSuccess()) << ddl1->getErrorMessage();
    auto ddl2 = graphConnection->query("DROP TABLE t;");
    ASSERT_TRUE(ddl2->isSuccess()) << ddl2->getErrorMessage();
    ddl1.reset();
    ddl2.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH floor_graph;")->isSuccess());
    auto extra = conn->query("MATCH (n:ExtraT) RETURN count(n);");
    ASSERT_TRUE(extra->isSuccess()) << extra->getErrorMessage();
    ASSERT_EQ(extra->getNext()->getValue(0)->getValue<int64_t>(), 0);
    extra.reset();
    // Query binding resolves node tables from the catalog's table set, so the wrongly
    // dropped entry is only observable at the graph-entry level: the main-pass-created
    // subgraph must remain in the graph's own catalog, and the dropped table's must not.
    auto* context = getClientContext(*conn);
    std::unordered_set<std::string> subgraphs;
    main::DatabaseManager::Get(*context)->withGraphCatalog("floor_graph",
        [&subgraphs](catalog::Catalog* catalog) {
            for (auto* entry :
                catalog->getGraphEntries(&transaction::DUMMY_CHECKPOINT_TRANSACTION)) {
                subgraphs.insert(entry->getName());
            }
        });
    EXPECT_TRUE(subgraphs.contains("ExtraT"))
        << "the deferred graph-WAL pass dropped the main-pass-created ExtraT subgraph";
    EXPECT_FALSE(subgraphs.contains("t"));
}

// The same standalone setup as above, but the untagged records are a nested
// CREATE GRAPH and DROP GRAPH under the outer graph's own name. Replaying the drop
// must remove the nested entry from the graph's catalog without unloading the outer,
// registered graph through the manager — otherwise the rest of the pass (and any
// later records) route to the main catalog instead of the graph being replayed.
TEST_F(FlakyCheckpointerTest, NestedGraphDropInGraphWALDoesNotUnloadOuterGraph) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH nested_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH nested_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE Pin(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "nested_graph");
    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto ddl1 = graphConnection->query("CREATE GRAPH nested_graph;");
    ASSERT_TRUE(ddl1->isSuccess()) << ddl1->getErrorMessage();
    auto ddl2 = graphConnection->query("DROP GRAPH nested_graph;");
    ASSERT_TRUE(ddl2->isSuccess()) << ddl2->getErrorMessage();
    auto ddl3 = graphConnection->query("CREATE NODE TABLE Survivor(id INT64 PRIMARY KEY);");
    ASSERT_TRUE(ddl3->isSuccess()) << ddl3->getErrorMessage();
    ddl1.reset();
    ddl2.reset();
    ddl3.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH nested_graph;")->isSuccess());
    auto survivor = conn->query("MATCH (n:Survivor) RETURN count(n);");
    ASSERT_TRUE(survivor->isSuccess()) << survivor->getErrorMessage();
    ASSERT_EQ(survivor->getNext()->getValue(0)->getValue<int64_t>(), 0);
    survivor.reset();
    auto pin = conn->query("MATCH (n:Pin) RETURN count(n);");
    ASSERT_TRUE(pin->isSuccess()) << pin->getErrorMessage();
    ASSERT_EQ(pin->getNext()->getValue(0)->getValue<int64_t>(), 0);
    pin.reset();

    std::unordered_set<std::string> outerGraphEntries;
    main::DatabaseManager::Get(*getClientContext(*conn))
        ->withGraphCatalog("nested_graph", [&outerGraphEntries](catalog::Catalog* catalog) {
            for (auto* entry :
                catalog->getGraphEntries(&transaction::DUMMY_CHECKPOINT_TRANSACTION)) {
                outerGraphEntries.insert(entry->getName());
            }
        });
    EXPECT_FALSE(outerGraphEntries.contains("nested_graph"))
        << "the replayed nested drop left its entry in the outer graph's catalog";
    EXPECT_TRUE(outerGraphEntries.contains("Pin"))
        << "the outer graph lost the Pin table's implicit subgraph entry";
}

// A staged rel insert into a graph-owned table resolves its owning catalog under the registry
// lock at commit time. When DROP GRAPH wins the race the commit must fail cleanly with the
// missing-graph binder error and leave the connection usable; when the commit wins it must
// succeed. Only the rel table is staged: a staged node table would crash the post-failure
// rollback, whose clear() dereferences the dropped table's freed storage (a pre-existing
// issue to fix separately). The drop-first phase pins the failure deterministically; the
// concurrent iterations alone accept whichever operation wins and so cannot detect a commit
// that silently discards the staged insert instead of failing.
TEST_F(FlakyCheckpointerTest, ConcurrentDropGraphDuringStagedInsertCommitFailsCleanly) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL enable_multi_writes=true;")->isSuccess());
    main::Connection dropConn(database.get());

    auto stageRelInsert = [&] {
        ASSERT_TRUE(conn->query("CREATE GRAPH race_graph ANY;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH race_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE REL TABLE e(FROM t TO t);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:t {id: 1});")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:t {id: 2});")->isSuccess());
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH race_graph;")->isSuccess());
        ASSERT_TRUE(
            conn->query("MATCH (a:t {id: 1}), (b:t {id: 2}) CREATE (a)-[:e]->(b);")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    };

    ASSERT_NO_FATAL_FAILURE(stageRelInsert());
    ASSERT_TRUE(dropConn.query("DROP GRAPH race_graph;")->isSuccess());
    auto droppedCommitResult = conn->query("COMMIT;");
    ASSERT_FALSE(droppedCommitResult->isSuccess()) << droppedCommitResult->getErrorMessage();
    EXPECT_NE(droppedCommitResult->getErrorMessage().find("No graph named race_graph"),
        std::string::npos)
        << droppedCommitResult->getErrorMessage();
    auto droppedProbe = conn->query("RETURN 1;");
    EXPECT_TRUE(droppedProbe->isSuccess()) << droppedProbe->getErrorMessage();

    constexpr auto iterations = 100;
    for (auto i = 0; i < iterations; ++i) {
        ASSERT_NO_FATAL_FAILURE(stageRelInsert());
        bool dropSucceeded = false;
        std::thread dropper(
            [&] { dropSucceeded = dropConn.query("DROP GRAPH race_graph;")->isSuccess(); });
        auto commitResult = conn->query("COMMIT;");
        dropper.join();
        ASSERT_TRUE(dropSucceeded) << "iteration " << i;
        if (commitResult->isSuccess()) {
            continue;
        }
        EXPECT_NE(commitResult->getErrorMessage().find("No graph named race_graph"),
            std::string::npos)
            << "iteration " << i << ": " << commitResult->getErrorMessage();
        auto probe = conn->query("RETURN 1;");
        EXPECT_TRUE(probe->isSuccess()) << "iteration " << i << ": " << probe->getErrorMessage();
    }
    auto result = conn->query("RETURN 1;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// The deferred graph-WAL flush must replay into the owning graph only: records committed by
// a standalone session on one graph's file must not appear in a sibling graph's catalog,
// while the sibling's own owner-tagged records from the main WAL must still be applied.
TEST_F(FlakyCheckpointerTest, DeferredGraphWALReplayIsScopedToItsOwningGraph) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH multi_a ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH multi_a;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE seq_a;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH multi_b ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH multi_b;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE seq_b;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    const auto graphPathB = StorageUtils::getGraphPath(databasePath, "multi_b");
    const auto graphWALPathB = StorageUtils::getWALFilePath(graphPathB);
    const auto graphShadowPathB = StorageUtils::getShadowFilePath(graphPathB);
    ASSERT_FALSE(std::filesystem::exists(graphWALPathB));

    conn.reset();
    database.reset();

    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPathB, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto tableResult = graphConnection->query("CREATE SEQUENCE carol_seq;");
    ASSERT_TRUE(tableResult->isSuccess()) << tableResult->getErrorMessage();
    ASSERT_TRUE(std::filesystem::exists(graphWALPathB));
    // DDL results hold empty-schema factorized tables, which must be destroyed while their
    // database is still open.
    tableResult.reset();
    graphConnection.reset();
    graphDatabase.reset();

    createDBAndConn();

    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH multi_b;")->isSuccess());
    auto nextB = conn->query("RETURN nextval('seq_b');");
    ASSERT_TRUE(nextB->isSuccess()) << nextB->getErrorMessage();
    ASSERT_EQ(nextB->getNext()->getValue(0)->getValue<int64_t>(), 1);
    nextB = conn->query("RETURN nextval('carol_seq');");
    ASSERT_TRUE(nextB->isSuccess()) << nextB->getErrorMessage();
    ASSERT_EQ(nextB->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH multi_a;")->isSuccess());
    auto nextA = conn->query("RETURN nextval('seq_a');");
    ASSERT_TRUE(nextA->isSuccess()) << nextA->getErrorMessage();
    ASSERT_EQ(nextA->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto userA = conn->query("RETURN nextval('carol_seq');");
    EXPECT_FALSE(userA->isSuccess());
    EXPECT_FALSE(std::filesystem::exists(graphShadowPathB));
}

// A checkpointed ANY graph whose infra tables were dropped reopens with them still
// dropped: an empty persisted table set is deliberate state, not missing initialization.
TEST_F(FlakyCheckpointerTest, KeepsDroppedAnyGraphTablesDroppedAfterCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH dropped_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH dropped_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP TABLE _edges;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP TABLE _nodes;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    conn.reset();
    database.reset();
    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH dropped_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:_nodes) RETURN COUNT(n);");
    EXPECT_FALSE(result->isSuccess()) << "_nodes was recreated after a checkpointed drop";
    result = conn->query("MATCH ()-[e:_edges]->() RETURN COUNT(e);");
    EXPECT_FALSE(result->isSuccess()) << "_edges was recreated after a checkpointed drop";
}

class LegacyGraphMarkerWithoutShadowTest : public FlakyCheckpointerTest,
                                           public ::testing::WithParamInterface<bool> {};

TEST_P(LegacyGraphMarkerWithoutShadowTest, FailsClosed) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const bool frozenMarker = GetParam();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    auto* context = getClientContext(*conn);
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    const auto markerPath =
        frozenMarker ? StorageUtils::getCheckpointWALFilePath(graphPath) : graphWALPath;
    graphStorageManager->getWAL().logAndFlushCheckpoint(context);
    rewriteCheckpointRecordAsLegacy(*context, graphWALPath, false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*context, graphWALPath,
        graphStorageManager->getOrInitDatabaseID(*context), mainDatabaseID,
        false /* enableChecksums */);
    conn.reset();
    database.reset();
    if (frozenMarker) {
        std::filesystem::rename(graphWALPath, markerPath);
    }
    ASSERT_TRUE(std::filesystem::exists(markerPath));
    ASSERT_FALSE(std::filesystem::exists(graphShadowPath));
    const auto graphBeforeRecovery = readFile(graphPath);

    try {
        createDBAndConn();
        FAIL() << "Expected a legacy graph marker without its shadow to be rejected.";
    } catch (const RuntimeException& e) {
        const std::string message = TestHelper::normalizeForFind(e.what());
        const auto expectedNeedle = TestHelper::normalizeForFind(graphShadowPath) + " is missing";
        EXPECT_NE(message.find(expectedNeedle), std::string::npos) << message;
    }
    EXPECT_TRUE(std::filesystem::exists(markerPath));
    EXPECT_EQ(readFile(graphPath), graphBeforeRecovery);
}

INSTANTIATE_TEST_SUITE_P(MarkerWAL, LegacyGraphMarkerWithoutShadowTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Frozen" : "Active"; });

TEST_F(FlakyCheckpointerTest, TornLegacyGraphCheckpointRecordIsDiscarded) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    auto* context = getClientContext(*conn);
    const auto mainDatabaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);
    graphStorageManager->getWAL().logAndFlushCheckpoint(context);
    rewriteCheckpointRecordAsLegacy(*context, graphWALPath, false /* enableChecksumsOverride */);
    writeWALHeaderDatabaseID(*context, graphWALPath,
        graphStorageManager->getOrInitDatabaseID(*context), mainDatabaseID,
        false /* enableChecksums */);
    conn.reset();
    database.reset();
    std::filesystem::resize_file(graphWALPath, std::filesystem::file_size(graphWALPath) - 1);

    systemConfig->throwOnWalReplayFailure = false;
    createDBAndConn();
    EXPECT_FALSE(std::filesystem::exists(graphWALPath));
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:User) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

INSTANTIATE_TEST_SUITE_P(ActiveAndFrozen, GraphCheckpointRecoveryTest,
    ::testing::Values(GraphCheckpointRecoveryParam{false, false, false},
        GraphCheckpointRecoveryParam{true, false, false},
        GraphCheckpointRecoveryParam{false, true, false},
        GraphCheckpointRecoveryParam{true, true, false},
        GraphCheckpointRecoveryParam{true, false, true}),
    [](const ::testing::TestParamInfo<GraphCheckpointRecoveryParam>& info) {
        if (info.param.legacySelectedGraphID) {
            return std::string{"FrozenLegacySelectedGraphID"};
        }
        return std::string{info.param.walRotated ? "Frozen" : "Active"} +
               (info.param.graphShadowAlreadyApplied ? "AfterGraphApply" : "BeforeGraphApply");
    });

enum class UnflushedGraphShadow : uint8_t { Empty, ZeroedHeader };

class LegacyMarkerUnflushedGraphShadowTest
    : public FlakyCheckpointerTest,
      public ::testing::WithParamInterface<UnflushedGraphShadow> {};

TEST_P(LegacyMarkerUnflushedGraphShadowTest, DiscardsGraphShadow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE main_test(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:main_test {id: 1});")->isSuccess());

    auto* context = getClientContext(*conn);
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());

    const auto mainWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    const auto graphShadowPath = StorageUtils::getShadowFilePath(graphPath);
    ASSERT_TRUE(std::filesystem::exists(mainWALPath));
    ASSERT_TRUE(std::filesystem::exists(graphShadowPath));
    rewriteCheckpointRecordAsLegacy(*context, mainWALPath);
    writeShadowDatabaseID(*context, StorageUtils::getShadowFilePath(databasePath),
        StorageManager::Get(*context)->getOrInitDatabaseID(*context));
    auto* graphStorageManager = main::DatabaseManager::Get(*context)
                                    ->getGraphCatalog("recovery_graph")
                                    ->getStorageManager();
    graphStorageManager->getWAL().reset();
    std::filesystem::remove(StorageUtils::getCheckpointWALFilePath(graphPath));
    conn.reset();
    database.reset();
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getWALFilePath(graphPath)));
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(graphPath)));
    if (GetParam() == UnflushedGraphShadow::Empty) {
        std::filesystem::resize_file(graphShadowPath, 0);
    } else {
        std::fstream shadow{graphShadowPath, std::ios::binary | std::ios::in | std::ios::out};
        const std::string zeroedHeader(LBUG_PAGE_SIZE, '\0');
        shadow.write(zeroedHeader.data(), static_cast<std::streamsize>(zeroedHeader.size()));
    }
    const auto graphBeforeRecovery = readFile(graphPath);

    createDBAndConn();
    auto result = conn->query("MATCH (n:main_test) RETURN COUNT(n);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_FALSE(std::filesystem::exists(graphShadowPath));
    EXPECT_EQ(readFile(graphPath), graphBeforeRecovery);
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    result = conn->query("MATCH (n:User) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNumTuples(), 1);
    // n.name is JSON-typed in ANY graphs; toString() is the type-correct accessor for it.
    ASSERT_EQ(result->getNext()->getValue(0)->toString(), "Alice");
}

INSTANTIATE_TEST_SUITE_P(GraphShadow, LegacyMarkerUnflushedGraphShadowTest,
    ::testing::Values(UnflushedGraphShadow::Empty, UnflushedGraphShadow::ZeroedHeader),
    [](const ::testing::TestParamInfo<UnflushedGraphShadow>& info) {
        return std::string{info.param == UnflushedGraphShadow::Empty ? "Empty" : "ZeroedHeader"};
    });

TEST_F(CheckpointRetryAfterFailureTest, CommittedRecoverySkipsCatalogGraphWithoutFiles) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE GRAPH missing_graph ANY;")->isSuccess());
    checkpoint();
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "missing_graph");
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::remove(graphPath));

    createDBAndConn();
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    insertNodes(0, 100);
    failCheckpointWith<FlakyCheckpointerFailsOnApplyingShadow>();
    ASSERT_TRUE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));

    createDBAndConn();
    checkNodes(100);
    EXPECT_FALSE(std::filesystem::exists(graphPath));
    EXPECT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));
}

TEST_F(FlakyCheckpointerTest, CommittedGraphRecoveryRejectsMissingBaseFile) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH recovery_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH recovery_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:User {name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    auto* context = getClientContext(*conn);
    FlakyCheckpointer([](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerFailsBeforeGraphShadowApply>(clientContext);
    }).setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());

    const auto graphPath = StorageUtils::getGraphPath(databasePath, "recovery_graph");
    conn.reset();
    database.reset();
    ASSERT_TRUE(std::filesystem::remove(graphPath));
    try {
        createDBAndConn();
        FAIL() << "Expected committed recovery to reject a missing graph file.";
    } catch (const RuntimeException& e) {
        const std::string message = TestHelper::normalizeForFind(e.what());
        const auto expectedNeedle = "graph file " + TestHelper::normalizeForFind(graphPath);
        EXPECT_NE(message.find(expectedNeedle), std::string::npos) << message;
    }
    EXPECT_FALSE(std::filesystem::exists(graphPath));
}

class CheckpointerMakesWALDirectoryReadOnly final : public Checkpointer {
public:
    CheckpointerMakesWALDirectoryReadOnly(main::ClientContext& context,
        std::function<void()> makeReadOnly)
        : Checkpointer(context), makeReadOnly{std::move(makeReadOnly)} {}

    void beforeWALRetirement(bool walRotated) override {
        ASSERT_TRUE(walRotated);
        makeReadOnly();
    }

private:
    std::function<void()> makeReadOnly;
};

class DirectoryPermissionRestorer final {
public:
    DirectoryPermissionRestorer(std::filesystem::path directory, std::filesystem::perms permissions,
        std::filesystem::path probePath)
        : directory{std::move(directory)}, permissions{permissions},
          probePath{std::move(probePath)} {}

    ~DirectoryPermissionRestorer() { restore(); }

    void restore() {
        if (!active) {
            return;
        }
        std::error_code error;
        std::filesystem::permissions(directory, permissions, std::filesystem::perm_options::replace,
            error);
        std::filesystem::remove(probePath, error);
        active = false;
    }

private:
    std::filesystem::path directory;
    std::filesystem::perms permissions;
    std::filesystem::path probePath;
    bool active = true;
};

TEST_F(FlakyCheckpointerTest, RecoverAfterFrozenWALRemovalFailure) {
#ifdef _WIN32
    GTEST_SKIP();
#endif
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto directory = std::filesystem::path(databasePath).parent_path();
    const auto originalPermissions = std::filesystem::status(directory).permissions();
    const auto probePath = directory / ".checkpoint-unlink-probe";
    std::ofstream(probePath).close();
    DirectoryPermissionRestorer permissionRestorer{directory, originalPermissions, probePath};
    bool madeReadOnly = false;
    bool deletionWasBlocked = false;
    auto initFlakyCheckpointer = [&](main::ClientContext& context) {
        return std::make_unique<CheckpointerMakesWALDirectoryReadOnly>(context, [&]() {
            madeReadOnly = true;
            std::filesystem::permissions(directory,
                std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                    std::filesystem::perms::others_write,
                std::filesystem::perm_options::remove);
            std::error_code error;
            const auto removed = std::filesystem::remove(probePath, error);
            deletionWasBlocked = !removed && std::filesystem::exists(probePath);
            if (!deletionWasBlocked) {
                throw RuntimeException("directory permissions do not prevent file deletion");
            }
        });
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    std::string checkpointError;
    runFlakyCheckpoint(flakyCheckpointer, &checkpointError);
    permissionRestorer.restore();

    ASSERT_TRUE(madeReadOnly) << checkpointError;
    if (!deletionWasBlocked) {
        GTEST_SKIP() << "Directory permissions do not prevent file deletion in this environment.";
    }

    ASSERT_NE(checkpointError.find("Frozen WAL retirement failed"), std::string::npos);
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(frozenWALPath));
    ASSERT_EQ(std::filesystem::file_size(frozenWALPath), 0);
    ASSERT_TRUE(std::filesystem::exists(StorageUtils::getShadowFilePath(databasePath)));
    auto rejectedWrite = conn->query("CREATE (:test {id: 5000, name: 'rejected'});");
    ASSERT_FALSE(rejectedWrite->isSuccess());
    ASSERT_NE(rejectedWrite->getErrorMessage().find("panic state"), std::string::npos);

    createDBAndConn();
    auto result = conn->query("MATCH (a:test) RETURN COUNT(a);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 5000);
    ASSERT_FALSE(std::filesystem::exists(frozenWALPath));
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getShadowFilePath(databasePath)));
}

// Page allocator that fails the first page allocation. In-place checkpoints do not allocate
// pages, so during the storage phase of a checkpoint that only updates a node group with
// persistent data, the first allocation is the flush of an out-of-place column chunk rewrite and
// the failure lands in the middle of that rewrite.
class FailFirstAllocationPageAllocator final : public PageAllocator {
public:
    FailFirstAllocationPageAllocator(PageAllocator& inner, bool& failed)
        : PageAllocator(inner.getDataFH()), inner{inner}, failed{failed} {}

    PageRange allocatePageRange(page_idx_t numPages) override {
        if (!failed) {
            failed = true;
            throw RuntimeException("checkpoint failed.");
        }
        return inner.allocatePageRange(numPages);
    }
    void freePageRange(PageRange block) override { inner.freePageRange(block); }

private:
    PageAllocator& inner;
    bool& failed;
};

class FlakyCheckpointerFailsDuringOutOfPlaceRewrite final : public Checkpointer {
public:
    FlakyCheckpointerFailsDuringOutOfPlaceRewrite(main::ClientContext& context, bool& failed)
        : Checkpointer(context), failed{failed} {}

    bool checkpointStorage() override {
        for (const auto& target : checkpointTargets) {
            FailFirstAllocationPageAllocator pageAllocator(
                *target.storageManager->getDataFH()->getPageManager(), failed);
            const Transaction snapshotTxn(TransactionType::CHECKPOINT,
                Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
            target.storageManager->checkpoint(&clientContext, *target.catalog, snapshotTxn,
                pageAllocator, tableEpochWatermarksByManager.at(target.storageManager));
        }
        throw RuntimeException("expected the injected page allocation failure to fire.");
    }

private:
    bool& failed;
};

// A checkpoint that fails while a column chunk segment is being rewritten out of place must
// leave that segment as it was, so that the data stays readable and later checkpoints succeed.
TEST_F(FlakyCheckpointerTest, RecoverFromFailureDuringOutOfPlaceCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false;");
    conn->query("CALL auto_checkpoint=false;");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    constexpr int64_t numInitialRows = 3000;
    constexpr int64_t numRows = 6000;
    constexpr std::string_view namePrefix = "a longer name so the pages fill up ";
    auto nameOf = [&](int64_t i) { return std::format("{}{}", namePrefix, i); };
    auto insertRows = [&](int64_t start, int64_t end) {
        auto res = conn->query(std::format("UNWIND range({}, {}) AS i CREATE (a:test {{id: i, "
                                           "name: concat('{}', CAST(i AS STRING))}});",
            start, end - 1, namePrefix));
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    };
    auto checkRows = [&]() {
        auto res = conn->query("MATCH (a:test) RETURN COUNT(a), CAST(SUM(a.id) AS INT64), "
                               "CAST(SUM(SIZE(a.name)) AS INT64), MIN(a.name), MAX(a.name);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        auto row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), numRows);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), numRows * (numRows - 1) / 2);
        int64_t totalNameSize = 0;
        for (auto i = 0; i < numRows; i++) {
            totalNameSize += nameOf(i).size();
        }
        ASSERT_EQ(row->getValue(2)->getValue<int64_t>(), totalNameSize);
        ASSERT_EQ(row->getValue(3)->getValue<std::string>(), nameOf(0));
        ASSERT_EQ(row->getValue(4)->getValue<std::string>(), nameOf(999));
    };
    insertRows(0, numInitialRows);
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    // Appending to the persistent node group outgrows the pages of its column chunks, so the
    // next checkpoint has to rewrite them out of place.
    insertRows(numInitialRows, numRows);

    auto context = getClientContext(*conn);
    bool failed = false;
    FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
        return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
    });
    flakyCheckpointer.setCheckpointer(*context);
    auto res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    ASSERT_TRUE(failed);
    checkRows();

    FlakyCheckpointer defaultCheckpointer(
        [](main::ClientContext& ctx) { return std::make_unique<Checkpointer>(ctx); });
    defaultCheckpointer.setCheckpointer(*context);
    res = conn->query("CHECKPOINT;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    checkRows();
}

// A checkpoint that fails inside a CSR node group, after the rel data columns were
// checkpointed but before the CSR header, must leave the rel table readable: the failed
// group's in-place data rewrites are undone and its shadow pages dropped, so reads see the
// old data under the old header and a retried checkpoint persists the correct data.
// See LadybugDB/ladybug#1051.
TEST_F(FlakyCheckpointerTest, CSRGroupReadsBackAfterFailedCSRHeaderCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE N(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE R(FROM N TO N, w INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 999) AS i CREATE (:N {id: i});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    // 1000 rels i -> (i+1) % 1000 with w = i.
    auto res = conn->query("UNWIND range(0, 999) AS i MATCH (a:N), (b:N) WHERE a.id = i AND "
                           "b.id = (i + 1) % 1000 CREATE (a)-[:R {w: i}]->(b);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    // One new rel. The data columns still fit in their pages and are rewritten in place,
    // while the shifted CSR offsets are rewritten out of place, so the injected allocation
    // failure lands in the CSR header checkpoint, mid-node-group.
    res = conn->query("MATCH (a:N), (b:N) WHERE a.id = 0 AND b.id = 500 "
                      "CREATE (a)-[:R {w: 1000}]->(b);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    // A pending update on a committed rel, so the restore must also preserve uncheckpointed
    // update info (which is not part of the metadata snapshot).
    res = conn->query("MATCH (:N {id: 5})-[e:R]->(:N) SET e.w = 5000;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    // Pending deletes on committed rels, so the restore must also preserve the group's
    // version info (likewise transplanted, not serialized): deleted rels must stay deleted
    // across the failed checkpoint, the retry and the reopen.
    res = conn->query("MATCH (a:N)-[e:R]->(b:N) WHERE e.w < 5 DELETE e;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();

    auto checkRels = [&]() {
        auto res =
            conn->query("MATCH (a:N)-[e:R]->(b:N) RETURN COUNT(e), CAST(SUM(e.w) AS INT64);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        auto row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 996);
        // 499500 (initial w sum) + 1000 (new rel) - 5 + 5000 (updated rel 5 -> 6)
        // - (0 + 1 + 2 + 3 + 4) (deleted rels).
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 505485);
        // 0 -> {500} (0 -> 1 was deleted).
        res = conn->query("MATCH (a:N {id: 0})-[e:R]->(b:N) RETURN b.id, e.w ORDER BY b.id;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_TRUE(res->hasNext());
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 500);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 1000);
        ASSERT_FALSE(res->hasNext());
        // 1 -> {} (1 -> 2 was deleted), 5 -> 6 (updated), 999 -> 0.
        res = conn->query("MATCH (a:N {id: 1})-[e:R]->(b:N) RETURN b.id, e.w;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_FALSE(res->hasNext());
        res = conn->query("MATCH (a:N {id: 5})-[e:R]->(b:N) RETURN b.id, e.w;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 6);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 5000);
        res = conn->query("MATCH (a:N {id: 999})-[e:R]->(b:N) RETURN b.id, e.w;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 0);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 999);
        // Backward direction is unaffected: 0 <- 999, 500 <- {499, 0}.
        res = conn->query("MATCH (a:N)-[e:R]->(b:N {id: 0}) RETURN a.id, e.w;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 999);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 999);
        res = conn->query("MATCH (a:N)-[e:R]->(b:N {id: 500}) RETURN a.id, e.w ORDER BY a.id;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_TRUE(res->hasNext());
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 0);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 1000);
        ASSERT_TRUE(res->hasNext());
        row = res->getNext();
        ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 499);
        ASSERT_EQ(row->getValue(1)->getValue<int64_t>(), 499);
        ASSERT_FALSE(res->hasNext());
    };
    checkRels();

    auto context = getClientContext(*conn);
    bool failed = false;
    FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
        return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
    });
    flakyCheckpointer.setCheckpointer(*context);
    res = conn->query("CHECKPOINT;");
    ASSERT_FALSE(res->isSuccess());
    ASSERT_TRUE(failed);
    // Reads must be unaffected by the failed checkpoint...
    checkRels();

    FlakyCheckpointer::resetCheckpointer(*context);
    res = conn->query("CHECKPOINT;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    checkRels();

    // ...and the retried checkpoint must have persisted the correct data. Release query
    // results before reopening: they borrow the old database's memory.
    res.reset();
    createDBAndConn();
    checkRels();
}

// Simulates a situation where a database attempts to replay a shadow file from an older database
// with the same path
TEST_F(FlakyCheckpointerTest, ShadowFileDatabaseIDMismatchExistingDB) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnClearingFiles>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runFlakyCheckpoint(flakyCheckpointer);

    std::filesystem::remove(databasePath);

    // Temporarily rename the shadow file and frozen WAL file.
    // With WAL rotation, the active .wal is renamed to .wal.checkpoint during checkpoint,
    // so the frozen WAL is what survives after a failed checkpoint.
    auto shadowFilePath = StorageUtils::getShadowFilePath(databasePath);
    auto frozenWalFilePath = StorageUtils::getCheckpointWALFilePath(databasePath);
    auto tmpShadowFilePath = shadowFilePath + "1";
    auto tmpFrozenWalFilePath = frozenWalFilePath + "1";
    ASSERT_TRUE(std::filesystem::exists(shadowFilePath));
    ASSERT_TRUE(std::filesystem::exists(frozenWalFilePath));
    std::filesystem::rename(shadowFilePath, tmpShadowFilePath);
    std::filesystem::rename(frozenWalFilePath, tmpFrozenWalFilePath);

    // Recreate a new DB with the same path as before
    createDBAndConn();
    conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);");

    // Close the DB
    conn.reset();
    database.reset();

    // Rename the files to the original names
    std::filesystem::rename(tmpShadowFilePath, shadowFilePath);
    std::filesystem::rename(tmpFrozenWalFilePath, frozenWalFilePath);

    // The shadow file replay should now fail
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

TEST_F(FlakyCheckpointerTest, ShadowFileDatabaseIDMismatchNewDB) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnClearingFiles>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runFlakyCheckpoint(flakyCheckpointer);

    std::filesystem::remove(databasePath);

    // The shadow file replay should now fail
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

TEST_F(FlakyCheckpointerTest, ShadowFileDatabaseIDMismatchCorruptedDB) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto initFlakyCheckpointer = [](main::ClientContext& context) {
        return std::make_unique<FlakyCheckpointerFailsOnClearingFiles>(context);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    runFlakyCheckpoint(flakyCheckpointer);

    std::filesystem::remove(databasePath);

    // Create a new DB file and write garbage bytes to it
    std::ofstream ofs(databasePath);
    ofs << "1a1a1a1a1a1a1a1a1a1a";
    ofs.close();

    // Opening must refuse: the garbage data file has no readable database ID, so the pending
    // checkpoint bundle in the shadow is treated as foreign and the open is refused before any
    // shadow page is written, leaving the shadow file intact.
    EXPECT_THROW(createDBAndConn(), RuntimeException);
}

// A checkpoint publishes the new chunk metadata of a node group during its storage phase, but
// in-place updates to existing pages are only written to the shadow file until the shadow pages
// are applied at the end of the checkpoint. Read-only transactions are not blocked by a
// checkpoint, so a scan that starts in between must not observe the new metadata together with
// the old page contents (e.g. appended string dictionary offsets that are not on disk yet).
class CheckpointerWithReadBeforeApplyingShadowPages final : public Checkpointer {
public:
    CheckpointerWithReadBeforeApplyingShadowPages(main::ClientContext& clientContext,
        std::function<void()> readFunc)
        : Checkpointer(clientContext), readFunc(std::move(readFunc)) {}

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        readFunc();
        Checkpointer::logCheckpointAndApplyShadowPages(walRotated);
    }

private:
    std::function<void()> readFunc;
};

#ifndef __SINGLE_THREADED__
TEST_F(FlakyCheckpointerTest, ReadBeforeShadowPagesAreAppliedSeesCommittedStrings) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false;");
    conn->query("CALL auto_checkpoint=false;");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    // Strings longer than the inline limit, few enough that the appended values below fit in
    // the pages already allocated to the dictionary, so the checkpoint updates them in place.
    auto getName = [](uint64_t i) { return std::format("persistent string value {:04}", i); };
    auto insertRows = [&](uint64_t start, uint64_t end) {
        for (auto i = start; i < end; i++) {
            auto res =
                conn->query(std::format("CREATE (:test {{id: {}, name: '{}'}});", i, getName(i)));
            ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        }
    };
    constexpr uint64_t numInitialRows = 20;
    constexpr uint64_t numRows = 25;
    insertRows(0, numInitialRows);
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    insertRows(numInitialRows, numRows);

    // Pages of the persistent `name` column chunk (dictionary offsets, string data and indices).
    // An in-place checkpoint of the column updates these pages through the shadow file, while an
    // out-of-place checkpoint writes new pages and leaves these untouched.
    auto context = getClientContext(*conn);
    auto storageManager = StorageManager::Get(*context);
    const auto tableEntry = catalog::Catalog::Get(*context)->getTableCatalogEntry(
        &DUMMY_CHECKPOINT_TRANSACTION, "test");
    auto& nodeTable = storageManager->getTable(tableEntry->getTableID())->cast<NodeTable>();
    const auto* persistentGroup = nodeTable.getNodeGroup(0)->getChunkedNodeGroup(0);
    ASSERT_EQ(persistentGroup->getResidencyState(), ResidencyState::ON_DISK);
    std::unordered_set<page_idx_t> namePages;
    for (const auto* segment :
        persistentGroup->getColumnChunk(tableEntry->getColumnID("name")).getSegments()) {
        const auto& stringChunk = segment->cast<StringChunkData>();
        for (const auto* chunk :
            std::initializer_list<const ColumnChunkData*>{stringChunk.getIndexColumnChunk(),
                stringChunk.getDictionaryChunk().getOffsetChunk(),
                stringChunk.getDictionaryChunk().getStringDataChunk()}) {
            const auto& metadata = chunk->getMetadata();
            for (auto i = 0u; i < metadata.getNumPages(); i++) {
                namePages.insert(metadata.getStartPageIdx() + i);
            }
        }
    }
    ASSERT_FALSE(namePages.empty());

    bool readRan = false;
    uint64_t numShadowedNamePages = 0;
    std::string readError;
    std::vector<std::string> readNames;
    auto readFunc = [&]() {
        // Make sure the `name` column was checkpointed in place, i.e. its updated pages are still
        // pending in the shadow file; otherwise the read below would not read shadow pages.
        auto& shadowFile = storageManager->getShadowFile();
        for (const auto pageIdx : namePages) {
            if (shadowFile.hasShadowPage(storageManager->getDataFH()->getFileIndex(), pageIdx)) {
                numShadowedNamePages++;
            }
        }
        // Run on a separate thread with its own connection, like a concurrent reader would.
        std::thread reader([&]() {
            auto readConn = std::make_unique<main::Connection>(database.get());
            auto res = readConn->query("MATCH (t:test) RETURN t.name ORDER BY t.id;");
            readRan = true;
            if (!res->isSuccess()) {
                readError = res->getErrorMessage();
                return;
            }
            while (res->hasNext()) {
                readNames.push_back(res->getNext()->getValue(0)->getValue<std::string>());
            }
        });
        reader.join();
    };
    FlakyCheckpointer checkpointer([&](main::ClientContext& clientContext) {
        return std::make_unique<CheckpointerWithReadBeforeApplyingShadowPages>(clientContext,
            readFunc);
    });
    checkpointer.setCheckpointer(*context);
    auto res = conn->query("CHECKPOINT;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(readRan);
    ASSERT_GT(numShadowedNamePages, 0u);
    ASSERT_TRUE(readError.empty()) << readError;
    ASSERT_EQ(readNames.size(), numRows);
    for (auto i = 0u; i < numRows; i++) {
        EXPECT_EQ(readNames[i], getName(i));
    }
}
#endif // __SINGLE_THREADED__

#ifndef __SINGLE_THREADED__
class CheckpointerWithReadAfterApplyingShadowPages final : public Checkpointer {
public:
    CheckpointerWithReadAfterApplyingShadowPages(main::ClientContext& clientContext,
        std::function<void()> readFunc)
        : Checkpointer(clientContext), readFunc(std::move(readFunc)) {}

    void logCheckpointAndApplyShadowPages(bool walRotated) override {
        Checkpointer::logCheckpointAndApplyShadowPages(walRotated);
        readFunc();
    }

private:
    std::function<void()> readFunc;
};

class CheckpointShadowWindowTest : public FlakyCheckpointerTest {
protected:
    static constexpr int64_t numInitialRows = 20000;
    static constexpr int64_t numRows = 120000;
    static constexpr int64_t numKeysToCheck = 3000;

    // Checkpoints numInitialRows rows, then commits rows up to numRows. The second batch grows
    // the hash index enough to split slots that hold keys from the first checkpoint, so the
    // next checkpoint rewrites slot pages those keys live on. With reopenBeforeGrowth, the
    // database is reopened after the first checkpoint, so the first batch is only reachable
    // through the on-disk index rather than the in-memory local storage.
    void setUpGrowth(const std::string& pkType, const std::string& partitionClause = "",
        bool reopenBeforeGrowth = false) {
        stringKeys = pkType == "STRING";
        const auto keyExpr = stringKeys ? std::string{"'k' + string(i)"} : std::string{"i"};
        const auto insertRows = [&](int64_t start, int64_t end) {
            return std::format(
                "UNWIND range({}, {}) AS i CREATE (:test {{id: {}, name: 'name_' + string(i)}});",
                start, end - 1, keyExpr);
        };
        const auto run = [&](const std::string& query) {
            auto result = conn->query(query);
            ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
        };
        const auto disableAutoCheckpoint = [&]() {
            run("CALL force_checkpoint_on_close=false;");
            run("CALL auto_checkpoint=false;");
        };
        disableAutoCheckpoint();
        run(std::format("CREATE NODE TABLE test(id {} PRIMARY KEY, name STRING){};", pkType,
            partitionClause));
        run(insertRows(0, numInitialRows));
        run("CHECKPOINT;");
        if (reopenBeforeGrowth) {
            createDBAndConn();
            disableAutoCheckpoint();
        }
        run(insertRows(numInitialRows, numRows));
    }

    std::string keyLiteral(int64_t key) const {
        return stringKeys ? std::format("'k{}'", key) : std::to_string(key);
    }

    bool lookupIsCorrect(main::Connection& readConn, int64_t key) const {
        auto result = readConn.query(
            std::format("MATCH (t:test) WHERE t.id = {} RETURN t.name;", keyLiteral(key)));
        return result->isSuccess() && result->hasNext() &&
               result->getNext()->getValue(0)->getValue<std::string>() ==
                   std::format("name_{}", key) &&
               !result->hasNext();
    }

    // Wrong lookups among the first numKeysToCheck keys of the checkpointed batch and of the
    // newly committed batch.
    std::array<size_t, 2> wrongLookups() const {
        main::Connection readConn{database.get()};
        std::array<size_t, 2> wrongKeys{};
        for (size_t batch = 0; batch < wrongKeys.size(); ++batch) {
            const auto start = batch == 0 ? 0 : numInitialRows;
            for (auto key = start; key < start + numKeysToCheck; ++key) {
                if (!lookupIsCorrect(readConn, key)) {
                    ++wrongKeys[batch];
                }
            }
        }
        return wrongKeys;
    }

    // Looks up keys on another connection right after the shadow pages are applied, before
    // the checkpoint returns (#1052). This pins the read to that point deterministically.
    void checkLookupsRightAfterShadowApply() {
        std::optional<std::array<size_t, 2>> wrongDuringCheckpoint;
        auto* context = getClientContext(*conn);
        FlakyCheckpointer checkpointer([&](main::ClientContext& clientContext) {
            return std::make_unique<CheckpointerWithReadAfterApplyingShadowPages>(clientContext,
                [&]() { wrongDuringCheckpoint = wrongLookups(); });
        });
        checkpointer.setCheckpointer(*context);
        auto result = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_TRUE(wrongDuringCheckpoint.has_value());
        EXPECT_EQ((*wrongDuringCheckpoint)[0], 0u)
            << "previously checkpointed keys after shadow apply";
        EXPECT_EQ((*wrongDuringCheckpoint)[1], 0u) << "newly committed keys after shadow apply";
        EXPECT_EQ(wrongLookups(), (std::array<size_t, 2>{})) << "after checkpoint completion";
    }

    // A reader thread looks up keys from both batches in a loop while the checkpoint runs, so
    // lookups race the shadow-page apply and the index publication on the paired-read lock.
    void checkLookupsLoopingAcrossCheckpoint() {
        std::atomic<bool> stop{false};
        std::atomic<bool> checkpointRunning{false};
        std::atomic<size_t> numLookups{0};
        std::atomic<size_t> numLookupsDuringCheckpoint{0};
        std::atomic<size_t> numWrong{0};
        std::thread reader([&]() {
            main::Connection readConn{database.get()};
            for (int64_t i = 0; !stop.load(); ++i) {
                const auto offset = i % numKeysToCheck;
                const auto key = i % 2 == 0 ? offset : numInitialRows + offset;
                const bool duringCheckpoint = checkpointRunning.load();
                if (!lookupIsCorrect(readConn, key)) {
                    ++numWrong;
                }
                ++numLookups;
                if (duringCheckpoint && checkpointRunning.load()) {
                    ++numLookupsDuringCheckpoint;
                }
            }
        });
        while (numLookups.load() == 0) {
            std::this_thread::yield();
        }
        checkpointRunning = true;
        auto result = conn->query("CHECKPOINT;");
        checkpointRunning = false;
        const auto lookupsAtCheckpointEnd = numLookups.load();
        while (numLookups.load() < lookupsAtCheckpointEnd + 100) {
            std::this_thread::yield();
        }
        stop = true;
        reader.join();
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_GT(numLookupsDuringCheckpoint.load(), 0u) << "no lookup overlapped the checkpoint";
        EXPECT_EQ(numWrong.load(), 0u) << "of " << numLookups.load() << " lookups";
    }

    // The lookup keys come from an UNWIND, so the lookup operator sees them as whole input
    // vectors (issue #1749). The ranges hold more keys than a vector does.
    std::string keyExpr() const { return stringKeys ? "'k' + string(k)" : "k"; }

    std::string batchedLookupQuery(int64_t firstKey, int64_t lastKey) const {
        return std::format("UNWIND range({}, {}) AS k MATCH (t:test) WHERE t.id = {} "
                           "RETURN count(*), count(CASE WHEN t.name = 'name_' + string(k) "
                           "THEN 1 ELSE NULL END);",
            firstKey, lastKey, keyExpr());
    }

    // Looks up every key in [firstKey, lastKey] in one query. A key exists when it is in
    // [0, numRows). Both the number of matches and the number of rows whose name matches the
    // key must be the number of existing keys.
    bool batchedLookupIsCorrect(main::Connection& readConn, int64_t firstKey,
        int64_t lastKey) const {
        const auto numExisting = std::max<int64_t>(0,
            std::min(lastKey, numRows - 1) - std::max<int64_t>(firstKey, 0) + 1);
        auto result = readConn.query(batchedLookupQuery(firstKey, lastKey));
        if (!result->isSuccess() || !result->hasNext()) {
            return false;
        }
        const auto tuple = result->getNext();
        return tuple->getValue(0)->getValue<int64_t>() == numExisting &&
               tuple->getValue(1)->getValue<int64_t>() == numExisting && !result->hasNext();
    }

    static constexpr int64_t numBatchedKeys = 5000;
    // Key ranges: checkpointed keys, keys committed after the first checkpoint, keys that run
    // past the last key (trailing misses) and keys that start below the first one (leading
    // misses spanning more than one vector).
    static std::array<std::pair<int64_t, int64_t>, 4> batchedRanges() {
        return {{{0, numBatchedKeys - 1}, {numInitialRows, numInitialRows + numBatchedKeys - 1},
            {numRows - numBatchedKeys / 2, numRows + numBatchedKeys / 2 - 1},
            {-numBatchedKeys / 2, numBatchedKeys / 2 - 1}}};
    }

    // The number of wrong batched lookups per range of batchedRanges().
    std::array<size_t, 4> wrongBatchedLookups() const {
        main::Connection readConn{database.get()};
        std::array<size_t, 4> wrongRanges{};
        const auto ranges = batchedRanges();
        for (size_t i = 0; i < ranges.size(); ++i) {
            if (!batchedLookupIsCorrect(readConn, ranges[i].first, ranges[i].second)) {
                ++wrongRanges[i];
            }
        }
        return wrongRanges;
    }

    bool planUsesQueryPrimaryKeyLookup() const {
        auto explain = conn->query("EXPLAIN " + batchedLookupQuery(0, numBatchedKeys - 1));
        return explain->isSuccess() &&
               explain->toString().find("QUERY_PRIMARY_KEY_LOOKUP") != std::string::npos;
    }

    // The keys of a MATCH by key are looked up for whole vectors, which needs the unwound key
    // group not to be flattened below the lookup.
    void checkBatchedPlan() const {
        auto explain = conn->query(std::format("EXPLAIN UNWIND range(0, {}) AS k "
                                               "MATCH (t:test) WHERE t.id = {} RETURN count(*);",
            numBatchedKeys - 1, keyExpr()));
        ASSERT_TRUE(explain->isSuccess()) << explain->getErrorMessage();
        const auto plan = explain->toString();
        ASSERT_NE(plan.find("QUERY_PRIMARY_KEY_LOOKUP"), std::string::npos) << plan;
        // Nothing in this plan needs a flat group, so the keys reach the lookup unflattened.
        EXPECT_EQ(plan.find("FLATTEN"), std::string::npos) << plan;
    }

    // Like checkLookupsRightAfterShadowApply, with whole batches of keys per query.
    void checkBatchedLookupsRightAfterShadowApply() {
        std::optional<std::array<size_t, 4>> wrongDuringCheckpoint;
        auto* context = getClientContext(*conn);
        FlakyCheckpointer checkpointer([&](main::ClientContext& clientContext) {
            return std::make_unique<CheckpointerWithReadAfterApplyingShadowPages>(clientContext,
                [&]() { wrongDuringCheckpoint = wrongBatchedLookups(); });
        });
        checkpointer.setCheckpointer(*context);
        auto result = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_TRUE(wrongDuringCheckpoint.has_value());
        EXPECT_EQ(*wrongDuringCheckpoint, (std::array<size_t, 4>{}))
            << "batched lookups after shadow apply";
        EXPECT_EQ(wrongBatchedLookups(), (std::array<size_t, 4>{}))
            << "batched lookups after checkpoint completion";
    }

    static constexpr auto threadDeadline = std::chrono::seconds(120);

    // Waits until done() holds. A regression that deadlocks fails the test with `what` instead of
    // hanging until the ctest timeout; the threads still running reference the caller's frame,
    // so the process aborts once the failure is reported.
    template<typename Done>
    static void waitWithinDeadline(const Done& done, const char* what) {
        const auto deadline = std::chrono::steady_clock::now() + threadDeadline;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                ADD_FAILURE() << "timed out after " << threadDeadline.count() << " s waiting for "
                              << what;
                std::fflush(nullptr);
                std::abort();
            }
            std::this_thread::yield();
        }
    }

    // A reader thread runs the i-th query (queryIsCorrect(readConn, i)) in a loop while the
    // checkpoint runs. Every query must be correct and at least one must overlap the checkpoint.
    // A query that overlaps it may start before it or end after it: probes wait for the node
    // group the checkpoint rewrites, so a batch rarely fits inside the checkpoint.
    void checkQueriesLoopingAcrossCheckpoint(
        const std::function<bool(main::Connection&, size_t)>& queryIsCorrect) {
        enum class Phase : uint8_t { BEFORE, RUNNING, AFTER };
        std::atomic<bool> stop{false};
        std::atomic<Phase> checkpointPhase{Phase::BEFORE};
        std::atomic<size_t> numLookups{0};
        std::atomic<size_t> numLookupsOverlappingCheckpoint{0};
        std::atomic<size_t> numWrong{0};
        std::atomic<bool> readerDone{false};
        std::thread reader([&]() {
            main::Connection readConn{database.get()};
            for (size_t i = 0; !stop.load(); ++i) {
                const auto phaseAtStart = checkpointPhase.load();
                if (!queryIsCorrect(readConn, i)) {
                    ++numWrong;
                }
                ++numLookups;
                if (phaseAtStart != Phase::AFTER && checkpointPhase.load() != Phase::BEFORE) {
                    ++numLookupsOverlappingCheckpoint;
                }
            }
            readerDone = true;
        });
        waitWithinDeadline([&]() { return numLookups.load() > 0; }, "the first query");
        checkpointPhase = Phase::RUNNING;
        auto result = conn->query("CHECKPOINT;");
        checkpointPhase = Phase::AFTER;
        const auto lookupsAtCheckpointEnd = numLookups.load();
        waitWithinDeadline([&]() { return numLookups.load() >= lookupsAtCheckpointEnd + 8; },
            "queries after the checkpoint");
        stop = true;
        waitWithinDeadline([&]() { return readerDone.load(); }, "the reader to finish");
        reader.join();
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(numWrong.load(), 0u) << "of " << numLookups.load() << " queries";
        EXPECT_GT(numLookupsOverlappingCheckpoint.load(), 0u)
            << "no query overlapped the checkpoint";
    }

    // Like checkLookupsLoopingAcrossCheckpoint, with whole batches of keys per query.
    void checkBatchedLookupsLoopingAcrossCheckpoint() {
        const auto ranges = batchedRanges();
        checkQueriesLoopingAcrossCheckpoint([&](main::Connection& readConn, size_t i) {
            const auto [firstKey, lastKey] = ranges[i % ranges.size()];
            return batchedLookupIsCorrect(readConn, firstKey, lastKey);
        });
    }

    // Read-only transactions also run concurrently with writers. A reader loops over batched
    // lookups while another connection commits deletes of checkpointed rows (which create the
    // version info of the chunked group the reader probes) and inserts of new rows (which
    // append to the node group's chunked groups). The reader's key ranges hold none of the
    // written keys, so their results are exact.
    void checkBatchedLookupsLoopingAcrossConcurrentWrites() {
        constexpr int64_t numWrites = 200;
        // Checkpointed keys outside every range of batchedRanges().
        constexpr int64_t firstDeletedKey = numBatchedKeys;
        static_assert(firstDeletedKey + numWrites <= numInitialRows);
        // New keys past every range of batchedRanges().
        constexpr int64_t firstInsertedKey = numRows + numBatchedKeys;
        std::atomic<bool> stop{false};
        std::atomic<bool> writing{false};
        std::atomic<size_t> numLookups{0};
        std::atomic<size_t> numLookupsDuringWrites{0};
        std::atomic<size_t> numWrong{0};
        std::atomic<bool> readerDone{false};
        std::thread reader([&]() {
            main::Connection readConn{database.get()};
            const auto ranges = batchedRanges();
            for (size_t i = 0; !stop.load(); ++i) {
                const auto [firstKey, lastKey] = ranges[i % ranges.size()];
                const bool duringWrites = writing.load();
                if (!batchedLookupIsCorrect(readConn, firstKey, lastKey)) {
                    ++numWrong;
                }
                ++numLookups;
                if (duringWrites && writing.load()) {
                    ++numLookupsDuringWrites;
                }
            }
            readerDone = true;
        });
        waitWithinDeadline([&]() { return numLookups.load() > 0; }, "the first batched lookup");
        writing = true;
        std::string writeError;
        for (int64_t i = 0; i < numWrites && writeError.empty(); ++i) {
            const auto newKey = firstInsertedKey + i;
            for (const auto& query : {std::format("MATCH (t:test) WHERE t.id = {} DELETE t;",
                                          keyLiteral(firstDeletedKey + i)),
                     std::format("CREATE (:test {{id: {}, name: 'name_{}'}});", keyLiteral(newKey),
                         newKey)}) {
                auto result = conn->query(query);
                if (!result->isSuccess()) {
                    writeError = query + ": " + result->getErrorMessage();
                    break;
                }
            }
        }
        writing = false;
        const auto lookupsAtWritesEnd = numLookups.load();
        waitWithinDeadline([&]() { return numLookups.load() >= lookupsAtWritesEnd + 4; },
            "batched lookups after the writes");
        stop = true;
        waitWithinDeadline([&]() { return readerDone.load(); }, "the reader to finish");
        reader.join();
        ASSERT_TRUE(writeError.empty()) << writeError;
        EXPECT_EQ(numWrong.load(), 0u) << "of " << numLookups.load() << " batched lookups";
        EXPECT_GT(numLookupsDuringWrites.load(), 0u) << "no lookup overlapped the writes";
        // The deleted keys are gone and the inserted ones are found.
        main::Connection readConn{database.get()};
        auto deleted = readConn.query(
            std::format("UNWIND range({}, {}) AS k MATCH (t:test) WHERE t.id = {} RETURN count(*);",
                firstDeletedKey, firstDeletedKey + numWrites - 1, keyExpr()));
        ASSERT_TRUE(deleted->isSuccess()) << deleted->getErrorMessage();
        EXPECT_EQ(deleted->getNext()->getValue(0)->getValue<int64_t>(), 0);
        auto inserted =
            readConn.query(batchedLookupQuery(firstInsertedKey, firstInsertedKey + numWrites - 1));
        ASSERT_TRUE(inserted->isSuccess()) << inserted->getErrorMessage();
        const auto tuple = inserted->getNext();
        EXPECT_EQ(tuple->getValue(0)->getValue<int64_t>(), numWrites);
        EXPECT_EQ(tuple->getValue(1)->getValue<int64_t>(), numWrites);
    }

    static constexpr int64_t numSources = 10;
    static constexpr int64_t numEdges = 500;
    static constexpr int64_t edgeKeyStride = numRows / numEdges;

    // Edges from a few source nodes to keys spread over both batches of `test`, so a query
    // over them fetches the targets with a lookup join on their internal IDs.
    void setUpInternalIDLookupJoin() {
        for (const auto& query : {std::string{"CREATE NODE TABLE src(id INT64 PRIMARY KEY);"},
                 std::string{"CREATE REL TABLE src_to(FROM src TO test);"},
                 std::format("UNWIND range(0, {}) AS i CREATE (:src {{id: i}});", numSources - 1),
                 std::format("UNWIND range(0, {}) AS k MATCH (s:src), (t:test) WHERE s.id = k % "
                             "{} AND t.id = k * {} CREATE (s)-[:src_to]->(t);",
                     numEdges - 1, numSources, edgeKeyStride)}) {
            auto result = conn->query(query);
            ASSERT_TRUE(result->isSuccess()) << query << ": " << result->getErrorMessage();
        }
    }

    static constexpr auto internalIDLookupJoinQuery =
        "MATCH (s:src)-[:src_to]->(t:test) RETURN count(*), count(CASE WHEN t.name = 'name_' + "
        "string(t.id) THEN 1 ELSE NULL END);";

    static bool internalIDLookupJoinIsCorrect(main::Connection& readConn) {
        auto result = readConn.query(internalIDLookupJoinQuery);
        if (!result->isSuccess() || !result->hasNext()) {
            return false;
        }
        const auto tuple = result->getNext();
        return tuple->getValue(0)->getValue<int64_t>() == numEdges &&
               tuple->getValue(1)->getValue<int64_t>() == numEdges && !result->hasNext();
    }

    // Grants a test the lock a node group holds over its chunked groups.
    struct NodeGroupLockAccess : NodeGroup {
        static SharedMutexUniqLock lockChunkedGroups(const NodeGroup& nodeGroup) {
            return (nodeGroup.*(&NodeGroupLockAccess::chunkedGroups)).lock();
        }
    };

    // While the test holds node group 0's chunked-groups lock, a primary-key lookup on another
    // thread must wait in its visibility check: the checkpoint frees the chunked groups that
    // check reads. A CHECKPOINT started meanwhile waits for the same lock; once it is released,
    // both finish (no lock-order cycle between the reader's index locks and the checkpointer's
    // node-group locks) and the lookup finds the row.
    void checkVisibilityCheckWaitsForNodeGroupLock(const ValueVector& keyVector,
        offset_t expectedOffset, bool checkpointMeanwhile) {
        if (checkpointMeanwhile) {
            // Commit a row, so the checkpoint has work and checkpoints node group 0.
            auto result = conn->query(std::format("CREATE (:test {{id: {}, name: 'extra'}});",
                keyLiteral(numRows + numBatchedKeys + numExtraRows++)));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        }
        auto readConn = std::make_unique<main::Connection>(database.get());
        ASSERT_TRUE(readConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* context = getClientContext(*readConn);
        auto* transaction = Transaction::Get(*context);
        const auto* tableEntry =
            catalog::Catalog::Get(*context)->getTableCatalogEntry(transaction, "test");
        auto& nodeTable =
            StorageManager::Get(*context)->getTable(tableEntry->getTableID())->cast<NodeTable>();
        std::atomic<bool> lookupDone{false};
        std::atomic<bool> checkpointDone{false};
        bool found = false;
        offset_t offset = INVALID_OFFSET;
        std::unique_ptr<main::QueryResult> checkpointResult;
        std::thread reader;
        std::thread checkpointer;
        {
            auto lock = NodeGroupLockAccess::lockChunkedGroups(*nodeTable.getNodeGroup(0));
            reader = std::thread([&]() {
                found = nodeTable.lookupPK(transaction, const_cast<ValueVector*>(&keyVector), 0,
                    offset);
                lookupDone = true;
            });
            if (checkpointMeanwhile) {
                checkpointer = std::thread([&]() {
                    checkpointResult = conn->query("CHECKPOINT;");
                    checkpointDone = true;
                });
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            EXPECT_FALSE(lookupDone.load())
                << "the lookup checked visibility without the node group's lock";
            EXPECT_FALSE(checkpointDone.load());
        }
        waitWithinDeadline([&]() { return lookupDone.load(); }, "the lookup");
        reader.join();
        if (checkpointMeanwhile) {
            waitWithinDeadline([&]() { return checkpointDone.load(); }, "the checkpoint");
            checkpointer.join();
            ASSERT_TRUE(checkpointResult->isSuccess()) << checkpointResult->getErrorMessage();
        }
        EXPECT_TRUE(found);
        EXPECT_EQ(offset, expectedOffset);
        ASSERT_TRUE(readConn->query("COMMIT;")->isSuccess());
    }

    offset_t getOffsetOfKey(int64_t key) const {
        auto result = conn->query(
            std::format("MATCH (t:test) WHERE t.id = {} RETURN offset(id(t));", keyLiteral(key)));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->getNext()->getValue(0)->getValue<int64_t>();
    }

    // One batch of millions of keys is running while the checkpoint applies its shadow pages.
    // It must finish with the exact result, and neither side may fail.
    void checkLargeBatchedLookupDuringCheckpoint() {
        constexpr int64_t numKeys = 2000000;
        std::atomic<bool> readerStarted{false};
        std::thread reader;
        std::string readError;
        int64_t numMatches = -1;
        int64_t numNameMatches = -1;
        auto* context = getClientContext(*conn);
        FlakyCheckpointer checkpointer([&](main::ClientContext& clientContext) {
            return std::make_unique<CheckpointerWithReadBeforeApplyingShadowPages>(clientContext,
                [&]() {
                    reader = std::thread([&]() {
                        main::Connection readConn{database.get()};
                        readerStarted = true;
                        auto res = readConn.query(batchedLookupQuery(0, numKeys - 1));
                        if (!res->isSuccess() || !res->hasNext()) {
                            readError = res->isSuccess() ? "no result" : res->getErrorMessage();
                            return;
                        }
                        const auto tuple = res->getNext();
                        numMatches = tuple->getValue(0)->getValue<int64_t>();
                        numNameMatches = tuple->getValue(1)->getValue<int64_t>();
                    });
                    waitWithinDeadline([&]() { return readerStarted.load(); },
                        "the reader to start");
                });
        });
        checkpointer.setCheckpointer(*context);
        auto result = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_TRUE(reader.joinable());
        reader.join();
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        ASSERT_TRUE(readError.empty()) << readError;
        EXPECT_EQ(numMatches, numRows);
        EXPECT_EQ(numNameMatches, numRows);
        EXPECT_EQ(wrongBatchedLookups(), (std::array<size_t, 4>{}));
    }

private:
    bool stringKeys = false;
    int64_t numExtraRows = 0;
};

TEST_F(CheckpointShadowWindowTest, Int64PrimaryKeyLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, StringPrimaryKeyLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("STRING");
    checkLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, PrimaryKeyLookupsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkLookupsLoopingAcrossCheckpoint();
}

// Partition children have their own storage managers and shadow files. Their staged index
// state must be published together with their pages, like the main database's.
TEST_F(CheckpointShadowWindowTest, PartitionChildLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2");
    checkLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, PartitionChildLookupsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2");
    checkLookupsLoopingAcrossCheckpoint();
}

// After a reopen, a child's first batch is only in its on-disk index. A child that never
// published its checkpoint kept the read headers it loaded at open over the slot pages the
// checkpoint rewrote, until the next reopen.
TEST_F(CheckpointShadowWindowTest, PartitionChildLookupsAfterCheckpointFollowingReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2", true /* reopenBeforeGrowth */);
    {
        auto result = conn->query("CHECKPOINT;");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    EXPECT_EQ(wrongLookups(), (std::array<size_t, 2>{})) << "after checkpoint";
    createDBAndConn();
    EXPECT_EQ(wrongLookups(), (std::array<size_t, 2>{})) << "after reopen";
}

TEST_F(CheckpointShadowWindowTest, Int64BatchedLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkBatchedPlan();
    checkBatchedLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, StringBatchedLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("STRING");
    checkBatchedPlan();
    checkBatchedLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, Int64BatchedLookupsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkBatchedLookupsLoopingAcrossCheckpoint();
}

TEST_F(CheckpointShadowWindowTest, StringBatchedLookupsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("STRING");
    checkBatchedLookupsLoopingAcrossCheckpoint();
}

// A partitioned table's lookup is not (necessarily) a QUERY_PRIMARY_KEY_LOOKUP plan. The result
// of the UNWIND-driven lookup must be right whatever plan it gets; the plan is recorded.
TEST_F(CheckpointShadowWindowTest, PartitionChildBatchedLookupRightAfterShadowApply) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2");
    RecordProperty("partitioned_lookup_uses_query_primary_key_lookup",
        planUsesQueryPrimaryKeyLookup() ? "true" : "false");
    checkBatchedLookupsRightAfterShadowApply();
}

TEST_F(CheckpointShadowWindowTest, PartitionChildBatchedLookupsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2");
    checkBatchedLookupsLoopingAcrossCheckpoint();
}

TEST_F(CheckpointShadowWindowTest, PartitionChildBatchedLookupsAfterCheckpointFollowingReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64", " PARTITION BY HASH(id) PARTITIONS 2", true /* reopenBeforeGrowth */);
    {
        auto result = conn->query("CHECKPOINT;");
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    EXPECT_EQ(wrongBatchedLookups(), (std::array<size_t, 4>{})) << "after checkpoint";
    createDBAndConn();
    EXPECT_EQ(wrongBatchedLookups(), (std::array<size_t, 4>{})) << "after reopen";
}

TEST_F(CheckpointShadowWindowTest, Int64BatchedLookupDuringLongCheckpointCompletes) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkLargeBatchedLookupDuringCheckpoint();
}

TEST_F(CheckpointShadowWindowTest, StringBatchedLookupDuringLongCheckpointCompletes) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("STRING");
    checkLargeBatchedLookupDuringCheckpoint();
}

TEST_F(CheckpointShadowWindowTest, Int64BatchedLookupsLoopingAcrossConcurrentWrites) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    checkBatchedLookupsLoopingAcrossConcurrentWrites();
}

TEST_F(CheckpointShadowWindowTest, StringBatchedLookupsLoopingAcrossConcurrentWrites) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("STRING");
    checkBatchedLookupsLoopingAcrossConcurrentWrites();
}

// A lookup join on internal IDs checks visibility without an index probe; it races the
// checkpoint the same way.
TEST_F(CheckpointShadowWindowTest, InternalIDLookupJoinsLoopingAcrossCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    setUpInternalIDLookupJoin();
    auto explain = conn->query(std::string{"EXPLAIN "} + internalIDLookupJoinQuery);
    ASSERT_TRUE(explain->isSuccess()) << explain->getErrorMessage();
    ASSERT_NE(explain->toString().find("QUERY_PRIMARY_KEY_LOOKUP"), std::string::npos)
        << explain->toString();
    checkQueriesLoopingAcrossCheckpoint(
        [](main::Connection& readConn, size_t) { return internalIDLookupJoinIsCorrect(readConn); });
    main::Connection readConn{database.get()};
    EXPECT_TRUE(internalIDLookupJoinIsCorrect(readConn));
}

// Deterministic: a key in the checkpointed batch (on-disk index), one committed after it
// (in-memory index part) and an internal ID, each with and without a concurrent CHECKPOINT.
TEST_F(CheckpointShadowWindowTest, PrimaryKeyVisibilityCheckWaitsForNodeGroupLock) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    setUpGrowth("INT64");
    auto* memoryManager = MemoryManager::Get(*getClientContext(*conn));
    const auto tableID = catalog::Catalog::Get(*getClientContext(*conn))
                             ->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, "test")
                             ->getTableID();
    for (const bool checkpointMeanwhile : {false, true}) {
        for (const auto key : {int64_t{7}, numInitialRows + 7}) {
            ValueVector keyVector(LogicalType::INT64(), memoryManager);
            keyVector.state = DataChunkState::getSingleValueDataChunkState();
            keyVector.setValue<int64_t>(0, key);
            checkVisibilityCheckWaitsForNodeGroupLock(keyVector, getOffsetOfKey(key),
                checkpointMeanwhile);
        }
        const auto offset = getOffsetOfKey(numInitialRows + 11);
        ValueVector idVector(LogicalType::INTERNAL_ID(), memoryManager);
        idVector.state = DataChunkState::getSingleValueDataChunkState();
        idVector.setValue<nodeID_t>(0, nodeID_t{offset, tableID});
        checkVisibilityCheckWaitsForNodeGroupLock(idVector, offset, checkpointMeanwhile);
    }
}
#endif // __SINGLE_THREADED__

// Read-only transactions are not blocked by a checkpoint, so a checkpoint can run between two
// vectors of the same table scan. It merges the node group's chunked groups into a single
// persistent one and rewrites its column chunk metadata, while the scan state still holds the
// chunked group index and the metadata from before the checkpoint. The scan must pick up the
// checkpointed state instead of reading the new pages with stale metadata (which returns e.g.
// strings assembled from the wrong dictionary offsets).
class ScanAcrossCheckpointTest : public FlakyCheckpointerTest {
public:
    static constexpr uint64_t NUM_PERSISTENT_ROWS = 5000;
    static constexpr uint64_t NUM_ROWS = 10000;

    static std::string getName(uint64_t id) {
        return std::format("string value {} {}", id, std::string(20 + id % 50, 'x'));
    }

    void insertRows(uint64_t start, uint64_t end) {
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        for (auto id = start; id < end; id++) {
            auto res =
                conn->query(std::format("CREATE (:test {{id: {}, name: '{}'}});", id, getName(id)));
            ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        }
        ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    }

    // Scans `test` in a read-only transaction and checkpoints after `numScansBeforeCheckpoint`
    // vectors have been scanned.
    void scanAcrossCheckpoint(uint64_t numScansBeforeCheckpoint) {
        if (inMemMode || systemConfig->checkpointThreshold == 0) {
            GTEST_SKIP();
        }
        conn->query("CALL force_checkpoint_on_close=false;");
        conn->query("CALL auto_checkpoint=false;");
        ASSERT_TRUE(
            conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
        // One persistent chunked group, followed by committed rows that are still in memory.
        insertRows(0, NUM_PERSISTENT_ROWS);
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        insertRows(NUM_PERSISTENT_ROWS, NUM_ROWS);

        auto readConn = std::make_unique<main::Connection>(database.get());
        ASSERT_TRUE(readConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
        auto* context = getClientContext(*readConn);
        auto* transaction = Transaction::Get(*context);
        const auto* tableEntry =
            catalog::Catalog::Get(*context)->getTableCatalogEntry(transaction, "test");
        auto& nodeTable =
            StorageManager::Get(*context)->getTable(tableEntry->getTableID())->cast<NodeTable>();
        ASSERT_GT(nodeTable.getNodeGroup(0)->getNumChunkedGroups(), 1u);

        auto* memoryManager = MemoryManager::Get(*context);
        std::vector<LogicalType> types;
        types.push_back(LogicalType::INT64());
        types.push_back(LogicalType::STRING());
        auto dataChunk = Table::constructDataChunk(memoryManager, std::move(types));
        ValueVector nodeIDVector(LogicalType::INTERNAL_ID(), memoryManager);
        nodeIDVector.state = dataChunk.state;
        std::vector<ValueVector*> outVectors{&dataChunk.getValueVectorMutable(0),
            &dataChunk.getValueVectorMutable(1)};
        NodeTableScanState scanState(&nodeIDVector, outVectors, dataChunk.state);
        scanState.setToTable(transaction, &nodeTable,
            {tableEntry->getColumnID("id"), tableEntry->getColumnID("name")}, {});
        scanState.source = TableScanSource::COMMITTED;
        scanState.nodeGroupIdx = 0;
        nodeTable.initScanState(transaction, scanState);

        std::vector<bool> scanned(NUM_ROWS, false);
        uint64_t numRowsScanned = 0;
        uint64_t numScans = 0;
        while (true) {
            if (numScans == numScansBeforeCheckpoint) {
                auto res = conn->query("CHECKPOINT;");
                ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
                ASSERT_EQ(nodeTable.getNodeGroup(0)->getNumChunkedGroups(), 1u);
            }
            if (!nodeTable.scan(transaction, scanState)) {
                break;
            }
            numScans++;
            const auto& selVector = dataChunk.state->getSelVector();
            for (auto i = 0u; i < selVector.getSelSize(); i++) {
                const auto pos = selVector[i];
                const auto id = static_cast<uint64_t>(outVectors[0]->getValue<int64_t>(pos));
                ASSERT_LT(id, NUM_ROWS);
                ASSERT_FALSE(scanned[id]) << "row " << id << " was scanned twice";
                scanned[id] = true;
                ASSERT_EQ(outVectors[1]->getValue<string_t>(pos).getAsString(), getName(id));
                numRowsScanned++;
            }
        }
        ASSERT_GT(numScans, numScansBeforeCheckpoint);
        ASSERT_EQ(numRowsScanned, NUM_ROWS);
        ASSERT_TRUE(readConn->query("COMMIT;")->isSuccess());
    }
};

// The checkpoint runs while the scan is in the persistent chunked group.
TEST_F(ScanAcrossCheckpointTest, CheckpointWhileScanningPersistentGroup) {
    scanAcrossCheckpoint(1);
}

// The checkpoint runs while the scan is in a committed in-memory chunked group, which no longer
// exists afterwards.
TEST_F(ScanAcrossCheckpointTest, CheckpointWhileScanningInMemoryGroup) {
    scanAcrossCheckpoint(NUM_PERSISTENT_ROWS / DEFAULT_VECTOR_CAPACITY + 2);
}

// ─────────────────────────────────────────────────────────────────────────────
// ReviewFixesTest
// Targeted regression tests for the three fixes made in response to adsharma's
// review comments on PR #332 (feat: non-blocking concurrent checkpoint).
// ─────────────────────────────────────────────────────────────────────────────
class ReviewFixesTest : public PrivateGraphTest {
protected:
    std::string getInputDir() override { return "empty"; }

    void SetUp() override {
        BaseGraphTest::SetUp();
        createDBAndConn();
    }
};

// Fix #1 – lastTimestamp data race
// ─────────────────────────────────────────────────────────────────────────────
// A write transaction committed while the checkpoint drain is waiting for it must be included in
// the checkpoint: the snapshot timestamp is read only after the drain.
TEST_F(ReviewFixesTest, CheckpointDrainWaitsForInFlightWrite) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL enable_multi_writes=true;");
    conn->query("CREATE NODE TABLE drain_test(id INT64 PRIMARY KEY);");

    // Pre-load N committed rows so the table is non-trivial.
    const int N = 20;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:drain_test {{id: {}}});", i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Open a write transaction on a second connection and hold it so the
    // checkpoint drain loop is forced to wait.
    auto conn2 = std::make_unique<lbug::main::Connection>(database.get());
    conn2->query("BEGIN TRANSACTION;");
    auto r2 = conn2->query(std::format("CREATE (:drain_test {{id: {}}});", N));
    ASSERT_TRUE(r2->isSuccess()) << r2->getErrorMessage();

    // Start the checkpoint on a background thread.  It will block at the drain
    // step waiting for conn2's write transaction to leave.
    std::promise<bool> ckptOk;
    auto ckptFuture = ckptOk.get_future();
    std::thread ckptThread([&]() {
        auto r = conn->query("CHECKPOINT;");
        ckptOk.set_value(r->isSuccess());
    });

    // Give the checkpoint thread time to reach the drain phase.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    // Commit the held write — this unblocks the drain.  The checkpoint must
    // then snapshot lastTimestamp *after* this commit is visible.
    conn2->query("COMMIT;");

    ASSERT_TRUE(ckptFuture.get()) << "CHECKPOINT failed";
    ckptThread.join();

    // conn2 holds a raw pointer to `database`; reset it before createDBAndConn()
    // destroys the database, otherwise the conn2 destructor accesses freed memory.
    r2.reset();
    conn2.reset();

    // On reload only checkpointed data is present (WAL has been rotated/cleared).
    // All N+1 rows must be visible because the final commit landed during the drain, and the
    // snapshot timestamp is read after the drain sees it.
    createDBAndConn();
    auto res = conn->query("MATCH (n:drain_test) RETURN count(n) AS c;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    const auto count = res->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_EQ(count, N + 1) << "Row committed during the checkpoint drain must survive checkpoint";
}

TEST_F(ReviewFixesTest, CheckpointUsesMatchingCatalogForMainAndDefaultGraph) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;"));
    auto createGraph = conn->query("CREATE GRAPH ratatouille ANY;");
    ASSERT_TRUE(createGraph->isSuccess()) << createGraph->getErrorMessage();

    auto checkpoint = conn->query("CHECKPOINT;");
    ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->getErrorMessage();
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));

    checkpoint.reset();
    createGraph.reset();
    createDBAndConn();
    auto useGraph = conn->query("USE GRAPH ratatouille;");
    ASSERT_TRUE(useGraph->isSuccess()) << useGraph->getErrorMessage();
    auto showTables = conn->query("CALL SHOW_TABLES() RETURN count(*)");
    ASSERT_TRUE(showTables->isSuccess()) << showTables->getErrorMessage();
    ASSERT_EQ(showTables->getNext()->getValue(0)->getValue<int64_t>(), 2);
    showTables.reset();
    useGraph.reset();

    auto readOnlyConfig = *systemConfig;
    readOnlyConfig.readOnly = true;
    auto graphPath = StorageUtils::getGraphPath(databasePath, "ratatouille");
    conn.reset();
    database.reset();

    auto graphDatabase = std::make_unique<main::Database>(graphPath, readOnlyConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto graphTables = graphConnection->query("CALL SHOW_TABLES() RETURN count(*)");
    ASSERT_TRUE(graphTables->isSuccess()) << graphTables->getErrorMessage();
    ASSERT_EQ(graphTables->getNext()->getValue(0)->getValue<int64_t>(), 2);
}

TEST_F(ReviewFixesTest, ReadOnlyOpenAllowsEmptyGraphWAL) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH readonly_graph ANY;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "readonly_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);

    conn.reset();
    database.reset();
    std::ofstream(graphWALPath).close();
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    ASSERT_EQ(std::filesystem::file_size(graphWALPath), 0);
    auto readOnlyConfig = *systemConfig;
    readOnlyConfig.readOnly = true;
    auto readOnlyDatabase = std::make_unique<main::Database>(databasePath, readOnlyConfig);
    auto readOnlyConnection = std::make_unique<main::Connection>(readOnlyDatabase.get());
    auto result = readOnlyConnection->query("USE GRAPH readonly_graph;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    result = readOnlyConnection->query("CALL SHOW_TABLES() RETURN count(*);");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_TRUE(std::filesystem::exists(graphWALPath));
}

// Fix #2 – remove const_cast from NodeGroup::checkpointInMemOnly and
//            NodeGroup::scanAllInsertedAndVersions
// ─────────────────────────────────────────────────────────────────────────────
// Before the fix, InMemChunkedNodeGroup::flush() and
// ChunkedNodeGroup::scanCommitted() took Transaction*, forcing const_casts at
// the call site.  The parameters are now const Transaction*.
//
// The test verifies end-to-end correctness of the in-memory checkpoint path:
// rows that exist only in RAM at checkpoint time must be flushed to disk and
// survive a database reopen.
TEST_F(ReviewFixesTest, CheckpointInMemOnlyDataIntegrity) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE inmem_test(id INT64 PRIMARY KEY, val STRING);");

    // Insert enough rows to span multiple in-memory node groups so both
    // checkpointInMemOnly (flush) and scanAllInsertedAndVersions paths are hit.
    const int N = 300;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:inmem_test {{id: {}, val: 'v{}'}});", i, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // All rows are still in-memory (this is the first ever checkpoint).
    {
        auto ckptRes = conn->query("CHECKPOINT;");
        ASSERT_TRUE(ckptRes->isSuccess()) << ckptRes->getErrorMessage();
        // ckptRes destroyed here — before createDBAndConn() resets the database —
        // so the FactorizedTable it holds is freed while the allocator is still alive.
    }

    createDBAndConn();
    auto res = conn->query("MATCH (n:inmem_test) RETURN count(n) AS c;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), N)
        << "In-memory rows must survive checkpoint + reopen";

    // Spot-check a specific row to verify scanCommitted correctness.
    res = conn->query("MATCH (n:inmem_test) WHERE n.id = 42 RETURN n.val;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<std::string>(), "v42");
}

// Fix #3 – guard vacuumColumnIDs under schemaMtx
// ─────────────────────────────────────────────────────────────────────────────
// NodeTable::checkpoint() called tableEntry->vacuumColumnIDs() after the write
// gate was released but without holding schemaMtx.  Concurrent reader threads
// iterate the same column-ID set under schemaMtx, creating a data race.
// The fix wraps vacuumColumnIDs in a unique_lock on schemaMtx.
//
// This stress test runs concurrent MATCH queries while CHECKPOINT (which calls
// vacuumColumnIDs) is in progress.  A crash or wrong count indicates the race
// is still present; without the fix this frequently trips TSAN or produces
// heap corruption under sanitizers.
#ifndef __SINGLE_THREADED__
TEST_F(ReviewFixesTest, ConcurrentReadsDuringCheckpointVacuum) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE vacuum_test(id INT64 PRIMARY KEY, name STRING);");

    const int N = 500;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:vacuum_test {{id: {}, name: 'n{}'}});", i, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Reader threads run continuous MATCH count queries.  If vacuumColumnIDs
    // races with schemaMtx iteration the count will be wrong or the process
    // will crash.
    std::atomic<bool> stop{false};
    std::vector<std::string> errors;
    std::mutex errorsMtx;

    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&]() {
            auto rConn = std::make_unique<lbug::main::Connection>(database.get());
            while (!stop.load(std::memory_order_acquire)) {
                auto r = rConn->query("MATCH (n:vacuum_test) RETURN count(n) AS c;");
                if (!r->isSuccess()) {
                    std::lock_guard<std::mutex> lk{errorsMtx};
                    errors.push_back("query failed: " + r->getErrorMessage());
                    return;
                }
                auto cnt = r->getNext()->getValue(0)->getValue<int64_t>();
                if (cnt != N) {
                    std::lock_guard<std::mutex> lk{errorsMtx};
                    errors.push_back(std::format("wrong count: got {} expected {}", cnt, N));
                    return;
                }
            }
        });
    }

    // Let the readers warm up, then trigger the checkpoint that calls vacuumColumnIDs.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto ckptRes = conn->query("CHECKPOINT;");
    ASSERT_TRUE(ckptRes->isSuccess()) << ckptRes->getErrorMessage();

    stop.store(true, std::memory_order_release);
    for (auto& t : readers) {
        t.join();
    }

    std::lock_guard<std::mutex> lk{errorsMtx};
    EXPECT_TRUE(errors.empty()) << "Reader errors during checkpoint: " << errors.front();
}

// A parked read-only transaction keeps its snapshot across CHECKPOINT: the checkpoint
// succeeds promptly while the reader is open (readers never block it) and retains the
// version data the reader still needs instead of wiping it.
TEST_F(ReviewFixesTest, ReadOnlySnapshotSurvivesCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);");
    conn->query("CREATE REL TABLE K(FROM P TO P);");
    for (const int id : {1, 2, 3, 4, 6}) {
        auto r = conn->query(std::format("CREATE (:P {{id: {}, v: 0}});", id));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }
    auto setup =
        conn->query("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K]->(b);");
    ASSERT_TRUE(setup->isSuccess()) << setup->getErrorMessage();
    // Deleted before the reader begins: gone from every snapshot below.
    ASSERT_TRUE(conn->query("MATCH (p:P) WHERE p.id = 4 DELETE p;")->isSuccess());

    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    readerConn->query("BEGIN TRANSACTION READ ONLY;");
    auto queryState = [&](const std::string& query) {
        auto res = readerConn->query(query);
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<std::string> out;
        if (res->isSuccess()) {
            while (res->hasNext()) {
                auto row = res->getNext();
                std::string rendered;
                for (auto i = 0u; i < row->len(); i++) {
                    if (i > 0) {
                        rendered += "|";
                    }
                    rendered += row->getValue(i)->toString();
                }
                out.push_back(rendered);
            }
        }
        return out;
    };
    auto readNodes = [&]() { return queryState("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;"); };
    auto readEdges = [&]() {
        return queryState("MATCH (a:P)-[:K]->(b:P) RETURN a.id, b.id ORDER BY a.id, b.id;");
    };
    auto lookupV = [&](int64_t id) {
        return queryState(std::format("MATCH (p:P) WHERE p.id = {} RETURN p.v;", id));
    };
    const auto snapshotNodes = readNodes();
    ASSERT_EQ(snapshotNodes.size(), 4u);
    const auto snapshotEdges = readEdges();
    ASSERT_EQ(snapshotEdges.size(), 1u);

    // Committed after the reader began: node insert, node update, rel insert, and a delete
    // in the delete-after-begin direction. All invisible to the reader's snapshot. The
    // deleted row carries no edges so rel-structure traversal stays comparable.
    ASSERT_TRUE(conn->query("CREATE (:P {id: 5, v: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P) WHERE p.id = 3 SET p.v = 7;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:P), (b:P) WHERE a.id = 3 AND b.id = 1 CREATE (a)-[:K]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P) WHERE p.id = 6 DELETE p;")->isSuccess());
    EXPECT_EQ(readNodes(), snapshotNodes) << "Committed writes leaked into the open read snapshot";

    // The checkpoint proceeds while the reader is open and must not destroy its snapshot.
    // Rel-structure traversal of the post-begin edge is a known follow-up gap (CSR index
    // rebuilds carry no timestamps), so edge assertions below pin stability of pre-begin
    // edges only; node rows assert exact snapshot identity.
    const auto ckptStart = std::chrono::steady_clock::now();
    auto ckptRes = conn->query("CHECKPOINT;");
    const auto ckptElapsed = std::chrono::steady_clock::now() - ckptStart;
    ASSERT_TRUE(ckptRes->isSuccess()) << ckptRes->getErrorMessage();
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(ckptElapsed).count(), 10000)
        << "CHECKPOINT stalled on an open reader";
    EXPECT_EQ(readNodes(), snapshotNodes) << "CHECKPOINT destroyed the open read-only snapshot";
    EXPECT_EQ(lookupV(6), std::vector<std::string>{"0"})
        << "Retained delete marker lost across CHECKPOINT";
    EXPECT_EQ(lookupV(5), std::vector<std::string>{})
        << "Post-begin insert leaked into the retained snapshot";
    const auto edgesAfterCkpt = readEdges();
    for (const auto& edge : snapshotEdges) {
        EXPECT_TRUE(
            std::find(edgesAfterCkpt.begin(), edgesAfterCkpt.end(), edge) != edgesAfterCkpt.end())
            << "Pre-begin edge vanished across CHECKPOINT: " << edge;
    }

    // Retention is stable across consecutive checkpoints with the reader still open.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_EQ(readNodes(), snapshotNodes) << "Second CHECKPOINT broke the retained snapshot";

    EXPECT_TRUE(readerConn->query("COMMIT;")->isSuccess());

    // Sanity: a fresh snapshot observes all committed writes.
    const auto latestNodes = readNodes();
    ASSERT_EQ(latestNodes.size(), 4u);
    EXPECT_TRUE(std::find(latestNodes.begin(), latestNodes.end(), "1|0") != latestNodes.end());
    EXPECT_TRUE(std::find(latestNodes.begin(), latestNodes.end(), "2|0") != latestNodes.end());
    EXPECT_TRUE(std::find(latestNodes.begin(), latestNodes.end(), "3|7") != latestNodes.end());
    EXPECT_TRUE(std::find(latestNodes.begin(), latestNodes.end(), "5|0") != latestNodes.end());
    const auto latestEdges = readEdges();
    ASSERT_EQ(latestEdges.size(), 2u);
    EXPECT_EQ(latestEdges[0], "1|2");
    EXPECT_EQ(latestEdges[1], "3|1");

    readerConn.reset();
}

// Rel-structure companion to the node-table retention test above: checkpoints proceed
// under an open reader over rel tables without stalling or corrupting, pre-begin rels
// stay traversable, and fresh snapshots observe post-begin rel writes exactly. Rel data
// columns live in CSR groups whose rebuilds carry no per-row timestamps, so snapshot
// values of post-begin rel writes are a follow-up gap: only pre-begin rel presence is
// pinned here, never post-begin visibility in either direction.
TEST_F(ReviewFixesTest, ReadOnlySnapshotSurvivesCheckpointRelData) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE R(id INT64 PRIMARY KEY, v INT64);");
    conn->query("CREATE REL TABLE E(FROM R TO R, w INT64);");
    for (int i = 1; i <= 3; ++i) {
        auto r = conn->query(std::format("CREATE (:R {{id: {}, v: 0}});", i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }
    auto setup =
        conn->query("MATCH (a:R), (b:R) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:E {w: 10}]->(b);");
    ASSERT_TRUE(setup->isSuccess()) << setup->getErrorMessage();

    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    readerConn->query("BEGIN TRANSACTION READ ONLY;");
    auto queryState = [&](const std::string& query) {
        auto res = readerConn->query(query);
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<std::string> out;
        if (res->isSuccess()) {
            while (res->hasNext()) {
                auto row = res->getNext();
                std::string rendered;
                for (auto i = 0u; i < row->len(); i++) {
                    if (i > 0) {
                        rendered += "|";
                    }
                    rendered += row->getValue(i)->toString();
                }
                out.push_back(rendered);
            }
        }
        return out;
    };
    auto readRels = [&]() {
        return queryState("MATCH (a:R)-[e:E]->(b:R) RETURN a.id, b.id, e.w ORDER BY a.id, b.id;");
    };
    const auto snapshot = readRels();
    ASSERT_EQ(snapshot.size(), 1u);
    ASSERT_EQ(snapshot[0], "1|2|10");

    ASSERT_TRUE(conn->query("MATCH (a:R)-[e:E]->(b:R) WHERE a.id = 1 AND b.id = 2 SET e.w = 30;")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:R), (b:R) WHERE a.id = 2 AND b.id = 3 "
                            "CREATE (a)-[:E {w: 20}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:R) WHERE p.id = 1 SET p.v = 5;")->isSuccess());

    // Structural presence only (source|dest prefix): property values of post-begin
    // writes are not snapshot-stable until CSR groups retain per-row versions.
    auto hasStructure = [](const std::vector<std::string>& rows, const std::string& prefix) {
        return std::find_if(rows.begin(), rows.end(),
                   [&](const std::string& row) { return row.rfind(prefix, 0) == 0; }) != rows.end();
    };
    auto ckptRes = conn->query("CHECKPOINT;");
    ASSERT_TRUE(ckptRes->isSuccess()) << ckptRes->getErrorMessage();
    EXPECT_TRUE(hasStructure(readRels(), "1|2|")) << "Pre-begin rel vanished across CHECKPOINT";
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_TRUE(hasStructure(readRels(), "1|2|"))
        << "Pre-begin rel vanished across the second CHECKPOINT";

    EXPECT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    const auto latest = readRels();
    ASSERT_EQ(latest.size(), 2u);
    EXPECT_EQ(latest[0], "1|2|30");
    EXPECT_EQ(latest[1], "2|3|20");

    readerConn.reset();
}

// A parked CSR (rel) reader keeps its exact snapshot across CHECKPOINT: rel structure,
// property values, and both visibility directions (post-begin insert/update invisible,
// post-begin delete still visible). The CSR header/index rebuild carries no timestamps,
// so without retention the post-checkpoint re-resolution observes the merged state.
TEST_F(ReviewFixesTest, ReadOnlySnapshotSurvivesCheckpointCSR) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE CSR_R(id INT64 PRIMARY KEY);");
    conn->query("CREATE REL TABLE CSR_E(FROM CSR_R TO CSR_R, w INT64);");
    for (int i = 1; i <= 3; ++i) {
        auto r = conn->query(std::format("CREATE (:CSR_R {{id: {}}});", i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }
    ASSERT_TRUE(conn->query("MATCH (a:CSR_R), (b:CSR_R) WHERE a.id = 1 AND b.id = 2 "
                            "CREATE (a)-[:CSR_E {w: 10}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:CSR_R), (b:CSR_R) WHERE a.id = 2 AND b.id = 3 "
                            "CREATE (a)-[:CSR_E {w: 20}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    readerConn->query("BEGIN TRANSACTION READ ONLY;");
    auto queryState = [&](const std::string& query) {
        auto res = readerConn->query(query);
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<std::string> out;
        if (res->isSuccess()) {
            while (res->hasNext()) {
                auto row = res->getNext();
                std::string rendered;
                for (auto i = 0u; i < row->len(); i++) {
                    if (i > 0) {
                        rendered += "|";
                    }
                    rendered += row->getValue(i)->toString();
                }
                out.push_back(rendered);
            }
        }
        return out;
    };
    auto readRels = [&]() {
        return queryState("MATCH (a:CSR_R)-[e:CSR_E]->(b:CSR_R) RETURN a.id, b.id, e.w "
                          "ORDER BY a.id, b.id;");
    };
    const std::vector<std::string> snapshot{"1|2|10", "2|3|20"};
    EXPECT_EQ(readRels(), snapshot);

    // Committed after the reader began: rel update, rel insert, rel delete.
    ASSERT_TRUE(conn->query("MATCH (a:CSR_R)-[e:CSR_E]->(b:CSR_R) WHERE a.id = 1 AND b.id = 2 "
                            "SET e.w = 30;")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:CSR_R), (b:CSR_R) WHERE a.id = 1 AND b.id = 3 "
                            "CREATE (a)-[:CSR_E {w: 40}]->(b);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (a:CSR_R)-[e:CSR_E]->(b:CSR_R) WHERE a.id = 2 AND b.id = 3 "
                            "DELETE e;")
                    ->isSuccess());
    EXPECT_EQ(readRels(), snapshot) << "Committed rel writes leaked pre-checkpoint";

    const auto ckptStart = std::chrono::steady_clock::now();
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - ckptStart)
                  .count(),
        10000)
        << "CHECKPOINT stalled on an open reader";
    EXPECT_EQ(readRels(), snapshot) << "CHECKPOINT destroyed the parked CSR snapshot";

    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_EQ(readRels(), snapshot) << "Second CHECKPOINT broke the retained CSR snapshot";

    EXPECT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    EXPECT_EQ(readRels(), (std::vector<std::string>{"1|2|30", "1|3|40"}))
        << "Fresh snapshot must observe all committed rel writes exactly";

    readerConn.reset();
}

// WAL retirement follows the same snapshot horizon that gates version collapse: a parked
// read-only transaction pins the WAL (segments newer than the horizon survive while it is
// open) and the WAL is retired once it closes. Every checkpoint below succeeds promptly;
// readers never block checkpoints.
TEST_F(ReviewFixesTest, WALRetirementPinnedByParkedReader) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE W(id INT64 PRIMARY KEY, v INT64);");
    ASSERT_TRUE(conn->query("CREATE (:W {id: 1, v: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    auto readRows = [&]() {
        auto res = readerConn->query("MATCH (p:W) RETURN p.id, p.v ORDER BY p.id;");
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<std::string> out;
        if (res->isSuccess()) {
            while (res->hasNext()) {
                auto row = res->getNext();
                out.push_back(row->getValue(0)->toString() + "|" + row->getValue(1)->toString());
            }
        }
        return out;
    };
    const std::vector<std::string> snapshot{"1|0"};
    EXPECT_EQ(readRows(), snapshot);

    // Committed after the reader began: newer than the horizon, so the WAL holding its
    // commit record must survive checkpoints while the reader is open.
    ASSERT_TRUE(conn->query("MATCH (p:W) WHERE p.id = 1 SET p.v = 7;")->isSuccess());

    const auto activeWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto frozenWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    ASSERT_TRUE(std::filesystem::exists(activeWALPath))
        << "Test setup produced no active WAL; the pin has nothing to retain";

    // Pinned checkpoint: succeeds promptly, snapshot stable, WAL survives.
    const auto ckptStart = std::chrono::steady_clock::now();
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - ckptStart)
                  .count(),
        10000)
        << "CHECKPOINT stalled on an open reader";
    EXPECT_EQ(readRows(), snapshot) << "CHECKPOINT destroyed the parked snapshot";
    EXPECT_TRUE(std::filesystem::exists(activeWALPath))
        << "WAL retired while a parked reader still pins the horizon";
    EXPECT_FALSE(std::filesystem::exists(frozenWALPath))
        << "Pinned checkpoint must skip rotation, leaving no frozen WAL behind";

    // Pin observability: the horizon names the parked reader while it is open.
    {
        auto* txnManager = getTransactionManager(*database);
        const auto pin = txnManager->snapshotHorizonInfo();
        EXPECT_NE(pin.horizon, INVALID_TRANSACTION);
        EXPECT_NE(pin.pinningTxnID, INVALID_TRANSACTION);
        EXPECT_GE(pin.openTxnCount, 1u);
        EXPECT_GT(std::filesystem::file_size(activeWALPath), 0u)
            << "Pinned WAL must hold the post-horizon commit records";
    }

    // Second pinned checkpoint: still succeeds (no frozen-WAL-pending failure) and the
    // snapshot and WAL stay put.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_EQ(readRows(), snapshot) << "Second pinned CHECKPOINT broke the parked snapshot";
    EXPECT_TRUE(std::filesystem::exists(activeWALPath))
        << "WAL retired while a parked reader still pins the horizon";

    EXPECT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    readerConn.reset();

    // The pin clears once the reader closes.
    {
        auto* txnManager = getTransactionManager(*database);
        const auto pin = txnManager->snapshotHorizonInfo();
        EXPECT_EQ(pin.horizon, INVALID_TRANSACTION);
        EXPECT_EQ(pin.pinningTxnID, INVALID_TRANSACTION);
        EXPECT_EQ(pin.openTxnCount, 0u);
    }

    // Unpinned checkpoint retires the WAL exactly as before.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_FALSE(std::filesystem::exists(activeWALPath));
    EXPECT_FALSE(std::filesystem::exists(frozenWALPath));

    // Recovery across the pinned checkpoint: all committed data present, no WAL residue.
    createDBAndConn();
    auto res = conn->query("MATCH (p:W) RETURN p.id, p.v ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    auto row = res->getNext();
    EXPECT_EQ(row->getValue(0)->getValue<int64_t>(), 1);
    EXPECT_EQ(row->getValue(1)->getValue<int64_t>(), 7);
    EXPECT_FALSE(res->hasNext());
    EXPECT_FALSE(std::filesystem::exists(activeWALPath));
    EXPECT_FALSE(std::filesystem::exists(frozenWALPath));
}

// A pinned CHECKPOINT leaves its record mid-file in the active WAL; commits that follow
// must still recover after a crash (recovery replays the suffix after the last
// CHECKPOINT instead of failing with "not the final record").
TEST_F(ReviewFixesTest, PinnedCheckpointFollowedByCommitRecoversAfterCrash) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 6, v: 6});")->isSuccess());
    // Pinned: the CHECKPOINT record lands in the active WAL (no rotation).
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 7, v: 7});")->isSuccess());
    // Crash with the reader still open: drop everything without a closing checkpoint.
    // Without suffix replay this fails to reopen: dryReplay throws on the mid-file
    // CHECKPOINT (or, with throwOnWalReplayFailure=false, replays the pre-checkpoint
    // prefix against the checkpoint-loaded catalog and fails with "already exists").
    readerConn.reset();
    conn.reset();
    database.reset();
    createDBAndConn();
    auto res = conn->query("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    std::vector<std::pair<int64_t, int64_t>> rows;
    while (res->hasNext()) {
        auto row = res->getNext();
        rows.emplace_back(row->getValue(0)->getValue<int64_t>(),
            row->getValue(1)->getValue<int64_t>());
    }
    const std::vector<std::pair<int64_t, int64_t>> expectedRows = {{1, 0}, {2, 0}, {3, 0}, {4, 0},
        {5, 0}, {6, 6}, {7, 7}};
    EXPECT_EQ(rows, expectedRows);
}

// Consecutive pinned checkpoints leave several CHECKPOINT records in the active WAL;
// a later crash must still recover by replaying the suffix after the last one.
TEST_F(ReviewFixesTest, ConsecutivePinnedCheckpointsRecoverAfterCrash) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    auto readerConn = std::make_unique<lbug::main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 6, v: 6});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 7, v: 7});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 8, v: 8});")->isSuccess());
    readerConn.reset();
    conn.reset();
    database.reset();
    createDBAndConn();
    auto res = conn->query("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    std::vector<std::pair<int64_t, int64_t>> rows;
    while (res->hasNext()) {
        auto row = res->getNext();
        rows.emplace_back(row->getValue(0)->getValue<int64_t>(),
            row->getValue(1)->getValue<int64_t>());
    }
    const std::vector<std::pair<int64_t, int64_t>> expectedRows = {{1, 0}, {2, 0}, {3, 0}, {4, 0},
        {5, 0}, {6, 6}, {7, 7}, {8, 8}};
    EXPECT_EQ(rows, expectedRows);
}
#endif // __SINGLE_THREADED__

// A checkpoint taken while a read-only transaction is open (pinned) keeps its CHECKPOINT record
// in the active WAL. Each test below crashes after such a checkpoint, leaving a different shadow
// file behind, and reopens: every commit must be there exactly once.
class PinnedCheckpointCrashTest : public FlakyCheckpointerTest {
protected:
    void SetUp() override {
        FlakyCheckpointerTest::SetUp();
        if (inMemMode || systemConfig->checkpointThreshold == 0) {
            GTEST_SKIP();
        }
        // Tearing down without a closing checkpoint models the process dying.
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    }

    void TearDown() override {
        reader.reset();
        FlakyCheckpointerTest::TearDown();
    }

    void query(const std::string& statement) {
        auto res = conn->query(statement);
        ASSERT_TRUE(res->isSuccess()) << statement << ": " << res->getErrorMessage();
    }

    void createRows(int64_t first, int64_t last) {
        query(std::format("UNWIND range({}, {}) AS i CREATE (:P {{id: i}});", first, last));
    }

    void pinWAL() {
        reader = std::make_unique<main::Connection>(database.get());
        ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    }

    template<typename T>
    void failCheckpoint() {
        auto* context = getClientContext(*conn);
        FlakyCheckpointer flakyCheckpointer(
            [](main::ClientContext& clientContext) { return std::make_unique<T>(clientContext); });
        flakyCheckpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_FALSE(res->isSuccess());
    }

    void crash() {
        reader.reset();
        conn.reset();
        database.reset();
    }

    std::vector<int64_t> ids(const std::string& table = "P") {
        auto res = conn->query(std::format("MATCH (p:{}) RETURN p.id ORDER BY p.id;", table));
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<int64_t> result;
        while (res->isSuccess() && res->hasNext()) {
            result.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
        }
        return result;
    }

    // Appends a well-formed record to the active WAL of a crashed database.
    void appendToWAL(const WALRecord& record) const {
        const auto bytes = serializeCheckpointRecord(record);
        std::ofstream wal{StorageUtils::getWALFilePath(databasePath),
            std::ios::binary | std::ios::app};
        wal.write(reinterpret_cast<const char*>(bytes.data.get()), bytes.size);
        if (systemConfig->enableChecksums) {
            const auto recordChecksum = checksum(bytes.data.get(), bytes.size);
            wal.write(reinterpret_cast<const char*>(&recordChecksum), sizeof(recordChecksum));
        }
    }

    void writeMarker(const std::string& content) const {
        std::ofstream{markerPath(), std::ios::binary | std::ios::trunc} << content;
    }

    void writeToGraphFile(const std::string& statement) {
        auto graphDatabase = std::make_unique<main::Database>(
            StorageUtils::getGraphPath(databasePath, "g"), *systemConfig);
        auto graphConn = std::make_unique<main::Connection>(graphDatabase.get());
        ASSERT_TRUE(graphConn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(graphConn->query("CALL auto_checkpoint=false;")->isSuccess());
        auto res = graphConn->query(statement);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }

    // A crashed database whose shadow is gone must refuse to open with each of these markers,
    // then open once the marker holds the current content.
    void expectInvalidMarkersRefused() {
        for (const auto& content :
            {std::string{}, std::string(1, '\0'), std::string{"\x02\x02"}, std::string{"\x03"}}) {
            writeMarker(content);
            try {
                createDBAndConn();
                ADD_FAILURE() << "reopened with a marker of " << content.size() << " bytes";
                return;
            } catch (const std::exception& e) {
                EXPECT_NE(std::string{e.what()}.find("no valid pinned-checkpoint marker"),
                    std::string::npos)
                    << e.what();
            }
        }
        writeMarker(std::string(1, StorageUtils::PINNED_CHECKPOINT_MARKER_APPLIED));
        createDBAndConn();
    }

    std::string shadowPath() const { return StorageUtils::getShadowFilePath(databasePath); }
    std::string markerPath() const {
        return StorageUtils::getPinnedCheckpointMarkerPath(databasePath);
    }

    std::unique_ptr<main::Connection> reader;
};

// Dies where WAL::logAndFlushCheckpoint has removed the pinned-checkpoint marker and not yet
// written the CHECKPOINT record: the shadow is complete, and the marker no longer vouches for the
// WAL's last CHECKPOINT.
class FlakyCheckpointerKilledAfterMarkerRemoval final : public Checkpointer {
public:
    explicit FlakyCheckpointerKilledAfterMarkerRemoval(main::ClientContext& context)
        : Checkpointer(context) {}

    void logCheckpointAndApplyShadowPages(bool /*walRotated*/) override {
        const auto storageManager = mainStorageManager;
        auto& shadowFile = storageManager->getShadowFile();
        shadowFile.flushAll(storageManager->getOrInitDatabaseID(clientContext));
        WAL::Get(clientContext)->removePinnedCheckpointMarker(&clientContext);
        throw RuntimeException("checkpoint failed.");
    }
};

// The next checkpoint dies after its storage phase wrote shadow pages, before it logged a record.
TEST_F(PinnedCheckpointCrashTest, LeftoverShadowKeepsCommitsAfterPinnedCheckpoint) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    query("CHECKPOINT;");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterCheckpointStorage>();
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// A COMMIT that a later ABORT undoes still shows that the pinned checkpoint before it finished:
// its writer got past the write gate after the CHECKPOINT record. Recovery skips through that
// record despite the next checkpoint's leftover shadow, and the ABORT keeps the transaction out.
// The ABORT is appended after the crash, where a failed publish would have logged it.
TEST_F(PinnedCheckpointCrashTest, AbortedCommitAfterPinnedCheckpointIsSkipped) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    query("CHECKPOINT;");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    const auto abortedStart =
        std::filesystem::file_size(StorageUtils::getWALFilePath(databasePath));
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterCheckpointStorage>();
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    appendToWAL(AbortRecord{abortedStart});
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
}

TEST_F(PinnedCheckpointCrashTest, LeftoverShadowKeepsTableCreatedBeforePinnedCheckpoint) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterCheckpointStorage>();
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// No commit between the pinned checkpoint and the one that dies: the WAL ends in the applied
// CHECKPOINT record, and the shadow on disk is the next checkpoint's, cut short by a crash while
// it was being written.
TEST_F(PinnedCheckpointCrashTest, NextCheckpointShadowAfterPinnedCheckpointIsDiscarded) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    failCheckpoint<FlakyCheckpointerFailsOnLoggingCheckpoint>();
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    std::filesystem::resize_file(shadowPath(), LBUG_PAGE_SIZE);
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
}

// The state a crash leaves while cleanup removes the applied shadow: ShadowFile::clear truncates
// the file before unlinking it.
TEST_F(PinnedCheckpointCrashTest, EmptyShadowAfterPinnedCheckpointIsDiscarded) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    crash();
    std::ofstream{shadowPath()};
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
}

class CheckpointerCrashesBeforeShadowRemoval final : public Checkpointer {
public:
    explicit CheckpointerCrashesBeforeShadowRemoval(main::ClientContext& context)
        : Checkpointer(context) {}

    static inline std::string markerAtHook;
    static inline bool shadowAtHook = false;

protected:
    void beforeShadowRemoval() override {
        const auto& databasePath = mainStorageManager->getDatabasePath();
        std::ifstream marker{StorageUtils::getPinnedCheckpointMarkerPath(databasePath),
            std::ios::binary};
        markerAtHook = {std::istreambuf_iterator<char>{marker}, {}};
        shadowAtHook = std::filesystem::exists(StorageUtils::getShadowFilePath(databasePath));
        throw RuntimeException("simulated crash before removing the shadow files.");
    }
};

TEST_F(PinnedCheckpointCrashTest, MarkerIsDurableBeforeShadowsAreRemoved) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    failCheckpoint<CheckpointerCrashesBeforeShadowRemoval>();
    EXPECT_EQ(CheckpointerCrashesBeforeShadowRemoval::markerAtHook,
        std::string(1, static_cast<char>(StorageUtils::PINNED_CHECKPOINT_MARKER_APPLIED)));
    EXPECT_TRUE(CheckpointerCrashesBeforeShadowRemoval::shadowAtHook);
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
}

// The marker of an earlier pinned checkpoint must not vouch for a later CHECKPOINT record whose
// shadow was never applied.
TEST_F(PinnedCheckpointCrashTest, EarlierMarkerDoesNotSkipUnappliedCheckpoint) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    ASSERT_TRUE(std::filesystem::exists(markerPath()));
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerFailsOnApplyingShadow>();
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// Older builds kept the marker while logging the next CHECKPOINT record.
TEST_F(PinnedCheckpointCrashTest, LegacyMarkerDoesNotSkipUnappliedCheckpoint) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerFailsOnApplyingShadow>();
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    writeMarker("\x01");
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// Copies the database's files once the storage phase has run (WAL rotated, shadow pages written),
// then fails: restoring the copy gives the files a process killed at that point leaves behind,
// which a failed checkpoint's rollback would otherwise tidy up.
class CheckpointerImagedAfterCheckpointStorage final : public Checkpointer {
public:
    explicit CheckpointerImagedAfterCheckpointStorage(main::ClientContext& context)
        : Checkpointer(context) {}

    static inline std::map<std::string, std::vector<char>> image;

protected:
    bool checkpointStorage() override {
        Checkpointer::checkpointStorage();
        image.clear();
        const auto& databasePath = mainStorageManager->getDatabasePath();
        for (const auto& path : {databasePath, StorageUtils::getWALFilePath(databasePath),
                 StorageUtils::getCheckpointWALFilePath(databasePath),
                 StorageUtils::getShadowFilePath(databasePath),
                 StorageUtils::getPinnedCheckpointMarkerPath(databasePath)}) {
            if (std::filesystem::exists(path)) {
                std::ifstream file{path, std::ios::binary};
                image[path] = {std::istreambuf_iterator<char>{file}, {}};
            }
        }
        throw RuntimeException("simulated crash after checkpoint storage phase.");
    }
};

// A recovery that skipped the prefix of a pinned WAL keeps its CHECKPOINT record mid-file; the next
// unpinned checkpoint rotates that WAL into the frozen WAL and dies before logging its record.
TEST_F(PinnedCheckpointCrashTest, LeftoverShadowKeepsCommitsInFrozenWAL) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    crash();
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false;");
    query("CALL auto_checkpoint=false;");
    createRows(6, 7);
    failCheckpoint<CheckpointerImagedAfterCheckpointStorage>();
    crash();
    auto& image = CheckpointerImagedAfterCheckpointStorage::image;
    ASSERT_TRUE(image.contains(StorageUtils::getCheckpointWALFilePath(databasePath)));
    ASSERT_TRUE(image.contains(shadowPath()));
    for (const auto& path : {StorageUtils::getWALFilePath(databasePath),
             StorageUtils::getCheckpointWALFilePath(databasePath), shadowPath(), markerPath()}) {
        std::filesystem::remove(path);
    }
    // The commits after the inherited CHECKPOINT record prove it completed, without the marker.
    image.erase(markerPath());
    for (const auto& [path, bytes] : image) {
        std::ofstream{path, std::ios::binary}.write(bytes.data(), bytes.size());
    }
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7}));
}

// Without the shadow and without the marker, the pinned checkpoint's pages were lost out of band.
TEST_F(PinnedCheckpointCrashTest, MissingShadowWithoutMarkerRefusesToOpen) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    crash();
    std::filesystem::remove(markerPath());
    try {
        createDBAndConn();
        FAIL() << "reopened without the marker";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find("no valid pinned-checkpoint marker"),
            std::string::npos)
            << e.what();
    }
}

TEST_F(PinnedCheckpointCrashTest, MissingShadowWithoutMarkerRefusesToOpenWithLaterCommits) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    crash();
    std::filesystem::remove(markerPath());
    try {
        createDBAndConn();
        FAIL() << "reopened without the marker";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find("no valid pinned-checkpoint marker"),
            std::string::npos)
            << e.what();
    }
}

// A crash while a commit after the pinned checkpoint was being written leaves its BEGIN record.
// Recovery must retire the WAL: kept, it would end in an applied CHECKPOINT that the next
// checkpoint could rotate into the frozen WAL.
TEST_F(PinnedCheckpointCrashTest, TornCommitAfterPinnedCheckpointRetiresWAL) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    crash();
    appendToWAL(BeginTransactionRecord{});
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
    const auto walPath = StorageUtils::getWALFilePath(databasePath);
    EXPECT_TRUE(!std::filesystem::exists(walPath) || std::filesystem::file_size(walPath) == 0);
}

// A marker that is empty, longer than one byte or holds an unknown byte proves nothing, like a
// missing one: a crash while it is written can leave such a file.
TEST_F(PinnedCheckpointCrashTest, InvalidMarkerWithoutShadowRefusesToOpen) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    crash();
    expectInvalidMarkersRefused();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
}

TEST_F(PinnedCheckpointCrashTest, InvalidMarkerWithoutShadowRefusesToOpenWithLaterCommits) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    crash();
    expectInvalidMarkersRefused();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// A marker written by an older build still proves that a missing shadow was applied.
TEST_F(PinnedCheckpointCrashTest, LegacyMarkerWithoutShadowReopens) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    crash();
    writeMarker("\x01");
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// A named graph's commits go to the main WAL; its shadow is applied and removed like the main one.
TEST_F(PinnedCheckpointCrashTest, NamedGraphReopensAfterPinnedCheckpoint) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    query("CHECKPOINT;");
    pinWAL();
    query("CREATE (:Q {id: 2});");
    query("CHECKPOINT;");
    crash();
    createDBAndConn();
    query("USE GRAPH g;");
    EXPECT_EQ(ids("Q"), (std::vector<int64_t>{1, 2}));
}

TEST_F(PinnedCheckpointCrashTest, NamedGraphLeftoverShadowIsDiscarded) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    pinWAL();
    query("CHECKPOINT;");
    crash();
    std::ofstream{StorageUtils::getShadowFilePath(StorageUtils::getGraphPath(databasePath, "g"))};
    createDBAndConn();
    query("USE GRAPH g;");
    EXPECT_EQ(ids("Q"), (std::vector<int64_t>{1}));
}

// A session that opened the graph's file on its own left a graph WAL. The pinned checkpoint
// applies it and must retire it, or a crash after a later commit replays it again.
TEST_F(PinnedCheckpointCrashTest, NamedGraphWALIsRetiredByPinnedCheckpoint) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    query("CHECKPOINT;");
    crash();
    writeToGraphFile("CREATE (:Q {id: 2});");
    const auto graphWALPath =
        StorageUtils::getWALFilePath(StorageUtils::getGraphPath(databasePath, "g"));
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false;");
    query("CALL auto_checkpoint=false;");
    pinWAL();
    query("CHECKPOINT;");
    EXPECT_FALSE(std::filesystem::exists(graphWALPath));
    query("USE GRAPH g;");
    query("CREATE (:Q {id: 3});");
    crash();
    createDBAndConn();
    query("USE GRAPH g;");
    EXPECT_EQ(ids("Q"), (std::vector<int64_t>{1, 2, 3}));
}

// A graph WAL found after a pinned checkpoint is newer than it and replays.
TEST_F(PinnedCheckpointCrashTest, GraphWALWrittenAfterPinnedCheckpointReplays) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    pinWAL();
    query("CHECKPOINT;");
    crash();
    writeToGraphFile("CREATE (:Q {id: 2});");
    createDBAndConn();
    query("USE GRAPH g;");
    EXPECT_EQ(ids("Q"), (std::vector<int64_t>{1, 2}));
}

// Older builds kept the graph WAL a pinned checkpoint applied, so under their marker a graph WAL
// is not known to be newer than the checkpoint. Graphs then recover through their shadows, and
// with the shadow gone the open refuses instead of replaying the graph WAL a second time.
TEST_F(PinnedCheckpointCrashTest, LegacyMarkerDoesNotReplayAppliedGraphWAL) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    query("CHECKPOINT;");
    crash();
    writeToGraphFile("CREATE (:Q {id: 2});");
    const auto graphWALPath =
        StorageUtils::getWALFilePath(StorageUtils::getGraphPath(databasePath, "g"));
    const auto appliedGraphWAL = graphWALPath + ".applied";
    std::filesystem::copy_file(graphWALPath, appliedGraphWAL);
    createDBAndConn();
    query("CALL force_checkpoint_on_close=false;");
    query("CALL auto_checkpoint=false;");
    query("USE GRAPH g;");
    query("CREATE (:Q {id: 3});");
    pinWAL();
    query("CHECKPOINT;");
    crash();
    std::filesystem::rename(appliedGraphWAL, graphWALPath);
    writeMarker("\x01");
    try {
        createDBAndConn();
        FAIL() << "reopened with an older build's marker and an applied graph WAL";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find("graph shadow file"), std::string::npos) << e.what();
    }
}

// Without a graph WAL nothing can replay twice, so under an older build's marker a named graph
// still loads as after a completed checkpoint once that build removed its shadow.
TEST_F(PinnedCheckpointCrashTest, LegacyMarkerReopensNamedGraphWithoutGraphWAL) {
    query("CREATE GRAPH g;");
    query("USE GRAPH g;");
    query("CREATE NODE TABLE Q(id INT64 PRIMARY KEY);");
    query("CREATE (:Q {id: 1});");
    query("CHECKPOINT;");
    pinWAL();
    query("CREATE (:Q {id: 2});");
    query("CHECKPOINT;");
    crash();
    writeMarker("\x01");
    createDBAndConn();
    query("USE GRAPH g;");
    EXPECT_EQ(ids("Q"), (std::vector<int64_t>{1, 2}));
}

TEST_F(PinnedCheckpointCrashTest, PartitionedTableReopensAfterPinnedCheckpoint) {
    query("CREATE NODE TABLE L(id INT64, cluster INT64, PRIMARY KEY(id)) PARTITION BY LIST "
          "(cluster);");
    query("CREATE (:L {id: 5, cluster: 1});");
    query("CHECKPOINT;");
    pinWAL();
    query("CHECKPOINT;");
    crash();
    for (const auto& entry :
        std::filesystem::directory_iterator{std::filesystem::path{databasePath}.parent_path()}) {
        ASSERT_NE(entry.path().extension(), ".shadow") << entry.path();
    }
    createDBAndConn();
    EXPECT_EQ(ids("L"), (std::vector<int64_t>{5}));
}

// Nothing committed since the pinned checkpoint, and the next one dies after removing the marker:
// the WAL ends in the applied CHECKPOINT, and the complete shadow beside it is the next one's.
TEST_F(PinnedCheckpointCrashTest, CrashAfterMarkerRemovalReopens) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    ASSERT_TRUE(std::filesystem::exists(markerPath()));
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3}));
    createRows(4, 4);
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4}));
}

TEST_F(PinnedCheckpointCrashTest, CrashAfterMarkerRemovalKeepsLaterCommits) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
}

// Recovery from that crash skips through the earlier CHECKPOINT on the strength of the commits
// after it and leaves the record in the WAL, so it writes the marker: a second crash must still
// find proof that the record was applied.
TEST_F(PinnedCheckpointCrashTest, CrashAfterMarkerRemovalSurvivesASecondCrash) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
    ASSERT_TRUE(std::filesystem::exists(shadowPath()));
    crash();
    createDBAndConn();
    EXPECT_FALSE(std::filesystem::exists(shadowPath()));
    EXPECT_TRUE(std::filesystem::exists(markerPath()));
    query("CALL force_checkpoint_on_close=false;");
    query("CALL auto_checkpoint=false;");
    createRows(6, 6);
    crash();
    createDBAndConn();
    EXPECT_EQ(ids(), (std::vector<int64_t>{1, 2, 3, 4, 5, 6}));
}

// A WAL from another database proves nothing: recovery refuses it before writing the marker or
// removing the shadow.
TEST_F(PinnedCheckpointCrashTest, ForeignWALAfterMarkerRemovalGetsNoMarker) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    auto* context = getClientContext(*conn);
    const auto databaseID = StorageManager::Get(*context)->getOrInitDatabaseID(*context);
    writeWALHeaderDatabaseID(*context, StorageUtils::getWALFilePath(databasePath), databaseID,
        foreignDatabaseID(databaseID), context->getDBConfig()->enableChecksums);
    crash();
    try {
        createDBAndConn();
        FAIL() << "recovered a WAL from another database";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find("Database ID"), std::string::npos) << e.what();
    }
    EXPECT_TRUE(std::filesystem::exists(shadowPath()));
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
}

// Without its data file the marker would vouch for nothing; recovery refuses before touching the
// shadow.
TEST_F(PinnedCheckpointCrashTest, MissingDataFileAfterMarkerRemovalRefusesToOpen) {
    query("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
    createRows(1, 3);
    pinWAL();
    query("CHECKPOINT;");
    createRows(4, 5);
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    crash();
    std::filesystem::remove(databasePath);
    try {
        createDBAndConn();
        FAIL() << "recovered without the data file";
    } catch (const std::exception& e) {
        EXPECT_NE(std::string{e.what()}.find("database file"), std::string::npos) << e.what();
    }
    EXPECT_TRUE(std::filesystem::exists(shadowPath()));
    EXPECT_TRUE(std::filesystem::exists(StorageUtils::getWALFilePath(databasePath)));
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
}

// The dying checkpoint wrote no partition shadows; recovery must not require them.
TEST_F(PinnedCheckpointCrashTest, CrashAfterMarkerRemovalWithPartitionedTableReopens) {
    query("CREATE NODE TABLE L(id INT64, cluster INT64, PRIMARY KEY(id)) PARTITION BY LIST "
          "(cluster);");
    query("CREATE (:L {id: 5, cluster: 1});");
    query("CHECKPOINT;");
    pinWAL();
    query("CHECKPOINT;");
    failCheckpoint<FlakyCheckpointerKilledAfterMarkerRemoval>();
    EXPECT_FALSE(std::filesystem::exists(markerPath()));
    crash();
    createDBAndConn();
    EXPECT_EQ(ids("L"), (std::vector<int64_t>{5}));
}

// Hash index basic recovery
//
// HashIndexLocalStorage has no per-entry timestamps; a correct fix for post-snapshotTS
// "ghost key" consistency requires timestamp-aware snapshotting inside the hash-index
// infrastructure and is tracked as a follow-up (pre-existing Vela limitation).
// This test validates the baseline: all rows committed before CHECKPOINT are recoverable
// via PK lookup after a reload.
TEST_F(ReviewFixesTest, HashIndexBasicRecoveryAfterCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE hicac(id INT64 PRIMARY KEY, val STRING);");

    const int N = 20;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:hicac {{id: {}, val: 'v{}'}});", i, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    {
        auto r = conn->query("CHECKPOINT;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    createDBAndConn();

    // All rows committed before the checkpoint must be recoverable via PK lookup.
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("MATCH (n:hicac) WHERE n.id = {} RETURN n.val;", i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        ASSERT_TRUE(r->hasNext()) << "Hash index missing entry for id=" << i;
        EXPECT_EQ(r->getNext()->getValue(0)->getValue<std::string>(), "v" + std::to_string(i));
        EXPECT_FALSE(r->hasNext());
    }
}

TEST_F(ReviewFixesTest, OptimisticRollbackFreesOnlyUnretainedPages) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    auto* file = getStorageManager(*database)->getDataFH();
    // A fresh page manager gives two adjacent allocations independent of the DB's free list.
    PageManager pages{file};
    OptimisticAllocator allocator{pages};
    const auto start = allocator.allocatePageRange(8).startPageIdx;
    ASSERT_EQ(allocator.allocatePageRange(4).startPageIdx, start + 8);
    allocator.retainPageRange({start + 2, 2}); // splits the first allocation
    allocator.retainPageRange({start + 6, 4}); // spans both allocations
    allocator.retainPageRange({start + 2, 2}); // already retained
    allocator.retainPageRange({start, 0});
    allocator.rollback();
    std::vector<std::pair<page_idx_t, page_idx_t>> freed;
    for (const auto& range : pages.getFreeEntries(0, pages.getNumFreeEntries())) {
        freed.emplace_back(range.startPageIdx, range.numPages);
    }
    std::sort(freed.begin(), freed.end());
    const std::vector<std::pair<page_idx_t, page_idx_t>> expected{{start, 2}, {start + 4, 2},
        {start + 10, 2}};
    EXPECT_EQ(freed, expected);
}

// Fix #5 – reclaimTailPagesIfNeeded must not introduce overlap with existing FSM entries
// ─────────────────────────────────────────────────────────────────────────────
// reclaimTailPagesIfNeeded() is called after FSM deserialization during recovery. If it inserts
// the tail directly into freeLists (without merge), it can create overlapping entries.
//
// This test exercises the exact overlap pattern deterministically:
// 1) seed an existing free entry that starts at checkpointNumPages,
// 2) reclaim tail [checkpointNumPages, currentNumPages),
// 3) verify resulting FSM has no overlap.
TEST_F(ReviewFixesTest, ReclaimTailMergesWithDeserializedFSMEntries) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE fsm_tail(id INT64 PRIMARY KEY, val STRING);");

    auto* context = getClientContext(*conn);
    auto* storageManager = StorageManager::Get(*context);
    auto* dataFH = storageManager->getDataFH();
    auto* pageManager = dataFH->getPageManager();

    // Ensure we have enough physical pages to craft overlapping ranges.
    dataFH->addNewPages(32);
    const auto currentNumPages = dataFH->getNumPages();
    const auto checkpointNumPages = currentNumPages - 8;

    // Existing (deserialized-equivalent) free entry at tail start.
    pageManager->freeImmediatelyRewritablePageRange(dataFH, PageRange(checkpointNumPages, 2));

    // Recovery-time reclaim path under test.
    pageManager->reclaimTailPagesIfNeeded(checkpointNumPages);

    const auto numEntries = pageManager->getNumFreeEntries();
    const auto freeEntries = pageManager->getFreeEntries(0, numEntries);

    std::vector<std::pair<uint64_t, uint64_t>> entries;
    entries.reserve(freeEntries.size());
    for (const auto& entry : freeEntries) {
        entries.emplace_back(entry.startPageIdx, entry.numPages);
    }
    std::sort(entries.begin(), entries.end(),
        [](const auto& a, const auto& b) { return a.first < b.first; });

    for (size_t i = 1; i < entries.size(); ++i) {
        const auto prevEnd = entries[i - 1].first + entries[i - 1].second;
        ASSERT_GE(entries[i].first, prevEnd)
            << "Overlapping FSM entries after tail reclaim: [" << entries[i - 1].first << ", "
            << prevEnd << ") and [" << entries[i].first << ", "
            << (entries[i].first + entries[i].second) << ")";
    }
}

TEST_F(ReviewFixesTest, ExplicitCheckpointLeavesPageManagerCleanAfterSecondaryArtIndex) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    ASSERT_TRUE(conn->query("CREATE NODE TABLE art_clean(id INT64 PRIMARY KEY, name STRING);")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_clean {id: 1, name: 'alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_clean {id: 2, name: 'bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE ART INDEX art_clean_name_idx FOR (n:art_clean) ON (n.name);")
                    ->isSuccess());

    auto checkpoint = conn->query("CHECKPOINT;");
    ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->getErrorMessage();

    auto* context = getClientContext(*conn);
    auto* pageManager = StorageManager::Get(*context)->getDataFH()->getPageManager();
    EXPECT_FALSE(pageManager->changedSinceLastCheckpoint());
}

TEST_F(ReviewFixesTest, RecoverSecondaryArtIndexCreatedAfterLastCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE art_wal(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_wal {id: 1, name: 'alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_wal {id: 2, name: 'bob'});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE ART INDEX art_wal_name_idx FOR (n:art_wal) ON (n.name);")->isSuccess());

    createDBAndConn();

    auto result = conn->query("MATCH (n:art_wal) WHERE n.name = 'bob' RETURN n.id;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_FALSE(result->hasNext());
}

TEST_F(ReviewFixesTest, BulkArtIndexUsesBlockingCheckpointInsteadOfPhysicalWAL) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    setenv("LBUG_CREATE_INDEX_WAL_THRESHOLD", "1", 1);
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE art_bulk(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_bulk {id: 1, name: 'alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:art_bulk {id: 2, name: 'bob'});")->isSuccess());

    auto createIndex =
        conn->query("CREATE ART INDEX art_bulk_name_idx FOR (n:art_bulk) ON (n.name);");
    unsetenv("LBUG_CREATE_INDEX_WAL_THRESHOLD");
    ASSERT_TRUE(createIndex->isSuccess()) << createIndex->getErrorMessage();
    ASSERT_TRUE(createIndex->hasNext());
    EXPECT_EQ(createIndex->getNext()->getValue(0)->getValue<std::string>(),
        "Index art_bulk_name_idx has been created.");
    EXPECT_FALSE(createIndex->hasNext());

    createDBAndConn();

    auto result = conn->query("MATCH (n:art_bulk) WHERE n.name = 'bob' RETURN n.id;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<int64_t>(), 2);
    EXPECT_FALSE(result->hasNext());
}

// Fix #4 – defer destructive column move until after nodeGroups->checkpoint()
// ─────────────────────────────────────────────────────────────────────────────
// NodeTable::checkpoint() used to move columns (vacuuming dropped column IDs)
// BEFORE calling nodeGroups->checkpoint(). If nodeGroups->checkpoint() threw,
// the columns vector was already shrunk but the catalog's column IDs were not
// vacuumed, leaving the table in an inconsistent state.  A subsequent retry
// (e.g., from Database::~Database forceCheckpointOnClose) would index out of
// bounds and crash with a segfault.
//
// The fix defers the destructive column move until AFTER nodeGroups->checkpoint()
// succeeds.  These tests exercise the affected code path with ALTER TABLE
// ADD/DROP COLUMN, which triggers column-ID vacuum during checkpoint.

TEST_F(ReviewFixesTest, CheckpointRecoveryAfterAddColumn) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE ckpt_add(id INT64 PRIMARY KEY, name STRING);");

    const int N = 100;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:ckpt_add {{id: {}, name: 'n{}'}});", i, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Add a new column — this creates a new column ID that must be vacuumed at checkpoint.
    {
        auto r = conn->query("ALTER TABLE ckpt_add ADD extra INT64 DEFAULT 0;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        // Set the new column on some rows.
        r = conn->query("MATCH (n:ckpt_add) WHERE n.id < 10 SET n.extra = n.id * 10;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        r = conn->query("CHECKPOINT;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        // r destroyed here — before createDBAndConn() resets the database —
        // so the FactorizedTable it holds is freed while the allocator is still alive.
    }

    createDBAndConn();

    // Verify row count.
    auto res = conn->query("MATCH (n:ckpt_add) RETURN count(n) AS c;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), N);

    // Verify the new column exists and has correct values.
    res = conn->query("MATCH (n:ckpt_add) WHERE n.id = 5 RETURN n.extra;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 50);

    res = conn->query("MATCH (n:ckpt_add) WHERE n.id = 50 RETURN n.extra;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 0);
}

TEST_F(ReviewFixesTest, CheckpointRecoveryAfterAddAndDropColumn) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE ckpt_adddrop(id INT64 PRIMARY KEY, name STRING, age INT64);");

    const int N = 100;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(
            std::format("CREATE (:ckpt_adddrop {{id: {}, name: 'n{}', age: {}}});", i, i, 20 + i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Add a column, then drop one — exercises both add and remove in the column-ID vacuum.
    {
        auto r = conn->query("ALTER TABLE ckpt_adddrop ADD extra STRING DEFAULT 'hello';");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        r = conn->query("ALTER TABLE ckpt_adddrop DROP name;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
        r = conn->query("CHECKPOINT;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    createDBAndConn();

    // Verify row count.
    auto res = conn->query("MATCH (n:ckpt_adddrop) RETURN count(n) AS c;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), N);

    // Verify dropped column is gone.
    res = conn->query("MATCH (n:ckpt_adddrop) WHERE n.id = 0 RETURN n.name;");
    ASSERT_FALSE(res->isSuccess());

    // Verify remaining columns are correct.
    res = conn->query("MATCH (n:ckpt_adddrop) WHERE n.id = 0 RETURN n.age, n.extra;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    auto row = res->getNext();
    ASSERT_EQ(row->getValue(0)->getValue<int64_t>(), 20);
    ASSERT_EQ(row->getValue(1)->getValue<std::string>(), "hello");
}

TEST_F(ReviewFixesTest, RecoverFromFailedCheckpointAfterAddColumn) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    conn->query("CALL force_checkpoint_on_close=false;");
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CREATE NODE TABLE ckpt_fail(id INT64 PRIMARY KEY, name STRING);");

    const int N = 100;
    for (int i = 0; i < N; ++i) {
        auto r = conn->query(std::format("CREATE (:ckpt_fail {{id: {}, name: 'n{}'}});", i, i));
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Add a column so the checkpoint path must vacuum column IDs.
    {
        auto r = conn->query("ALTER TABLE ckpt_fail ADD extra INT64 DEFAULT 42;");
        ASSERT_TRUE(r->isSuccess()) << r->getErrorMessage();
    }

    // Inject a failure at checkpointStorage level.
    auto context = getClientContext(*conn);
    auto initFlakyCheckpointer = [](main::ClientContext& ctx) {
        return std::make_unique<FlakyCheckpointerFailsOnCheckpointStorage>(ctx);
    };
    FlakyCheckpointer flakyCheckpointer(initFlakyCheckpointer);
    flakyCheckpointer.setCheckpointer(*context);

    // First checkpoint fails.
    auto ckptRes = conn->query("CHECKPOINT;");
    ASSERT_FALSE(ckptRes->isSuccess());

    // Reopen the database — WAL replay + fresh checkpoint must succeed.
    // Before the fix, if a failure happened inside NodeTable::checkpoint() (between the
    // column move and vacuumColumnIDs), the retry checkpoint in ~Database would crash.
    createDBAndConn();

    // Verify data survives WAL replay.
    auto res = conn->query("MATCH (n:ckpt_fail) RETURN count(n) AS c;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), N);

    // Verify the added column is present with its default value.
    res = conn->query("MATCH (n:ckpt_fail) WHERE n.id = 0 RETURN n.extra;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 42);
}

// ─────────────────────────────────────────────────────────────────────────────
// Regression test for: subgraph catalog writes lost after checkpoint + reopen
// when the main database has pre-existing tables.
//
// Bug: DatabaseManager::createGraph() set defaultGraph to the newly created
// graph before the transaction committed, causing Catalog::Get() in
// Transaction::publishCommit() to return the graph's catalog instead of the
// main catalog.  The main catalog's version was never incremented, so
// CHECKPOINT skipped serializing it (changedSinceLastCheckpoint() was false)
// and the graph entry in the main catalog's `graphs` set was lost on reopen.
//
// This only manifested when the database already had tables (a valid
// catalogPageRange from a previous checkpoint), because with a bare database
// the first-time-serialization path (INVALID_PAGE_IDX) rescued the data.
// ─────────────────────────────────────────────────────────────────────────────
TEST_F(ReviewFixesTest, SubgraphCatalogPersistsAfterCheckpointWithPreExistingTables) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }

    // ---- Phase 1: create pre-existing tables (like Hyper-Extract does) ----
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE IF NOT EXISTS Template ("
                            "name STRING, domain STRING, type STRING, tags STRING, "
                            "description STRING, language STRING, output STRING, "
                            "guideline STRING, identifiers STRING, opts STRING, display STRING, "
                            "PRIMARY KEY (name));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE IF NOT EXISTS KnowledgeAbstract ("
                            "id STRING, template_name STRING, lang STRING, type STRING, "
                            "created_at STRING, updated_at STRING, metadata STRING, "
                            "PRIMARY KEY (id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE IF NOT EXISTS Entity ("
                            "id STRING, ka_id STRING, entity_type STRING, data STRING, "
                            "PRIMARY KEY (id));")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE IF NOT EXISTS Relates ("
                            "FROM Entity TO Entity, ka_id STRING, "
                            "relation_type STRING, data STRING"
                            ");")
                    ->isSuccess());

    // First checkpoint: persist the schema so the data file has a valid
    // catalogPageRange.  Without this the bug would be masked (the first
    // checkpoint after graph creation would serialize unconditionally).
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));

    // ---- Phase 2: create a subgraph and checkpoint ----
    ASSERT_TRUE(conn->query("CREATE GRAPH regression_test;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_FALSE(std::filesystem::exists(StorageUtils::getCheckpointWALFilePath(databasePath)));

    // ---- Phase 3: reopen the database ----
    auto graphName = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(graphName->isSuccess()) << graphName->getErrorMessage();
    ASSERT_TRUE(graphName->hasNext());
    // The subgraph must be visible in the current process already. Every node table is also
    // backed by a subgraph, so the list carries the three node tables plus the created graph.
    std::vector<std::string> graphsBeforeReopen;
    while (graphName->hasNext()) {
        graphsBeforeReopen.push_back(graphName->getNext()->getValue(0)->getValue<std::string>());
    }
    ASSERT_EQ(graphsBeforeReopen.size(), 4);
    ASSERT_EQ(graphsBeforeReopen[0], "Entity");
    ASSERT_EQ(graphsBeforeReopen[1], "KnowledgeAbstract");
    ASSERT_EQ(graphsBeforeReopen[2], "Template");
    ASSERT_EQ(graphsBeforeReopen[3], "regression_test");
    graphName.reset();

    // Reopen the database in a fresh connection (simulates a new process).
    createDBAndConn();

    // ---- Phase 4: verify the subgraph survived ----
    auto result = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    std::vector<std::string> graphs;
    while (result->hasNext()) {
        graphs.push_back(result->getNext()->getValue(0)->getValue<std::string>());
    }

    // The list should include the subgraph created above.
    bool found = false;
    for (const auto& g : graphs) {
        if (g == "regression_test") {
            found = true;
            break;
        }
    }
    EXPECT_TRUE(found) << "Subgraph 'regression_test' was lost after checkpoint + reopen. "
                       << "Visible graphs count: " << graphs.size();

    // Also verify we can USE GRAPH and see at least the main database tables
    // (proving the main catalog itself was correctly restored).
    ASSERT_TRUE(conn->query("USE GRAPH regression_test;")->isSuccess());
    auto tables = conn->query("CALL show_tables() RETURN name ORDER BY name;");
    ASSERT_TRUE(tables->isSuccess()) << tables->getErrorMessage();
    // Clean up
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
}

// Regression test for the #1113 review: replaying a DROP GRAPH record was a no-op, so a
// graph dropped and recreated within the same WAL tail replayed its second CREATE onto
// the stale main-catalog entry and wedged recovery. The dropped graph's materialized
// catalog also stayed loaded, keeping replay state keyed to it. Replay must mirror the
// in-memory half of DROP GRAPH: drop the catalog entry and unload the materialized
// catalog (which also evicts any WAL-replay request still queued for it).
TEST_F(ReviewFixesTest, DroppedGraphRecreatedInSameWALTailReplaysCleanly) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    // Consume a graph entry ID in a rolled-back transaction: the recorded entry IDs now
    // diverge from the ones replay assigns, so the DROP record can only find its entry
    // through the translation recorded at CREATE replay. The results are scoped so they
    // are destroyed before the database below is torn down.
    {
        auto beginTx = conn->query("BEGIN TRANSACTION;");
        ASSERT_TRUE(beginTx->isSuccess()) << beginTx->getErrorMessage();
        ASSERT_TRUE(conn->query("CREATE GRAPH oid_burner;")->isSuccess());
        auto rb = conn->query("ROLLBACK;");
        ASSERT_TRUE(rb->isSuccess()) << rb->getErrorMessage();
    }
    ASSERT_TRUE(conn->query("CREATE GRAPH churn_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Gen1(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Gen1 {id: 1, name: 'one'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP GRAPH churn_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH churn_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE Gen2(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:Gen2 {id: 2, name: 'two'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:Gen2 {id: 2}) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "two");
    EXPECT_FALSE(result->hasNext());
    // The first generation must be gone with the drop, not resurrected by replay.
    auto gen1 = conn->query("MATCH (n:Gen1) RETURN COUNT(n);");
    EXPECT_FALSE(gen1->isSuccess());
}

// Regression test for the last-owner cache on the recovery path: a record tagged with
// a graph whose DROP GRAPH record already replayed must skip, exactly as it did before
// the cache existed. The drop's replay unloads the materialized catalog (the recreate
// below keeps the graph's file on disk, which is what lets the pre-drop records
// materialize it) and erases its entry-ID map with it. A stale cached owner would route
// the crafted committed UPDATE_SEQUENCE through the retired catalog, whose raw sequence
// ID resolves against nothing, aborting every reopen until the drop invalidates the
// cache.
TEST_F(ReviewFixesTest, TaggedRecordAfterDropGraphRecordStillSkips) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH cache_owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH cache_owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    auto nextvalResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(nextvalResult->isSuccess()) << nextvalResult->getErrorMessage();
    ASSERT_EQ(nextvalResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP GRAPH cache_owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH cache_owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH cache_owner_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE T2(id INT64, PRIMARY KEY(id));")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (n:T2 {id: 1});")->isSuccess());

    BinaryData craftedWAL;
    {
        auto& context = *conn->getClientContext();
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        UpdateSequenceRecord sentinelRecord{999999, 7};
        sentinelRecord.ownerCatalogName = "cache_owner_graph";
        appendRecord(sentinelRecord);
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }

    conn.reset();
    database.reset();
    // Splice the crafted transaction between the DROP GRAPH transaction and the
    // recreate that follows it, so the record replays exactly in the window where the
    // dropped name must no longer resolve. WAL frames are [uint64 length][record bytes]
    // behind a fixed header, so the splice is a byte insertion at a frame boundary.
    {
        const auto walPath = StorageUtils::getWALFilePath(databasePath);
        std::ifstream walInput{walPath, std::ios::binary};
        ASSERT_TRUE(walInput.is_open());
        std::vector<uint8_t> walBytes{std::istreambuf_iterator<char>{walInput}, {}};
        const size_t headerSize = sizeof(common::uuid) + sizeof(uint8_t);
        ASSERT_GT(walBytes.size(), headerSize);
        size_t offset = headerSize;
        size_t spliceOffset = walBytes.size();
        bool sawDropRecord = false;
        while (offset + sizeof(uint64_t) <= walBytes.size()) {
            uint64_t frameLength = 0;
            std::memcpy(&frameLength, walBytes.data() + offset, sizeof(frameLength));
            const size_t frameStart = offset;
            const size_t payloadStart = frameStart + sizeof(uint64_t);
            offset = payloadStart + frameLength;
            ASSERT_LE(offset, walBytes.size());
            WALRecordType recordType = WALRecordType::INVALID_RECORD;
            {
                std::string typeKey;
                Deserializer payloadDeserializer{std::make_unique<BufferReader>(
                    walBytes.data() + payloadStart, static_cast<size_t>(frameLength))};
                payloadDeserializer.getReader()->onObjectBegin();
                payloadDeserializer.validateDebuggingInfo(typeKey, "type");
                payloadDeserializer.deserializeValue(recordType);
            }
            if (recordType == WALRecordType::DROP_CATALOG_ENTRY_RECORD) {
                sawDropRecord = true;
            } else if (sawDropRecord && recordType == WALRecordType::BEGIN_TRANSACTION_RECORD) {
                spliceOffset = frameStart;
                break;
            }
        }
        ASSERT_LT(spliceOffset, walBytes.size());
        walBytes.insert(walBytes.begin() + static_cast<std::ptrdiff_t>(spliceOffset),
            craftedWAL.data.get(), craftedWAL.data.get() + craftedWAL.size);
        std::ofstream walOutput{walPath, std::ios::binary | std::ios::trunc};
        ASSERT_TRUE(walOutput.is_open());
        walOutput.write(reinterpret_cast<const char*>(walBytes.data()),
            static_cast<std::streamsize>(walBytes.size()));
        walOutput.close();
        ASSERT_TRUE(walOutput.good());
    }

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto useResult = conn->query("USE GRAPH cache_owner_graph;");
    EXPECT_TRUE(useResult->isSuccess()) << useResult->getErrorMessage();
    auto countResult = conn->query("MATCH (n:T2) RETURN COUNT(n);");
    ASSERT_TRUE(countResult->isSuccess()) << countResult->getErrorMessage();
    ASSERT_TRUE(countResult->hasNext());
    EXPECT_EQ(countResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// Regression test for the last-owner cache on the graph-checkpoint recovery path: an
// extension initializer replayed from a graph WAL can drop the cached owner's graph, so
// the cache must be invalidated at the end of a replay pass. The frozen pass populates
// the cache with the sequence graph's tagged UPDATE_SEQUENCE, then a record in the
// extension_load_graph WAL (produced by a standalone session, the only writer of graph
// WALs) runs an initializer that drops the cached owner, and the crafted committed
// record in the active WAL arrives after the retired catalog's destruction. Without the
// pass-end invalidation it resolves through the destroyed catalog; with it, the record's
// owner miss skips it.
TEST_F(ReviewFixesTest, ExtensionDropDuringGraphReplayInvalidatesOwnerCache) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
#if !defined(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)
    GTEST_SKIP();
#else
    if (!std::filesystem::exists(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH extension_load_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    auto nextvalResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(nextvalResult->isSuccess()) << nextvalResult->getErrorMessage();
    ASSERT_EQ(nextvalResult->getNext()->getValue(0)->getValue<int64_t>(), 1);

    const auto mainWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto mainCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "extension_load_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);

    BinaryData craftedWAL;
    {
        auto& context = *conn->getClientContext();
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        UpdateSequenceRecord sentinelRecord{999999, 7};
        sentinelRecord.ownerCatalogName = "extension_drop_target";
        appendRecord(sentinelRecord);
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }

    conn.reset();
    database.reset();

    // The initializer no-ops in the standalone session (extension_drop_target is not
    // loaded there) so the live load succeeds and logs the record this test relies on.
    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    graphConfig.enableChecksums = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto loadResult = graphConnection->query(
        std::format("LOAD EXTENSION '{}';", LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH));
    ASSERT_TRUE(loadResult->isSuccess()) << loadResult->getErrorMessage();
    graphConnection.reset();
    graphDatabase.reset();
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    ASSERT_GT(std::filesystem::file_size(graphWALPath), sizeof(common::uuid) + sizeof(uint8_t));

    // Simulate the crash between rotating the WAL and checkpointing: the pre-rotation
    // commits become the frozen WAL, and the active WAL is the crafted transaction that
    // arrives after the initializer's drop took effect. The active WAL header must carry
    // the main database's uuid, so it is copied from the frozen WAL with the frames
    // behind it.
    ASSERT_TRUE(std::filesystem::exists(mainWALPath));
    std::filesystem::rename(mainWALPath, mainCheckpointWALPath);
    {
        std::ifstream walInput{mainCheckpointWALPath, std::ios::binary};
        ASSERT_TRUE(walInput.is_open());
        std::vector<uint8_t> walBytes{std::istreambuf_iterator<char>{walInput}, {}};
        const size_t headerSize = sizeof(common::uuid) + sizeof(uint8_t);
        ASSERT_GT(walBytes.size(), headerSize);
        std::vector<uint8_t> activeWALBytes{walBytes.begin(),
            walBytes.begin() + static_cast<std::ptrdiff_t>(headerSize)};
        activeWALBytes.insert(activeWALBytes.end(), craftedWAL.data.get(),
            craftedWAL.data.get() + craftedWAL.size);
        std::ofstream walOutput{mainWALPath, std::ios::binary | std::ios::trunc};
        ASSERT_TRUE(walOutput.is_open());
        walOutput.write(reinterpret_cast<const char*>(activeWALBytes.data()),
            static_cast<std::streamsize>(activeWALBytes.size()));
        walOutput.close();
        ASSERT_TRUE(walOutput.good());
    }

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto useResult = conn->query("USE GRAPH extension_load_graph;");
    EXPECT_TRUE(useResult->isSuccess()) << useResult->getErrorMessage();
    auto graphs = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(graphs->isSuccess()) << graphs->getErrorMessage();
    while (graphs->hasNext()) {
        const auto name = graphs->getNext()->getValue(0)->getValue<std::string>();
        EXPECT_NE(name, "extension_drop_target")
            << "the initializer's drop did not survive recovery";
    }
#endif
}

// The same hazard with the drain at a replayed COMMIT instead of a pass end: the pending
// graph WAL replays while the parent replayer still holds a cached owner, and the
// extension initializer mutates graph registry membership behind it. The queued graph's
// WAL is deferred to the transaction-free point of the transaction that materialized it,
// so the draining commit is the one holding a B-tagged sequence create followed by an
// A-tagged sequence use (the last record sets the cached owner). The crafted committed
// record then arrives in the same frozen pass, before any pass-end invalidation can run,
// so it pins the commit-drain clear alone: without it the record routes through the
// retired owner catalog, and with it the owner miss skips the record.
TEST_F(ReviewFixesTest, ExtensionDropDuringGraphWALDrainInvalidatesOwnerCache) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
#if !defined(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)
    GTEST_SKIP();
#else
    if (!std::filesystem::exists(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH extension_load_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_load_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE bs;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    auto nextvalResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(nextvalResult->isSuccess()) << nextvalResult->getErrorMessage();
    ASSERT_EQ(nextvalResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());

    const auto mainWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto mainCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);
    const auto graphPath = StorageUtils::getGraphPath(databasePath, "extension_load_graph");
    const auto graphWALPath = StorageUtils::getWALFilePath(graphPath);

    BinaryData craftedWAL;
    {
        auto& context = *conn->getClientContext();
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        UpdateSequenceRecord sentinelRecord{999999, 7};
        sentinelRecord.ownerCatalogName = "extension_drop_target";
        appendRecord(sentinelRecord);
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }

    conn.reset();
    database.reset();

    // The initializer no-ops in the standalone session (extension_drop_target is not
    // loaded there) so the live load succeeds and logs the record this test relies on.
    auto graphConfig = *systemConfig;
    graphConfig.autoCheckpoint = false;
    graphConfig.forceCheckpointOnClose = false;
    graphConfig.enableChecksums = false;
    auto graphDatabase = std::make_unique<main::Database>(graphPath, graphConfig);
    auto graphConnection = std::make_unique<main::Connection>(graphDatabase.get());
    auto loadResult = graphConnection->query(
        std::format("LOAD EXTENSION '{}';", LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH));
    ASSERT_TRUE(loadResult->isSuccess()) << loadResult->getErrorMessage();
    graphConnection.reset();
    graphDatabase.reset();
    ASSERT_TRUE(std::filesystem::exists(graphWALPath));
    ASSERT_GT(std::filesystem::file_size(graphWALPath), sizeof(common::uuid) + sizeof(uint8_t));

    // Simulate the crash between rotating the WAL and checkpointing, with the crafted
    // transaction committed to the WAL before the rotation: it replays in the frozen
    // pass, after the draining commit and before any pass-end invalidation. The end of
    // a WAL is a frame boundary, so the crafted frames can be appended in place.
    {
        std::ofstream walOutput{mainWALPath, std::ios::binary | std::ios::app};
        ASSERT_TRUE(walOutput.is_open());
        walOutput.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
            static_cast<std::streamsize>(craftedWAL.size));
        walOutput.close();
        ASSERT_TRUE(walOutput.good());
    }
    std::filesystem::rename(mainWALPath, mainCheckpointWALPath);

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto useResult = conn->query("USE GRAPH extension_load_graph;");
    EXPECT_TRUE(useResult->isSuccess()) << useResult->getErrorMessage();
    auto graphs = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(graphs->isSuccess()) << graphs->getErrorMessage();
    while (graphs->hasNext()) {
        const auto name = graphs->getNext()->getValue(0)->getValue<std::string>();
        EXPECT_NE(name, "extension_drop_target")
            << "the initializer's drop did not survive recovery";
    }
#endif
}

// The same hazard with the extension load replayed by the main pass itself, where no
// graph-WAL drain or pass-end invalidation can intervene: an A-tagged record caches the
// owner, an untagged LOAD_EXTENSION record's initializer drops the owner, and a later
// A-tagged record in the same pass must skip instead of routing through the retired
// catalog. Only the LOAD_EXTENSION record's own invalidation covers this window. The
// extension load is crafted rather than executed live because a live load would also drop
// the target and delete its files before recovery, so the primer record could never
// materialize the owner it is supposed to cache.
TEST_F(ReviewFixesTest, MainPassExtensionLoadInvalidatesOwnerCache) {
    if (inMemMode || systemConfig->checkpointThreshold == 0 || systemConfig->enableChecksums) {
        GTEST_SKIP();
    }
#if !defined(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)
    GTEST_SKIP();
#else
    if (!std::filesystem::exists(LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH)) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE s;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH extension_drop_target;")->isSuccess());
    auto nextvalResult = conn->query("RETURN nextval('s');");
    ASSERT_TRUE(nextvalResult->isSuccess()) << nextvalResult->getErrorMessage();
    ASSERT_EQ(nextvalResult->getNext()->getValue(0)->getValue<int64_t>(), 1);

    const auto mainWALPath = StorageUtils::getWALFilePath(databasePath);
    const auto mainCheckpointWALPath = StorageUtils::getCheckpointWALFilePath(databasePath);

    BinaryData craftedWAL;
    {
        auto& context = *conn->getClientContext();
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer = inMemWriter;
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        appendRecord(BeginTransactionRecord{});
        LoadExtensionRecord loadExtensionRecord{
            std::string{LBUG_TEST_REGISTRY_MUTATING_EXTENSION_PATH}};
        appendRecord(loadExtensionRecord);
        appendRecord(CommitRecord{});
        appendRecord(BeginTransactionRecord{});
        UpdateSequenceRecord sentinelRecord{999999, 7};
        sentinelRecord.ownerCatalogName = "extension_drop_target";
        appendRecord(sentinelRecord);
        appendRecord(CommitRecord{});
        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }

    conn.reset();
    database.reset();

    // Simulate the crash between rotating the WAL and checkpointing, with both crafted
    // transactions committed to the WAL before the rotation so they replay in the frozen
    // pass. The end of a WAL is a frame boundary, so the crafted frames can be appended
    // in place.
    {
        std::ofstream walOutput{mainWALPath, std::ios::binary | std::ios::app};
        ASSERT_TRUE(walOutput.is_open());
        walOutput.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
            static_cast<std::streamsize>(craftedWAL.size));
        walOutput.close();
        ASSERT_TRUE(walOutput.good());
    }
    std::filesystem::rename(mainWALPath, mainCheckpointWALPath);

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    auto graphs = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(graphs->isSuccess()) << graphs->getErrorMessage();
    while (graphs->hasNext()) {
        const auto name = graphs->getNext()->getValue(0)->getValue<std::string>();
        EXPECT_NE(name, "extension_drop_target")
            << "the initializer's drop did not survive recovery";
    }
#endif
}

// A DROP TABLE logs a GRAPH_ENTRY drop for the table's implicit subgraph. The subgraph's
// create is never WAL-logged, so replay cannot translate its recorded ID, and replay
// assigns that ID range fresh: the record can collide with another replay-created graph's
// ID. Acting on that collision drops a graph the user never dropped, so the record must
// stay a no-op (the table record's own replay already removed the subgraph).
TEST_F(ReviewFixesTest, ImplicitSubgraphDropRecordSkipsUnrelatedGraphs) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    {
        auto beginTx = conn->query("BEGIN TRANSACTION;");
        ASSERT_TRUE(beginTx->isSuccess()) << beginTx->getErrorMessage();
        ASSERT_TRUE(conn->query("CREATE GRAPH oid_burner;")->isSuccess());
        auto rb = conn->query("ROLLBACK;");
        ASSERT_TRUE(rb->isSuccess()) << rb->getErrorMessage();
    }
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH survivor;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH survivor;")->isSuccess());
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE S(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:S {id: 7, name: 'seven'});")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP TABLE t;")->isSuccess());

    createDBAndConn();

    auto droppedTable = conn->query("MATCH (n:t) RETURN COUNT(n);");
    EXPECT_FALSE(droppedTable->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH survivor;")->isSuccess());
    auto result = conn->query("MATCH (n:S {id: 7}) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "seven");
    EXPECT_FALSE(result->hasNext());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
}

// A DROP GRAPH whose recorded entry ID is below the graph-ID floor targets a graph that
// the checkpoint persisted into the catalog before the session dropped it. The floor
// guards against replay-created ID collisions, not against persisted drops: replay
// must identity-apply the recorded ID so the entry is gone after recovery.
TEST_F(ReviewFixesTest, PersistedGraphDropBelowOIDFloorAppliesByIdentity) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH doomed_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP GRAPH doomed_graph;")->isSuccess());

    createDBAndConn();

    auto graphs = conn->query("CALL show_graphs() RETURN name ORDER BY name;");
    ASSERT_TRUE(graphs->isSuccess()) << graphs->getErrorMessage();
    while (graphs->hasNext()) {
        const auto name = graphs->getNext()->getValue(0)->getValue<std::string>();
        EXPECT_NE(name, "doomed_graph") << "drop of a persisted graph was skipped by replay";
    }
    graphs.reset();
    auto recreate = conn->query("CREATE GRAPH doomed_graph;");
    ASSERT_TRUE(recreate->isSuccess()) << recreate->getErrorMessage();
}

// A GRAPH_ENTRY drop tagged with an owning graph replays against that graph's catalog,
// where replay assigns subgraph IDs from the graph's own ID counter. The main pass's
// OID floor counts the main catalog's entries, so the tagged record's untranslated ID
// must skip the floor fallback's identity lookup: a match there is a replay-created
// subgraph of the same graph that happens to carry the recorded ID, not the entry the
// runtime dropped. The rolled-back CREATE below shifts the recorded IDs by one so the
// dropped table's tagged record collides with another table's replay-assigned subgraph
// exactly when the tag guard is missing.
TEST_F(ReviewFixesTest, TaggedSubgraphDropSkipsMainFloorIdentityLookup) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    // Two persisted graphs put the main pass's graph-ID floor at 2.
    ASSERT_TRUE(conn->query("CREATE GRAPH floor_one;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH drop_owner;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    ASSERT_TRUE(conn->query("USE GRAPH drop_owner;")->isSuccess());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE consumed(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE survivor(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("DROP TABLE t;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();

    std::unordered_set<std::string> subgraphs;
    main::DatabaseManager::Get(*getClientContext(*conn))
        ->withGraphCatalog("drop_owner", [&subgraphs](catalog::Catalog* catalog) {
            for (auto* entry :
                catalog->getGraphEntries(&transaction::DUMMY_CHECKPOINT_TRANSACTION)) {
                subgraphs.insert(entry->getName());
            }
        });
    EXPECT_TRUE(subgraphs.contains("survivor"))
        << "the tagged subgraph drop removed the surviving table's subgraph";
    EXPECT_FALSE(subgraphs.contains("t"));
}

// ALTER ADD/DROP FROM TO records carry the endpoint node-table IDs as bound at log time,
// and the ALTER-added connection is recorded under its physical rel-table OID. Natural
// graph-session recovery is identity-preserving (a rolled-back DDL rewinds the catalog
// counter), so this test guards the whole ALTER + replay lifecycle end to end under
// identity; CraftedAlterFromToEndpointsTranslateRecordedEntryIDs below forces a
// recorded/replayed ID gap and proves the translations themselves.
TEST_F(ReviewFixesTest, AlterFromToEndpointsResolveReplayedNodeIDs) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH alter_replay;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());

    {
        ASSERT_TRUE(conn->query("USE GRAPH alter_replay;")->isSuccess());
        ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE consumed(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Hobby(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE REL TABLE Knows(FROM Person TO Person);")->isSuccess());
        for (auto id = 1; id <= 2; id++) {
            auto insert = conn->query(std::format("CREATE (:Person {{id: {}}});", id));
            ASSERT_TRUE(insert->isSuccess()) << insert->getErrorMessage();
        }
        auto initialRel =
            conn->query("MATCH (a:Person {id: 1}), (b:Person {id: 2}) CREATE (a)-[:Knows]->(b);");
        ASSERT_TRUE(initialRel->isSuccess()) << initialRel->getErrorMessage();
        auto hobbyInsert = conn->query("CREATE (:Hobby {id: 9});");
        ASSERT_TRUE(hobbyInsert->isSuccess()) << hobbyInsert->getErrorMessage();
        auto alterResult = conn->query("ALTER TABLE Knows ADD FROM Hobby TO Person;");
        ASSERT_TRUE(alterResult->isSuccess()) << alterResult->getErrorMessage();
        auto addedRelResult =
            conn->query("MATCH (h:Hobby {id: 9}), (p:Person {id: 1}) CREATE (h)-[:Knows]->(p);");
        ASSERT_TRUE(addedRelResult->isSuccess()) << addedRelResult->getErrorMessage();
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    }

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH alter_replay;")->isSuccess());
    auto personResult = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    ASSERT_TRUE(personResult->isSuccess()) << personResult->getErrorMessage();
    ASSERT_EQ(personResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto hobbyResult = conn->query("MATCH (n:Hobby) RETURN COUNT(n);");
    ASSERT_TRUE(hobbyResult->isSuccess()) << hobbyResult->getErrorMessage();
    ASSERT_EQ(hobbyResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto initialRelResult = conn->query("MATCH (:Person)-[k:Knows]->(:Person) RETURN COUNT(k);");
    ASSERT_TRUE(initialRelResult->isSuccess()) << initialRelResult->getErrorMessage();
    ASSERT_EQ(initialRelResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto addedRelCount = conn->query("MATCH (:Hobby)-[k:Knows]->(:Person) RETURN COUNT(k);");
    ASSERT_TRUE(addedRelCount->isSuccess()) << addedRelCount->getErrorMessage();
    ASSERT_EQ(addedRelCount->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// The crafted WAL below appends owner-tagged records whose recorded entry IDs (node tables
// 100/200, group 300, per-connection rel-table OIDs 350/400) deliberately disagree with the
// IDs replay assigns in graph craft's empty catalog. CREATE replay translates the group's
// relTableInfos endpoints, ALTER ADD FROM TO translates its from/to IDs and re-registers the
// added connection under its recorded physical rel-table OID, and node/rel data records
// resolve their own table IDs and rel endpoints through the same map. Reading any of these
// raw binds the added connection to missing entries and misroutes the crafted rows.
TEST_F(ReviewFixesTest, CraftedAlterFromToEndpointsTranslateRecordedEntryID) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    {
        ASSERT_TRUE(conn->query("CREATE GRAPH craft;")->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        // Source entries for the crafted records; these tables replay into main's catalog.
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Hobby(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE REL TABLE Knows(FROM Person TO Person);")->isSuccess());
    }

    auto& context = *conn->getClientContext();
    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer;
        if (systemConfig->enableChecksums) {
            writer = std::make_shared<ChecksumWriter>(inMemWriter, *memoryManager);
        } else {
            writer = inMemWriter;
        }
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        const auto appendCraftRecord = [&appendRecord](WALRecord& record) {
            record.ownerCatalogName = "craft";
            appendRecord(record);
        };

        auto catalog = catalog::Catalog::Get(context);
        auto personCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Person")
                ->copy();
        auto hobbyCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Hobby")
                ->copy();
        auto knowsCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Knows")
                ->copy();
        auto& knowsGroup = knowsCopy->cast<catalog::RelGroupCatalogEntry>();
        auto recordedInfos = knowsGroup.getRelEntryInfos();
        for (const auto& recordedInfo : recordedInfos) {
            knowsGroup.dropFromToConnection(recordedInfo.nodePair.srcTableID,
                recordedInfo.nodePair.dstTableID);
        }
        personCopy->setOID(100);
        hobbyCopy->setOID(200);
        knowsGroup.addFromToConnection(100, 100, 350);
        knowsGroup.setOID(300);

        appendRecord(BeginTransactionRecord{});
        {
            CreateCatalogEntryRecord personCreate(personCopy.get(), false);
            appendCraftRecord(personCreate);
            CreateCatalogEntryRecord hobbyCreate(hobbyCopy.get(), false);
            appendCraftRecord(hobbyCreate);
            CreateCatalogEntryRecord knowsCreate(knowsCopy.get(), false);
            appendCraftRecord(knowsCreate);
            binder::BoundAlterInfo alterInfo(AlterType::ADD_FROM_TO_CONNECTION, "Knows",
                std::make_unique<binder::BoundExtraAlterFromToConnection>(200, 100));
            AlterTableEntryRecord alterRecord(&alterInfo, 400);
            appendCraftRecord(alterRecord);
        }
        appendRecord(CommitRecord{});

        appendRecord(BeginTransactionRecord{});
        {
            const auto craftNodeInsert = [&appendCraftRecord, memoryManager](
                                             common::table_id_t recordedTableID, int64_t key) {
                auto keyVector = std::make_unique<ValueVector>(LogicalTypeID::INT64, memoryManager);
                keyVector->setState(DataChunkState::getSingleValueDataChunkState());
                keyVector->setValue<int64_t>(0, key);
                keyVector->setNull(0, false);
                TableInsertionRecord insertRecord(recordedTableID, TableType::NODE, 1,
                    {keyVector.get()});
                appendCraftRecord(insertRecord);
            };
            const auto craftRelInsert = [&appendCraftRecord,
                                            memoryManager](common::table_id_t recordedTableID,
                                            nodeID_t src, nodeID_t dst) {
                auto srcVector =
                    std::make_unique<ValueVector>(LogicalTypeID::INTERNAL_ID, memoryManager);
                srcVector->setState(DataChunkState::getSingleValueDataChunkState());
                srcVector->setValue<nodeID_t>(0, src);
                srcVector->setNull(0, false);
                auto dstVector =
                    std::make_unique<ValueVector>(LogicalTypeID::INTERNAL_ID, memoryManager);
                dstVector->setState(DataChunkState::getSingleValueDataChunkState());
                dstVector->setValue<nodeID_t>(0, dst);
                dstVector->setNull(0, false);
                auto relIDVector =
                    std::make_unique<ValueVector>(LogicalTypeID::INTERNAL_ID, memoryManager);
                relIDVector->setState(DataChunkState::getSingleValueDataChunkState());
                relIDVector->setValue<nodeID_t>(0, nodeID_t{0, recordedTableID});
                relIDVector->setNull(0, false);
                TableInsertionRecord insertRecord(recordedTableID, TableType::REL, 1,
                    {srcVector.get(), dstVector.get(), relIDVector.get()});
                appendCraftRecord(insertRecord);
            };
            craftNodeInsert(100, 1);
            craftNodeInsert(100, 2);
            craftNodeInsert(200, 9);
            craftRelInsert(350, nodeID_t{0, 100}, nodeID_t{1, 100});
            craftRelInsert(400, nodeID_t{0, 200}, nodeID_t{0, 100});
        }
        appendRecord(CommitRecord{});

        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    conn.reset();
    database.reset();

    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH craft;")->isSuccess());
    auto personResult = conn->query("MATCH (n:Person) RETURN COUNT(n);");
    ASSERT_TRUE(personResult->isSuccess()) << personResult->getErrorMessage();
    ASSERT_EQ(personResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto hobbyResult = conn->query("MATCH (n:Hobby) RETURN COUNT(n);");
    ASSERT_TRUE(hobbyResult->isSuccess()) << hobbyResult->getErrorMessage();
    ASSERT_EQ(hobbyResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto initialRelResult = conn->query("MATCH (:Person)-[k:Knows]->(:Person) RETURN COUNT(k);");
    ASSERT_TRUE(initialRelResult->isSuccess()) << initialRelResult->getErrorMessage();
    ASSERT_EQ(initialRelResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto addedRelResult = conn->query("MATCH (:Hobby)-[k:Knows]->(:Person) RETURN COUNT(k);");
    ASSERT_TRUE(addedRelResult->isSuccess()) << addedRelResult->getErrorMessage();
    ASSERT_EQ(addedRelResult->getNext()->getValue(0)->getValue<int64_t>(), 1);
    // The neighbor reads resolve the stored dst node IDs by table ID, so they fail when a
    // replayed row keeps a stale recorded endpoint.
    auto initialNbrResult =
        conn->query("MATCH (:Person {id: 1})-[k:Knows]->(p:Person) RETURN p.id;");
    ASSERT_TRUE(initialNbrResult->isSuccess()) << initialNbrResult->getErrorMessage();
    ASSERT_TRUE(initialNbrResult->hasNext());
    ASSERT_EQ(initialNbrResult->getNext()->getValue(0)->getValue<int64_t>(), 2);
    auto addedNbrResult = conn->query("MATCH (:Hobby {id: 9})-[k:Knows]->(p:Person) RETURN p.id;");
    ASSERT_TRUE(addedNbrResult->isSuccess()) << addedNbrResult->getErrorMessage();
    ASSERT_TRUE(addedNbrResult->hasNext());
    ASSERT_EQ(addedNbrResult->getNext()->getValue(0)->getValue<int64_t>(), 1);

    common::table_id_t personID = common::INVALID_TABLE_ID;
    common::table_id_t hobbyID = common::INVALID_TABLE_ID;
    std::vector<catalog::RelTableCatalogInfo> recoveredRelEntryInfos;
    main::DatabaseManager::Get(*conn->getClientContext())
        ->withGraphCatalog("craft", [&](catalog::Catalog* graphCatalog) {
            personID =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Person")
                    ->getTableID();
            hobbyID =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Hobby")
                    ->getTableID();
            recoveredRelEntryInfos =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Knows")
                    ->constCast<catalog::RelGroupCatalogEntry>()
                    .getRelEntryInfos();
        });
    ASSERT_EQ(recoveredRelEntryInfos.size(), 2);
    const auto hasPair = [&](common::table_id_t src, common::table_id_t dst) {
        return std::any_of(recoveredRelEntryInfos.begin(), recoveredRelEntryInfos.end(),
            [&](const catalog::RelTableCatalogInfo& info) {
                return info.nodePair.srcTableID == src && info.nodePair.dstTableID == dst;
            });
    };
    ASSERT_TRUE(hasPair(personID, personID));
    ASSERT_TRUE(hasPair(hobbyID, personID));
}

// The DROP arm of the ALTER endpoint translation. The crafted WAL logs a committed
// DROP_FROM_TO record whose recorded endpoints (Hobby 200 → Person 100) disagree with
// the IDs replay assigns in graph craftdrop's empty catalog. dropFromToConnection
// silently preserves a pair it cannot match, so replaying the stale recorded pair
// would keep both connections; with the translation, exactly the Hobby→Person
// connection disappears while Person→Person survives under its recovered IDs.
TEST_F(ReviewFixesTest, CraftedAlterDropFromToEndpointsTranslateRecordedEntryID) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    {
        ASSERT_TRUE(conn->query("CREATE GRAPH craftdrop;")->isSuccess());
        ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
        // Source entries for the crafted records; these tables replay into main's catalog.
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Person(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE NODE TABLE Hobby(id INT64 PRIMARY KEY);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE REL TABLE Knows(FROM Person TO Person);")->isSuccess());
    }

    auto& context = *conn->getClientContext();
    BinaryData craftedWAL;
    {
        auto* memoryManager = MemoryManager::Get(context);
        auto inMemWriter = std::make_shared<InMemFileWriter>(*memoryManager);
        std::shared_ptr<Writer> writer;
        if (systemConfig->enableChecksums) {
            writer = std::make_shared<ChecksumWriter>(inMemWriter, *memoryManager);
        } else {
            writer = inMemWriter;
        }
        Serializer serializer{writer};
        const auto appendRecord = [&serializer, &writer](const WALRecord& record) {
            writer->onObjectBegin();
            WALRecord::serializeWithLength(serializer, record);
            writer->onObjectEnd();
        };
        const auto appendCraftRecord = [&appendRecord](WALRecord& record) {
            record.ownerCatalogName = "craftdrop";
            appendRecord(record);
        };

        auto catalog = catalog::Catalog::Get(context);
        auto personCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Person")
                ->copy();
        auto hobbyCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Hobby")
                ->copy();
        auto knowsCopy =
            catalog->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Knows")
                ->copy();
        auto& knowsGroup = knowsCopy->cast<catalog::RelGroupCatalogEntry>();
        auto recordedInfos = knowsGroup.getRelEntryInfos();
        for (const auto& recordedInfo : recordedInfos) {
            knowsGroup.dropFromToConnection(recordedInfo.nodePair.srcTableID,
                recordedInfo.nodePair.dstTableID);
        }
        personCopy->setOID(100);
        hobbyCopy->setOID(200);
        knowsGroup.addFromToConnection(100, 100, 350);
        knowsGroup.addFromToConnection(200, 100, 400);
        knowsGroup.setOID(300);

        appendRecord(BeginTransactionRecord{});
        {
            CreateCatalogEntryRecord personCreate(personCopy.get(), false);
            appendCraftRecord(personCreate);
            CreateCatalogEntryRecord hobbyCreate(hobbyCopy.get(), false);
            appendCraftRecord(hobbyCreate);
            CreateCatalogEntryRecord knowsCreate(knowsCopy.get(), false);
            appendCraftRecord(knowsCreate);
            binder::BoundAlterInfo alterInfo(AlterType::DROP_FROM_TO_CONNECTION, "Knows",
                std::make_unique<binder::BoundExtraAlterFromToConnection>(200, 100));
            AlterTableEntryRecord alterRecord(&alterInfo);
            appendCraftRecord(alterRecord);
        }
        appendRecord(CommitRecord{});

        auto bufferWriter = std::make_shared<BufferWriter>();
        inMemWriter->flush(*bufferWriter);
        craftedWAL = bufferWriter->getData();
    }
    conn.reset();
    database.reset();

    std::ofstream walFile{StorageUtils::getWALFilePath(databasePath),
        std::ios::binary | std::ios::app};
    ASSERT_TRUE(walFile.is_open());
    walFile.write(reinterpret_cast<const char*>(craftedWAL.data.get()),
        static_cast<std::streamsize>(craftedWAL.size));
    walFile.close();
    ASSERT_TRUE(walFile.good());

    createDBAndConn();
    auto openResult = conn->query("RETURN 1;");
    ASSERT_TRUE(openResult->isSuccess()) << openResult->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH craftdrop;")->isSuccess());

    common::table_id_t personID = common::INVALID_TABLE_ID;
    common::table_id_t hobbyID = common::INVALID_TABLE_ID;
    std::vector<catalog::RelTableCatalogInfo> recoveredRelEntryInfos;
    main::DatabaseManager::Get(*conn->getClientContext())
        ->withGraphCatalog("craftdrop", [&](catalog::Catalog* graphCatalog) {
            personID =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Person")
                    ->getTableID();
            hobbyID =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Hobby")
                    ->getTableID();
            recoveredRelEntryInfos =
                graphCatalog
                    ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "Knows")
                    ->constCast<catalog::RelGroupCatalogEntry>()
                    .getRelEntryInfos();
        });
    ASSERT_EQ(recoveredRelEntryInfos.size(), 1);
    const auto hasPair = [&](common::table_id_t src, common::table_id_t dst) {
        return std::any_of(recoveredRelEntryInfos.begin(), recoveredRelEntryInfos.end(),
            [&](const catalog::RelTableCatalogInfo& info) {
                return info.nodePair.srcTableID == src && info.nodePair.dstTableID == dst;
            });
    };
    ASSERT_TRUE(hasPair(personID, personID));
    ASSERT_FALSE(hasPair(hobbyID, personID));
}

// The whole lifecycle in one explicit transaction makes recovery replay the drop inside
// the same recovery transaction that created the dropped graph's catalog entries. The
// transaction's undo records point into that catalog, so replay must unregister it
// without destroying it until the pass ends. The runtime drop faces the same constraint:
// it parks the catalog on the transaction so the commit below cannot apply its records
// to freed memory, no matter what the later same-name recreation allocates there.
TEST_F(ReviewFixesTest, DroppedGraphInSingleTransactionReplaysCleanly) {
    if (inMemMode) {
        GTEST_SKIP();
    }

    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    {
        auto beginTx = conn->query("BEGIN TRANSACTION;");
        ASSERT_TRUE(beginTx->isSuccess()) << beginTx->getErrorMessage();
        ASSERT_TRUE(conn->query("CREATE GRAPH churn_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
        ASSERT_TRUE(
            conn->query("CREATE NODE TABLE Gen1(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
        // Gen1 is DDL-only on purpose: staging rows into it before the drop would hit
        // the pre-existing local-storage generation conflation (drop + recreate in one
        // transaction), which is tracked as a separate follow-up.
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        ASSERT_TRUE(conn->query("DROP GRAPH churn_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE GRAPH churn_graph;")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
        ASSERT_TRUE(
            conn->query("CREATE NODE TABLE Gen2(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
        ASSERT_TRUE(conn->query("CREATE (:Gen2 {id: 2, name: 'two'});")->isSuccess());
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
        auto commitTx = conn->query("COMMIT;");
        ASSERT_TRUE(commitTx->isSuccess()) << commitTx->getErrorMessage();
        ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
        auto committedIds = conn->query("MATCH (n:Gen2) RETURN n.id ORDER BY n.id;");
        ASSERT_TRUE(committedIds->isSuccess()) << committedIds->getErrorMessage();
        std::vector<int64_t> committed;
        while (committedIds->hasNext()) {
            committed.push_back(committedIds->getNext()->getValue(0)->getValue<int64_t>());
        }
        EXPECT_EQ(committed, (std::vector<int64_t>{2}));
        ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    }

    createDBAndConn();

    ASSERT_TRUE(conn->query("USE GRAPH churn_graph;")->isSuccess());
    auto result = conn->query("MATCH (n:Gen2 {id: 2}) RETURN n.name;");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "two");
    EXPECT_FALSE(result->hasNext());
    auto replayedIds = conn->query("MATCH (n:Gen2) RETURN n.id ORDER BY n.id;");
    ASSERT_TRUE(replayedIds->isSuccess()) << replayedIds->getErrorMessage();
    std::vector<int64_t> replayed;
    while (replayedIds->hasNext()) {
        replayed.push_back(replayedIds->getNext()->getValue(0)->getValue<int64_t>());
    }
    EXPECT_EQ(replayed, (std::vector<int64_t>{2}));
    auto gen1 = conn->query("MATCH (n:Gen1) RETURN COUNT(n);");
    EXPECT_FALSE(gen1->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
}

// DROP GRAPH removes the catalog's liveness identity from the manager immediately, even
// though the catalog itself stays parked on the dropping transaction until commit. The
// undo-buffer liveness guard relies on that identity: records owned by a dropped graph
// must be rejected while the catalog is parked, not admitted into retired storage, and
// the registry must not keep a stale identity after the transaction frees the catalog.
TEST_F(ReviewFixesTest, DroppedGraphLivenessIdentityRemovedAtDrop) {
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    ASSERT_TRUE(conn->query("CREATE GRAPH gone_graph;")->isSuccess());
    catalog::Catalog* droppedCatalog = nullptr;
    main::DatabaseManager::Get(*getClientContext(*conn))
        ->withGraphCatalog("gone_graph",
            [&droppedCatalog](catalog::Catalog* catalog) { droppedCatalog = catalog; });
    ASSERT_NE(droppedCatalog, nullptr);
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("DROP GRAPH gone_graph;")->isSuccess());
    auto invoked = false;
    EXPECT_FALSE(main::DatabaseManager::Get(*getClientContext(*conn))
                     ->withGraphCatalogIfAlive(droppedCatalog, [&invoked] { invoked = true; }));
    EXPECT_FALSE(invoked);
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
}

// A transaction holding a graph-owned catalog-entry undo record must skip the record once
// another connection's committed DROP GRAPH has retired the owning catalog: the version chain
// and the catalog set the record points into dangle with it, so applying the rollback would
// write through freed memory instead of restoring anything a reader can still reach. The
// live-owner row asserts the same rollback path still removes an uncommitted entry when the
// owning graph survives.
TEST_F(ReviewFixesTest, RollbackSkipsDroppedGraphCatalogEntryUndo) {
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    conn->query("CALL enable_multi_writes=true;");
    ASSERT_TRUE(conn->query("CREATE GRAPH live_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH doomed_graph;")->isSuccess());

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH live_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH live_graph;")->isSuccess());
    auto uncommitted = conn->query("MATCH (n:t) RETURN count(n);");
    EXPECT_FALSE(uncommitted->isSuccess()) << "rollback left the uncommitted table resolvable";
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    main::Connection dropConn(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH doomed_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE t(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(dropConn.query("DROP GRAPH doomed_graph;")->isSuccess());
    auto rollback = conn->query("ROLLBACK;");
    ASSERT_TRUE(rollback->isSuccess()) << rollback->getErrorMessage();
    auto probe = conn->query("RETURN 1;");
    ASSERT_TRUE(probe->isSuccess()) << probe->getErrorMessage();
    ASSERT_EQ(probe->getNext()->getValue(0)->getValue<int64_t>(), 1);
    auto graphs = conn->query("CALL show_graphs() RETURN name;");
    ASSERT_TRUE(graphs->isSuccess()) << graphs->getErrorMessage();
    while (graphs->hasNext()) {
        const auto name = graphs->getNext()->getValue(0)->getValue<std::string>();
        EXPECT_NE(name, "doomed_graph") << "the skipped rollback resurrected the dropped graph";
    }
}

// The sequence counterpart of the rollback above: advancing a graph-owned sequence inside a
// transaction records the owning catalog with the restore data. After another connection's
// committed DROP GRAPH retires that catalog, the rollback must skip restoring the dead
// sequence; with the owner alive it must still restore the sequence state the transaction
// consumed.
TEST_F(ReviewFixesTest, RollbackSkipsDroppedGraphSequenceUndo) {
    conn->query("CALL auto_checkpoint=false;");
    conn->query("CALL force_checkpoint_on_close=false;");
    conn->query("CALL enable_multi_writes=true;");
    ASSERT_TRUE(conn->query("CREATE GRAPH live_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE GRAPH doomed_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH live_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE live_seq;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH doomed_graph;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE SEQUENCE doomed_seq;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH live_graph;")->isSuccess());
    auto consumed = conn->query("RETURN nextval('live_seq');");
    ASSERT_TRUE(consumed->isSuccess()) << consumed->getErrorMessage();
    const auto consumedVal = consumed->getNext()->getValue(0)->getValue<int64_t>();
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH live_graph;")->isSuccess());
    auto restored = conn->query("RETURN nextval('live_seq');");
    ASSERT_TRUE(restored->isSuccess()) << restored->getErrorMessage();
    EXPECT_EQ(restored->getNext()->getValue(0)->getValue<int64_t>(), consumedVal)
        << "rollback did not restore the sequence state the transaction consumed";
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());

    main::Connection dropConn(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    ASSERT_TRUE(conn->query("USE GRAPH doomed_graph;")->isSuccess());
    auto doomedUse = conn->query("RETURN nextval('doomed_seq');");
    ASSERT_TRUE(doomedUse->isSuccess()) << doomedUse->getErrorMessage();
    ASSERT_TRUE(conn->query("USE GRAPH main;")->isSuccess());
    ASSERT_TRUE(dropConn.query("DROP GRAPH doomed_graph;")->isSuccess());
    auto rollback = conn->query("ROLLBACK;");
    ASSERT_TRUE(rollback->isSuccess()) << rollback->getErrorMessage();
    auto probe = conn->query("RETURN 1;");
    ASSERT_TRUE(probe->isSuccess()) << probe->getErrorMessage();
    ASSERT_EQ(probe->getNext()->getValue(0)->getValue<int64_t>(), 1);
}

// Regression tests for #1050: a checkpoint that fails after the PK index storage phase must
// leave lookups, uniqueness and reopen behaving as if the checkpoint had not run. The PK
// index used to publish read headers and clear its local storage mid-checkpoint, which
// rollback could not restore (lost keys, accepted duplicates, unopenable DB).
class FailedCheckpointPKIndexTest : public PrivateApiTest {
public:
    std::string getInputDir() override { return "empty"; }

    void SetUp() override {
        PrivateApiTest::SetUp();
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    }

    void failCheckpointOnSerialization() const {
        FlakyCheckpointer flakyCheckpointer([](main::ClientContext& context) {
            return std::make_unique<FlakyCheckpointerFailsOnSerialization>(context);
        });
        auto context = getClientContext(*conn);
        flakyCheckpointer.setCheckpointer(*context);
        ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
        FlakyCheckpointer::resetCheckpointer(*context);
    }

    void checkpoint() const {
        auto res = conn->query("CHECKPOINT;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }

    // Asserts every key in [begin, end) resolves through a PK point lookup.
    void checkPointLookups(const std::function<std::string(int64_t)>& keyOf, int64_t begin,
        int64_t end, const char* phase) const {
        for (auto k = begin; k < end; k++) {
            auto res =
                conn->query(std::format("MATCH (t:test) WHERE t.id = {} RETURN t.id;", keyOf(k)));
            ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
            ASSERT_TRUE(res->hasNext()) << phase << ": PK lookup missed key " << k;
            int rows = 0;
            while (res->hasNext()) {
                res->getNext();
                rows++;
            }
            EXPECT_EQ(rows, 1) << phase << ": key " << k << " returned " << rows << " rows";
        }
    }

    void checkCount(int64_t expected) const {
        auto res = conn->query("MATCH (t:test) RETURN COUNT(t);");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
        ASSERT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), expected);
    }
};

TEST_F(FailedCheckpointPKIndexTest, Int64LookupsSurviveFailedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    for (auto i = 0; i < 300; i++) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", i, i))->isSuccess());
    }
    checkpoint();
    for (auto i = 300; i < 400; i++) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", i, i))->isSuccess());
    }
    failCheckpointOnSerialization();
    // Keys inserted since the last checkpoint must still resolve, and duplicates of both
    // old and new keys must still be rejected.
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 0, 400, "after failure");
    EXPECT_FALSE(conn->query("CREATE (:test {id: 10, v: -1});")->isSuccess());
    EXPECT_FALSE(conn->query("CREATE (:test {id: 350, v: -1});")->isSuccess());
    checkCount(400);
    // A retry must persist the correct state, and it must survive a reopen.
    checkpoint();
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 0, 400, "after retry");
    checkCount(400);
    createDBAndConn();
    checkCount(400);
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 0, 400, "after reopen");
}

TEST_F(FailedCheckpointPKIndexTest, StringLookupsSurviveFailedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE test(id STRING PRIMARY KEY, v INT64);")->isSuccess());
    const auto keyOf = [](int64_t k) {
        return std::format("'a-key-longer-than-twelve-bytes-{:04d}'", k);
    };
    for (auto i = 0; i < 100; i++) {
        ASSERT_TRUE(conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", keyOf(i), i))
                        ->isSuccess());
    }
    checkpoint();
    for (auto i = 100; i < 140; i++) {
        ASSERT_TRUE(conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", keyOf(i), i))
                        ->isSuccess());
    }
    failCheckpointOnSerialization();
    checkPointLookups(keyOf, 0, 140, "after failure");
    EXPECT_FALSE(
        conn->query(std::format("CREATE (:test {{id: {}, v: -1}});", keyOf(3)))->isSuccess());
    EXPECT_FALSE(
        conn->query(std::format("CREATE (:test {{id: {}, v: -1}});", keyOf(120)))->isSuccess());
    checkCount(140);
    checkpoint();
    checkPointLookups(keyOf, 0, 140, "after retry");
    checkCount(140);
    createDBAndConn();
    checkCount(140);
    checkPointLookups(keyOf, 0, 140, "after reopen");
}

// These retry right after the failed checkpoint. The tests above insert duplicates first, whose
// rollback makes the retry rewrite the metadata, which hides the skip.
TEST_F(FailedCheckpointPKIndexTest, FirstIndexCheckpointSurvivesFailedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    checkpoint();
    // The index's first keys: it has no header page on disk yet.
    for (auto i = 0; i < 100; i++) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", i, i))->isSuccess());
    }
    failCheckpointOnSerialization();
    checkpoint();
    createDBAndConn();
    checkCount(100);
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 0, 100, "after reopen");
    EXPECT_FALSE(conn->query("CREATE (:test {id: 10, v: -1});")->isSuccess());
    checkCount(100);
}

TEST_F(FailedCheckpointPKIndexTest, RetryWithoutWritesKeepsKeysOnce) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    for (auto i = 0; i < 300; i++) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", i, i))->isSuccess());
    }
    checkpoint();
    for (auto i = 300; i < 400; i++) {
        ASSERT_TRUE(
            conn->query(std::format("CREATE (:test {{id: {}, v: {}}});", i, i))->isSuccess());
    }
    failCheckpointOnSerialization();
    checkpoint();
    createDBAndConn();
    checkCount(400);
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 0, 400, "after reopen");
    // Each key is in the index once: deleting one leaves nothing to find, and it can be added
    // again.
    ASSERT_TRUE(conn->query("MATCH (t:test {id: 350}) DELETE t;")->isSuccess());
    auto res = conn->query("MATCH (t:test) WHERE t.id = 350 RETURN t.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_FALSE(res->hasNext());
    EXPECT_TRUE(conn->query("CREATE (:test {id: 350, v: -1});")->isSuccess());
    EXPECT_FALSE(conn->query("CREATE (:test {id: 10, v: -1});")->isSuccess());
    checkCount(400);
}

TEST_F(FailedCheckpointPKIndexTest, RelChangesSurviveFailedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE knows(FROM test TO test);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 9) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    checkpoint();
    // Only the rel table changes before the failed checkpoint.
    ASSERT_TRUE(conn->query("MATCH (a:test), (b:test) WHERE b.id = a.id + 1 "
                            "CREATE (a)-[:knows]->(b);")
                    ->isSuccess());
    failCheckpointOnSerialization();
    checkpoint();
    createDBAndConn();
    auto res = conn->query("MATCH (:test)-[k:knows]->(:test) RETURN COUNT(k);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 9);
}

// Enough keys for the failed checkpoint to add overflow slots: the retry must merge the keys into
// the slot pages as they were before it, not into its shadow pages.
TEST_F(FailedCheckpointPKIndexTest, RetryMergesKeysIntoSlotsOnce) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    checkpoint();
    ASSERT_TRUE(
        conn->query("UNWIND range(300, 30299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    failCheckpointOnSerialization();
    checkpoint();
    createDBAndConn();
    checkCount(30300);
    const auto keyOf = [](int64_t k) { return std::to_string(k); };
    checkPointLookups(keyOf, 0, 400, "after reopen");
    checkPointLookups(keyOf, 30000, 30300, "after reopen");
    EXPECT_FALSE(conn->query("CREATE (:test {id: 15000, v: -1});")->isSuccess());
}

// The same with a write before the retry, which makes the retry checkpoint the table on main too.
TEST_F(FailedCheckpointPKIndexTest, RetryAfterAWriteMergesKeysIntoSlotsOnce) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    checkpoint();
    ASSERT_TRUE(
        conn->query("UNWIND range(300, 30299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    failCheckpointOnSerialization();
    ASSERT_TRUE(conn->query("CREATE (:test {id: 40000, v: 0});")->isSuccess());
    checkpoint();
    createDBAndConn();
    checkCount(30301);
    const auto keyOf = [](int64_t k) { return std::to_string(k); };
    checkPointLookups(keyOf, 30000, 30300, "after reopen");
    checkPointLookups(keyOf, 40000, 40001, "after reopen");
    EXPECT_FALSE(conn->query("CREATE (:test {id: 15000, v: -1});")->isSuccess());
}

// The checkpoint fails in the second table, after the first one is done. The retry also applies
// the failed attempt's shadow page of the in-place update, which the rollback keeps, so this
// passes without the epoch restore too; the tests above fail without it.
TEST_F(FailedCheckpointPKIndexTest, FailureInALaterTableKeepsTheEarlierTablesChanges) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE a(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE b(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 299) AS i CREATE (:a {id: i, v: i});")->isSuccess());
    checkpoint();
    // Updated in place, so the checkpoint of `a` allocates no pages; the new rows of `b` do.
    ASSERT_TRUE(conn->query("MATCH (x:a) WHERE x.id = 7 SET x.v = 5;")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(0, 99) AS i CREATE (:b {id: i, v: i});")->isSuccess());
    auto context = getClientContext(*conn);
    bool failed = false;
    FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
        return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
    });
    flakyCheckpointer.setCheckpointer(*context);
    ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
    FlakyCheckpointer::resetCheckpointer(*context);
    ASSERT_TRUE(failed);
    checkpoint();
    createDBAndConn();
    auto res = conn->query("MATCH (x:a) WHERE x.id = 7 RETURN x.v;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 5);
    res = conn->query("MATCH (x:b) RETURN COUNT(*);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 100);
}

// The failed checkpoint adds slot pages to the index, and its rollback must drop their shadow
// copies with those of the pages that were already there.
TEST_F(FailedCheckpointPKIndexTest, RollbackDropsShadowsOfAddedSlotPages) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CREATE NODE TABLE test(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(
        conn->query("UNWIND range(0, 299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    checkpoint();
    auto* storageManager = getClientContext(*conn)->getDatabase()->getStorageManager();
    const auto* dataFH = storageManager->getDataFH();
    const auto numPagesBefore = dataFH->getNumPages();
    ASSERT_TRUE(
        conn->query("UNWIND range(300, 30299) AS i CREATE (:test {id: i, v: i});")->isSuccess());
    failCheckpointOnSerialization();
    ASSERT_GT(dataFH->getNumPages(), numPagesBefore);
    auto numShadowedNewPages = 0u;
    for (auto pageIdx = numPagesBefore; pageIdx < dataFH->getNumPages(); pageIdx++) {
        if (storageManager->getShadowFile().hasShadowPage(dataFH->getFileIndex(), pageIdx)) {
            numShadowedNewPages++;
        }
    }
    EXPECT_EQ(numShadowedNewPages, 0u);
    checkpoint();
    createDBAndConn();
    checkCount(30300);
    checkPointLookups([](int64_t k) { return std::to_string(k); }, 30000, 30300, "after reopen");
}

// A rel scan that is already in progress keeps the CSR header, persistent group, in-memory
// groups, and CSR index it started with. A checkpoint may replace those while the scan runs.
#ifndef __SINGLE_THREADED__
class ScanPauser {
public:
    static ScanPauser& get() {
        static ScanPauser pauser;
        return pauser;
    }

    void reset() {
        std::lock_guard lck{mtx};
        paused = false;
        released = false;
        numCalls = 0;
    }

    static int64_t pauseScan(int64_t value) {
        auto& pauser = get();
        std::unique_lock lck{pauser.mtx};
        if (pauser.numCalls++ == 0) {
            pauser.paused = true;
            pauser.cv.notify_all();
            pauser.cv.wait_for(lck, std::chrono::seconds(60), [&] { return pauser.released; });
        }
        return value;
    }

    bool waitUntilPaused() {
        std::unique_lock lck{mtx};
        return cv.wait_for(lck, std::chrono::seconds(60), [&] { return paused; });
    }

    void release() {
        std::lock_guard lck{mtx};
        released = true;
        cv.notify_all();
    }

private:
    std::mutex mtx;
    std::condition_variable cv;
    bool paused = false;
    bool released = false;
    uint64_t numCalls = 0;
};

// A forward scan of the rels of node 0 that the test advances one vector at a time, in its own
// read transaction, so the test decides what happens between two vectors and when the scan lets
// go of what it pinned.
class DirectRelScan {
public:
    // `context` is the client context of `readConn`.
    DirectRelScan(std::unique_ptr<main::Connection> readConn_, main::ClientContext* context,
        RelTable& relTable, bool randomLookup)
        : readConn{std::move(readConn_)}, relTable{relTable}, srcVector{LogicalType::INTERNAL_ID()},
          dstVector{LogicalType::INTERNAL_ID()}, wVector{LogicalType::INT64()} {
        const auto begin = readConn->query("BEGIN TRANSACTION READ ONLY;");
        EXPECT_TRUE(begin->isSuccess()) << begin->getErrorMessage();
        transaction = Transaction::Get(*context);
        const auto catalog = catalog::Catalog::Get(*context);
        const auto relGroupEntry = catalog->getTableCatalogEntry(transaction, "K")
                                       ->ptrCast<catalog::RelGroupCatalogEntry>();
        nodeTableID = catalog->getTableCatalogEntry(transaction, "P")->getTableID();
        const auto srcState = std::make_shared<DataChunkState>();
        srcVector.setState(srcState);
        srcState->getSelVectorUnsafe().setSelSize(1);
        outState = std::make_shared<DataChunkState>();
        dstVector.setState(outState);
        wVector.setState(outState);
        scanState = std::make_unique<RelTableScanState>(*MemoryManager::Get(*context), &srcVector,
            std::vector<ValueVector*>{&dstVector, &wVector}, outState, randomLookup);
        scanState->setToTable(transaction, &relTable,
            {NBR_ID_COLUMN_ID, relGroupEntry->getColumnID("w")}, {}, RelDataDirection::FWD);
    }

    // Starts a scan of the rels of the node at `boundNodeOffset`.
    void start(offset_t boundNodeOffset = 0) {
        srcVector.setValue(0, nodeID_t{boundNodeOffset, nodeTableID});
        relTable.initScanState(transaction, *scanState);
    }

    // Appends the rels of up to `maxVectors` more vectors to `ws`. Returns false once the scan
    // is exhausted.
    bool scan(std::vector<int64_t>& ws, std::string& error, uint64_t maxVectors = UINT64_MAX) {
        for (auto i = 0u; i < maxVectors; i++) {
            if (!relTable.scan(transaction, *scanState)) {
                return false;
            }
            const auto& selVector = outState->getSelVector();
            for (auto j = 0u; j < selVector.getSelSize(); j++) {
                const auto pos = selVector[j];
                const auto w = wVector.getValue<int64_t>(pos);
                const auto dstOffset = dstVector.readNodeOffset(pos);
                if (static_cast<offset_t>(std::abs(w)) != dstOffset) {
                    error = std::format("rel with w {} points to node {}", w, dstOffset);
                }
                ws.push_back(w);
            }
        }
        return true;
    }

    // Scans the whole list of a node from the start, sorted.
    std::vector<int64_t> scanAll(std::string& error, offset_t boundNodeOffset = 0) {
        std::vector<int64_t> ws;
        start(boundNodeOffset);
        scan(ws, error);
        std::sort(ws.begin(), ws.end());
        return ws;
    }

    void release() const { scanState->releaseScanPin(); }

private:
    // Declared first, destroyed last: the scan state must not outlive its transaction.
    std::unique_ptr<main::Connection> readConn;
    RelTable& relTable;
    Transaction* transaction = nullptr;
    table_id_t nodeTableID = INVALID_TABLE_ID;
    std::shared_ptr<DataChunkState> outState;
    ValueVector srcVector;
    ValueVector dstVector;
    ValueVector wVector;
    std::unique_ptr<RelTableScanState> scanState;
};

class CheckpointRunningRelScanTest : public FlakyCheckpointerTest {
public:
    static constexpr int64_t numDsts = 6000;

    void SetUp() override {
        FlakyCheckpointerTest::SetUp();
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
        runQuery("CREATE NODE TABLE P(id INT64 PRIMARY KEY);");
        runQuery("CREATE REL TABLE K(FROM P TO P, w INT64);");
        runQuery(std::format("UNWIND range(0, {}) AS i CREATE (:P {{id: i}});", numDsts));
        runQuery("CHECKPOINT;");
        ScanPauser::get().reset();
        conn->createScalarFunction("pause_scan", &ScanPauser::pauseScan);
    }

    void runQuery(const std::string& query) const {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    }

    // Runs one CHECKPOINT that calls `readFunc` right before the shadow pages are applied.
    void checkpointWithReadInWindow(const std::function<void()>& readFunc) const {
        auto context = getClientContext(*conn);
        FlakyCheckpointer checkpointer([&](main::ClientContext& clientContext) {
            return std::make_unique<CheckpointerWithReadBeforeApplyingShadowPages>(clientContext,
                readFunc);
        });
        checkpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }

    // All rels come from node 0, so a single bound node has many more rels than fit in one
    // vector and a scan of its list pauses in the middle.
    void insertRels(int64_t start, int64_t end) const {
        runQuery(std::format("MATCH (a:P), (b:P) WHERE a.id = 0 AND b.id >= {} AND b.id < {} "
                             "CREATE (a)-[:K {{w: b.id}}]->(b);",
            start, end));
    }

    static std::string scanQuery(bool pause) {
        // Only properties of the rels and the neighbor IDs stored with them, so that the rel scan
        // and pause_scan run in the same pipeline, one vector at a time.
        return std::format("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 RETURN {}, offset(id(b));",
            pause ? "pause_scan(r.w)" : "r.w");
    }

    std::vector<int64_t> scanRels(bool pause, std::string& error) const {
        auto readConn = std::make_unique<main::Connection>(database.get());
        readConn->setMaxNumThreadForExec(1);
        auto res = readConn->query(scanQuery(pause));
        std::vector<int64_t> ws;
        if (!res->isSuccess()) {
            error = res->getErrorMessage();
            return ws;
        }
        while (res->hasNext()) {
            auto row = res->getNext();
            const auto w = row->getValue(0)->getValue<int64_t>();
            // A test may negate w to leave a pending update on a rel.
            if (std::abs(w) != row->getValue(1)->getValue<int64_t>()) {
                error = std::format("rel with w {} points to node {}", w,
                    row->getValue(1)->getValue<int64_t>());
            }
            ws.push_back(w);
        }
        std::sort(ws.begin(), ws.end());
        return ws;
    }

    static std::vector<int64_t> expectedRels(int64_t start, int64_t end,
        const std::unordered_set<int64_t>& deleted = {}) {
        std::vector<int64_t> result;
        for (auto i = start; i < end; i++) {
            if (!deleted.contains(i)) {
                result.push_back(i);
            }
        }
        return result;
    }

    static void checkRels(const std::vector<int64_t>& actual, const std::vector<int64_t>& expected,
        const std::string& when) {
        std::vector<int64_t> missing, extra;
        std::set_difference(expected.begin(), expected.end(), actual.begin(), actual.end(),
            std::back_inserter(missing));
        std::set_difference(actual.begin(), actual.end(), expected.begin(), expected.end(),
            std::back_inserter(extra));
        EXPECT_EQ(actual.size(), expected.size()) << when;
        EXPECT_TRUE(missing.empty() && extra.empty())
            << when << ": " << missing.size() << " rels missing (first "
            << (missing.empty() ? -1 : missing.front()) << "), " << extra.size()
            << " unexpected (first " << (extra.empty() ? -1 : extra.front()) << ")";
    }

    // Starts a scan of the rels of node 0, pauses it after its first vector, runs a checkpoint
    // and resumes the scan either inside the checkpoint's shadow page window or after the
    // checkpoint has finished.
    std::vector<int64_t> scanAcrossCheckpoint(bool resumeInShadowWindow, std::string& error) {
        auto& pauser = ScanPauser::get();
        std::vector<int64_t> ws;
        std::thread reader([&]() { ws = scanRels(true /*pause*/, error); });
        if (!pauser.waitUntilPaused()) {
            pauser.release();
            reader.join();
            ADD_FAILURE() << "the scan did not reach pause_scan";
            return ws;
        }
        auto checkpoint = std::async(std::launch::async, [&]() {
            if (!resumeInShadowWindow) {
                auto res = conn->query("CHECKPOINT;");
                return res->isSuccess() ? std::string{} : res->getErrorMessage();
            }
            std::string checkpointError;
            checkpointWithReadInWindow([&]() {
                pauser.release();
                reader.join();
            });
            return checkpointError;
        });
        if (checkpoint.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
            pauser.release();
            ADD_FAILURE() << "the checkpoint is blocked by the paused read";
        }
        const auto checkpointError = checkpoint.get();
        EXPECT_TRUE(checkpointError.empty()) << checkpointError;
        if (!resumeInShadowWindow) {
            pauser.release();
            reader.join();
        }
        return ws;
    }

    RelTable& relTableK() const {
        auto context = getClientContext(*conn);
        const auto relGroupEntry = catalog::Catalog::Get(*context)
                                       ->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, "K")
                                       ->ptrCast<catalog::RelGroupCatalogEntry>();
        return StorageManager::Get(*context)
            ->getTable(relGroupEntry->getSingleRelEntryInfo().oid)
            ->cast<RelTable>();
    }

    // The pages of the persistent forward CSR group that holds the rels of node 0.
    std::unordered_set<page_idx_t> fwdGroupPages() const {
        std::unordered_set<page_idx_t> pages;
        auto addPages = [&](const ColumnChunk& chunk) {
            for (const auto* segment : chunk.getSegments()) {
                const auto& metadata = segment->getMetadata();
                for (auto i = 0u; i < metadata.getNumPages(); i++) {
                    pages.insert(metadata.getStartPageIdx() + i);
                }
            }
        };
        const auto* nodeGroup =
            relTableK().getDirectedTableData(RelDataDirection::FWD)->getNodeGroup(0);
        const auto* persistentGroup =
            nodeGroup == nullptr ? nullptr :
                                   nodeGroup->cast<CSRNodeGroup>().getPersistentChunkedGroup();
        if (persistentGroup == nullptr) {
            return pages;
        }
        for (auto i = 0u; i < persistentGroup->getNumColumns(); i++) {
            addPages(persistentGroup->getColumnChunk(i));
        }
        const auto& csrHeader = persistentGroup->cast<ChunkedCSRNodeGroup>().getCSRHeader();
        addPages(*csrHeader.offset);
        addPages(*csrHeader.length);
        return pages;
    }

    size_t numRetainedSnapshots() const {
        const auto* nodeGroup =
            relTableK().getDirectedTableData(RelDataDirection::FWD)->getNodeGroup(0);
        return nodeGroup == nullptr ? 0 : nodeGroup->cast<CSRNodeGroup>().getNumRetainedSnapshots();
    }

    // The parked snapshot of node 0's rels seen through a reader connection.
    static std::vector<int64_t> readNodeZeroRels(main::Connection& readerConn) {
        std::vector<int64_t> ws;
        auto res =
            readerConn.query("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 RETURN r.w ORDER BY r.w;");
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        if (!res->isSuccess()) {
            return ws;
        }
        while (res->hasNext()) {
            ws.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
        }
        return ws;
    }

    // The pages the free space manager would hand out again.
    std::unordered_set<page_idx_t> reusablePages() const {
        std::unordered_set<page_idx_t> pages;
        const auto* pageManager =
            StorageManager::Get(*getClientContext(*conn))->getDataFH()->getPageManager();
        for (const auto& range : pageManager->getFreeEntries(0, pageManager->getNumFreeEntries())) {
            for (auto i = 0u; i < range.numPages; i++) {
                pages.insert(range.startPageIdx + i);
            }
        }
        return pages;
    }

    std::unique_ptr<DirectRelScan> startRelScan(bool randomLookup) const {
        auto readConn = std::make_unique<main::Connection>(database.get());
        auto* context = getClientContext(*readConn);
        auto relScan = std::make_unique<DirectRelScan>(std::move(readConn), context, relTableK(),
            randomLookup);
        relScan->start();
        return relScan;
    }

    static constexpr int64_t updatedRel = 3000;
    static constexpr int64_t numRelsOfNode1 = 10;

    // Rels 1..3999 of node 0 are persistent, as are the rels of node 1 (to nodes
    // 1..numRelsOfNode1). Not checkpointed yet: rels 4000..numDsts-1, the deletion of every
    // 7th rel, and an update that negates w of rel `updatedRel`. Returns the rels of node 0 a
    // reader should see.
    // If `deleteInMemRels` is false, only persistent rels are deleted.
    std::vector<int64_t> setUpPersistentRelsWithPendingChanges(bool deleteInMemRels = true) const {
        insertRels(1, 4000);
        runQuery(std::format("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id >= 1 AND b.id <= {} "
                             "CREATE (a)-[:K {{w: b.id}}]->(b);",
            numRelsOfNode1));
        runQuery("CHECKPOINT;");
        insertRels(4000, numDsts);
        const auto deleteEnd = deleteInMemRels ? numDsts : 4000;
        runQuery(std::format(
            "MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 AND r.w < {} DELETE r;",
            deleteEnd));
        runQuery(std::format(
            "MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND b.id = {} SET r.w = -r.w;", updatedRel));
        std::unordered_set<int64_t> deleted{updatedRel};
        for (auto i = 7; i < deleteEnd; i += 7) {
            deleted.insert(i);
        }
        auto expected = expectedRels(1, numDsts, deleted);
        expected.insert(expected.begin(), -updatedRel);
        return expected;
    }
};

// The rels are only in memory, so the checkpoint flushes them into a new persistent CSR group
// and clears the in-memory groups while the scan is reading them.
TEST_F(CheckpointRunningRelScanTest, InMemoryRelScanStraddlesCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, numDsts);
    std::string error;
    const auto ws = scanAcrossCheckpoint(false /*resumeInShadowWindow*/, error);
    EXPECT_TRUE(error.empty()) << error;
    checkRels(ws, expectedRels(1, numDsts), "scan resumed after the checkpoint");
}

// The rels are persistent, and the checkpoint rewrites the CSR group of node 0 (new rels and
// deletions) while the scan is reading the old one.
TEST_F(CheckpointRunningRelScanTest, PersistentRelScanStraddlesCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    insertRels(4000, numDsts);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    std::unordered_set<int64_t> deleted;
    for (auto i = 7; i < numDsts; i += 7) {
        deleted.insert(i);
    }
    std::string error;
    const auto ws = scanAcrossCheckpoint(false /*resumeInShadowWindow*/, error);
    EXPECT_TRUE(error.empty()) << error;
    checkRels(ws, expectedRels(1, numDsts, deleted), "scan resumed after the checkpoint");
}

TEST_F(CheckpointRunningRelScanTest, PersistentRelScanResumesInShadowWindow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    insertRels(4000, numDsts);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    std::unordered_set<int64_t> deleted;
    for (auto i = 7; i < numDsts; i += 7) {
        deleted.insert(i);
    }
    std::string error;
    const auto ws = scanAcrossCheckpoint(true /*resumeInShadowWindow*/, error);
    EXPECT_TRUE(error.empty()) << error;
    checkRels(ws, expectedRels(1, numDsts, deleted), "scan resumed in the shadow page window");
}

// A rel scan that starts in the shadow page window of a checkpoint that updates the persistent
// CSR group in place.
TEST_F(CheckpointRunningRelScanTest, RelScanStartingInShadowWindow) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    auto context = getClientContext(*conn);
    auto storageManager = StorageManager::Get(*context);
    const auto relGroupEntry = catalog::Catalog::Get(*context)
                                   ->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, "K")
                                   ->ptrCast<catalog::RelGroupCatalogEntry>();
    auto& relTable =
        storageManager->getTable(relGroupEntry->getSingleRelEntryInfo().oid)->cast<RelTable>();
    std::unordered_set<page_idx_t> relPages;
    auto addPages = [&](const ColumnChunk& chunk) {
        for (const auto* segment : chunk.getSegments()) {
            const auto& metadata = segment->getMetadata();
            for (auto i = 0u; i < metadata.getNumPages(); i++) {
                relPages.insert(metadata.getStartPageIdx() + i);
            }
        }
    };
    for (const auto direction : {RelDataDirection::FWD, RelDataDirection::BWD}) {
        const auto* nodeGroup = relTable.getDirectedTableData(direction)->getNodeGroup(0);
        ASSERT_NE(nodeGroup, nullptr);
        const auto* persistentGroup = nodeGroup->cast<CSRNodeGroup>().getPersistentChunkedGroup();
        ASSERT_NE(persistentGroup, nullptr);
        for (auto i = 0u; i < persistentGroup->getNumColumns(); i++) {
            addPages(persistentGroup->getColumnChunk(i));
        }
        const auto& csrHeader = persistentGroup->cast<ChunkedCSRNodeGroup>().getCSRHeader();
        addPages(*csrHeader.offset);
        addPages(*csrHeader.length);
    }
    ASSERT_FALSE(relPages.empty());
    insertRels(4000, 4010);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    std::unordered_set<int64_t> deleted;
    for (auto i = 7; i < 4010; i += 7) {
        deleted.insert(i);
    }

    bool readRan = false;
    uint64_t numShadowedRelPages = 0;
    std::string error;
    std::vector<int64_t> ws;
    checkpointWithReadInWindow([&]() {
        auto& shadowFile = storageManager->getShadowFile();
        for (const auto pageIdx : relPages) {
            numShadowedRelPages +=
                shadowFile.hasShadowPage(storageManager->getDataFH()->getFileIndex(), pageIdx);
        }
        std::thread reader([&]() {
            ws = scanRels(false /*pause*/, error);
            readRan = true;
        });
        reader.join();
    });
    ASSERT_TRUE(readRan);
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_GT(numShadowedRelPages, 0u) << "of " << relPages.size() << " persistent rel pages";
    checkRels(ws, expectedRels(1, 4010, deleted), "scan started in the shadow page window");
}

// A random-lookup scan (the kind graph algorithms and detach delete use) re-reads the CSR header
// entry of its bound node on every lookup. After a checkpoint moved the CSR offsets, a lookup
// on the same scan state must read that entry from the group the scan pinned, not from the
// group the checkpoint wrote.
TEST_F(CheckpointRunningRelScanTest, RandomLookupRelScanStraddlesCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    const auto expected = setUpPersistentRelsWithPendingChanges();
    std::string error;
    const auto relScanPtr = startRelScan(true /*randomLookup*/);
    auto& relScan = *relScanPtr;
    std::vector<int64_t> ws;
    ASSERT_TRUE(relScan.scan(ws, error, 1 /*maxVectors*/));
    ASSERT_FALSE(ws.empty());
    ASSERT_LT(ws.size(), expected.size());
    runQuery("CHECKPOINT;");
    relScan.scan(ws, error);
    std::sort(ws.begin(), ws.end());
    checkRels(ws, expected, "lookup resumed after the checkpoint");
    // Another bound node of the same node group, then the first one again: each lookup needs
    // its own header entry, read from the pinned group.
    checkRels(relScan.scanAll(error, 1 /*boundNodeOffset*/), expectedRels(1, numRelsOfNode1 + 1),
        "lookup of another node on the pinned group");
    checkRels(relScan.scanAll(error), expected, "second lookup on the pinned group");
    relScan.release();
    checkRels(relScan.scanAll(error), expected, "lookup after releasing the pin");
    EXPECT_TRUE(error.empty()) << error;
}

// The pages a checkpoint replaced stay allocated for as long as a scan pins the old group, and
// become reusable once the scan lets go, without waiting for the scan state to be destroyed.
TEST_F(CheckpointRunningRelScanTest, ReleasedScanPinLetsCheckpointReclaimPages) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    const auto oldPages = fwdGroupPages();
    ASSERT_FALSE(oldPages.empty());
    insertRels(4000, numDsts);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    std::unordered_set<int64_t> deleted;
    for (auto i = 7; i < numDsts; i += 7) {
        deleted.insert(i);
    }

    std::string error;
    const auto relScanPtr = startRelScan(false /*randomLookup*/);
    auto& relScan = *relScanPtr;
    std::vector<int64_t> ws;
    ASSERT_TRUE(relScan.scan(ws, error, 1 /*maxVectors*/));
    runQuery("CHECKPOINT;");
    const auto newPages = fwdGroupPages();
    std::vector<page_idx_t> replacedPages;
    for (const auto page : oldPages) {
        if (!newPages.contains(page)) {
            replacedPages.push_back(page);
        }
    }
    ASSERT_FALSE(replacedPages.empty());
    auto numReusable = [&]() {
        const auto reusable = reusablePages();
        return std::count_if(replacedPages.begin(), replacedPages.end(),
            [&](page_idx_t page) { return reusable.contains(page); });
    };
    // Freed pages become reusable at the end of the next checkpoint. Run one with the pin
    // still held: it must not publish the pages the scan is reading.
    runQuery("CREATE (:P {id: 100000});");
    runQuery("CHECKPOINT;");
    EXPECT_EQ(numReusable(), 0) << "of " << replacedPages.size()
                                << " replaced pages, while the scan still pins them";

    relScan.scan(ws, error);
    std::sort(ws.begin(), ws.end());
    EXPECT_TRUE(error.empty()) << error;
    checkRels(ws, expectedRels(1, numDsts, deleted), "scan resumed after two checkpoints");

    relScan.release();
    runQuery("CREATE (:P {id: 100001});");
    runQuery("CHECKPOINT;");
    EXPECT_GT(numReusable(), 0) << "of " << replacedPages.size()
                                << " replaced pages, after the scan released its pin";
    // The scan state is still alive and usable.
    checkRels(relScan.scanAll(error), expectedRels(1, numDsts, deleted), "scan after the release");
    EXPECT_TRUE(error.empty()) << error;
}

// A parked reader (explicit read-only transaction, between queries, holding no scan pin)
// keeps its CSR snapshot across checkpoints via a retained pre-checkpoint snapshot, and
// the pages that snapshot names stay unreusable until the reader closes. Mirrors
// ReleasedScanPinLetsCheckpointReclaimPages with a parked reader instead of a pinned scan.
TEST_F(CheckpointRunningRelScanTest, ParkedCSRReaderReclaimsPagesAfterClose) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    const auto oldPages = fwdGroupPages();
    ASSERT_FALSE(oldPages.empty());
    auto readerConn = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto snapshot = readNodeZeroRels(*readerConn);
    ASSERT_EQ(snapshot, expectedRels(1, 4000));
    insertRels(4000, numDsts);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    std::unordered_set<int64_t> deleted;
    for (auto i = 7; i < numDsts; i += 7) {
        deleted.insert(i);
    }
    runQuery("CHECKPOINT;");
    EXPECT_EQ(numRetainedSnapshots(), 1) << "parked reader holds one retained snapshot";
    const auto newPages = fwdGroupPages();
    std::vector<page_idx_t> replacedPages;
    for (const auto page : oldPages) {
        if (!newPages.contains(page)) {
            replacedPages.push_back(page);
        }
    }
    ASSERT_FALSE(replacedPages.empty());
    auto numReusable = [&]() {
        const auto reusable = reusablePages();
        return std::count_if(replacedPages.begin(), replacedPages.end(),
            [&](page_idx_t page) { return reusable.contains(page); });
    };
    // Freed pages become reusable at the end of the next checkpoint. Run one with the
    // reader still parked: it must not publish the pages the snapshot still names.
    runQuery("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K {w: 999999}]->(b);");
    runQuery("CHECKPOINT;");
    EXPECT_EQ(numReusable(), 0) << "of " << replacedPages.size()
                                << " replaced pages, while the reader is still parked";
    EXPECT_EQ(numRetainedSnapshots(), 1) << "one entry still covers the parked reader";
    EXPECT_EQ(readNodeZeroRels(*readerConn), snapshot) << "parked snapshot across checkpoints";

    ASSERT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    readerConn.reset();
    EXPECT_EQ(numRetainedSnapshots(), 1) << "entry still held before the next checkpoint";
    // Force rel-table checkpoints (node-only writes may not bump the rel epoch).
    runQuery("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K {w: 999998}]->(b);");
    runQuery("CHECKPOINT;");
    runQuery("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K {w: 999997}]->(b);");
    runQuery("CHECKPOINT;");
    EXPECT_EQ(numRetainedSnapshots(), 0) << "entry pruned once no reader needs it";
    EXPECT_GT(numReusable(), 0) << "of " << replacedPages.size()
                                << " replaced pages, after the reader closed";
}

// Many checkpoints under one forever-parked reader keep exactly one retained snapshot:
// later checkpoints find the reader already covered and take no new snapshot.
TEST_F(CheckpointRunningRelScanTest, RetainedCSRSnapshotBoundedUnderPinnedHorizon) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 100);
    runQuery("CHECKPOINT;");
    auto readerConn = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto snapshot = readNodeZeroRels(*readerConn);
    ASSERT_EQ(snapshot, expectedRels(1, 100));
    for (auto i = 0; i < 5; i++) {
        runQuery(std::format("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K {{w: "
                             "{}}}]->(b);",
            100000 + i));
        runQuery("CHECKPOINT;");
        EXPECT_EQ(numRetainedSnapshots(), 1) << "after checkpoint " << i;
    }
    EXPECT_EQ(readNodeZeroRels(*readerConn), snapshot) << "parked snapshot under a pinned horizon";
    ASSERT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    readerConn.reset();
}

// A retained snapshot is memory-only: after close/reopen the count is zero, the committed
// data is intact, and shutdown with a live entry is clean.
TEST_F(CheckpointRunningRelScanTest, RetainedCSRSnapshotReclaimedAcrossReopen) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 100);
    runQuery("CHECKPOINT;");
    auto readerConn = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_EQ(readNodeZeroRels(*readerConn), expectedRels(1, 100));
    runQuery("MATCH (a:P), (b:P) WHERE a.id = 1 AND b.id = 2 CREATE (a)-[:K {w: 7}]->(b);");
    runQuery("CHECKPOINT;");
    EXPECT_EQ(numRetainedSnapshots(), 1) << "entry retained while the reader is parked";
    // Close with the entry still live (no pruning checkpoint runs after the commit).
    ASSERT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    readerConn.reset();
    createDBAndConn();
    EXPECT_EQ(numRetainedSnapshots(), 0) << "reopen starts with no retained snapshots";
    std::string error;
    checkRels(scanRels(false /*pause*/, error), expectedRels(1, 100), "node-0 rels after reopen");
    EXPECT_TRUE(error.empty()) << error;
    auto checkConn = std::make_unique<main::Connection>(database.get());
    auto res = checkConn->query("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 1 RETURN r.w;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    ASSERT_TRUE(res->hasNext());
    EXPECT_EQ(res->getNext()->getValue(0)->getValue<int64_t>(), 7);
}

// Boundary for the retained-snapshot coverage: a reader that begins between two checkpoints
// is covered by the next checkpoint's snapshot. Correct snapshot behavior is asserted;
// disabled so the boundary is pinned without running.
TEST_F(CheckpointRunningRelScanTest, DISABLED_ParkedCSRReaderBeginningBetweenCheckpoints) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 100);
    runQuery("CHECKPOINT;");
    auto readerConn = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(readerConn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND b.id = 50 SET r.w = -r.w;");
    runQuery("CHECKPOINT;");
    EXPECT_EQ(readNodeZeroRels(*readerConn), expectedRels(1, 100))
        << "post-begin update invisible to a reader that began between checkpoints";
    ASSERT_TRUE(readerConn->query("COMMIT;")->isSuccess());
    readerConn.reset();
}

// A scan that started before two checkpoints of its node group. The first checkpoint leaves
// the pages it did not rewrite shared between the old group and the new one, so the second
// checkpoint must still treat them as pinned: no in-place rewrite and no reuse.
TEST_F(CheckpointRunningRelScanTest, PinnedRelScanSurvivesTwoCheckpoints) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    insertRels(1, 4000);
    runQuery("CHECKPOINT;");
    // The scan's transaction starts here, so it must see exactly these rels.
    const auto expected = expectedRels(1, 4000);
    std::string error;
    const auto relScanPtr = startRelScan(false /*randomLookup*/);
    auto& relScan = *relScanPtr;
    std::vector<int64_t> ws;
    ASSERT_TRUE(relScan.scan(ws, error, 1 /*maxVectors*/));
    ASSERT_LT(ws.size(), expected.size());

    // First checkpoint: only the w column changes, so the new group keeps the pages of the
    // other columns.
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND b.id = 3000 SET r.w = -r.w;");
    runQuery("CHECKPOINT;");
    // Second checkpoint: small enough to be written in place if nothing is pinned.
    insertRels(4000, 4010);
    runQuery("MATCH (a:P)-[r:K]->(b:P) WHERE a.id = 0 AND r.w % 7 = 0 DELETE r;");
    runQuery("CHECKPOINT;");
    // Let the pages freed so far become reusable, then make a checkpoint allocate.
    insertRels(4010, numDsts);
    runQuery("CHECKPOINT;");

    relScan.scan(ws, error);
    std::sort(ws.begin(), ws.end());
    checkRels(ws, expected, "scan resumed after three checkpoints");
    checkRels(relScan.scanAll(error), expected, "pinned scan read again after three checkpoints");
    EXPECT_TRUE(error.empty()) << error;
}

// A checkpoint that fails while a scan pins the group restores the pre-checkpoint group. The
// pinned scan and new scans must see the same rels after the failure, after a retry that runs
// with the scan still pinned, and after a reopen.
TEST_F(CheckpointRunningRelScanTest, FailedCheckpointWhileRelScanPinned) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    // No deleted in-memory rels here. A failed checkpoint leaves their CSR index entries
    // marked invalid, which later scans tolerate but a runtime-check build asserts on,
    // with or without a pinned scan.
    const auto expected = setUpPersistentRelsWithPendingChanges(false /*deleteInMemRels*/);
    std::string error;
    {
        const auto relScanPtr = startRelScan(false /*randomLookup*/);
        auto& relScan = *relScanPtr;
        std::vector<int64_t> ws;
        ASSERT_TRUE(relScan.scan(ws, error, 1 /*maxVectors*/));

        auto context = getClientContext(*conn);
        bool failed = false;
        FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
            return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
        });
        flakyCheckpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_FALSE(res->isSuccess());
        ASSERT_TRUE(failed);

        relScan.scan(ws, error);
        std::sort(ws.begin(), ws.end());
        checkRels(ws, expected, "scan resumed after the failed checkpoint");
        checkRels(scanRels(false /*pause*/, error), expected,
            "new scan after the failed checkpoint");

        // The retry runs with the first scan still pinned to the group it started with.
        runQuery("CHECKPOINT;");
        checkRels(relScan.scanAll(error), expected, "pinned scan after the retried checkpoint");
        checkRels(scanRels(false /*pause*/, error), expected,
            "new scan after the retried checkpoint");
        EXPECT_TRUE(error.empty()) << error;
    }
    createDBAndConn();
    checkRels(scanRels(false /*pause*/, error), expected, "scan after reopening");
    EXPECT_TRUE(error.empty()) << error;
}

TEST_F(CheckpointRunningRelScanTest, ScanAfterFailedCheckpointWithDeletedInMemRels) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    // Persistent rels 1..3999, in-memory rels 4000..5999, every 7th rel deleted.
    const auto expected = setUpPersistentRelsWithPendingChanges(true /*deleteInMemRels*/);
    auto context = getClientContext(*conn);
    bool failed = false;
    FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
        return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
    });
    flakyCheckpointer.setCheckpointer(*context);
    auto res = conn->query("CHECKPOINT;");
    FlakyCheckpointer::resetCheckpointer(*context);
    ASSERT_FALSE(res->isSuccess());
    ASSERT_TRUE(failed);
    std::string error;
    checkRels(scanRels(false /*pause*/, error), expected, "scan after the failed checkpoint");
    EXPECT_TRUE(error.empty()) << error;
}
#endif // __SINGLE_THREADED__

// WAL replay must rebuild a partitioned table exactly: the parent keeps its partition
// method, every partition child re-attaches to the parent, and LIST children restore
// their key mapping so later writes route into the existing partitions. Closing without
// a checkpoint simulates a crash; reopening replays the WAL.
class PartitionCrashRecoveryTest : public PrivateApiTest {
public:
    std::string getInputDir() override { return "empty"; }

    void SetUp() override {
        PrivateApiTest::SetUp();
        ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
        ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    }

    void runQuery(const std::string& query) {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    }

    std::vector<int64_t> scanIDs(const std::string& query) {
        auto res = conn->query(query);
        EXPECT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
        std::vector<int64_t> ids;
        while (res->hasNext()) {
            ids.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
        }
        return ids;
    }

    void crashAndReopen() { createDBAndConn(); }
};

TEST_F(PartitionCrashRecoveryTest, ListParentSurvivesCrashRecovery) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    runQuery("CREATE NODE TABLE L(id INT64, cluster INT64, PRIMARY KEY(id)) "
             "PARTITION BY LIST (cluster);");
    runQuery("UNWIND [[1, 100], [2, 200], [3, 100], [4, 300]] AS r "
             "CREATE (:L {id: r[1], cluster: r[2]});");
    EXPECT_EQ(scanIDs("MATCH (n:L) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4}));
    crashAndReopen();
    // Replayed rows stay visible through the parent ...
    EXPECT_EQ(scanIDs("MATCH (n:L) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4}));
    // ... and a new row with a known key routes into its existing partition.
    runQuery("CREATE (:L {id: 5, cluster: 200});");
    EXPECT_EQ(scanIDs("MATCH (n:L) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4, 5}));
    EXPECT_EQ(scanIDs("MATCH (n:L_p2) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({2, 5}));
    const auto listPlan = conn->query("EXPLAIN MATCH(n:L) WHERE n.cluster=200 RETURN n.id;");
    ASSERT_TRUE(listPlan->isSuccess()) << listPlan->getErrorMessage();
    EXPECT_NE(listPlan->toString().find("Tables: L_p2"), std::string::npos);
    EXPECT_EQ(listPlan->toString().find("L_p1"), std::string::npos);
}

TEST_F(PartitionCrashRecoveryTest, UUIDListKeysSurviveWALReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    runQuery("CREATE NODE TABLE U(id INT64 PRIMARY KEY, k UUID) PARTITION BY LIST(k);");
    runQuery("CREATE (:U {id:1, k:UUID('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11')});");
    runQuery("CREATE (:U {id:2, k:UUID('00000000-0000-0000-0000-000000000000')});");
    crashAndReopen();
    EXPECT_EQ(scanIDs("MATCH (n:U) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({1, 2}));
    EXPECT_EQ(scanIDs("MATCH (n:U_p1) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({1}));
    EXPECT_EQ(scanIDs("MATCH (n:U_p2) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({2}));

    // Replayed binary keys must match the parsed UUID regardless of its textual case. Use
    // CREATE for the second WAL recovery: bulk COPY needs a checkpoint to make its rows durable.
    runQuery("CALL force_checkpoint_on_close=false;");
    runQuery("CALL auto_checkpoint=false;");
    runQuery("CREATE (:U {id:3, k:UUID('A0EEBC99-9C0B-4EF8-BB6D-6BB9BD380A11')});");
    runQuery("CREATE (:U {id:4, k:UUID('ffffffff-ffff-ffff-ffff-ffffffffffff')});");
    EXPECT_EQ(scanIDs("MATCH (n:U_p1) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({1, 3}));
    EXPECT_EQ(scanIDs("MATCH (n:U_p3) RETURN n.id ORDER BY n.id;"), std::vector<int64_t>({4}));
    crashAndReopen();
    EXPECT_EQ(scanIDs("MATCH (n:U) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4}));
    const auto knownKey = "MATCH(n:U) WHERE n.k=UUID('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11') "
                          "RETURN n.id ORDER BY n.id;";
    EXPECT_EQ(scanIDs(knownKey), std::vector<int64_t>({1, 3}));
    const auto plan = conn->query(std::string{"EXPLAIN "} + knownKey);
    ASSERT_TRUE(plan->isSuccess()) << plan->getErrorMessage();
    EXPECT_NE(plan->toString().find("Tables: U_p1"), std::string::npos);
    EXPECT_EQ(plan->toString().find("U_p0"), std::string::npos);
    EXPECT_EQ(plan->toString().find("U_p2"), std::string::npos);
    EXPECT_EQ(plan->toString().find("U_p3"), std::string::npos);
    const auto newKey = "MATCH(n:U) WHERE n.k=UUID('ffffffff-ffff-ffff-ffff-ffffffffffff') "
                        "RETURN n.id;";
    EXPECT_EQ(scanIDs(newKey), std::vector<int64_t>({4}));
    const auto newPlan = conn->query(std::string{"EXPLAIN "} + newKey);
    ASSERT_TRUE(newPlan->isSuccess()) << newPlan->getErrorMessage();
    EXPECT_NE(newPlan->toString().find("Tables: U_p3"), std::string::npos);
    EXPECT_EQ(newPlan->toString().find("U_p1"), std::string::npos);
}

TEST_F(PartitionCrashRecoveryTest, DayRangeSurvivesWALReplay) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    runQuery("CREATE NODE TABLE D(id INT64 PRIMARY KEY, k DATE) "
             "PARTITION BY RANGE(k) INTERVAL '1 day'");
    runQuery("CREATE (:D {id:1,k:DATE('2026-11-22')})");
    runQuery("CREATE (:D {id:2,k:DATE('1969-12-31')})");
    crashAndReopen();
    EXPECT_EQ(scanIDs("MATCH(n:D) WHERE n.k<DATE('1970-01-01') RETURN n.id"),
        std::vector<int64_t>{2});
    runQuery("CREATE (:D {id:3,k:DATE('1969-12-31')})");
    runQuery("CREATE (:D {id:4,k:DATE('2026-11-23')})");
    EXPECT_EQ(scanIDs("MATCH(n:D_p1) RETURN n.id ORDER BY n.id"), (std::vector<int64_t>{2, 3}));
    EXPECT_EQ(scanIDs("MATCH(n:D_p2) RETURN n.id"), std::vector<int64_t>{4});
    auto plan = conn->query("EXPLAIN MATCH(n:D) WHERE n.k<DATE('1970-01-01') RETURN n.id");
    ASSERT_TRUE(plan->isSuccess()) << plan->getErrorMessage();
    EXPECT_NE(plan->toString().find("Tables: D_p1"), std::string::npos);
    EXPECT_EQ(plan->toString().find("D_p0"), std::string::npos);
    EXPECT_EQ(plan->toString().find("D_p2"), std::string::npos);
}

TEST_F(PartitionCrashRecoveryTest, HashParentSurvivesCrashRecovery) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    runQuery("CREATE NODE TABLE H(id INT64, amount INT64, PRIMARY KEY(id)) "
             "PARTITION BY HASH(amount) PARTITIONS 2;");
    runQuery("UNWIND [1, 2, 3, 4] AS i CREATE (:H {id: i, amount: i * 10});");
    EXPECT_EQ(scanIDs("MATCH (n:H) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4}));
    crashAndReopen();
    EXPECT_EQ(scanIDs("MATCH (n:H) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4}));
    runQuery("CREATE (:H {id: 5, amount: 50});");
    EXPECT_EQ(scanIDs("MATCH (n:H) RETURN n.id ORDER BY n.id;"),
        std::vector<int64_t>({1, 2, 3, 4, 5}));
    const auto hashPlan = conn->query("EXPLAIN MATCH(n:H) WHERE n.amount=20 RETURN n.id;");
    ASSERT_TRUE(hashPlan->isSuccess()) << hashPlan->getErrorMessage();
    EXPECT_NE(hashPlan->toString().find("Tables: H_p0"), std::string::npos);
    EXPECT_EQ(hashPlan->toString().find("H_p1"), std::string::npos);
}

// Runs a checkpoint whose first page allocation fails, then checks that the committed data reads
// back unchanged before any reopen, after a retry succeeds, and after reopening the database.
class FailedInPlaceCheckpointTest : public FlakyCheckpointerTest {
public:
    std::vector<std::string> queryRows(const std::string& query) const {
        auto res = conn->query(query);
        EXPECT_TRUE(res->isSuccess()) << res->getErrorMessage();
        std::vector<std::string> rows;
        if (!res->isSuccess()) {
            return rows;
        }
        while (res->hasNext()) {
            auto row = res->getNext()->toString();
            if (!row.empty() && row.back() == '\n') {
                row.pop_back();
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }

    void failFirstAllocationInCheckpoint() const {
        auto context = getClientContext(*conn);
        bool failed = false;
        FlakyCheckpointer flakyCheckpointer([&failed](main::ClientContext& ctx) {
            return std::make_unique<FlakyCheckpointerFailsDuringOutOfPlaceRewrite>(ctx, failed);
        });
        flakyCheckpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        ASSERT_FALSE(res->isSuccess());
        ASSERT_TRUE(failed);
    }

    void checkpoint() const {
        auto res = conn->query("CHECKPOINT;");
        ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    }
};

// Fails the `failAt`-th page allocation (1-based) of a checkpoint and counts all allocations.
class FailNthAllocationPageAllocator final : public PageAllocator {
public:
    FailNthAllocationPageAllocator(PageAllocator& inner, uint64_t failAt, uint64_t& numAllocations)
        : PageAllocator(inner.getDataFH()), inner{inner}, failAt{failAt},
          numAllocations{numAllocations} {}

    PageRange allocatePageRange(page_idx_t numPages) override {
        if (++numAllocations == failAt) {
            throw RuntimeException("checkpoint failed.");
        }
        return inner.allocatePageRange(numPages);
    }
    void freePageRange(PageRange block) override { inner.freePageRange(block); }

private:
    PageAllocator& inner;
    uint64_t failAt;
    uint64_t& numAllocations;
};

// Runs the storage phase with the `failAt`-th page allocation failing. If fewer allocations
// happen, the checkpoint still fails, after the storage phase of every table completed.
class FlakyCheckpointerFailsOnNthAllocation final : public Checkpointer {
public:
    FlakyCheckpointerFailsOnNthAllocation(main::ClientContext& context, uint64_t failAt,
        uint64_t& numAllocations)
        : Checkpointer(context), failAt{failAt}, numAllocations{numAllocations} {}

    bool checkpointStorage() override {
        for (const auto& target : checkpointTargets) {
            FailNthAllocationPageAllocator pageAllocator(
                *target.storageManager->getDataFH()->getPageManager(), failAt, numAllocations);
            const Transaction snapshotTxn(TransactionType::CHECKPOINT,
                Transaction::DUMMY_TRANSACTION_ID, snapshotTS);
            target.storageManager->checkpoint(&clientContext, *target.catalog, snapshotTxn,
                pageAllocator, tableEpochWatermarksByManager.at(target.storageManager));
        }
        throw RuntimeException("checkpoint failed after the storage phase.");
    }

private:
    uint64_t failAt;
    uint64_t& numAllocations;
};

// Two failed checkpoints in a row. The first fails at allocation `k1`, possibly after one CSR
// node group (e.g. the forward direction) completed and left its in-place rewrites in shadow
// pages, which a failed checkpoint does not discard. The second, after another rel is added to
// the same source node, fails at allocation `k2`, possibly inside that same node group after it
// rewrote those shadow pages again. Every committed rel must read back exactly after each
// failure, after a successful checkpoint and after reopening the database.
TEST_F(FailedInPlaceCheckpointTest, RelsReadBackAfterTwoFailedCSRCheckpoints) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    constexpr int64_t numNodes = 1000;
    auto failCheckpointAt = [&](uint64_t failAt) {
        auto context = getClientContext(*conn);
        uint64_t numAllocations = 0;
        FlakyCheckpointer flakyCheckpointer([&](main::ClientContext& ctx) {
            return std::make_unique<FlakyCheckpointerFailsOnNthAllocation>(ctx, failAt,
                numAllocations);
        });
        flakyCheckpointer.setCheckpointer(*context);
        auto res = conn->query("CHECKPOINT;");
        FlakyCheckpointer::resetCheckpointer(*context);
        EXPECT_FALSE(res->isSuccess());
        return numAllocations;
    };
    struct Case {
        std::string suffix;
        std::vector<std::string> expected;
    };
    auto check = [&](const Case& c, const std::string& when) {
        const auto fwd = queryRows(std::format("MATCH (a:n{0})-[r:e{0}]->(b:n{0}) RETURN a.id, "
                                               "b.id, r.w ORDER BY a.id, b.id, r.w;",
            c.suffix));
        const auto bwd = queryRows(std::format("MATCH (b:n{0})<-[r:e{0}]-(a:n{0}) RETURN a.id, "
                                               "b.id, r.w ORDER BY a.id, b.id, r.w;",
            c.suffix));
        auto describe = [&](const std::vector<std::string>& actual) {
            std::vector<std::string> missing, extra;
            auto sortedExpected = c.expected;
            auto sortedActual = actual;
            std::sort(sortedExpected.begin(), sortedExpected.end());
            std::sort(sortedActual.begin(), sortedActual.end());
            std::set_difference(sortedExpected.begin(), sortedExpected.end(), sortedActual.begin(),
                sortedActual.end(), std::back_inserter(missing));
            std::set_difference(sortedActual.begin(), sortedActual.end(), sortedExpected.begin(),
                sortedExpected.end(), std::back_inserter(extra));
            std::string out = std::format("{} rows, {} missing, {} unexpected;", actual.size(),
                missing.size(), extra.size());
            for (auto i = 0u; i < std::min<size_t>(missing.size(), 5); i++) {
                out += " -" + missing[i];
            }
            for (auto i = 0u; i < std::min<size_t>(extra.size(), 5); i++) {
                out += " +" + extra[i];
            }
            return out;
        };
        EXPECT_EQ(fwd, c.expected) << c.suffix << " forward, " << when << ": " << describe(fwd);
        EXPECT_EQ(bwd, c.expected) << c.suffix << " backward, " << when << ": " << describe(bwd);
    };
    auto runQuery = [&](const std::string& query) {
        auto res = conn->query(query);
        ASSERT_TRUE(res->isSuccess()) << query << ": " << res->getErrorMessage();
    };

    // Sweeps both failure points until a checkpoint's storage phase completes without reaching
    // the failing allocation (that last case fails after the storage phase).
    bool firstReachedEnd = false;
    for (uint64_t k1 = 1; !firstReachedEnd; k1++) {
        bool secondReachedEnd = false;
        for (uint64_t k2 = 1; !secondReachedEnd; k2++) {
            Case c{std::format("_{}_{}", k1, k2), {}};
            runQuery(std::format("CREATE NODE TABLE n{}(id INT64 PRIMARY KEY);", c.suffix));
            runQuery(std::format("CREATE REL TABLE e{0}(FROM n{0} TO n{0}, w INT64);", c.suffix));
            runQuery(std::format("UNWIND range(0, {}) AS i CREATE (:n{} {{id: i}});", numNodes - 1,
                c.suffix));
            runQuery(std::format("MATCH (a:n{0}), (b:n{0}) WHERE b.id = (a.id + 1) % {1} "
                                 "CREATE (a)-[:e{0} {{w: a.id}}]->(b);",
                c.suffix, numNodes));
            runQuery("CHECKPOINT;");
            for (int64_t i = 0; i < numNodes; i++) {
                c.expected.push_back(std::format("{}|{}|{}", i, (i + 1) % numNodes, i));
            }
            auto addRel = [&](int64_t dst, int64_t w) {
                runQuery(std::format("MATCH (a:n{0} {{id: 0}}), (b:n{0} {{id: {1}}}) CREATE "
                                     "(a)-[:e{0} {{w: {2}}}]->(b);",
                    c.suffix, dst, w));
                c.expected.push_back(std::format("0|{}|{}", dst, w));
                std::sort(c.expected.begin(), c.expected.end(), [](const auto& x, const auto& y) {
                    auto key = [](const std::string& row) {
                        std::vector<int64_t> v;
                        size_t start = 0;
                        for (size_t pos; (pos = row.find('|', start)) != std::string::npos;
                             start = pos + 1) {
                            v.push_back(std::stoll(row.substr(start, pos - start)));
                        }
                        v.push_back(std::stoll(row.substr(start)));
                        return v;
                    };
                    return key(x) < key(y);
                });
            };
            addRel(500, 7);
            const auto first = failCheckpointAt(k1);
            firstReachedEnd = first < k1;
            check(c,
                std::format("after the first failed checkpoint (allocation {} of {})", k1, first));
            addRel(600, 8);
            const auto second = failCheckpointAt(k2);
            secondReachedEnd = second < k2;
            check(c, std::format("after the second failed checkpoint (allocations {} of {}, "
                                 "then {} of {})",
                         k1, first, k2, second));
            runQuery("CHECKPOINT;");
            check(c, "after a successful checkpoint");
            createDBAndConn();
            runQuery("CALL force_checkpoint_on_close=false;");
            runQuery("CALL auto_checkpoint=false;");
            check(c, "after reopening");
            // Keep only one pair of tables at a time, so the sweep stays within the buffer pool.
            runQuery(std::format("DROP TABLE e{};", c.suffix));
            runQuery(std::format("DROP TABLE n{};", c.suffix));
            runQuery("CHECKPOINT;");
        }
    }
}

// Minimal form of the sweep above. The first checkpoint fails after its storage phase, so every
// CSR node group completed and left its in-place rewrites in shadow pages, which the failed
// checkpoint keeps. After another rel is added to node 0, the second checkpoint fails at its
// first page allocation, inside the forward CSR node group after its data columns were rewritten
// in place into those same shadow pages. Restoring the group's pre-checkpoint chunks and dropping
// the shadow pages created since its savepoint does not undo writes to shadow pages that already
// existed.
TEST_F(FailedInPlaceCheckpointTest, RelsReadBackAfterFailedCSRCheckpointFollowingFailedCheckpoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE n(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE REL TABLE e(FROM n TO n, w INT64);")->isSuccess());
    constexpr int64_t numNodes = 1000;
    ASSERT_TRUE(
        conn->query(std::format("UNWIND range(0, {}) AS i CREATE (:n {{id: i}});", numNodes - 1))
            ->isSuccess());
    auto res = conn->query(std::format(
        "MATCH (a:n), (b:n) WHERE b.id = (a.id + 1) % {} CREATE (a)-[:e {{w: a.id}}]->(b);",
        numNodes));
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    checkpoint();

    std::vector<std::string> expected;
    for (int64_t i = 0; i < numNodes; i++) {
        expected.push_back(std::format("{}|{}|{}", i, (i + 1) % numNodes, i));
        if (i == 0) {
            expected.push_back("0|500|7");
            expected.push_back("0|600|8");
        }
    }
    const std::string fwdQuery =
        "MATCH (a:n)-[r:e]->(b:n) RETURN a.id, b.id, r.w ORDER BY a.id, b.id, r.w;";
    const std::string bwdQuery =
        "MATCH (b:n)<-[r:e]-(a:n) RETURN a.id, b.id, r.w ORDER BY a.id, b.id, r.w;";
    auto check = [&](const std::string& when) {
        const auto fwd = queryRows(fwdQuery);
        const auto bwd = queryRows(bwdQuery);
        EXPECT_EQ(fwd, expected) << "forward, " << when;
        EXPECT_EQ(bwd, expected) << "backward, " << when;
        for (auto i = 0u; i < std::min(fwd.size(), expected.size()); i++) {
            if (fwd[i] != expected[i]) {
                ADD_FAILURE() << "forward, " << when << ": first wrong row " << i << ": got "
                              << fwd[i] << ", expected " << expected[i];
                break;
            }
        }
    };

    res = conn->query("MATCH (a:n {id: 0}), (b:n {id: 500}) CREATE (a)-[:e {w: 7}]->(b);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    auto context = getClientContext(*conn);
    {
        FlakyCheckpointer flakyCheckpointer([](main::ClientContext& ctx) {
            return std::make_unique<FlakyCheckpointerFailsOnSerialization>(ctx);
        });
        flakyCheckpointer.setCheckpointer(*context);
        ASSERT_FALSE(conn->query("CHECKPOINT;")->isSuccess());
        FlakyCheckpointer::resetCheckpointer(*context);
    }
    res = conn->query("MATCH (a:n {id: 0}), (b:n {id: 600}) CREATE (a)-[:e {w: 8}]->(b);");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    failFirstAllocationInCheckpoint();
    check("after the second failed checkpoint");
    checkpoint();
    check("after a successful checkpoint");
    // Query results must not outlive the database they were read from.
    res.reset();
    createDBAndConn();
    check("after reopening");
}

// Rolling back to a savepoint that is not the active one would drop shadow pages of groups that
// completed, so it is refused in release builds too.
TEST_F(FailedInPlaceCheckpointTest, ShadowSavepointRollbackRequiresTheActiveSavepoint) {
    if (inMemMode || systemConfig->checkpointThreshold == 0) {
        GTEST_SKIP();
    }
    auto& shadowFile = getStorageManager(*database)->getShadowFile();
    EXPECT_THROW(shadowFile.rollbackToSavepoint(0), InternalException);
    const auto savepoint = shadowFile.createSavepoint();
    EXPECT_THROW(shadowFile.rollbackToSavepoint(savepoint + 1), InternalException);
    // A refused rollback leaves the savepoint active.
    EXPECT_NO_THROW(shadowFile.rollbackToSavepoint(savepoint));
    // After the rollback no savepoint is active, so a new one can be taken and released.
    EXPECT_THROW(shadowFile.rollbackToSavepoint(savepoint), InternalException);
    shadowFile.createSavepoint();
    // Only one savepoint can be active: a second would discard the first group's saved pages.
    EXPECT_THROW(shadowFile.createSavepoint(), InternalException);
    shadowFile.releaseSavepoint();
    EXPECT_FALSE(shadowFile.hasFailedSavepointRollback());
}

} // namespace testing
} // namespace lbug
