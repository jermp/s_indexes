#pragma once

#include "util.hpp"
#include "s_sequence.hpp"

namespace sliced {

inline uint32_t select_bitmap(uint8_t const* data, size_t size_in_64bit_words,
                       uint32_t rank) {
    uint64_t const* bitmap = reinterpret_cast<uint64_t const*>(data);
    uint32_t elements = 0;
    size_t i = 0;
#if SLICED_AVX512 && defined(__AVX512VPOPCNTDQ__)
    // skip 512 bits at a time
    for (; i + 8 <= size_in_64bit_words; i += 8) {
        const uint32_t c = _mm512_reduce_add_epi64(
            _mm512_popcnt_epi64(_mm512_loadu_si512(bitmap + i)));
        if (elements + c > rank) break;
        elements += c;
    }
#endif
    for (; i != size_in_64bit_words; ++i) {
        uint64_t w = load_word(data + 8 * i);
        int c = __builtin_popcountll(w);
        if (elements + c > rank) {
            uint32_t base = i * 64;

            assert(rank >= elements);
            rank -= elements;
            uint64_t i = 1ULL << rank;
            asm("pdep %[w], %[mask], %[w]" : [ w ] "+r"(w) : [ mask ] "r"(i));
            asm("tzcnt %[bit], %[index]"
                : [ index ] "=r"(i)
                : [ bit ] "g"(w)
                : "cc");
            return i + base;

            // while (w != 0) {
            //     uint64_t t = w & (~w + 1);
            //     int r = __builtin_ctzll(w);
            //     if (elements == rank) {
            //         return r + base;
            //     }
            //     w ^= t;
            //     ++elements;
            // }
        }
        elements += c;
    }
    assert(false);
    __builtin_unreachable();
    return elements;
}

inline uint32_t select_sparse_chunk(uint8_t const* begin, int blocks, uint32_t rank) {
    assert(blocks >= 1 and blocks <= 256);
    uint8_t const* data = begin + blocks * 2;
    uint8_t const* end = data;
    uint32_t elements = 0;
#if SLICED_AVX512
    // skip 32 blocks at a time
    while (end - begin >= 64) {
        const __m512i card = _mm512_srli_epi16(_mm512_loadu_si512(begin), 8);
        const uint32_t c = 32 + _mm512_reduce_add_epi64(_mm512_sad_epu8(
                                    card, _mm512_setzero_si512()));
        if (elements + c > rank) break;
        const __m512i bytes = _mm512_mask_blend_epi16(
            _mm512_cmpgt_epu16_mask(card, _mm512_set1_epi16(29)),
            _mm512_add_epi16(card, _mm512_set1_epi16(1)),
            _mm512_set1_epi16(32));
        data += _mm512_reduce_add_epi64(
            _mm512_sad_epu8(bytes, _mm512_setzero_si512()));
        elements += c;
        begin += 64;
    }
#endif
    while (begin != end) {
        uint8_t id = *begin;
        int c = *(begin + 1) + 1;
        int bytes = 32;
        int type = type::dense;
        if (LIKELY(c < 31)) {
            bytes = c;
            type = type::sparse;
        }
        if (elements + c > rank) {
            rank -= elements;
            assert(int(rank) < c);
            uint32_t base = id * 256;
            if (type == type::sparse) {
                return *(data + rank) + base;
            } else {
                return select_bitmap(data, constants::block_size_in_64bit_words,
                                     rank) +
                       base;
            }
        }
        elements += c;
        data += bytes;
        begin += 2;
    }
    assert(false);
    __builtin_unreachable();
    return elements;
}

inline bool s_sequence::select(uint32_t rank, uint32_t& value) const {
    auto it = begin();
    uint32_t elements = it.skip_to_position(rank);
    if (it.has_next()) {
        rank -= elements;
        assert(rank < constants::chunk_size);
        switch (it.type()) {
            case type::sparse:
                value = select_sparse_chunk(it.data, it.blocks(), rank);
                break;
            case type::dense:
                value = select_bitmap(
                    it.data, constants::chunk_size_in_64bit_words, rank);
                break;
            case type::full:
                value = rank;
                break;
            default:
                assert(false);
                __builtin_unreachable();
        }
        value += it.id() << 16;
        return true;
    }
    return false;
}

}  // namespace sliced