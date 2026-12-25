#pragma once

#include "util.hpp"
#include "s_sequence.hpp"

// #include "immintrin.h"

namespace sliced {

/* cardinality must be less than 32 */
inline bool sparse_block_contains(uint8_t const* begin, int cardinality,
                                  uint32_t value) {
    // all the values at once: no branch that depends on the data
    const uint32_t equal = _mm256_movemask_epi8(
        _mm256_cmpeq_epi8(_mm256_set1_epi8(value),
                          _mm256_loadu_si256((__m256i const*)begin)));
    return (equal & ((uint32_t(1) << cardinality) - 1)) != 0;
}

inline bool contains_sparse_chunk(uint8_t const* begin, int blocks,
                                  uint32_t value) {
    assert(blocks >= 1 and blocks <= 256);
    uint8_t const* data = begin + blocks * 2;
    uint8_t const* end = data;
    const uint32_t block_id = value >> 8;
#if SLICED_AVX512
    find_block(begin, blocks, data, block_id);
#else
    seek_block(begin, end, data, block_id);
#endif
    /*
        Whether the chunk has the block, and of which type, cannot be
        predicted: both tests are done, also if there is no block (then they
        read some bytes that are not of a block, which is safe), and the
        answer is selected at the end.
    */
    const bool found = (begin != end) & (*begin == block_id);
    const int c = *(begin + 1) + 1;
    const bool is_list = c < 31;
    value &= 255;
    const bool in_list = sparse_block_contains(data, is_list ? c : 0, value);
    const bool in_bitmap =
        bitmap_contains(reinterpret_cast<uint64_t const*>(data), value);
    return found & (is_list ? in_list : in_bitmap);
}

inline bool s_sequence::contains(uint32_t value) const {
    auto it = begin();
    uint32_t chunk_id = value >> 16;
    it.skip_to_value(chunk_id);
    if (it.id() == chunk_id) {
        value &= 0xFFFF;
        switch (it.type()) {
            case type::sparse:
                return contains_sparse_chunk(it.data, it.blocks(), value);
            case type::dense:
                return bitmap_contains(
                    reinterpret_cast<uint64_t const*>(it.data), value);
            case type::full:
                return true;
            default:
                assert(false);
                __builtin_unreachable();
        }
    }
    return false;
}

}  // namespace sliced