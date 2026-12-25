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

    The two smallest sequences lead: their chunks are intersected first and,
    if the result is empty, the other sequences are not looked at. The other
    chunks follow, sparse ones first. As long as only dense chunks were seen,
    the result is a bitmap of the whole chunk.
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
    uint32_t cur;    // ids[cur] are the live blocks
    uint32_t alive;  // how many
    bool whole_mode; // the result is in whole, not in ptr and cnt
    alignas(64) uint8_t scratch[256][32];
    alignas(64) uint64_t whole[constants::chunk_size_in_64bit_words];

    and_state() : g(0), cur(0), alive(0), whole_mode(false) {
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
            _mm256_store_si256((__m256i*)dst, v);
            return _mm256_testz_si256(v, v) ? 0 : uint32_t(and_state::bitmap);
        }
        m = members(vp, vx, cx);
        from = vx;
    } else if (cx == and_state::bitmap) {
        m = members(vx, vp, cp);
    } else {
        m = common_bytes(x, cx, p, cp);
    }
    _mm256_store_si256((__m256i*)dst, pack_bytes(m, from));
    return _mm_popcnt_u32(m);
}

static inline uint32_t block_type(uint32_t cardinality) {
    return LIKELY(cardinality < 31) ? cardinality : uint32_t(and_state::bitmap);
}

static const uint32_t many_blocks = 96;  // of 256

static inline void new_generation(and_state& s) {
    if (s.g > 0xFFFF0000u) {
        memset(s.gen, 0, sizeof(s.gen));
        s.g = 0;
    }
    s.g += 2;
    s.cur = 0;
    s.alive = 0;
    s.whole_mode = false;
}

/* The result is a sparse chunk: nothing is copied. */
static inline void start_sparse(and_state& s, chunk_ref const& c) {
    new_generation(s);
    const uint32_t g = s.g;
    uint8_t* live = s.ids[0];
    uint32_t alive = 0;
    uint8_t const* h = c.data;
    uint8_t const* data = h + 2 * c.blocks;
    uint8_t const* end = data;
    for (; h != end; h += 2) {
        const uint32_t id = *h, card = *(h + 1) + 1;
        live[alive++] = id;
        s.gen[id] = g;
        s.cnt[id] = block_type(card);
        s.ptr[id] = data;
        data += BYTES_BY_CARDINALITY(card);
    }
    s.alive = alive;
}

/* The result is the intersection of two sparse chunks. */
static inline void start_sparse_sparse(and_state& s, chunk_ref const& a,
                                       chunk_ref const& b) {
    new_generation(s);
    const uint32_t g = s.g;
    uint8_t* live = s.ids[0];
    uint32_t alive = 0;

#if SLICED_AVX512
    if (use_block_table(b.blocks, a.blocks)) {
        // b has more blocks: a table for it, and a is scanned
        block_tables& x = get_block_tables();
        x.table.build(b.data, b.blocks);
        uint8_t const* data = a.data + 2 * a.blocks;
        const uint32_t n =
            common_blocks(x.table, a.data, a.blocks, x.candidates);
        for (uint32_t i = 0; i != n; ++i) {
            const block_candidate c = x.candidates[i];
            const uint32_t id = c.id;
            uint8_t const* data_a = data + c.offset;
            uint32_t r;
            if (LIKELY(c.exact(data_a))) {
                _mm256_store_si256(
                    (__m256i*)s.scratch[id],
                    pack_bytes(c.mask,
                               _mm256_loadu_si256((__m256i const*)data_a)));
                r = _mm_popcnt_u32(c.mask);
            } else {
                const uint32_t e = x.table.entry[id];
                r = e == 0 ? 0  // b does not have the block
                           : and_blocks(
                                 data_a, block_type(c.cardinality()),
                                 x.table.data + block_table::offset(e),
                                 block_type(block_table::cardinality(e)),
                                 s.scratch[id]);
            }
            // no branch on r: generation g - 1 is never a live one
            live[alive] = id;
            alive += r != 0;
            s.gen[id] = g - (r == 0);
            s.cnt[id] = r;
            s.ptr[id] = s.scratch[id];
        }
        x.table.clear(b.data, b.blocks);
        s.alive = alive;
        return;
    }
#endif

    uint8_t const* h = a.data;
    uint8_t const* data = h + 2 * a.blocks;
    uint8_t const* end = data;
    uint8_t const* h1 = b.data;
    uint8_t const* data1 = h1 + 2 * b.blocks;
    uint8_t const* end1 = data1;
    for (; h != end; h += 2) {
        const uint32_t id = *h, card = *(h + 1) + 1;
        seek_block(h1, end1, data1, id);
        if (h1 == end1) break;
        if (*h1 == id) {
            const uint32_t r = and_blocks(data, block_type(card), data1,
                                          block_type(*(h1 + 1) + 1),
                                          s.scratch[id]);
            if (r != 0) {
                live[alive++] = id;
                s.gen[id] = g;
                s.cnt[id] = r;
                s.ptr[id] = s.scratch[id];
            }
        }
        data += BYTES_BY_CARDINALITY(card);
    }
    s.alive = alive;
}

