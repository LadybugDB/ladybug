#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "catalog/catalog_entry/graph_catalog_entry.h"
#include "catalog/catalog_set.h"
#include "common/exception/runtime.h"
#include "common/file_system/local_file_system.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/serializer.h"
#include "graph_test/private_graph_test.h"
#include "storage/database_header.h"
#include "storage/storage_version_info.h"

using namespace lbug::catalog;
using namespace lbug::common;
using namespace lbug::storage;

namespace lbug {
namespace testing {

// Releases before 0.15.0 stamp storage version 40 like 0.15.x and 0.16.x, but their header ends
// at the database ID and their catalog ends at internalFunctions: they write neither the header
// format byte nor the `graphs` catalog set. They also do not zero their page buffers, so both are
// followed by stale bytes from the writing process.
//
// These tests rewrite a checkpointed empty database into that layout, since the current build
// cannot write version-40 table entries.
class LegacyCatalogTest : public EmptyDBTest {
protected:
    static constexpr uint8_t STALE_BYTE = 0xAB;
    static constexpr uint8_t HEADER_FORMAT_BYTE = 2;

    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    void assertQuery(const std::string& query) const {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->toString();
    }

    std::vector<std::string> getGraphNames() const {
        std::vector<std::string> names;
        auto result = conn->query("CALL show_graphs() RETURN name;");
        EXPECT_TRUE(result->isSuccess()) << result->toString();
        while (result->isSuccess() && result->hasNext()) {
            names.push_back(result->getNext()->getValue(0)->getValue<std::string>());
        }
        return names;
    }

    static std::vector<uint8_t> toBytes(const BufferWriter& writer) {
        return {writer.getBlobData(), writer.getBlobData() + writer.getSize()};
    }

    // The nine catalog sets every storage version 40 release writes, all empty.
    static std::vector<uint8_t> serializeEmptyCatalogWithoutGraphs() {
        auto writer = std::make_shared<BufferWriter>();
        Serializer serializer{writer};
        // tables, sequences, functions, types, indexes, macros.
        for (auto i = 0u; i < 6; i++) {
            CatalogSet{}.serialize(serializer);
        }
        // internalTables, internalSequences, internalFunctions.
        for (auto i = 0u; i < 3; i++) {
            CatalogSet{true /* isInternal */}.serialize(serializer);
        }
        return toBytes(*writer);
    }

    static void writeCatalogSetPrefix(Serializer& serializer, uint64_t numEntries) {
        serializer.writeDebuggingInfo("nextOID");
        serializer.serializeValue<oid_t>(numEntries);
        serializer.writeDebuggingInfo("numEntries");
        serializer.serializeValue<uint64_t>(numEntries);
    }

    // Bytes that parse as a `graphs` catalog set holding one graph.
    static std::vector<uint8_t> serializeGraphsSet(const std::string& graphName) {
        auto writer = std::make_shared<BufferWriter>();
        Serializer serializer{writer};
        writeCatalogSetPrefix(serializer, 1);
        GraphCatalogEntry{graphName, false /* isAnyGraph */}.serialize(serializer);
        return toBytes(*writer);
    }

    // A `graphs` catalog set whose only entry has the given type and a name with the given
    // length prefix, but no bytes behind it.
    static std::vector<uint8_t> serializeTruncatedEntry(CatalogEntryType type,
        uint64_t nameLength) {
        auto writer = std::make_shared<BufferWriter>();
        Serializer serializer{writer};
        writeCatalogSetPrefix(serializer, 1);
        serializer.writeDebuggingInfo("type");
        serializer.serializeValue(type);
        serializer.writeDebuggingInfo("name");
        serializer.serializeValue<uint64_t>(nameLength);
        return toBytes(*writer);
    }

