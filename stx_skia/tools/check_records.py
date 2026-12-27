#!/usr/bin/env python3
"""Checks that every host's corpus record agrees with every other host's.

Usage: check_records.py [--root <stx_skia>]

Each recorded/<host>/corpora.json gives the SHA-256 of every corpus file tests/corpora.txt
names (tools/check_corpora.py). stx_skia's outputs are the same bits on every architecture, so
every file must have one digest across all hosts' records, except the files
tests/layout_corpora.txt lists, whose bytes follow the target's memory layout and are recorded
per host. Prints each file whose digests differ, with the hosts that hold each digest, and each
file a record lacks; exits 1 if there is any, if a listed layout file is not a corpus file, or
if fewer than two records exist.
"""

import json
import pathlib
import sys

import recorded


def names_in(path: pathlib.Path) -> list[str]:
    """The first field of every line that is not blank or a comment."""
    names: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if fields and not fields[0].startswith("#"):
            names.append(fields[0])
    return names


def corpus_names(path: pathlib.Path) -> list[str]:
    """Every file tests/corpora.txt names (each line: a program, then its files)."""
    names: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if fields and not fields[0].startswith("#"):
            names.extend(fields[1:])
    return names


def check(root: pathlib.Path) -> list[str]:
    """Every disagreement between the hosts' records, as printable lines."""
    failures: list[str] = []
    corpora = corpus_names(root / "tests" / "corpora.txt")
    layout = names_in(root / "tests" / "layout_corpora.txt")
    for name in layout:
        if name not in corpora:
            failures.append(f"{name}: listed in tests/layout_corpora.txt but not a corpus file")
    records: dict[str, dict[str, str]] = {}
    for path in sorted((root / "recorded").glob("*/corpora.json")):
        records[path.parent.name] = json.loads(path.read_text(encoding="utf-8"))["files"]
    if len(records) < 2:
        failures.append(f"{len(records)} host records; the check needs two or more")
        return failures
    for name in corpora:
        if name in layout:
            continue
        holders: dict[str, list[str]] = {}
        for host, files in records.items():
            if name not in files:
                failures.append(f"{name}: not in the {host} record")
                continue
            holders.setdefault(files[name], []).append(host)
        if len(holders) > 1:
            groups = "; ".join(digest[:12] + " " + ", ".join(hosts) for digest, hosts in holders.items())
            failures.append(f"{name}: {len(holders)} digests ({groups})")
    return failures


def main(arguments: list[str]) -> int:
    root = recorded.STX_SKIA_ROOT
    if arguments[:1] == ["--root"] and len(arguments) == 2:
        root = pathlib.Path(arguments[1])
    elif arguments:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    failures = check(root)
    for failure in failures:
        print(failure)
    hosts = sorted(path.parent.name for path in (root / "recorded").glob("*/corpora.json"))
    layout = names_in(root / "tests" / "layout_corpora.txt")
    shared = len(corpus_names(root / "tests" / "corpora.txt")) - len(layout)
    print(f"{len(hosts)} host records ({', '.join(hosts)}): {shared} corpus files shared, "
          f"{len(layout)} recorded per layout; {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
