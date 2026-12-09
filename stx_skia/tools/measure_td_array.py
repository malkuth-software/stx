"""Bounded raw-array microbenchmarks; does not measure renderer throughput.

Usage: measure_td_array.py [--record]

Runs build/candidate/stx_skia_td_array_tests --benchmark once unmeasured, then seven times,
checks its two results, and checks each workload's median against stx_skia's own record
(tools/recorded.py). Writes build/td-array-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_td_array_tests", "--benchmark"], text=True)
    lines = [line.split() for line in output.splitlines()]
    assert lines[0][3] == "499999500000"
    assert lines[1][3] == "8"
    sizes = {"storage_bytes": int(lines[0][5]), "array_bytes": int(lines[0][7])}
    return {"reserved_push": {"seconds": float(lines[0][1]) * 1e-9, **sizes},
            "insert_erase": {"seconds": float(lines[1][1]) * 1e-9, **sizes}}


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_td_array", run, "td-array-measurements.json",
        "1000000 iterations. Reserved integer push and external four-element insert/erase in "
        "an eight-element array; seconds are per iteration. Includes initial writes to "
        "reserved memory. No renderer speed claim."))
