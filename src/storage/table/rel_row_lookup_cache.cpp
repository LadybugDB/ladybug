#include "storage/table/rel_row_lookup_cache.h"

#include <algorithm>

#include "common/assert.h"

using namespace lbug::common;

namespace lbug {
namespace storage {

const RelRowLookupCache::Row* RelRowLookupCache::Entry::find(offset_t relOffset) const {
    const auto it = std::lower_bound(rows.begin(), rows.end(), relOffset,
        [](const Row& row, offset_t offset) { return row.relOffset < offset; });
    if (it == rows.end() || it->relOffset != relOffset) {
        return nullptr;
    }
    return &*it;
}

RelRowLookupCache::Entry& RelRowLookupCache::getEntry(table_id_t tableID,
    RelDataDirection direction, offset_t boundNodeOffset, uint64_t appendVersion) {
    numUses++;
    Entry* leastRecentlyUsed = &entries[0];
    for (auto& entry : entries) {
        if (entry.boundNodeOffset == boundNodeOffset && entry.tableID == tableID &&
            entry.direction == direction) {
            if (entry.appendVersion != appendVersion) {
                numCachedRows -= entry.rows.size();
                entry = Entry{};
                entry.tableID = tableID;
                entry.direction = direction;
                entry.boundNodeOffset = boundNodeOffset;
                entry.appendVersion = appendVersion;
            }
            entry.lastUse = numUses;
            return entry;
        }
        if (entry.lastUse < leastRecentlyUsed->lastUse) {
            leastRecentlyUsed = &entry;
        }
    }
    numCachedRows -= leastRecentlyUsed->rows.size();
    *leastRecentlyUsed = Entry{};
    leastRecentlyUsed->tableID = tableID;
    leastRecentlyUsed->direction = direction;
    leastRecentlyUsed->boundNodeOffset = boundNodeOffset;
    leastRecentlyUsed->appendVersion = appendVersion;
    leastRecentlyUsed->lastUse = numUses;
    return *leastRecentlyUsed;
}

void RelRowLookupCache::setRows(Entry& entry, std::vector<Row> rows) {
    DASSERT(rows.size() <= MAX_NUM_CACHED_ROWS);
    // Evicted lists keep their entry's counters, so the node's next lookup copies it again.
    for (auto& other : entries) {
        if (numCachedRows + rows.size() <= MAX_NUM_CACHED_ROWS) {
            break;
        }
        if (&other != &entry && other.built) {
            numCachedRows -= other.rows.size();
            other.rows = {};
            other.built = false;
        }
    }
    std::sort(rows.begin(), rows.end(),
        [](const Row& a, const Row& b) { return a.relOffset < b.relOffset; });
    numCachedRows += rows.size();
    entry.rows = std::move(rows);
    entry.built = true;
}

} // namespace storage
} // namespace lbug
