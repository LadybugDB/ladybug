#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types/types.h"

namespace lbug {
namespace storage {

class ArtPrimaryKeyIndex;

// Unified lookup outcome for transactional index overlays (both typed PK HashIndexLocalStorage
// and byte-key ART UNIQUE constraint deltas).
enum class LocalIndexLookupState : uint8_t { KEY_FOUND, KEY_DELETED, KEY_NOT_EXIST };

// Reusable transactional delta overlay for byte-encoded ART indexes (such as UNIQUE constraints).
// Tracks locally inserted keys (small-set + bulk ART), locally deleted committed keys, and
// commit-time endpoint offset patches for uncommitted node IDs.
class LocalByteKeyIndexDelta {
public:
    struct EndpointRemapPatch {
        size_t offsetBytePos = 0;
        std::string ownerCatalogName;
        common::table_id_t nodeTableID = common::INVALID_TABLE_ID;
    };

    LocalByteKeyIndexDelta();
    ~LocalByteKeyIndexDelta();
    LocalByteKeyIndexDelta(LocalByteKeyIndexDelta&&) noexcept;
    LocalByteKeyIndexDelta& operator=(LocalByteKeyIndexDelta&&) noexcept;

    void setName(const std::string& name) {
        if (indexName.empty()) {
            indexName = name;
        }
    }
    const std::string& getName() const { return indexName; }

    LocalIndexLookupState lookup(const std::vector<uint8_t>& key) const;
    bool checkAndRecord(const ArtPrimaryKeyIndex* committedIndex, const std::vector<uint8_t>& key,
        bool isBulk);
    void recordInsert(const std::vector<uint8_t>& key,
        std::vector<EndpointRemapPatch> endpointPatches = {});
    void recordDelete(const ArtPrimaryKeyIndex* committedIndex, const std::vector<uint8_t>& key);

    void validateAgainst(ArtPrimaryKeyIndex& targetIndex) const;
    bool applyTo(ArtPrimaryKeyIndex& targetIndex,
        const std::function<common::offset_t(const std::string&, common::table_id_t,
            common::offset_t)>& remapOffset);

    bool hasUpdates() const {
        return !insertedKeys.empty() || !deletedCommittedKeys.empty() ||
               bulkInsertedKeys != nullptr;
    }
    void clear();

private:
    static std::string keyBytesToString(const std::vector<uint8_t>& key);
    static std::vector<uint8_t> stringToKeyBytes(const std::string& key);

    std::string indexName;
    std::unordered_set<std::string> insertedKeys;
    std::unordered_set<std::string> deletedCommittedKeys;
    std::unordered_map<std::string, std::vector<EndpointRemapPatch>> uncommittedEndpointPatches;
    std::unique_ptr<ArtPrimaryKeyIndex> bulkInsertedKeys;
    uint64_t baseCommittedVersion = 0;
    bool hasBaseCommittedVersion = false;
};

} // namespace storage
} // namespace lbug
