#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/type_utils.h"
#include "common/types/int128_t.h"
#include "common/types/string_t.h"
#include "common/types/uint128_t.h"
#include "storage/index/index.h"
#include "storage/page_range.h"

namespace lbug {
namespace common {
struct BufferReader;
}
namespace storage {

class ArtPageRangeReader;
class FileHandle;
class ShadowFile;

class ArtKey {
public:
    ArtKey() = default;
    explicit ArtKey(std::vector<uint8_t> bytes) : bytes{std::move(bytes)} {}

    bool empty() const { return bytes.empty(); }
    const std::vector<uint8_t>& getBytes() const { return bytes; }

    static ArtKey encode(common::ValueVector* vector, uint64_t vectorPos);
    // For a FLOAT or DOUBLE zero, the other zero's key (see setOtherZeroKey); empty for other
    // values.
    static ArtKey encodeOtherZero(common::ValueVector* vector, uint64_t vectorPos);
    // The key of a range bound, moved to the side of the two zeros its comparison includes (see
    // setZeroBoundKey).
    static ArtKey encodeBound(common::ValueVector* vector, uint64_t vectorPos, bool inclusive,
        bool isLowerBound);

    // Exact, prefix-free, order-preserving (for scalar/string/id/interval types) key part
    // encoding used by composite UNIQUE constraint ART indexes. Normalizes -0.0 to +0.0 and
    // keeps NaN bit-exact. Returns false when the value at vectorPos is NULL.
    static bool appendExactKeyPart(std::vector<uint8_t>& out, const common::ValueVector* vector,
        uint64_t vectorPos);
    // Exact 16-byte encoding of a nodeID_t (tableID then offset), identical to what
    // appendExactKeyPart emits for PhysicalTypeID::INTERNAL_ID.
    static void appendNodeIDKeyPart(std::vector<uint8_t>& out, common::nodeID_t nodeID);
    // Encodes a composite key from single-selected vectors (each vector has selSize == 1 and
    // uses its own selVector[0]). Returns nullopt if any vector is null or has a NULL value.
    static std::optional<std::vector<uint8_t>> encodeCompositeSelected(
        const std::vector<common::ValueVector*>& vectors);

private:
    std::vector<uint8_t> bytes;
};

struct ArtPrimaryKeyIndexStorageInfo final : IndexStorageInfo {
    std::vector<std::pair<std::vector<uint8_t>, common::offset_t>> entries;
    PageRange treePageRange;
    uint64_t treeSize = 0;

    ArtPrimaryKeyIndexStorageInfo() = default;
    explicit ArtPrimaryKeyIndexStorageInfo(
        std::vector<std::pair<std::vector<uint8_t>, common::offset_t>> entries)
        : entries{std::move(entries)} {}
    ArtPrimaryKeyIndexStorageInfo(PageRange treePageRange, uint64_t treeSize)
        : treePageRange{treePageRange}, treeSize{treeSize} {}
    DELETE_COPY_DEFAULT_MOVE(ArtPrimaryKeyIndexStorageInfo);

    std::shared_ptr<common::BufferWriter> serialize() const override;

    static std::unique_ptr<IndexStorageInfo> deserialize(
        std::unique_ptr<common::BufferReader> reader);
};

class ArtPrimaryKeyIndex final : public Index {
public:
    struct InsertState final : Index::InsertState {
        visible_func isVisible;
        // Off while CREATE INDEX builds the index. A rolled-back CREATE INDEX unlinks only the
        // catalog entry: the index stays in the table's index list, where writes keep it current,
        // but no query reads it, so the entries from its build need no undo.
        bool logUndo = true;

        explicit InsertState(visible_func isVisible) : isVisible{std::move(isVisible)} {}
    };

    explicit ArtPrimaryKeyIndex(IndexInfo indexInfo, std::unique_ptr<IndexStorageInfo> storageInfo);
    ~ArtPrimaryKeyIndex() override;

    static constexpr const char* UNIQUE_INDEX_TYPE_NAME = "ART_UNIQUE";

    static std::unique_ptr<ArtPrimaryKeyIndex> createNewIndex(IndexInfo indexInfo);
    static std::unique_ptr<ArtPrimaryKeyIndex> createUniqueConstraintIndex(std::string name,
        common::table_id_t tableID);

