#pragma once

#include <cmath>  // for log2 and ceil
#include <cstring>
#include <iostream>
#include <string>
#include "constants.hpp"
#include "simd.hpp"

namespace sliced {

#define chunk_pair(l, r) (3 * (l) + (r))
#define block_pair(l, r) (2 * (l) + (r))

#define BYTES_BY_CARDINALITY(c) LIKELY(c < 31) ? c : 32

#define LIKELY(x) __builtin_expect(!!(x), 1)

static inline uint64_t load_word(uint8_t const* p) {
    uint64_t w;
    memcpy(&w, p, sizeof(w));
    return w;
}

#if SLICED_AVX512
#define OPERATE_BITMAPS(OP, VOP)                                              \
    uint32_t* p = out;                                                        \
    size_t i = 0;                                                             \
    for (; i + 8 <= size_in_64bit_words; i += 8, base += 512) {               \
        const __m512i v =                                                     \
            VOP(_mm512_loadu_si512(l + 8 * i), _mm512_loadu_si512(r + 8 * i)); \
        if (_mm512_test_epi64_mask(v, v) == 0) continue;                      \
        alignas(64) uint64_t words[8];                                        \
        _mm512_store_si512(words, v);                                         \
        for (uint32_t k = 0; k != 8; ++k) {                                   \
            if (words[k]) p = decode_word(words[k], base + 64 * k, p);        \
        }                                                                     \
    }                                                                         \
    for (; i != size_in_64bit_words; ++i, base += 64) {                       \
        const uint64_t w = load_word(l + 8 * i) OP load_word(r + 8 * i);      \
        if (w) p = decode_word(w, base, p);                                   \
    }                                                                         \
    return size_t(p - out);
#else
#define OPERATE_BITMAPS(OP, VOP)                                         \
    uint32_t* p = out;                                                   \
    for (size_t i = 0; i != size_in_64bit_words; ++i, base += 64) {      \
        const uint64_t w = load_word(l + 8 * i) OP load_word(r + 8 * i); \
        p = decode_word(w, base, p);                                     \
    }                                                                    \
    return size_t(p - out);
#endif

inline size_t and_bitmaps(uint8_t const* l, uint8_t const* r,
                          size_t size_in_64bit_words, uint32_t base,
                          uint32_t* out) {
    OPERATE_BITMAPS(&, _mm512_and_si512)
}

inline size_t or_bitmaps(uint8_t const* l, uint8_t const* r,
                         size_t size_in_64bit_words, uint32_t base,
                         uint32_t* out) {
    OPERATE_BITMAPS(|, _mm512_or_si512)
}

inline bool bitmap_contains(uint64_t const* bitmap, uint64_t pos) {
    // uint64_t w = bitmap[pos >> 6];
    // w >>= pos & 63;
    // return w & 1;

    uint64_t r;
    uint64_t w = load_word(reinterpret_cast<uint8_t const*>(bitmap) +
                           8 * (pos >> 6));
    __asm volatile(
        "bt %2,%1\n"
        "sbb %0,%0"
        : "=r"(r)
        : "r"(w), "r"(pos));
    return r;
}

inline size_t bytes_for(size_t bits) {
    return (bits + 8 - 1) / 8;
}

inline uint32_t num_chunks(uint64_t universe) {
    return (universe + constants::chunk_size) / constants::chunk_size;
}

enum type { empty = 0, sparse = 1, dense = 3, full = 2 };

/*
    The header of a sparse chunk is a list of pairs of bytes (id, cardinality-1),
    one for each non-empty block, followed by the data of the blocks.
    Move h to the first block whose id is >= id, and data to its data.
*/
static inline void seek_block(uint8_t const*& h, uint8_t const* end,
                              uint8_t const*& data, uint32_t id) {
    // near blocks first
    for (uint32_t i = 0; i != 2; ++i) {
        if (h == end or *h >= id) return;
        const int c = *(h + 1) + 1;
        data += BYTES_BY_CARDINALITY(c);
        h += 2;
    }
#if SLICED_AVX512
    const __m512i target = _mm512_set1_epi8(id);
    while (end - h >= 64) {  // 32 blocks at a time
        const __m512i v = _mm512_loadu_si512(h);
        const uint64_t before =
            _mm512_cmplt_epu8_mask(v, target) & 0x5555555555555555ULL;
        const __m512i card = _mm512_srli_epi16(v, 8);  // cardinality - 1
        const __m512i bytes = _mm512_mask_blend_epi16(
            _mm512_cmpgt_epu16_mask(card, _mm512_set1_epi16(29)),
            _mm512_add_epi16(card, _mm512_set1_epi16(1)),
            _mm512_set1_epi16(32));
        // the blocks to skip are a prefix, because the ids are sorted
        const __m512i skipped = _mm512_maskz_mov_epi8(before, bytes);
        data += _mm512_reduce_add_epi64(
            _mm512_sad_epu8(skipped, _mm512_setzero_si512()));
        const uint32_t k = _mm_popcnt_u64(before);
        h += 2 * k;
        if (k != 32) return;
    }
#endif
    while (h != end and *h < id) {
        const int c = *(h + 1) + 1;
        data += BYTES_BY_CARDINALITY(c);
        h += 2;
    }
}

#if SLICED_AVX512

/*
    For a query on one value: moves h to the first block whose id is >= id,
    and data to its data, as seek_block does from the first block.

    seek_block stops as soon as it finds the block, so that each step waits
    for the one before, and where it stops cannot be predicted. Here all the
    headers are read, 32 at a time, in a number of steps that depends on the
    number of blocks only: the steps are independent of each other.
*/
static inline void find_block(uint8_t const*& h, uint32_t blocks,
                              uint8_t const*& data, uint32_t id) {
    const __m512i target = _mm512_set1_epi8(id);
    const __m512i zero = _mm512_setzero_si512();
    __m512i bytes_before = zero;
    uint64_t blocks_before = 0;
    for (uint32_t i = 0; i < blocks; i += 32) {
        const __m512i v = _mm512_loadu_si512(h + 2 * i);
        const uint32_t left = blocks - i;
        const uint64_t valid = _bzhi_u64(~uint64_t(0), 2 * (left < 32 ? left : 32));
        // the blocks before are a prefix, because the ids are sorted
        const uint64_t before = _mm512_cmplt_epu8_mask(v, target) &
                                0x5555555555555555ULL & valid;
        const __m512i card = _mm512_srli_epi16(v, 8);  // cardinality - 1
        const __m512i bytes = _mm512_mask_blend_epi16(
            _mm512_cmpgt_epu16_mask(card, _mm512_set1_epi16(29)),
            _mm512_add_epi16(card, _mm512_set1_epi16(1)),
            _mm512_set1_epi16(32));
        bytes_before = _mm512_add_epi64(
            bytes_before,
            _mm512_sad_epu8(_mm512_maskz_mov_epi8(before, bytes), zero));
        blocks_before += _mm_popcnt_u64(before);
    }
    data += _mm512_reduce_add_epi64(bytes_before);
    h += 2 * blocks_before;
}

/*
    What is needed to know of a block, given its cardinality n minus 1.

    list: if n <= 16, a mask with n bits set; otherwise min(n, 32), which is
    enough to tell a list (n < 31) from a bitmap, with the bit to_check set.
    bytes: the size of the data of the block; bytes_hi: the same, times 2^16.
*/
struct block_info {
    static const uint32_t to_check = uint32_t(1) << 31;
    uint32_t list[256];
    uint32_t bytes[256];
    uint32_t bytes_hi[256];
    constexpr block_info()
        : list()
        , bytes()
        , bytes_hi() {
        for (uint32_t c = 0; c != 256; ++c) {
            const uint32_t n = c + 1;
            list[c] = n <= 16 ? (uint32_t(1) << n) - 1
                              : ((n < 32 ? n : 32) | to_check);
            bytes[c] = n < 31 ? n : 32;
            bytes_hi[c] = bytes[c] << 16;
        }
    }
};
static constexpr block_info block_infos{};

/*
    Where the blocks of a sparse chunk are, by block id. The entry of a
    block is block_info::list of the block, plus the offset of its data
    times 2^16; the entry of a block that the chunk does not have is 0.
*/
struct block_table {
    alignas(64) uint32_t entry[256];
    uint8_t const* data;

