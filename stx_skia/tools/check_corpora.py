#!/usr/bin/env python3
"""Checks a tree's corpora against stx_skia's own record (recorded/<host>/corpora.json).

Usage: check_corpora.py <tree> [--record | --host <key>]

tools/build_native.sh writes every corpus file tests/corpora.txt names into <tree>. Each must
have the SHA-256 that recorded/<host>/corpora.json gives for it (tools/recorded.py names the
host). Prints one line per file that differs, is missing or is new, and exits 1 if any does or
if this host has no record; <tree>/corpora-record.json then holds the digests this tree
produced, so a CI run's artifact can become the record. --record writes the record from the
tree instead. A deliberate change to a corpus is recorded again in the same commit, and its
message says which files changed and why.

--host <key> compares the tree against another host's record, recorded/<key>/corpora.json,
instead of this host's, for a build that does not run on the machine checking it: a wasm
build's corpora are checked with --host wasm32. It cannot be combined with --record.

tools/check_records.py then requires every host's record to equal every other host's, except
the files tests/layout_corpora.txt lists, which follow the target's memory layout.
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


def split_host_option(arguments: list[str]) -> tuple[str | None, list[str]]:
    """Returns the key --host names (None without it) and the other arguments; a --host
    without a key gives the empty string."""
    if "--host" not in arguments:
        return None, arguments
    index = arguments.index("--host")
    if index + 1 >= len(arguments):
        return "", arguments[:index]
    return arguments[index + 1], arguments[:index] + arguments[index + 2:]


def main(arguments: list[str]) -> int:
    record, rest = recorded.split_record_flag(arguments)
    host, rest = split_host_option(rest)
    if len(rest) != 1 or host == "" or (host is not None and record):
        print(__doc__.strip(), file=sys.stderr)
        return 2
    record_host = host if host is not None else recorded.host_key()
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
    path = recorded.STX_SKIA_ROOT / "recorded" / record_host / "corpora.json"
    if record:
        recorded.write_json(path, produced)
        print(f"recorded {len(digests)} corpus files in {path.relative_to(recorded.STX_SKIA_ROOT)}")
        return 0
    if not path.is_file():
        print(f"no corpus record for {record_host}: commit {tree / 'corpora-record.json'} "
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
    print(f"{matched} of {len(digests)} corpus files match the {record_host} record")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