/* The result is the intersection of two dense chunks, in s.whole. */
static inline void start_dense_dense(and_state& s, uint8_t const* x,
                                     uint8_t const* y) {
    new_generation(s);
    s.whole_mode = true;
    uint8_t* whole = reinterpret_cast<uint8_t*>(s.whole);
    uint8_t* live = s.ids[0];
    uint32_t alive = 0;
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
    s.alive = alive;
}

/* Intersects the result with one more chunk. */
static inline void apply(and_state& s, chunk_ref const& c) {
    uint8_t* live = s.ids[s.cur];
    uint8_t* next = s.ids[s.cur ^ 1];
    uint32_t alive = s.alive;
    uint32_t kept = 0;

    if (s.whole_mode) {
        uint8_t* whole = reinterpret_cast<uint8_t*>(s.whole);
        if (c.blocks == 0) {
            uint8_t const* y = c.data;
            if (alive > many_blocks) {
                start_dense_dense(s, whole, y);
                return;
            }
            for (uint32_t i = 0; i != alive; ++i) {
                const uint32_t id = live[i];
                __m256i* block = (__m256i*)(whole + 32 * id);
                const __m256i v = _mm256_and_si256(
                    _mm256_load_si256(block),
                    _mm256_loadu_si256((__m256i const*)(y + 32 * id)));
                _mm256_store_si256(block, v);
                next[kept] = id;
                kept += !_mm256_testz_si256(v, v);
            }
            s.alive = kept;
            s.cur ^= 1;
            return;
        }
        // from now on, block by block
        for (uint32_t i = 0; i != alive; ++i) {
            const uint32_t id = live[i];
            s.gen[id] = s.g;
            s.cnt[id] = and_state::bitmap;
            s.ptr[id] = whole + 32 * id;
        }
        s.whole_mode = false;
    }

    const uint32_t g = s.g;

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

    if (c.blocks == 0) {
        for (uint32_t i = 0; i != alive; ++i) {
            const uint32_t id = live[i];
            KEEP_IF_NOT_EMPTY(c.data + 32 * id, and_state::bitmap)
        }
    } else {
        uint8_t const* h = c.data;
        uint8_t const* data = h + 2 * c.blocks;
        uint8_t const* end = data;
        if (alive > c.blocks) {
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
#if SLICED_AVX512
        } else if (use_block_table(c.blocks, alive)) {
            // few live blocks: each of them is reached through the table
            block_table& t = get_block_tables().table;
            t.build(c.data, c.blocks);
            for (uint32_t i = 0; i != alive; ++i) {
                const uint32_t id = live[i];
                const uint32_t e = t.entry[id];
                if (e != 0) {
                    KEEP_IF_NOT_EMPTY(data + block_table::offset(e),
                                      block_type(block_table::cardinality(e)))
                }
            }
            t.clear(c.data, c.blocks);
#endif
        } else {
            // few live blocks: look for each of them in the chunk
            for (uint32_t i = 0; i != alive; ++i) {
                const uint32_t id = live[i];
                seek_block(h, end, data, id);
                if (h == end) break;
                if (*h == id) {
                    KEEP_IF_NOT_EMPTY(data, block_type(*(h + 1) + 1))
                }
            }
        }
    }
#undef KEEP_IF_NOT_EMPTY

    s.alive = kept;
    s.cur ^= 1;
    s.g = g + 1;
}

