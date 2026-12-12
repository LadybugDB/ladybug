#pragma once

#include <functional>
#include <vector>

#include "common/serializer/buffer_writer.h"
#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "in_mem_hash_index.h"
#include "storage/page_range.h"
#include <span>

namespace lbug::storage {
class StorageManager;
class ShadowFile;
} // namespace lbug::storage
namespace lbug {
namespace transaction {
class Transaction;
} // namespace transaction

namespace storage {

enum class IndexConstraintType : uint8_t {
    PRIMARY = 0,              // Primary key index
    SECONDARY_NON_UNIQUE = 1, // Secondary index that is not unique
    UNIQUE = 2,               // Unique constraint index (single or composite key)
};

enum class IndexDefinitionType : uint8_t {
    BUILTIN = 0,
    EXTENSION = 1,
};

class Index;
struct IndexInfo;
using index_load_func_t = std::function<std::unique_ptr<Index>(main::ClientContext* context,
    StorageManager* storageManager, IndexInfo, std::span<uint8_t>)>;

struct LBUG_API IndexType {
    std::string typeName;
    IndexConstraintType constraintType;
    IndexDefinitionType definitionType;
    index_load_func_t loadFunc;

    IndexType(std::string typeName, IndexConstraintType constraintType,
        IndexDefinitionType definitionType, index_load_func_t loadFunc)
        : typeName{std::move(typeName)}, constraintType{constraintType},
          definitionType{definitionType}, loadFunc{std::move(loadFunc)} {}
};

struct LBUG_API IndexInfo {
    std::string name;
    std::string indexType;
    common::table_id_t tableID;
    std::vector<common::column_id_t> columnIDs;
    std::vector<common::PhysicalTypeID> keyDataTypes;
    bool isPrimary;
    bool isBuiltin;

    IndexInfo(std::string name, std::string indexType, common::table_id_t tableID,
        std::vector<common::column_id_t> columnIDs,
        std::vector<common::PhysicalTypeID> keyDataTypes, bool isPrimary, bool isBuiltin)
        : name{std::move(name)}, indexType{std::move(indexType)}, tableID{tableID},
          columnIDs{std::move(columnIDs)}, keyDataTypes{std::move(keyDataTypes)},
          isPrimary{isPrimary}, isBuiltin{isBuiltin} {}

    void serialize(common::Serializer& ser) const;
    static IndexInfo deserialize(common::Deserializer& deSer);
};

struct LBUG_API IndexStorageInfo {
    IndexStorageInfo() {}
    virtual ~IndexStorageInfo();
    DELETE_COPY_DEFAULT_MOVE(IndexStorageInfo);

    virtual std::shared_ptr<common::BufferWriter> serialize() const;

    template<typename TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }

    template<typename TARGET>
    const TARGET& constCast() const {
        return common::dynamic_cast_checked<const TARGET&>(*this);
    }
};

struct IndexStorageEntry {
    std::string component;
    PageRange pageRange;
    uint64_t sizeBytes;
};

class LBUG_API Index {
public:
    struct InsertState {
        virtual ~InsertState();
        template<typename TARGET>
        TARGET& cast() {
            return common::dynamic_cast_checked<TARGET&>(*this);
        }
    };

    struct DeleteState {
        virtual ~DeleteState();
        template<typename TARGET>
        TARGET& cast() {
            return common::dynamic_cast_checked<TARGET&>(*this);
        }
    };

    struct UpdateState {
        virtual ~UpdateState();
        template<typename TARGET>
        TARGET& cast() {
            return common::dynamic_cast_checked<TARGET&>(*this);
        }
    };

    Index(IndexInfo indexInfo, std::unique_ptr<IndexStorageInfo> storageInfo)
        : indexInfo{std::move(indexInfo)}, storageInfo{std::move(storageInfo)},
          storageInfoBuffer{nullptr}, storageInfoBufferSize{0}, loaded{true} {}
    Index(IndexInfo indexInfo, std::unique_ptr<uint8_t[]> storageBuffer, uint32_t storageBufferSize)
        : indexInfo{std::move(indexInfo)}, storageInfo{nullptr},
          storageInfoBuffer{std::move(storageBuffer)}, storageInfoBufferSize{storageBufferSize},
          loaded{false} {}
    virtual ~Index();

    DELETE_COPY_AND_MOVE(Index);

    bool isPrimary() const { return indexInfo.isPrimary; }
    bool isExtension() const { return indexInfo.isBuiltin; }
    bool isLoaded() const { return loaded; }
    const std::string& getName() const { return indexInfo.name; }
    const IndexInfo& getIndexInfo() const { return indexInfo; }

