"""Steady-state mip-level costs and compiler assembly evidence.

Usage: measure_mipmap_kernels.py [--no-assembly | --assembly-only] [--record]

Runs build/candidate/stx_skia_mipmap_tests --benchmark seven times and checks each case's
median and output hash against stx_skia's own record (tools/recorded.py); writes
build/mipmap-kernels-measurements.json. The assembly step cross-compiles an SSE2 preview
against the macOS SDK, so it runs only on a Mac; --no-assembly times only.
"""
import json
from pathlib import Path
import shlex
import sys
import subprocess

import recorded


def run():
    result = subprocess.check_output(
        ["build/candidate/stx_skia_mipmap_tests", "--benchmark"], text=True)
    rows = {}
    for line in result.splitlines():
        color, width, height, iterations, elapsed, digest = line.split(",")
        rows[f"format={color}:{width}x{height}"] = {
            "iterations": int(iterations), "seconds": float(elapsed), "digest": digest}
    return rows


def measure():
    return recorded.measure("measure_mipmap_kernels", run, "mipmap-kernels-measurements.json",
        "Reused padded buffers, one mip level per call, one warm-up per case. Allocations and "
        "factory creation excluded. RGBA8 and RGBA F16 only; not complete pyramid or "
        "application latency.", warmup=False)


def emit_assembly():
    commands = json.loads(Path("build/candidate/compile_commands.json").read_text())
    entry = next(row for row in commands if row["file"].endswith("/SkMipmapHQDownSampler.cpp"))
    args = shlex.split(entry["command"])
    output = args.index("-o")
    del args[output:output + 2]
    args.remove("-c")
    args.extend(["-S", "-o", str(Path("build/mipmap-kernels-arm64.s").resolve())])
    subprocess.run(args, cwd=entry["directory"], check=True)
    args[-1] = str(Path("build/mipmap-kernels-sse2.s").resolve())
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    args.extend(["--target=x86_64-apple-macos14", "-isysroot", sdk,
                 "-march=x86-64", "-mtune=generic", "-msse2", "-mno-sse3",
                 "-mno-ssse3", "-mno-sse4.1", "-mno-sse4.2", "-mno-avx", "-mno-avx2"])
    subprocess.run(args, cwd=entry["directory"], check=True)
    print("Native and SSE2 assembly emitted")


if __name__ == "__main__":
    _, arguments = recorded.split_record_flag(sys.argv[1:])
    if arguments == ["--assembly-only"]:
        emit_assembly()
        sys.exit(0)
    status = measure()
    if arguments != ["--no-assembly"]:
        emit_assembly()
    sys.exit(status)
