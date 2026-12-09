"""Introsort costs with explicit reset work.

Usage: measure_sort.py [--record]

Runs build/candidate/stx_skia_sort_tests --benchmark once unmeasured, then seven times, and
checks each workload's median and output digest against stx_skia's own record
(tools/recorded.py). Writes build/sort-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_sort_tests", "--benchmark"], text=True)
    rows = {}
    for line in output.splitlines():
        name, iterations, seconds, digest = line.split(",")
        rows[name] = {"iterations": int(iterations), "seconds": float(seconds), "digest": digest}
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_sort", run, "sort-measurements.json",
        "262144 eight-byte records per workload, sizes 32/256/4096. Ascending, descending, "
        "equal, few-key, permuted and organ-pipe patterns. Includes resetting the input and "
        "endpoint hashing; not renderer throughput."))
