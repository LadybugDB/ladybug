#include <cstring>
#include <numeric>
#include <string>
#include <vector>

#include "common/constants.h"
#include "common/data_chunk/data_chunk_state.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "processor/result/factorized_table.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace lbug;
using namespace lbug::processor;

namespace {

bool isFilled(const uint8_t* data, uint64_t size, uint8_t value) {
    for (auto i = 0u; i < size; i++) {
        if (data[i] != value) {
            return false;
        }
    }
    return true;
}

bool isZero(const uint8_t* data, uint64_t size) {
    return isFilled(data, size, 0);
}

FactorizedTableSchema makeSchema() {
    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false /* isUnFlat */, 0 /* groupID */, 24));
    return schema;
}

void appendFilled(FactorizedTable& table, uint64_t numTuples, uint8_t value) {
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    for (auto i = 0u; i < numTuples; i++) {
        memset(table.appendEmptyTuple(), value, numBytesPerTuple);
    }
}

} // namespace

// Flat tuple blocks are zeroed as tuples are claimed rather than when the page is taken, so a
// recycled page must still hand out zeroed tuples, before and after clear().
TEST(FactorizedTableTest, ClaimedTuplesAreZeroOnRecycledPages) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    {
        auto dirty = mm->allocateBuffer(false, common::TEMP_PAGE_SIZE);
        memset(dirty->getBuffer().data(), 0xAB, dirty->getBuffer().size());
    }
    FactorizedTable table(mm, makeSchema());
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    // Spans several zeroing granules within the first block.
    const auto numTuples = 3 * 4096 / numBytesPerTuple + 7;
    for (auto round = 0; round < 2; round++) {
        for (auto i = 0u; i < numTuples; i++) {
            auto* tuple = table.appendEmptyTuple();
            ASSERT_TRUE(isZero(tuple, numBytesPerTuple)) << "round " << round << " tuple " << i;
            memset(tuple, 0xCD, numBytesPerTuple);
        }
        // Grows past the next 4 KB step, so resize itself has to zero.
        const auto numResized = numTuples + 4096 / numBytesPerTuple + 5;
        table.resize(numResized);
        for (auto i = numTuples; i < numResized; i++) {
            ASSERT_TRUE(isZero(table.getTuple(i), numBytesPerTuple))
                << "round " << round << " tuple " << i;
        }
        table.clear();
    }
}

// Shrinking gives tuples back to the block. Growing again, by resize or by appending, must hand
// them out zeroed rather than with their old bytes, and keep the tuples that were not given back.
TEST(FactorizedTableTest, TuplesAreZeroAfterShrinkAndRegrow) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    FactorizedTable table(mm, makeSchema());
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    // Spans several zeroing granules within the first block.
    const auto numTuples = 3 * 4096 / numBytesPerTuple + 7;
    const auto numKept = 5u;
    appendFilled(table, numTuples, 0xCD);
    table.resize(numKept);
    table.resize(numTuples);
    for (auto i = numKept; i < numTuples; i++) {
        ASSERT_TRUE(isZero(table.getTuple(i), numBytesPerTuple)) << "resize, tuple " << i;
        memset(table.getTuple(i), 0xCD, numBytesPerTuple);
    }
    table.resize(numKept);
    for (auto i = numKept; i < numTuples; i++) {
        ASSERT_TRUE(isZero(table.appendEmptyTuple(), numBytesPerTuple)) << "append, tuple " << i;
    }
    for (auto i = 0u; i < numKept; i++) {
        ASSERT_TRUE(isFilled(table.getTuple(i), numBytesPerTuple, 0xCD)) << i;
    }
}

