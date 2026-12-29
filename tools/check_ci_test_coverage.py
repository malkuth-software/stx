#!/usr/bin/env python3
"""Every stx package's tests are run by some CI job.

A package whose CMakeLists.txt registers tests (add_test) must have at least
one of them run by a `ctest` in .github/workflows/: on a build tree
configured from the package itself, or from the stx root with the package
enabled and tests on, or by a package script the workflow runs that calls
ctest itself (stx_skia's tools/build_native.sh). A -R filter on the ctest
must match one of the package's test names.

Why (owner ruling 2026-12-28, "if it pins, then anything upstream of it
needs its own tests"): until claude/own-tests, stx CI ran the tests of only
stx_zlib, stx_png and stx_rtf2md; stx_svg's, stx_json's, stx_map's,
stx_fontpack's and stx_raster3d's ran nowhere, so stx_svg's read_drawing
use after free (d38d040) was first seen by GUI.Forms. This check makes that
gap a class: a package added later, or a CI step dropped, fails here.

The workflows are read as text, not YAML: `cmake -S SRC -B DIR` and
`ctest --test-dir DIR` lines (backslash continuations joined), with
`for NAME in A B C; do` loop variables expanded and $MACOS_ROOT and
$GITHUB_WORKSPACE prefixes taken off. Exits 1 and names each package whose
tests no job runs.

Usage: check_ci_test_coverage.py [--root DIR]
"""
from __future__ import annotations
import argparse
from dataclasses import dataclass, field
from pathlib import Path
import re
import sys

ADD_TEST = re.compile(r'add_test\(\s*NAME\s+([^\s)]+)')
CONFIGURE = re.compile(r'cmake\s+-S\s+(\S+)\s+-B\s+(\S+)(.*)')
CTEST = re.compile(r'ctest\s+--test-dir\s+(\S+)(.*)')
FILTER = re.compile(r"-R\s+(?:'([^']*)'|\"([^\"]*)\"|(\S+))")
LOOP = re.compile(r'for\s+(\w+)\s+in\s+(.+?);\s*do\b')
WORKING_DIRECTORY = re.compile(r'working-directory:\s*(\S+)')
SCRIPT = re.compile(r'(?:^|\s)(?:sh|bash)?\s*((?:\S+/)?tools/[\w.-]+\.sh)\b')
STEP_START = re.compile(r'^\s*-\s+(?:name|uses):')
PREFIXES: tuple[str, ...] = ('$MACOS_ROOT/', '${MACOS_ROOT}/', '$GITHUB_WORKSPACE/', '${GITHUB_WORKSPACE}/',
                             '${{ github.workspace }}/', './')
# The root's switches that leave packages out (CMakeLists.txt).
ROOT_SWITCHES: dict[str, tuple[str, ...]] = {
    'STX_WITH_SKIA': ('stx_skia',),
    'STX_WITH_VORBIS': ('stx_vorbis',),
    'STX_WITH_STXLIB': ('stx_raster3d', 'stx_fontpack', 'stx_svg', 'stx_json', 'stx_vorbis', 'stx_skia'),
}


@dataclass
class Package:
    name: str
    tests: list[str] = field(default_factory=list)


def packages_with_tests(root: Path) -> dict[str, Package]:
    found: dict[str, Package] = {}
    for directory in sorted(root.glob('stx_*')):
        cmake = directory / 'CMakeLists.txt'
        if not cmake.is_file():
            continue
        names: list[str] = ADD_TEST.findall(cmake.read_text(encoding='utf-8'))
        if names:
            found[directory.name] = Package(directory.name, names)
    return found


def normalised(path: str) -> str:
    value = path.strip('"\'')
    changed = True
    while changed:
        changed = False
        for prefix in PREFIXES:
            if value.startswith(prefix):
                value = value[len(prefix):]
                changed = True
    value = value.rstrip('/')
    return value if value else '.'


def joined_lines(text: str) -> list[str]:
    lines: list[str] = []
    pending = ''
    for line in text.splitlines():
        if line.rstrip().endswith('\\'):
            pending += line.rstrip()[:-1] + ' '
            continue
        lines.append(pending + line)
        pending = ''
    if pending:
        lines.append(pending)
    return lines


