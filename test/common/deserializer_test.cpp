#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/exception/runtime.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "gtest/gtest.h"

using namespace lbug::common;

namespace {

// A length prefix followed by fewer bytes than it announces.
std::vector<uint8_t> lengthWithoutData(uint64_t length) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    serializer.serializeValue<uint64_t>(length);
    serializer.serializeValue<uint8_t>(0);
    return {writer->getBlobData(), writer->getBlobData() + writer->getSize()};
}

Deserializer deserializerOver(std::vector<uint8_t>& bytes) {
    return Deserializer{std::make_unique<BufferReader>(bytes.data(), bytes.size())};
}

} // namespace

TEST(DeserializerTest, RoundTripsWithinInput) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    serializer.serializeValue(std::string{"ladybug"});
    serializer.serializeVector(std::vector<uint64_t>{1, 2, 3});
    serializer.serializeValue(std::string{});
    std::vector<uint8_t> bytes{writer->getBlobData(), writer->getBlobData() + writer->getSize()};

    auto deserializer = deserializerOver(bytes);
    std::string name;
    std::vector<uint64_t> values;
    std::string empty{"not empty"};
    deserializer.deserializeValue(name);
    deserializer.deserializeVector(values);
    deserializer.deserializeValue(empty);
    EXPECT_EQ(name, "ladybug");
    EXPECT_EQ(values, (std::vector<uint64_t>{1, 2, 3}));
    EXPECT_TRUE(empty.empty());
    EXPECT_TRUE(deserializer.finished());
}

// Each length is small enough to allocate and far larger than the input, so reading it without a
// bound first allocates and then reads past the end of the input.
TEST(DeserializerTest, StringLengthBeyondInputThrows) {
    for (const auto length : {uint64_t{2}, uint64_t{1} << 20, uint64_t{1} << 40, UINT64_MAX}) {
        auto bytes = lengthWithoutData(length);
        auto deserializer = deserializerOver(bytes);
        std::string value;
        EXPECT_THROW(deserializer.deserializeValue(value), RuntimeException) << length;
    }
}

TEST(DeserializerTest, VectorLengthBeyondInputThrows) {
    for (const auto length : {uint64_t{2}, uint64_t{1} << 20, uint64_t{1} << 40, UINT64_MAX}) {
        auto bytes = lengthWithoutData(length);
        auto deserializer = deserializerOver(bytes);
        std::vector<uint64_t> values;
        EXPECT_THROW(deserializer.deserializeVector(values), RuntimeException) << length;
    }
}

TEST(DeserializerTest, SetLengthBeyondInputThrows) {
    auto bytes = lengthWithoutData(uint64_t{1} << 40);
    auto deserializer = deserializerOver(bytes);
    std::unordered_set<uint64_t> values;
    EXPECT_THROW(deserializer.deserializeUnorderedSet(values), RuntimeException);
}

// Eight bytes follow the length, so a count of eight passes a bytes-only bound although eight
// uint64_t need 64 bytes.
TEST(DeserializerTest, VectorLengthIsBoundedByElementSize) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    serializer.serializeValue<uint64_t>(8);
    serializer.serializeValue<uint64_t>(42);
    std::vector<uint8_t> bytes{writer->getBlobData(), writer->getBlobData() + writer->getSize()};

    auto deserializer = deserializerOver(bytes);
    std::vector<uint64_t> values;
    EXPECT_THROW(deserializer.deserializeVector(values), RuntimeException);

    auto bytesDeserializer = deserializerOver(bytes);
    std::vector<uint8_t> byteValues;
    bytesDeserializer.deserializeVector(byteValues);
    EXPECT_EQ(byteValues.size(), 8u);
}

// A fixed-size read past the end of the buffer must throw instead of reading other memory.
TEST(DeserializerTest, BufferReaderRejectsReadPastEnd) {
    std::vector<uint8_t> bytes(4, 0x01);
    auto deserializer = deserializerOver(bytes);
    uint64_t value = 0;
    EXPECT_THROW(deserializer.deserializeValue(value), RuntimeException);

    auto exactDeserializer = deserializerOver(bytes);
    uint32_t exactValue = 0;
    exactDeserializer.deserializeValue(exactValue);
    EXPECT_EQ(exactValue, 0x01010101u);
    EXPECT_TRUE(exactDeserializer.finished());
    uint8_t oneMore = 0;
    EXPECT_THROW(exactDeserializer.deserializeValue(oneMore), RuntimeException);
}

// Inside a record, a length must also fit the rest of the record: the input goes on, but those
// bytes belong to the next record, and reading past the limit would only zero-fill.
TEST(DeserializerTest, StringLengthBeyondReadLimitThrows) {
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    serializer.serializeValue<uint64_t>(16);
    serializer.serializeValue<uint64_t>(0);
    serializer.serializeValue<uint64_t>(0);
    std::vector<uint8_t> bytes{writer->getBlobData(), writer->getBlobData() + writer->getSize()};

    auto deserializer = deserializerOver(bytes);
    deserializer.beginReadLimit(2 * sizeof(uint64_t));
    std::string value;
    EXPECT_THROW(deserializer.deserializeValue(value), RuntimeException);
}
