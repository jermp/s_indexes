#pragma once

#include "decode.hpp"
#include "intersection.hpp"

namespace sliced {

/*
    Intersection of many sequences.

    The chunks with the same id are intersected block by block. For each of
    the 256 blocks of the chunk we keep the current result as a pointer to
    either a list of at most 30 bytes or to a bitmap of 256 bits. At the
    beginning these pointers point into the compressed data of the smallest
    chunk, so nothing is copied or uncompressed up front. Only the blocks
    that are still non-empty ("live") are looked at in the next chunks.

    Dense chunks are intersected last; if all the chunks are dense, their
    bitmaps are and-ed directly.
*/

namespace many {

struct chunk_ref {
    uint8_t const* data;
    uint32_t blocks;  // 0 if the chunk is dense
    uint32_t key;     // order of evaluation
};

struct and_state {
    static const uint8_t bitmap = 255;

    uint8_t const* ptr[256];
    uint32_t gen[256];
    uint8_t cnt[256];  // 1..30: list size; 255: bitmap
    uint8_t ids[2][256 + 8];
    uint32_t g;
    alignas(64) uint8_t scratch[256][32];
    alignas(64) uint64_t whole[constants::chunk_size_in_64bit_words];

    and_state() : g(0) {
        memset(gen, 0, sizeof(gen));
    }
};

static inline and_state& get_and_state() {
    static thread_local and_state s;
    return s;
}

/* Move to the first chunk whose id is >= id, keeping the data pointer valid. */
static inline void advance_to(s_sequence::iterator& it, uint32_t id) {
    static const uint32_t a = constants::associativity;
    while (it.begin < it.end and *it.header < id) {
        if ((it.begin & (a - 1)) == 0 and it.begin + a < it.end and
            *(it.header + 4 * a) <= id) {
            it.data += it.pointers[2 * (it.begin / a) + 1];
            it.header += 4 * a;
            it.begin += a;
        } else {
            it.next();
        }
    }
}

/*
    All the chunks are dense. The first two bitmaps are and-ed entirely;
    then only the blocks that are still non-empty are and-ed with the others.
*/
static inline size_t and_dense(and_state& s, chunk_ref const* c, uint32_t n,
                               uint32_t base, uint32_t* out) {
    static const uint32_t many = 96;  // of 256 blocks
    uint8_t* whole = reinterpret_cast<uint8_t*>(s.whole);
    uint8_t* live = s.ids[0];
    uint8_t* next = s.ids[1];
    uint32_t alive = 0;
    uint8_t const* x = c[0].data;
    for (uint32_t k = 1; k != n; ++k) {
        uint8_t const* y = c[k].data;
        if (k == 1 or alive > many) {
            alive = 0;
            for (uint32_t i = 0; i != 256; i += 2) {
                const __m256i a =
                    _mm256_and_si256(_mm256_loadu_si256((__m256i const*)(x + 32 * i)),
                                     _mm256_loadu_si256((__m256i const*)(y + 32 * i)));
                const __m256i b = _mm256_and_si256(
                    _mm256_loadu_si256((__m256i const*)(x + 32 * i + 32)),
                    _mm256_loadu_si256((__m256i const*)(y + 32 * i + 32)));
                _mm256_store_si256((__m256i*)(whole + 32 * i), a);
                _mm256_store_si256((__m256i*)(whole + 32 * i + 32), b);
                live[alive] = i;
                alive += !_mm256_testz_si256(a, a);
                live[alive] = i + 1;
                alive += !_mm256_testz_si256(b, b);
            }
        } else {
            uint32_t kept = 0;
            for (uint32_t i = 0; i != alive; ++i) {
                const uint32_t id = live[i];
                __m256i* block = (__m256i*)(whole + 32 * id);
                const __m256i v =
                    _mm256_and_si256(_mm256_load_si256(block),
                                     _mm256_loadu_si256((__m256i const*)(y + 32 * id)));
                _mm256_store_si256(block, v);
                next[kept] = id;
                kept += !_mm256_testz_si256(v, v);
            }
            alive = kept;
            std::swap(live, next);
        }
        if (alive == 0) return 0;
        x = whole;
    }
    if (alive > many) {
        return decode_bitmap(s.whole, constants::chunk_size_in_64bit_words,
                             base, out);
    }
    uint32_t* p = out;
    for (uint32_t i = 0; i != alive; ++i) {
        const uint32_t id = live[i];
        for (uint32_t w = 0; w != 4; ++w) {
            const uint64_t word = s.whole[4 * id + w];
            if (word) p = decode_word(word, base + 256 * id + 64 * w, p);
        }
    }
    return size_t(p - out);
}

/*
    Intersect two blocks, each one a list of bytes (c is its size) or a bitmap
    (c is and_state::bitmap). The result is written to dst, which can be p or
    x. Returns the type of the result, 0 if it is empty.
*/
static inline uint32_t and_blocks(uint8_t const* p, uint32_t cp,
                                  uint8_t const* x, uint32_t cx, uint8_t* dst) {
    const __m256i vp = _mm256_loadu_si256((__m256i const*)p);
    const __m256i vx = _mm256_loadu_si256((__m256i const*)x);
    uint32_t m;
    __m256i from = vp;
    if (cp == and_state::bitmap) {
        if (cx == and_state::bitmap) {
            const __m256i v = _mm256_and_si256(vp, vx);
            if (_mm256_testz_si256(v, v)) return 0;
            _mm256_store_si256((__m256i*)dst, v);
            return and_state::bitmap;
        }
        m = members(vp, vx, cx);
        from = vx;
    } else if (cx == and_state::bitmap) {
        m = members(vx, vp, cp);
    } else {
        m = common_bytes(x, cx, p, cp);
    }
    if (m == 0) return 0;
    _mm256_store_si256((__m256i*)dst, pack_bytes(m, from));
    return _mm_popcnt_u32(m);
}

static inline uint32_t block_type(uint32_t cardinality) {
    return LIKELY(cardinality < 31) ? cardinality : uint32_t(and_state::bitmap);
}

/* c[0..n) are the chunks with the same id, none of them full; n >= 1 */
static inline size_t and_chunks(chunk_ref* c, uint32_t n, uint32_t base,
                                uint32_t* out) {
    // sparse chunks first, those with fewer blocks first
    for (uint32_t i = 1; i < n; ++i) {
        chunk_ref x = c[i];
        uint32_t j = i;
        for (; j != 0 and c[j - 1].key > x.key; --j) c[j] = c[j - 1];
        c[j] = x;
    }

    if (n == 1) {
        if (c[0].blocks != 0) {
            return decode_sparse_chunk(c[0].data, c[0].blocks, base, out);
        }
        return decode_bitmap(reinterpret_cast<uint64_t const*>(c[0].data),
                             constants::chunk_size_in_64bit_words, base, out);
    }

    if (n == 2) {  // the result is written directly
        if (c[1].blocks != 0) {
            return ss_intersect_chunk(c[0].data, c[1].data, c[0].blocks,
                                      c[1].blocks, base, out);
        }
        if (c[0].blocks != 0) {
            return ds_intersect_chunk(c[1].data, c[0].data, c[0].blocks, base,
                                      out);
        }
        return and_bitmaps(c[0].data, c[1].data,
                           constants::chunk_size_in_64bit_words, base, out);
    }

    and_state& s = get_and_state();

    if (c[0].blocks == 0) return and_dense(s, c, n, base, out);

    uint32_t g = ++s.g;
    uint8_t* live = s.ids[0];
    uint8_t* next = s.ids[1];
    uint32_t alive = 0;
    uint32_t k = 1;

    {
        uint8_t const* h = c[0].data;
        uint8_t const* data = h + 2 * c[0].blocks;
        uint8_t const* end = data;
        if (c[1].blocks != 0) {
            // the blocks that are in both of the first two chunks
            uint8_t const* h1 = c[1].data;
            uint8_t const* data1 = h1 + 2 * c[1].blocks;
            uint8_t const* end1 = data1;
            for (; h != end; h += 2) {
                const uint32_t id = *h, card = *(h + 1) + 1;
                seek_block(h1, end1, data1, id);
                if (h1 == end1) break;
                if (*h1 == id) {
                    const uint32_t r =
                        and_blocks(data, block_type(card), data1,
                                   block_type(*(h1 + 1) + 1), s.scratch[id]);
                    if (r != 0) {
                        live[alive++] = id;
                        s.gen[id] = g;
                        s.cnt[id] = r;
                        s.ptr[id] = s.scratch[id];
                    }
                }
                data += BYTES_BY_CARDINALITY(card);
            }
            k = 2;
        } else {
            // the blocks of the first chunk: nothing is copied
            for (; h != end; h += 2) {
                const uint32_t id = *h, card = *(h + 1) + 1;
                live[alive++] = id;
                s.gen[id] = g;
                s.cnt[id] = block_type(card);
                s.ptr[id] = data;
                data += BYTES_BY_CARDINALITY(card);
            }
        }
    }

#define KEEP_IF_NOT_EMPTY(x, cx)                                         \
    {                                                                    \
        const uint32_t r =                                               \
            and_blocks(s.ptr[id], s.cnt[id], x, cx, s.scratch[id]);      \
        if (r != 0) {                                                    \
            s.cnt[id] = r;                                               \
            s.ptr[id] = s.scratch[id];                                   \
            s.gen[id] = g + 1;                                           \
            next[kept++] = id;                                           \
        }                                                                \
    }

    for (; k != n and alive != 0; ++k) {
        uint32_t kept = 0;
        if (c[k].blocks == 0) {
            for (uint32_t i = 0; i != alive; ++i) {
                const uint32_t id = live[i];
                KEEP_IF_NOT_EMPTY(c[k].data + 32 * id, and_state::bitmap)
            }
        } else {
            uint8_t const* h = c[k].data;
            uint8_t const* data = h + 2 * c[k].blocks;
            uint8_t const* end = data;
            if (alive <= c[k].blocks) {
                // few live blocks: look for each of them in the chunk
                for (uint32_t i = 0; i != alive; ++i) {
                    const uint32_t id = live[i];
                    seek_block(h, end, data, id);
                    if (h == end) break;
                    if (*h == id) {
                        KEEP_IF_NOT_EMPTY(data, block_type(*(h + 1) + 1))
                    }
                }
            } else {
                // few blocks in the chunk: check if each of them is live
                const uint32_t last = live[alive - 1];
                for (; h != end; h += 2) {
                    const uint32_t id = *h, card = *(h + 1) + 1;
                    if (id > last) break;
                    if (s.gen[id] == g) {
                        KEEP_IF_NOT_EMPTY(data, block_type(card))
                    }
                    data += BYTES_BY_CARDINALITY(card);
                }
            }
        }
        alive = kept;
        std::swap(live, next);
        g += 1;
    }
#undef KEEP_IF_NOT_EMPTY
    s.g = g;

    uint32_t* p = out;
    for (uint32_t i = 0; i != alive; ++i) {
        const uint32_t id = live[i], b = base + id * 256;
        uint8_t const* x = s.ptr[id];
        if (s.cnt[id] == and_state::bitmap) {
            for (uint32_t w = 0; w != 4; ++w) {
                const uint64_t word = load_word(x + 8 * w);
                if (word) p = decode_word(word, b + 64 * w, p);
            }
        } else {
            p = decode_bytes(_mm256_loadu_si256((__m256i const*)x), s.cnt[id],
                             b, p);
        }
    }
    return size_t(p - out);
}

}  // namespace many

inline size_t intersection(std::vector<s_sequence>& sequences, uint32_t* out) {
    using namespace many;
    const size_t n = sequences.size();
    if (n == 0) return 0;
    uint32_t* in = out;

    static thread_local std::vector<s_sequence::iterator> iterators;
    static thread_local std::vector<chunk_ref> chunks;
    static thread_local std::vector<uint64_t> order;
    iterators.resize(n);
    chunks.resize(n);
    order.resize(n);

    /*
        The sequence with fewest chunks leads. An iterator is created only
        when its sequence is reached: most often the first few sequences
        are enough to tell that the result is empty.
    */
    for (size_t i = 0; i != n; ++i) {
        const uint64_t key = (uint64_t(sequences[i].begin().end) << 32) | i;
        size_t j = i;
        for (; j != 0 and order[j - 1] > key; --j) order[j] = order[j - 1];
        order[j] = key;
    }
    iterators[0] = sequences[uint32_t(order[0])].begin();
    size_t ready = 1;

    uint32_t candidate = iterators[0].id();
    size_t i = 1;
    while (candidate < 65536) {
        for (; i < n; ++i) {
            if (i == ready) {
                iterators[i] = sequences[uint32_t(order[i])].begin();
                ++ready;
            }
            advance_to(iterators[i], candidate);
            const uint32_t val = iterators[i].id();
            if (val != candidate) {
                candidate = val;
                i = 0;
                break;
            }
        }
        if (i == n) {
            uint32_t m = 0;
            for (size_t k = 0; k != n; ++k) {
                auto const& it = iterators[k];
                const uint32_t t = it.type();
                if (t == type::full) continue;
                if (t == type::sparse) {
                    chunks[m++] = {it.data, it.blocks(), it.blocks()};
                } else {
                    chunks[m++] = {it.data, 0, 1024 + it.cardinality()};
                }
            }
            const uint32_t base = candidate << 16;
            if (m == 0) {
                out += decode_full_chunk(base, out);
            } else {
                out += and_chunks(chunks.data(), m, base, out);
            }
            iterators[0].next();
            candidate = iterators[0].id();
            i = 1;
        }
    }

    return size_t(out - in);
}

}  // namespace sliced
