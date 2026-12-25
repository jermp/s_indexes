#pragma once

#include <cstdint>
#include <cstring>
#include "immintrin.h"

/*
    Small kernels shared by decoding, intersection and union.

    With AVX-512 (VBMI, VBMI2, BW, VL) they are branch-free; otherwise they
    fall back to scalar code with the same results.

    NOTE: the kernels that write integers may write up to 64 values past the
    last valid one, so output buffers need 64 spare entries.
*/

namespace sliced {

#if defined(__AVX512VBMI2__) && defined(__AVX512VBMI__) && \
    defined(__AVX512BW__) && defined(__AVX512VL__)
#define SLICED_AVX512 1
#else
#define SLICED_AVX512 0
#endif

#if SLICED_AVX512

namespace simd {
alignas(64) static const uint8_t iota[64] = {
    0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,
    32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47,
    48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63};
}

/* Write base + i for each bit i set in w. Returns the new output pointer. */
static inline uint32_t* decode_word(uint64_t w, uint32_t base, uint32_t* out) {
    const __m512i positions = _mm512_maskz_compress_epi8(
        w, _mm512_load_si512((__m512i const*)simd::iota));
    const __m512i b = _mm512_set1_epi32(base);
    const uint32_t n = _mm_popcnt_u64(w);
    _mm512_storeu_si512(
        out, _mm512_add_epi32(
                 b, _mm512_cvtepu8_epi32(_mm512_castsi512_si128(positions))));
    if (n > 16) {
        _mm512_storeu_si512(
            out + 16,
            _mm512_add_epi32(b, _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(
                                    positions, 1))));
        if (n > 32) {
            _mm512_storeu_si512(
                out + 32,
                _mm512_add_epi32(b,
                                 _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(
                                     positions, 2))));
            _mm512_storeu_si512(
                out + 48,
                _mm512_add_epi32(b,
                                 _mm512_cvtepu8_epi32(_mm512_extracti32x4_epi32(
                                     positions, 3))));
        }
    }
    return out + n;
}

/* Write base + v for the first n (<= 32) bytes v of values. */
static inline uint32_t* decode_bytes(__m256i values, uint32_t n, uint32_t base,
                                     uint32_t* out) {
    const __m512i b = _mm512_set1_epi32(base);
    _mm512_storeu_si512(
        out, _mm512_add_epi32(
                 b, _mm512_cvtepu8_epi32(_mm256_castsi256_si128(values))));
    if (n > 16) {
        _mm512_storeu_si512(
            out + 16,
            _mm512_add_epi32(
                b, _mm512_cvtepu8_epi32(_mm256_extracti128_si256(values, 1))));
    }
    return out + n;
}

/* Which of the first n (<= 32) bytes of values are set in the 256-bit bitmap?
 */
static inline uint32_t members(__m256i bitmap, __m256i values, uint32_t n) {
    const __m256i byte = _mm256_and_si256(_mm256_srli_epi16(values, 3),
                                          _mm256_set1_epi8(31));
    const __m256i bit = _mm256_shuffle_epi8(
        _mm256_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64,
                         -128, 1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32,
                         64, -128),
        _mm256_and_si256(values, _mm256_set1_epi8(7)));
    const uint32_t m =
        _mm256_test_epi8_mask(_mm256_permutexvar_epi8(byte, bitmap), bit);
    return _bzhi_u32(m, n);
}

/* Keep the bytes of values selected by mask, packed at the front. */
static inline __m256i pack_bytes(uint32_t mask, __m256i values) {
    return _mm256_maskz_compress_epi8(mask, values);
}

