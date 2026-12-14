#pragma once

#include <memory>

#include "common/mask.h"

namespace lbug {
namespace common {

// A mask that keeps one bit per node, in chunks that are allocated when a node of theirs is
// first masked. SemiMaskUtil::createMask picks it for a table of at most MAX_NUM_NODES nodes.
//
// The mask of a cached plan outlives the size its table had, so the bitmap holds any offset
// that fits 32 bits. Each chunk of 16,384 offsets that it touches takes 2 KB. Every mask holds
// 4 KB of table pointers, and the first masked node of a range of 2^23 offsets adds 4 KB of
// chunk pointers. Offsets >= 2^32 (e.g., disjoint uncommitted node offsets >=
// MAX_NUM_ROWS_IN_TABLE) are stored in a lazy 64-bit overflow bitmap that stays null on
// committed-only queries.
//
// Several threads may mask nodes at once. Reading the mask while a thread masks is not safe.
class BitmapSemiMask final : public SemiMask {
public:
    // The chunks of a table of this size take 32 MB.
    static constexpr uint64_t MAX_NUM_NODES = uint64_t{1} << 28;

    static bool fits(offset_t maxOffset) { return maxOffset <= MAX_NUM_NODES; }

    explicit BitmapSemiMask(offset_t maxOffset);

    void mask(offset_t nodeOffset) override { maskMany({&nodeOffset, 1}); }
    void maskMany(std::span<const offset_t> nodeOffsets) override;
    void maskRange(offset_t startNodeOffset, offset_t endNodeOffset) override;

    bool isMasked(offset_t startNodeOffset) override;
    sel_t selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
        std::span<const sel_t> positions, sel_t* selected) const override;

    uint64_t getNumMaskedNodes() const override;

    offset_vec_t collectMaskedNodes(uint64_t size) const override;

    // include&exclude
    offset_vec_t range(uint32_t start, uint32_t end) override;

    // Replaces this mask's nodes by those of `other`, and makes the two one mask: a node masked
    // in either from now on is masked in both.
    void shareBitsOf(const BitmapSemiMask& other) { bits = other.bits; }

private:
    struct Bits;
    std::shared_ptr<Bits> bits;
};

} // namespace common
} // namespace lbug
