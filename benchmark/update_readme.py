"""Rewrites the tables of README.md from the measures in results.tsv."""

import sys
from collections import OrderedDict

(results, readme, roaring, commit, cpu, compiler, flags, runs, date) = sys.argv[1:10]

BEGIN, END = "<!-- BEGIN RESULTS -->", "<!-- END RESULTS -->"

NAMES = OrderedDict([
    ("census-income", "Census-Income"),
    ("census1881", "Census-1881"),
    ("weather_sept_85", "Weather"),
    ("wikileaks-noquotes", "Wikileaks"),
])

# measure -> (name in the tables, unit, divisor of the nanoseconds)
OPERATIONS = OrderedDict([
    ("decode", ("Decode", "ns per integer", 1)),
    ("and_2", ("Intersection of 2 lists", "µs", 1000)),
    ("and_4", ("Intersection of 4 lists", "µs", 1000)),
    ("and_8", ("Intersection of 8 lists", "µs", 1000)),
    ("and_16", ("Intersection of 16 lists", "µs", 1000)),
    ("or_2", ("Union of 2 lists", "µs", 1000)),
    ("or_4", ("Union of 4 lists", "µs", 1000)),
    ("or_8", ("Union of 8 lists", "µs", 1000)),
    ("or_16", ("Union of 16 lists", "µs", 1000)),
    ("select", ("Select", "ns", 1)),
    ("contains", ("Contains", "ns", 1)),
    ("next_geq", ("Next greater than or equal", "ns", 1)),
])

data = OrderedDict()  # dataset -> measure -> library -> value
for line in open(results):
    dataset, what, library, value = line.rstrip("\n").split("\t")
    data.setdefault(dataset, {}).setdefault(what, {})[library] = float(value)


def fmt(x):
    if x >= 100: return "%.0f" % x
    if x >= 10: return "%.1f" % x
    return "%.2f" % x


def bold_smaller(a, b):
    """the two numbers as text; the smaller one in bold if it is at least
    10% smaller"""
    ta, tb = fmt(a), fmt(b)
    if a < 0.9 * b: ta = "**" + ta + "**"
    if b < 0.9 * a: tb = "**" + tb + "**"
    return ta, tb


out = []
out.append("- Compared with: %s" % roaring)
out.append("- Slicing: commit %s" % commit)
out.append("- Processor: %s" % cpu)
out.append("- Compiler: %s, with `%s`" % (compiler, flags))
out.append("- Each time is the minimum of %s runs" % runs)
out.append("- Date: %s" % date)
out.append("")
out.append("#### Datasets")
out.append("")
out.append("| Dataset | Lists | Integers |")
out.append("|---|---:|---:|")
for d, m in data.items():
    out.append("| %s | %s | %s |" % (NAMES.get(d, d),
                                    "{:,}".format(int(m["lists"]["-"])),
                                    "{:,}".format(int(m["integers"]["-"]))))
out.append("")
out.append("#### Space, in bits per integer")
out.append("")
out.append("| Dataset | Roaring, no run containers | Roaring | Slicing |")
out.append("|---|---:|---:|---:|")
for d, m in data.items():
    b = m["bits_per_integer"]
    r, s = "%.2f" % b["roaring"], "%.2f" % b["slicing"]
    if b["roaring"] < 0.9 * b["slicing"]: r = "**" + r + "**"
    if b["slicing"] < 0.9 * b["roaring"]: s = "**" + s + "**"
    out.append("| %s | %.2f | %s | %s |" % (NAMES.get(d, d),
                                           b["roaring_no_runs"], r, s))
for d, m in data.items():
    out.append("")
    out.append("#### Time on %s" % NAMES.get(d, d))
    out.append("")
    out.append("| Operation | Unit | Roaring | Slicing | Roaring / Slicing |")
    out.append("|---|---|---:|---:|---:|")
    for what, (name, unit, div) in OPERATIONS.items():
        if what not in m: continue
        r, s = m[what]["roaring"] / div, m[what]["slicing"] / div
        tr, ts = bold_smaller(r, s)
        out.append("| %s | %s | %s | %s | %.2f |" % (name, unit, tr, ts, r / s))

text = open(readme, encoding="utf-8").read()
i, j = text.index(BEGIN), text.index(END)
text = text[:i + len(BEGIN)] + "\n" + "\n".join(out) + "\n" + text[j:]
open(readme, "w", encoding="utf-8").write(text)
