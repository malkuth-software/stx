#!/usr/bin/env python3
"""Shards of the source gates' units, and the reports the shards leave.

Kept beside stxc_passes.py, and byte-identical with it in STXlib, stx and
GUI.Forms: `stxc_passes.py check --shard K/N --report FILE` and
`check-shards` use it, and so do GUI.Forms' CERT tidy and analyser gates
(tools/check_cert_tidy.py, tools/check_analyzer.py). Each gate runs one
clang front end per translation unit; a GUI.Forms checkpoint pull request
changes every unit, and one job running its three gates over the 861 units
went past the 30-minute budget (gui_forms #501: CERT tidy 15 minutes, the
analyser still running at 13). So its native.yml runs each gate in shards,
and a last job (tools/collect_source_gates.py) joins the reports and judges
them.

The partition is deterministic: every shard of one gate computes the same
units (the gate's own selection, before sharding) and takes its share.
Shares are balanced by cost, the longest first onto the least loaded shard;
a unit's cost is the number of files it reads by ninja's dependency
records (ninja -t deps), which is what the front end parses, plus one.
Without the records every unit costs one, and the shares differ by at most
one unit.

A report is JSON: the gate, the shard, whether the selection was every unit,
the selected units (`affected`, the same in every shard), the units this
shard checked, the units that did not parse (`broken`) and the findings.
"""
from __future__ import annotations

import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

REPORT_VERSION: int = 1


def parse_shard(text: str) -> tuple[int, int]:
    """(K, N) from "K/N", with 1 <= K <= N; ValueError otherwise."""
    parts: list[str] = text.split('/')
    if len(parts) != 2 or not parts[0].isdigit() or not parts[1].isdigit():
        raise ValueError(f'a shard is K/N, such as 1/2, not {text!r}')
    index: int = int(parts[0])
    count: int = int(parts[1])
    if count < 1 or index < 1 or index > count:
        raise ValueError(f'shard {text}: K must be 1 to N')
    shard: tuple[int, int] = (index, count)
    return shard


def shard_units(units: list[Path], index: int, count: int, costs: dict[Path, int]) -> list[Path]:
    """Shard index of count (1-based) of `units`, balanced by `costs` (missing: 1).

    The units are dealt out longest first (ties by path) onto the shard with
    the least cost so far (ties to the lowest shard); the shard's units come
    back in the order `units` lists them."""
    loads: list[int] = [0] * count
    owner: dict[Path, int] = {}
    unit: Path
    for unit in sorted(units, key=lambda each: (-costs.get(each, 1), str(each))):
        lightest: int = min(range(count), key=lambda shard: (loads[shard], shard))
        owner[unit] = lightest
        loads[lightest] += costs.get(unit, 1)
    chosen: list[Path] = [unit for unit in units if owner[unit] == index - 1]
    return chosen


def entry_unit(entry: dict[str, object]) -> Path:
    """A compilation-database entry's source, absolute and normalised."""
    directory: Path = Path(str(entry.get('directory', '.')))
    path: Path = Path(str(entry.get('file', '')))
    if not path.is_absolute():
        path = directory / path
    return Path(os.path.normpath(path))


def entry_object(entry: dict[str, object]) -> Path | None:
    """The object a compilation-database entry writes, absolute and normalised, or None."""
    directory: Path = Path(str(entry.get('directory', '.')))
    output: object = entry.get('output')
    if output is None:
        arguments: object = entry.get('arguments')
        words: list[str] = ([str(word) for word in arguments] if isinstance(arguments, list)
                            else shlex.split(str(entry.get('command', ''))))
        index: int
        for index in range(len(words) - 1):
            if words[index] == '-o':
                output = words[index + 1]
                break
    if output is None:
        return None
    path: Path = Path(str(output))
    if not path.is_absolute():
        path = directory / path
    return Path(os.path.normpath(path))


def dependency_counts(text: str, build: Path) -> dict[Path, int]:
    """How many dependencies `ninja -t deps` output records per object, the objects absolute."""
    counts: dict[Path, int] = {}
    current: Path | None = None
    line: str
    for line in text.splitlines():
        if not line.strip():
            current = None
            continue
        if not line[0].isspace():
            target: str = line.split(': #deps', 1)[0] if ': #deps' in line else ''
            if not target:
                current = None
                continue
            path: Path = Path(target)
            if not path.is_absolute():
                path = build / path
            current = Path(os.path.normpath(path))
            counts[current] = 0
            continue
        if current is not None:
            counts[current] += 1
    return counts