/*
    The bitmap of 256 bits of a sorted list of n distinct bytes, n <= 32,
    without going through memory. A byte v sets bit (v & 7) of byte (v >> 3)
    of the bitmap. The values that fall in the same byte of the bitmap are
    consecutive in the list and at most 8: their bits are or-ed with three
    shifts, and the last value of each group is moved to its place.
*/
static inline __m256i bitmap_of_bytes(__m256i v, uint32_t n) {
    const uint32_t valid = _bzhi_u32(~uint32_t(0), n);
    const __m256i iota = _mm256_setr_epi8(
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19,
        20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31);
    const __m256i one_hot = _mm256_setr_epi8(
        1, 2, 4, 8, 16, 32, 64, -128, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 4, 8, 16,
        32, 64, -128, 0, 0, 0, 0, 0, 0, 0, 0);
    __m256i bits = _mm256_maskz_shuffle_epi8(
        valid, one_hot, _mm256_and_si256(v, _mm256_set1_epi8(7)));
    const __m256i byte =
        _mm256_and_si256(_mm256_srli_epi16(v, 3), _mm256_set1_epi8(31));

#define SLICED_OR_PREVIOUS(d)                                                \
    {                                                                        \
        const __m256i from = _mm256_sub_epi8(iota, _mm256_set1_epi8(d));     \
        const uint32_t same =                                                \
            _mm256_cmpeq_epi8_mask(_mm256_permutexvar_epi8(from, byte),      \
                                   byte) &                                   \
            valid & (valid << d);                                            \
        bits = _mm256_or_si256(                                              \
            bits, _mm256_maskz_permutexvar_epi8(same, from, bits));          \
    }
    SLICED_OR_PREVIOUS(1)
    SLICED_OR_PREVIOUS(2)
    SLICED_OR_PREVIOUS(4)
#undef SLICED_OR_PREVIOUS

    // the last value of each group
    const __m256i next = _mm256_add_epi8(iota, _mm256_set1_epi8(1));
    const uint32_t last =
        (_mm256_cmpneq_epi8_mask(_mm256_permutexvar_epi8(next, byte), byte) |
         ~(valid >> 1)) &
        valid;
    // which bytes of the bitmap are not zero
    const __m512i one = _mm512_set1_epi32(1);
    const uint32_t present = _mm512_reduce_or_epi32(_mm512_or_si512(
        _mm512_maskz_sllv_epi32(
            last & 0xFFFF, one,
            _mm512_cvtepu8_epi32(_mm256_castsi256_si128(byte))),
        _mm512_maskz_sllv_epi32(
            last >> 16, one,
            _mm512_cvtepu8_epi32(_mm256_extracti128_si256(byte, 1)))));
    return _mm256_maskz_expand_epi8(present,
                                    _mm256_maskz_compress_epi8(last, bits));
}

/*
    Union of two sorted lists of at most 16 bytes each (a list can be empty).
    The two lists are merged with a sorting network, so there are no
    data-dependent branches. Writes base + v for each value v of the union.
*/
static inline uint32_t* union_bytes(uint8_t const* l, uint32_t card_l,
                                    uint8_t const* r, uint32_t card_r,
                                    uint32_t base, uint32_t* out) {
    // 16-bit lanes, so that the padding (0xFFFF) is larger than any value
    const __m256i pad = _mm256_set1_epi16(-1);
    const __m256i a = _mm256_mask_cvtepu8_epi16(
        pad, _bzhi_u32(0xFFFF, card_l), _mm_loadu_si128((__m128i const*)l));
    const __m256i b = _mm256_mask_cvtepu8_epi16(
        pad, _bzhi_u32(0xFFFF, card_r), _mm_loadu_si128((__m128i const*)r));
    // a is increasing; b reversed is decreasing: compare lane i with 16 + i
    const __m256i reversed = _mm256_permutexvar_epi16(
        _mm256_setr_epi16(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0),
        b);
    __m512i v = _mm512_inserti64x4(
        _mm512_castsi256_si512(_mm256_min_epu16(a, reversed)),
        _mm256_max_epu16(a, reversed), 1);
    __m512i p = _mm512_shuffle_i64x2(v, v, 0xB1);  // distance 8
    v = _mm512_mask_max_epu16(_mm512_min_epu16(v, p), 0xFF00FF00, v, p);
    p = _mm512_shuffle_epi32(v, _MM_PERM_BADC);  // distance 4
    v = _mm512_mask_max_epu16(_mm512_min_epu16(v, p), 0xF0F0F0F0, v, p);
    p = _mm512_shuffle_epi32(v, _MM_PERM_CDAB);  // distance 2
    v = _mm512_mask_max_epu16(_mm512_min_epu16(v, p), 0xCCCCCCCC, v, p);
    p = _mm512_rol_epi32(v, 16);  // distance 1
    v = _mm512_mask_max_epu16(_mm512_min_epu16(v, p), 0xAAAAAAAA, v, p);

    // drop the padding and the values equal to the previous one
    const __m512i previous = _mm512_permutexvar_epi16(
        _mm512_set_epi16(30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
                         16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1,
                         0, 0),
        v);
    const uint32_t keep = (_mm512_cmpneq_epu16_mask(v, previous) | 1) &
                          _mm512_cmplt_epu16_mask(v, _mm512_set1_epi16(256));
    const __m512i packed = _mm512_maskz_compress_epi16(keep, v);
    const uint32_t n = _mm_popcnt_u32(keep);
    const __m512i bv = _mm512_set1_epi32(base);
    _mm512_storeu_si512(
        out, _mm512_add_epi32(
                 bv, _mm512_cvtepu16_epi32(_mm512_castsi512_si256(packed))));
    if (n > 16) {
        _mm512_storeu_si512(
            out + 16,
            _mm512_add_epi32(bv, _mm512_cvtepu16_epi32(
                                     _mm512_extracti64x4_epi64(packed, 1))));
    }
    return out + n;
}

#else

static inline uint32_t* decode_word(uint64_t w, uint32_t base, uint32_t* out) {
    while (w != 0) {
        *out++ = __builtin_ctzll(w) + base;
        w &= w - 1;
    }
    return out;
}

