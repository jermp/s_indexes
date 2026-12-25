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
- Slicing: commit 08fbae0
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
| Decode | ns per integer | 0.11 | 0.11 | 1.04 |
| Intersection of 2 lists | µs | 3.19 | **2.22** | 1.44 |
| Intersection of 4 lists | µs | 1.60 | 1.57 | 1.02 |
| Intersection of 8 lists | µs | 0.61 | 0.66 | 0.92 |
| Intersection of 16 lists | µs | 0.41 | 0.44 | 0.92 |
| Union of 2 lists | µs | 10.6 | 10.5 | 1.01 |
| Union of 4 lists | µs | **16.9** | 19.8 | 0.86 |
| Union of 8 lists | µs | **23.3** | 30.5 | 0.76 |
| Union of 16 lists | µs | **32.6** | 43.6 | 0.75 |
| Select | ns | 81.4 | 74.8 | 1.09 |
| Contains | ns | 31.3 | **26.1** | 1.20 |
| Next greater than or equal | ns | 47.6 | **36.5** | 1.31 |

#### Time on Census-1881

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | **0.12** | 0.22 | 0.53 |
| Intersection of 2 lists | µs | 0.28 | **0.19** | 1.53 |
| Intersection of 4 lists | µs | 0.05 | **0.04** | 1.15 |
| Intersection of 8 lists | µs | 0.08 | 0.08 | 0.96 |
| Intersection of 16 lists | µs | 0.18 | 0.19 | 0.93 |
| Union of 2 lists | µs | 3.38 | **2.82** | 1.20 |
| Union of 4 lists | µs | 15.0 | **11.1** | 1.35 |
| Union of 8 lists | µs | 47.5 | **33.7** | 1.41 |
| Union of 16 lists | µs | 111 | **84.7** | 1.31 |
| Select | ns | 21.7 | **17.3** | 1.26 |
| Contains | ns | 13.6 | 12.9 | 1.05 |
| Next greater than or equal | ns | 26.4 | **16.2** | 1.63 |

#### Time on Weather

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | 0.20 | 0.20 | 1.01 |
| Intersection of 2 lists | µs | 10.0 | **8.69** | 1.15 |
| Intersection of 4 lists | µs | 4.41 | **3.72** | 1.19 |
| Intersection of 8 lists | µs | 1.38 | **1.01** | 1.36 |
| Intersection of 16 lists | µs | 1.31 | **1.04** | 1.26 |
| Union of 2 lists | µs | **37.5** | 42.4 | 0.88 |
| Union of 4 lists | µs | 78.2 | 86.7 | 0.90 |
| Union of 8 lists | µs | **122** | 154 | 0.80 |
| Union of 16 lists | µs | **202** | 275 | 0.74 |
| Select | ns | 88.6 | **75.0** | 1.18 |
| Contains | ns | 42.6 | **33.4** | 1.27 |
| Next greater than or equal | ns | 73.4 | **51.2** | 1.43 |

#### Time on Wikileaks

| Operation | Unit | Roaring | Slicing | Roaring / Slicing |
|---|---|---:|---:|---:|
| Decode | ns per integer | 1.42 | **0.23** | 6.28 |
| Intersection of 2 lists | µs | 0.75 | **0.30** | 2.53 |
| Intersection of 4 lists | µs | 0.18 | **0.12** | 1.49 |
| Intersection of 8 lists | µs | 0.11 | 0.10 | 1.06 |
| Intersection of 16 lists | µs | 0.20 | 0.21 | 0.97 |
| Union of 2 lists | µs | 5.93 | **1.30** | 4.55 |
| Union of 4 lists | µs | 15.3 | **4.70** | 3.26 |
| Union of 8 lists | µs | 28.1 | **12.7** | 2.22 |
| Union of 16 lists | µs | 40.6 | **30.3** | 1.34 |
| Select | ns | 63.5 | **29.3** | 2.17 |
| Contains | ns | 27.7 | **18.3** | 1.51 |
| Next greater than or equal | ns | 37.0 | **21.1** | 1.76 |
<!-- END RESULTS -->
