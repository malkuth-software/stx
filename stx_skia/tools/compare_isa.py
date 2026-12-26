#!/usr/bin/env python3
"""Compares a SIMD profile's corpora with the scalar profile's (docs/ISA_PROFILES.md).

Usage: compare_isa.py <scalar tree> <simd tree> [--tiers] [--json <file>]
       compare_isa.py --cpu

Every file named in tests/corpora.txt must exist in both trees. The instruction-set workload's
files (isa-workload*.raw) are read case by case as BGRA pixels; for each case the report gives
the pixels that differ and the largest difference in any one channel. Every other corpus file
is compared byte for byte.

tests/isa_bounds.txt states, per workload file and case, the largest channel difference
allowed against the scalar profile (and optionally how many pixels may differ), and which corpus
files other than the workload may differ at all. A file or case it does not name must match exactly. Prints one line per file or case
and exits 1 if a bound is exceeded or a file is missing, 2 on a usage error.

For a byte-compared file that differs, the first differing offsets are printed with each
profile's bytes and the aligned 32-bit word around them (as hex and float). A corpus program
that writes one file and honours STX_SKIA_CORPUS_TRACE (comma-separated offsets) is then run
again in both trees with those offsets, and prints the source line, case and value that wrote
each one.

--tiers runs every corpus program of the SIMD tree again at each SIMD tier this machine can
run (STX_SIMD_LEVEL, which tests/corpus_tier.cpp honours: vector128, and avx2_fma on x86-64)
on each SIMD path (STX_SIMD_PATH: intrinsics and autovectorized), compares each run's files
with the scalar profile as above, and requires every run to write the same bytes as every
other: stx_skia's output must depend neither on the tier the CPU selects nor on the path.
It prints the CPU and the tier and path each run selected first. --cpu prints only the CPU: its vendor,
model and the instruction-set flags stx_skia's dispatch reads.
"""

import json
import os
import pathlib
import platform
import struct
import subprocess
import sys
import tempfile

STX_SKIA_ROOT = pathlib.Path(__file__).resolve().parent.parent
NAME_BYTES = 32
WORKLOAD_PREFIX = "isa-workload"
# How many differing offsets of one byte-compared file are printed and traced.
SHOWN_OFFSETS = 8
# The SIMD tiers and paths --tiers runs (include/stx_skia/simd.hpp).
X86_TIERS = ("vector128", "avx2_fma")
OTHER_TIERS = ("vector128",)
PATHS = ("intrinsics", "autovectorized")
# The /proc/cpuinfo flags stx_skia's dispatch (SkCpu) and the CPU's arithmetic depend on.
SHOWN_CPU_FLAGS = ("sse2", "ssse3", "sse4_1", "sse4_2", "avx", "avx2", "fma", "f16c", "bmi1", "bmi2",
                   "erms", "avx512f", "avx512dq", "avx512cd", "avx512bw", "avx512vl", "avx512_vbmi2")


def read_listed_names(path: pathlib.Path) -> list[str]:
    """Returns the output names tests/corpora.txt declares (every field after the program)."""
    names: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        names.extend(stripped.split()[1:])
    return names


def single_output_programs(path: pathlib.Path) -> dict[str, str]:
    """Maps each output name of a program that writes exactly one file to the program."""
    programs: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if len(fields) == 2 and not fields[0].startswith("#"):
            programs[fields[1]] = fields[0]
    return programs


def describe_offset(data: bytes, offset: int) -> str:
    """The byte at offset and the aligned 32-bit little-endian word around it."""
    word_start = offset - offset % 4
    if word_start + 4 > len(data):
        return f"{data[offset]:02x}"
    (word,) = struct.unpack_from("<I", data, word_start)
    (value,) = struct.unpack_from("<f", data, word_start)
    return f"{data[offset]:02x} (word {word:08x}, float {value!r})"


def cpu_description() -> list[str]:
    """The CPU's vendor and model and the instruction-set flags SHOWN_CPU_FLAGS names."""
    lines = [f"cpu: {platform.system()} {platform.machine()}"]
    cpuinfo = pathlib.Path("/proc/cpuinfo")
    if cpuinfo.is_file():
        fields: dict[str, str] = {}
        for line in cpuinfo.read_text(encoding="utf-8", errors="replace").splitlines():
            key, _, value = line.partition(":")
            key = key.strip()
            if not key:
                break
            fields.setdefault(key, value.strip())
        for key in ("vendor_id", "model name", "cpu family", "model", "stepping", "CPU implementer",
                    "CPU part"):
            if key in fields:
                lines.append(f"cpu: {key}: {fields[key]}")
        flags = set(fields.get("flags", fields.get("Features", "")).split())
        shown = [flag for flag in SHOWN_CPU_FLAGS if flag in flags]
        lines.append("cpu: flags: " + (" ".join(shown) if shown else "(none of " + " ".join(SHOWN_CPU_FLAGS) + ")"))
    else:
        identifier = os.environ.get("PROCESSOR_IDENTIFIER") or platform.processor()
        if identifier:
            lines.append(f"cpu: {identifier}")
        if platform.system() == "Darwin":
            try:
                brand = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True,
                                       text=True, timeout=10).stdout.strip()
            except (OSError, subprocess.TimeoutExpired):
                brand = ""
            if brand:
                lines.append(f"cpu: {brand}")
    return lines