    // Direct unique-key operations for UNIQUE constraint ART indexes (O(|key|) lookup/insert/erase,
    // supporting composite keys and arbitrary physical types without O(N) offset scans).
    bool containsKey(const std::vector<uint8_t>& key) const;
    bool insertUniqueKey(const std::vector<uint8_t>& key);
    bool eraseUniqueKey(const std::vector<uint8_t>& key);
    bool isEmpty() const;
    void forEachKey(const std::function<void(const std::vector<uint8_t>&)>& callback) const;
    void stealTreeFrom(ArtPrimaryKeyIndex& other);
    bool isDirty() const;
    void markDirty();
    void clearDirty();
    void ensureMaterialized();
    void finalizeCheckpoint();
    PageRange getTreePageRange() const;
    uint64_t getCommitVersion() const;
    void bumpCommitVersion();
    uint64_t getAllocatedNodeCount() const;

    std::unique_ptr<Index::InsertState> initInsertState(main::ClientContext*,
        visible_func isVisible) override;
    bool needCommitInsert() const override { return true; }
    void commitInsert(transaction::Transaction* transaction,
        const common::ValueVector& nodeIDVector,
        const std::vector<common::ValueVector*>& indexVectors,
        Index::InsertState& insertState) override;
    std::unique_ptr<UpdateState> initUpdateState(main::ClientContext* context,
        common::column_id_t columnID, visible_func isVisible) override;
    void update(transaction::Transaction* transaction, const common::ValueVector& nodeIDVector,
        common::ValueVector& propertyVector, UpdateState& updateState) override;

    std::unique_ptr<DeleteState> initDeleteState(const transaction::Transaction*, MemoryManager*,
        visible_func) override {
        return std::make_unique<DeleteState>();
    }
    void delete_(transaction::Transaction* transaction, const common::ValueVector& nodeIDVector,
        DeleteState&) override;

    bool lookupPrimaryKey(const transaction::Transaction* transaction,
        common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result,
        visible_func isVisible) override;
    bool lookupAll(const transaction::Transaction* transaction, common::ValueVector* keyVector,
        uint64_t vectorPos, std::vector<common::offset_t>& results,
        visible_func isVisible) override;
    // Number of entries lookupAll would visit for the key, ignoring visibility: a floating-point
    // zero is also counted under its other sign.
    uint64_t countKey(common::ValueVector* keyVector, uint64_t vectorPos);
    bool scanPrimaryKeyRange(common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos,
        bool lowerInclusive, common::ValueVector* upperBoundVector, uint64_t upperBoundPos,
        bool upperInclusive, common::idx_t maxResults, std::vector<common::offset_t>& results,
        visible_func isVisible) override;
    // Number of entries scanPrimaryKeyRange would visit, ignoring visibility, counted up to limit.
    uint64_t countPrimaryKeyRange(common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos,
        bool lowerInclusive, common::ValueVector* upperBoundVector, uint64_t upperBoundPos,
        bool upperInclusive, uint64_t limit);
    void discardPrimaryKey(common::ValueVector* keyVector) override;
    void discardPrimaryKeyAt(common::ValueVector* keyVector, uint64_t pos) override;

    void checkpoint(main::ClientContext*, PageAllocator&, ShadowFile&) override;
    void rollbackCheckpoint() override;
    void serialize(common::Serializer& ser) const override;
    void reclaimStorage(PageAllocator& pageAllocator) const override;
    std::vector<IndexStorageEntry> getStorageEntries() const override;
    uint64_t getSerializedTreeSize() const;
    std::vector<uint8_t> serializeTreeToBytes() const;

    static LBUG_API std::unique_ptr<Index> load(main::ClientContext* context,
        StorageManager* storageManager, IndexInfo indexInfo, std::span<uint8_t> storageInfoBuffer);
    static std::unique_ptr<ArtPrimaryKeyIndex> loadFromWAL(main::ClientContext* context,
        StorageManager* storageManager, IndexInfo indexInfo, std::span<uint8_t> treeBytes);

    static IndexType getIndexType() {
        static const IndexType ART_INDEX_TYPE{"ART", IndexConstraintType::PRIMARY,
            IndexDefinitionType::BUILTIN, load};
        return ART_INDEX_TYPE;
    }