// Merging copies the tuples of one table's last block into the other's last block, past the part
// that block had zeroed. Later claims must neither zero over the copied tuples nor hand out dirty
// bytes.
TEST(FactorizedTableTest, ClaimsAfterMergeKeepCopiedTuples) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    FactorizedTable target(mm, makeSchema());
    FactorizedTable source(mm, makeSchema());
    const auto numBytesPerTuple = target.getTableSchema()->getNumBytesPerTuple();
    // The source's tuples end just short of its first 4 KB step, and the target's tuples are
    // copied after them, across that step.
    const auto numSourceTuples = (4096 - 8) / numBytesPerTuple;
    const auto numTargetTuples = 100u;
    appendFilled(target, numTargetTuples, 0xA1);
    appendFilled(source, numSourceTuples, 0xB2);
    target.merge(source);
    ASSERT_EQ(target.getNumTuples(), numSourceTuples + numTargetTuples);
    for (auto i = 0u; i < numSourceTuples; i++) {
        ASSERT_TRUE(isFilled(target.getTuple(i), numBytesPerTuple, 0xB2)) << i;
    }
    auto* appended = target.appendEmptyTuple();
    ASSERT_TRUE(isZero(appended, numBytesPerTuple));
    for (auto i = numSourceTuples; i < numSourceTuples + numTargetTuples; i++) {
        ASSERT_TRUE(isFilled(target.getTuple(i), numBytesPerTuple, 0xA1)) << i;
    }
}

