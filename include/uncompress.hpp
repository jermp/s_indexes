#pragma once

#include "constants.hpp"
#include "util.hpp"
#include "s_sequence.hpp"

namespace sliced {

inline void uncompress_sparse_block(uint8_t const* begin, int cardinality,
                                    uint64_t* out) {
    // for (int i = 0; i != cardinality; ++i) {
    //     set_bit(*begin++, out);
    // }
    uint64_t offset, load, pos;
    const uint64_t shift = 6;
    uint8_t const* end = begin + cardinality;
    __asm volatile(
        "1:\n"
        "movzbq (%[begin]), %[pos]\n"
        "shrx %[shift], %[pos], %[offset]\n"
        "mov (%[out],%[offset],8), %[load]\n"
        "bts %[pos], %[load]\n"
        "mov %[load], (%[out],%[offset],8)\n"
        "add $1, %[begin]\n"
        "cmp %[begin], %[end]\n"
        "jnz 1b"
        : [ begin ] "+&r"(begin), [ load ] "=&r"(load), [ pos ] "=&r"(pos),
          [ offset ] "=&r"(offset)
        : [ end ] "r"(end), [ out ] "r"(out), [ shift ] "r"(shift)
        : "memory", "cc");
}

/* sets the bits at the given positions of a bitmap of 2^16 bits */
static inline void set_positions(uint16_t const* begin, uint16_t const* end,
                                 uint64_t* out) {
    if (begin == end) return;
    uint64_t offset, load, pos;
    const uint64_t shift = 6;
    __asm volatile(
        "1:\n"
        "movzwq (%[begin]), %[pos]\n"
        "shrx %[shift], %[pos], %[offset]\n"
        "mov (%[out],%[offset],8), %[load]\n"
        "bts %[pos], %[load]\n"
        "mov %[load], (%[out],%[offset],8)\n"
        "add $2, %[begin]\n"
        "cmp %[begin], %[end]\n"
        "jnz 1b"
        : [ begin ] "+&r"(begin), [ load ] "=&r"(load), [ pos ] "=&r"(pos),
          [ offset ] "=&r"(offset)
        : [ end ] "r"(end), [ out ] "r"(out), [ shift ] "r"(shift)
        : "memory", "cc");
}

#if SLICED_AVX512

/*
    or-s a sparse chunk into a bitmap of 2^16 bits.

    Setting the bits block by block costs a mispredicted branch per block.
    So the lists of all the blocks are first written one after the other as
    positions of 16 bits, and the bits are set with one loop. The blocks
    that are bitmaps are or-ed at the end.

    If skip_full is true, a list is skipped when its 256 bits are already
    set in the bitmap. Checking costs some time per block: it pays off only
    if the bitmap has many such blocks (see full_blocks).
*/
template <bool skip_full>
static inline void or_sparse_chunk(uint8_t const* h, uint32_t blocks,
                                   uint64_t* bitmap) {
    // a sparse chunk has less than 2^16 values; 32 are written at a time
    static thread_local uint16_t positions[constants::chunk_size + 32];
    uint8_t const* dense[256];
    uint8_t dense_id[256];
    uint32_t num_dense = 0;
    uint16_t* p = positions;
    uint8_t const* data = h + 2 * blocks;
    uint8_t const* end = data;
    for (; h != end; h += 2) {
        const uint32_t id = *h;
        const uint32_t c = *(h + 1) + 1;
        const bool is_list = c < 31;
        bool write = is_list;
        if (skip_full) {
            const __m256i block = _mm256_loadu_si256(
                (__m256i const*)(bitmap +
                                 id * constants::block_size_in_64bit_words));
            write &= !_mm256_testc_si256(block, _mm256_set1_epi8(-1));
        }
        _mm512_storeu_si512(
            p, _mm512_or_si512(_mm512_cvtepu8_epi16(_mm256_loadu_si256(
                                   (__m256i const*)data)),
                               _mm512_set1_epi16(id << 8)));
        dense[num_dense] = data;
        dense_id[num_dense] = id;
        num_dense += !is_list;
        p += write ? c : 0;
        data += is_list ? c : 32;
    }
    set_positions(positions, p, bitmap);
    for (uint32_t i = 0; i != num_dense; ++i) {
        __m256i* block = (__m256i*)(bitmap + dense_id[i] *
                                                 constants::block_size_in_64bit_words);
        _mm256_storeu_si256(
            block,
            _mm256_or_si256(_mm256_loadu_si256(block),
                            _mm256_loadu_si256((__m256i const*)dense[i])));
    }
}

static inline void or_sparse_chunk(uint8_t const* h, uint32_t blocks,
                                   uint64_t* bitmap) {
    or_sparse_chunk<false>(h, blocks, bitmap);
}

/* The number of blocks of a bitmap of 2^16 bits that have all the bits set. */
static inline uint32_t full_blocks(uint64_t const* bitmap) {
    const __m512i ones = _mm512_set1_epi8(-1);
    uint32_t full = 0;
    for (uint32_t i = 0; i != constants::chunk_size_in_64bit_words; i += 8) {
        // two blocks
        const uint32_t m =
            _mm512_cmpeq_epi64_mask(_mm512_loadu_si512(bitmap + i), ones);
        full += ((m & 0x0F) == 0x0F) + ((m & 0xF0) == 0xF0);
    }
    return full;
}

#endif

/* the bitmap of a sparse block */
static inline __m256i sparse_block_bitmap(uint8_t const* begin,
                                          int cardinality) {
#if SLICED_AVX512
    return bitmap_of_bytes(_mm256_loadu_si256((__m256i const*)begin),
                           cardinality);
#else
    uint64_t x[4] = {0, 0, 0, 0};
    uncompress_sparse_block(begin, cardinality, x);
    return _mm256_loadu_si256((__m256i const*)x);
#endif
}

/* or-s a sparse block into a bitmap */
static inline void or_sparse_block(uint8_t const* begin, int cardinality,
                                   uint64_t* out) {
#if SLICED_AVX512
    _mm256_storeu_si256(
        (__m256i*)out,
        _mm256_or_si256(_mm256_loadu_si256((__m256i const*)out),
                        sparse_block_bitmap(begin, cardinality)));
#else
    uncompress_sparse_block(begin, cardinality, out);
#endif
}

/*
    The bitmap of a block, be it a list (cardinality < 31) or a bitmap,
    without a branch on its type.
*/
static inline __m256i block_bitmap(uint8_t const* begin, int cardinality) {
#if SLICED_AVX512
    const __m256i raw = _mm256_loadu_si256((__m256i const*)begin);
    const uint32_t is_list = -uint32_t(cardinality < 31);
    return _mm256_mask_mov_epi8(raw, is_list,
                                bitmap_of_bytes(raw, cardinality));
#else
    if (LIKELY(cardinality < 31)) {
        return sparse_block_bitmap(begin, cardinality);
    }
    return _mm256_loadu_si256((__m256i const*)begin);
#endif
}

inline void uncompress_dense_block(uint8_t const* begin, uint64_t* out) {
    memcpy(out, begin, constants::block_size / 8);
}

inline void uncompress_sparse_chunk(uint8_t const* begin, int blocks, uint64_t* out) {
    assert(blocks >= 1 and blocks <= 256);
    uint8_t const* data = begin + blocks * 2;
    uint64_t* bitmap = out;
    uint8_t prev = 0;
    for (int i = 0; i != blocks; ++i) {
        uint8_t id = *begin;
        ++begin;
        int c = *begin;
        c += 1;
        int bytes = 32;
        int type = type::dense;
        if (LIKELY(c < 31)) {
            bytes = c;
            type = type::sparse;
        }
        bitmap += (id - prev) * constants::block_size_in_64bit_words;
        if (type == type::sparse) {
            or_sparse_block(data, c, bitmap);
        } else if (type == type::dense) {
            uncompress_dense_block(data, bitmap);
        }
        data += bytes;
        ++begin;
        prev = id;
    }
}

inline void uncompress_dense_chunk(uint8_t const* begin, uint64_t* out) {
    memcpy(out, begin, constants::chunk_size / 8);
}

inline void uncompress_full_chunk(uint64_t* out) {
    for (uint32_t i = 0; i != constants::chunk_size_in_64bit_words; ++i) {
        out[i] = uint64_t(-1);
    }
}

inline size_t uncompress_chunk(s_sequence::iterator const& it, uint64_t* out) {
    switch (it.type()) {
        case type::sparse: {
            for (uint64_t i = 0; i != 1024; ++i) out[i] = 0;
            uncompress_sparse_chunk(it.data, it.blocks(), out);
            break;
        }
        case type::dense: {
            uncompress_dense_chunk(it.data, out);
            break;
        }
        case type::full: {
            uncompress_full_chunk(out);
            break;
        }
        default:
            assert(false);
            __builtin_unreachable();
    }
    return it.cardinality();
}

inline size_t s_sequence::uncompress(uint64_t* out) const {
    auto it = begin();
    size_t uncompressed = 0;
    uint16_t prev = 0;
    for (uint32_t i = 0; i != chunks; ++i) {
        uint16_t id = it.id();
        out += (id - prev) * constants::chunk_size_in_64bit_words;
        uncompressed += uncompress_chunk(it, out);
        prev = id;
        it.next();
    }
    assert(uncompressed > 0);
    return uncompressed;
}

}  // namespace sliced