def expanded(line: str, loops: dict[str, list[str]]) -> list[str]:
    """The line once per value of each loop variable it names."""
    results: list[str] = [line]
    for name, values in loops.items():
        tokens = ('$' + name, '${' + name + '}')
        next_results: list[str] = []
        for candidate in results:
            if any(token in candidate for token in tokens):
                for value in values:
                    filled = candidate
                    for token in tokens:
                        filled = filled.replace(token, value)
                    next_results.append(filled)
            else:
                next_results.append(candidate)
        results = next_results
    return results


@dataclass
class Configure:
    source: str
    arguments: str


@dataclass
class Workflows:
    trees: dict[str, list[Configure]] = field(default_factory=dict)
    runs: list[tuple[str, str | None]] = field(default_factory=list)
    scripts: list[str] = field(default_factory=list)


def read_workflows(root: Path) -> Workflows:
    found = Workflows()
    for workflow in sorted((root / '.github' / 'workflows').glob('*.yml')):
        loops: dict[str, list[str]] = {}
        directory = ''
        for line in joined_lines(workflow.read_text(encoding='utf-8')):
            if STEP_START.match(line):
                directory = ''
                loops = {}
            place = WORKING_DIRECTORY.search(line)
            if place:
                directory = normalised(place.group(1))
            loop = LOOP.search(line)
            if loop:
                loops[loop.group(1)] = loop.group(2).split()
            for filled in expanded(line, loops):
                configure = CONFIGURE.search(filled)
                if configure:
                    tree = normalised(configure.group(2))
                    found.trees.setdefault(tree, []).append(
                        Configure(normalised(configure.group(1)), configure.group(3)))
                run = CTEST.search(filled)
                if run:
                    pattern = FILTER.search(run.group(2))
                    selected = None
                    if pattern:
                        selected = next(group for group in pattern.groups() if group is not None)
                    found.runs.append((normalised(run.group(1)), selected))
                script = SCRIPT.search(filled)
                if script and 'ctest' not in filled:
                    path = normalised(script.group(1))
                    if directory and directory != '.':
                        path = directory + '/' + path
                    found.scripts.append(path)
    return found


def root_packages(arguments: str, packages: dict[str, Package]) -> list[str]:
    if re.search(r'-DSTX_BUILD_TESTS=(OFF|0|FALSE|NO)\b', arguments, re.IGNORECASE):
        return []
    included = set(packages)
    for switch, members in ROOT_SWITCHES.items():
        if re.search(r'-D' + switch + r'=(OFF|0|FALSE|NO)\b', arguments, re.IGNORECASE):
            included.difference_update(members)
    return sorted(included)


def selects(pattern: str | None, package: Package) -> bool:
    if pattern is None:
        return True
    expression = re.compile(pattern)
    for name in package.tests:
        if '${' in name:
            continue
        if expression.search(name):
            return True
    return False


def covered_packages(root: Path) -> tuple[dict[str, Package], set[str]]:
    packages = packages_with_tests(root)
    workflows = read_workflows(root)
    covered: set[str] = set()
    for tree, pattern in workflows.runs:
        for configure in workflows.trees.get(tree, []):
            if configure.source == '.':
                candidates = root_packages(configure.arguments, packages)
            elif configure.source in packages:
                candidates = [configure.source]
            else:
                candidates = []
            for name in candidates:
                if selects(pattern, packages[name]):
                    covered.add(name)
    for script in workflows.scripts:
        owner = script.split('/')[0]
        path = root / script
        if owner in packages and path.is_file() and 'ctest' in path.read_text(encoding='utf-8'):
            covered.add(owner)
    return packages, covered


def check(root: Path) -> list[str]:
    packages, covered = covered_packages(root)
    findings: list[str] = []
    for name in sorted(packages):
        if name not in covered:
            findings.append(f'{name}: {len(packages[name].tests)} registered tests, run by no CI job')
    return findings


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent.parent)
    arguments = parser.parse_args(argv)
    findings = check(arguments.root)
    for finding in findings:
        print(finding)
    if findings:
        return 1
    print('every stx package with tests is run by a CI job')
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