    /* All the entries must be 0: call clear when done with the chunk. */
    inline void build(uint8_t const* h, uint32_t blocks) {
        data = h + 2 * blocks;
        uint32_t offset = 0;  // times 2^16
        for (uint8_t const* end = data; h != end; h += 2) {
            const uint32_t c = *(h + 1);
            entry[*h] = block_infos.list[c] + offset;
            offset += block_infos.bytes_hi[c];
        }
    }

    inline void clear(uint8_t const* h, uint32_t blocks) {
        if (blocks > 48) {
            memset(entry, 0, sizeof(entry));
        } else {
            for (uint8_t const* end = h + 2 * blocks; h != end; h += 2) {
                entry[*h] = 0;
            }
        }
    }

    static inline uint32_t offset(uint32_t e) {
        return (e >> 16) & 0x7FFF;
    }
    /* at most 32: enough to tell a list (less than 31) from a bitmap */
    static inline uint32_t cardinality(uint32_t e) {
        return e & block_info::to_check ? e & 0xFFFF
                                        : uint32_t(_mm_popcnt_u32(e & 0xFFFF));
    }
};

/*
    A block of a sparse chunk that another sparse chunk also has, and whose
    intersection with the block of the other chunk can be non-empty: its
    header (id and cardinality minus 1), the offset of its data and a mask.

    If the mask is less than block_info::to_check, the two blocks are lists
    of at most 16 values, and the mask has one bit for each value of this
    block that is also in the other one, where the values 0 and 1 count as
    the same value: the mask is exact if the first value of this block is
    larger than 1. Otherwise nothing is known yet, not even that the other
    chunk has the block.
*/
struct block_candidate {
    uint32_t mask;
    uint8_t id, card;  // cardinality minus 1
    uint16_t offset;