/* Writes the result. */
static inline size_t finish(and_state const& s, uint32_t base, uint32_t* out) {
    uint8_t const* live = s.ids[s.cur];
    const uint32_t alive = s.alive;
    uint32_t* p = out;
    if (s.whole_mode) {
        if (alive > many_blocks) {
            return decode_bitmap(s.whole, constants::chunk_size_in_64bit_words,
                                 base, out);
        }
        for (uint32_t i = 0; i != alive; ++i) {
            const uint32_t id = live[i];
            for (uint32_t w = 0; w != 4; ++w) {
                const uint64_t word = s.whole[4 * id + w];
                if (word) p = decode_word(word, base + 256 * id + 64 * w, p);
            }
        }
        return size_t(p - out);
    }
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

/* The result is the intersection of two chunks, none of them full. */
static inline void start_pair(and_state& s, chunk_ref const& a,
                              chunk_ref const& b) {
    if (a.blocks != 0 and b.blocks != 0) {
        if (a.blocks <= b.blocks) {
            start_sparse_sparse(s, a, b);
        } else {
            start_sparse_sparse(s, b, a);
        }
    } else if (a.blocks != 0) {
        start_sparse(s, a);
        apply(s, b);
    } else if (b.blocks != 0) {
        start_sparse(s, b);
        apply(s, a);
    } else {
        start_dense_dense(s, a.data, b.data);
    }
}

/* sparse chunks first, those with fewer blocks first */
static inline void sort_chunks(chunk_ref* c, uint32_t n) {
    for (uint32_t i = 1; i < n; ++i) {
        chunk_ref x = c[i];
        uint32_t j = i;
        for (; j != 0 and c[j - 1].key > x.key; --j) c[j] = c[j - 1];
        c[j] = x;
    }
}

/* The intersection of two chunks, none of them full, written directly. */
static inline size_t and_two(chunk_ref const& a, chunk_ref const& b,
                             uint32_t base, uint32_t* out) {
    if (a.blocks != 0 and b.blocks != 0) {
        if (a.blocks <= b.blocks) {
            return ss_intersect_chunk(a.data, b.data, a.blocks, b.blocks, base,
                                      out);
        }
        return ss_intersect_chunk(b.data, a.data, b.blocks, a.blocks, base,
                                  out);
    }
    if (a.blocks != 0) {
        return ds_intersect_chunk(b.data, a.data, a.blocks, base, out);
    }
    if (b.blocks != 0) {
        return ds_intersect_chunk(a.data, b.data, b.blocks, base, out);
    }
    return and_bitmaps(a.data, b.data, constants::chunk_size_in_64bit_words,
                       base, out);
}

/* c[0..n) are the chunks with the same id, none of them full; n >= 1 */
static inline size_t and_chunks(chunk_ref* c, uint32_t n, uint32_t base,
                                uint32_t* out) {
    if (n == 1) {
        if (c[0].blocks != 0) {
            return decode_sparse_chunk(c[0].data, c[0].blocks, base, out);
        }
        return decode_bitmap(reinterpret_cast<uint64_t const*>(c[0].data),
                             constants::chunk_size_in_64bit_words, base, out);
    }
    if (n == 2) return and_two(c[0], c[1], base, out);
    sort_chunks(c, n);
    and_state& s = get_and_state();
    start_pair(s, c[0], c[1]);
    for (uint32_t k = 2; k != n and s.alive != 0; ++k) apply(s, c[k]);
    return finish(s, base, out);
}

static inline chunk_ref make_chunk_ref(s_sequence::iterator const& it) {
    if (it.type() == type::sparse) return {it.data, it.blocks(), it.blocks()};
    return {it.data, 0, 1024 + it.cardinality()};
}

}  // namespace many

