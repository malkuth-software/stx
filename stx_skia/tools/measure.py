"""Native rendering and pixel-transfer measurements; no file I/O timing.

Usage: measure.py [--record]

Runs build/candidate/stx_skia_render_tests nine times (24 render cases per run) and checks the
median draw time and the rendering hash against stx_skia's own record (tools/recorded.py), then
records the storage benchmark's copy and transfer costs and the library's size. Writes
build/measurements.json.
"""
import hashlib
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys

import recorded

CANDIDATE = Path("build/candidate")


def run(command):
    return subprocess.check_output(command, text=True)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def render():
    result = run([str(CANDIDATE / "stx_skia_render_tests")])
    return {"render": {"seconds": float(re.search(r"draw_seconds=([\d.]+)", result).group(1)),
                       "digest": re.search(r"hash=(\d+)", result).group(1)}}


def main():
    storage = run([str(CANDIDATE / "stx_skia_storage_tests"), "--benchmark"])
    storage_rows = {}
    for line in storage.splitlines():
        if not re.match(r"^\d+,", line):
            continue
        size, trial, copied, transferred = line.split(",")
        entry = storage_rows.setdefault(size, {"copied": [], "transferred": []})
        entry["copied"].append(float(copied))
        entry["transferred"].append(float(transferred))
    artifacts = {}
    for file in ["libstx_skia.a", "stx_skia_render_tests"]:
        path = CANDIDATE / file
        if path.is_file():
            artifacts[file] = {"bytes": path.stat().st_size, "sha256": digest(path)}
    commands = json.loads((CANDIDATE / "compile_commands.json").read_text())
    artifacts["library_compile_units"] = sum(
        1 for command in commands if "stx_skia.dir" in command["command"])
    for size, entries in storage_rows.items():
        print(size, "transfer/copy",
              statistics.median(entries["transferred"]) / statistics.median(entries["copied"]))
    return recorded.measure("measure", render, "measurements.json",
        "In-memory primitive suite, 24 render cases per run. Not whole application latency or "
        "peak RSS. Storage trials include vector allocation/fill and data destruction, not "
        "decoding.", trials=9,
        extra={"render_raw_sha256": digest(CANDIDATE / "render.raw"),
               "storage_100_productions_seconds": storage_rows, "artifacts": artifacts})


if __name__ == "__main__":
    sys.exit(main())
