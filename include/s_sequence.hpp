#pragma once

#include <immintrin.h>

#include "constants.hpp"

namespace sliced {

struct s_sequence {
    struct builder;

    s_sequence()
        : chunks(0)
        , m_pointers(nullptr)
        , m_header(nullptr)
        , m_data(nullptr) {}

    s_sequence(uint8_t const* addr) {
        uint16_t const* ptr = reinterpret_cast<uint16_t const*>(addr);
        chunks = 1 + *ptr++;
        m_pointers = reinterpret_cast<uint32_t const*>(ptr);
        uint64_t pointers_bytes =
            chunks / constants::associativity * sizeof(uint32_t) * 2;
        uint64_t header_bytes = chunks * 4 * sizeof(uint16_t);
        m_header = ptr + pointers_bytes / sizeof(uint16_t);
        m_data = addr + sizeof(uint16_t) + pointers_bytes + header_bytes;
    }

    size_t decode(uint32_t* out) const;
    size_t uncompress(uint64_t* out) const;
    bool select(uint32_t rank, uint32_t& value) const;
    bool contains(uint32_t value) const;
    uint32_t next_geq(uint32_t value) const;

    uint32_t const* pointers() const {
        return m_pointers;
    }

    uint16_t const* header() const {
        return m_header;
    }

    uint8_t const* data() const {
        return m_data;
    }

    inline uint32_t cardinality() const {
        static const uint32_t a = constants::associativity;
        auto const* h = header();
        auto const* p = pointers();
        uint32_t c = 0;
        uint32_t i = 0;
        // a pointer has the cardinality of the a chunks that it skips
        for (; i + a <= chunks; i += a) {
            c += *p;
            p += 2;
            h += 4 * a;
        }
        // four chunk headers at a time: cardinality - 1 is the second of
        // the four 16-bit fields of a header
        __m256i sum = _mm256_setzero_si256();
        for (; i + 4 <= chunks; i += 4) {
            sum = _mm256_add_epi64(
                sum, _mm256_and_si256(
                         _mm256_srli_epi64(
                             _mm256_loadu_si256((__m256i const*)h), 16),
                         _mm256_set1_epi64x(0xFFFF)));
            c += 4;
            h += 16;
        }
        const __m128i half = _mm_add_epi64(_mm256_castsi256_si128(sum),
                                           _mm256_extracti128_si256(sum, 1));
        c += uint32_t(_mm_cvtsi128_si64(half)) +
             uint32_t(_mm_extract_epi64(half, 1));
        for (; i != chunks; ++i) {
            c += *(h + 1) + 1;
            h += 4;
        }
        return c;
    }

    inline uint32_t size() const {
        return cardinality();
    }

    struct iterator {
        iterator()
            : pointers(nullptr)
            , header(nullptr)
            , data(nullptr)
            , begin(0)
            , end(0) {}

        iterator(s_sequence const& s, uint32_t begin, uint32_t end)
            : pointers(s.pointers())
            , header(s.header())
            , data(s.data())
            , begin(begin)
            , end(end) {}

        inline uint32_t id() const {
            // return *header;
            return has_next() ? *header : 65536;  // saturate
        }

        inline uint32_t base() const {
            return id() << 16;
        }

        inline uint32_t cardinality() const {
            return *(header + 1) + 1;
        }

        inline uint32_t type() const {
            return *(header + 2) & 255;
        }

        inline uint32_t blocks() const {
            return (*(header + 2) >> 8) + 1;
        }

        inline uint32_t offset() const {
            return *(header + 3);
        }

        inline void next() {
            data += offset();
            header += 4;
            begin += 1;
        }

        inline bool has_next() const {
            return begin < end;
        }

        void advance(uint32_t lower_bound) {
            while (id() < lower_bound and has_next()) next();
        }

        void skip_to_value(uint32_t lower_bound) {
            while (skip_position() < end and *skip_header() <= lower_bound) {
                data += *(pointers + 1);
                pointers += 2;
                header = skip_header();
                begin = skip_position();
            }
            advance(lower_bound);
        }

        uint32_t skip_to_position(uint32_t rank) {
            uint32_t elements = 0;
            while (skip_position() < end) {
                uint32_t c = *pointers;
                if (elements + c > rank) break;
                elements += c;
                data += *(pointers + 1);
                pointers += 2;
                header = skip_header();
                begin = skip_position();
            }

            while (has_next()) {
                uint32_t c = cardinality();
                if (elements + c > rank) return elements;
                elements += c;
                next();
            }

            return elements;
        }

        uint32_t const* pointers;
        uint16_t const* header;
        uint8_t const* data;
        uint32_t begin;
        uint32_t end;

    private:
        inline uint32_t skip_position() const {
            return begin + constants::associativity;
        }

        inline uint16_t const* skip_header() const {
            return header + 4 * constants::associativity;
        }
    };

    iterator begin() const {
        return iterator(*this, 0, chunks);
    }

    uint32_t chunks;

private:
    uint32_t const* m_pointers;
    uint16_t const* m_header;
    uint8_t const* m_data;
};

}  // namespace sliced