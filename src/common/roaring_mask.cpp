#include "common/roaring_mask.h"

namespace lbug {
namespace common {

template<class BITMAP, class VALUE>
static offset_t findValue(const BITMAP& bitmap, VALUE from,
    const std::function<bool(offset_t)>& matches) {
    auto it = bitmap.begin();
    if (!it.move_equalorlarger(from)) {
        return INVALID_OFFSET;
    }
    for (const auto end = bitmap.end(); it != end; ++it) {
        if (matches(*it)) {
            return *it;
        }
    }
    return INVALID_OFFSET;
}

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

offset_t Roaring32BitmapSemiMask::findMaskedNode(offset_t from,
    const std::function<bool(offset_t)>& matches) const {
    if (from > UINT32_MAX) {
        return INVALID_OFFSET;
    }
    return findValue(*roaring, static_cast<uint32_t>(from), matches);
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

offset_t Roaring64BitmapSemiMask::findMaskedNode(offset_t from,
    const std::function<bool(offset_t)>& matches) const {
    return findValue(*roaring, from, matches);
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

} // namespace common
} // namespace lbug
