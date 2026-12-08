"""Storage-writer reservation and growth costs.

Usage: measure_writer32.py [--record]

Runs build/candidate/stx_skia_writer32_tests --benchmark once unmeasured, then seven times, and
checks each workload's median and output digest against stx_skia's own record
(tools/recorded.py). Writes build/writer32-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_writer32_tests", "--benchmark"], text=True)
    rows = {}
    for line in output.splitlines():
        name, iterations, seconds, digest = line.split(",")
        rows[name] = {"iterations": int(iterations), "seconds": float(seconds), "digest": digest}
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_writer32", run, "writer32-measurements.json",
        "8192 writers per case, each writes 1024 words. Supplied capacities are 0, 64 and 4096 "
        "bytes. Includes constructor, reservation/growth, endpoint observation and destruction; "
        "not renderer throughput."))