    virtual std::unique_ptr<InsertState> initInsertState(main::ClientContext* context,
        visible_func isVisible) = 0;
    virtual void insert(transaction::Transaction*, const common::ValueVector&,
        const std::vector<common::ValueVector*>&, InsertState&) {
        // DO NOTHING.
    }
    virtual std::unique_ptr<UpdateState> initUpdateState(main::ClientContext* /*context*/,
        common::column_id_t /*columnID*/, visible_func /*isVisible*/) {
        UNREACHABLE_CODE;
    }
    virtual void update(transaction::Transaction* /*transaction*/,
        const common::ValueVector& /*nodeIDVector*/, common::ValueVector& /*propertyVector*/,
        UpdateState& /*updateState*/) {
        UNREACHABLE_CODE;
    }
    virtual std::unique_ptr<DeleteState> initDeleteState(
        const transaction::Transaction* transaction, MemoryManager* mm, visible_func isVisible) = 0;
    virtual void delete_(transaction::Transaction* transaction,
        const common::ValueVector& nodeIDVector, DeleteState& deleteState) = 0;
    virtual bool lookupPrimaryKey(const transaction::Transaction* /*transaction*/,
        common::ValueVector* /*keyVector*/, uint64_t /*vectorPos*/, common::offset_t& /*result*/,
        visible_func /*isVisible*/) {
        return false;
    }
    virtual bool lookupAll(const transaction::Transaction* /*transaction*/,
        common::ValueVector* /*keyVector*/, uint64_t /*vectorPos*/,
        std::vector<common::offset_t>& /*results*/, visible_func /*isVisible*/) {
        return false;
    }
    virtual bool scanPrimaryKeyRange(common::ValueVector* /*lowerBoundVector*/,
        uint64_t /*lowerBoundPos*/, bool /*lowerInclusive*/,
        common::ValueVector* /*upperBoundVector*/, uint64_t /*upperBoundPos*/,
        bool /*upperInclusive*/, common::idx_t /*maxResults*/,
        std::vector<common::offset_t>& /*results*/, visible_func /*isVisible*/) {
        return false;
    }
    virtual void discardPrimaryKey(common::ValueVector* /*keyVector*/) {
        // DO NOTHING.
    }
    // Discards the single key at `pos`. Used by PK rollback to drop only keys whose
    // indexed offset lies inside the rolled-back row range (gh-1650). The default
    // falls back to the whole-vector discard for extension indexes.
    virtual void discardPrimaryKeyAt(common::ValueVector* keyVector, uint64_t pos) {
        (void)pos;
        discardPrimaryKey(keyVector);
    }
    virtual bool needCommitInsert() const { return false; }
    virtual void commitInsert(transaction::Transaction*, const common::ValueVector&,
        const std::vector<common::ValueVector*>&, InsertState&) {
        // DO NOTHING.
    }

    virtual void checkpointInMemory() {
        // DO NOTHING.
    };
    virtual void checkpoint(main::ClientContext*, PageAllocator&, ShadowFile&) {
        // DO NOTHING.
    }
    virtual void rollbackCheckpoint() {
        // DO NOTHING.
    }
    // Passes every page the index owns to pageAllocator.freePageRange and changes nothing else: a
    // checkpoint also calls it with a recording allocator while transactions may still use it.
    virtual void reclaimStorage(PageAllocator&) const {
        // DO NOTHING.
    }
    virtual std::vector<IndexStorageEntry> getStorageEntries() const { return {}; }
    virtual void finalize(main::ClientContext*) {
        // DO NOTHING.
    }

    std::span<uint8_t> getStorageBuffer() const {
        DASSERT(!loaded);
        return std::span(storageInfoBuffer.get(), storageInfoBufferSize);
    }
    const IndexStorageInfo& getStorageInfo() const { return *storageInfo; }
    bool isBuiltOnColumn(common::column_id_t columnID) const;

    virtual void serialize(common::Serializer& ser) const;

    template<typename TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }

protected:
    IndexInfo indexInfo;
    std::unique_ptr<IndexStorageInfo> storageInfo;
    std::unique_ptr<uint8_t[]> storageInfoBuffer;
    uint64_t storageInfoBufferSize;
    bool loaded;
};

class IndexHolder {
public:
    explicit IndexHolder(std::unique_ptr<Index> loadedIndex);
    IndexHolder(IndexInfo indexInfo, std::unique_ptr<uint8_t[]> storageInfoBuffer,
        uint64_t storageInfoBufferSize);

    const std::string& getName() const { return indexInfo.name; }
    bool isLoaded() const { return loaded; }
    const IndexInfo& getIndexInfo() const { return indexInfo; }

    void serialize(common::Serializer& ser) const;
    LBUG_API void load(main::ClientContext* context, StorageManager* storageManager);
    bool needCommitInsert() const { return index->needCommitInsert(); }
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
    void checkpoint(main::ClientContext* context, PageAllocator& pageAllocator,
        ShadowFile& shadowFile) {
        if (loaded) {
            DASSERT(index);
            index->checkpoint(context, pageAllocator, shadowFile);
        }
    }
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
    void rollbackCheckpoint() {
        if (loaded) {
            DASSERT(index);
            index->rollbackCheckpoint();
        }
    }
    void reclaimStorage(PageAllocator& pageAllocator) const {
        if (loaded) {
            DASSERT(index);
            index->reclaimStorage(pageAllocator);
            return;
        }
        // An unloaded holder has no Index object to reclaim from. This is safe because:
        // * Built-in indexes (PK hash / ART) are always force-loaded in NodeTable::deserialize(),
        //   so an unloaded holder can never be a built-in index that owns raw page ranges.
        // * Extension indexes own no raw pages at the holder level: their data lives in
        //   catalog-managed internal tables and is reclaimed through the catalog when those
        //   tables are dropped (their Index::reclaimStorage is a no-op even when loaded).
        // If a future built-in index is not force-loaded, or an extension starts owning raw
        // pages, holders dropped while unloaded would silently leak their pages.
        DASSERT(!indexInfo.isBuiltin);
    }
    std::vector<IndexStorageEntry> getStorageEntries() const {
        if (!loaded) {
            return {};
        }
        DASSERT(index);
        return index->getStorageEntries();
    }
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
    void finalize(main::ClientContext* context) {
        if (loaded) {
            DASSERT(index);
            index->finalize(context);
        }
    }

    Index* getIndex() const {
        DASSERT(index);
        return index.get();
    }

private:
    IndexInfo indexInfo;
    std::unique_ptr<uint8_t[]> storageInfoBuffer;
    uint64_t storageInfoBufferSize;
    bool loaded;

    // Loaded index structure.
    std::unique_ptr<Index> index;
};

} // namespace storage
} // namespace lbug