    static IndexType getUniqueIndexType() {
        static const IndexType ART_UNIQUE_INDEX_TYPE{UNIQUE_INDEX_TYPE_NAME,
            IndexConstraintType::UNIQUE, IndexDefinitionType::BUILTIN, load};
        return ART_UNIQUE_INDEX_TYPE;
    }

private:
    struct Node {
        static constexpr uint8_t EMPTY_MARKER = UINT8_MAX;

        enum class Kind : uint8_t { NODE4 = 0, NODE16 = 1, NODE48 = 2, NODE256 = 3 };
        struct SmallChildren {
            std::array<uint8_t, 16> keys{};
            std::array<Node*, 16> children{};
        };
        struct Node48Children {
            std::array<uint8_t, 256> childIndex{};
            std::array<Node*, 48> children{};
        };
        struct Node256Children {
            std::array<Node*, 256> children{};
        };

        std::optional<common::offset_t> offset;
        std::unique_ptr<std::vector<common::offset_t>> overflowOffsets;
        std::vector<uint8_t> prefix;
        Kind kind = Kind::NODE4;
        uint16_t count = 0;
        SmallChildren smallChildren;
        std::unique_ptr<Node48Children> node48;
        std::unique_ptr<Node256Children> node256;

        Node();
        Node* getChild(uint8_t byte) const;
        Node* getOrInsertChild(ArtPrimaryKeyIndex& index, uint8_t byte);
        void insertChild(ArtPrimaryKeyIndex& index, uint8_t byte, Node* child);
        void removeChild(uint8_t byte);
        bool hasOffsets() const {
            return offset.has_value() || (overflowOffsets && !overflowOffsets->empty());
        }
        bool empty() const {
            return !offset.has_value() && (!overflowOffsets || overflowOffsets->empty()) &&
                   count == 0;
        }
    };

    static constexpr uint64_t INITIAL_NODE_BLOCK_CAPACITY = 64;
    static constexpr uint64_t NODE_BLOCK_CAPACITY = 16 * 1024;

    struct NodeBlock {
        Node* nodes = nullptr;
        uint64_t used = 0;
        uint64_t capacity = 0;

        explicit NodeBlock(uint64_t capacity);
        ~NodeBlock();
        NodeBlock(const NodeBlock&) = delete;
        NodeBlock& operator=(const NodeBlock&) = delete;
        NodeBlock(NodeBlock&& other) noexcept;
        NodeBlock& operator=(NodeBlock&& other) noexcept;
    };

    bool insertInternal(const ArtKey& key, common::offset_t offset, visible_func isVisible);
    void insertSecondaryInternal(const ArtKey& key, common::offset_t offset);
    static void validateIndexInfo(const IndexInfo& indexInfo);
    Node* findOrCreateLeaf(const std::vector<uint8_t>& key);
    bool lookup(const ArtKey& key, common::offset_t& result, const visible_func& isVisible) const;
    const Node* findLeaf(const ArtKey& key) const;
    const Node* findLeafBytes(const std::vector<uint8_t>& bytes) const;
    void appendVisibleOffsets(const Node& node, std::vector<common::offset_t>& results,
        const visible_func& isVisible) const;
    bool eraseInternal(Node& node, const std::vector<uint8_t>& key, uint64_t depth, bool& erased);
    void erase(const ArtKey& key);
    static bool eraseOffsetFromLeaf(Node& node, common::offset_t offset);
    // [start, end) pairs, sorted and disjoint.
    using OffsetRanges = std::vector<std::pair<common::offset_t, common::offset_t>>;
    static void eraseOffsetRangesFromLeaf(Node& node, const OffsetRanges& ranges);
    // Calls visit(byte, child) on every child of the node and removes the children it reports
    // empty.
    template<typename F>
    void pruneChildren(Node& node, F&& visit);
    static void resetNodePayload(Node& node);
    // Removes the offset from every leaf under the node and the nodes left empty, and returns
    // whether the node is empty.
    bool eraseOffsetInternal(Node& node, common::offset_t offset);
    // The same, also setting found and appending the key of the first leaf holding the offset to
    // reversedKey, last byte first, as the recursion unwinds. Once found, the rest of the walk
    // tracks nothing.
    bool eraseOffsetInternal(Node& node, common::offset_t offset, std::vector<uint8_t>& reversedKey,
        bool& found);
    // Removes the offset from the tree and returns the key it was stored under, if any.
    std::optional<std::vector<uint8_t>> eraseOffsetInternal(common::offset_t offset);
    // Removes the offset from the leaf of the key only.
    bool eraseOffsetUnderKey(Node& node, const std::vector<uint8_t>& key, uint64_t depth,
        common::offset_t offset);
    bool eraseOffsetRangesInternal(Node& node, const OffsetRanges& ranges);

