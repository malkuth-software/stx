"""Pixel-conversion timings, excluding allocation and file I/O.

Usage: measure_conversion.py [--record]

Runs build/candidate/stx_skia_pixel_conversion_tests --benchmark three times (each run times
every workload five times) and checks each workload's median seconds per call against
stx_skia's own record (tools/recorded.py). The conversion corpus itself is checked by
tools/check_corpora.py. Writes build/pixel-conversion-measurements.json.
"""
import hashlib
from pathlib import Path
import statistics
import subprocess
import sys

import recorded


def run():
    result = subprocess.check_output(
        ["build/candidate/stx_skia_pixel_conversion_tests", "--benchmark"], text=True)
    calls = {}
    for line in result.splitlines():
        name, width, height, repeats, trial, seconds = line.split(",")
        calls.setdefault(f"{name}:{width}x{height}", []).append(float(seconds) / int(repeats))
    return {key: {"seconds": statistics.median(values)} for key, values in calls.items()}


def main():
    corpus = Path("build/candidate/conversions.raw").read_bytes()
    sources = {}
    for name in ["SkConvertPixels.cpp", "SkConvertPixels.h", "SkRectMemcpy.h"]:
        path = Path("skia/src/core") / name
        sources[str(path)] = hashlib.sha256(path.read_bytes()).hexdigest()
    return recorded.measure("measure_conversion", run, "pixel-conversion-measurements.json",
        "Warm reused buffers, three-pixel row padding, fixed input values. Excludes allocations "
        "and I/O. Not whole application speed or a broad performance corpus.",
        trials=3, warmup=False,
        extra={"output_sha256": hashlib.sha256(corpus).hexdigest(), "source_sha256": sources})


if __name__ == "__main__":
    sys.exit(main())