// Exercises vectorized scatter/gather and block-walking scan across multiple DataBlocks, covering
// 1/2/4/8/16-byte fixed-width columns, short & long strings, nulls, filtered selection vectors,
// flat-to-flat replication, and both contiguous scan and random-order lookup.
TEST(FactorizedTableTest, VectorizedAppendScanAndLookupAcrossBlocks) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int8_t)));       // col 0: 1B
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int16_t)));      // col 1: 2B
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int32_t)));      // col 2: 4B
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int64_t)));      // col 3: 8B
    schema.appendColumn(ColumnSchema(false, 0, sizeof(internalID_t))); // col 4: 16B
    schema.appendColumn(ColumnSchema(false, 0, sizeof(string_t)));     // col 5: string (short+long)
    schema.appendColumn(ColumnSchema(false, 0, sizeof(string_t)));     // col 6: flat string

    FactorizedTable table(mm, schema.copy());
    const uint64_t numTuplesPerBlock = table.getNumTuplesPerBlock();
    // Append enough rows to span at least 2 DataBlocks.
    const uint64_t targetRows = numTuplesPerBlock + 512;

    auto unflatState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    auto flatState = DataChunkState::getSingleValueDataChunkState();
    ValueVector c0(LogicalType::INT8(), mm, unflatState);
    ValueVector c1(LogicalType::INT16(), mm, unflatState);
    ValueVector c2(LogicalType::INT32(), mm, unflatState);
    ValueVector c3(LogicalType::INT64(), mm, unflatState);
    ValueVector c4(LogicalType::INTERNAL_ID(), mm, unflatState);
    ValueVector c5(LogicalType::STRING(), mm, unflatState);
    ValueVector c6(LogicalType::STRING(), mm, flatState);
    std::vector<ValueVector*> inVecs = {&c0, &c1, &c2, &c3, &c4, &c5, &c6};

    uint64_t nextRow = 0;
    uint32_t batchIdx = 0;
    while (nextRow < targetRows) {
        c5.resetAuxiliaryBuffer();
        c6.resetAuxiliaryBuffer();
        const uint64_t batchRows = std::min<uint64_t>(500, targetRows - nextRow);
        const bool useFiltered = (batchIdx % 2 == 1);
        auto& sel = unflatState->getSelVectorUnsafe();
        if (useFiltered) {
            sel.setToFiltered(batchRows);
            for (sel_t i = 0; i < batchRows; i++) {
                sel[i] = static_cast<sel_t>(i * 2 + 1);
            }
        } else {
            sel.setToUnfiltered(batchRows);
        }
        c0.setAllNonNull();
        c1.setAllNonNull();
        c2.setAllNonNull();
        c3.setAllNonNull();
        c4.setAllNonNull();
        c5.setAllNonNull();
        for (sel_t i = 0; i < batchRows; i++) {
            const sel_t pos = sel[i];
            const uint64_t r = nextRow + i;
            if (r % 11 == 0) {
                c0.setNull(pos, true);
                c3.setNull(pos, true);
                c5.setNull(pos, true);
            } else {
                c0.setValue<int8_t>(pos, static_cast<int8_t>(r % 127));
                c3.setValue<int64_t>(pos, static_cast<int64_t>(r * 13));
                const std::string s = (r % 3 == 0) ?
                                          ("s_" + std::to_string(r)) :
                                          ("long_string_payload_value_" + std::to_string(r));
                StringVector::addString(&c5, pos, s);
            }
            c1.setValue<int16_t>(pos, static_cast<int16_t>(r % 1000));
            c2.setValue<int32_t>(pos, static_cast<int32_t>(r * 7));
            c4.setValue<internalID_t>(pos, internalID_t{r, r % 5});
        }
        if (batchIdx % 3 == 0) {
            c6.setNull(0, true);
        } else {
            c6.setNull(0, false);
            const std::string flatStr = (batchIdx % 2 == 0) ?
                                            ("f_" + std::to_string(batchIdx)) :
                                            ("flat_long_string_batch_" + std::to_string(batchIdx));
            StringVector::addString(&c6, 0, flatStr);
        }
        table.append(inVecs);
        nextRow += batchRows;
        batchIdx++;
    }
    ASSERT_EQ(table.getNumTuples(), targetRows);
    ASSERT_GT(table.getTupleDataBlocks().size(), 1u);

    // 1) Contiguous multi-block scan starting just before the first block boundary.
    const uint64_t crossStart = numTuplesPerBlock - 100;
    const uint64_t crossCount = 300;
    auto outState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    ValueVector o0(LogicalType::INT8(), mm, outState);
    ValueVector o1(LogicalType::INT16(), mm, outState);
    ValueVector o2(LogicalType::INT32(), mm, outState);
    ValueVector o3(LogicalType::INT64(), mm, outState);
    ValueVector o4(LogicalType::INTERNAL_ID(), mm, outState);
    ValueVector o5(LogicalType::STRING(), mm, outState);
    ValueVector o6(LogicalType::STRING(), mm, outState);
    std::vector<ValueVector*> outVecs = {&o0, &o1, &o2, &o3, &o4, &o5, &o6};

    table.scan(outVecs, crossStart, crossCount);
    ASSERT_EQ(outState->getSelVector().getSelSize(), crossCount);
    for (uint64_t i = 0; i < crossCount; i++) {
        const uint64_t r = crossStart + i;
        if (r % 11 == 0) {
            ASSERT_TRUE(o0.isNull(i)) << r;
            ASSERT_TRUE(o3.isNull(i)) << r;
            ASSERT_TRUE(o5.isNull(i)) << r;
        } else {
            ASSERT_FALSE(o0.isNull(i)) << r;
            ASSERT_EQ(o0.getValue<int8_t>(i), static_cast<int8_t>(r % 127));
            ASSERT_EQ(o3.getValue<int64_t>(i), static_cast<int64_t>(r * 13));
            const std::string expected = (r % 3 == 0) ?
                                             ("s_" + std::to_string(r)) :
                                             ("long_string_payload_value_" + std::to_string(r));
            ASSERT_EQ(o5.getValue<string_t>(i).getAsString(), expected);
        }
        ASSERT_EQ(o1.getValue<int16_t>(i), static_cast<int16_t>(r % 1000));
        ASSERT_EQ(o2.getValue<int32_t>(i), static_cast<int32_t>(r * 7));
        ASSERT_EQ(o4.getValue<internalID_t>(i), (internalID_t{r, r % 5}));
        const uint32_t expectedBatch = static_cast<uint32_t>(r / 500);
        if (expectedBatch % 3 == 0) {
            ASSERT_TRUE(o6.isNull(i)) << r;
        } else {
            ASSERT_FALSE(o6.isNull(i)) << r;
            const std::string expectedFlat =
                (expectedBatch % 2 == 0) ?
                    ("f_" + std::to_string(expectedBatch)) :
                    ("flat_long_string_batch_" + std::to_string(expectedBatch));
            ASSERT_EQ(o6.getValue<string_t>(i).getAsString(), expectedFlat);
        }
    }

    // 2) Random-order lookup by tuple index vector across both blocks.
    std::vector<ft_tuple_idx_t> lookupIdxs;
    for (uint64_t i = 0; i < 200; i++) {
        lookupIdxs.push_back((i * 997) % targetRows);
    }
    std::vector<uint32_t> colIdxes = {0, 1, 2, 3, 4, 5, 6};
    table.lookup(outVecs, colIdxes, lookupIdxs, 0, lookupIdxs.size());
    ASSERT_EQ(outState->getSelVector().getSelSize(), lookupIdxs.size());
    for (uint64_t i = 0; i < lookupIdxs.size(); i++) {
        const uint64_t r = lookupIdxs[i];
        ASSERT_EQ(o2.getValue<int32_t>(i), static_cast<int32_t>(r * 7));
        if (r % 11 == 0) {
            ASSERT_TRUE(o5.isNull(i));
        } else {
            const std::string expected = (r % 3 == 0) ?
                                             ("s_" + std::to_string(r)) :
                                             ("long_string_payload_value_" + std::to_string(r));
            ASSERT_EQ(o5.getValue<string_t>(i).getAsString(), expected);
        }
    }
}