    // A `graphs` catalog set whose only entry is an index that announces an auxiliary buffer of
    // the given size, but has no bytes behind it.
    static std::vector<uint8_t> serializeIndexEntryWithAuxBufferSize(uint64_t auxBufferSize) {
        auto writer = std::make_shared<BufferWriter>();
        Serializer serializer{writer};
        writeCatalogSetPrefix(serializer, 1);
        serializer.writeDebuggingInfo("type");
        serializer.serializeValue(CatalogEntryType::INDEX_ENTRY);
        serializer.writeDebuggingInfo("name");
        serializer.serializeValue(std::string{"idx"});
        serializer.writeDebuggingInfo("oid");
        serializer.serializeValue<oid_t>(0);
        serializer.writeDebuggingInfo("hasParent_");
        serializer.serializeValue(false);
        serializer.serializeValue(std::string{"HASH"});
        serializer.serializeValue<table_id_t>(0);
        serializer.serializeValue(std::string{"idx"});
        serializer.serializeVector(std::vector<property_id_t>{0});
        serializer.serializeValue<uint64_t>(auxBufferSize);
        return toBytes(*writer);
    }

    // Rewrites the database as storage version 40 with an empty catalog followed by
    // bytesAfterCatalog. With legacyHeader, the header ends at the database ID and is followed by
    // byteAfterHeader, as before 0.15.0; otherwise it keeps the 0.15.0+ format byte.
    void rewriteAsVersion40(const std::vector<uint8_t>& bytesAfterCatalog, bool legacyHeader,
        uint8_t byteAfterHeader = 0) {
        assertQuery("CHECKPOINT;");
        conn.reset();
        database.reset();
        LocalFileSystem fileSystem{""};
        auto fileInfo = fileSystem.openFile(databasePath,
            FileOpenFlags(FileFlags::READ_ONLY | FileFlags::WRITE));
        auto header = DatabaseHeader::readDatabaseHeader(*fileInfo);
        ASSERT_TRUE(header.has_value());
        ASSERT_NE(header->catalogPageRange.startPageIdx, INVALID_PAGE_IDX);
        ASSERT_GE(header->catalogPageRange.numPages, 1u);

        const auto catalog = serializeEmptyCatalogWithoutGraphs();
        ASSERT_LE(catalog.size() + bytesAfterCatalog.size(), LBUG_PAGE_SIZE);
        std::vector<uint8_t> catalogPage(LBUG_PAGE_SIZE, STALE_BYTE);
        std::copy(catalog.begin(), catalog.end(), catalogPage.begin());
        std::copy(bytesAfterCatalog.begin(), bytesAfterCatalog.end(),
            catalogPage.begin() + catalog.size());
        fileInfo->writeFile(catalogPage.data(), catalogPage.size(),
            static_cast<uint64_t>(header->catalogPageRange.startPageIdx) * LBUG_PAGE_SIZE);

        header->storageVersion = StorageVersionInfo::STORAGE_VERSION_40;
        auto headerWriter = std::make_shared<BufferWriter>();
        Serializer headerSerializer{headerWriter};
        header->serialize(headerSerializer);
        auto headerBytes = toBytes(*headerWriter);
        if (legacyHeader) {
            // serialize() ends with the format byte and the page count.
            const auto numNewBytes = sizeof(uint8_t) + sizeof(header->dataFileNumPages);
            ASSERT_GT(headerBytes.size(), numNewBytes);
            std::fill(headerBytes.end() - numNewBytes, headerBytes.end(), STALE_BYTE);
            headerBytes[headerBytes.size() - numNewBytes] = byteAfterHeader;
        }
        fileInfo->writeFile(headerBytes.data(), headerBytes.size(), 0);
        fileInfo->syncFile();
    }

    std::vector<uint8_t> readDatabaseFile() const {
        LocalFileSystem fileSystem{""};
        auto fileInfo = fileSystem.openFile(databasePath, FileOpenFlags(FileFlags::READ_ONLY));
        std::vector<uint8_t> bytes(fileInfo->getFileSize());
        fileInfo->readFromFile(bytes.data(), bytes.size(), 0);
        return bytes;
    }

