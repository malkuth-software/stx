"""TArray copy-assignment and span-reset costs.

Usage: tarray_construction_measure.py [--record]

Runs build/candidate/stx_skia_tarray_construction_tests --benchmark once unmeasured, then nine
times, and checks each case's median and checksum against stx_skia's own record
(tools/recorded.py). Writes build/tarray-construction-measurements.json.
"""
import hashlib
from pathlib import Path
import subprocess
import sys

import recorded


def run():
    output = subprocess.check_output(
        ["build/candidate/stx_skia_tarray_construction_tests", "--benchmark"], text=True)
    rows = {}
    for line in output.splitlines():
        if line and line[0].isdigit():
            count, mode, iterations, seconds, checksum = line.split(",")
            name = "copy assignment" if mode == "0" else "disjoint span reset"
            rows[f"{count}:{name}"] = {"iterations": int(iterations), "seconds": float(seconds),
                                       "digest": checksum}
    if len(rows) != 6:
        raise RuntimeError("Missing timing rows")
    return rows


if __name__ == "__main__":
    sys.exit(recorded.measure("tarray_construction_measure", run,
        "tarray-construction-measurements.json",
        "Release build. Reused capacity, uint32 copies. Includes checked operation boundaries "
        "and checksum, excludes initial allocation; no whole-renderer speed claim.", trials=9,
        extra={"source_sha256": hashlib.sha256(
                   Path("skia/include/private/SkTArray.h").read_bytes()).hexdigest(),
               "fixture_sha256": hashlib.sha256(
                   Path("tests/tarray_construction.cpp").read_bytes()).hexdigest()}))
