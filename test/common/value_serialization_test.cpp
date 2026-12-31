#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

#include "common/serializer/buffer_writer.h"
#include "common/serializer/serializer.h"
#include "common/types/value/value.h"
#include "gtest/gtest.h"

using namespace lbug::common;

namespace {

void expectNullPayloadIsZero(Value& value, uint64_t payloadSize) {
    value.setNull();
    auto writer = std::make_shared<BufferWriter>();
    Serializer serializer{writer};
    value.serialize(serializer);

    ASSERT_GE(writer->getSize(), payloadSize);
    const auto* payload = writer->getBlobData() + writer->getSize() - payloadSize;
    EXPECT_TRUE(std::all_of(payload, payload + payloadSize, [](uint8_t byte) { return byte == 0; }))
        << value.getDataType().toString();
}

} // namespace

TEST(ValueSerializationTest, DefaultValInitializesAllBytes) {
    static_assert(sizeof(Value::Val) == 16);
    static_assert(sizeof(int128_t) == sizeof(Value::Val));
    static_assert(sizeof(uint128_t) == sizeof(Value::Val));
    static_assert(sizeof(interval_t) == sizeof(Value::Val));

    alignas(Value::Val) std::array<uint8_t, sizeof(Value::Val)> storage;
    std::memset(storage.data(), 0xAA, storage.size());
    auto* value = std::construct_at(reinterpret_cast<Value::Val*>(storage.data()));

    EXPECT_TRUE(
        std::all_of(storage.begin(), storage.end(), [](uint8_t byte) { return byte == 0; }));
    std::destroy_at(value);
}

TEST(ValueSerializationTest, NullFixedWidthPayloadIsZero) {
    Value int32Value{int32_t{1}};
    expectNullPayloadIsZero(int32Value, sizeof(int32_t));

    Value int64Value{int64_t{1}};
    expectNullPayloadIsZero(int64Value, sizeof(int64_t));

    Value doubleValue{1.0};
    expectNullPayloadIsZero(doubleValue, sizeof(double));

    Value timestampValue{timestamp_t{1}};
    expectNullPayloadIsZero(timestampValue, sizeof(timestamp_t));

    Value int128Value{int128_t{1, 1}};
    expectNullPayloadIsZero(int128Value, sizeof(int128_t));

    Value intervalValue{interval_t{1, 1, 1}};
    expectNullPayloadIsZero(intervalValue, sizeof(interval_t));

    Value internalIDValue{internalID_t{5, 3}};
    expectNullPayloadIsZero(internalIDValue, sizeof(internalID_t));

    Value uuidValue{uuid{int128_t{1, 1}}};
    expectNullPayloadIsZero(uuidValue, sizeof(uuid));
}