def program_path(tree: pathlib.Path, program: str) -> pathlib.Path:
    executable = tree / program
    if not executable.is_file() and (tree / (program + ".exe")).is_file():
        executable = tree / (program + ".exe")
    return executable


def corpus_programs(path: pathlib.Path) -> list[tuple[str, list[str]]]:
    """Each corpus program of tests/corpora.txt with the files it writes."""
    programs: list[tuple[str, list[str]]] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if fields and not fields[0].startswith("#"):
            programs.append((fields[0], fields[1:]))
    return programs


def reported_lines(stderr: str, prefix: str) -> list[str]:
    """The values of the lines of stderr that start with prefix."""
    return [line.split(":", 1)[1].strip() for line in stderr.splitlines() if line.startswith(prefix)]


def run_tier(tree: pathlib.Path, level: str, path: str, output: pathlib.Path,
             root: pathlib.Path) -> tuple[int, set[str]]:
    """Runs every corpus program of tree with STX_SIMD_LEVEL=level and STX_SIMD_PATH=path,
    writing into output. Returns the number of programs that failed and the tier/path pairs the
    runs reported selecting."""
    environment = dict(os.environ, STX_SIMD_LEVEL=level, STX_SIMD_PATH=path)
    environment.pop("STX_SKIA_CORPUS_TRACE", None)
    failures = 0
    selected: set[str] = set()
    for program, outputs in corpus_programs(root / "tests" / "corpora.txt"):
        command = [str(program_path(tree, program))] + [str(output / name) for name in outputs]
        try:
            completed = subprocess.run(command, env=environment, capture_output=True, text=True, timeout=600)
        except (OSError, subprocess.TimeoutExpired) as error:
            print(f"FAIL {program} at {level} {path}: {error}")
            failures += 1
            continue
        if completed.returncode != 0:
            print(f"FAIL {program} at {level} {path}: exit {completed.returncode}: "
                  f"{completed.stderr.strip()[-400:]}")
            failures += 1
        tiers = reported_lines(completed.stderr, "stx_skia corpus tier:")
        paths = reported_lines(completed.stderr, "stx_skia corpus path:")
        if not tiers or not paths:
            print(f"FAIL {program} at {level} {path}: reported no tier or path "
                  "(is tests/corpus_tier.cpp linked in?)")
            failures += 1
            continue
        if paths[0] != path:
            print(f"FAIL {program} at {level} {path}: selected path {paths[0]}")
            failures += 1
        selected.add(f"{tiers[0]} {paths[0]}")
    return failures, selected


def compare_tiers(scalar_tree: pathlib.Path, simd_tree: pathlib.Path, root: pathlib.Path) -> tuple[int, dict]:
    """--tiers: every tier against the scalar profile, and every tier against the first."""
    for line in cpu_description():
        print(line)
    machine = platform.machine().lower()
    levels = X86_TIERS if machine in ("x86_64", "amd64", "x64") else OTHER_TIERS
    # Each run is one tier on one path, named "<level>-<path>".
    tiers = [f"{level}-{path}" for level in levels for path in PATHS]
    corpus_names = read_listed_names(root / "tests" / "corpora.txt")
    failures = 0
    report: dict[str, object] = {"cpu": cpu_description(), "tiers": {}}
    with tempfile.TemporaryDirectory() as directory:
        outputs: dict[str, pathlib.Path] = {}
        for level in levels:
            for path in PATHS:
                run = f"{level}-{path}"
                output = pathlib.Path(directory) / run
                output.mkdir()
                run_failures, selected = run_tier(simd_tree, level, path, output, root)
                failures += run_failures
                print(f"tier {level} path {path}: selected {', '.join(sorted(selected)) or '(none reported)'}")
                print(f"== tier {level} path {path} against the scalar profile")
                tier_failures, tier_report = compare(scalar_tree, output, root, program_tree=simd_tree)
                failures += tier_failures
                tier_report["selected"] = sorted(selected)
                report["tiers"][run] = tier_report
                outputs[run] = output
        first = tiers[0]
        for level in tiers[1:]:
            print(f"== {level} against {first} (must be identical)")
            same = 0
            for name in corpus_names:
                a = outputs[first] / name
                b = outputs[level] / name
                if not a.is_file() or not b.is_file():
                    print(f"FAIL {name}: missing from a tier")
                    failures += 1
                    continue
                a_bytes = a.read_bytes()
                b_bytes = b.read_bytes()
                if a_bytes == b_bytes:
                    same += 1
                    continue
                offsets = [offset for offset, (x, y) in enumerate(zip(a_bytes, b_bytes)) if x != y]
                count = len(offsets) + abs(len(a_bytes) - len(b_bytes))
                print(f"FAIL {name}: {count}/{len(a_bytes)} bytes differ between {first} and {level}")
                failures += 1
                for offset in offsets[:SHOWN_OFFSETS]:
                    print(f"  offset {offset}: {first} {describe_offset(a_bytes, offset)}, "
                          f"{level} {describe_offset(b_bytes, offset)}")
            print(f"{same}/{len(corpus_names)} files identical between {first} and {level}")
    print(f"tiers and paths {', '.join(tiers)}: {failures} failures")
    report["failures"] = failures
    return failures, report


