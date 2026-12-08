#pragma once

#include <array>
#include <vector>

#include "common/types/types.h"
#include "storage/enums/csr_node_group_scan_source.h"

namespace lbug {
namespace storage {

// Maps committed rel IDs to their CSR rows for a few recently looked-up bound nodes, so that
// updating or deleting many rels of one node does not rescan its rel list for every rel.
// Owned by a write or recovery transaction. Committed rows keep their positions while it lives:
// checkpoint, the only thing that moves them, waits until no write transaction is active, and
// a rolled-back append only reclaims rows that no other transaction could see. Appends (COPY
// inside the transaction, another writer's commit) bump RelTableData::appendVersion, which
// resets the node's entry. Rows deleted after an entry was built stay in it, so a hit must be
// checked for visibility. Entries are keyed by RelTableData instance, which is one table's storage
// for one direction, not by table ID: table IDs restart in every graph's catalog, and one
// transaction can update several graphs.
class RelRowLookupCache {
public:
    struct Row {
        common::offset_t relOffset;
        common::row_idx_t rowIdx;
        CSRNodeGroupScanSource source;
    };

    struct Entry {
        // 0 for an unused slot; see newTableDataID().
        uint64_t tableDataID = 0;
        common::offset_t boundNodeOffset = common::INVALID_OFFSET;
        uint64_t appendVersion = 0;
        uint64_t lastUse = 0;
        uint64_t numLookups = 0;
        uint64_t numRowsScanned = 0;
        bool built = false;
        bool tooLarge = false;
        // Sorted by relOffset once built.
        std::vector<Row> rows;

        bool shouldBuild() const {
            return !built && !tooLarge && numLookups >= LOOKUPS_BEFORE_BUILD &&
                   numRowsScanned >= ROWS_SCANNED_BEFORE_BUILD;
        }
        const Row* find(common::offset_t relOffset) const;
    };

    // A node's list is copied on its first lookup after at least two lookups have read 64 rows
    // in total. One or two lookups on a large node never pay for a full copy. The row threshold
    // keeps a whole-graph SET over 3 rels per node from copying lists it is done with, while
    // lists of 50 rels and more are still cached.
    static constexpr uint64_t LOOKUPS_BEFORE_BUILD = 2;
    static constexpr uint64_t ROWS_SCANNED_BEFORE_BUILD = 64;
    // Not tuned: covers a statement that alternates between a handful of high-degree nodes,
    // and each lookup checks every slot.
    static constexpr size_t MAX_NUM_ENTRIES = 16;
    // A memory cap, about 48 MB of rows (twice that while a list replaces an evicted one). A
    // node with more rels is marked tooLarge when its copy would pass the cap; that lookup
    // scans twice and later ones scan once.
    static constexpr uint64_t MAX_NUM_CACHED_ROWS = 1 << 21;

    // A process-wide unique ID, never 0, for each RelTableData.
    static uint64_t newTableDataID();

    Entry& getEntry(uint64_t tableDataID, common::offset_t boundNodeOffset, uint64_t appendVersion);
    void setRows(Entry& entry, std::vector<Row> rows);

private:
    std::array<Entry, MAX_NUM_ENTRIES> entries;
    uint64_t numUses = 0;
    uint64_t numCachedRows = 0;
};

} // namespace storage
} // namespace lbug
