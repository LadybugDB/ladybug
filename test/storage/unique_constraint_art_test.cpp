#include <memory>
#include <string>
#include <vector>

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
#include "main/database.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/index/art_index.h"
#include "storage/storage_manager.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace testing {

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

} // namespace testing
} // namespace lbug