def trace(tree: pathlib.Path, program: str, offsets: list[int]) -> list[str]:
    """Runs a corpus program with STX_SKIA_CORPUS_TRACE and returns its trace lines."""
    executable = program_path(tree, program)
    environment = dict(os.environ, STX_SKIA_CORPUS_TRACE=",".join(str(o) for o in offsets))
    with tempfile.TemporaryDirectory() as directory:
        try:
            output = str(pathlib.Path(directory) / "out.raw")
            completed = subprocess.run([str(executable), output], env=environment,
                                       capture_output=True, text=True, timeout=120)
        except (OSError, subprocess.TimeoutExpired) as error:
            return [f"(trace failed: {error})"]
    return [line for line in completed.stdout.splitlines() if line.startswith("trace:")]


def read_bounds(path: pathlib.Path) -> tuple[dict[tuple[str, str], tuple[int, int | None]], set[str]]:
    """Returns the per-case bounds (largest channel difference, and the most pixels that may
    differ or None for any number) and the set of other files allowed to differ.

    Lines are '<workload file> <case> <largest channel difference> [pixels=<n>] <reason...>'
    or '<corpus file> differs <reason...>'."""
    bounds: dict[tuple[str, str], tuple[int, int | None]] = {}
    differing: set[str] = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        fields = stripped.split()
        if len(fields) >= 2 and fields[1] == "differs":
            differing.add(fields[0])
        elif len(fields) >= 3 and fields[2].isdigit():
            pixels = None
            if len(fields) >= 4 and fields[3].startswith("pixels=") and fields[3][7:].isdigit():
                pixels = int(fields[3][7:])
            bounds[(fields[0], fields[1])] = (int(fields[2]), pixels)
        else:
            raise ValueError(f"{path.name}: cannot read '{stripped}'")
    return bounds, differing


def read_cases(data: bytes) -> list[tuple[str, int, int, bytes]]:
    """Splits a workload file into (name, width, height, pixels) records."""
    cases: list[tuple[str, int, int, bytes]] = []
    offset = 0
    while offset < len(data):
        if offset + NAME_BYTES + 8 > len(data):
            raise ValueError("truncated case header")
        name = data[offset:offset + NAME_BYTES].split(b"\0", 1)[0].decode("ascii")
        width, height = struct.unpack_from("<II", data, offset + NAME_BYTES)
        start = offset + NAME_BYTES + 8
        end = start + width * height * 4
        if end > len(data):
            raise ValueError(f"truncated pixels in case {name}")
        cases.append((name, width, height, data[start:end]))
        offset = end
    return cases


def compare_pixels(scalar: bytes, simd: bytes) -> dict[str, object]:
    """Counts differing pixels and the per-channel (B, G, R, A) largest difference."""
    differing_pixels = 0
    largest = [0, 0, 0, 0]
    histogram = {"1": 0, "2": 0, "3-4": 0, "5+": 0}
    for index in range(0, len(scalar), 4):
        if scalar[index:index + 4] == simd[index:index + 4]:
            continue
        differing_pixels += 1
        pixel_largest = 0
        for channel in range(4):
            difference = abs(scalar[index + channel] - simd[index + channel])
            largest[channel] = max(largest[channel], difference)
            pixel_largest = max(pixel_largest, difference)
        if pixel_largest == 1:
            histogram["1"] += 1
        elif pixel_largest == 2:
            histogram["2"] += 1
        elif pixel_largest <= 4:
            histogram["3-4"] += 1
        else:
            histogram["5+"] += 1
    return {"differing_pixels": differing_pixels, "pixels": len(scalar) // 4,
            "largest_bgra": largest, "largest": max(largest), "histogram": histogram}


