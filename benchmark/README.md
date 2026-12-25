Slicing against Roaring
=======================

This directory compares the library with [Roaring](https://roaringbitmap.org),
in its C implementation [CRoaring](https://github.com/RoaringBitmap/CRoaring),
on space and on the time of the operations.

To repeat the comparison and rewrite the numbers below, run

    ./run.sh

from this directory. The script needs `git`, `python3` and a C/C++ compiler.
It downloads CRoaring and its datasets into the directory `work`, compiles
`compare_roaring.cpp`, runs it on each dataset, saves the measures in
`results.tsv` and rewrites the tables of this file. The version of CRoaring,
the datasets and the number of runs can be changed: see the top of `run.sh`.

What is measured
----------------

The datasets are Census-Income, Census-1881, Weather and Wikileaks, shipped
with CRoaring in the directory `benchmarks/realdata`: each one is a collection
of lists of integers.

- **Space.** Both data structures are serialized and the number of bytes
  written is divided by the number of integers. For Roaring this is the size
  of its portable format, with and without run containers
  (`roaring_bitmap_run_optimize`). All the timings are with run containers.
- **Decode.** Every list of the collection is written as an array of
  integers.
- **Intersection and union.** 10,000 random pairs of lists, and 2,000 random
  queries with 4, 8 and 16 lists.
- **Select, contains, next greater than or equal.** 100,000 random queries
  each, on random lists: `select` with a random rank, the other two with a
  random integer of the universe.

Both libraries answer the same queries, and for intersections and unions
both write the result as an array of 32-bit integers. The program compares
the results and fails if they differ.

For the intersection of 4, 8 and 16 lists, both libraries receive the lists
in increasing order of size. The sizes are known in advance; sorting the lists
of a query by size is part of the measured time.

Each time is the minimum over the runs, on one core.

Notes on Roaring:

- It has no function to intersect many bitmaps. The program intersects the
  two smallest ones with `roaring_bitmap_and`, then the others in increasing
  order of size with `roaring_bitmap_and_inplace`, and stops as soon as the
  result is empty.
- It has two functions for the union of many bitmaps, `roaring_bitmap_or_many`
  and `roaring_bitmap_or_many_heap`: the time of the faster one is reported.
- The time to turn the resulting bitmap into an array of integers is
  included. If the result can stay a bitmap, Roaring is faster than reported
  here, mostly for unions.

Results
-------

In the last column a number larger than 1 means that Slicing is faster. The
smaller of two numbers is in bold when the difference is at least 10%.

<!-- BEGIN RESULTS -->
- Compared with: CRoaring v5.7.1
- Slicing: commit 37e8112
- Processor: Intel(R) Xeon(R) Processor
- Compiler: g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0, with `-O3 -march=native -DNDEBUG`
- Each time is the minimum of 7 runs
- Date: 2026-12-25

#### Datasets

| Dataset | Lists | Integers |
|---|---:|---:|
| Census-Income | 200 | 6,922,021 |
| Census-1881 | 200 | 1,003,861 |
| Weather | 200 | 12,870,627 |
| Wikileaks | 200 | 275,355 |

#### Space, in bits per integer

| Dataset | Roaring, no run containers | Roaring | Slicing |
|---|---:|---:|---:|
| Census-Income | 2.74 | 2.60 | **2.23** |
| Census-1881 | 15.97 | 15.08 | **10.83** |
| Weather | 5.44 | 5.38 | **4.05** |
| Wikileaks | 16.49 | **5.89** | 10.18 |

#### Time on Census-Income

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | 0.11 | 0.11 | 0.98 |
| Intersection of 2 lists | µs | 3.24 | **2.67** | 1.21 |
| Intersection of 4 lists | µs | **1.65** | 2.23 | 0.74 |
| Intersection of 8 lists | µs | **0.62** | 0.92 | 0.67 |
| Intersection of 16 lists | µs | **0.40** | 0.50 | 0.79 |
| Union of 2 lists | µs | 10.6 | 11.4 | 0.93 |
| Union of 4 lists | µs | **17.0** | 20.3 | 0.84 |
| Union of 8 lists | µs | **23.3** | 30.9 | 0.75 |
| Union of 16 lists | µs | **32.6** | 48.1 | 0.68 |
| Select | ns | 81.4 | 75.4 | 1.08 |
| Contains | ns | **31.3** | 47.4 | 0.66 |
| Next greater than or equal | ns | 46.8 | 47.3 | 0.99 |

#### Time on Census-1881

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | **0.12** | 0.21 | 0.54 |
| Intersection of 2 lists | µs | 0.30 | 0.30 | 0.99 |
| Intersection of 4 lists | µs | 0.05 | 0.05 | 0.93 |
| Intersection of 8 lists | µs | 0.08 | 0.08 | 0.90 |
| Intersection of 16 lists | µs | 0.18 | 0.19 | 0.94 |
| Union of 2 lists | µs | 3.37 | **2.85** | 1.18 |
| Union of 4 lists | µs | 15.1 | **12.6** | 1.19 |
| Union of 8 lists | µs | 47.2 | **40.2** | 1.17 |
| Union of 16 lists | µs | 110 | **99.1** | 1.11 |
| Select | ns | 21.5 | **17.8** | 1.21 |
| Contains | ns | **13.6** | 15.9 | 0.86 |
| Next greater than or equal | ns | 26.1 | **17.9** | 1.46 |

#### Time on Weather

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | 0.19 | 0.20 | 0.95 |
| Intersection of 2 lists | µs | 10.3 | 10.8 | 0.96 |
| Intersection of 4 lists | µs | **4.50** | 5.12 | 0.88 |
| Intersection of 8 lists | µs | 1.38 | **1.23** | 1.12 |
| Intersection of 16 lists | µs | 1.01 | **0.77** | 1.31 |
| Union of 2 lists | µs | **36.7** | 44.5 | 0.83 |
| Union of 4 lists | µs | **82.7** | 95.9 | 0.86 |
| Union of 8 lists | µs | **128** | 162 | 0.79 |
| Union of 16 lists | µs | **227** | 291 | 0.78 |
| Select | ns | 102 | **83.4** | 1.22 |
| Contains | ns | **47.1** | 69.2 | 0.68 |
| Next greater than or equal | ns | 88.7 | **78.8** | 1.13 |

#### Time on Wikileaks

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | 1.44 | **0.23** | 6.26 |
| Intersection of 2 lists | µs | 0.76 | **0.30** | 2.49 |
| Intersection of 4 lists | µs | 0.18 | **0.12** | 1.46 |
| Intersection of 8 lists | µs | 0.11 | 0.10 | 1.07 |
| Intersection of 16 lists | µs | 0.20 | 0.22 | 0.91 |
| Union of 2 lists | µs | 5.92 | **1.31** | 4.51 |
| Union of 4 lists | µs | 15.4 | **4.72** | 3.27 |
| Union of 8 lists | µs | 27.9 | **12.9** | 2.16 |
| Union of 16 lists | µs | 40.8 | **33.4** | 1.22 |
| Select | ns | 63.6 | **29.8** | 2.13 |
| Contains | ns | 27.7 | **22.7** | 1.22 |
| Next greater than or equal | ns | 36.8 | **24.8** | 1.49 |
<!-- END RESULTS -->