    // A secondary index changes in place within a transaction: SET and DELETE immediately, COPY
    // and commit insert keys. The changes are logged so a rollback can undo them.
    struct UndoEntry {
        enum class Kind : uint8_t { INSERTED_RANGE, INSERTED_KEY, ERASED_KEY };
        Kind kind;
        std::vector<uint8_t> key;
        common::offset_t startOffset;
        // Exclusive; INSERTED_RANGE only.
        common::offset_t endOffset;
    };
    // The transaction's commit and rollback callbacks reach the index through this. The
    // destructor clears index, so a callback that runs after the index is gone does nothing.
    // Lock order: logUndo holds the index mutex while it pushes a callback under the
    // transaction's callback lock; a callback takes this mutex, then the index mutex; the
    // destructor takes only this mutex.
    struct UndoTarget {
        std::mutex mutex;
        ArtPrimaryKeyIndex* index;

        explicit UndoTarget(ArtPrimaryKeyIndex* index) : index{index} {}
    };
    void logUndo(transaction::Transaction* transaction, UndoEntry entry);
    void endTransaction(common::transaction_t transactionID, bool rolledBack);
    void rollbackChanges(const std::vector<UndoEntry>& undoLog);
    Node* allocateNode();
    void releaseNode(Node* node);
    void recordKindChange(Node& node, Node::Kind newKind);
    // Calls visit(byte, child) on the node's children in key order until it returns false.
    template<typename F>
    static void forEachChildInKeyOrder(const Node& node, F&& visit);
    void collectRange(const Node& node, std::vector<uint8_t>& key, const ArtKey* lowerBound,
        bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results,
        visible_func isVisible) const;
    void countRange(const Node& node, std::vector<uint8_t>& key, const ArtKey* lowerBound,
        bool lowerInclusive, const ArtKey* upperBound, bool upperInclusive, uint64_t limit,
        uint64_t& count) const;
    void collectAllKeys(const Node& node, std::vector<uint8_t>& key,
        const std::function<void(const std::vector<uint8_t>&)>& callback) const;
    void clear();
    uint64_t calculateSerializedTreeSize(const Node& node) const;
    void serializeTree(const Node& node, common::Serializer& serializer) const;
    template<class READER>
    void loadTree(READER& reader, Node& node);
    void loadEntries(const ArtPrimaryKeyIndexStorageInfo& storageInfo);
    void materializeDiskTree();
    // Whether a disk-backed index has a tree to read; its file handle is set whenever it does.
    bool hasDiskTree() const;

private:
    Node root;
    std::vector<NodeBlock> nodeBlocks;
    std::vector<Node*> freeNodes;
    uint64_t numAllocatedNodes = 1;
    std::array<uint64_t, 4> numNodesByKind{1, 0, 0, 0};
    FileHandle* diskFileHandle = nullptr;
    PageRange diskTreePageRange;
    uint64_t diskTreeSize = 0;
    bool diskBacked = false;
    bool dirty = true;
    uint64_t commitVersion = 0;
    PageRange checkpointRollbackTreePageRange;
    uint64_t checkpointRollbackTreeSize = 0;
    bool checkpointRollbackDirty = true;
    bool hasCheckpointRollbackState = false;
    mutable std::mutex mutex;
    // One log per write transaction; several can be active at once.
    std::unordered_map<common::transaction_t, std::vector<UndoEntry>> undoLogs;
    std::shared_ptr<UndoTarget> undoTarget = std::make_shared<UndoTarget>(this);
};

} // namespace storage
} // namespace lbug