    inline uint32_t cardinality() const {
        return uint32_t(card) + 1;
    }
    /* is mask exactly the values in common, given the data of the block? */
    inline bool exact(uint8_t const* block) const {
        return mask < block_info::to_check and *block > 1;
    }
};

struct block_tables {
    block_table table;
    block_candidate candidates[256 + 1];
};

static inline block_tables& get_block_tables() {
    static thread_local block_tables t = {};
    return t;
}

/*
    Finds the candidates among the blocks of a sparse chunk, given by its
    headers, against another sparse chunk, given by its table. Returns the
    number of candidates written.

    Most blocks that the two chunks have in common have no value in common.
    They are discarded here with one comparison of 16 by 16 bytes, without
    branches, so that the expensive work is left for the blocks that
    survive.

    The comparison (pcmpistrm) takes a byte equal to 0 as the end of a list,
    and 0 is a possible value. So the value 0 is replaced by 1 in both
    lists: no common value is lost, and a common value that is not one is
    found only when a list has 0 and the other has 1.
*/
static inline uint32_t common_blocks(block_table const& t, uint8_t const* h,
                                     uint32_t blocks, block_candidate* out) {
    static const int mode =
        _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY | _SIDD_BIT_MASK;
    const __m128i ones = _mm_set1_epi8(1);
    uint8_t const* const end = h + 2 * blocks;
    uint8_t const* data = end;
    uint8_t const* const base = t.data;
    uint32_t n = 0;
    for (; h != end; h += 2) {
        const uint32_t c = *(h + 1);
        const uint32_t info = block_infos.list[c];
        const uint32_t e = t.entry[*h];  // 0: an empty list at offset 0
        const __m128i set = _mm_maskz_max_epu8(
            __mmask16(e),
            _mm_loadu_si128(
                (__m128i const*)(base + block_table::offset(e))),
            ones);
        const __m128i values =
            _mm_max_epu8(_mm_loadu_si128((__m128i const*)data), ones);
        const uint32_t m =
            _mm_cvtsi128_si32(_mm_cmpistrm(set, values, mode)) & info;
        // bit 31: one of the two blocks has more than 16 values
        const uint32_t mask = m | ((info | e) & block_info::to_check);
        // one record of 8 bytes: with separate arrays the loop is twice
        // as slow
        out[n] = {mask, *h, uint8_t(c), uint16_t(data - end)};
        n += mask != 0;
        data += block_infos.bytes[c];
    }
    return n;
}

/*
    When is a block_table worth building for a chunk with `blocks` blocks,
    to look up `lookups` blocks in it? Building takes a time proportional
    to the blocks of the chunk; without it, each block is found by scanning
    the headers, 32 at a time.
*/
#ifndef SLICED_TABLE_RATIO
#define SLICED_TABLE_RATIO 12
#endif
#ifndef SLICED_TABLE_MIN
#define SLICED_TABLE_MIN 2
#endif
static inline bool use_block_table(uint32_t blocks, uint32_t lookups) {
    return lookups >= SLICED_TABLE_MIN and
           blocks < SLICED_TABLE_RATIO * lookups;
}

#endif

struct parameters {
    parameters()
        : collection_filename("")
        , density(-1.0)
        , size(0) {}

