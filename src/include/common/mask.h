#pragma once

#include "common/types/types.h"
#include <span>

namespace lbug {
namespace common {

// Note that a mask is NOT thread-safe, unless its class says what several threads may do at once.
class SemiMask {
public:
    explicit SemiMask(offset_t maxOffset) : maxOffset{maxOffset}, enabled{false} {}

    virtual ~SemiMask() = default;

    virtual void mask(offset_t nodeOffset) = 0;
    virtual void maskRange(offset_t startNodeOffset, offset_t endNodeOffset) = 0;

    virtual bool isMasked(offset_t startNodeOffset) = 0;

    // include&exclude
    virtual offset_vec_t range(uint32_t start, uint32_t end) = 0;

    virtual uint64_t getNumMaskedNodes() const = 0;

    virtual offset_vec_t collectMaskedNodes(uint64_t size) const = 0;

    offset_t getMaxOffset() const { return maxOffset; }

    bool isEnabled() const { return enabled; }
    void enable() { enabled = true; }

    // The bulk forms of mask() and isMasked(). They are declared after every other virtual
    // function, so the earlier ones keep their vtable slots for extensions built before these.

    // Masks every offset of nodeOffsets. Costs less than a mask() call per offset when
    // consecutive offsets are close to each other.
    virtual void maskMany(std::span<const offset_t> nodeOffsets) = 0;
    // Copies to `selected`, in order, the entries of `positions` whose node in `nodeIDs` is
    // masked, and returns how many there are. This mask covers the nodes of `tableID`: a node
    // of another table is kept. `selected` may be the buffer that `positions` views.
    virtual sel_t selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
        std::span<const sel_t> positions, sel_t* selected) const = 0;

protected:
    // selectMasked() over isMasked(offset), a mask's own lookup.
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

private:
    offset_t maxOffset;
    bool enabled;
};

struct SemiMaskUtil {
    LBUG_API static std::unique_ptr<SemiMask> createMask(offset_t maxOffset);
};

class NodeOffsetMaskMap {
public:
    NodeOffsetMaskMap() = default;

    offset_t getNumMaskedNode() const;

    void addMask(table_id_t tableID, std::unique_ptr<SemiMask> mask) {
        DASSERT(!maskMap.contains(tableID));
        maskMap.insert({tableID, std::move(mask)});
    }

    table_id_map_t<SemiMask*> getMasks() const {
        table_id_map_t<SemiMask*> result;
        for (auto& [tableID, mask] : maskMap) {
            result.emplace(tableID, mask.get());
        }
        return result;
    }

    bool containsTableID(table_id_t tableID) const { return maskMap.contains(tableID); }
    SemiMask* getOffsetMask(table_id_t tableID) const {
        DASSERT(containsTableID(tableID));
        return maskMap.at(tableID).get();
    }

    void pin(table_id_t tableID) {
        if (maskMap.contains(tableID)) {
            pinnedMask = maskMap.at(tableID).get();
        } else {
            pinnedMask = nullptr;
        }
    }
    bool hasPinnedMask() const { return pinnedMask != nullptr; }
    SemiMask* getPinnedMask() const { return pinnedMask; }

    bool valid(offset_t offset) const {
        DASSERT(pinnedMask != nullptr);
        return pinnedMask->isMasked(offset);
    }
    bool valid(nodeID_t nodeID) const {
        DASSERT(maskMap.contains(nodeID.tableID));
        return maskMap.at(nodeID.tableID)->isMasked(nodeID.offset);
    }

private:
    table_id_map_t<std::unique_ptr<SemiMask>> maskMap;
    SemiMask* pinnedMask = nullptr;
};

} // namespace common
} // namespace lbug
