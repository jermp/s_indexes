#pragma once

#include "immintrin.h"

#include "constants.hpp"
#include "util.hpp"
#include "decode.hpp"
#include "uncompress.hpp"
#if !SLICED_AVX512
#include "table.hpp"
#endif

namespace sliced {

#if SLICED_AVX512

inline size_t ss_intersect_block(uint8_t const* l, uint8_t const* r, int card_l,
                                 int card_r, uint32_t base, uint32_t* out) {
    assert(card_l > 0 and
           card_l <= int(constants::block_sparseness_threshold - 2));
    assert(card_r > 0 and
           card_r <= int(constants::block_sparseness_threshold - 2));
    const uint32_t m = common_bytes(l, card_l, r, card_r);
    const uint32_t n = _mm_popcnt_u32(m);
    decode_bytes(pack_bytes(m, _mm256_loadu_si256((__m256i const*)r)), n, base,
                 out);
    return n;
}

#else

#define INIT                                          \
    __m256i base_v = _mm256_set1_epi32(base);         \
    __m128i v_l = _mm_lddqu_si128((__m128i const*)l); \
    __m128i v_r = _mm_lddqu_si128((__m128i const*)r); \
    __m256i converted_v;                              \
    __m128i shuf, p, res;                             \
    int mask, matched;

#define INTERSECT                                                             \
    res =                                                                     \
        _mm_cmpestrm(v_l, card_l, v_r, card_r,                                \
                     _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY | _SIDD_BIT_MASK); \
    mask = _mm_extract_epi32(res, 0);                                         \
    matched = _mm_popcnt_u32(mask);                                           \
    size += matched;                                                          \
    shuf = _mm_load_si128((__m128i const*)shuffle_mask + mask);               \
    p = _mm_shuffle_epi8(v_r, shuf);                                          \
    converted_v = _mm256_cvtepu8_epi32(p);                                    \
    converted_v = _mm256_add_epi32(base_v, converted_v);                      \
    _mm256_storeu_si256((__m256i*)out, converted_v);                          \
    if (matched > 8) {                                                        \
        p = _mm_bsrli_si128(p, 8);                                            \
        converted_v = _mm256_cvtepu8_epi32(p);                                \
        converted_v = _mm256_add_epi32(base_v, converted_v);                  \
        _mm256_storeu_si256((__m256i*)(out + 8), converted_v);                \
    }

#define ADVANCE(ptr)                                \
    out += size;                                    \
    ptr += 16;                                      \
    v_##ptr = _mm_lddqu_si128((__m128i const*)ptr); \
    card_##ptr -= 16;

inline size_t ss_intersect_block(uint8_t const* l, uint8_t const* r, int card_l,
                          int card_r, uint32_t base, uint32_t* out) {
    assert(card_l > 0 and
           card_l <= int(constants::block_sparseness_threshold - 2));
    assert(card_r > 0 and
           card_r <= int(constants::block_sparseness_threshold - 2));
    size_t size = 0;

    if (LIKELY(card_l <= 16 and card_r <= 16)) {
        INIT INTERSECT return size;  // 1 cmpestr
    }

    if (card_l <= 16 and card_r > 16) {
        INIT INTERSECT ADVANCE(r) INTERSECT return size;  // 2 cmpestr
    }

    if (card_r <= 16 and card_l > 16) {
        INIT INTERSECT ADVANCE(l) INTERSECT return size;  // 2 cmpestr
    }

    // card_l  > 16 and card_r  > 16 -> 4 cmpestr, but scalar may be more
    // convenient...

    uint8_t const* end_l = l + card_l;
    uint8_t const* end_r = r + card_r;
    while (true) {
        while (*l < *r) {
            if (++l == end_l) return size;
        }
        while (*l > *r) {
            if (++r == end_r) return size;
        }
        if (*l == *r) {
            out[size++] = *l + base;
            if (++l == end_l or ++r == end_r) return size;
        }
    }

    return size;
}

#endif

inline size_t dd_intersect_block(uint8_t const* l, uint8_t const* r,
                                 uint32_t base, uint32_t* out) {
    return and_bitmaps(l, r, constants::block_size_in_64bit_words, base, out);
}

/* l is a bitmap of 256 bits, r is a sorted list of card bytes */
inline size_t ds_intersect_block(uint8_t const* l, uint8_t const* r, int card,
                                 uint32_t base, uint32_t* out) {
#if SLICED_AVX512
    const __m256i values = _mm256_loadu_si256((__m256i const*)r);
    const uint32_t m =
        members(_mm256_loadu_si256((__m256i const*)l), values, card);
    const uint32_t n = _mm_popcnt_u32(m);
    decode_bytes(pack_bytes(m, values), n, base, out);
    return n;
#else
    uint64_t const* bitmap = reinterpret_cast<uint64_t const*>(l);
    uint32_t k = 0;
    for (int i = 0; i != card; ++i) {
        uint32_t key = r[i];
        out[k] = key + base;
        k += bitmap_contains(bitmap, key);
    }
    return k;
#endif
}

/* two blocks with the same id, given their data and cardinalities */
static inline size_t intersect_blocks(uint8_t const* l, int cl,
                                      uint8_t const* r, int cr, uint32_t b,
                                      uint32_t* out) {
    if (LIKELY(cl < 31)) {
        if (LIKELY(cr < 31)) return ss_intersect_block(l, r, cl, cr, b, out);
        return ds_intersect_block(r, l, cl, b, out);
    }
    if (LIKELY(cr < 31)) return ds_intersect_block(l, r, cr, b, out);
    return and_bitmaps(l, r, constants::block_size_in_64bit_words, b, out);
}

inline size_t ss_intersect_chunk(uint8_t const* l, uint8_t const* r,
                                 int blocks_l, int blocks_r, uint32_t base,
                                 uint32_t* out) {
    assert(blocks_l >= 1 and blocks_l <= 256);
    assert(blocks_r >= 1 and blocks_r <= 256);
    uint32_t* tmp = out;

#if SLICED_AVX512
    // a table for the chunk with more blocks; the other one is scanned
    if (blocks_l > blocks_r) {
        std::swap(l, r);
        std::swap(blocks_l, blocks_r);
    }
    if (use_block_table(blocks_r, blocks_l)) {
        block_tables& x = get_block_tables();
        x.table.build(r, blocks_r);
        uint8_t const* data = l + 2 * blocks_l;
        const uint32_t n = common_blocks(x.table, l, blocks_l, x.candidates);
        for (uint32_t i = 0; i != n; ++i) {
            const block_candidate c = x.candidates[i];
            const uint32_t b = base + c.id * 256;
            uint8_t const* data_l = data + c.offset;
            if (LIKELY(c.exact(data_l))) {
                const uint32_t k = _mm_popcnt_u32(c.mask);
                decode_bytes(
                    pack_bytes(c.mask,
                               _mm256_loadu_si256((__m256i const*)data_l)),
                    k, b, tmp);
                tmp += k;
            } else {
                const uint32_t e = x.table.entry[c.id];
                if (e == 0) continue;  // r does not have the block
                tmp += intersect_blocks(
                    data_l, c.cardinality(),
                    x.table.data + block_table::offset(e),
                    block_table::cardinality(e), b, tmp);
            }
        }
        x.table.clear(r, blocks_r);
        return size_t(tmp - out);
    }
#endif

    uint8_t const* data_l = l + blocks_l * 2;
    uint8_t const* data_r = r + blocks_r * 2;
    uint8_t const* end_l = data_l;
    uint8_t const* end_r = data_r;

    while (true) {
        seek_block(l, end_l, data_l, *r);
        if (l == end_l) break;
        seek_block(r, end_r, data_r, *l);
        if (r == end_r) break;
        if (*l != *r) continue;

        const int cl = *(l + 1) + 1;
        const int cr = *(r + 1) + 1;
        tmp += intersect_blocks(data_l, cl, data_r, cr, base + *l * 256, tmp);
        const int bl = BYTES_BY_CARDINALITY(cl);
        const int br = BYTES_BY_CARDINALITY(cr);

        data_l += bl;
        data_r += br;
        l += 2;
        r += 2;
        if (l == end_l or r == end_r) break;
    }

    return size_t(tmp - out);
}

/*
    l is a bitmap of 2^16 bits, r is a sparse chunk.
    Only the blocks of r are looked at: no bitmap is built for r.
*/
inline size_t ds_intersect_chunk(uint8_t const* l, uint8_t const* r,
                                 int blocks_r, uint32_t base, uint32_t* out) {
    assert(blocks_r >= 1 and blocks_r <= 256);
    uint8_t const* data = r + blocks_r * 2;
    uint8_t const* end = data;
    uint32_t* tmp = out;
    for (; r != end; r += 2) {
        const uint32_t id = *r;
        const int c = *(r + 1) + 1;
        const uint32_t b = base + id * 256;
        uint8_t const* block = l + id * (constants::block_size / 8);
        if (LIKELY(c < 31)) {
            tmp += ds_intersect_block(block, data, c, b, tmp);
            data += c;
        } else {
            tmp += and_bitmaps(block, data,
                               constants::block_size_in_64bit_words, b, tmp);
            data += 32;
        }
    }
    return size_t(tmp - out);
}

inline size_t pairwise_intersection(s_sequence const& l, s_sequence const& r,
                             uint32_t* out) {
    auto it_l = l.begin();
    auto it_r = r.begin();
    uint32_t* in = out;
    while (it_l.has_next() and it_r.has_next()) {
        uint16_t id_l = it_l.id();
        uint16_t id_r = it_r.id();

        if (id_l == id_r) {
            uint32_t n = 0;
            uint32_t base = id_l << 16;
            int blocks_l = 0;
            int blocks_r = 0;

            uint16_t type_l = it_l.type();
            uint16_t type_r = it_r.type();

            switch (chunk_pair(type_l, type_r)) {
                case chunk_pair(type::sparse, type::sparse):
                    blocks_l = it_l.blocks();
                    blocks_r = it_r.blocks();
                    if (blocks_l < blocks_r) {
                        n = ss_intersect_chunk(it_l.data, it_r.data, blocks_l,
                                               blocks_r, base, out);
                    } else {
                        n = ss_intersect_chunk(it_r.data, it_l.data, blocks_r,
                                               blocks_l, base, out);
                    }
                    break;
                case chunk_pair(type::sparse, type::dense):
                    n = ds_intersect_chunk(it_r.data, it_l.data, it_l.blocks(),
                                           base, out);
                    break;
                case chunk_pair(type::sparse, type::full):
                    n = decode_sparse_chunk(it_l.data, it_l.blocks(), base,
                                            out);
                    break;
                case chunk_pair(type::dense, type::sparse):
                    n = ds_intersect_chunk(it_l.data, it_r.data, it_r.blocks(),
                                           base, out);
                    break;
                case chunk_pair(type::dense, type::dense):
                    n = and_bitmaps(it_l.data, it_r.data,
                                    constants::chunk_size_in_64bit_words, base,
                                    out);
                    break;
                case chunk_pair(type::dense, type::full):
                    n = decode_bitmap(
                        reinterpret_cast<uint64_t const*>(it_l.data),
                        constants::chunk_size_in_64bit_words, base, out);
                    break;
                case chunk_pair(type::full, type::sparse):
                    n = decode_sparse_chunk(it_r.data, it_r.blocks(), base,
                                            out);
                    break;
                case chunk_pair(type::full, type::dense):
                    n = decode_bitmap(
                        reinterpret_cast<uint64_t const*>(it_r.data),
                        constants::chunk_size_in_64bit_words, base, out);
                    break;
                case chunk_pair(type::full, type::full):
                    n = decode_full_chunk(base, out);
                    break;
                default:
                    assert(false);
                    __builtin_unreachable();
            }

            out += n;
            it_l.next();
            it_r.next();

        } else if (id_l < id_r) {
            it_l.advance(id_r);
        } else {
            it_r.advance(id_l);
        }
    }
    return size_t(out - in);
}

}  // namespace sliced