    std::string collection_filename;
    double density;
    uint32_t size;
};

inline bool pass(parameters const& params, uint32_t n, uint32_t universe) {
    if (params.density >= 0.0 and double(n) / universe > params.density)
        return true;
    if (n > params.size) return true;
    return false;
}

struct query {
    uint32_t i;
    uint32_t j;
};

/* For a sorted list of size n whose universe is u. */
inline uint64_t elias_fano_bitsize(uint64_t n, uint64_t u) {
    return n *
           ((u > n ? (std::ceil(std::log2(static_cast<double>(u) / n))) : 0) +
            2);
}

struct statistics {
    statistics() {
        memset(this, 0, sizeof(*this));
    }

    uint64_t sequences;

    uint64_t integers;
    uint64_t integers_in_sparse_chunks;
    uint64_t integers_in_dense_chunks;
    uint64_t integers_in_full_chunks;
    uint64_t integers_in_sparse_blocks;
    uint64_t integers_in_dense_blocks;

    uint64_t chunks;
    uint64_t empty_chunks;
    uint64_t sparse_chunks;
    uint64_t very_sparse_chunks;
    uint64_t dense_chunks;
    uint64_t full_chunks;

    uint64_t blocks;
    uint64_t empty_blocks;
    uint64_t sparse_blocks;
    uint64_t dense_blocks;

    uint64_t bits;
    uint64_t chunks_header_bits;
    uint64_t blocks_header_bits;
    uint64_t dense_chunks_bits;
    uint64_t dense_blocks_bits;
    uint64_t sparse_blocks_bits;

    uint64_t sparse_blocks_cardinalities[1 + 30];

    // (non-empty blocks)
    uint64_t
        num_blocks_in_chunks[1 + constants::chunk_size / constants::block_size];
    uint64_t num_integers[1 + constants::chunk_size / constants::block_size];

    void accumulate(statistics const& other) {
        dense_blocks += other.dense_blocks;
        sparse_blocks += other.sparse_blocks;
        empty_blocks += other.empty_blocks;
        integers_in_dense_blocks += other.integers_in_dense_blocks;
        integers_in_sparse_blocks += other.integers_in_sparse_blocks;
        dense_blocks_bits += other.dense_blocks_bits;
        sparse_blocks_bits += other.sparse_blocks_bits;

        for (int i = 1; i != 30 + 1; i++) {
            sparse_blocks_cardinalities[i] +=
                other.sparse_blocks_cardinalities[i];
        }
    }

