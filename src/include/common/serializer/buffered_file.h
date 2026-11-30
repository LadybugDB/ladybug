#pragma once

#include <memory>

#include "common/serializer/reader.h"
#include "common/serializer/writer.h"

namespace lbug {
namespace common {

struct FileInfo;

class BufferedFileWriter final : public Writer {
public:
    explicit BufferedFileWriter(FileInfo& fileInfo);
    ~BufferedFileWriter() override;

    void write(const uint8_t* data, uint64_t size) override;

    void clear() override;
    // The bytes leave the buffer even when the write fails; fileOffset advances only after it
    // succeeds.
    void flush() override;
    void sync() override;
    // Drops the buffered bytes without writing them.
    void discardBuffer() { bufferOffset = 0; }

    // Note: this function resets the next file offset to be written. Make sure the buffer is empty.
    void setFileOffset(uint64_t fileOffset) { this->fileOffset = fileOffset; }
    uint64_t getFileOffset() const { return fileOffset; }
    void resetOffsets() {
        fileOffset = 0;
        bufferOffset = 0;
    }

    uint64_t getSize() const override;

protected:
    std::unique_ptr<uint8_t[]> buffer;
    uint64_t fileOffset, bufferOffset;
    FileInfo& fileInfo;
};

class BufferedFileReader final : public Reader {
public:
    explicit BufferedFileReader(FileInfo& fileInfo);

    // Note: this function resets the next file offset to read.
    void resetReadOffset(uint64_t fileOffset) {
        this->fileOffset = fileOffset;
        bufferOffset = 0;
        bufferSize = 0;
    }

    void read(uint8_t* data, uint64_t size) override;

    bool finished() override;

    uint64_t getReadOffset() const override { return fileOffset - bufferSize + bufferOffset; }
    uint64_t getRemainingSize() const override {
        const auto readOffset = getReadOffset();
        return readOffset < fileSize ? fileSize - readOffset : 0;
    }
    FileInfo* getFileInfo() const { return &fileInfo; }

private:
    void readNextPage();

private:
    std::unique_ptr<uint8_t[]> buffer;
    uint64_t fileOffset, bufferOffset;
    FileInfo& fileInfo;
    uint64_t fileSize;
    uint64_t bufferSize;
};

} // namespace common
} // namespace lbug
