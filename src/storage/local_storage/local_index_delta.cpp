#include "storage/local_storage/local_index_delta.h"

#include "common/exception/runtime.h"
#include "storage/index/art_index.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace storage {

LocalByteKeyIndexDelta::LocalByteKeyIndexDelta() = default;
LocalByteKeyIndexDelta::~LocalByteKeyIndexDelta() = default;
LocalByteKeyIndexDelta::LocalByteKeyIndexDelta(LocalByteKeyIndexDelta&&) noexcept = default;
LocalByteKeyIndexDelta& LocalByteKeyIndexDelta::operator=(
    LocalByteKeyIndexDelta&&) noexcept = default;

std::string LocalByteKeyIndexDelta::keyBytesToString(const std::vector<uint8_t>& key) {
    return std::string(reinterpret_cast<const char*>(key.data()), key.size());
}

std::vector<uint8_t> LocalByteKeyIndexDelta::stringToKeyBytes(const std::string& key) {
    return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(key.data()),
        reinterpret_cast<const uint8_t*>(key.data()) + key.size());
}

LocalIndexLookupState LocalByteKeyIndexDelta::lookup(const std::vector<uint8_t>& key) const {
    const auto keyStr = keyBytesToString(key);
    if (insertedKeys.contains(keyStr)) {
        return LocalIndexLookupState::KEY_FOUND;
    }
    if (bulkInsertedKeys && bulkInsertedKeys->containsKey(key)) {
        return LocalIndexLookupState::KEY_FOUND;
    }
    if (deletedCommittedKeys.contains(keyStr)) {
        return LocalIndexLookupState::KEY_DELETED;
    }
    return LocalIndexLookupState::KEY_NOT_EXIST;
}

bool LocalByteKeyIndexDelta::checkAndRecord(const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key, bool isBulk) {
    const auto keyStr = keyBytesToString(key);
    if (insertedKeys.contains(keyStr)) {
        return false;
    }
    if (bulkInsertedKeys && bulkInsertedKeys->containsKey(key)) {
        return false;
    }
    if (!deletedCommittedKeys.contains(keyStr) && committedIndex != nullptr) {
        // Capture the committed index's version BEFORE containsKey so any concurrent commit that
        // overlaps this lookup advances the version and triggers a full commit-time recheck.
        const auto observedVersion = committedIndex->getCommitVersion();
        if (committedIndex->containsKey(key)) {
            return false;
        }
        if (insertedKeys.empty() && !bulkInsertedKeys && !hasBaseCommittedVersion) {
            baseCommittedVersion = observedVersion;
            hasBaseCommittedVersion = true;
        } else if (hasBaseCommittedVersion && baseCommittedVersion != observedVersion) {
            hasBaseCommittedVersion = false;
        }
    }
    if (isBulk) {
        if (!bulkInsertedKeys) {
            bulkInsertedKeys =
                ArtPrimaryKeyIndex::createUniqueConstraintIndex(indexName, INVALID_TABLE_ID);
        }
        return bulkInsertedKeys->insertUniqueKey(key);
    }
    insertedKeys.insert(keyStr);
    return true;
}

void LocalByteKeyIndexDelta::recordInsert(const std::vector<uint8_t>& key,
    std::vector<EndpointRemapPatch> endpointPatches) {
    // Separate check+record paths always re-verify insertedKeys at commit under the commit lock.
    hasBaseCommittedVersion = false;
    auto keyStr = keyBytesToString(key);
    if (!endpointPatches.empty()) {
        uncommittedEndpointPatches[keyStr] = std::move(endpointPatches);
    }
    insertedKeys.insert(std::move(keyStr));
}

