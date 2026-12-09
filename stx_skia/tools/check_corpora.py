#!/usr/bin/env python3
"""Checks a tree's corpora against stx_skia's own record (recorded/<host>/corpora.json).

Usage: check_corpora.py <tree> [--record]

tools/build_native.sh writes every corpus file tests/corpora.txt names into <tree>. Each must
have the SHA-256 that recorded/<host>/corpora.json gives for it (tools/recorded.py names the
host). Prints one line per file that differs, is missing or is new, and exits 1 if any does or
if this host has no record; <tree>/corpora-record.json then holds the digests this tree
produced, so a CI run's artifact can become the record. --record writes the record from the
tree instead. A deliberate change to a corpus is recorded again in the same commit, and its
message says which files changed and why.
"""

import hashlib
import json
import pathlib
import sys

import recorded


def listed_names(path: pathlib.Path) -> list[str]:
    names: list[str] = []
    for line in path.read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if fields and not fields[0].startswith("#"):
            names.extend(fields[1:])
    return names


def main(arguments: list[str]) -> int:
    record, rest = recorded.split_record_flag(arguments)
    if len(rest) != 1:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    tree = pathlib.Path(rest[0])
    digests: dict[str, str] = {}
    missing = []
    for name in listed_names(recorded.STX_SKIA_ROOT / "tests" / "corpora.txt"):
        path = tree / name
        if not path.is_file():
            missing.append(name)
            continue
        digests[name] = hashlib.sha256(path.read_bytes()).hexdigest()
    for name in missing:
        print(f"missing {name}")
    if missing:
        return 1
    produced = {"host": recorded.host_key(), "compiler": recorded.compiler(), "files": digests}
    recorded.write_json(tree / "corpora-record.json", produced)
    path = recorded.record_root() / "corpora.json"
    if record:
        recorded.write_json(path, produced)
        print(f"recorded {len(digests)} corpus files in {path.relative_to(recorded.STX_SKIA_ROOT)}")
        return 0
    if not path.is_file():
        print(f"no corpus record for {recorded.host_key()}: commit {tree / 'corpora-record.json'} "
              f"as {path.relative_to(recorded.STX_SKIA_ROOT)} once the corpora are right")
        return 1
    expected = json.loads(path.read_text(encoding="utf-8"))["files"]
    failures = 0
    matched = 0
    for name, digest in digests.items():
        if name not in expected:
            print(f"new {name} (not in the record)")
            failures += 1
        elif expected[name] != digest:
            print(f"differs {name}")
            failures += 1
        else:
            matched += 1
    for name in sorted(expected.keys() - digests.keys()):
        print(f"recorded but not listed {name}")
        failures += 1
    print(f"{matched} of {len(digests)} corpus files match the {recorded.host_key()} record")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
