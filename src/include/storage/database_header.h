#pragma once

#include <optional>

#include "common/types/uuid.h"
#include "storage/page_range.h"
#include "storage/storage_version_info.h"

namespace lbug {
namespace storage {
class PageManager;

struct DatabaseHeader {
    PageRange catalogPageRange;
    PageRange metadataPageRange;

    common::page_idx_t dataFileNumPages{0};

    // An ID that is unique between lbug databases
    // Used to ensure that files such as the WAL match the current database
    common::uuid databaseID{0};

    storage_version_t storageVersion{StorageVersionInfo::getStorageVersion()};

    // True when the header on disk ends at the database ID, the layout written before 0.15.0.
    // Those releases stamp storage version 40 like 0.15.x and 0.16.x, yet their catalog has no
    // `graphs` set, so the header layout is the only on-disk signal that tells the two apart.
    bool legacyLayout{false};

    // The `graphs` catalog set and the header format byte were both first released in 0.15.0.
    bool hasGraphCatalogSet() const {
        return storageVersion > StorageVersionInfo::STORAGE_VERSION_40 || !legacyLayout;
    }

    void updateCatalogPageRange(PageManager& pageManager, PageRange newPageRange);
    void freeMetadataPageRange(PageManager& pageManager) const;
    void serialize(common::Serializer& ser) const;

    static DatabaseHeader deserialize(common::Deserializer& deSer);
    static DatabaseHeader createInitialHeader(common::RandomEngine* randomEngine);

    // If we haven't written a header to the database file yet (e.g. if the file is empty) this
    // function will return a nullopt
    static std::optional<DatabaseHeader> readDatabaseHeader(common::FileInfo& dataFileInfo);
};
} // namespace storage
} // namespace lbug
