#!/bin/bash
#
# Compares Slicing with Roaring and writes the numbers in README.md.
#
#   ./run.sh
#
# It downloads CRoaring (the library and its datasets) into the directory
# "work", compiles the comparison program, runs it on each dataset, saves the
# measures in results.tsv and rewrites the tables of README.md.
#
# Settings, as environment variables:
#   CROARING_TAG  the version of CRoaring to compare with   (default: v5.7.1)
#   RUNS          each measure is the minimum of this many  (default: 7)
#   DATASETS      the datasets, directories of CRoaring's benchmarks/realdata
#   CXX, CC       the compilers                             (default: g++, gcc)
#   CORE          the core the program is pinned to         (default: 0)

set -e
cd "$(dirname "$0")"

CROARING_TAG=${CROARING_TAG:-v5.7.1}
RUNS=${RUNS:-7}
DATASETS=${DATASETS:-"census-income census1881 weather_sept_85 wikileaks-noquotes"}
CXX=${CXX:-g++}
CC=${CC:-gcc}
CORE=${CORE:-0}
FLAGS="-O3 -march=native -DNDEBUG"

# the commit of the code that is measured
COMMIT=$(git rev-parse --short=7 HEAD 2> /dev/null || echo unknown)
if ! git diff --quiet HEAD -- ../include compare_roaring.cpp 2> /dev/null; then
    COMMIT="$COMMIT, with local changes"
fi

WORK=work
ROARING=$WORK/CRoaring-$CROARING_TAG
mkdir -p $WORK

if [ ! -d $ROARING ]; then
    echo "downloading CRoaring $CROARING_TAG..."
    git clone --quiet --depth 1 --branch $CROARING_TAG \
        https://github.com/RoaringBitmap/CRoaring $ROARING
fi
if [ ! -f $ROARING/amalgamation/roaring.c ]; then
    mkdir -p $ROARING/amalgamation
    (cd $ROARING && bash amalgamation.sh amalgamation > /dev/null)
fi
if [ ! -f ../external/essentials/include/essentials.hpp ]; then
    git -C .. submodule update --init
fi

echo "compiling..."
$CC $FLAGS -c $ROARING/amalgamation/roaring.c -o $WORK/roaring.o
$CXX -std=c++17 $FLAGS -I../include -I$ROARING/amalgamation \
    compare_roaring.cpp $WORK/roaring.o -o $WORK/compare_roaring

PIN=""
if command -v taskset > /dev/null; then PIN="taskset -c $CORE"; fi

: > $WORK/results.tsv
for d in $DATASETS; do
    echo "running on $d..."
    $PIN $WORK/compare_roaring $ROARING/benchmarks/realdata/$d $d $WORK $RUNS \
        >> $WORK/results.tsv
done
mv $WORK/results.tsv results.tsv

CPU=$(grep -m1 "model name" /proc/cpuinfo 2> /dev/null | sed 's/.*: //')
if [ -z "$CPU" ]; then CPU=$(sysctl -n machdep.cpu.brand_string 2> /dev/null || echo unknown); fi
python3 update_readme.py results.tsv README.md \
    "CRoaring $CROARING_TAG" \
    "$COMMIT" \
    "$CPU" "$($CXX --version | head -1)" "$FLAGS" "$RUNS" "$(date +%Y-%m-%d)"
echo "done: see README.md"
