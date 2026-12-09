"""stx_skia's own recorded results, per host (recorded/<host>/).

stx_skia is checked against what it produced before, never against another library. Two kinds
of record live under recorded/<host>/, where <host> is the operating system and processor
(darwin-arm64, linux-x86_64, windows-x86_64, ...):

  corpora.json          SHA-256 of every corpus file tests/corpora.txt names
                        (tools/check_corpora.py); a difference fails
  timings/<tool>.json   each measure_*.py tool's median seconds per workload, and the
                        workload's output digest where it prints one; a digest difference
                        fails, a timing difference is reported and never fails

A tool given --record writes its record instead of comparing. Record on the host the record
names, from a Release tree, and commit the file with the change that explains it.
"""

import json
import os
import pathlib
import platform
import statistics
import subprocess
import sys
from typing import Callable

STX_SKIA_ROOT = pathlib.Path(__file__).resolve().parent.parent
# A ratio of current to recorded median outside this band is called out as slower or faster;
# within it the difference is the noise floor of a quiet machine.
NOISE = 0.10

Rows = dict[str, dict]


def host_key() -> str:
    machine = platform.machine().lower()
    machine = {"amd64": "x86_64", "x64": "x86_64", "aarch64": "arm64"}.get(machine, machine)
    return f"{platform.system().lower()}-{machine}"


def record_root() -> pathlib.Path:
    return STX_SKIA_ROOT / "recorded" / host_key()


def compiler() -> str:
    try:
        return subprocess.check_output([os.environ.get("CXX", "clang++"), "--version"],
                                       text=True).splitlines()[0]
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def split_record_flag(arguments: list[str]) -> tuple[bool, list[str]]:
    """Returns whether --record was given and the other arguments."""
    return "--record" in arguments, [argument for argument in arguments if argument != "--record"]


def write_json(path: pathlib.Path, value: object) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def measure(tool: str, run: Callable[[], Rows], output: str, scope: str,
            trials: int = 7, warmup: bool = True, extra: dict | None = None,
            arguments: list[str] | None = None) -> int:
    """Times one benchmark program and checks it against recorded/<host>/timings/<tool>.json.

    run() performs one run and returns, per workload key, a dict with "seconds" and optionally
    "digest" (the workload's output, which must agree across trials and with the record) and
    any other fields worth keeping. Writes build/<output> with every trial. Returns the exit
    status: 1 if a digest disagrees, else 0.
    """
    record, _ = split_record_flag(sys.argv[1:] if arguments is None else arguments)
    if warmup:
        run()
    samples = [run() for _ in range(trials)]
    rows: Rows = {}
    for key in samples[0]:
        seconds = [sample[key]["seconds"] for sample in samples]
        digests = {sample[key].get("digest") for sample in samples}
        if len(digests) != 1:
            print(f"{tool}: {key}: the output differs between trials: {sorted(map(str, digests))}")
            return 1
        row = {name: value for name, value in samples[0][key].items() if name != "seconds"}
        row["seconds"] = seconds
        row["median_seconds"] = statistics.median(seconds)
        rows[key] = row
    report = {"host": host_key(), "platform": platform.platform(), "compiler": compiler(),
              "trials": trials, "scope": scope, "rows": rows}
    if extra:
        report.update(extra)
    write_json(STX_SKIA_ROOT / "build" / output, report)
    path = record_root() / "timings" / f"{tool}.json"
    if record:
        kept = {key: {name: value for name, value in row.items() if name != "seconds"}
                for key, row in rows.items()}
        write_json(path, {"host": host_key(), "compiler": compiler(), "rows": kept})
        print(f"{tool}: recorded {len(kept)} workloads in {path.relative_to(STX_SKIA_ROOT)}")
        return 0
    return compare_timings(tool, rows, path)


def compare_timings(tool: str, rows: Rows, path: pathlib.Path) -> int:
    if not path.is_file():
        for key, row in rows.items():
            print(f"{tool}: {key}: {row['median_seconds'] * 1e6:.3f} us "
                  f"(no record for {host_key()})")
        return 0
    recorded = json.loads(path.read_text(encoding="utf-8"))["rows"]
    status = 0
    for key, row in rows.items():
        before = recorded.get(key)
        if before is None:
            print(f"{tool}: {key}: {row['median_seconds'] * 1e6:.3f} us (new workload)")
            continue
        if before.get("digest") != row.get("digest"):
            print(f"{tool}: {key}: output {row.get('digest')} differs from the recorded "
                  f"{before.get('digest')}; record again with --record if the change is meant")
            status = 1
        ratio = row["median_seconds"] / before["median_seconds"]
        verdict = "slower" if ratio > 1 + NOISE else "faster" if ratio < 1 - NOISE else "same"
        print(f"{tool}: {key}: {row['median_seconds'] * 1e6:.3f} us, recorded "
              f"{before['median_seconds'] * 1e6:.3f} us, ratio {ratio:.3f} ({verdict})")
    for key in recorded.keys() - rows.keys():
        print(f"{tool}: {key}: recorded but no longer run")
    return status
