"""Pool administration costs, including synchronized observation cost.

Usage: measure_discardable_pool.py [--record]

Runs build/candidate/stx_skia_discardable_pool_tests --benchmark once unmeasured, then seven
times, and checks each workload's median and output digest against stx_skia's own
record (tools/recorded.py). Writes build/discardable-pool-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_discardable_pool_tests", "--benchmark"], text=True)
    rows = {}
    for line in output.splitlines():
        name, iterations, seconds, digest = line.split(",")
        rows[name] = {"iterations": int(iterations), "seconds": float(seconds), "digest": digest}
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_discardable_pool", run, "discardable-pool-measurements.json",
        "1000000 operations per workload. 64-byte allocation/unlock/destruction, "
        "reacquisition/unlock of the head or alternating two blocks, or a pair of usage/budget "
        "getters. Pool budget 4096; two initial 64-byte blocks outside timing. Single-threaded, "
        "no purge pressure. Not rendering speed or contention scaling."))
