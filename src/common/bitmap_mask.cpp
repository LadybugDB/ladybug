#include "common/bitmap_mask.h"

#include <algorithm>
#include <array>
#include <atomic>

#include <bit>

namespace lbug {
namespace common {

using word_t = std::atomic<uint64_t>;
using chunk_ptr_t = std::atomic<word_t*>;

// Of an offset's 32 bits, the top 9 pick a table of chunks, the next 9 a chunk of the table,
// and the low 14 a bit of the chunk. A chunk takes 2 KB and a table 4 KB.
static constexpr uint64_t NUM_OFFSETS = uint64_t{1} << 32;
static constexpr uint64_t CHUNK_SIZE_LOG2 = 14;
static constexpr uint64_t CHUNK_SIZE = uint64_t{1} << CHUNK_SIZE_LOG2;
static constexpr uint64_t NUM_WORDS_PER_CHUNK = CHUNK_SIZE / 64;
static constexpr uint64_t NUM_CHUNKS_PER_TABLE = 512;
static constexpr uint64_t TABLE_SIZE = CHUNK_SIZE * NUM_CHUNKS_PER_TABLE;
static constexpr uint64_t NUM_TABLES = NUM_OFFSETS / TABLE_SIZE;

static uint64_t tableIdx(uint64_t offset) {
    return offset / TABLE_SIZE;
}
static uint64_t chunkIdxInTable(uint64_t offset) {
    return offset / CHUNK_SIZE % NUM_CHUNKS_PER_TABLE;
}
static uint64_t wordIdxInChunk(uint64_t offset) {
    return offset % CHUNK_SIZE / 64;
}

// Returns the array that `slot` points to. A slot that points to none gets a zeroed array of
// `size` entries first; several threads may ask for it at once.
template<class T>
static T* getOrCreate(std::atomic<T*>& slot, uint64_t size) {
    auto array = slot.load(std::memory_order_acquire);
    if (array != nullptr) {
        return array;
    }
    auto created = std::make_unique<T[]>(size);
    if (slot.compare_exchange_strong(array, created.get())) {
        return created.release();
    }
    // Another thread created the array first.
    return array;
}

struct BitmapSemiMask::Bits {
    ~Bits() {
        for (auto& slot : tables) {
            const auto table = slot.load(std::memory_order_relaxed);
            if (table == nullptr) {
                continue;
            }
            for (uint64_t i = 0; i < NUM_CHUNKS_PER_TABLE; i++) {
                delete[] table[i].load(std::memory_order_relaxed);
            }
            delete[] table;
        }
    }

    // nullptr when no node of the offset's chunk is masked.
    const word_t* getChunk(uint64_t offset) const {
        const auto table = tables[tableIdx(offset)].load(std::memory_order_acquire);
        return table == nullptr ? nullptr :
                                  table[chunkIdxInTable(offset)].load(std::memory_order_acquire);
    }
    word_t& getOrCreateWord(uint32_t offset) {
        const auto table = getOrCreate(tables[tableIdx(offset)], NUM_CHUNKS_PER_TABLE);
        const auto chunk = getOrCreate(table[chunkIdxInTable(offset)], NUM_WORDS_PER_CHUNK);
        return chunk[wordIdxInChunk(offset)];
    }

    bool isMasked(uint32_t offset) const {
        const auto chunk = getChunk(offset);
        return chunk != nullptr &&
               (chunk[wordIdxInChunk(offset)].load(std::memory_order_relaxed) >> (offset % 64) & 1);
    }

    // Calls func(offset) for the masked offsets of [start, end) in order, until it returns false.
    template<class FUNC>
    void forEachMasked(uint64_t start, uint64_t end, FUNC func) const {
        end = std::min(end, NUM_OFFSETS);
        while (start < end) {
            if (tables[tableIdx(start)].load(std::memory_order_acquire) == nullptr) {
                start = (tableIdx(start) + 1) * TABLE_SIZE;
                continue;
            }
            const auto chunkStart = start - start % CHUNK_SIZE;
            const auto chunkEnd = std::min(end, chunkStart + CHUNK_SIZE);
            const auto chunk = getChunk(start);
            if (chunk != nullptr &&
                !forEachMaskedInChunk(chunk, chunkStart, start, chunkEnd, func)) {
                return;
            }
            start = chunkEnd;
        }
    }

