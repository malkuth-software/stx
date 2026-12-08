"""Mask blur timing, including allocation and temporary storage.

Usage: measure_masks.py [--rect] [--record]

Runs build/candidate/stx_skia_mask_tests --benchmark (--benchmark-rect with --rect) nine times
and checks each case's median and the run's checksum against stx_skia's own record
(tools/recorded.py). Writes build/mask-measurements.json (build/rect-measurements.json).
"""
import sys

import subprocess

import recorded


def main():
    _, arguments = recorded.split_record_flag(sys.argv[1:])
    rect = arguments == ["--rect"]
    mode = "--benchmark-rect" if rect else "--benchmark"

    def run():
        result = subprocess.check_output(["build/candidate/stx_skia_mask_tests", mode], text=True)
        rows = {}
        checksum = None
        for line in result.splitlines():
            if line.startswith("checksum="):
                checksum = line
                continue
            fields = line.split(",")
            rows[",".join(fields[:5])] = {"seconds": float(fields[5])}
        for row in rows.values():
            row["digest"] = checksum
        return rows

    return recorded.measure("measure_masks_rect" if rect else "measure_masks", run,
        "rect-measurements.json" if rect else "mask-measurements.json",
        "Allocation, blur and destruction included; input preparation excluded. Not whole GUI "
        "latency. Coverage mode uses padded source rows; rectangle mode constructs analytic "
        "profiles. Key: " + ("style" if rect else "format") + ",width,height,sigma,iterations.",
        trials=9, warmup=False)


if __name__ == "__main__":
    sys.exit(main())