    void print() {
        std::cout << "processed " << sequences << " sequences, " << integers
                  << " integers" << std::endl;

        std::cout << "chunks: " << chunks << std::endl;
        std::cout << "full chunks: " << full_chunks << " ("
                  << integers_in_full_chunks * 100.0 / integers << "% of ints)"
                  << std::endl;
        std::cout << "empty chunks: " << empty_chunks << " ("
                  << empty_chunks * 100.0 / chunks << "% of chunks)"
                  << std::endl;
        std::cout << "dense chunks: " << dense_chunks << " ("
                  << integers_in_dense_chunks * 100.0 / integers << "% of ints)"
                  << std::endl;
        std::cout << "sparse chunks: " << sparse_chunks << " ("
                  << integers_in_sparse_chunks * 100.0 / integers
                  << "% of ints)" << std::endl;

        std::cout << "blocks: " << blocks << std::endl;
        std::cout << "empty blocks: " << empty_blocks << " ("
                  << empty_blocks * 100.0 / blocks << "% of blocks)"
                  << std::endl;
        std::cout << "dense blocks: " << dense_blocks << " ("
                  << integers_in_dense_blocks * 100.0 / integers << "% of ints)"
                  << std::endl;
        std::cout << "sparse blocks: " << sparse_blocks << " ("
                  << integers_in_sparse_blocks * 100.0 / integers
                  << "% of ints)" << std::endl;

        std::cout << double(chunks_header_bits) / integers
                  << " [bpi] for chunks' headers" << std::endl;
        std::cout << double(blocks_header_bits) / integers
                  << " [bpi] for blocks' headers" << std::endl;
        std::cout << double(dense_chunks_bits) / integers
                  << " [bpi] for dense chunks" << std::endl;
        std::cout << double(dense_blocks_bits) / integers
                  << " [bpi] for dense blocks" << std::endl;
        std::cout << double(sparse_blocks_bits) / integers
                  << " [bpi] for sparse blocks" << std::endl;

        std::cout << "total bytes: " << bits / 8 << std::endl;
        std::cout << "total bpi: " << double(bits) / integers << std::endl;

        std::cout << "== sparse blocks cardinalities (%) ==" << std::endl;
        double expected_value = 0.0;
        for (int i = 1; i != 30 + 1; ++i) {
            double p_i = static_cast<double>(sparse_blocks_cardinalities[i]) /
                         sparse_blocks;
            std::cout << "sparse blocks with card. " << i << ": " << p_i * 100.0
                      << std::endl;
            expected_value += i * p_i;
        }
        std::cout << "expected_value " << expected_value << std::endl;

        std::cout << "== distribution of blocks in sparse chunks ("
                  << integers_in_sparse_chunks * 100.0 / integers
                  << "% of ints) ==" << std::endl;
        uint64_t covered_integers_in_sparse_chunks = 0;
        expected_value = 0.0;
        for (uint64_t i = 1;
             i != constants::chunk_size / constants::block_size + 1; ++i) {
            uint64_t avg_num_integers_per_chunk =
                static_cast<double>(num_integers[i]) / num_blocks_in_chunks[i];
            uint64_t elias_fano_bits = elias_fano_bitsize(
                avg_num_integers_per_chunk, constants::chunk_size);

            uint64_t total_num_blocks = i * num_blocks_in_chunks[i];
            double avg_num_integers_per_block =
                static_cast<double>(num_integers[i]) / total_num_blocks;
            double p_i =
                static_cast<double>(num_blocks_in_chunks[i]) / sparse_chunks;
            std::cout << "sparse chunks with " << i
                      << " blocks: " << p_i * 100.0
                      << "%; avg_num_integers_per_block = "
                      << avg_num_integers_per_block
                      << "; avg_num_integers_per_chunk = "
                      << avg_num_integers_per_chunk << std::endl;
            expected_value += i * p_i;
            covered_integers_in_sparse_chunks += num_integers[i];

            std::cout << "Elias-Fano avg. bpi "
                      << static_cast<double>(elias_fano_bits) /
                             avg_num_integers_per_chunk
                      << " vs. 8" << std::endl;

            std::cout << " -- total integers covered "
                      << (covered_integers_in_sparse_chunks * 100.0) /
                             integers_in_sparse_chunks
                      << "%" << std::endl;
        }
        std::cout << "expected_value " << expected_value << std::endl;
    }
};

}  // namespace sliced