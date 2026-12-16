#pragma once

#include "common/mask.h"
#include "roaring.hh"

namespace lbug {
namespace common {

// The mask of a table too large for BitmapSemiMask whose offsets fit 32 bits;
// SemiMaskUtil::createMask picks the class.
class Roaring32BitmapSemiMask final : public SemiMask {
public:
    explicit Roaring32BitmapSemiMask(offset_t maxOffset)
        : SemiMask(maxOffset), roaring(std::make_shared<roaring::Roaring>()) {}

    void mask(offset_t nodeOffset) override {
        if (nodeOffset <= std::numeric_limits<uint32_t>::max()) {
            roaring->add(static_cast<uint32_t>(nodeOffset));
            return;
        }
        if (!overflowRoaring) {
            overflowRoaring = std::make_shared<roaring::Roaring64Map>();
        }
        overflowRoaring->add(nodeOffset);
    }
    void maskMany(std::span<const offset_t> nodeOffsets) override;
    void maskRange(offset_t startNodeOffset, offset_t endNodeOffset) override {
        constexpr uint64_t limit32 =
            static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1;
        if (startNodeOffset < limit32) {
            roaring->addRange(startNodeOffset, std::min<uint64_t>(endNodeOffset, limit32));
        }
        if (endNodeOffset > limit32) {
            if (!overflowRoaring) {
                overflowRoaring = std::make_shared<roaring::Roaring64Map>();
            }
            overflowRoaring->addRange(std::max<uint64_t>(startNodeOffset, limit32), endNodeOffset);
        }
    }

    bool isMasked(offset_t startNodeOffset) override {
        if (startNodeOffset <= std::numeric_limits<uint32_t>::max()) {
            return roaring->contains(static_cast<uint32_t>(startNodeOffset));
        }
        return overflowRoaring != nullptr && overflowRoaring->contains(startNodeOffset);
    }
    sel_t selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
        std::span<const sel_t> positions, sel_t* selected) const override;

    uint64_t getNumMaskedNodes() const override {
        return roaring->cardinality() +
               (overflowRoaring != nullptr ? overflowRoaring->cardinality() : 0);
    }

    offset_vec_t collectMaskedNodes(uint64_t size) const override;

    // include&exclude
    offset_vec_t range(uint32_t start, uint32_t end) override;

    std::shared_ptr<roaring::Roaring> roaring;
    // Lazy 64-bit overflow bitmap for disjoint uncommitted node offsets (>= MAX_NUM_ROWS_IN_TABLE)
    // masked into a 32-bit semi-mask; stays null on committed-only queries.
    std::shared_ptr<roaring::Roaring64Map> overflowRoaring;
};

class Roaring64BitmapSemiMask final : public SemiMask {
public:
    explicit Roaring64BitmapSemiMask(offset_t maxOffset)
        : SemiMask(maxOffset), roaring(std::make_shared<roaring::Roaring64Map>()) {}

    void mask(offset_t nodeOffset) override { roaring->add(nodeOffset); }
    void maskMany(std::span<const offset_t> nodeOffsets) override;
    void maskRange(offset_t startNodeOffset, offset_t endNodeOffset) override {
        roaring->addRange(startNodeOffset, endNodeOffset);
    }

    bool isMasked(offset_t startNodeOffset) override { return roaring->contains(startNodeOffset); }
    sel_t selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
        std::span<const sel_t> positions, sel_t* selected) const override;

    uint64_t getNumMaskedNodes() const override { return roaring->cardinality(); }

    offset_vec_t collectMaskedNodes(uint64_t size) const override;

    // include&exclude
    offset_vec_t range(uint32_t start, uint32_t end) override;

    std::shared_ptr<roaring::Roaring64Map> roaring;
};

} // namespace common
} // namespace lbug
