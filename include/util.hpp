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
    An index of the blocks of a sparse chunk: which blocks the chunk has and,
    for its i-th block, where the data of the block begins. With it, the
    blocks that two chunks have in common are found with a bitwise and, and
    each of them is reached without scanning the headers.
*/
struct chunk_index {
    uint64_t present[4];  // one bit per block id
    uint32_t before[4];   // number of blocks before each word of present
    uint8_t const* headers;
    uint8_t const* data;
    alignas(64) uint16_t offset[256];  // of the data of the i-th block

    inline void build(uint8_t const* h, uint32_t blocks) {
        headers = h;
        data = h + 2 * blocks;
        const __m512i zero = _mm512_setzero_si512();
        __m256i p = _mm256_setzero_si256();
        uint32_t o = 0;
        for (uint32_t i = 0; i < blocks; i += 32) {
            const uint32_t n = blocks - i < 32 ? blocks - i : 32;
            const __m512i v = _mm512_maskz_loadu_epi8(
                _bzhi_u64(~uint64_t(0), 2 * n), h + 2 * i);
            // the bytes taken by each block
            const __m512i card = _mm512_srli_epi16(v, 8);  // cardinality - 1
            const __m512i bytes = _mm512_maskz_mov_epi16(
                _bzhi_u32(~uint32_t(0), n),
                _mm512_mask_blend_epi16(
                    _mm512_cmpgt_epu16_mask(card, _mm512_set1_epi16(29)),
                    _mm512_add_epi16(card, _mm512_set1_epi16(1)),
                    _mm512_set1_epi16(32)));
            // prefix sums: inside each group of 4 blocks, then across groups
            __m512i sum = bytes;
            sum = _mm512_add_epi16(sum, _mm512_slli_epi64(sum, 16));
            sum = _mm512_add_epi16(sum, _mm512_slli_epi64(sum, 32));
            const __m512i total = _mm512_srli_epi64(sum, 48);
            __m512i groups = total;
            groups = _mm512_add_epi64(groups,
                                      _mm512_alignr_epi64(groups, zero, 7));
            groups = _mm512_add_epi64(groups,
                                      _mm512_alignr_epi64(groups, zero, 6));
            groups = _mm512_add_epi64(groups,
                                      _mm512_alignr_epi64(groups, zero, 4));
            const __m512i carry = _mm512_shuffle_epi8(
                _mm512_sub_epi64(groups, total),
                _mm512_set4_epi32(0x09080908, 0x09080908, 0x01000100,
                                  0x01000100));
            // sum - bytes: the blocks before, in this group of 4
            _mm512_storeu_si512(
                offset + i,
                _mm512_add_epi16(_mm512_add_epi16(_mm512_sub_epi16(sum, bytes),
                                                  carry),
                                 _mm512_set1_epi16(o)));
            o += _mm_cvtsi128_si32(_mm512_castsi512_si128(
                _mm512_alignr_epi64(groups, groups, 7)));
            p = _mm256_or_si256(
                p, bitmap_of_bytes(_mm512_cvtepi16_epi8(v), n));
        }
        _mm256_storeu_si256((__m256i*)present, p);
        before[0] = 0;
        for (uint32_t w = 1; w != 4; ++w) {
            before[w] = before[w - 1] + _mm_popcnt_u64(present[w - 1]);
        }
    }
};

struct chunk_index_pair {
    chunk_index l, r;
};

static inline chunk_index_pair& get_chunk_indexes() {
    static thread_local chunk_index_pair p;
    return p;
}

/* chunks with fewer blocks are scanned instead */
static const uint32_t min_blocks_to_index = 4;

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