def compare(scalar_tree: pathlib.Path, simd_tree: pathlib.Path, root: pathlib.Path,
            program_tree: pathlib.Path | None = None) -> tuple[int, dict]:
    """Compares the corpus files of simd_tree with scalar_tree's. program_tree holds the SIMD
    profile's programs for the trace (default simd_tree)."""
    corpus_names = read_listed_names(root / "tests" / "corpora.txt")
    bounds, differing = read_bounds(root / "tests" / "isa_bounds.txt")
    programs = single_output_programs(root / "tests" / "corpora.txt")
    failures = 0
    report: dict[str, object] = {"files": {}, "cases": {}}
    for name in corpus_names:
        scalar_file = scalar_tree / name
        simd_file = simd_tree / name
        if not scalar_file.is_file() or not simd_file.is_file():
            print(f"FAIL {name}: missing from a profile")
            failures += 1
            continue
        scalar_bytes = scalar_file.read_bytes()
        simd_bytes = simd_file.read_bytes()
        if name.startswith(WORKLOAD_PREFIX):
            scalar_cases = read_cases(scalar_bytes)
            simd_cases = read_cases(simd_bytes)
            if [(c[0], c[1], c[2]) for c in scalar_cases] != [(c[0], c[1], c[2]) for c in simd_cases]:
                print(f"FAIL {name}: the profiles wrote different cases")
                failures += 1
                continue
            for scalar_case, simd_case in zip(scalar_cases, simd_cases):
                result = compare_pixels(scalar_case[3], simd_case[3])
                bound, pixel_bound = bounds.get((name, scalar_case[0]), (0, None))
                result["bound"] = bound
                result["pixel_bound"] = pixel_bound
                report["cases"][f"{name}:{scalar_case[0]}"] = result
                within = result["largest"] <= bound and (
                    pixel_bound is None or result["differing_pixels"] <= pixel_bound)
                verdict = "ok" if within else "FAIL"
                if verdict == "FAIL":
                    failures += 1
                pixel_note = "" if pixel_bound is None else f", at most {pixel_bound} pixels"
                print(f"{verdict} {name} {scalar_case[0]}: {result['differing_pixels']}/{result['pixels']} "
                      f"pixels differ, largest {result['largest']} (BGRA {result['largest_bgra']}), "
                      f"bound {bound}{pixel_note}, histogram {result['histogram']}")
            continue
        differing_bytes = 0
        largest_byte = 0
        offsets: list[int] = []
        for offset, (scalar_byte, simd_byte) in enumerate(zip(scalar_bytes, simd_bytes)):
            if scalar_byte != simd_byte:
                differing_bytes += 1
                largest_byte = max(largest_byte, abs(scalar_byte - simd_byte))
                if len(offsets) < SHOWN_OFFSETS:
                    offsets.append(offset)
        differing_bytes += abs(len(scalar_bytes) - len(simd_bytes))
        report["files"][name] = {"differing_bytes": differing_bytes, "bytes": len(scalar_bytes),
                                 "largest_byte_difference": largest_byte, "allowed": name in differing}
        # The largest byte difference reads as a channel difference only in files of 8-bit
        # pixels; in files that hold floats or integers it says only that bytes moved.
        detail = f"{differing_bytes}/{len(scalar_bytes)} bytes, largest byte difference {largest_byte}"
        if differing_bytes == 0:
            print(f"identical {name}")
        elif name in differing:
            print(f"differs (allowed) {name}: {detail}")
        else:
            print(f"FAIL {name}: {detail} from the scalar profile")
            failures += 1
        if differing_bytes != 0 and name not in differing:
            for offset in offsets:
                print(f"  offset {offset}: scalar {describe_offset(scalar_bytes, offset)}, "
                      f"simd {describe_offset(simd_bytes, offset)}")
            if offsets and name in programs:
                for label, tree in (("scalar", scalar_tree), ("simd", program_tree or simd_tree)):
                    for line in trace(tree, programs[name], offsets):
                        print(f"  {label} {line}")
    print(f"{len(corpus_names)} corpus files, {failures} failures")
    report["failures"] = failures
    return failures, report


def main(arguments: list[str]) -> int:
    if arguments == ["--cpu"]:
        for line in cpu_description():
            print(line)
        return 0
    json_path = None
    if len(arguments) >= 2 and arguments[-2] == "--json":
        json_path = pathlib.Path(arguments[-1])
        arguments = arguments[:-2]
    tiers = False
    if arguments and arguments[-1] == "--tiers":
        tiers = True
        arguments = arguments[:-1]
    if len(arguments) != 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    if tiers:
        failures, report = compare_tiers(pathlib.Path(arguments[0]), pathlib.Path(arguments[1]), STX_SKIA_ROOT)
    else:
        failures, report = compare(pathlib.Path(arguments[0]), pathlib.Path(arguments[1]), STX_SKIA_ROOT)
    if json_path is not None:
        json_path.write_text(json.dumps(report, indent=1, sort_keys=True) + "\n", encoding="utf-8")
    if failures != 0:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
