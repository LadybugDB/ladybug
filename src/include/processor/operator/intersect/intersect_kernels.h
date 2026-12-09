#pragma once

#include <algorithm>
#include <vector>

#include "common/assert.h"
#include "common/types/types.h"
#include <span>

namespace lbug {
namespace processor {

namespace intersect_kernels_detail {

constexpr common::sel_t MIN_GALLOPING_RIGHT_COUNT = 64;
constexpr common::sel_t MIN_GALLOPING_SIZE_RATIO = 8;

// nodeID_t's comparison operators are defined out of line; these inline copies keep them off the
// hot loops.
inline bool isSameNodeID(const common::nodeID_t& left, const common::nodeID_t& right) {
    return left.offset == right.offset && left.tableID == right.tableID;
}

inline bool isBeforeNodeID(const common::nodeID_t& left, const common::nodeID_t& right) {
    return left.tableID < right.tableID ||
           (left.tableID == right.tableID && left.offset < right.offset);
}

inline bool isHomogeneous(const common::nodeID_t* values, common::sel_t count) {
    return count != 0 && values[0].tableID == values[count - 1].tableID;
}

inline common::sel_t lowerBoundOffset(const common::nodeID_t* values, common::sel_t begin,
    common::sel_t end, common::offset_t target) {
    while (begin < end) {
        const auto middle = begin + (end - begin) / 2;
        if (values[middle].offset < target) {
            begin = middle + 1;
        } else {
            end = middle;
        }
    }
    return begin;
}

// Branchless lower bound over offsets, in the style of CRoaring's binarySearch: the caller
// advances the base monotonically, so every probe searches a shrinking suffix. Unlike galloping
// there is no exponential probing phase; each left element pays a full binary search.
inline common::sel_t lowerBoundOffsetBranchless(const common::nodeID_t* values, common::sel_t count,
    common::offset_t target) {
    const auto* base = values;
    auto n = count;
    while (n > 1) {
        const auto half = n >> 1;
        base = (base[half].offset < target) ? &base[half] : base;
        n -= half;
    }
    if (n == 0) {
        return 0;
    }
    return static_cast<common::sel_t>((base[0].offset < target) + (base - values));
}

// CRoaring-style skewed intersection (cf. intersect_skewed_uint16): one branchless binary search
// per left element over the remaining right suffix. Same output contract as the galloping path:
// matches are compacted into left[] and both sides' positions are recorded.
inline common::sel_t intersectSameTableBatchedSearch(common::nodeID_t* left,
    common::sel_t leftCount, const common::nodeID_t* right, common::sel_t rightCount,
    common::sel_t* leftPositions, common::sel_t* rightPositions) {
    common::sel_t rightPosition = 0;
    common::sel_t outputPosition = 0;
    for (common::sel_t leftPosition = 0; leftPosition < leftCount; ++leftPosition) {
        const auto leftNodeID = left[leftPosition];
        rightPosition += lowerBoundOffsetBranchless(right + rightPosition,
            rightCount - rightPosition, leftNodeID.offset);
        if (rightPosition == rightCount) {
            break;
        }
        if (right[rightPosition].offset == leftNodeID.offset) {
            leftPositions[outputPosition] = leftPosition;
            rightPositions[outputPosition] = rightPosition;
            left[outputPosition++] = leftNodeID;
            ++rightPosition;
        }
    }
    return outputPosition;
}

inline common::sel_t intersectSameTableGalloping(common::nodeID_t* left, common::sel_t leftCount,
    const common::nodeID_t* right, common::sel_t rightCount, common::sel_t* leftPositions,
    common::sel_t* rightPositions) {
    common::sel_t leftPosition = 0;
    common::sel_t rightPosition = 0;
    common::sel_t outputPosition = 0;
    while (leftPosition < leftCount && rightPosition < rightCount) {
        const auto leftNodeID = left[leftPosition];
        const auto target = leftNodeID.offset;
        if (right[rightPosition].offset < target) {
            common::sel_t step = 1;
            const auto remaining = rightCount - rightPosition;
            while (step < remaining && right[rightPosition + step].offset < target) {
                step = step > remaining - step ? remaining : step + step;
            }
            const auto begin = std::min(rightPosition + (step >> 1) + 1, rightCount);
            const auto end = std::min(rightPosition + step + 1, rightCount);
            rightPosition = lowerBoundOffset(right, begin, end, target);
            if (rightPosition == rightCount) {
                break;
            }
        }
        if (right[rightPosition].offset == target) {
            leftPositions[outputPosition] = leftPosition;
            rightPositions[outputPosition] = rightPosition;
            left[outputPosition++] = leftNodeID;
            ++rightPosition;
        }
        ++leftPosition;
    }
    return outputPosition;
}

} // namespace intersect_kernels_detail

// Reference merge used for mixed-table lists, balanced lists, and differential tests.
inline common::sel_t intersectNodeIDsScalar(common::nodeID_t* left, common::sel_t leftCount,
    const common::nodeID_t* right, common::sel_t rightCount, common::sel_t* leftPositions,
    common::sel_t* rightPositions) {
    common::sel_t leftPosition = 0;
    common::sel_t rightPosition = 0;
    common::sel_t outputPosition = 0;
    while (leftPosition < leftCount && rightPosition < rightCount) {
        const auto leftNodeID = left[leftPosition];
        const auto rightNodeID = right[rightPosition];
        if (leftNodeID < rightNodeID) {
            ++leftPosition;
        } else if (leftNodeID > rightNodeID) {
            ++rightPosition;
        } else {
            leftPositions[outputPosition] = leftPosition;
            rightPositions[outputPosition] = rightPosition;
            left[outputPosition++] = leftNodeID;
            ++leftPosition;
            ++rightPosition;
        }
    }
    return outputPosition;
}

// Same gating as intersectNodeIDs but uses the CRoaring-style batched binary search for the
// same-table fast path. Exists for differential testing and benchmarking against galloping.
inline common::sel_t intersectNodeIDsBatched(common::nodeID_t* left, common::sel_t leftCount,
    const common::nodeID_t* right, common::sel_t rightCount, common::sel_t* leftPositions,
    common::sel_t* rightPositions) {
    DASSERT(leftCount <= rightCount);
    using namespace intersect_kernels_detail;
    if (leftCount == 0 || rightCount < MIN_GALLOPING_RIGHT_COUNT ||
        rightCount / leftCount < MIN_GALLOPING_SIZE_RATIO || !isHomogeneous(left, leftCount) ||
        !isHomogeneous(right, rightCount) || left[0].tableID != right[0].tableID) {
        return intersectNodeIDsScalar(left, leftCount, right, rightCount, leftPositions,
            rightPositions);
    }
    return intersectSameTableBatchedSearch(left, leftCount, right, rightCount, leftPositions,
        rightPositions);
}

// Selects the skew-aware same-table fast path when it is profitable and otherwise uses the
// reference merge. Both inputs must be sorted by nodeID_t's lexicographic ordering, and leftCount
// must be less than or equal to rightCount. Like the other kernels, it pairs copies of a node ID
// one to one, starting at the first copy on each side; lists with a repeated match need
// RepeatedKeyIntersect.
inline common::sel_t intersectNodeIDs(common::nodeID_t* left, common::sel_t leftCount,
    const common::nodeID_t* right, common::sel_t rightCount, common::sel_t* leftPositions,
    common::sel_t* rightPositions) {
    DASSERT(leftCount <= rightCount);
    using namespace intersect_kernels_detail;
    if (leftCount == 0 || rightCount < MIN_GALLOPING_RIGHT_COUNT ||
        rightCount / leftCount < MIN_GALLOPING_SIZE_RATIO || !isHomogeneous(left, leftCount) ||
        !isHomogeneous(right, rightCount) || left[0].tableID != right[0].tableID) {
        return intersectNodeIDsScalar(left, leftCount, right, rightCount, leftPositions,
            rightPositions);
    }
    return intersectSameTableGalloping(left, leftCount, right, rightCount, leftPositions,
        rightPositions);
}

// Intersects k sorted lists whose node IDs may repeat. A node ID with r_i copies on list i yields
// r_0 * ... * r_(k-1) rows, one per combination of copies. That can exceed any output buffer, so
// rows are emitted in batches.
class RepeatedKeyIntersect {
public:
    // Each list must be sorted by nodeID_t's ordering and hold fewer than 2^32 node IDs.
    void init(std::span<const std::vector<common::nodeID_t>> lists) {
        using intersect_kernels_detail::isSameNodeID;
        numLists = static_cast<uint32_t>(lists.size());
        DASSERT(numLists >= 2);
        reset();
        offsetsInRuns.assign(numLists, 0);
        cursors.assign(numLists, 0);
        const auto& firstList = lists[0];
        common::sel_t position = 0;
        while (position < firstList.size()) {
            const auto key = firstList[position];
            const auto firstRunEnd = runEnd(firstList, position);
            bool isOnEveryList = true;
            for (auto i = 1u; i < numLists; ++i) {
                const auto& list = lists[i];
                auto& cursor = cursors[i];
                cursor = seek(list, cursor, key);
                if (cursor == list.size()) {
                    return;
                }
                if (!isSameNodeID(list[cursor], key)) {
                    isOnEveryList = false;
                    break;
                }
            }
            if (isOnEveryList) {
                keys.push_back(key);
                runStarts.push_back(position);
                runLengths.push_back(firstRunEnd - position);
                for (auto i = 1u; i < numLists; ++i) {
                    const auto end = runEnd(lists[i], cursors[i]);
                    runStarts.push_back(cursors[i]);
                    runLengths.push_back(end - cursors[i]);
                    cursors[i] = end;
                }
            }
            position = firstRunEnd;
        }
    }