// Exercises unflat column bulk copy and filtered/nullable reads.
TEST(FactorizedTableTest, VectorizedUnflatColumnAppendAndRead) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int64_t)));         // flat key
    schema.appendColumn(ColumnSchema(true, 1, sizeof(overflow_value_t))); // unflat int64
    schema.appendColumn(ColumnSchema(true, 1, sizeof(overflow_value_t))); // unflat string

    FactorizedTable table(mm, schema.copy());
    auto flatState = DataChunkState::getSingleValueDataChunkState();
    auto unflatState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    unflatState->getSelVectorUnsafe().setToUnfiltered(128);

    ValueVector kVec(LogicalType::INT64(), mm, flatState);
    ValueVector uIntVec(LogicalType::INT64(), mm, unflatState);
    ValueVector uStrVec(LogicalType::STRING(), mm, unflatState);
    kVec.setValue<int64_t>(0, 42);
    for (sel_t i = 0; i < 128; i++) {
        uIntVec.setValue<int64_t>(i, i * 10);
        if (i % 7 == 0) {
            uStrVec.setNull(i, true);
        } else {
            const std::string s = (i % 2 == 0) ? ("u_" + std::to_string(i)) :
                                                 ("unflat_long_string_" + std::to_string(i));
            StringVector::addString(&uStrVec, i, s);
        }
    }
    table.append({&kVec, &uIntVec, &uStrVec});
    ASSERT_EQ(table.getNumTuples(), 1u);

    auto outFlatState = DataChunkState::getSingleValueDataChunkState();
    auto outUnflatState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    ValueVector oKey(LogicalType::INT64(), mm, outFlatState);
    ValueVector oInt(LogicalType::INT64(), mm, outUnflatState);
    ValueVector oStr(LogicalType::STRING(), mm, outUnflatState);
    std::vector<ValueVector*> outVecs = {&oKey, &oInt, &oStr};
    table.scan(outVecs, 0, 1);

    ASSERT_EQ(oKey.getValue<int64_t>(0), 42);
    ASSERT_EQ(outUnflatState->getSelVector().getSelSize(), 128u);
    for (sel_t i = 0; i < 128; i++) {
        ASSERT_EQ(oInt.getValue<int64_t>(i), i * 10);
        if (i % 7 == 0) {
            ASSERT_TRUE(oStr.isNull(i));
        } else {
            const std::string expected = (i % 2 == 0) ? ("u_" + std::to_string(i)) :
                                                        ("unflat_long_string_" + std::to_string(i));
            ASSERT_EQ(oStr.getValue<string_t>(i).getAsString(), expected);
        }
    }

    // Filtered read of the unflat columns via lookup(vectors, selVector, colIdxes, tuplePtr).
    SelectionVector readSel(DEFAULT_VECTOR_CAPACITY);
    readSel.setToFiltered(32);
    for (sel_t i = 0; i < 32; i++) {
        readSel[i] = static_cast<sel_t>(i * 3 + 1);
    }
    std::vector<uint32_t> allCols = {0, 1, 2};
    table.lookup(outVecs, &readSel, allCols, table.getTuple(0));
    ASSERT_EQ(oKey.getValue<int64_t>(0), 42);
    ASSERT_EQ(outUnflatState->getSelVector().getSelSize(), 32u);
    for (sel_t i = 0; i < 32; i++) {
        const sel_t orig = readSel[i];
        ASSERT_EQ(oInt.getValue<int64_t>(i), orig * 10);
        if (orig % 7 == 0) {
            ASSERT_TRUE(oStr.isNull(i));
        } else {
            const std::string expected = (orig % 2 == 0) ?
                                             ("u_" + std::to_string(orig)) :
                                             ("unflat_long_string_" + std::to_string(orig));
            ASSERT_EQ(oStr.getValue<string_t>(i).getAsString(), expected);
        }
    }

    // Filtered append into unflat columns (both non-null fixed-width and nullable strings).
    auto filteredState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    filteredState->getSelVectorUnsafe().setToFiltered(40);
    for (sel_t i = 0; i < 40; i++) {
        filteredState->getSelVectorUnsafe()[i] = static_cast<sel_t>(i * 2 + 1);
    }
    ValueVector fIntVec(LogicalType::INT64(), mm, filteredState);
    ValueVector fStrVec(LogicalType::STRING(), mm, filteredState);
    kVec.setValue<int64_t>(0, 99);
    for (sel_t i = 0; i < 40; i++) {
        const sel_t pos = filteredState->getSelVector()[i];
        fIntVec.setValue<int64_t>(pos, pos * 5);
        if (i % 5 == 0) {
            fStrVec.setNull(pos, true);
        } else {
            const std::string s = (i % 2 == 0) ? ("f_" + std::to_string(pos)) :
                                                 ("filtered_unflat_long_" + std::to_string(pos));
            StringVector::addString(&fStrVec, pos, s);
        }
    }
    table.append({&kVec, &fIntVec, &fStrVec});
    ASSERT_EQ(table.getNumTuples(), 2u);

    table.scan(outVecs, 1, 1);
    ASSERT_EQ(oKey.getValue<int64_t>(0), 99);
    ASSERT_EQ(outUnflatState->getSelVector().getSelSize(), 40u);
    for (sel_t i = 0; i < 40; i++) {
        const sel_t pos = static_cast<sel_t>(i * 2 + 1);
        ASSERT_EQ(oInt.getValue<int64_t>(i), pos * 5);
        if (i % 5 == 0) {
            ASSERT_TRUE(oStr.isNull(i));
        } else {
            const std::string expected = (i % 2 == 0) ?
                                             ("f_" + std::to_string(pos)) :
                                             ("filtered_unflat_long_" + std::to_string(pos));
            ASSERT_EQ(oStr.getValue<string_t>(i).getAsString(), expected);
        }
    }
}

