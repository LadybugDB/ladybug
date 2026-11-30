#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

#include "common/file_system/local_file_system.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/in_mem_file_writer.h"
#include "common/serializer/serializer.h"
#include "graph_test/private_graph_test.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/database_header.h"
#include <span>

using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace testing {

// The checkpoint flushes whole InMemFileWriter pages to the database file. The bytes after the
// serialized content must be zero, not whatever the process had in that memory before.
class InMemFileWriterTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    static bool isZero(std::span<const uint8_t> bytes) {
        return std::ranges::all_of(bytes, [](uint8_t byte) { return byte == 0; });
    }
};

TEST_F(InMemFileWriterTest, UnwrittenPageBytesAreZero) {
    auto* memoryManager = MemoryManager::Get(*getClientContext(*conn));
    {
        // Leave recognizable bytes in buffers the memory manager is about to hand out again.
        std::vector<std::unique_ptr<MemoryBuffer>> usedBuffers;
        for (auto i = 0u; i < 64; i++) {
            usedBuffers.push_back(memoryManager->allocateBuffer(false, LBUG_PAGE_SIZE));
            std::memset(usedBuffers.back()->getData(), 0xAB, LBUG_PAGE_SIZE);
        }
    }
    InMemFileWriter writer{*memoryManager};
    constexpr uint64_t numBytesOnSecondPage = 10;
    const std::vector<uint8_t> content(LBUG_PAGE_SIZE + numBytesOnSecondPage, 0x01);
    for (const auto byte : content) {
        writer.write(&byte, sizeof(byte));
    }
    ASSERT_EQ(writer.getNumPagesToFlush(), 2u);
    const auto lastPage = writer.getPage(1);
    EXPECT_FALSE(isZero(lastPage.first(numBytesOnSecondPage)));
    EXPECT_TRUE(isZero(lastPage.subspan(numBytesOnSecondPage)));
}

TEST_F(InMemFileWriterTest, CheckpointedHeaderPageIsZeroPadded) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(
        conn->query("CREATE NODE TABLE person(id INT64 PRIMARY KEY, name STRING);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:person {id: 1, name: 'Alice'});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    conn.reset();
    database.reset();

    LocalFileSystem fileSystem{""};
    auto fileInfo = fileSystem.openFile(databasePath, FileOpenFlags(FileFlags::READ_ONLY));
    auto header = DatabaseHeader::readDatabaseHeader(*fileInfo);
    ASSERT_TRUE(header.has_value());
    auto headerWriter = std::make_shared<BufferWriter>();
    Serializer headerSerializer{headerWriter};
    header->serialize(headerSerializer);
    const auto headerSize = headerWriter->getSize();
    ASSERT_LT(headerSize, LBUG_PAGE_SIZE);

    std::vector<uint8_t> headerPage(LBUG_PAGE_SIZE);
    fileInfo->readFromFile(headerPage.data(), headerPage.size(), 0);
    EXPECT_TRUE(isZero(std::span<const uint8_t>{headerPage}.subspan(headerSize)));
}

} // namespace testing
} // namespace lbug