static inline uint32_t* decode_bytes(__m256i values, uint32_t n, uint32_t base,
                                     uint32_t* out) {
    const __m256i b = _mm256_set1_epi32(base);
    alignas(32) uint8_t v[32 + 16];
    _mm256_store_si256((__m256i*)v, values);
    for (uint32_t i = 0; i < n; i += 8) {
        _mm256_storeu_si256(
            (__m256i*)(out + i),
            _mm256_add_epi32(b, _mm256_cvtepu8_epi32(_mm_loadl_epi64(
                                    (__m128i const*)(v + i)))));
    }
    return out + n;
}

static inline uint32_t members(__m256i bitmap, __m256i values, uint32_t n) {
    alignas(32) uint64_t words[4];
    alignas(32) uint8_t v[32];
    _mm256_store_si256((__m256i*)words, bitmap);
    _mm256_store_si256((__m256i*)v, values);
    uint32_t m = 0;
    for (uint32_t i = 0; i != n; ++i) {
        m |= uint32_t(words[v[i] >> 6] >> (v[i] & 63) & 1) << i;
    }
    return m;
}

static inline __m256i pack_bytes(uint32_t mask, __m256i values) {
    alignas(32) uint8_t v[32], out[32] = {};
    _mm256_store_si256((__m256i*)v, values);
    uint32_t k = 0;
    for (; mask != 0; mask &= mask - 1) out[k++] = v[__builtin_ctz(mask)];
    return _mm256_load_si256((__m256i const*)out);
}

#endif

/*
    Given two sorted lists of bytes, l and r, with at most 32 bytes each,
    which bytes of r are also in l? (One bit for each byte of r.)
*/
static inline uint32_t common_bytes(uint8_t const* l, int card_l,
                                    uint8_t const* r, int card_r) {
    static const int mode =
        _SIDD_UBYTE_OPS | _SIDD_CMP_EQUAL_ANY | _SIDD_BIT_MASK;
#if SLICED_AVX512
    /*
        pcmpistrm is twice as fast as pcmpestrm, but takes a byte equal to 0
        as the end of a list. Only the first value of a list can be 0: if
        neither list has it, l is cut with zeros and the bytes after the end
        of r are ignored at the end.
    */
    if (__builtin_expect(*l != 0 and *r != 0, 1)) {
        const __m128i l0 = _mm_maskz_loadu_epi8(_bzhi_u32(0xFFFF, card_l), l);
        const __m128i r0 = _mm_loadu_si128((__m128i const*)r);
        uint32_t m = _mm_cvtsi128_si32(_mm_cmpistrm(l0, r0, mode));
        if (__builtin_expect(card_l > 16 or card_r > 16, 0)) {
            const __m128i l1 = _mm_maskz_loadu_epi8(
                card_l > 16 ? _bzhi_u32(0xFFFF, card_l - 16) : 0, l + 16);
            if (card_l > 16) {
                m |= _mm_cvtsi128_si32(_mm_cmpistrm(l1, r0, mode));
            }
            if (card_r > 16) {
                const __m128i r1 = _mm_loadu_si128((__m128i const*)(r + 16));
                uint32_t h = _mm_cvtsi128_si32(_mm_cmpistrm(l0, r1, mode));
                if (card_l > 16) {
                    h |= _mm_cvtsi128_si32(_mm_cmpistrm(l1, r1, mode));
                }
                m |= h << 16;
            }
        }
        return _bzhi_u32(m, card_r);
    }
#endif
    const __m128i l0 = _mm_lddqu_si128((__m128i const*)l);
    const __m128i r0 = _mm_lddqu_si128((__m128i const*)r);
    const int cl0 = card_l < 16 ? card_l : 16, cr0 = card_r < 16 ? card_r : 16;
    uint32_t m = _mm_cvtsi128_si32(_mm_cmpestrm(l0, cl0, r0, cr0, mode));
    if (__builtin_expect(card_l > 16 or card_r > 16, 0)) {
        const __m128i l1 = _mm_lddqu_si128((__m128i const*)(l + 16));
        const __m128i r1 = _mm_lddqu_si128((__m128i const*)(r + 16));
        if (card_l > 16) {
            m |= _mm_cvtsi128_si32(
                _mm_cmpestrm(l1, card_l - 16, r0, cr0, mode));
        }
        if (card_r > 16) {
            uint32_t h = _mm_cvtsi128_si32(
                _mm_cmpestrm(l0, cl0, r1, card_r - 16, mode));
            if (card_l > 16) {
                h |= _mm_cvtsi128_si32(
                    _mm_cmpestrm(l1, card_l - 16, r1, card_r - 16, mode));
            }
            m |= h << 16;
        }
    }
    return m;
}

}  // namespace sliced
