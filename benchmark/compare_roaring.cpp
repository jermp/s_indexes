/*
    Slicing against Roaring (CRoaring), on one dataset.

    The dataset is a directory with one text file per list, as in the
    directory benchmarks/realdata of CRoaring: each file has the integers of
    one list, separated by commas.

    Both libraries answer the same queries and write each result as an array
    of 32-bit integers. The results are compared: if they differ, the program
    says so and fails. The output has one line per measure:

        dataset <tab> measure <tab> library <tab> value

    See README.md for what is measured and how.
*/

#include <dirent.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "roaring.h"

#include "../external/essentials/include/essentials.hpp"
#include "builder.hpp"
#include "s_index.hpp"
#include "decode.hpp"
#include "intersection.hpp"
#include "intersection_many.hpp"
#include "union.hpp"
#include "union_many.hpp"
#include "select.hpp"
#include "contains.hpp"
#include "next_geq.hpp"

using namespace sliced;

typedef std::chrono::steady_clock clock_type;

static const size_t num_pairs = 10000;
static const size_t num_many_way_queries = 2000;
static const size_t num_point_queries = 100000;

static std::string dataset;
static int runs = 7;
static bool results_differ = false;
static volatile uint64_t sink;

/* a checksum of a result */
static inline uint64_t checksum(uint32_t const* out, size_t n) {
    uint64_t h = n;
    for (size_t i = 0; i != n; ++i) h += uint64_t(out[i]) * (i + 1);
    return h;
}

struct measure {
    double ns;          // per query, the minimum over the runs
    uint64_t checksum;  // of all the results
};

/* f(false) is timed; f(true) returns the checksum of the results */
template <typename F>
static measure run(size_t queries, F f) {
    double best = 1e300;
    for (int r = 0; r != runs; ++r) {
        auto start = clock_type::now();
        sink = f(false);
        auto stop = clock_type::now();
        best = std::min(
            best,
            std::chrono::duration<double, std::nano>(stop - start).count());
    }
    return {best / queries, f(true)};
}

static void print(std::string const& what, std::string const& library,
                  double value) {
    printf("%s\t%s\t%s\t%.4f\n", dataset.c_str(), what.c_str(),
           library.c_str(), value);
    fflush(stdout);
}

static void compare(std::string const& what, measure slicing,
                    measure roaring) {
    print(what, "slicing", slicing.ns);
    print(what, "roaring", roaring.ns);
    if (slicing.checksum != roaring.checksum) {
        fprintf(stderr, "ERROR: %s on %s: the results differ\n", what.c_str(),
                dataset.c_str());
        results_differ = true;
    }
}

static std::vector<std::vector<uint32_t>> read_lists(std::string const& dir) {
    std::vector<std::string> files;
    DIR* d = opendir(dir.c_str());
    if (!d) {
        fprintf(stderr, "cannot open directory %s\n", dir.c_str());
        exit(1);
    }
    while (struct dirent* e = readdir(d)) {
        std::string name = e->d_name;
        if (name.size() > 4 and name.substr(name.size() - 4) == ".txt") {
            files.push_back(name);
        }
    }
    closedir(d);
    std::sort(files.begin(), files.end());

    std::vector<std::vector<uint32_t>> lists;
    for (auto const& name : files) {
        std::ifstream in(dir + "/" + name);
        std::stringstream content;
        content << in.rdbuf();
        std::string text = content.str();
        std::vector<uint32_t> list;
        char const* p = text.c_str();
        while (*p) {
            if (*p >= '0' and *p <= '9') {
                char* end;
                list.push_back(strtoul(p, &end, 10));
                p = end;
            } else {
                ++p;
            }
        }
        std::sort(list.begin(), list.end());
        list.erase(std::unique(list.begin(), list.end()), list.end());
        if (!list.empty()) lists.push_back(std::move(list));
    }
    return lists;
}

