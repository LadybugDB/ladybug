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
            return result;
        }
    }
    if (overflowRoaring != nullptr) {
        for (auto ovIt = overflowRoaring->begin(); ovIt != overflowRoaring->end(); ovIt++) {
            result.push_back(*ovIt);
            if (result.size() == size) {
                break;
            }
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

// A bulk context remembers the container of the last offset, so a run of offsets within one
// container (65,536 offsets) skips the search for it. Disjoint uncommitted node offsets above
// uint32_t::max() are routed into the lazy 64-bit overflowRoaring bitmap.
void Roaring32BitmapSemiMask::maskMany(std::span<const offset_t> nodeOffsets) {
    roaring::BulkContext context;
    for (const auto offset : nodeOffsets) {
        if (offset <= std::numeric_limits<uint32_t>::max()) {
            roaring->addBulk(context, static_cast<uint32_t>(offset));
        } else {
            if (!overflowRoaring) {
                overflowRoaring = std::make_shared<roaring::Roaring64Map>();
            }
            overflowRoaring->add(offset);
        }
    }
}

sel_t Roaring32BitmapSemiMask::selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
    std::span<const sel_t> positions, sel_t* selected) const {
    if (positions.size() == 1) {
        // A single lookup has no earlier container to reuse, and a rel scan under a flat
        // pipeline asks for one neighbour at a time.
        return selectPositions(tableID, nodeIDs, positions, selected, [&](offset_t offset) {
            if (offset <= std::numeric_limits<uint32_t>::max()) {
                return roaring->contains(static_cast<uint32_t>(offset));
            }
            return overflowRoaring != nullptr && overflowRoaring->contains(offset);
        });
    }
    roaring::BulkContext context;
    return selectPositions(tableID, nodeIDs, positions, selected, [&](offset_t offset) {
        if (offset <= std::numeric_limits<uint32_t>::max()) {
            return roaring->containsBulk(context, static_cast<uint32_t>(offset));
        }
        return overflowRoaring != nullptr && overflowRoaring->contains(offset);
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
