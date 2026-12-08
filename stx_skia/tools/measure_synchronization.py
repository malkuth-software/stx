"""Uncontended synchronization costs.

Usage: measure_synchronization.py [--record]

Runs build/candidate/stx_skia_synchronization_tests --benchmark once unmeasured, then seven
times, and checks each workload's median and output digest against stx_skia's own
record (tools/recorded.py). Writes build/synchronization-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_synchronization_tests", "--benchmark"], text=True)
    rows = {}
    for line in output.splitlines():
        name, iterations, seconds, digest = line.split(",")
        rows[name] = {"iterations": int(iterations), "seconds": float(seconds), "digest": digest}
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_synchronization", run, "synchronization-measurements.json",
        "1000000 operations per workload. Semaphore wait/signal with one permit, mutex scope, "
        "or completed-once call. Single-threaded, uncontended fast paths. Not blocking/wakeup "
        "latency, fairness, contention scaling or renderer speed."))
