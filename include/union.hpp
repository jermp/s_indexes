#pragma once

#include "constants.hpp"
#include "util.hpp"
#include "uncompress.hpp"
#include "decode.hpp"

namespace sliced {

#define DECODE(ptr)                                                 \
    uint8_t id = *ptr;                                              \
    int c = *(ptr + 1) + 1;                                         \
    int type = type::dense;                                         \
    int bytes = 32;                                                 \
    if (LIKELY(c < 31)) {                                           \
        bytes = c;                                                  \
        type = type::sparse;                                        \
    }                                                               \
    out += decode_block(data_##ptr, type, c, base + id * 256, out); \
    data_##ptr += bytes;                                            \
    ptr += 2;

inline uint32_t decode_block(uint8_t const* data, int type, int cardinality,
                             uint32_t base, uint32_t* out) {
    if (type == type::sparse) {
        return decode_sparse_block(data, cardinality, base, out);
    }
    return decode_bitmap(reinterpret_cast<uint64_t const*>(data),
                         constants::block_size_in_64bit_words, base, out);
}

inline size_t ss_union_block(uint8_t const* l, uint8_t const* r, int card_l,
                      int card_r, uint32_t base, uint32_t* out) {
    assert(card_l > 0 and
           card_l <= int(constants::block_sparseness_threshold - 2));
    assert(card_r > 0 and
           card_r <= int(constants::block_sparseness_threshold - 2));
    size_t size = 0;

    uint8_t const* end_l = l + card_l;
    uint8_t const* end_r = r + card_r;

    while (true) {
        if (*l < *r) {
            out[size++] = *l + base;
            ++l;
            if (l == end_l) break;
        } else if (*r < *l) {
            out[size++] = *r + base;
            ++r;
            if (r == end_r) break;
        } else {
            out[size++] = *l + base;
            ++l;
            ++r;
            if (l == end_l or r == end_r) break;
        }
    }

    if (l != end_l) {
        size += decode_sparse_block(l, end_l - l, base, out + size);
    }

    if (r != end_r) {
        size += decode_sparse_block(r, end_r - r, base, out + size);
    }

    return size;
}

inline size_t ds_union_block(uint8_t const* l, uint8_t const* r, int cardinality,
                      uint32_t base, uint32_t* out) {
    uint64_t x[4];
    memcpy(x, l, constants::block_size / 8);
    or_sparse_block(r, cardinality, x);
    return or_bitmaps(l, reinterpret_cast<uint8_t const*>(x),
                      constants::block_size_in_64bit_words, base, out);
}

#if SLICED_AVX512

/* The union of a block that is in one of the two chunks, or in both. */
static inline uint32_t* union_block_slow(uint8_t const* data_l, int cl,
                                         uint8_t const* data_r, int cr,
                                         uint32_t b, uint32_t* out) {
    if (cr == 0) {
        return out + decode_block(data_l, cl < 31 ? type::sparse : type::dense,
                                  cl, b, out);
    }
    if (cl == 0) {
        return out + decode_block(data_r, cr < 31 ? type::sparse : type::dense,
                                  cr, b, out);
    }
    if (cl < 31 and cr < 31) {  // through a bitmap of 256 bits
        uint64_t x[4] = {0, 0, 0, 0};
        or_sparse_block(data_l, cl, x);
        or_sparse_block(data_r, cr, x);
        for (uint32_t w = 0; w != 4; ++w) {
            if (x[w]) out = decode_word(x[w], b + 64 * w, out);
        }
        return out;
    }
    if (cl < 31) return out + ds_union_block(data_r, data_l, cl, b, out);
    if (cr < 31) return out + ds_union_block(data_l, data_r, cr, b, out);
    return out + or_bitmaps(data_l, data_r,
                            constants::block_size_in_64bit_words, b, out);
}

/*
    The headers of the two chunks are merged without branches that depend on
    the data: a block that is in one chunk only is united with an empty list.
*/
inline size_t ss_union_chunk(uint8_t const* l, uint8_t const* r, int blocks_l,
                             int blocks_r, uint32_t base, uint32_t* out) {
    assert(blocks_l >= 1 and blocks_l <= 256);
    assert(blocks_r >= 1 and blocks_r <= 256);
    uint8_t const* data_l = l + blocks_l * 2;
    uint8_t const* data_r = r + blocks_r * 2;
    uint8_t const* end_l = data_l;
    uint8_t const* end_r = data_r;
    uint32_t* in = out;

    while (l != end_l or r != end_r) {
        const uint32_t id_l = l != end_l ? *l : 256;
        const uint32_t id_r = r != end_r ? *r : 256;
        const bool take_l = id_l <= id_r;
        const bool take_r = id_r <= id_l;
        const int cl = take_l ? *(l + 1) + 1 : 0;
        const int cr = take_r ? *(r + 1) + 1 : 0;
        const uint32_t b = base + (take_l ? id_l : id_r) * 256;
        if (take_l and take_r and cl <= 16 and cr <= 16) {
            out = union_bytes(data_l, cl, data_r, cr, b, out);
        } else {
            out = union_block_slow(data_l, cl, data_r, cr, b, out);
        }
        data_l += cl < 31 ? cl : 32;
        data_r += cr < 31 ? cr : 32;
        l += 2 * take_l;
        r += 2 * take_r;
    }

    return size_t(out - in);
}

#else

inline size_t ss_union_chunk(uint8_t const* l, uint8_t const* r, int blocks_l,
                      int blocks_r, uint32_t base, uint32_t* out) {
    assert(blocks_l >= 1 and blocks_l <= 256);
    assert(blocks_r >= 1 and blocks_r <= 256);

    uint8_t const* data_l = l + blocks_l * 2;
    uint8_t const* data_r = r + blocks_r * 2;
    uint8_t const* end_l = data_l;
    uint8_t const* end_r = data_r;
    uint32_t* in = out;

    while (true) {
        if (*l < *r) {
            DECODE(l)
            if (l == end_l) break;
        } else if (*l > *r) {
            DECODE(r)
            if (r == end_r) break;
        } else {
            uint8_t id = *l;
            ++l;
            ++r;
            int cl = *l + 1;
            int cr = *r + 1;
            int type_l = type::dense;
            int type_r = type::dense;
            int bl = 32;
            int br = 32;

            if (LIKELY(cl < 31)) {
                bl = cl;
                type_l = type::sparse;
            }

            if (LIKELY(cr < 31)) {
                br = cr;
                type_r = type::sparse;
            }

            uint32_t b = base + id * 256;
            uint32_t n = 0;

            switch (block_pair(type_l, type_r)) {
                case block_pair(type::sparse, type::sparse):
                    n = ss_union_block(data_l, data_r, cl, cr, b, out);
                    break;
                case block_pair(type::sparse, type::dense):
                    n = ds_union_block(data_r, data_l, cl, b, out);
                    break;
                case block_pair(type::dense, type::sparse):
                    n = ds_union_block(data_l, data_r, cr, b, out);
                    break;
                case block_pair(type::dense, type::dense):
                    n = or_bitmaps(data_l, data_r,
                                   constants::block_size_in_64bit_words, b,
                                   out);
                    break;
                default:
                    assert(false);
                    __builtin_unreachable();
            }

            out += n;
            data_l += bl;
            data_r += br;
            ++l;
            ++r;

            if (l == end_l or r == end_r) { break; }
        }
    }

    while (l != end_l) { DECODE(l) }
    while (r != end_r) { DECODE(r) }

    return size_t(out - in);
}

#endif

/* l is a bitmap of 2^16 bits, r is a sparse chunk */
inline size_t ds_union_chunk(uint8_t const* l, uint8_t const* r, int blocks_r,
                             uint32_t base, uint32_t* out) {
    static thread_local std::vector<uint64_t> x(
        constants::chunk_size_in_64bit_words);
    memcpy(x.data(), l, constants::chunk_size / 8);
#if SLICED_AVX512
    or_sparse_chunk(r, blocks_r, x.data());
#else
    uint8_t const* data = r + blocks_r * 2;
    uint8_t const* end = data;
    for (; r != end; r += 2) {
        const int c = *(r + 1) + 1;
        uint64_t* block =
            x.data() + *r * constants::block_size_in_64bit_words;
        if (LIKELY(c < 31)) {
            or_sparse_block(data, c, block);
            data += c;
        } else {
            for (uint32_t k = 0; k != 4; ++k) {
                block[k] |= load_word(data + 8 * k);
            }
            data += 32;
        }
    }
#endif
    return decode_bitmap(x.data(), constants::chunk_size_in_64bit_words, base,
                         out);
}

inline size_t pairwise_union(s_sequence const& l, s_sequence const& r, uint32_t* out) {
    auto it_l = l.begin();
    auto it_r = r.begin();
    uint32_t* in = out;

    while (true) {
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
                        n = ss_union_chunk(it_l.data, it_r.data, blocks_l,
                                           blocks_r, base, out);
                    } else {
                        n = ss_union_chunk(it_r.data, it_l.data, blocks_r,
                                           blocks_l, base, out);
                    }
                    break;
                case chunk_pair(type::sparse, type::dense):
                    n = ds_union_chunk(it_r.data, it_l.data, it_l.blocks(),
                                       base, out);
                    break;
                case chunk_pair(type::sparse, type::full):
                    n = decode_full_chunk(base, out);
                    break;
                case chunk_pair(type::dense, type::sparse):
                    n = ds_union_chunk(it_l.data, it_r.data, it_r.blocks(),
                                       base, out);
                    break;
                case chunk_pair(type::dense, type::dense):
                    n = or_bitmaps(it_l.data, it_r.data,
                                   constants::chunk_size_in_64bit_words, base,
                                   out);
                    break;
                case chunk_pair(type::dense, type::full):
                    n = decode_full_chunk(base, out);
                    break;
                case chunk_pair(type::full, type::sparse):
                    n = decode_full_chunk(base, out);
                    break;
                case chunk_pair(type::full, type::dense):
                    n = decode_full_chunk(base, out);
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
            if (!it_l.has_next() or !it_r.has_next()) break;

        } else if (id_l < id_r) {
            out += decode_chunk(it_l, out);
            it_l.next();
            if (!it_l.has_next()) break;
        } else {
            out += decode_chunk(it_r, out);
            it_r.next();
            if (!it_r.has_next()) break;
        }
    }

    while (it_l.has_next()) {
        out += decode_chunk(it_l, out);
        it_l.next();
    }

    while (it_r.has_next()) {
        out += decode_chunk(it_r, out);
        it_r.next();
    }

    return size_t(out - in);
}

}  // namespace sliced