    void expectOpenFailsWith(const std::string& expectedMessage) {
        const auto bytesBeforeOpen = readDatabaseFile();
        try {
            createDBAndConn();
            FAIL() << "Expected the corrupted catalog to be rejected.";
        } catch (const RuntimeException& e) {
            EXPECT_NE(std::string{e.what()}.find(expectedMessage), std::string::npos) << e.what();
        }
        EXPECT_EQ(readDatabaseFile(), bytesBeforeOpen);
    }
};

class LegacyCatalogHeaderByteTest : public LegacyCatalogTest,
                                    public ::testing::WithParamInterface<uint8_t> {};

// The stale bytes after the catalog happen to parse as a graph. A reader that takes them for the
// `graphs` set opens the database with a graph that was never created and checkpoints it.
TEST_P(LegacyCatalogHeaderByteTest, StaleBytesAfterCatalogAreNotReadAsGraphs) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(
        rewriteAsVersion40(serializeGraphsSet("phantom"), true /* legacyHeader */, GetParam()));
    createDBAndConn();
    EXPECT_TRUE(getGraphNames().empty());

    assertQuery("CREATE NODE TABLE person(id INT64 PRIMARY KEY, name STRING);");
    assertQuery("CREATE (:person {id: 1, name: 'Alice'});");
    assertQuery("CHECKPOINT;");
    createDBAndConn();
    auto result = conn->query("CALL storage_version() RETURN *;");
    ASSERT_TRUE(result->isSuccess()) << result->toString();
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<uint64_t>(),
        StorageVersionInfo::getStorageVersion());
    result = conn->query("MATCH (p:person) RETURN p.name;");
    ASSERT_TRUE(result->isSuccess()) << result->toString();
    ASSERT_TRUE(result->hasNext());
    EXPECT_EQ(result->getNext()->getValue(0)->getValue<std::string>(), "Alice");
    const auto graphNames = getGraphNames();
    EXPECT_EQ(std::ranges::count(graphNames, "phantom"), 0);
}

// The stale bytes do not parse at all: the entry count and the first name length are huge.
TEST_P(LegacyCatalogHeaderByteTest, GarbageAfterCatalogIsNotParsed) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(
        rewriteAsVersion40(std::vector<uint8_t>(64, 0xFF), true /* legacyHeader */, GetParam()));
    createDBAndConn();
    EXPECT_TRUE(getGraphNames().empty());
}

// The byte after a pre-0.15.0 header is usually zero, but it is uninitialized like the rest.
INSTANTIATE_TEST_SUITE_P(ByteAfterHeader, LegacyCatalogHeaderByteTest,
    ::testing::Values(uint8_t{0x00}, uint8_t{0x7F}, uint8_t{0xFF}));

// 0.15.x and 0.16.x also stamp storage version 40, and they do write the `graphs` set.
TEST_F(LegacyCatalogTest, Version40WithFormatByteReadsGraphs) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(
        rewriteAsVersion40(serializeGraphsSet("kept"), false /* legacyHeader */));
    createDBAndConn();
    EXPECT_EQ(getGraphNames(), std::vector<std::string>{"kept"});
}

TEST_F(LegacyCatalogTest, OversizedNameLengthIsRejected) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(
        rewriteAsVersion40(serializeTruncatedEntry(CatalogEntryType::GRAPH_ENTRY, 1ull << 40),
            false /* legacyHeader */));
    expectOpenFailsWith("Corrupted data");
}

TEST_F(LegacyCatalogTest, OversizedEntryCountIsRejected) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    // nextOID and numEntries both read as 2^64 - 1.
    ASSERT_NO_FATAL_FAILURE(
        rewriteAsVersion40(std::vector<uint8_t>(64, 0xFF), false /* legacyHeader */));
    expectOpenFailsWith("Corrupted data");
}

TEST_F(LegacyCatalogTest, OversizedIndexAuxBufferIsRejected) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(rewriteAsVersion40(serializeIndexEntryWithAuxBufferSize(1ull << 40),
        false /* legacyHeader */));
    expectOpenFailsWith("Corrupted data");
}

TEST_F(LegacyCatalogTest, UnknownEntryTypeIsRejected) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_NO_FATAL_FAILURE(rewriteAsVersion40(
        serializeTruncatedEntry(static_cast<CatalogEntryType>(99), 0), false /* legacyHeader */));
    expectOpenFailsWith("unknown catalog entry type 99");
}

} // namespace testing
} // namespace lbug
