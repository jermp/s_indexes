#pragma once

#include "decode.hpp"
#include "uncompress.hpp"

namespace sliced {

/*
    Union of many sequences.

    A chunk that is in one sequence only is decoded directly, and so is a
    block that is in one chunk only. A bitmap is built only for the blocks
    that are in more than one chunk, or for the whole chunk if there is a
    dense one.
*/

namespace many {

/* sparse chunks with this many blocks in total are or-ed through a bitmap */
static const uint32_t or_through_bitmap = 256;

struct or_chunk_ref {
    uint8_t const* data;
    uint32_t blocks;  // 0 if the chunk is dense
};

struct or_state {
    static const uint8_t bitmap = 255;  // a bitmap in the compressed data
    static const uint8_t merged = 254;  // a bitmap in blocks[id]

    uint8_t const* ptr[256];
    uint8_t cnt[256];
    alignas(64) uint64_t blocks[256][4];
    alignas(64) uint64_t whole[constants::chunk_size_in_64bit_words];
};

static inline or_state& get_or_state() {
    static thread_local or_state s;
    return s;
}

static inline void or_words(uint64_t* to, uint8_t const* from) {
    _mm256_storeu_si256(
        (__m256i*)to, _mm256_or_si256(_mm256_loadu_si256((__m256i const*)to),
                                      _mm256_loadu_si256((__m256i const*)from)));
}

#if !SLICED_AVX512

/* or-s a sparse chunk into a bitmap of 2^16 bits */
static inline void or_sparse_chunk(uint8_t const* h, uint32_t blocks,
                                   uint64_t* bitmap) {
    uint8_t const* data = h + 2 * blocks;
    uint8_t const* end = data;
    for (; h != end; h += 2) {
        const uint32_t id = *h;
        const int c = *(h + 1) + 1;
        __m256i* block =
            (__m256i*)(bitmap + id * constants::block_size_in_64bit_words);
        _mm256_storeu_si256(block, _mm256_or_si256(_mm256_loadu_si256(block),
                                                   block_bitmap(data, c)));
        data += BYTES_BY_CARDINALITY(c);
    }
}

#endif

/* or-s a dense chunk into a bitmap of 2^16 bits */
static inline void or_dense_chunk(uint8_t const* from, uint64_t* bitmap) {
    for (uint32_t i = 0; i != constants::chunk_size / 8; i += 64) {
        __m256i* to = (__m256i*)(reinterpret_cast<uint8_t*>(bitmap) + i);
        const __m256i a =
            _mm256_or_si256(_mm256_loadu_si256(to),
                            _mm256_loadu_si256((__m256i const*)(from + i)));
        const __m256i b = _mm256_or_si256(
            _mm256_loadu_si256(to + 1),
            _mm256_loadu_si256((__m256i const*)(from + i + 32)));
        _mm256_storeu_si256(to, a);
        _mm256_storeu_si256(to + 1, b);
    }
}

/* with this many full blocks out of 256, the lists in a full block are
   skipped */
static const uint32_t min_full_blocks_to_skip = 64;

/*
    or-s the sparse chunks of c[0..n) into a bitmap of 2^16 bits.

    If dense is true, some dense chunks are already in the bitmap, and they
    can have long runs of ones: if enough blocks are full, the lists that
    fall in a full block are skipped.
*/
static inline void or_sparse(or_chunk_ref const* c, uint32_t n,
                             uint64_t* bitmap, bool dense) {
#if SLICED_AVX512
    if (dense and full_blocks(bitmap) >= min_full_blocks_to_skip) {
        for (uint32_t i = 0; i != n; ++i) {
            if (c[i].blocks != 0) {
                or_sparse_chunk<true>(c[i].data, c[i].blocks, bitmap);
            }
        }
        return;
    }
#else
    (void)dense;
#endif
    for (uint32_t i = 0; i != n; ++i) {
        if (c[i].blocks != 0) or_sparse_chunk(c[i].data, c[i].blocks, bitmap);
    }
}

/* c[0..n) are the chunks with the same id, none of them full; n >= 2 */
static inline size_t or_chunks(or_chunk_ref const* c, uint32_t n, uint32_t base,
                               uint32_t* out) {
    or_state& s = get_or_state();

    uint32_t dense = 0;
    for (uint32_t i = 0; i != n; ++i) dense += c[i].blocks == 0;

    if (dense != 0) {
        bool first = true;
        for (uint32_t i = 0; i != n; ++i) {
            if (c[i].blocks != 0) continue;
            if (first) {
                memcpy(s.whole, c[i].data, constants::chunk_size / 8);
                first = false;
            } else {
                or_dense_chunk(c[i].data, s.whole);
            }
        }
        or_sparse(c, n, s.whole, true);
        return decode_bitmap(s.whole, constants::chunk_size_in_64bit_words,
                             base, out, true);
    }

#if SLICED_AVX512
    {
        // many blocks: through a bitmap of the whole chunk
        uint32_t blocks = 0;
        for (uint32_t i = 0; i != n; ++i) blocks += c[i].blocks;
        if (blocks >= or_through_bitmap) {
            memset(s.whole, 0, constants::chunk_size / 8);
            or_sparse(c, n, s.whole, false);
            return decode_bitmap(s.whole, constants::chunk_size_in_64bit_words,
                                 base, out, true);
        }
    }
#endif

    uint64_t touched[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i != n; ++i) {
        uint8_t const* h = c[i].data;
        uint8_t const* data = h + 2 * c[i].blocks;
        uint8_t const* end = data;
        for (; h != end; h += 2) {
            const uint32_t id = *h;
            const int card = *(h + 1) + 1;
            const uint8_t t = LIKELY(card < 31) ? card : or_state::bitmap;
            const uint64_t bit = uint64_t(1) << (id & 63);
            if ((touched[id >> 6] & bit) == 0) {
                touched[id >> 6] |= bit;
                s.ptr[id] = data;
                s.cnt[id] = t;
            } else {
                uint64_t* block = s.blocks[id];
                if (s.cnt[id] != or_state::merged) {
                    if (s.cnt[id] == or_state::bitmap) {
                        memcpy(block, s.ptr[id], 32);
                    } else {
                        _mm256_store_si256((__m256i*)block,
                                           _mm256_setzero_si256());
                        or_sparse_block(s.ptr[id], s.cnt[id], block);
                    }
                    s.cnt[id] = or_state::merged;
                }
                if (t == or_state::bitmap) {
                    or_words(block, data);
                } else {
                    or_sparse_block(data, card, block);
                }
            }
            data += BYTES_BY_CARDINALITY(card);
        }
    }

    uint32_t* p = out;
    for (uint32_t w = 0; w != 4; ++w) {
        for (uint64_t t = touched[w]; t != 0; t &= t - 1) {
            const uint32_t id = 64 * w + __builtin_ctzll(t);
            const uint32_t b = base + id * 256;
            const uint32_t type = s.cnt[id];
            if (type < or_state::merged) {
                p = decode_bytes(_mm256_loadu_si256((__m256i const*)s.ptr[id]),
                                 type, b, p);
            } else {
                uint8_t const* x = type == or_state::merged
                                       ? reinterpret_cast<uint8_t const*>(
                                             s.blocks[id])
                                       : s.ptr[id];
                for (uint32_t k = 0; k != 4; ++k) {
                    const uint64_t word = load_word(x + 8 * k);
                    if (word) p = decode_word(word, b + 64 * k, p);
                }
            }
        }
    }
    return size_t(p - out);
}

}  // namespace many

inline size_t union_many(std::vector<s_sequence>& sequences, uint32_t* out) {
    using namespace many;
    const size_t n = sequences.size();
    if (n == 0) return 0;
    uint32_t* in = out;

    static thread_local std::vector<s_sequence::iterator> iterators;
    static thread_local std::vector<or_chunk_ref> chunks;
    static thread_local std::vector<uint32_t> at;
    iterators.resize(n);
    chunks.resize(n);
    at.resize(n);

    uint32_t header = 65536;
    for (size_t i = 0; i != n; ++i) {
        iterators[i] = sequences[i].begin();
        header = std::min(header, iterators[i].id());
    }

    while (header < 65536) {
        const uint32_t base = header << 16;
        uint32_t m = 0;
        bool full = false;
        uint32_t next = 65536;
        for (size_t i = 0; i != n; ++i) {
            auto const& it = iterators[i];
            const uint32_t id = it.id();
            if (id != header) {
                next = std::min(next, id);
                continue;
            }
            const uint32_t t = it.type();
            full |= t == type::full;
            chunks[m] = {it.data, t == type::sparse ? it.blocks() : 0};
            at[m++] = i;
        }

        if (full) {
            out += decode_full_chunk(base, out);
        } else if (m == 1) {
            out += decode_chunk(iterators[at[0]], out);
        } else {
            out += or_chunks(chunks.data(), m, base, out);
        }

        for (uint32_t k = 0; k != m; ++k) {
            auto& it = iterators[at[k]];
            it.next();
            next = std::min(next, it.id());
        }
        header = next;
    }

    return size_t(out - in);
}

}  // namespace sliced
