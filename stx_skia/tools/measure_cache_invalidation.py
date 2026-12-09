"""Empty-cache invalidation administration costs.

Usage: measure_cache_invalidation.py [--record]

Runs build/candidate/stx_skia_resource_cache_tests --benchmark seven times and checks each
case's median against stx_skia's own record (tools/recorded.py). Writes
build/cache-invalidation-measurements.json.
"""
import subprocess
import sys

import recorded


def run():
    text = subprocess.check_output(
        ["build/candidate/stx_skia_resource_cache_tests", "--benchmark"], text=True)
    rows = {}
    for line in text.splitlines():
        caches, messages, iterations, elapsed, object_bytes = line.split(",")
        rows[f"caches={caches}:messages={messages}"] = {
            "iterations": int(iterations), "seconds": float(elapsed),
            "cache_object_bytes": int(object_bytes)}
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("measure_cache_invalidation", run,
        "cache-invalidation-measurements.json",
        "20 warm-up iterations per case. Each iteration posts the listed IDs then performs one "
        "missing-key lookup per empty local cache, draining invalidations. Includes broadcast, "
        "locks, storage, draining and empty lookup; excludes cache construction and record "
        "eviction. Not application latency.", warmup=False))