    bool hasMoreRows() const { return keyIdx < keys.size(); }

    // Writes up to maxRows rows: the node ID into keysOut and, for list i, the position of the
    // row's copy into positionsOut[i]. Returns the number of rows written.
    common::sel_t emitRows(common::nodeID_t* keysOut, std::span<common::sel_t* const> positionsOut,
        common::sel_t maxRows) {
        DASSERT(positionsOut.size() == numLists);
        common::sel_t numRows = 0;
        while (numRows < maxRows && hasMoreRows()) {
            const auto* starts = &runStarts[keyIdx * numLists];
            const auto* lengths = &runLengths[keyIdx * numLists];
            keysOut[numRows] = keys[keyIdx];
            for (auto i = 0u; i < numLists; ++i) {
                positionsOut[i][numRows] = starts[i] + offsetsInRuns[i];
            }
            ++numRows;
            // Step to the next combination, the last list's copy changing fastest.
            for (auto i = numLists; i-- > 0;) {
                if (++offsetsInRuns[i] < lengths[i]) {
                    break;
                }
                offsetsInRuns[i] = 0;
                if (i == 0) {
                    ++keyIdx;
                }
            }
        }
        return numRows;
    }

    void reset() {
        keys.clear();
        runStarts.clear();
        runLengths.clear();
        keyIdx = 0;
    }

private:
    // First position from `from` on whose node ID is not before key. Gallops, so the first list,
    // which is the shortest, skips through long lists in logarithmic steps. Unlike
    // intersectSameTableGalloping it compares whole node IDs, so lists may mix tables.
    static common::sel_t seek(const std::vector<common::nodeID_t>& list, common::sel_t from,
        const common::nodeID_t& key) {
        using intersect_kernels_detail::isBeforeNodeID;
        common::sel_t step = 1;
        while (from + step < list.size() && isBeforeNodeID(list[from + step], key)) {
            step *= 2;
        }
        const auto size = static_cast<common::sel_t>(list.size());
        const auto begin = list.begin() + std::min<common::sel_t>(from + step / 2, size);
        const auto end = list.begin() + std::min<common::sel_t>(from + step + 1, size);
        return static_cast<common::sel_t>(
            std::lower_bound(begin, end, key, isBeforeNodeID) - list.begin());
    }

    static common::sel_t runEnd(const std::vector<common::nodeID_t>& list, common::sel_t start) {
        using intersect_kernels_detail::isSameNodeID;
        auto end = start + 1;
        while (end < list.size() && isSameNodeID(list[end], list[start])) {
            ++end;
        }
        return end;
    }

    uint32_t numLists = 0;
    // Node IDs on every list; runStarts and runLengths hold numLists entries per node ID.
    std::vector<common::nodeID_t> keys;
    std::vector<common::sel_t> runStarts;
    std::vector<common::sel_t> runLengths;
    // Next row to emit: keys[keyIdx] with copy offsetsInRuns[i] of its run on list i.
    uint64_t keyIdx = 0;
    std::vector<common::sel_t> offsetsInRuns;
    std::vector<common::sel_t> cursors;
};

} // namespace processor
} // namespace lbug