def unit_costs(database: list[dict[str, object]], build: Path, ninja: str = 'ninja') -> dict[Path, int]:
    """Each unit's cost (normalised path): the files it reads by ninja's records, plus one; {} without them."""
    if not shutil.which(ninja):
        return {}
    completed: subprocess.CompletedProcess[str] = subprocess.run(
        [ninja, '-C', str(build), '-t', 'deps'], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        errors='replace', check=False)
    if completed.returncode != 0:
        return {}
    counts: dict[Path, int] = dependency_counts(completed.stdout, build.resolve())
    costs: dict[Path, int] = {}
    entry: dict[str, object]
    for entry in database:
        output: Path | None = entry_object(entry)
        if output is not None and output in counts:
            costs[entry_unit(entry)] = counts[output] + 1
    return costs


def shard_by_cost(units: list[Path], index: int, count: int, costs: dict[Path, int]) -> list[Path]:
    """shard_units with `costs` keyed by normalised path, for units in any spelling."""
    normal: dict[Path, int] = {unit: costs.get(Path(os.path.normpath(unit)), 1) for unit in units}
    return shard_units(units, index, count, normal)


def relative(path: Path, root: Path) -> str:
    """`path` relative to `root` when inside it, else as given, in / spelling."""
    try:
        return Path(os.path.normpath(path)).relative_to(Path(os.path.normpath(root))).as_posix()
    except ValueError:
        return Path(path).as_posix()


def write_report(path: Path, gate: str, shard: tuple[int, int], every: bool, affected: list[str],
                 checked: list[str], broken: list[str], findings: list[object],
                 extra: dict[str, object] | None = None) -> None:
    """Writes one shard's report (see the module's description)."""
    report: dict[str, object] = {
        'version': REPORT_VERSION, 'gate': gate, 'shard': [shard[0], shard[1]], 'every': every,
        'affected': sorted(affected), 'checked': sorted(checked), 'broken': sorted(broken), 'findings': findings,
    }
    if extra:
        report.update(extra)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(report, indent=1, sort_keys=True) + '\n', encoding='utf-8')


def read_reports(paths: list[Path]) -> dict[str, list[dict[str, object]]]:
    """The reports by gate, each gate's in shard order; ValueError on a malformed one."""
    by_gate: dict[str, list[dict[str, object]]] = {}
    path: Path
    for path in paths:
        report: object = json.loads(path.read_text(encoding='utf-8'))
        if not isinstance(report, dict) or report.get('version') != REPORT_VERSION:
            raise ValueError(f'{path}: not a version {REPORT_VERSION} source-gate report')
        by_gate.setdefault(str(report['gate']), []).append(report)
    reports: list[dict[str, object]]
    for reports in by_gate.values():
        reports.sort(key=lambda each: list(each['shard']))
    return by_gate


def shard_problems(gate: str, reports: list[dict[str, object]], expected: int) -> list[str]:
    """What makes a gate's shard reports incomplete: a missing or repeated
    shard, shards that disagree on the selection, a selected unit no shard
    checked, a unit that did not parse. Empty when the reports are whole."""
    problems: list[str] = []
    shards: list[tuple[int, int]] = [(int(report['shard'][0]), int(report['shard'][1])) for report in reports]
    wanted: list[tuple[int, int]] = [(index, expected) for index in range(1, expected + 1)]
    if sorted(shards) != wanted:
        problems.append(f'{gate}: shard reports {sorted(shards)}, expected {wanted}')
    if not reports:
        return problems
    affected: list[str] = list(reports[0]['affected'])
    report: dict[str, object]
    for report in reports[1:]:
        if list(report['affected']) != affected or report['every'] != reports[0]['every']:
            problems.append(f'{gate}: shard {report["shard"][0]} selected other units than shard '
                            f'{reports[0]["shard"][0]}')
    checked: set[str] = set()
    for report in reports:
        checked.update(str(unit) for unit in report['checked'])
        problems.extend(f'{gate}: shard {report["shard"][0]}: unit did not parse: {unit}'
                        for unit in report['broken'])
    unchecked: list[str] = sorted(set(affected) - checked)
    problems.extend(f'{gate}: unit not checked by any shard: {unit}' for unit in unchecked)
    return problems
