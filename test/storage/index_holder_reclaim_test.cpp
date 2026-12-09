#include <memory>
#include <vector>

#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "gtest/gtest.h"
#include "storage/index/index.h"
#include "storage/page_allocator.h"
#include "storage/storage_version_info.h"

using namespace lbug::common;
using namespace lbug::storage;

namespace {

class RecordingPageAllocator final : public PageAllocator {
public:
    RecordingPageAllocator() : PageAllocator(nullptr) {}

    PageRange allocatePageRange(page_idx_t) override { return PageRange{}; }

    void freePageRange(PageRange block) override { freedRanges.push_back(block); }

    std::vector<PageRange> freedRanges;
};

class MockRawPageExtensionIndex final : public Index {
public:
    MockRawPageExtensionIndex(IndexInfo info, std::vector<PageRange> ranges)
        : Index{std::move(info), std::make_unique<IndexStorageInfo>()}, ranges{std::move(ranges)} {}

    std::unique_ptr<InsertState> initInsertState(lbug::main::ClientContext*,
        visible_func) override {
        return nullptr;
    }

    std::unique_ptr<DeleteState> initDeleteState(const lbug::transaction::Transaction*,
        MemoryManager*, visible_func) override {
        return nullptr;
    }

    void delete_(lbug::transaction::Transaction*, const ValueVector&, DeleteState&) override {}

    void reclaimStorage(PageAllocator& pageAllocator) const override {
        for (const auto& range : ranges) {
            pageAllocator.freePageRange(range);
        }
    }

    std::vector<PageRange> getOwnedPageRanges() const override { return ranges; }

private:
    std::vector<PageRange> ranges;
};

IndexInfo makeExtensionIndexInfo() {
    return IndexInfo{"ext_idx", "MOCK_EXT", 0 /* tableID */, {1}, {PhysicalTypeID::STRING},
        false /* isPrimary */, false /* isBuiltin */};
}

std::vector<PageRange> deserializeTrailingOwnedPageRanges(const BufferWriter& writer,
    uint64_t* outTrailerSize = nullptr) {
    auto reader = std::make_unique<BufferReader>(writer.getBlobData(), writer.getSize());
    Deserializer deSer(std::move(reader));
    (void)IndexInfo::deserialize(deSer);
    uint64_t storageInfoSize = 0;
    deSer.deserializeValue<uint64_t>(storageInfoSize);
    if (storageInfoSize > 0) {
        std::vector<uint8_t> skip(storageInfoSize);
        deSer.read(skip.data(), storageInfoSize);
    }
    uint64_t trailerSize = 0;
    deSer.deserializeValue<uint64_t>(trailerSize);
    if (outTrailerSize) {
        *outTrailerSize = trailerSize;
    }
    std::vector<PageRange> out;
    if (trailerSize == 0) {
        return out;
    }
    std::vector<uint8_t> trailerBuf(trailerSize);
    deSer.read(trailerBuf.data(), trailerSize);
    Deserializer trailerDeSer(std::make_unique<BufferReader>(trailerBuf.data(), trailerSize));
    uint64_t numRanges = 0;
    trailerDeSer.deserializeValue<uint64_t>(numRanges);
    out.reserve(numRanges);
    for (uint64_t i = 0; i < numRanges; ++i) {
        page_idx_t startPageIdx = INVALID_PAGE_IDX;
        page_idx_t numPages = 0;
        trailerDeSer.deserializeValue<page_idx_t>(startPageIdx);
        trailerDeSer.deserializeValue<page_idx_t>(numPages);
        out.emplace_back(startPageIdx, numPages);
    }
    return out;
}

} // namespace

TEST(IndexHolderReclaimTest, UnloadedHolderReclaimsValidOwnedPageRanges) {
    std::vector<PageRange> ranges = {
        PageRange{10, 4},
        PageRange{INVALID_PAGE_IDX, 2},
        PageRange{25, 0},
        PageRange{40, 3},
    };
    IndexHolder holder{makeExtensionIndexInfo(), nullptr, 0, ranges};
    ASSERT_FALSE(holder.isLoaded());

    RecordingPageAllocator allocator;
    holder.reclaimStorage(allocator);

    ASSERT_EQ(allocator.freedRanges.size(), 2u);
    EXPECT_EQ(allocator.freedRanges[0].startPageIdx, 10u);
    EXPECT_EQ(allocator.freedRanges[0].numPages, 4u);
    EXPECT_EQ(allocator.freedRanges[1].startPageIdx, 40u);
    EXPECT_EQ(allocator.freedRanges[1].numPages, 3u);
}

TEST(IndexHolderReclaimTest, SerializeRoundtripsOwnedPageRangesLoadedAndUnloaded) {
    std::vector<PageRange> expected = {PageRange{100, 5}, PageRange{200, 2}};
    auto idx = std::make_unique<MockRawPageExtensionIndex>(makeExtensionIndexInfo(), expected);
    IndexHolder loadedHolder{std::move(idx)};
    ASSERT_TRUE(loadedHolder.isLoaded());

    auto loadedWriter = std::make_shared<BufferWriter>();
    Serializer loadedSer(loadedWriter);
    loadedHolder.serialize(loadedSer);

    auto loadedRanges = deserializeTrailingOwnedPageRanges(*loadedWriter);
    ASSERT_EQ(loadedRanges.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(loadedRanges[i].startPageIdx, expected[i].startPageIdx);
        EXPECT_EQ(loadedRanges[i].numPages, expected[i].numPages);
    }

    // Re-serializing an unloaded holder must preserve its ownedPageRanges verbatim.
    IndexHolder unloadedHolder{makeExtensionIndexInfo(), nullptr, 0, loadedRanges};
    ASSERT_FALSE(unloadedHolder.isLoaded());

    auto unloadedWriter = std::make_shared<BufferWriter>();
    Serializer unloadedSer(unloadedWriter);
    unloadedHolder.serialize(unloadedSer);

    auto reserializedRanges = deserializeTrailingOwnedPageRanges(*unloadedWriter);
    ASSERT_EQ(reserializedRanges.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(reserializedRanges[i].startPageIdx, expected[i].startPageIdx);
        EXPECT_EQ(reserializedRanges[i].numPages, expected[i].numPages);
    }
}

TEST(IndexHolderReclaimTest, EmptyOwnedPageRangesWritesZeroLengthTrailer) {
    IndexHolder holder{makeExtensionIndexInfo(), nullptr, 0};
    auto writer = std::make_shared<BufferWriter>();
    Serializer ser(writer);
    holder.serialize(ser);

    uint64_t trailerSize = 1;
    auto ranges = deserializeTrailingOwnedPageRanges(*writer, &trailerSize);
    EXPECT_EQ(trailerSize, 0u);
    EXPECT_TRUE(ranges.empty());
}

TEST(IndexHolderReclaimTest, StorageVersion55ReadsVersion54) {
    EXPECT_EQ(StorageVersionInfo::getStorageVersion(), StorageVersionInfo::STORAGE_VERSION_55);
    EXPECT_TRUE(StorageVersionInfo::canReadStorageVersion(StorageVersionInfo::STORAGE_VERSION_54));
    EXPECT_TRUE(StorageVersionInfo::canReadStorageVersion(StorageVersionInfo::STORAGE_VERSION_55));
}