    // forEachMasked() for a non-empty [start, end) within the chunk that starts at chunkStart.
    // Returns false once func does.
    template<class FUNC>
    static bool forEachMaskedInChunk(const word_t* chunk, uint64_t chunkStart, uint64_t start,
        uint64_t end, FUNC func) {
        const auto firstWord = (start - chunkStart) / 64;
        const auto lastWord = (end - 1 - chunkStart) / 64;
        for (auto i = firstWord; i <= lastWord; i++) {
            auto word = chunk[i].load(std::memory_order_relaxed);
            if (i == firstWord) {
                word &= ~uint64_t{0} << (start % 64);
            }
            if (i == lastWord && end % 64 != 0) {
                word &= (uint64_t{1} << (end % 64)) - 1;
            }
            for (; word != 0; word &= word - 1) {
                if (!func(chunkStart + i * 64 + std::countr_zero(word))) {
                    return false;
                }
            }
        }
        return true;
    }

    std::array<std::atomic<chunk_ptr_t*>, NUM_TABLES> tables{};
    std::atomic<uint64_t> numMasked{0};
};

BitmapSemiMask::BitmapSemiMask(offset_t maxOffset)
    : SemiMask(maxOffset), bits{std::make_shared<Bits>()} {}

void BitmapSemiMask::maskMany(std::span<const offset_t> nodeOffsets) {
    uint64_t numNewlyMasked = 0;
    for (const auto offset : nodeOffsets) {
        auto& word = bits->getOrCreateWord(static_cast<uint32_t>(offset));
        const auto bit = uint64_t{1} << (offset % 64);
        // A node that is masked already costs a read, which leaves the word's cache line with
        // the other threads.
        if ((word.load(std::memory_order_relaxed) & bit) == 0) {
            numNewlyMasked += (word.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
        }
    }
    bits->numMasked.fetch_add(numNewlyMasked, std::memory_order_relaxed);
}

void BitmapSemiMask::maskRange(offset_t startNodeOffset, offset_t endNodeOffset) {
    uint64_t numNewlyMasked = 0;
    const auto end = std::min(endNodeOffset, NUM_OFFSETS);
    for (auto offset = startNodeOffset; offset < end;) {
        const auto numBits = std::min<uint64_t>(64 - offset % 64, end - offset);
        const auto wordBits = (numBits == 64 ? ~uint64_t{0} : (uint64_t{1} << numBits) - 1)
                              << (offset % 64);
        auto& word = bits->getOrCreateWord(static_cast<uint32_t>(offset));
        numNewlyMasked +=
            std::popcount(wordBits & ~word.fetch_or(wordBits, std::memory_order_relaxed));
        offset += numBits;
    }
    bits->numMasked.fetch_add(numNewlyMasked, std::memory_order_relaxed);
}

bool BitmapSemiMask::isMasked(offset_t startNodeOffset) {
    return bits->isMasked(static_cast<uint32_t>(startNodeOffset));
}

sel_t BitmapSemiMask::selectMasked(table_id_t tableID, const nodeID_t* nodeIDs,
    std::span<const sel_t> positions, sel_t* selected) const {
    return selectPositions(tableID, nodeIDs, positions, selected,
        [&](offset_t offset) { return bits->isMasked(static_cast<uint32_t>(offset)); });
}

uint64_t BitmapSemiMask::getNumMaskedNodes() const {
    return bits->numMasked.load(std::memory_order_relaxed);
}

offset_vec_t BitmapSemiMask::collectMaskedNodes(uint64_t size) const {
    offset_vec_t result;
    result.reserve(size);
    bits->forEachMasked(0, NUM_OFFSETS, [&](offset_t offset) {
        result.push_back(offset);
        return result.size() != size;
    });
    return result;
}

offset_vec_t BitmapSemiMask::range(uint32_t start, uint32_t end) {
    offset_vec_t result;
    bits->forEachMasked(start, end, [&](offset_t offset) {
        result.push_back(offset);
        return true;
    });
    return result;
}

} // namespace common
} // namespace lbug
