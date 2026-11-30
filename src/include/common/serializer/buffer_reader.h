#pragma once

#include <cstring>

#include "common/exception/runtime.h"
#include "common/serializer/reader.h"
#include <format>

namespace lbug {
namespace common {

struct BufferReader final : Reader {
    BufferReader(uint8_t* data, size_t dataSize) : data(data), dataSize(dataSize), readSize(0) {}

    void read(uint8_t* outputData, uint64_t size) override {
        if (size > getRemainingSize()) {
            throw RuntimeException(
                std::format("Reading {} bytes past the end of a buffer of {} bytes at offset {}.",
                    size, dataSize, readSize));
        }
        memcpy(outputData, data + readSize, size);
        readSize += size;
    }

    bool finished() override { return readSize >= dataSize; }
    uint64_t getReadOffset() const override { return readSize; }
    uint64_t getRemainingSize() const override {
        return readSize < dataSize ? dataSize - readSize : 0;
    }

    uint8_t* data;
    size_t dataSize;
    size_t readSize;
};

} // namespace common
} // namespace lbug
