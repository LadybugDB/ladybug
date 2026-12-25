#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

#include "common/api.h"

namespace lbug {
namespace storage {

using storage_version_t = uint64_t;

struct StorageVersionInfo {
    // Storage version 40 spans 0.12.0 to 0.16.1. The layout changed once inside it: 0.15.0 added
    // the `graphs` catalog set and the header format byte without a version bump, so readers tell
    // the two apart by that byte (see DatabaseHeader::hasGraphCatalogSet). The byte describes the
    // header, not the catalog: 0.15.x and 0.16.x rewrite the header at every checkpoint but the
    // catalog only when it changed, so a file from an older release that they checkpointed
    // without a catalog change has the byte and still no `graphs` set.
    static constexpr storage_version_t STORAGE_VERSION_40 = 40;
    // Storage version 41 adds the table storage FORMAT field to catalog entries (enum encoding).
    static constexpr storage_version_t STORAGE_VERSION_41 = 41;
    // Storage version 42 adds per-FROM/TO relationship multiplicity to rel table catalog info.
    static constexpr storage_version_t STORAGE_VERSION_42 = 42;
    // Storage version 43 adds optional node-table sorted-by catalog metadata.
    static constexpr storage_version_t STORAGE_VERSION_43 = 43;
    // Storage version 44 adds the optional CSR (csr_index) flag and its changeEpoch watermark to
    // node-table sorted-by catalog metadata.
    static constexpr storage_version_t STORAGE_VERSION_44 = 44;
    // Storage version 45 adds the optional CSR sorted-by-dest flag and its changeEpoch watermark
    // to rel-table (rel group) catalog metadata.
    static constexpr storage_version_t STORAGE_VERSION_45 = 45;
    // Storage version 46 adds PostgreSQL-style table partitioning metadata (RANGE/HASH partition
    // key + per-partition subgraph node-table back-references) to node table catalog entries.
    static constexpr storage_version_t STORAGE_VERSION_46 = 46;
    // Storage version 47 adds LIST partitioning: the parent node-table entry persists the
    // encoded-key -> child table id map for its dynamically created list partitions.
    static constexpr storage_version_t STORAGE_VERSION_47 = 47;
    // Storage version 48 adds column min/max to table stats for range-selectivity
    // estimation. Older files have no min/max bytes; readers must leave min/max unset.
    static constexpr storage_version_t STORAGE_VERSION_48 = 48;
    // Storage version 49 adds the child-side copy of the parent's encoded LIST key to
    // partition-child node table catalog entries, so WAL replay can restore the parent's
    // key -> child map. Older files have no key bytes; replayed LIST children stay
    // unkeyed.
    static constexpr storage_version_t STORAGE_VERSION_49 = 49;
    // Storage version 50 adds a persisted external format name (e.g. "lance") alongside
    // the generic StorageFormat::EXTERNAL on node/rel-group catalog entries, so extension
    // formats no longer need core changes.
    static constexpr storage_version_t STORAGE_VERSION_50 = 50;
    // Storage version 51 uses the high bit of the serialized partition method to record
    // enforced write constraints. Legacy parents remain ineligible for partition pruning.
    static constexpr storage_version_t STORAGE_VERSION_51 = 51;
    // Storage version 52 adds the UNIQUE constraint catalog set. Older files have no
    // constraint entries; readers must use an empty set.
    static constexpr storage_version_t STORAGE_VERSION_52 = 52;
    // Storage version 53 adds the daily RANGE partition method. It uses the existing
    // encoded-key directory to persist each materialized day and its child table ID.
    static constexpr storage_version_t STORAGE_VERSION_53 = 53;
    // Storage version 54 adds ART indexes backing UNIQUE constraints to StorageManager metadata.
    // Older files have no constraint index entries; readers rebuild missing constraint indexes on
    // open.
    static constexpr storage_version_t STORAGE_VERSION_54 = 54;
    // Storage version 55 adds a byte-length-prefixed trailer to IndexHolder (starting with owned
    // raw PageRanges) so unloaded extension indexes that own raw pages can reclaim storage cleanly
    // when dropped, and future IndexHolder metadata can be appended without another version bump.
    static constexpr storage_version_t STORAGE_VERSION_55 = 55;

    static std::unordered_map<std::string, storage_version_t> getStorageVersionInfo() {
        return {{"0.12.0", STORAGE_VERSION_40}, {"0.12.2", STORAGE_VERSION_40},
            {"0.13.0", STORAGE_VERSION_40}, {"0.13.1", STORAGE_VERSION_40},
            {"0.14.0", STORAGE_VERSION_40}, {"0.14.1", STORAGE_VERSION_40},
            {"0.15.0", STORAGE_VERSION_40}, {"0.15.1", STORAGE_VERSION_40},
            {"0.15.2", STORAGE_VERSION_40}, {"0.15.3", STORAGE_VERSION_40},
            {"0.15.4", STORAGE_VERSION_40}, {"0.16.0", STORAGE_VERSION_40},
            {"0.16.1", STORAGE_VERSION_40}, {"0.17.0", STORAGE_VERSION_41},
            {"0.17.1", STORAGE_VERSION_41}, {"0.18.0", STORAGE_VERSION_42},
            {"0.18.1", STORAGE_VERSION_42}, {"0.19.0", STORAGE_VERSION_43},
            {"0.19.1", STORAGE_VERSION_43}, {"0.20.0", STORAGE_VERSION_47},
            {"0.20.1", STORAGE_VERSION_47}, {"0.20.2", STORAGE_VERSION_47},
            {"0.21.0", STORAGE_VERSION_47}, {"0.21.1", STORAGE_VERSION_47},
            {"0.21.2", STORAGE_VERSION_47}, {"0.22.0", STORAGE_VERSION_49},
            {"0.22.1", STORAGE_VERSION_49}, {"0.23.0", STORAGE_VERSION_53},
            {"0.23.1", STORAGE_VERSION_53}, {"0.24.0", STORAGE_VERSION_55},
            {"0.24.1", STORAGE_VERSION_55}, {"0.25.0", STORAGE_VERSION_55}};
    }

    static LBUG_API storage_version_t getStorageVersion();
    static bool canReadStorageVersion(storage_version_t storageVersion) {
        return storageVersion == STORAGE_VERSION_40 || storageVersion == STORAGE_VERSION_41 ||
               storageVersion == STORAGE_VERSION_42 || storageVersion == STORAGE_VERSION_43 ||
               storageVersion == STORAGE_VERSION_44 || storageVersion == STORAGE_VERSION_45 ||
               storageVersion == STORAGE_VERSION_46 || storageVersion == STORAGE_VERSION_47 ||
               storageVersion == STORAGE_VERSION_48 || storageVersion == STORAGE_VERSION_49 ||
               storageVersion == STORAGE_VERSION_50 || storageVersion == STORAGE_VERSION_51 ||
               storageVersion == STORAGE_VERSION_52 || storageVersion == STORAGE_VERSION_53 ||
               storageVersion == STORAGE_VERSION_54 || storageVersion == getStorageVersion();
    }

    static constexpr const char* MAGIC_BYTES = "LBUG";
};

} // namespace storage
} // namespace lbug
