#include "storage/index/art_index.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <type_traits>

#include "common/exception/message.h"
#include "common/exception/runtime.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "common/types/interval_t.h"
#include "common/types/value/value.h"
#include "common/vector/value_vector.h"
#include "storage/index/art_index_disk_utils.h"
#include "transaction/transaction.h"
#include <concepts>

using namespace lbug::common;

namespace lbug {
namespace storage {

namespace {

template<typename T>
void appendBigEndian(std::vector<uint8_t>& bytes, T value) {
    using U = std::make_unsigned_t<T>;
    auto unsignedValue = static_cast<U>(value);
    for (auto i = 0u; i < sizeof(T); ++i) {
        const auto shift = (sizeof(T) - i - 1) * 8;
        bytes.push_back(static_cast<uint8_t>(unsignedValue >> shift));
    }
}

template<typename T>
void appendIntegral(std::vector<uint8_t>& bytes, T value) {
    using U = std::make_unsigned_t<T>;
    auto encoded = static_cast<U>(value);
    if constexpr (std::is_signed_v<T>) {
        encoded ^= (U{1} << (sizeof(T) * 8 - 1));
    }
    appendBigEndian(bytes, encoded);
}

template<typename T>
void appendFloat(std::vector<uint8_t>& bytes, T value) {
    using U = std::conditional_t<sizeof(T) == sizeof(uint32_t), uint32_t, uint64_t>;
    // All NaNs are one key, above +inf (see comparison_functions.h).
    if (std::isnan(value)) {
        value = std::numeric_limits<T>::quiet_NaN();
    }
    U encoded = 0;
    std::memcpy(&encoded, &value, sizeof(T));
    const auto signBit = U{1} << (sizeof(T) * 8 - 1);
    encoded = (encoded & signBit) != 0 ? ~encoded : encoded ^ signBit;
    appendBigEndian(bytes, encoded);
}

template<typename T>
ArtKey encodeFloatKey(T value) {
    std::vector<uint8_t> bytes;
    appendFloat(bytes, value);
    return ArtKey{std::move(bytes)};
}

// appendFloat sorts -0.0 before +0.0, but comparisons treat the two zeros as equal, so a lookup of
// either zero also looks up the other.
template<typename T>
void setOtherZeroKey(T value, ArtKey& otherZero) {
    if (value == 0) {
        otherZero = encodeFloatKey(static_cast<T>(std::signbit(value) ? 0.0 : -0.0));
    }
}

// A range bound of zero takes the side of -0.0 or +0.0 that the comparison includes: x >= 0 and
// x < 0 are bounded at -0.0, x > 0 and x <= 0 at +0.0.
template<typename T>
void setZeroBoundKey(T value, bool inclusive, bool isLowerBound, ArtKey& bound) {
    if (value == 0) {
        bound = encodeFloatKey(static_cast<T>(isLowerBound == inclusive ? -0.0 : 0.0));
    }
}

void appendUInt128(std::vector<uint8_t>& bytes, uint64_t high, uint64_t low) {
    appendBigEndian(bytes, high);
    appendBigEndian(bytes, low);
}

void appendInt128(std::vector<uint8_t>& bytes, int64_t high, uint64_t low) {
    appendUInt128(bytes, static_cast<uint64_t>(high) ^ (uint64_t{1} << 63), low);
}

void appendString(std::vector<uint8_t>& bytes, std::string_view value) {
    for (const auto ch : value) {
        const auto byte = static_cast<uint8_t>(ch);
        if (byte <= 1) {
            bytes.push_back(1);
        }
        bytes.push_back(byte);
    }
    bytes.push_back(0);
}

bool shouldPrintDestructorStats() {
    const auto* value = std::getenv("LBUG_ART_INDEX_DESTRUCTOR_STATS");
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

} // namespace

ArtPrimaryKeyIndex::Node::Node() = default;

ArtPrimaryKeyIndex::NodeBlock::NodeBlock(uint64_t capacity)
    : nodes{static_cast<Node*>(::operator new(sizeof(Node) * capacity))}, capacity{capacity} {}

ArtPrimaryKeyIndex::NodeBlock::~NodeBlock() {
    for (auto i = 0u; i < used; ++i) {
        nodes[i].~Node();
    }
    ::operator delete(nodes);
}

ArtPrimaryKeyIndex::NodeBlock::NodeBlock(NodeBlock&& other) noexcept
    : nodes{other.nodes}, used{other.used}, capacity{other.capacity} {
    other.nodes = nullptr;
    other.used = 0;
    other.capacity = 0;
}

ArtPrimaryKeyIndex::NodeBlock& ArtPrimaryKeyIndex::NodeBlock::operator=(
    NodeBlock&& other) noexcept {
    if (this != &other) {
        for (auto i = 0u; i < used; ++i) {
            nodes[i].~Node();
        }
        ::operator delete(nodes);
        nodes = other.nodes;
        used = other.used;
        capacity = other.capacity;
        other.nodes = nullptr;
        other.used = 0;
        other.capacity = 0;
    }
    return *this;
}

ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::Node::getChild(uint8_t byte) const {
    switch (kind) {
    case Kind::NODE4:
    case Kind::NODE16: {
        for (auto i = 0u; i < count; ++i) {
            if (smallChildren.keys[i] == byte) {
                return smallChildren.children[i];
            }
        }
        return nullptr;
    }
    case Kind::NODE48: {
        const auto pos = node48->childIndex[byte];
        return pos == EMPTY_MARKER ? nullptr : node48->children[pos];
    }
    case Kind::NODE256:
        return node256->children[byte];
    default:
        UNREACHABLE_CODE;
    }
}

ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::Node::getOrInsertChild(ArtPrimaryKeyIndex& index,
    uint8_t byte) {
    if (auto* child = getChild(byte)) {
        return child;
    }
    auto* child = index.allocateNode();
    insertChild(index, byte, child);
    return child;
}

void ArtPrimaryKeyIndex::Node::insertChild(ArtPrimaryKeyIndex& index, uint8_t byte, Node* child) {
    switch (kind) {
    case Kind::NODE4:
        if (count == 4) {
            index.recordKindChange(*this, Kind::NODE16);
        }
        break;
    case Kind::NODE16:
        if (count == 16) {
            auto children = std::make_unique<Node48Children>();
            children->childIndex.fill(EMPTY_MARKER);
            for (auto i = 0u; i < count; ++i) {
                children->childIndex[smallChildren.keys[i]] = i;
                children->children[i] = smallChildren.children[i];
            }
            node48 = std::move(children);
            index.recordKindChange(*this, Kind::NODE48);
        }
        break;
    case Kind::NODE48:
        if (count == 48) {
            auto children = std::make_unique<Node256Children>();
            children->children.fill(nullptr);
            for (auto i = 0u; i < node48->childIndex.size(); ++i) {
                const auto pos = node48->childIndex[i];
                if (pos != EMPTY_MARKER) {
                    children->children[i] = node48->children[pos];
                }
            }
            node48.reset();
            node256 = std::move(children);
            index.recordKindChange(*this, Kind::NODE256);
        }
        break;
    case Kind::NODE256:
        break;
    default:
        UNREACHABLE_CODE;
    }

    switch (kind) {
    case Kind::NODE4:
    case Kind::NODE16: {
        smallChildren.keys[count] = byte;
        smallChildren.children[count++] = child;
        return;
    }
    case Kind::NODE48: {
        node48->childIndex[byte] = static_cast<uint8_t>(count);
        node48->children[count++] = child;
        return;
    }
    case Kind::NODE256:
        node256->children[byte] = child;
        ++count;
        return;
    default:
        UNREACHABLE_CODE;
    }
}

void ArtPrimaryKeyIndex::Node::removeChild(uint8_t byte) {
    switch (kind) {
    case Kind::NODE4:
    case Kind::NODE16: {
        for (auto i = 0u; i < count; ++i) {
            if (smallChildren.keys[i] != byte) {
                continue;
            }
            for (auto j = i + 1; j < count; ++j) {
                smallChildren.keys[j - 1] = smallChildren.keys[j];
                smallChildren.children[j - 1] = smallChildren.children[j];
            }
            smallChildren.children[count - 1] = nullptr;
            --count;
            return;
        }
        return;
    }
    case Kind::NODE48: {
        const auto removedPos = node48->childIndex[byte];
        if (removedPos == EMPTY_MARKER) {
            return;
        }
        const auto lastPos = count - 1;
        node48->childIndex[byte] = EMPTY_MARKER;
        if (removedPos != lastPos) {
            for (auto i = 0u; i < node48->childIndex.size(); ++i) {
                if (node48->childIndex[i] == lastPos) {
                    node48->childIndex[i] = removedPos;
                    break;
                }
            }
            node48->children[removedPos] = node48->children[lastPos];
        }
        node48->children[lastPos] = nullptr;
        --count;
        return;
    }
    case Kind::NODE256:
        if (node256->children[byte]) {
            node256->children[byte] = nullptr;
            --count;
        }
        return;
    default:
        UNREACHABLE_CODE;
    }
}

ArtKey ArtKey::encode(ValueVector* vector, uint64_t vectorPos) {
    if (vector->isNull(vectorPos)) {
        return ArtKey{};
    }
    std::vector<uint8_t> bytes;
    TypeUtils::visit(vector->dataType.getPhysicalType(), [&]<typename T>(T) {
        if constexpr (std::same_as<T, string_t>) {
            appendString(bytes, vector->getValue<string_t>(vectorPos).getAsStringView());
        } else if constexpr (std::same_as<T, int128_t>) {
            const auto value = vector->getValue<T>(vectorPos);
            appendInt128(bytes, value.high, value.low);
        } else if constexpr (std::same_as<T, uint128_t>) {
            const auto value = vector->getValue<T>(vectorPos);
            appendUInt128(bytes, value.high, value.low);
        } else if constexpr (std::same_as<T, bool>) {
            bytes.push_back(vector->getValue<T>(vectorPos) ? 1 : 0);
        } else if constexpr (std::integral<T>) {
            appendIntegral(bytes, vector->getValue<T>(vectorPos));
        } else if constexpr (std::floating_point<T>) {
            appendFloat(bytes, vector->getValue<T>(vectorPos));
        } else {
            UNREACHABLE_CODE;
        }
    });
    return ArtKey{std::move(bytes)};
}

namespace {

void appendExactNestedValue(std::vector<uint8_t>& out, const Value& value);

void appendExactNestedChildren(std::vector<uint8_t>& out, const Value& value) {
    const auto count = static_cast<uint64_t>(value.getChildrenSize());
    appendBigEndian(out, count);
    for (auto i = 0u; i < count; ++i) {
        const auto* child = value.getChildValue(i);
        if (child == nullptr || child->isNull()) {
            out.push_back(0);
            continue;
        }
        out.push_back(1);
        appendExactNestedValue(out, *child);
    }
}

void appendExactNestedValue(std::vector<uint8_t>& out, const Value& value) {
    const auto& type = value.getDataType();
    appendBigEndian(out, static_cast<uint16_t>(type.getLogicalTypeID()));
    if (value.isNull()) {
        out.push_back(0);
        return;
    }
    out.push_back(1);
    switch (type.getPhysicalType()) {
    case PhysicalTypeID::BOOL: {
        out.push_back(value.val.booleanVal ? 1 : 0);
    } break;
    case PhysicalTypeID::INT8: {
        appendIntegral(out, value.val.int8Val);
    } break;
    case PhysicalTypeID::INT16: {
        appendIntegral(out, value.val.int16Val);
    } break;
    case PhysicalTypeID::INT32: {
        appendIntegral(out, value.val.int32Val);
    } break;
    case PhysicalTypeID::INT64: {
        appendIntegral(out, value.val.int64Val);
    } break;
    case PhysicalTypeID::INT128: {
        appendInt128(out, value.val.int128Val.high, value.val.int128Val.low);
    } break;
    case PhysicalTypeID::UINT8: {
        appendIntegral(out, value.val.uint8Val);
    } break;
    case PhysicalTypeID::UINT16: {
        appendIntegral(out, value.val.uint16Val);
    } break;
    case PhysicalTypeID::UINT32: {
        appendIntegral(out, value.val.uint32Val);
    } break;
    case PhysicalTypeID::UINT64: {
        appendIntegral(out, value.val.uint64Val);
    } break;
    case PhysicalTypeID::UINT128: {
        appendUInt128(out, value.val.uint128Val.high, value.val.uint128Val.low);
    } break;
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::ALP_EXCEPTION_FLOAT: {
        auto v = value.val.floatVal;
        if (v == 0) {
            v = 0.0f;
        }
        appendFloat(out, v);
    } break;
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::ALP_EXCEPTION_DOUBLE: {
        auto v = value.val.doubleVal;
        if (v == 0) {
            v = 0.0;
        }
        appendFloat(out, v);
    } break;
    case PhysicalTypeID::INTERVAL: {
        const auto& iv = value.val.intervalVal;
        const int128_t total = int128_t(iv.months) * int128_t(Interval::MICROS_PER_MONTH) +
                               int128_t(iv.days) * int128_t(Interval::MICROS_PER_DAY) +
                               int128_t(iv.micros);
        appendInt128(out, total.high, total.low);
    } break;
    case PhysicalTypeID::INTERNAL_ID: {
        const auto& id = value.val.internalIDVal;
        appendBigEndian(out, id.tableID);
        appendBigEndian(out, id.offset);
    } break;
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON: {
        appendString(out, value.strVal);
    } break;
    case PhysicalTypeID::LIST:
    case PhysicalTypeID::ARRAY: {
        appendExactNestedChildren(out, value);
    } break;
    case PhysicalTypeID::STRUCT: {
        const auto& fields = StructType::getFields(type);
        appendBigEndian(out, static_cast<uint64_t>(fields.size()));
        for (const auto& field : fields) {
            appendString(out, field.getName());
        }
        appendExactNestedChildren(out, value);
    } break;
    default: {
        appendString(out, value.toString());
    } break;
    }
}

} // namespace

void ArtKey::appendNodeIDKeyPart(std::vector<uint8_t>& out, nodeID_t nodeID) {
    appendBigEndian(out, nodeID.tableID);
    appendBigEndian(out, nodeID.offset);
}

bool ArtKey::appendExactKeyPart(std::vector<uint8_t>& out, const ValueVector* vector,
    uint64_t vectorPos) {
    if (vector == nullptr || vector->isNull(vectorPos)) {
        return false;
    }
    switch (vector->dataType.getPhysicalType()) {
    case PhysicalTypeID::BOOL: {
        out.push_back(vector->getValue<bool>(vectorPos) ? 1 : 0);
        return true;
    }
    case PhysicalTypeID::INT8: {
        appendIntegral(out, vector->getValue<int8_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::INT16: {
        appendIntegral(out, vector->getValue<int16_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::INT32: {
        appendIntegral(out, vector->getValue<int32_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::INT64: {
        appendIntegral(out, vector->getValue<int64_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::INT128: {
        const auto v = vector->getValue<int128_t>(vectorPos);
        appendInt128(out, v.high, v.low);
        return true;
    }
    case PhysicalTypeID::UINT8: {
        appendIntegral(out, vector->getValue<uint8_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::UINT16: {
        appendIntegral(out, vector->getValue<uint16_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::UINT32: {
        appendIntegral(out, vector->getValue<uint32_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::UINT64: {
        appendIntegral(out, vector->getValue<uint64_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::UINT128: {
        const auto v = vector->getValue<uint128_t>(vectorPos);
        appendUInt128(out, v.high, v.low);
        return true;
    }
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::ALP_EXCEPTION_FLOAT: {
        auto v = vector->getValue<float>(vectorPos);
        if (v == 0) {
            v = 0.0f;
        }
        appendFloat(out, v);
        return true;
    }
    case PhysicalTypeID::DOUBLE:
    case PhysicalTypeID::ALP_EXCEPTION_DOUBLE: {
        auto v = vector->getValue<double>(vectorPos);
        if (v == 0) {
            v = 0.0;
        }
        appendFloat(out, v);
        return true;
    }
    case PhysicalTypeID::INTERVAL: {
        const auto iv = vector->getValue<interval_t>(vectorPos);
        const int128_t total = int128_t(iv.months) * int128_t(Interval::MICROS_PER_MONTH) +
                               int128_t(iv.days) * int128_t(Interval::MICROS_PER_DAY) +
                               int128_t(iv.micros);
        appendInt128(out, total.high, total.low);
        return true;
    }
    case PhysicalTypeID::INTERNAL_ID: {
        appendNodeIDKeyPart(out, vector->getValue<nodeID_t>(vectorPos));
        return true;
    }
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::JSON: {
        appendString(out, vector->getValue<string_t>(vectorPos).getAsStringView());
        return true;
    }
    default: {
        auto val = vector->getAsValue(vectorPos);
        appendExactNestedValue(out, *val);
        return true;
    }
    }
}

std::optional<std::vector<uint8_t>> ArtKey::encodeCompositeSelected(
    const std::vector<ValueVector*>& vectors) {
    if (vectors.empty()) {
        return std::nullopt;
    }
    std::vector<uint8_t> out;
    out.reserve(vectors.size() * 8);
    for (auto* vec : vectors) {
        if (vec == nullptr) {
            return std::nullopt;
        }
        DASSERT(vec->state->getSelVector().getSelSize() == 1);
        const auto pos = vec->state->getSelVector()[0];
        if (!appendExactKeyPart(out, vec, pos)) {
            return std::nullopt;
        }
    }
    return out;
}

ArtKey ArtKey::encodeOtherZero(ValueVector* vector, uint64_t vectorPos) {
    ArtKey otherZero;
    if (!vector->isNull(vectorPos)) {
        TypeUtils::visit(vector->dataType.getPhysicalType(), [&]<typename T>(T) {
            if constexpr (std::floating_point<T>) {
                setOtherZeroKey(vector->getValue<T>(vectorPos), otherZero);
            }
        });
    }
    return otherZero;
}

ArtKey ArtKey::encodeBound(ValueVector* vector, uint64_t vectorPos, bool inclusive,
    bool isLowerBound) {
    auto bound = ArtKey::encode(vector, vectorPos);
    if (!vector->isNull(vectorPos)) {
        TypeUtils::visit(vector->dataType.getPhysicalType(), [&]<typename T>(T) {
            if constexpr (std::floating_point<T>) {
                setZeroBoundKey(vector->getValue<T>(vectorPos), inclusive, isLowerBound, bound);
            }
        });
    }
    return bound;
}

std::shared_ptr<BufferWriter> ArtPrimaryKeyIndexStorageInfo::serialize() const {
    auto bufferWriter = std::make_shared<BufferWriter>();
    auto serializer = Serializer(bufferWriter);
    // A checkpoint serializes every index but only writes the trees of tables it touched, so an
    // index still holding its 0.17 entries writes them back rather than an empty page range.
    if (treePageRange.startPageIdx == INVALID_PAGE_IDX && !entries.empty()) {
        serializer.write<uint64_t>(entries.size());
        for (const auto& [key, offset] : entries) {
            serializer.write<uint64_t>(key.size());
            serializer.write(key.data(), key.size());
            serializer.write<offset_t>(offset);
        }
        return bufferWriter;
    }
    serializer.write<page_idx_t>(treePageRange.startPageIdx);
    serializer.write<page_idx_t>(treePageRange.numPages);
    serializer.write<uint64_t>(treeSize);
    return bufferWriter;
}

// 0.17 stored the index as its entries, a count followed by (key size, key, offset) triples:
// 8 bytes when empty and at least 24 otherwise. Later versions store the page range of the
// disk-backed tree in exactly TREE_INFO_SIZE bytes. The storage version does not tell the two
// apart: a checkpoint that does not rewrite the tree restamps the file but keeps the list.
static constexpr uint64_t TREE_INFO_SIZE = 2 * sizeof(page_idx_t) + sizeof(uint64_t);
static_assert(TREE_INFO_SIZE == 16, "an entry list is 8 bytes when empty and 24 or more otherwise");

[[noreturn]] static void throwInvalidEntryList() {
    throw RuntimeException("Invalid ART index storage info. The database file may be corrupted.");
}

static void requireBytes(const BufferReader& reader, uint64_t numBytes) {
    if (numBytes > reader.dataSize - reader.readSize) {
        throwInvalidEntryList();
    }
}

static std::unique_ptr<IndexStorageInfo> deserializeEntries(std::unique_ptr<BufferReader> reader) {
    const auto& buffer = *reader;
    Deserializer deSer(std::move(reader));
    requireBytes(buffer, sizeof(uint64_t));
    uint64_t numEntries = 0;
    deSer.deserializeValue(numEntries);
    // Each entry holds at least a key size and an offset.
    constexpr auto minEntrySize = sizeof(uint64_t) + sizeof(offset_t);
    if (numEntries > (buffer.dataSize - buffer.readSize) / minEntrySize) {
        throwInvalidEntryList();
    }
    std::vector<std::pair<std::vector<uint8_t>, offset_t>> entries;
    entries.reserve(numEntries);
    for (uint64_t i = 0; i < numEntries; ++i) {
        requireBytes(buffer, sizeof(uint64_t));
        uint64_t keySize = 0;
        deSer.deserializeValue(keySize);
        requireBytes(buffer, keySize);
        std::vector<uint8_t> key(keySize);
        if (keySize > 0) {
            deSer.read(key.data(), keySize);
        }
        requireBytes(buffer, sizeof(offset_t));
        offset_t offset = INVALID_OFFSET;
        deSer.deserializeValue(offset);
        entries.emplace_back(std::move(key), offset);
    }
    if (!deSer.finished()) {
        throwInvalidEntryList();
    }
    return std::make_unique<ArtPrimaryKeyIndexStorageInfo>(std::move(entries));
}

std::unique_ptr<IndexStorageInfo> ArtPrimaryKeyIndexStorageInfo::deserialize(
    std::unique_ptr<BufferReader> reader) {
    if (reader->dataSize != TREE_INFO_SIZE) {
        return deserializeEntries(std::move(reader));
    }
    Deserializer deSer(std::move(reader));
    page_idx_t startPageIdx = INVALID_PAGE_IDX;
    page_idx_t numPages = 0;
    uint64_t treeSize = 0;
    deSer.deserializeValue(startPageIdx);
    deSer.deserializeValue(numPages);
    deSer.deserializeValue(treeSize);
    return std::make_unique<ArtPrimaryKeyIndexStorageInfo>(PageRange{startPageIdx, numPages},
        treeSize);
}

ArtPrimaryKeyIndex::ArtPrimaryKeyIndex(IndexInfo indexInfo,
    std::unique_ptr<IndexStorageInfo> storageInfo)
    : Index{std::move(indexInfo), std::move(storageInfo)} {
    const auto& artStorageInfo = this->storageInfo->constCast<ArtPrimaryKeyIndexStorageInfo>();
    if (artStorageInfo.treePageRange.startPageIdx != INVALID_PAGE_IDX) {
        diskTreePageRange = artStorageInfo.treePageRange;
        diskTreeSize = artStorageInfo.treeSize;
        diskBacked = true;
        dirty = false;
        return;
    }
    loadEntries(artStorageInfo);
}

ArtPrimaryKeyIndex::~ArtPrimaryKeyIndex() {
    if (!shouldPrintDestructorStats()) {
        clear();
        return;
    }
    const auto allocatedNodes = numAllocatedNodes;
    const auto numBlocks = nodeBlocks.size();
    const auto numNode4 = numNodesByKind[0];
    const auto numNode16 = numNodesByKind[1];
    const auto numNode48 = numNodesByKind[2];
    const auto numNode256 = numNodesByKind[3];
    const auto start = std::chrono::steady_clock::now();
    clear();
    const auto end = std::chrono::steady_clock::now();
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    std::fprintf(stderr,
        "ART destructor index=%s table=%llu allocated_nodes=%llu arena_nodes=%llu blocks=%llu "
        "node4=%llu node16=%llu node48=%llu node256=%llu elapsed_ms=%lld\n",
        indexInfo.name.c_str(), static_cast<unsigned long long>(indexInfo.tableID),
        static_cast<unsigned long long>(allocatedNodes),
        static_cast<unsigned long long>(allocatedNodes - 1),
        static_cast<unsigned long long>(numBlocks), static_cast<unsigned long long>(numNode4),
        static_cast<unsigned long long>(numNode16), static_cast<unsigned long long>(numNode48),
        static_cast<unsigned long long>(numNode256), static_cast<long long>(elapsedMs));
}

void ArtPrimaryKeyIndex::clear() {
    freeNodes.clear();
    nodeBlocks.clear();
    root.offset.reset();
    root.overflowOffsets.reset();
    root.prefix.clear();
    root.kind = Node::Kind::NODE4;
    root.count = 0;
    root.smallChildren = Node::SmallChildren();
    root.node48.reset();
    root.node256.reset();
    numAllocatedNodes = 1;
    numNodesByKind = {1, 0, 0, 0};
}

ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::allocateNode() {
    if (!freeNodes.empty()) {
        auto* node = freeNodes.back();
        freeNodes.pop_back();
        ++numNodesByKind[static_cast<uint8_t>(Node::Kind::NODE4)];
        return node;
    }
    if (nodeBlocks.empty() || nodeBlocks.back().used == nodeBlocks.back().capacity) {
        const auto nextCapacity =
            nodeBlocks.empty() ?
                INITIAL_NODE_BLOCK_CAPACITY :
                std::min<uint64_t>(nodeBlocks.back().capacity * 4, NODE_BLOCK_CAPACITY);
        nodeBlocks.emplace_back(nextCapacity);
    }
    auto& block = nodeBlocks.back();
    auto* node = block.nodes + block.used++;
    new (node) Node();
    ++numAllocatedNodes;
    ++numNodesByKind[static_cast<uint8_t>(Node::Kind::NODE4)];
    return node;
}

void ArtPrimaryKeyIndex::releaseNode(Node* node) {
    DASSERT(node != nullptr && node != &root);
    --numNodesByKind[static_cast<uint8_t>(node->kind)];
    resetNodePayload(*node);
    node->prefix.shrink_to_fit();
    freeNodes.push_back(node);
}

void ArtPrimaryKeyIndex::recordKindChange(Node& node, Node::Kind newKind) {
    --numNodesByKind[static_cast<uint8_t>(node.kind)];
    node.kind = newKind;
    ++numNodesByKind[static_cast<uint8_t>(node.kind)];
}

static uint64_t matchPrefix(const std::vector<uint8_t>& prefix, const std::vector<uint8_t>& key,
    uint64_t depth) {
    auto matched = 0u;
    while (matched < prefix.size() && depth + matched < key.size() &&
           prefix[matched] == key[depth + matched]) {
        ++matched;
    }
    return matched;
}

void ArtPrimaryKeyIndex::resetNodePayload(Node& node) {
    node.offset.reset();
    node.overflowOffsets.reset();
    node.prefix.clear();
    node.kind = ArtPrimaryKeyIndex::Node::Kind::NODE4;
    node.count = 0;
    node.smallChildren = ArtPrimaryKeyIndex::Node::SmallChildren();
    node.node48.reset();
    node.node256.reset();
}

ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::findOrCreateLeaf(const std::vector<uint8_t>& key) {
    auto* node = &root;
    auto depth = 0u;
    while (true) {
        const auto prefixMatch = matchPrefix(node->prefix, key, depth);
        if (prefixMatch != node->prefix.size()) {
            const auto oldPrefix = std::move(node->prefix);
            const auto oldEdge = oldPrefix[prefixMatch];
            auto* oldChild = allocateNode();
            oldChild->offset = std::move(node->offset);
            oldChild->overflowOffsets = std::move(node->overflowOffsets);
            oldChild->prefix.assign(oldPrefix.begin() + prefixMatch + 1, oldPrefix.end());
            oldChild->kind = node->kind;
            oldChild->count = node->count;
            oldChild->smallChildren = node->smallChildren;
            oldChild->node48 = std::move(node->node48);
            oldChild->node256 = std::move(node->node256);

            resetNodePayload(*node);
            node->prefix.assign(oldPrefix.begin(), oldPrefix.begin() + prefixMatch);
            node->insertChild(*this, oldEdge, oldChild);
            depth += prefixMatch;
            if (depth == key.size()) {
                return node;
            }
            auto* newChild = allocateNode();
            newChild->prefix.assign(key.begin() + depth + 1, key.end());
            node->insertChild(*this, key[depth], newChild);
            return newChild;
        }
        depth += node->prefix.size();
        if (depth == key.size()) {
            return node;
        }
        const auto edge = key[depth++];
        if (auto* child = node->getChild(edge)) {
            node = child;
            continue;
        }
        auto* child = allocateNode();
        child->prefix.assign(key.begin() + depth, key.end());
        node->insertChild(*this, edge, child);
        return child;
    }
}

std::unique_ptr<Index::InsertState> ArtPrimaryKeyIndex::initInsertState(main::ClientContext*,
    visible_func isVisible) {
    return std::make_unique<InsertState>(std::move(isVisible));
}

void ArtPrimaryKeyIndex::validateIndexInfo(const IndexInfo& indexInfo) {
    if (!indexInfo.isBuiltin) {
        throw RuntimeException("ART indexes currently support only built-in indexes.");
    }
    if (indexInfo.indexType == UNIQUE_INDEX_TYPE_NAME) {
        return;
    }
    if (indexInfo.columnIDs.size() != 1 || indexInfo.keyDataTypes.size() != 1) {
        throw RuntimeException("ART indexes currently support exactly one property.");
    }
    switch (indexInfo.keyDataTypes[0]) {
    case PhysicalTypeID::UINT8:
    case PhysicalTypeID::UINT16:
    case PhysicalTypeID::UINT32:
    case PhysicalTypeID::UINT64:
    case PhysicalTypeID::INT8:
    case PhysicalTypeID::INT16:
    case PhysicalTypeID::INT32:
    case PhysicalTypeID::INT64:
    case PhysicalTypeID::INT128:
    case PhysicalTypeID::UINT128:
    case PhysicalTypeID::STRING:
    case PhysicalTypeID::FLOAT:
    case PhysicalTypeID::DOUBLE:
        return;
    default:
        throw RuntimeException("ART indexes do not support this primary-key type.");
    }
}

std::unique_ptr<ArtPrimaryKeyIndex> ArtPrimaryKeyIndex::createNewIndex(IndexInfo indexInfo) {
    validateIndexInfo(indexInfo);
    return std::make_unique<ArtPrimaryKeyIndex>(std::move(indexInfo),
        std::make_unique<ArtPrimaryKeyIndexStorageInfo>());
}

std::unique_ptr<ArtPrimaryKeyIndex> ArtPrimaryKeyIndex::createUniqueConstraintIndex(
    std::string name, table_id_t tableID) {
    IndexInfo indexInfo{std::move(name), UNIQUE_INDEX_TYPE_NAME, tableID, {}, {},
        false /* isPrimary */, true /* isBuiltin */};
    return createNewIndex(std::move(indexInfo));
}

bool ArtPrimaryKeyIndex::insertInternal(const ArtKey& key, offset_t offset,
    visible_func isVisible) {
    DASSERT(!key.empty());
    auto* node = findOrCreateLeaf(key.getBytes());
    if (node->offset.has_value() && isVisible(node->offset.value())) {
        return false;
    }
    if (node->overflowOffsets) {
        for (const auto existingOffset : *node->overflowOffsets) {
            if (isVisible(existingOffset)) {
                return false;
            }
        }
    }
    if (!node->offset.has_value()) {
        node->offset = offset;
        return true;
    }
    if (node->offset.value() == offset) {
        return true;
    }
    // Retain older (deleted) offsets alongside the new offset so concurrent snapshot readers
    // continue to see the row version visible to their snapshot.
    mayHaveDeadEntries = true;
    if (!node->overflowOffsets) {
        node->overflowOffsets = std::make_unique<std::vector<offset_t>>();
    }
    if (std::find(node->overflowOffsets->begin(), node->overflowOffsets->end(), offset) ==
        node->overflowOffsets->end()) {
        node->overflowOffsets->push_back(offset);
    }
    return true;
}

void ArtPrimaryKeyIndex::insertSecondaryInternal(const ArtKey& key, offset_t offset) {
    DASSERT(!key.empty());
    auto* node = findOrCreateLeaf(key.getBytes());
    if (!node->offset.has_value()) {
        node->offset = offset;
        return;
    }
    if (node->offset.value() == offset) {
        return;
    }
    if (!node->overflowOffsets) {
        node->overflowOffsets = std::make_unique<std::vector<offset_t>>();
    }
    if (std::find(node->overflowOffsets->begin(), node->overflowOffsets->end(), offset) ==
        node->overflowOffsets->end()) {
        node->overflowOffsets->push_back(offset);
    }
}

bool ArtPrimaryKeyIndex::lookup(const ArtKey& key, offset_t& result,
    const visible_func& isVisible) const {
    const auto* node = findLeaf(key);
    if (node == nullptr) {
        return false;
    }
    if (node->offset.has_value() && isVisible(node->offset.value())) {
        result = node->offset.value();
        return true;
    }
    if (node->overflowOffsets) {
        for (const auto offset : *node->overflowOffsets) {
            if (isVisible(offset)) {
                result = offset;
                return true;
            }
        }
    }
    return false;
}

// Descends the serialized tree to the node stored under the key and returns its number of offsets,
// leaving the reader at the first of them, or nullopt if the key is absent. An empty key is not
// looked up.
static std::optional<uint64_t> seekDiskLeaf(ArtPageRangeReader& reader,
    const std::vector<uint8_t>& bytes) {
    if (bytes.empty()) {
        return std::nullopt;
    }
    auto depth = 0u;
    while (true) {
        const auto [prefix, numOffsets] = readArtDiskNodePrefix(reader);
        const auto prefixMatch = matchPrefix(prefix, bytes, depth);
        if (prefixMatch != prefix.size()) {
            return std::nullopt;
        }
        depth += prefix.size();
        if (depth == bytes.size()) {
            return numOffsets;
        }
        for (uint64_t i = 0; i < numOffsets; ++i) {
            readArtVarUint(reader);
        }
        const auto numChildren = readArtVarUint(reader);
        const auto edge = bytes[depth++];
        auto found = false;
        for (uint64_t i = 0; i < numChildren; ++i) {
            uint8_t byte = 0;
            reader.read(&byte, 1);
            uint64_t childSize = 0;
            reader.read(reinterpret_cast<uint8_t*>(&childSize), sizeof(childSize));
            if (byte == edge) {
                found = true;
                break;
            }
            reader.skip(childSize);
        }
        if (!found) {
            return std::nullopt;
        }
    }
}

// The offsets stored under the key in the serialized tree, or nullopt if the key is absent.
static std::optional<std::vector<offset_t>> findDiskOffsets(ArtPageRangeReader& reader,
    const std::vector<uint8_t>& bytes) {
    const auto numOffsets = seekDiskLeaf(reader, bytes);
    if (!numOffsets.has_value()) {
        return std::nullopt;
    }
    std::vector<offset_t> offsets;
    offsets.reserve(*numOffsets);
    for (uint64_t i = 0; i < *numOffsets; ++i) {
        offsets.push_back(readArtVarUint(reader));
    }
    return offsets;
}

bool ArtPrimaryKeyIndex::lookupPrimaryKey(const transaction::Transaction* transaction,
    ValueVector* keyVector, uint64_t vectorPos, offset_t& result, visible_func isVisible) {
    std::lock_guard lck{mutex};
    // WAL replay re-applies inserts that were accepted when committed; a WAL written before zeros
    // were checked against each other may hold both.
    const auto isReplay = transaction != nullptr && transaction->isRecovery();
    const auto otherKey = isReplay ? ArtKey{} : ArtKey::encodeOtherZero(keyVector, vectorPos);
    auto lookupKey = [&](const ArtKey& key) {
        if (!diskBacked) {
            return lookup(key, result, isVisible);
        }
        if (key.empty()) {
            return false;
        }
        DASSERT(diskFileHandle != nullptr);
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        if (const auto offsets = findDiskOffsets(reader, key.getBytes())) {
            for (const auto offset : *offsets) {
                if (isVisible(offset)) {
                    result = offset;
                    return true;
                }
            }
        }
        return false;
    };
    return lookupKey(ArtKey::encode(keyVector, vectorPos)) ||
           (!otherKey.empty() && lookupKey(otherKey));
}

const ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::findLeafBytes(
    const std::vector<uint8_t>& bytes) const {
    if (bytes.empty()) {
        return nullptr;
    }
    const auto* node = &root;
    auto depth = 0u;
    while (true) {
        const auto prefixMatch = matchPrefix(node->prefix, bytes, depth);
        if (prefixMatch != node->prefix.size()) {
            return nullptr;
        }
        depth += node->prefix.size();
        if (depth == bytes.size()) {
            return node;
        }
        const auto* child = node->getChild(bytes[depth++]);
        if (child == nullptr) {
            return nullptr;
        }
        node = child;
    }
}

const ArtPrimaryKeyIndex::Node* ArtPrimaryKeyIndex::findLeaf(const ArtKey& key) const {
    return findLeafBytes(key.getBytes());
}

void ArtPrimaryKeyIndex::appendVisibleOffsets(const Node& node, std::vector<offset_t>& results,
    const visible_func& isVisible) const {
    if (node.offset.has_value() && isVisible(node.offset.value())) {
        results.push_back(node.offset.value());
    }
    if (!node.overflowOffsets) {
        return;
    }
    for (const auto offset : *node.overflowOffsets) {
        if (isVisible(offset)) {
            results.push_back(offset);
        }
    }
}

bool ArtPrimaryKeyIndex::eraseOffsetFromLeaf(Node& node, offset_t offset) {
    if (node.offset.has_value() && node.offset.value() == offset) {
        if (node.overflowOffsets && !node.overflowOffsets->empty()) {
            node.offset = node.overflowOffsets->back();
            node.overflowOffsets->pop_back();
            if (node.overflowOffsets->empty()) {
                node.overflowOffsets.reset();
            }
            return true;
        }
        node.offset.reset();
        return true;
    }
    if (!node.overflowOffsets) {
        return false;
    }
    auto it = std::find(node.overflowOffsets->begin(), node.overflowOffsets->end(), offset);
    const auto found = it != node.overflowOffsets->end();
    if (found) {
        node.overflowOffsets->erase(it);
    }
    if (node.overflowOffsets->empty()) {
        node.overflowOffsets.reset();
    }
    return found;
}

bool ArtPrimaryKeyIndex::eraseInternal(Node& node, const std::vector<uint8_t>& key, uint64_t depth,
    bool& erased) {
    const auto prefixMatch = matchPrefix(node.prefix, key, depth);
    if (prefixMatch != node.prefix.size()) {
        return false;
    }
    depth += node.prefix.size();
    if (depth == key.size()) {
        erased = node.hasOffsets();
        node.offset.reset();
        node.overflowOffsets.reset();
        return node.empty();
    }
    const auto byte = key[depth];
    auto* child = node.getChild(byte);
    if (child == nullptr) {
        return false;
    }
    if (eraseInternal(*child, key, depth + 1, erased)) {
        node.removeChild(byte);
        releaseNode(child);
    }
    return node.empty();
}

void ArtPrimaryKeyIndex::erase(const ArtKey& key) {
    if (!key.empty()) {
        bool erased = false;
        if (eraseInternal(root, key.getBytes(), 0, erased)) {
            resetNodePayload(root);
            root.prefix.shrink_to_fit();
        }
    }
}

bool ArtPrimaryKeyIndex::containsKey(const std::vector<uint8_t>& key) const {
    if (key.empty()) {
        return false;
    }
    std::lock_guard lck{mutex};
    if (diskBacked) {
        if (!hasDiskTree()) {
            return false;
        }
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        const auto offsets = findDiskOffsets(reader, key);
        return offsets.has_value() && !offsets->empty();
    }
    const auto* node = findLeafBytes(key);
    return node != nullptr && node->hasOffsets();
}

bool ArtPrimaryKeyIndex::insertUniqueKey(const std::vector<uint8_t>& key) {
    DASSERT(!key.empty());
    std::lock_guard lck{mutex};
    materializeDiskTree();
    auto* node = findOrCreateLeaf(key);
    if (node->hasOffsets()) {
        return false;
    }
    node->offset = 0;
    dirty = true;
    return true;
}

bool ArtPrimaryKeyIndex::eraseUniqueKey(const std::vector<uint8_t>& key) {
    if (key.empty()) {
        return false;
    }
    std::lock_guard lck{mutex};
    materializeDiskTree();
    bool erased = false;
    if (eraseInternal(root, key, 0, erased)) {
        resetNodePayload(root);
        root.prefix.shrink_to_fit();
    }
    if (erased) {
        dirty = true;
    }
    return erased;
}

bool ArtPrimaryKeyIndex::isEmpty() const {
    std::lock_guard lck{mutex};
    if (diskBacked) {
        if (!hasDiskTree()) {
            return true;
        }
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        const auto header = readArtDiskNodeHeader(reader);
        return header.offsets.empty() && header.numChildren == 0;
    }
    return root.empty();
}

void ArtPrimaryKeyIndex::collectAllKeys(const Node& node, std::vector<uint8_t>& key,
    const std::function<void(const std::vector<uint8_t>&)>& callback) const {
    const auto prevSize = key.size();
    key.insert(key.end(), node.prefix.begin(), node.prefix.end());
    if (node.hasOffsets()) {
        callback(key);
    }
    switch (node.kind) {
    case Node::Kind::NODE4:
    case Node::Kind::NODE16: {
        for (auto i = 0u; i < node.count; ++i) {
            key.push_back(node.smallChildren.keys[i]);
            collectAllKeys(*node.smallChildren.children[i], key, callback);
            key.pop_back();
        }
        break;
    }
    case Node::Kind::NODE48: {
        for (auto byte = 0u; byte < node.node48->childIndex.size(); ++byte) {
            const auto pos = node.node48->childIndex[byte];
            if (pos == Node::EMPTY_MARKER) {
                continue;
            }
            key.push_back(static_cast<uint8_t>(byte));
            collectAllKeys(*node.node48->children[pos], key, callback);
            key.pop_back();
        }
        break;
    }
    case Node::Kind::NODE256: {
        for (auto byte = 0u; byte < node.node256->children.size(); ++byte) {
            if (!node.node256->children[byte]) {
                continue;
            }
            key.push_back(static_cast<uint8_t>(byte));
            collectAllKeys(*node.node256->children[byte], key, callback);
            key.pop_back();
        }
        break;
    }
    default:
        UNREACHABLE_CODE;
    }
    key.resize(prevSize);
}

void ArtPrimaryKeyIndex::forEachKey(
    const std::function<void(const std::vector<uint8_t>&)>& callback) const {
    std::lock_guard lck{mutex};
    if (diskBacked) {
        const_cast<ArtPrimaryKeyIndex*>(this)->materializeDiskTree();
    }
    std::vector<uint8_t> key;
    collectAllKeys(root, key, callback);
}

void ArtPrimaryKeyIndex::stealTreeFrom(ArtPrimaryKeyIndex& other) {
    if (this == &other) {
        return;
    }
    std::scoped_lock lck{mutex, other.mutex};
    materializeDiskTree();
    other.materializeDiskTree();
    clear();
    root = std::move(other.root);
    nodeBlocks = std::move(other.nodeBlocks);
    freeNodes = std::move(other.freeNodes);
    numAllocatedNodes = other.numAllocatedNodes;
    numNodesByKind = other.numNodesByKind;
    other.root = Node{};
    other.nodeBlocks.clear();
    other.freeNodes.clear();
    other.numAllocatedNodes = 1;
    other.numNodesByKind = {1, 0, 0, 0};
    dirty = true;
}

bool ArtPrimaryKeyIndex::isDirty() const {
    std::lock_guard lck{mutex};
    return dirty;
}

void ArtPrimaryKeyIndex::markDirty() {
    std::lock_guard lck{mutex};
    dirty = true;
}

void ArtPrimaryKeyIndex::clearDirty() {
    std::lock_guard lck{mutex};
    dirty = false;
}

void ArtPrimaryKeyIndex::ensureMaterialized() {
    std::lock_guard lck{mutex};
    materializeDiskTree();
}

uint64_t ArtPrimaryKeyIndex::getCommitVersion() const {
    std::lock_guard lck{mutex};
    return commitVersion;
}

void ArtPrimaryKeyIndex::bumpCommitVersion() {
    std::lock_guard lck{mutex};
    ++commitVersion;
}

uint64_t ArtPrimaryKeyIndex::getAllocatedNodeCount() const {
    std::lock_guard lck{mutex};
    return numAllocatedNodes;
}

template<typename F>
void ArtPrimaryKeyIndex::pruneChildren(Node& node, F&& visit) {
    switch (node.kind) {
    case Node::Kind::NODE4:
    case Node::Kind::NODE16: {
        for (auto i = 0u; i < node.count;) {
            auto* child = node.smallChildren.children[i];
            if (visit(node.smallChildren.keys[i], *child)) {
                node.removeChild(node.smallChildren.keys[i]);
                releaseNode(child);
                continue;
            }
            ++i;
        }
        break;
    }
    case Node::Kind::NODE48:
        for (auto byte = 0u; byte < node.node48->childIndex.size(); ++byte) {
            const auto pos = node.node48->childIndex[byte];
            if (pos == Node::EMPTY_MARKER) {
                continue;
            }
            auto* child = node.node48->children[pos];
            if (visit(static_cast<uint8_t>(byte), *child)) {
                node.removeChild(static_cast<uint8_t>(byte));
                releaseNode(child);
            }
        }
        break;
    case Node::Kind::NODE256:
        for (auto byte = 0u; byte < node.node256->children.size(); ++byte) {
            auto* child = node.node256->children[byte];
            if (!child) {
                continue;
            }
            if (visit(static_cast<uint8_t>(byte), *child)) {
                node.removeChild(static_cast<uint8_t>(byte));
                releaseNode(child);
            }
        }
        break;
    default:
        UNREACHABLE_CODE;
    }
}

bool ArtPrimaryKeyIndex::eraseOffsetUnderKey(Node& node, const std::vector<uint8_t>& key,
    uint64_t depth, offset_t offset) {
    if (matchPrefix(node.prefix, key, depth) != node.prefix.size()) {
        return false;
    }
    depth += node.prefix.size();
    if (depth == key.size()) {
        eraseOffsetFromLeaf(node, offset);
        return node.empty();
    }
    auto* child = node.getChild(key[depth]);
    if (child == nullptr) {
        return false;
    }
    if (eraseOffsetUnderKey(*child, key, depth + 1, offset)) {
        node.removeChild(key[depth]);
        releaseNode(child);
    }
    return node.empty();
}

bool ArtPrimaryKeyIndex::pruneEntriesInternal(Node& node, std::vector<uint8_t>& key,
    const std::function<bool(const std::vector<uint8_t>&, offset_t)>& keepEntry, bool& prunedAny) {
    const auto prevSize = key.size();
    key.insert(key.end(), node.prefix.begin(), node.prefix.end());
    if (node.hasOffsets()) {
        if (node.overflowOffsets) {
            const auto beforeSize = node.overflowOffsets->size();
            std::erase_if(*node.overflowOffsets,
                [&](offset_t offset) { return !keepEntry(key, offset); });
            if (node.overflowOffsets->size() != beforeSize) {
                prunedAny = true;
            }
        }
        if (node.offset.has_value() && !keepEntry(key, node.offset.value())) {
            node.offset.reset();
            prunedAny = true;
        }
        if (!node.offset.has_value() && node.overflowOffsets && !node.overflowOffsets->empty()) {
            node.offset = node.overflowOffsets->back();
            node.overflowOffsets->pop_back();
        }
        if (node.overflowOffsets && node.overflowOffsets->empty()) {
            node.overflowOffsets.reset();
        }
    }
    pruneChildren(node, [&](uint8_t byte, Node& child) {
        key.push_back(byte);
        const auto empty = pruneEntriesInternal(child, key, keepEntry, prunedAny);
        key.pop_back();
        return empty;
    });
    key.resize(prevSize);
    return node.empty();
}

bool ArtPrimaryKeyIndex::pruneEntries(
    const std::function<bool(const std::vector<uint8_t>&, offset_t)>& keepEntry,
    bool clearDeadFlag) {
    std::lock_guard lck{mutex};
    if (!mayHaveDeadEntries) {
        return false;
    }
    materializeDiskTree();
    std::vector<uint8_t> key;
    bool prunedAny = false;
    if (pruneEntriesInternal(root, key, keepEntry, prunedAny)) {
        resetNodePayload(root);
        root.prefix.shrink_to_fit();
    }
    if (prunedAny) {
        dirty = true;
    }
    if (clearDeadFlag) {
        mayHaveDeadEntries = false;
    }
    return prunedAny;
}

bool ArtPrimaryKeyIndex::hasPotentialDeadEntries() const {
    std::lock_guard lck{mutex};
    return mayHaveDeadEntries;
}

void ArtPrimaryKeyIndex::markMayHaveDeadEntries() {
    std::lock_guard lck{mutex};
    mayHaveDeadEntries = true;
}

void ArtPrimaryKeyIndex::clearMayHaveDeadEntries() {
    std::lock_guard lck{mutex};
    mayHaveDeadEntries = false;
}

void ArtPrimaryKeyIndex::commitInsert(transaction::Transaction* transaction,
    const ValueVector& nodeIDVector, const std::vector<ValueVector*>& indexVectors,
    Index::InsertState& insertState) {
    DASSERT(indexVectors.size() == 1);
    std::lock_guard lck{mutex};
    materializeDiskTree();
    dirty = true;
    auto& keyVector = *indexVectors[0];
    const auto& artInsertState = insertState.cast<InsertState>();
    const auto isReplay = transaction != nullptr && transaction->isRecovery();
    for (auto i = 0u; i < nodeIDVector.state->getSelSize(); i++) {
        const auto nodeIDPos = nodeIDVector.state->getSelVector()[i];
        const auto offset = nodeIDVector.readNodeOffset(nodeIDPos);
        const auto keyPos = keyVector.state->getSelVector()[i];
        if (keyVector.isNull(keyPos) && indexInfo.isPrimary) {
            throw RuntimeException(ExceptionMessage::nullPKException());
        }
        const auto key = ArtKey::encode(&keyVector, keyPos);
        if (key.empty()) {
            continue;
        }
        if (!indexInfo.isPrimary) {
            insertSecondaryInternal(key, offset);
            continue;
        }
        // A FLOAT or DOUBLE zero also clashes with the other zero (see setOtherZeroKey), except in
        // WAL replay (see lookupPrimaryKey).
        const auto otherKey = isReplay ? ArtKey{} : ArtKey::encodeOtherZero(&keyVector, keyPos);
        offset_t existingOffset = INVALID_OFFSET;
        if ((!otherKey.empty() && lookup(otherKey, existingOffset, artInsertState.isVisible)) ||
            !insertInternal(key, offset, artInsertState.isVisible)) {
            throw RuntimeException(
                ExceptionMessage::duplicatePKException(keyVector.getAsValue(keyPos)->toString()));
        }
    }
}

std::unique_ptr<Index::UpdateState> ArtPrimaryKeyIndex::initUpdateState(main::ClientContext*,
    column_id_t, visible_func) {
    return std::make_unique<UpdateState>();
}

void ArtPrimaryKeyIndex::update(transaction::Transaction*, const ValueVector& nodeIDVector,
    ValueVector& propertyVector, UpdateState&) {
    if (indexInfo.isPrimary) {
        UNREACHABLE_CODE;
    }
    std::lock_guard lck{mutex};
    materializeDiskTree();
    dirty = true;
    // Append-only MVCC: keep the previous (oldKey, offset) entry so concurrent snapshot readers
    // still find the row under its old key; residual value checks filter superseded entries and
    // checkpoint prunes entries past the retention horizon.
    mayHaveDeadEntries = true;
    for (auto i = 0u; i < nodeIDVector.state->getSelSize(); i++) {
        const auto nodeIDPos = nodeIDVector.state->getSelVector()[i];
        const auto offset = nodeIDVector.readNodeOffset(nodeIDPos);
        const auto keyPos = propertyVector.state->getSelVector()[i];
        const auto key = ArtKey::encode(&propertyVector, keyPos);
        if (!key.empty()) {
            insertSecondaryInternal(key, offset);
        }
    }
}

void ArtPrimaryKeyIndex::delete_(transaction::Transaction*, const ValueVector&, DeleteState&) {
    // Append-only MVCC: do not erase entries in place. Visibility checks hide deleted rows from
    // newer transactions while preserving snapshot isolation for older readers; checkpoint prunes
    // dead entries past the retention horizon.
    std::lock_guard lck{mutex};
    mayHaveDeadEntries = true;
}

bool ArtPrimaryKeyIndex::lookupAll(const transaction::Transaction*, ValueVector* keyVector,
    uint64_t vectorPos, std::vector<offset_t>& results, visible_func isVisible) {
    std::lock_guard lck{mutex};
    const auto otherKey = ArtKey::encodeOtherZero(keyVector, vectorPos);
    auto appendKeyOffsets = [&](const ArtKey& key) {
        if (key.empty()) {
            return;
        }
        if (!diskBacked) {
            if (const auto* node = findLeaf(key)) {
                appendVisibleOffsets(*node, results, isVisible);
            }
            return;
        }
        DASSERT(diskFileHandle != nullptr);
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        if (const auto offsets = findDiskOffsets(reader, key.getBytes())) {
            for (const auto offset : *offsets) {
                if (isVisible(offset)) {
                    results.push_back(offset);
                }
            }
        }
    };
    appendKeyOffsets(ArtKey::encode(keyVector, vectorPos));
    appendKeyOffsets(otherKey);
    if (!otherKey.empty() && results.size() > 1) {
        std::sort(results.begin(), results.end());
        results.erase(std::unique(results.begin(), results.end()), results.end());
    }
    return !results.empty();
}

bool ArtPrimaryKeyIndex::hasDiskTree() const {
    if (diskTreeSize == 0) {
        return false;
    }
    DASSERT(diskFileHandle != nullptr);
    return diskFileHandle != nullptr;
}

uint64_t ArtPrimaryKeyIndex::countKey(ValueVector* keyVector, uint64_t vectorPos) {
    std::lock_guard lck{mutex};
    auto countKeyEntries = [&](const ArtKey& key) -> uint64_t {
        if (key.empty()) {
            return 0;
        }
        if (diskBacked) {
            if (!hasDiskTree()) {
                return 0;
            }
            ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
            return seekDiskLeaf(reader, key.getBytes()).value_or(0);
        }
        const auto* node = findLeaf(key);
        if (node == nullptr) {
            return 0;
        }
        return (node->offset.has_value() ? 1 : 0) +
               (node->overflowOffsets ? node->overflowOffsets->size() : 0);
    };
    return countKeyEntries(ArtKey::encode(keyVector, vectorPos)) +
           countKeyEntries(ArtKey::encodeOtherZero(keyVector, vectorPos));
}

static int compareKeys(const std::vector<uint8_t>& left, const std::vector<uint8_t>& right) {
    const auto cmpSize = std::min(left.size(), right.size());
    for (auto i = 0u; i < cmpSize; ++i) {
        if (left[i] < right[i]) {
            return -1;
        }
        if (left[i] > right[i]) {
            return 1;
        }
    }
    if (left.size() == right.size()) {
        return 0;
    }
    return left.size() < right.size() ? -1 : 1;
}

static bool satisfiesLowerBound(const std::vector<uint8_t>& key, const ArtKey* lowerBound,
    bool lowerInclusive) {
    if (lowerBound == nullptr) {
        return true;
    }
    const auto cmp = compareKeys(key, lowerBound->getBytes());
    return lowerInclusive ? cmp >= 0 : cmp > 0;
}

static bool satisfiesUpperBound(const std::vector<uint8_t>& key, const ArtKey* upperBound,
    bool upperInclusive) {
    if (upperBound == nullptr) {
        return true;
    }
    const auto cmp = compareKeys(key, upperBound->getBytes());
    return upperInclusive ? cmp <= 0 : cmp < 0;
}

// Compares only the length the path shares with the bound: compareKeys ranks a shorter path below
// the bound even when its subtree holds larger keys.
static bool mayReachLowerBound(const std::vector<uint8_t>& path, const ArtKey* lowerBound) {
    if (lowerBound == nullptr) {
        return true;
    }
    const auto& bound = lowerBound->getBytes();
    const auto length = std::min(path.size(), bound.size());
    return !std::lexicographical_compare(path.begin(), path.begin() + length, bound.begin(),
        bound.begin() + length);
}

// Encodes a range's bounds, or returns false for a NULL bound, which matches nothing.
static bool encodeRangeBounds(ValueVector* lowerBoundVector, uint64_t lowerBoundPos,
    bool lowerInclusive, ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
    std::optional<ArtKey>& lowerBound, std::optional<ArtKey>& upperBound) {
    if (lowerBoundVector != nullptr) {
        lowerBound = ArtKey::encodeBound(lowerBoundVector, lowerBoundPos, lowerInclusive,
            true /* isLowerBound */);
        if (lowerBound->empty()) {
            return false;
        }
    }
    if (upperBoundVector != nullptr) {
        upperBound = ArtKey::encodeBound(upperBoundVector, upperBoundPos, upperInclusive,
            false /* isLowerBound */);
        if (upperBound->empty()) {
            return false;
        }
    }
    return true;
}

template<class READER>
static bool collectDiskRange(READER& reader, std::vector<uint8_t>& key, const ArtKey* lowerBound,
    bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive,
    const visible_func& isVisible, std::unordered_set<offset_t>* seenOffsets,
    const std::function<bool(offset_t)>& emit) {
    const auto header = readArtDiskNodeHeader(reader);
    const auto keySizeBeforePrefix = key.size();
    key.insert(key.end(), header.prefix.begin(), header.prefix.end());
    if (!header.offsets.empty() && satisfiesLowerBound(key, lowerBound, lowerInclusive) &&
        satisfiesUpperBound(key, upperBound, upperInclusive)) {
        for (const auto offset : header.offsets) {
            if (isVisible(offset) &&
                (seenOffsets == nullptr || seenOffsets->insert(offset).second)) {
                if (!emit(offset)) {
                    key.resize(keySizeBeforePrefix);
                    return false;
                }
            }
        }
    }
    for (auto i = 0u; i < header.numChildren; ++i) {
        uint8_t byte = 0;
        reader.read(&byte, 1);
        uint64_t childSize = 0;
        reader.read(reinterpret_cast<uint8_t*>(&childSize), sizeof(childSize));
        key.push_back(byte);
        bool keepGoing = true;
        if (mayReachLowerBound(key, lowerBound) && satisfiesUpperBound(key, upperBound, true)) {
            keepGoing = collectDiskRange(reader, key, lowerBound, lowerInclusive, upperBound,
                upperInclusive, isVisible, seenOffsets, emit);
        } else {
            reader.skip(childSize);
        }
        key.pop_back();
        if (!keepGoing) {
            key.resize(keySizeBeforePrefix);
            return false;
        }
    }
    key.resize(keySizeBeforePrefix);
    return true;
}

// Counts as collectDiskRange collects, from each node's stored number of offsets.
template<class READER>
static void countDiskRange(READER& reader, std::vector<uint8_t>& key, const ArtKey* lowerBound,
    bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive, uint64_t limit,
    uint64_t& count) {
    const auto [prefix, numOffsets] = readArtDiskNodePrefix(reader);
    const auto keySizeBeforePrefix = key.size();
    key.insert(key.end(), prefix.begin(), prefix.end());
    if (numOffsets > 0 && satisfiesLowerBound(key, lowerBound, lowerInclusive) &&
        satisfiesUpperBound(key, upperBound, upperInclusive)) {
        count += numOffsets;
    }
    if (count < limit) {
        for (uint64_t i = 0; i < numOffsets; ++i) {
            readArtVarUint(reader);
        }
        const auto numChildren = readArtVarUint(reader);
        for (uint64_t i = 0; i < numChildren && count < limit; ++i) {
            uint8_t byte = 0;
            reader.read(&byte, 1);
            uint64_t childSize = 0;
            reader.read(reinterpret_cast<uint8_t*>(&childSize), sizeof(childSize));
            key.push_back(byte);
            if (mayReachLowerBound(key, lowerBound) && satisfiesUpperBound(key, upperBound, true)) {
                countDiskRange(reader, key, lowerBound, lowerInclusive, upperBound, upperInclusive,
                    limit, count);
            } else {
                reader.skip(childSize);
            }
            key.pop_back();
        }
    }
    key.resize(keySizeBeforePrefix);
}

template<typename F>
void ArtPrimaryKeyIndex::forEachChildInKeyOrder(const Node& node, F&& visit) {
    switch (node.kind) {
    case Node::Kind::NODE4:
    case Node::Kind::NODE16: {
        std::array<uint16_t, 16> childOrder{};
        for (auto i = 0u; i < node.count; ++i) {
            childOrder[i] = i;
        }
        std::sort(childOrder.begin(), childOrder.begin() + node.count,
            [&node](auto left, auto right) {
                return node.smallChildren.keys[left] < node.smallChildren.keys[right];
            });
        for (auto i = 0u; i < node.count; ++i) {
            const auto pos = childOrder[i];
            if (!visit(node.smallChildren.keys[pos], *node.smallChildren.children[pos])) {
                return;
            }
        }
        return;
    }
    case Node::Kind::NODE48:
        for (auto byte = 0u; byte < node.node48->childIndex.size(); ++byte) {
            const auto pos = node.node48->childIndex[byte];
            if (pos != Node::EMPTY_MARKER &&
                !visit(static_cast<uint8_t>(byte), *node.node48->children[pos])) {
                return;
            }
        }
        return;
    case Node::Kind::NODE256:
        for (auto byte = 0u; byte < node.node256->children.size(); ++byte) {
            const auto* child = node.node256->children[byte];
            if (child != nullptr && !visit(static_cast<uint8_t>(byte), *child)) {
                return;
            }
        }
        return;
    default:
        UNREACHABLE_CODE;
    }
}

bool ArtPrimaryKeyIndex::collectRange(const Node& node, std::vector<uint8_t>& key,
    const ArtKey* lowerBound, bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive,
    const visible_func& isVisible, std::unordered_set<offset_t>* seenOffsets,
    const std::function<bool(offset_t)>& emit) const {
    const auto keySizeBeforePrefix = key.size();
    key.insert(key.end(), node.prefix.begin(), node.prefix.end());
    if (node.hasOffsets() && satisfiesLowerBound(key, lowerBound, lowerInclusive) &&
        satisfiesUpperBound(key, upperBound, upperInclusive)) {
        if (node.offset.has_value() && isVisible(node.offset.value()) &&
            (seenOffsets == nullptr || seenOffsets->insert(node.offset.value()).second)) {
            if (!emit(node.offset.value())) {
                key.resize(keySizeBeforePrefix);
                return false;
            }
        }
        if (node.overflowOffsets) {
            for (const auto offset : *node.overflowOffsets) {
                if (isVisible(offset) &&
                    (seenOffsets == nullptr || seenOffsets->insert(offset).second)) {
                    if (!emit(offset)) {
                        key.resize(keySizeBeforePrefix);
                        return false;
                    }
                }
            }
        }
    }
    bool keepGoing = true;
    forEachChildInKeyOrder(node, [&](uint8_t byte, const Node& child) {
        key.push_back(byte);
        if (mayReachLowerBound(key, lowerBound) && satisfiesUpperBound(key, upperBound, true)) {
            keepGoing = collectRange(child, key, lowerBound, lowerInclusive, upperBound,
                upperInclusive, isVisible, seenOffsets, emit);
        }
        key.pop_back();
        return keepGoing;
    });
    key.resize(keySizeBeforePrefix);
    return keepGoing;
}

void ArtPrimaryKeyIndex::countRange(const Node& node, std::vector<uint8_t>& key,
    const ArtKey* lowerBound, bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive,
    uint64_t limit, uint64_t& count) const {
    const auto keySizeBeforePrefix = key.size();
    key.insert(key.end(), node.prefix.begin(), node.prefix.end());
    if (node.hasOffsets() && satisfiesLowerBound(key, lowerBound, lowerInclusive) &&
        satisfiesUpperBound(key, upperBound, upperInclusive)) {
        count += (node.offset.has_value() ? 1 : 0) +
                 (node.overflowOffsets ? node.overflowOffsets->size() : 0);
    }
    if (count < limit) {
        forEachChildInKeyOrder(node, [&](uint8_t byte, const Node& child) {
            key.push_back(byte);
            if (mayReachLowerBound(key, lowerBound) && satisfiesUpperBound(key, upperBound, true)) {
                countRange(child, key, lowerBound, lowerInclusive, upperBound, upperInclusive,
                    limit, count);
            }
            key.pop_back();
            return count < limit;
        });
    }
    key.resize(keySizeBeforePrefix);
}

bool ArtPrimaryKeyIndex::scanPrimaryKeyRange(ValueVector* lowerBoundVector, uint64_t lowerBoundPos,
    bool lowerInclusive, ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
    idx_t maxResults, std::vector<offset_t>& results, visible_func isVisible) {
    if (results.size() >= maxResults) {
        return true;
    }
    std::lock_guard lck{mutex};
    std::optional<ArtKey> lowerBound, upperBound;
    if (!encodeRangeBounds(lowerBoundVector, lowerBoundPos, lowerInclusive, upperBoundVector,
            upperBoundPos, upperInclusive, lowerBound, upperBound)) {
        return true;
    }
    const auto* lowerBoundPtr = lowerBound.has_value() ? &*lowerBound : nullptr;
    const auto* upperBoundPtr = upperBound.has_value() ? &*upperBound : nullptr;
    std::vector<uint8_t> key;
    std::unordered_set<offset_t> seenOffsets;
    auto* seenOffsetsPtr = indexInfo.isPrimary ? nullptr : &seenOffsets;
    auto emit = [&](offset_t offset) {
        results.push_back(offset);
        return results.size() < maxResults;
    };
    if (diskBacked) {
        if (!hasDiskTree()) {
            return true;
        }
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        collectDiskRange(reader, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive,
            isVisible, seenOffsetsPtr, emit);
        return true;
    }
    collectRange(root, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive, isVisible,
        seenOffsetsPtr, emit);
    return true;
}

bool ArtPrimaryKeyIndex::scanPrimaryKeyRangePaged(ValueVector* lowerBoundVector,
    uint64_t lowerBoundPos, bool lowerInclusive, ValueVector* upperBoundVector,
    uint64_t upperBoundPos, bool upperInclusive, idx_t pageSize, visible_func isVisible,
    const std::function<bool(std::vector<offset_t>&)>& consumePage) {
    const auto effectivePageSize = std::max<idx_t>(pageSize, 1);
    std::lock_guard lck{mutex};
    std::optional<ArtKey> lowerBound, upperBound;
    if (!encodeRangeBounds(lowerBoundVector, lowerBoundPos, lowerInclusive, upperBoundVector,
            upperBoundPos, upperInclusive, lowerBound, upperBound)) {
        return true;
    }
    const auto* lowerBoundPtr = lowerBound.has_value() ? &*lowerBound : nullptr;
    const auto* upperBoundPtr = upperBound.has_value() ? &*upperBound : nullptr;
    std::vector<uint8_t> key;
    std::unordered_set<offset_t> seenOffsets;
    auto* seenOffsetsPtr = indexInfo.isPrimary ? nullptr : &seenOffsets;
    std::vector<offset_t> page;
    page.reserve(std::min<idx_t>(effectivePageSize, DEFAULT_VECTOR_CAPACITY));
    bool stopped = false;
    auto emit = [&](offset_t offset) {
        page.push_back(offset);
        if (page.size() >= effectivePageSize) {
            const bool keepGoing = consumePage(page);
            page.clear();
            if (!keepGoing) {
                stopped = true;
                return false;
            }
        }
        return true;
    };
    if (diskBacked) {
        if (!hasDiskTree()) {
            return true;
        }
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        collectDiskRange(reader, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive,
            isVisible, seenOffsetsPtr, emit);
    } else {
        collectRange(root, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive,
            isVisible, seenOffsetsPtr, emit);
    }
    if (!stopped && !page.empty()) {
        consumePage(page);
    }
    return true;
}

uint64_t ArtPrimaryKeyIndex::countPrimaryKeyRange(ValueVector* lowerBoundVector,
    uint64_t lowerBoundPos, bool lowerInclusive, ValueVector* upperBoundVector,
    uint64_t upperBoundPos, bool upperInclusive, uint64_t limit) {
    std::lock_guard lck{mutex};
    std::optional<ArtKey> lowerBound, upperBound;
    if (!encodeRangeBounds(lowerBoundVector, lowerBoundPos, lowerInclusive, upperBoundVector,
            upperBoundPos, upperInclusive, lowerBound, upperBound)) {
        return 0;
    }
    const auto* lowerBoundPtr = lowerBound.has_value() ? &*lowerBound : nullptr;
    const auto* upperBoundPtr = upperBound.has_value() ? &*upperBound : nullptr;
    std::vector<uint8_t> key;
    uint64_t count = 0;
    if (diskBacked) {
        if (!hasDiskTree()) {
            return 0;
        }
        ArtPageRangeReader reader{*diskFileHandle, diskTreePageRange, diskTreeSize};
        countDiskRange(reader, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive,
            limit, count);
    } else {
        countRange(root, key, lowerBoundPtr, lowerInclusive, upperBoundPtr, upperInclusive, limit,
            count);
    }
    return std::min(count, limit);
}

void ArtPrimaryKeyIndex::discardPrimaryKey(ValueVector* keyVector) {
    std::lock_guard lck{mutex};
    materializeDiskTree();
    dirty = true;
    for (auto i = 0u; i < keyVector->state->getSelSize(); ++i) {
        const auto pos = keyVector->state->getSelVector()[i];
        erase(ArtKey::encode(keyVector, pos));
    }
}

void ArtPrimaryKeyIndex::discardPrimaryKeyAt(ValueVector* keyVector, uint64_t pos) {
    std::lock_guard lck{mutex};
    materializeDiskTree();
    dirty = true;
    erase(ArtKey::encode(keyVector, pos));
}

void ArtPrimaryKeyIndex::discardPrimaryKeyOffset(ValueVector* keyVector, uint64_t pos,
    offset_t offset) {
    std::lock_guard lck{mutex};
    materializeDiskTree();
    const auto key = ArtKey::encode(keyVector, pos);
    if (!key.empty()) {
        dirty = true;
        if (eraseOffsetUnderKey(root, key.getBytes(), 0, offset)) {
            resetNodePayload(root);
            root.prefix.shrink_to_fit();
        }
    }
}

} // namespace storage
} // namespace lbug
