#include "common/serializer/deserializer.h"

#include <algorithm>

#include "common/exception/runtime.h"
#include <format>

namespace lbug {
namespace common {

template<>
void Deserializer::deserializeValue(std::string& value) {
    uint64_t valueLength = 0;
    deserializeValue(valueLength);
    validateLength(valueLength);
    value.resize(valueLength);
    this->read(reinterpret_cast<uint8_t*>(value.data()), valueLength);
}

void Deserializer::validateLength(uint64_t length, uint64_t minElementSize) const {
    // Inside a record, the bytes after the read limit belong to the next record.
    const auto remainingSize = std::min(reader->getRemainingSize(), getRemainingReadLimit());
    if (length > remainingSize / minElementSize) {
        throw RuntimeException(std::format(
            "Corrupted data: read a length of {} at offset {}, but only {} bytes remain.", length,
            getReadOffset(), remainingSize));
    }
}

void Deserializer::validateDebuggingInfo(std::string& value, const std::string& expectedVal) {
#if defined(DESER_DEBUG) && (defined(RUNTIME_CHECKS) || !defined(NDEBUG))
    deserializeValue<std::string>(value);
    DASSERT(value == expectedVal);
#endif
    // DO NOTHING
    UNUSED(value);
    UNUSED(expectedVal);
}

} // namespace common
} // namespace lbug
