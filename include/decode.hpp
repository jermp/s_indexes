#pragma once

#include "immintrin.h"
#include "constants.hpp"
#include "util.hpp"
#include "s_sequence.hpp"

namespace sliced {

/*
    If any_word is true, the words equal to 0 are decoded as the other ones
    rather than skipped with a branch: this is faster when it cannot be
    predicted which words are 0, as in the result of a union.
*/
inline uint32_t decode_bitmap(uint64_t const* bitmap,
                              size_t size_in_64bit_words, uint32_t base,
                              uint32_t* out, bool any_word = false) {
    (void)any_word;
    uint8_t const* bytes = reinterpret_cast<uint8_t const*>(bitmap);
    uint32_t* p = out;
    size_t i = 0;
#if SLICED_AVX512
    const size_t multiple_of_8 = size_in_64bit_words & ~size_t(7);
    for (; i != multiple_of_8; i += 8, base += 512) {
        const __m512i v = _mm512_loadu_si512(bytes + 8 * i);
        if (_mm512_test_epi64_mask(v, v) == 0) continue;  // skip 512 zeros
        if (any_word) {
            for (uint32_t k = 0; k != 8; ++k) {
                p = decode_word(load_word(bytes + 8 * (i + k)), base + 64 * k,
                                p);
            }
            continue;
        }
        for (uint32_t k = 0; k != 8; ++k) {
            const uint64_t w = load_word(bytes + 8 * (i + k));
            if (w) p = decode_word(w, base + 64 * k, p);
        }
    }
#endif
    for (; i < size_in_64bit_words; ++i, base += 64) {
        const uint64_t w = load_word(bytes + 8 * i);
        if (w) p = decode_word(w, base, p);
    }
    return uint32_t(p - out);
}

inline uint32_t decode_sparse_block(uint8_t const* begin, int cardinality,
                                    uint32_t base, uint32_t* out) {
    decode_bytes(_mm256_loadu_si256((__m256i const*)begin), cardinality, base,
                 out);
    return cardinality;
}

inline uint32_t decode_sparse_chunk(uint8_t const* begin, int blocks, uint32_t base,
                             uint32_t* out) {
    assert(blocks >= 1 and blocks <= 256);
    uint8_t const* data = begin + blocks * 2;
    uint8_t const* end = data;
    uint32_t* tmp = out;
    while (begin != end) {
        uint8_t id = *begin;
        int c = *(begin + 1) + 1;
        int bytes = 32;
        int type = type::dense;
        if (LIKELY(c < 31)) {
            bytes = c;
            type = type::sparse;
        }
        uint32_t b = base + id * 256;
        if (type == type::sparse) {
            tmp += decode_sparse_block(data, c, b, tmp);
        } else {
            tmp += decode_bitmap(reinterpret_cast<uint64_t const*>(data),
                                 constants::block_size_in_64bit_words, b, tmp);
        }
        data += bytes;
        begin += 2;
    }
    return size_t(tmp - out);
}

inline uint32_t decode_full_chunk(uint32_t base, uint32_t* out) {
    for (uint32_t i = 0; i != constants::chunk_size; ++i) out[i] = i + base;
    return constants::chunk_size;
}

inline size_t decode_chunk(s_sequence::iterator const& it, uint32_t* out) {
    uint32_t base = it.id() << 16;
    switch (it.type()) {
        case type::sparse:
            return decode_sparse_chunk(it.data, it.blocks(), base, out);
        case type::dense:
            return decode_bitmap(reinterpret_cast<uint64_t const*>(it.data),
                                 constants::chunk_size_in_64bit_words, base,
                                 out);
        case type::full:
            return decode_full_chunk(base, out);
        default:
            assert(false);
            __builtin_unreachable();
    }
}

inline size_t s_sequence::decode(uint32_t* out) const {
    auto it = begin();
    uint32_t* in = out;
    for (uint32_t i = 0; i != chunks; ++i) {
        out += decode_chunk(it, out);
        it.next();
    }
    return size_t(out - in);
}
}  // namespace sliced