void LocalByteKeyIndexDelta::recordDelete(const ArtPrimaryKeyIndex* committedIndex,
    const std::vector<uint8_t>& key) {
    auto keyStr = keyBytesToString(key);
    if (insertedKeys.erase(keyStr) > 0) {
        uncommittedEndpointPatches.erase(keyStr);
        return;
    }
    if (bulkInsertedKeys && bulkInsertedKeys->eraseUniqueKey(key)) {
        return;
    }
    // Only record a committed-key delete when the key actually exists in the committed index;
    // never turn an unknown/unrecorded key into a delete of another row's committed key.
    if (committedIndex != nullptr && committedIndex->containsKey(key)) {
        deletedCommittedKeys.insert(std::move(keyStr));
    }
}

void LocalByteKeyIndexDelta::validateAgainst(ArtPrimaryKeyIndex& targetIndex) const {
    // Materialize touched disk-backed indexes during validation (before table data is
    // published) so applyTo performs pure in-memory mutations with no disk I/O.
    targetIndex.ensureMaterialized();
    if (hasBaseCommittedVersion && targetIndex.getCommitVersion() == baseCommittedVersion) {
        return;
    }
    for (const auto& kStr : insertedKeys) {
        if (deletedCommittedKeys.contains(kStr)) {
            continue;
        }
        if (targetIndex.containsKey(stringToKeyBytes(kStr))) {
            throw RuntimeException(
                std::format("Unique constraint {} violated: duplicate key.", indexName));
        }
    }
    if (bulkInsertedKeys && !targetIndex.isEmpty()) {
        bulkInsertedKeys->forEachKey([&](const std::vector<uint8_t>& kBytes) {
            if (deletedCommittedKeys.contains(keyBytesToString(kBytes))) {
                return;
            }
            if (targetIndex.containsKey(kBytes)) {
                throw RuntimeException(
                    std::format("Unique constraint {} violated: duplicate key.", indexName));
            }
        });
    }
}

bool LocalByteKeyIndexDelta::applyTo(ArtPrimaryKeyIndex& targetIndex,
    const std::function<offset_t(const std::string&, table_id_t, offset_t)>& remapOffset) {
    bool mutated = false;
    for (const auto& kStr : deletedCommittedKeys) {
        targetIndex.eraseUniqueKey(stringToKeyBytes(kStr));
        mutated = true;
    }
    for (const auto& kStr : insertedKeys) {
        auto keyBytes = stringToKeyBytes(kStr);
        if (const auto patchIt = uncommittedEndpointPatches.find(kStr);
            patchIt != uncommittedEndpointPatches.end()) {
            for (const auto& patch : patchIt->second) {
                DASSERT(patch.offsetBytePos + sizeof(offset_t) <= keyBytes.size());
                offset_t localOffset = 0;
                for (size_t b = 0; b < sizeof(offset_t); ++b) {
                    localOffset = (localOffset << 8) | keyBytes[patch.offsetBytePos + b];
                }
                const auto committedOffset =
                    remapOffset(patch.ownerCatalogName, patch.nodeTableID, localOffset);
                for (size_t b = 0; b < sizeof(offset_t); ++b) {
                    keyBytes[patch.offsetBytePos + b] =
                        static_cast<uint8_t>(committedOffset >> ((sizeof(offset_t) - 1 - b) * 8));
                }
            }
        }
        targetIndex.insertUniqueKey(keyBytes);
        mutated = true;
    }
    if (bulkInsertedKeys) {
        if (targetIndex.isEmpty()) {
            targetIndex.stealTreeFrom(*bulkInsertedKeys);
        } else {
            bulkInsertedKeys->forEachKey(
                [&](const std::vector<uint8_t>& kBytes) { targetIndex.insertUniqueKey(kBytes); });
        }
        mutated = true;
    }
    if (mutated) {
        targetIndex.bumpCommitVersion();
    }
    return mutated;
}

void LocalByteKeyIndexDelta::clear() {
    insertedKeys.clear();
    deletedCommittedKeys.clear();
    uncommittedEndpointPatches.clear();
    bulkInsertedKeys.reset();
    baseCommittedVersion = 0;
    hasBaseCommittedVersion = false;
}

} // namespace storage
} // namespace lbug