// Regression: merging shifts leftover tuples to the start of the old last block; subsequent
// appends into the reclaimed tail must zero stale null bits rather than leaking old NULLs.
TEST(FactorizedTableTest, MergeThenAppendClearsStaleNullBits) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int64_t)));

    FactorizedTable tableA(mm, schema.copy());
    FactorizedTable tableB(mm, schema.copy());
    const uint64_t perBlock = tableA.getNumTuplesPerBlock();

    auto state = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    ValueVector vec(LogicalType::INT64(), mm, state);

    // Fill tableA with 100 rows where col 0 is NULL.
    state->getSelVectorUnsafe().setToUnfiltered(100);
    for (sel_t i = 0; i < 100; i++) {
        vec.setNull(i, true);
    }
    tableA.append({&vec});

    // Fill tableB so its last block has room for exactly 60 more rows.
    const uint64_t bRows = perBlock - 60;
    uint64_t rem = bRows;
    vec.setAllNonNull();
    while (rem > 0) {
        const uint64_t batch = std::min<uint64_t>(rem, DEFAULT_VECTOR_CAPACITY);
        state->getSelVectorUnsafe().setToUnfiltered(batch);
        for (sel_t i = 0; i < batch; i++) {
            vec.setValue<int64_t>(i, 1);
        }
        tableB.append({&vec});
        rem -= batch;
    }

    // Merge moves 60 of tableA's rows into tableB's last block and shifts 40 to the start of
    // tableA's old block (leaving stale NULL bits in rows 40..99 of that block).
    tableA.merge(tableB);
    ASSERT_EQ(tableA.getNumTuples(), bRows + 100);

    // Append 60 non-null rows into slots 40..99 of that shifted block.
    state->getSelVectorUnsafe().setToUnfiltered(60);
    vec.setAllNonNull();
    for (sel_t i = 0; i < 60; i++) {
        vec.setValue<int64_t>(i, 1000 + i);
    }
    tableA.append({&vec});

    auto outState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    ValueVector outVec(LogicalType::INT64(), mm, outState);
    std::vector<ValueVector*> outVecs = {&outVec};
    tableA.scan(outVecs, bRows + 100, 60);
    ASSERT_EQ(outState->getSelVector().getSelSize(), 60u);
    for (sel_t i = 0; i < 60; i++) {
        ASSERT_FALSE(outVec.isNull(i)) << "stale NULL at row " << i;
        ASSERT_EQ(outVec.getValue<int64_t>(i), 1000 + i);
    }
}