static uint64_t file_size(std::string const& filename) {
    std::ifstream in(filename, std::ios::binary | std::ios::ate);
    return in.tellg();
}

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "%s dataset_directory dataset_name work_directory [runs]\n",
                argv[0]);
        return 1;
    }
    dataset = argv[2];
    const std::string work = argv[3];
    if (argc > 4) runs = atoi(argv[4]);

    const auto lists = read_lists(argv[1]);
    const size_t n = lists.size();
    if (n < 2) {
        fprintf(stderr, "no lists in %s\n", argv[1]);
        return 1;
    }
    uint64_t integers = 0;
    uint32_t universe = 0;
    for (auto const& l : lists) {
        integers += l.size();
        universe = std::max(universe, l.back() + 1);
    }

    /* Slicing: the collection is written in the format of the library, then
       the index is built, saved and memory-mapped. */
    const std::string collection_filename = work + "/" + dataset + ".collection";
    const std::string index_filename = work + "/" + dataset + ".index";
    {
        std::ofstream out(collection_filename, std::ios::binary);
        auto write = [&](uint32_t x) { out.write((char const*)&x, sizeof(x)); };
        write(1);
        write(universe);
        for (auto const& l : lists) {
            write(l.size());
            out.write((char const*)l.data(), l.size() * sizeof(uint32_t));
        }
    }
    {
        // the builders print to the standard output: silence them
        std::streambuf* saved = std::cout.rdbuf(nullptr);
        parameters params;
        params.collection_filename = collection_filename;
        s_index::builder builder(params);
        builder.build();
        essentials::save<s_index::builder>(builder, index_filename.c_str());
        std::cout.rdbuf(saved);
    }
    s_index index;
    index.mmap(index_filename.c_str());
    if (index.size() != n) {
        fprintf(stderr, "ERROR: %zu sequences for %zu lists\n", index.size(), n);
        return 1;
    }

    /* Roaring: with and without run containers; the timings are with them. */
    std::vector<roaring_bitmap_t*> R(n);
    std::vector<uint32_t> cardinality(n);
    uint64_t roaring_bytes = 0, roaring_bytes_no_runs = 0;
    for (size_t i = 0; i != n; ++i) {
        R[i] = roaring_bitmap_of_ptr(lists[i].size(), lists[i].data());
        roaring_bitmap_shrink_to_fit(R[i]);
        roaring_bytes_no_runs += roaring_bitmap_portable_size_in_bytes(R[i]);
        roaring_bitmap_run_optimize(R[i]);
        roaring_bitmap_shrink_to_fit(R[i]);
        roaring_bytes += roaring_bitmap_portable_size_in_bytes(R[i]);
        cardinality[i] = lists[i].size();
    }

    print("lists", "-", n);
    print("integers", "-", integers);
    print("bits_per_integer", "slicing",
          8.0 * file_size(index_filename) / integers);
    print("bits_per_integer", "roaring", 8.0 * roaring_bytes / integers);
    print("bits_per_integer", "roaring_no_runs",
          8.0 * roaring_bytes_no_runs / integers);

    std::vector<uint32_t> out(size_t(universe) + constants::chunk_size +
                              constants::output_slack);
    std::mt19937 rng(42);
    auto random_list = [&]() { return uint32_t(rng() % n); };

    /* decode: every list of the collection */
    compare("decode",
            run(integers,
                [&](bool check) {
                    uint64_t h = 0;
                    for (size_t i = 0; i != n; ++i) {
                        size_t k = index[i].decode(out.data());
                        h += check ? checksum(out.data(), k) : k;
                    }
                    return h;
                }),
            run(integers, [&](bool check) {
                uint64_t h = 0;
                for (size_t i = 0; i != n; ++i) {
                    roaring_bitmap_to_uint32_array(R[i], out.data());
                    h += check ? checksum(out.data(), cardinality[i])
                               : cardinality[i];
                }
                return h;
            }));

    /* intersection and union of two lists */
    std::vector<std::pair<uint32_t, uint32_t>> pairs(num_pairs);
    for (auto& p : pairs) p = {random_list(), random_list()};

    auto roaring_result = [&](roaring_bitmap_t* t, bool check) {
        const size_t k = roaring_bitmap_get_cardinality(t);
        roaring_bitmap_to_uint32_array(t, out.data());
        roaring_bitmap_free(t);
        return check ? checksum(out.data(), k) : uint64_t(k);
    };

    compare("and_2",
            run(pairs.size(),
                [&](bool check) {
                    uint64_t h = 0;
                    for (auto p : pairs) {
                        size_t k = pairwise_intersection(
                            index[p.first], index[p.second], out.data());
                        h += check ? checksum(out.data(), k) : k;
                    }
                    return h;
                }),
            run(pairs.size(), [&](bool check) {
                uint64_t h = 0;
                for (auto p : pairs) {
                    h += roaring_result(
                        roaring_bitmap_and(R[p.first], R[p.second]), check);
                }
                return h;
            }));

    compare("or_2",
            run(pairs.size(),
                [&](bool check) {
                    uint64_t h = 0;
                    for (auto p : pairs) {
                        size_t k = pairwise_union(index[p.first],
                                                  index[p.second], out.data());
                        h += check ? checksum(out.data(), k) : k;
                    }
                    return h;
                }),
            run(pairs.size(), [&](bool check) {
                uint64_t h = 0;
                for (auto p : pairs) {
                    h += roaring_result(
                        roaring_bitmap_or(R[p.first], R[p.second]), check);
                }
                return h;
            }));

    /* intersection and union of k lists */
    for (uint32_t k : {4u, 8u, 16u}) {
        std::vector<std::vector<uint32_t>> queries(num_many_way_queries);
        for (auto& q : queries) {
            do {  // k random lists, or fewer if some list is drawn twice
                q.resize(k);
                for (auto& x : q) x = random_list();
                std::sort(q.begin(), q.end());
                q.erase(std::unique(q.begin(), q.end()), q.end());
            } while (q.size() < 2);
            // the lists are given in random order
            std::shuffle(q.begin(), q.end(), rng);
        }
        std::vector<s_sequence> sequences;
        std::vector<const roaring_bitmap_t*> bitmaps;

        /* Both libraries are given the lists in increasing order of size:
           the sizes are known in advance, and sorting is part of the query.
           Roaring has no function to intersect many bitmaps: the smallest
           two are intersected, then the others, until the result is
           empty. */
        auto by_size = [&](std::vector<uint32_t> const& q, uint32_t* sorted) {
            for (size_t i = 0; i != q.size(); ++i) {
                size_t j = i;
                for (; j != 0 and
                       cardinality[sorted[j - 1]] > cardinality[q[i]];
                     --j) {
                    sorted[j] = sorted[j - 1];
                }
                sorted[j] = q[i];
            }
        };
        compare("and_" + std::to_string(k),
                run(queries.size(),
                    [&](bool check) {
                        uint64_t h = 0;
                        for (auto const& q : queries) {
                            uint32_t sorted[16];
                            by_size(q, sorted);
                            sequences.clear();
                            for (size_t i = 0; i != q.size(); ++i) {
                                sequences.push_back(index[sorted[i]]);
                            }
                            size_t s = intersection(sequences, out.data(), true);
                            h += check ? checksum(out.data(), s) : s;
                        }
                        return h;
                    }),
                run(queries.size(), [&](bool check) {
                    uint64_t h = 0;
                    for (auto const& q : queries) {
                        uint32_t sorted[16];
                        by_size(q, sorted);
                        roaring_bitmap_t* t =
                            roaring_bitmap_and(R[sorted[0]], R[sorted[1]]);
                        for (size_t i = 2;
                             i < q.size() and !roaring_bitmap_is_empty(t);
                             ++i) {
                            roaring_bitmap_and_inplace(t, R[sorted[i]]);
                        }
                        h += roaring_result(t, check);
                    }
                    return h;
                }));

        const measure slicing = run(queries.size(), [&](bool check) {
            uint64_t h = 0;
            for (auto const& q : queries) {
                sequences.clear();
                for (auto x : q) sequences.push_back(index[x]);
                size_t s = union_many(sequences, out.data());
                h += check ? checksum(out.data(), s) : s;
            }
            return h;
        });
        /* Roaring has two functions for this: the faster one is reported. */
        measure roaring = {1e300, slicing.checksum};
        for (int heap = 0; heap != 2; ++heap) {
            const measure m = run(queries.size(), [&](bool check) {
                uint64_t h = 0;
                for (auto const& q : queries) {
                    bitmaps.clear();
                    for (auto x : q) bitmaps.push_back(R[x]);
                    h += roaring_result(
                        heap ? roaring_bitmap_or_many_heap(bitmaps.size(),
                                                           bitmaps.data())
                             : roaring_bitmap_or_many(bitmaps.size(),
                                                      bitmaps.data()),
                        check);
                }
                return h;
            });
            if (m.checksum != slicing.checksum) roaring.checksum = m.checksum;
            if (m.ns < roaring.ns) roaring.ns = m.ns;
        }
        compare("or_" + std::to_string(k), slicing, roaring);
    }

    /* operations on one list */
    struct query {
        uint32_t list, value;
    };
    std::vector<query> ranks(num_point_queries), values(num_point_queries);
    for (auto& q : ranks) {
        q.list = random_list();
        q.value = rng() % cardinality[q.list];
    }
    for (auto& q : values) {
        q.list = random_list();
        q.value = rng() % universe;
    }

    compare("select",
            run(ranks.size(),
                [&](bool) {
                    uint64_t h = 0;
                    for (auto q : ranks) {
                        uint32_t v = 0;
                        index[q.list].select(q.value, v);
                        h += v;
                    }
                    return h;
                }),
            run(ranks.size(), [&](bool) {
                uint64_t h = 0;
                for (auto q : ranks) {
                    uint32_t v = 0;
                    roaring_bitmap_select(R[q.list], q.value, &v);
                    h += v;
                }
                return h;
            }));

    compare("contains",
            run(values.size(),
                [&](bool) {
                    uint64_t h = 0;
                    for (auto q : values) {
                        h += index[q.list].contains(q.value);
                    }
                    return h;
                }),
            run(values.size(), [&](bool) {
                uint64_t h = 0;
                for (auto q : values) {
                    h += roaring_bitmap_contains(R[q.list], q.value);
                }
                return h;
            }));

    compare("next_geq",
            run(values.size(),
                [&](bool) {
                    uint64_t h = 0;
                    for (auto q : values) {
                        h += index[q.list].next_geq(q.value);
                    }
                    return h;
                }),
            run(values.size(), [&](bool) {
                uint64_t h = 0;
                for (auto q : values) {
                    roaring_uint32_iterator_t it;
                    roaring_iterator_init(R[q.list], &it);
                    roaring_uint32_iterator_move_equalorlarger(&it, q.value);
                    h += it.has_value ? it.current_value
                                      : constants::not_found;
                }
                return h;
            }));

    for (auto r : R) roaring_bitmap_free(r);
    return results_differ ? 1 : 0;
}
