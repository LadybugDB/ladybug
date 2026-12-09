#include "storage/table/rel_row_lookup_cache.h"

#include <algorithm>
#include <atomic>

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

uint64_t RelRowLookupCache::newTableDataID() {
    static std::atomic<uint64_t> nextID{1};
    return nextID.fetch_add(1, std::memory_order_relaxed);
}

RelRowLookupCache::Entry& RelRowLookupCache::getEntry(uint64_t tableDataID,
    offset_t boundNodeOffset, uint64_t appendVersion) {
    numUses++;
    Entry* leastRecentlyUsed = &entries[0];
    for (auto& entry : entries) {
        if (entry.boundNodeOffset == boundNodeOffset && entry.tableDataID == tableDataID) {
            if (entry.appendVersion != appendVersion) {
                numCachedRows -= entry.rows.size();
                entry = Entry{};
                entry.tableDataID = tableDataID;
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
    leastRecentlyUsed->tableDataID = tableDataID;
    leastRecentlyUsed->boundNodeOffset = boundNodeOffset;
    leastRecentlyUsed->appendVersion = appendVersion;
    leastRecentlyUsed->lastUse = numUses;
    return *leastRecentlyUsed;
}

void RelRowLookupCache::setRows(Entry& entry, std::vector<Row> rows) {
    DASSERT(!entry.built && entry.rows.empty());
    DASSERT(rows.size() <= MAX_NUM_CACHED_ROWS);
    // Evicts the least recently used lists. Their counters restart too, or two large nodes taking
    // turns would each copy and sort its list on every lookup.
    while (numCachedRows + rows.size() > MAX_NUM_CACHED_ROWS) {
        Entry* leastRecentlyUsed = nullptr;
        for (auto& other : entries) {
            if (other.built &&
                (leastRecentlyUsed == nullptr || other.lastUse < leastRecentlyUsed->lastUse)) {
                leastRecentlyUsed = &other;
            }
        }
        if (leastRecentlyUsed == nullptr) {
            break;
        }
        numCachedRows -= leastRecentlyUsed->rows.size();
        leastRecentlyUsed->rows = {};
        leastRecentlyUsed->built = false;
        leastRecentlyUsed->numLookups = 0;
        leastRecentlyUsed->numRowsScanned = 0;
    }
    std::sort(rows.begin(), rows.end(),
        [](const Row& a, const Row& b) { return a.relOffset < b.relOffset; });
    numCachedRows += rows.size();
    entry.rows = std::move(rows);
    entry.built = true;
}

} // namespace storage
} // namespace lbug
