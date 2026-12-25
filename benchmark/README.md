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
<!-- END RESULTS -->