// Regression: growing via resize() must fill the current last block before allocating a new one
// so every non-last block holds exactly numFlatTuplesPerBlock tuples.
TEST(FactorizedTableTest, ResizeAcrossBlocksPreservesDenseBlockPacking) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int64_t)));
    FactorizedTable table(mm, schema.copy());
    const uint64_t perBlock = table.getNumTuplesPerBlock();

    // Start with 10 rows in block 0.
    for (uint64_t i = 0; i < 10; i++) {
        int64_t val = static_cast<int64_t>(i + 1);
        memcpy(table.appendEmptyTuple(), &val, sizeof(int64_t));
    }
    // Grow across block 0 into block 1.
    const uint64_t newSize = perBlock + 50;
    table.resize(newSize);
    ASSERT_EQ(table.getNumTuples(), newSize);
    ASSERT_EQ(table.getTupleDataBlocks().size(), 2u);
    ASSERT_EQ(table.getTupleDataBlocks()[0]->numTuples, perBlock);
    ASSERT_EQ(table.getTupleDataBlocks()[1]->numTuples, 50u);

    // Write distinct values around the block boundary and verify contiguous scan.
    for (uint64_t i = perBlock - 20; i < newSize; i++) {
        int64_t val = static_cast<int64_t>(i * 3);
        memcpy(table.getTuple(i), &val, sizeof(int64_t));
    }
    auto outState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    ValueVector outVec(LogicalType::INT64(), mm, outState);
    std::vector<ValueVector*> outVecs = {&outVec};
    table.scan(outVecs, perBlock - 20, 70);
    ASSERT_EQ(outState->getSelVector().getSelSize(), 70u);
    for (uint64_t i = 0; i < 70; i++) {
        ASSERT_EQ(outVec.getValue<int64_t>(i), static_cast<int64_t>((perBlock - 20 + i) * 3));
    }
}

// Regression: scanning 0 tuples must also clear selection size on unflat column vectors.
TEST(FactorizedTableTest, ScanZeroTuplesResetsUnflatColSelSize) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(int64_t)));
    schema.appendColumn(ColumnSchema(true, 1, sizeof(overflow_value_t)));
    FactorizedTable table(mm, schema.copy());

    auto outFlatState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    auto outUnflatState = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    outFlatState->getSelVectorUnsafe().setToUnfiltered(10);
    outUnflatState->getSelVectorUnsafe().setToUnfiltered(15);
    ValueVector o0(LogicalType::INT64(), mm, outFlatState);
    ValueVector o1(LogicalType::INT64(), mm, outUnflatState);
    std::vector<ValueVector*> outVecs = {&o0, &o1};

    table.scan(outVecs, 0, 0);
    ASSERT_EQ(outFlatState->getSelVector().getSelSize(), 0u);
    ASSERT_EQ(outUnflatState->getSelVector().getSelSize(), 0u);
}

// Regression: short strings stored in row layout must zero bytes past len so equal strings are
// byte-identical regardless of prior vector contents.
TEST(FactorizedTableTest, ShortStringCopyZeroesTrailingBytes) {
    using namespace lbug::common;
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());

    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false, 0, sizeof(string_t)));
    FactorizedTable table(mm, schema.copy());

    auto state = std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY);
    state->getSelVectorUnsafe().setToUnfiltered(2);
    ValueVector vec(LogicalType::STRING(), mm, state);
    // Slot 0 gets "ab" cleanly; slot 1 first gets "abcdefghij" then is overwritten with "ab".
    StringVector::addString(&vec, 0, "ab");
    StringVector::addString(&vec, 1, "abcdefghij");
    StringVector::addString(&vec, 1, "ab");
    table.append({&vec});

    ASSERT_EQ(memcmp(table.getTuple(0), table.getTuple(1), sizeof(string_t)), 0);
}