/*
    If the caller knows that the first two sequences are the smallest ones,
    it can say so with smallest_first: then the sizes are not computed.
*/
inline size_t intersection(std::vector<s_sequence>& sequences, uint32_t* out,
                           bool smallest_first = false) {
    using namespace many;
    const size_t n = sequences.size();
    if (n == 0) return 0;
    if (n == 1) return sequences[0].decode(out);
    uint32_t* in = out;

    static thread_local std::vector<s_sequence::iterator> iterators;
    static thread_local std::vector<chunk_ref> chunks;
    static thread_local std::vector<uint32_t> order;
    iterators.resize(n);
    chunks.resize(n);
    order.resize(n);

    /*
        The two smallest sequences lead. An iterator on another sequence is
        created only when the sequence is reached: most often the first two
        are enough to tell that the result is empty.
    */
    if (smallest_first) {
        for (size_t i = 0; i != n; ++i) order[i] = i;
    } else {
        uint32_t c0 = uint32_t(-1), c1 = uint32_t(-1);  // c0 <= c1
        uint32_t i0 = 0, i1 = 0;
        for (size_t i = 0; i != n; ++i) {
            const uint32_t c = sequences[i].cardinality();
            // without branches: they would be mispredicted
            const bool first = c < c0, second = c < c1;
            c1 = first ? c0 : (second ? c : c1);
            i1 = first ? i0 : (second ? uint32_t(i) : i1);
            c0 = first ? c : c0;
            i0 = first ? uint32_t(i) : i0;
        }
        if (i1 == i0) i1 = i0 == 0 ? 1 : 0;  // cardinalities of 2^32 - 1
        order[0] = i0;
        order[1] = i1;
        size_t k = 2;
        for (size_t i = 0; i != n; ++i) {
            if (i != i0 and i != i1) order[k++] = i;
        }
    }
    s_sequence::iterator& it0 = iterators[0];
    s_sequence::iterator& it1 = iterators[1];
    it0 = sequences[order[0]].begin();
    it1 = sequences[order[1]].begin();
    size_t ready = 2;
    and_state& s = get_and_state();

    while (true) {
        // the two smallest sequences must have the chunk
        uint32_t candidate = it0.id();
        while (true) {
            if (candidate == 65536) return size_t(out - in);
            advance_to(it1, candidate);
            const uint32_t id = it1.id();
            if (id == candidate) break;
            if (id == 65536) return size_t(out - in);
            advance_to(it0, id);
            candidate = it0.id();
        }
        const uint32_t base = candidate << 16;
        const bool full0 = it0.type() == type::full;
        const bool full1 = it1.type() == type::full;

        if (n == 2) {
            if (full0 and full1) {
                out += decode_full_chunk(base, out);
            } else if (full0) {
                out += decode_chunk(it1, out);
            } else if (full1) {
                out += decode_chunk(it0, out);
            } else {
                out += and_two(make_chunk_ref(it0), make_chunk_ref(it1), base,
                               out);
            }
            it0.next();
            continue;
        }

        // their intersection first: if it is empty, the others do not matter
        const bool started = !full0 and !full1;
        if (started) {
            start_pair(s, make_chunk_ref(it0), make_chunk_ref(it1));
            if (s.alive == 0) {
                it0.next();
                continue;
            }
        }

        uint32_t m = 0;
        bool all = true;
        for (size_t i = 2; i != n; ++i) {
            if (i == ready) {
                iterators[i] = sequences[order[i]].begin();
                ++ready;
            }
            auto& it = iterators[i];
            advance_to(it, candidate);
            const uint32_t id = it.id();
            if (id != candidate) {
                if (id == 65536) return size_t(out - in);
                advance_to(it0, id);
                all = false;
                break;
            }
            if (it.type() != type::full) chunks[m++] = make_chunk_ref(it);
        }
        if (!all) continue;

        if (started) {
            sort_chunks(chunks.data(), m);
            for (uint32_t k = 0; k != m and s.alive != 0; ++k) {
                apply(s, chunks[k]);
            }
            out += finish(s, base, out);
        } else {
            if (!full0) chunks[m++] = make_chunk_ref(it0);
            if (!full1) chunks[m++] = make_chunk_ref(it1);
            if (m == 0) {
                out += decode_full_chunk(base, out);
            } else {
                out += and_chunks(chunks.data(), m, base, out);
            }
        }
        it0.next();
    }
}

}  // namespace sliced
