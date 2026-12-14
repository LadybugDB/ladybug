#include "common/roaring_mask.h"

namespace lbug {
namespace common {

offset_vec_t Roaring32BitmapSemiMask::collectMaskedNodes(uint64_t size) const {
    offset_vec_t result;
    result.reserve(size);
    auto it = roaring->begin();
    for (; it != roaring->end(); it++) {
        auto value = *it;
        result.push_back(value);
        if (result.size() == size) {
            break;
        }
    }
    return result;
}

offset_vec_t Roaring32BitmapSemiMask::range(uint32_t start, uint32_t end) {
    auto it = roaring->begin();
    it.move_equalorlarger(start);
    offset_vec_t ans;
    for (; it != roaring->end(); it++) {
        auto value = *it;
        if (value >= end) {
            break;
        }
        ans.push_back(value);
    }
    return ans;
}

template<class IS_MASKED>
static sel_t selectPositions(table_id_t tableID, const nodeID_t* nodeIDs,
    std::span<const sel_t> positions, sel_t* selected, IS_MASKED isMasked) {
    sel_t numSelected = 0;
    // `selected` may be the buffer under `positions`: an entry is read before any write that
    // can reach it, since numSelected never passes the read index.
    for (const auto pos : positions) {
        const auto& nodeID = nodeIDs[pos];
        selected[numSelected] = pos;
        numSelected += nodeID.tableID != tableID || isMasked(nodeID.offset);
    }
    return numSelected;
}

// A bulk context remembers the container of the last offset, so a run of offsets within one
// container (65,536 offsets) skips the search for it. The casts lose nothing:
// SemiMaskUtil::createMask picks this class for a table whose offsets fit 32 bits.
void Roaring32BitmapSemiMask::maskMany(std::span<const offset_t> nodeOffsets) {
    roaring::BulkContext context;
    for (const auto offset : nodeOffsets) {
        roaring->addBulk(context, static_cast<uint32_t>(offset));
    }
}

sel_t Roaring32BitmapSemiMask::selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
    std::span<const sel_t> positions, sel_t* selected) const {
    if (positions.size() == 1) {
        // A single lookup has no earlier container to reuse, and a rel scan under a flat
        // pipeline asks for one neighbour at a time.
        return selectPositions(tableID, nodeIDs, positions, selected,
            [&](offset_t offset) { return roaring->contains(static_cast<uint32_t>(offset)); });
    }
    roaring::BulkContext context;
    return selectPositions(tableID, nodeIDs, positions, selected, [&](offset_t offset) {
        return roaring->containsBulk(context, static_cast<uint32_t>(offset));
    });
}

offset_vec_t Roaring64BitmapSemiMask::collectMaskedNodes(uint64_t size) const {
    offset_vec_t result;
    result.reserve(size);
    auto it = roaring->begin();
    for (; it != roaring->end(); it++) {
        auto value = *it;
        result.push_back(value);
        if (result.size() == size) {
            break;
        }
    }
    return result;
}

offset_vec_t Roaring64BitmapSemiMask::range(uint32_t start, uint32_t end) {
    auto it = roaring->begin();
    it.move_equalorlarger(start);
    offset_vec_t ans;
    for (; it != roaring->end(); it++) {
        auto value = *it;
        if (value >= end) {
            break;
        }
        ans.push_back(value);
    }
    return ans;
}

void Roaring64BitmapSemiMask::maskMany(std::span<const offset_t> nodeOffsets) {
    roaring->addMany(nodeOffsets.size(), nodeOffsets.data());
}

sel_t Roaring64BitmapSemiMask::selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
    std::span<const sel_t> positions, sel_t* selected) const {
    return selectPositions(tableID, nodeIDs, positions, selected,
        [&](offset_t offset) { return roaring->contains(offset); });
}

} // namespace common
} // namespace lbug
