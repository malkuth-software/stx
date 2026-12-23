#!/usr/bin/env python3
"""The STXC sweeping passes (audit D1 and D2): one gate and one fixer per rule.

    stxc_passes.py list
    stxc_passes.py check  [--pass ID ...] [--text-only | --build BUILD_DIR]
                          [--changed-from REF] [--jobs N]
                          [--shard K/N --report FILE] [--coverage FILE]
    stxc_passes.py check-shards REPORT ... [--pass ID ...] [--coverage FILE]
    stxc_passes.py shrinks --against REF [--pass ID ...]
    stxc_passes.py apply  [--pass ID ...] --build BUILD_DIR [--commit] [--jobs N]
    stxc_passes.py record --pass ID ... [--build BUILD_DIR] [--jobs N]
    stxc_passes.py build-tool [--llvm-dir DIR]
    (every command takes --config PATH; the default is passes.toml beside
    this script)

Each pass (passes.toml, [[pass]]) is one rule of the audit's D1 list or the
D2 integer rewrite. A pass has a gate, which fails on a violation, and where
the rule can be applied mechanically, a fixer. Three kinds:

- text: the rule reads source text (comments and literals blanked), so it
  runs without a build: no <cctype>, no default argument on a virtual
  function, no #define;
- tidy: clang-tidy checks, and compiler warnings reported through
  clang-tidy (clang-diagnostic-*), over the build's compile_commands.json;
  a tidy pass with fix = true applies the checks' own fix-its;
- tool: the rules of tools/stxc_passes/rewrite (stxc_rewrite, a Clang 23
  LibTooling program: `build-tool` builds it): the comma operator, public
  data in a class, the basic integer types, and the conditional-
  initialisation trace (cond-init, rewrite/cond_init.hpp); its fixes are
  the class to struct rewrite and the integer rewrite. The four conversion bans
  (narrow-multiply, array-decay, dangerous-conversion, virtual-base) are
  gates only; a pass using array-decay or virtual-base names the functions
  that may do it in `[pass.options] helpers`, and an array-decay pass the
  extent checks that register an array in `[pass.options] extent_checks`.
  The ManagedThread profile's check (managed-profile,
  rewrite/managed_profile.hpp) is a gate only and whole-program: one run
  over every unit compiled with STXLIB_MANAGED_PROFILE, in shard 1.

What no fixer can change safely is a finding the gate accepts only from the
pass's baseline (baselines/<id>.txt): one line per site, with the
reviewer's verdict. A baseline only shrinks: `check` fails on a finding
missing from it, and on an entry no finding matches any more (remove it:
the site was fixed). Sites are keyed by file, rule and the site's source
line with spaces collapsed, never by line number, so code moving around
them does not disturb the verdicts. A baseline whose state line says
`pending` has not been recorded yet: `check` fails until `record` writes
it. A pass with `verdicts = "required"` also fails `check` while any of
its entries still says `unreviewed:`: each site there needs a construction
fix or a stated reason. A pass with `gate = "after-review"` is left out of
a check of every pass (no --pass) until its baseline is recorded with a
verdict on every entry; then it gates with the rest, with nothing to flip.
`shrinks --against REF` fails when a baseline holds
a site its recorded version at REF did not.

A pass whose rule reports coverage (cond-init) prints, after its verdict,
what it traced over how many units and what it cannot see; `--coverage
FILE` writes the counts per unit as JSON.

Every fixer is idempotent: on a tree it has already fixed it changes
nothing, so after a merge brings in new code, `apply` fixes only what the
merge added, and `check` then passes or names what needs a verdict.

Scope: the configuration's scanned directories, minus the excluded ones
and every third_party directory (vendored code, which a pinned provenance
hash may check); each pass also leaves out its exempt zones: `host` (the host surface, which
speaks foreign interfaces in their own types), `generated` (generated
directories and every file whose first lines say it is generated: their
generators change them), and any further paths.

`check --shard K/N --report FILE` runs the clang passes over shard K of N
of the selected units (gate_shards.py beside this script: the same partition in every
shard, balanced by each unit's dependency count; the text passes run in
shard 1) and writes the findings and the files read instead of comparing;
`check-shards` joins the N reports and compares them with the baselines as
`check` does (native.yml's source gates, through
tools/collect_source_gates.py).

Exit status: 0 clean, 1 findings (or a stale baseline entry), 2 the
passes could not run (no build, no clang-tidy, a unit that did not parse,
an incomplete set of shard reports).
"""
from __future__ import annotations

import argparse
import collections
from collections.abc import Callable
import concurrent.futures
import dataclasses
import fnmatch
import json
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import tomllib

HERE: Path = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import gate_shards  # noqa: E402
DEFAULT_CONFIG: Path = HERE / 'passes.toml'
SOURCE_SUFFIXES: frozenset[str] = frozenset(('.c', '.cc', '.cpp', '.cxx', '.h', '.hh', '.hpp', '.inc', '.ipp',
                                             '.m', '.mm', '.cppm'))
UNIT_SUFFIXES: frozenset[str] = frozenset(('.c', '.cc', '.cpp', '.cxx', '.mm', '.m'))
CXX_UNIT_SUFFIXES: frozenset[str] = frozenset(('.cc', '.cpp', '.cxx', '.mm'))
# A file whose first lines say this is generated: its generator owns it.
GENERATED_MARK: re.Pattern[str] = re.compile(
    r'(?i)\b(generated by|generated from|auto-generated|autogenerated|do not edit)\b')
GENERATED_MARK_LINES: int = 15
# path:line:column: warning|error: message [check,...], as clang-tidy and
# stxc_rewrite print a finding.
FINDING_LINE: re.Pattern[str] = re.compile(
    r'^(?P<path>.+?):(?P<line>\d+):(?P<column>\d+): (?P<level>warning|error): (?P<message>.*?) '
    r'\[(?P<checks>[\w.,+-]+)\]$')
PENDING: str = 'pending'
RECORDED: str = 'recorded'
UNREVIEWED: str = 'unreviewed'


class PassError(Exception):
    """The passes could not run: exit status 2."""


# ---------------------------------------------------------------------------
# Configuration


@dataclasses.dataclass(frozen=True)
class Pass:
    """One pass of passes.toml."""
    identifier: str
    item: str
    kind: str
    what: str
    rules: tuple[str, ...]
    checks: tuple[str, ...]
    warnings: tuple[str, ...]
    options: dict[str, object]
    fix: bool
    fix_checks: tuple[str, ...]
    exempt: tuple[str, ...]
    # Zones the gate reads but the fixer leaves alone: what a fix-it there
    # would get wrong is written by hand, with the baseline's verdict until then.
    fix_exempt: tuple[str, ...] = ()
    # `verdicts = "required"`: no baseline entry may stay `unreviewed:`.
    verdicts_required: bool = False
    # `gate = "after-review"`: a check of every pass (no --pass) leaves this
    # one out until its baseline is recorded with a verdict on every entry.
    gate_after_review: bool = False

    def fixer(self) -> 'Pass':
        """This pass as its fixer sees it: its exemptions with the fixer's own."""
        return dataclasses.replace(self, exempt=self.exempt + tuple(zone for zone in self.fix_exempt
                                                                    if zone not in self.exempt))


@dataclasses.dataclass(frozen=True)
class Config:
    """The repository's configuration: its scope, zones, spelling and passes."""
    path: Path
    root: Path
    scanned: tuple[str, ...]
    excluded: tuple[str, ...]
    zones: dict[str, tuple[str, ...]]
    spelling: dict[str, str]
    alias_namespace: str
    # The header that declares the alias spellings (STXlib's
    # "stxlib/types.hpp"): a file the integer rewrite changes includes it.
    alias_header: str
    tool_build: str
    passes: tuple[Pass, ...]

    def baseline_path(self, identifier: str) -> Path:
        """The baseline file of the pass `identifier`."""
        return self.path.parent / 'baselines' / (identifier + '.txt')

    def pass_named(self, identifier: str) -> Pass:
        """The pass `identifier`; PassError when there is none."""
        chosen: Pass
        for chosen in self.passes:
            if chosen.identifier == identifier:
                return chosen
        raise PassError(f'no pass named {identifier!r} in {self.path}')


def strings(value: object, name: str) -> tuple[str, ...]:
    """A list of strings from the configuration, as a tuple; PassError otherwise."""
    if value is None:
        return ()
    if not isinstance(value, list) or not all(isinstance(entry, str) for entry in value):
        raise PassError(f'{name} must be a list of strings')
    return tuple(value)


def load_config(path: Path) -> Config:
    """Reads and checks passes.toml."""
    try:
        data: dict[str, object] = tomllib.loads(path.read_text(encoding='utf-8'))
    except (OSError, tomllib.TOMLDecodeError) as error:
        raise PassError(f'{path}: {error}') from error
    if data.get('format') != 1:
        raise PassError(f'{path}: format must be 1')
    zones_data: object = data.get('zones', {})
    if not isinstance(zones_data, dict):
        raise PassError(f'{path}: [zones] must be a table')
    zones: dict[str, tuple[str, ...]] = {name: strings(value, f'zones.{name}') for name, value in zones_data.items()}
    spelling_data: object = data.get('spelling', {})
    if not isinstance(spelling_data, dict) or not all(isinstance(value, str) for value in spelling_data.values()):
        raise PassError(f'{path}: [spelling] must map names to strings')
    spelling: dict[str, str] = dict(spelling_data)
    alias_namespace: str = spelling.pop('alias_namespace', '')
    alias_header: str = spelling.pop('alias_header', '')
    if alias_namespace and not alias_header:
        raise PassError(f'{path}: [spelling] alias_namespace needs alias_header, the header declaring the aliases')
    passes: list[Pass] = []
    seen: set[str] = set()
    entries: object = data.get('pass', [])
    if not isinstance(entries, list):
        raise PassError(f'{path}: [[pass]] must be an array of tables')
    entry: object
    for entry in entries:
        if not isinstance(entry, dict):
            raise PassError(f'{path}: each [[pass]] is a table')
        identifier: str = str(entry.get('id', ''))
        kind: str = str(entry.get('kind', ''))
        if not re.fullmatch(r'[a-z0-9-]+', identifier) or identifier in seen:
            raise PassError(f'{path}: pass id {identifier!r} is missing, malformed or repeated')
        if kind not in ('text', 'tidy', 'tool'):
            raise PassError(f'{path}: pass {identifier}: kind must be text, tidy or tool')
        seen.add(identifier)
        options: object = entry.get('options', {})
        if not isinstance(options, dict):
            raise PassError(f'{path}: pass {identifier}: options must be a table')
        exempt: tuple[str, ...] = strings(entry.get('exempt'), f'pass {identifier} exempt')
        fix_exempt: tuple[str, ...] = strings(entry.get('fix_exempt'), f'pass {identifier} fix_exempt')
        for zone in exempt + fix_exempt:
            if not zone.startswith(('/', '.')) and '/' not in zone and '*' not in zone and zone not in zones:
                raise PassError(f'{path}: pass {identifier}: unknown zone {zone!r}')
        rules: tuple[str, ...] = strings(entry.get('rules'), f'pass {identifier} rules')
        if kind == 'text' and not set(rules) <= set(TEXT_RULES):
            raise PassError(f'{path}: pass {identifier}: text rules are {sorted(TEXT_RULES)}')
        if kind == 'tool' and not set(rules) <= TOOL_RULES:
            raise PassError(f'{path}: pass {identifier}: tool rules are {sorted(TOOL_RULES)}')
        key: str
        carried: dict[str, str]
        for key, carried in NAME_LISTS.items():
            if key not in options:
                continue
            names: tuple[str, ...] = strings(options[key], f'pass {identifier} options.{key}')
            if kind != 'tool' or not set(rules) & set(carried):
                raise PassError(f'{path}: pass {identifier}: only a tool pass using '
                                f'{" or ".join(sorted(carried))} names {key}')
            options = {**options, key: list(names)}
        checks: tuple[str, ...] = strings(entry.get('checks'), f'pass {identifier} checks')
        if kind == 'tidy' and not checks:
            raise PassError(f'{path}: pass {identifier}: a tidy pass names its checks')
        verdicts: str = str(entry.get('verdicts', ''))
        if verdicts not in ('', 'required'):
            raise PassError(f'{path}: pass {identifier}: verdicts is "required" or absent')
        gate: str = str(entry.get('gate', ''))
        if gate not in ('', 'after-review'):
            raise PassError(f'{path}: pass {identifier}: gate is "after-review" or absent')
        passes.append(Pass(identifier=identifier, item=str(entry.get('item', '')), kind=kind,
                           what=str(entry.get('what', '')), rules=rules, checks=checks,
                           warnings=strings(entry.get('warnings'), f'pass {identifier} warnings'),
                           options=dict(options), fix=bool(entry.get('fix', False)),
                           fix_checks=strings(entry.get('fix_checks'), f'pass {identifier} fix_checks') or checks,
                           exempt=exempt, fix_exempt=fix_exempt, verdicts_required=verdicts == 'required',
                           gate_after_review=gate == 'after-review'))
    return Config(path=path, root=(path.parent / str(data.get('root', '../..'))).resolve(),
                  scanned=strings(data.get('scanned'), 'scanned'), excluded=strings(data.get('excluded'), 'excluded'),
                  zones=zones, spelling=spelling, alias_namespace=alias_namespace, alias_header=alias_header,
                  tool_build=str(data.get('tool_build', '.build/stxc-rewrite')), passes=tuple(passes))


# ---------------------------------------------------------------------------
# Scope


def under(relative: str, prefix: str) -> bool:
    """Whether the repository-relative path `relative` is `prefix` or lies under it."""
    prefix = prefix.rstrip('/')
    return relative == prefix or relative.startswith(prefix + '/')


def matches(relative: str, pattern: str) -> bool:
    """Whether `relative` is under the directory `pattern`, or matches it as a glob."""
    if any(character in pattern for character in '*?['):
        return fnmatch.fnmatch(relative, pattern) or fnmatch.fnmatch(Path(relative).name, pattern)
    return under(relative, pattern)


def marked_generated(path: Path) -> bool:
    """Whether the file's first lines say it is generated."""
    try:
        with path.open(encoding='utf-8', errors='replace') as handle:
            index: int
            line: str
            for index, line in enumerate(handle):
                if index >= GENERATED_MARK_LINES:
                    break
                if GENERATED_MARK.search(line):
                    return True
    except OSError:
        return False
    return False


class Scope:
    """Which files a pass reads and may change."""

    def __init__(self, config: Config) -> None:
        self.config: Config = config
        self.generated_cache: dict[str, bool] = {}

    def relative(self, path: Path | str) -> str | None:
        """`path` relative to the repository root, or None outside it."""
        absolute: Path = Path(path)
        if not absolute.is_absolute():
            absolute = self.config.root / absolute
        try:
            return absolute.resolve().relative_to(self.config.root).as_posix()
        except ValueError:
            return None

    def scanned(self, relative: str) -> bool:
        """Whether the file is one of the repository's own sources."""
        return (any(under(relative, directory) for directory in self.config.scanned)
                and not any(matches(relative, excluded) for excluded in self.config.excluded)
                and '/third_party/' not in '/' + relative)

    def generated(self, relative: str) -> bool:
        """Whether a generator owns the file."""
        if any(matches(relative, pattern) for pattern in self.config.zones.get('generated', ())):
            return True
        if relative not in self.generated_cache:
            self.generated_cache[relative] = marked_generated(self.config.root / relative)
        return self.generated_cache[relative]

    def declares_aliases(self, relative: str) -> bool:
        """Whether the file is the header declaring the alias spellings
        (`[spelling] alias_header`, an include spelling: STXlib's
        include/stxlib/types.hpp is "stxlib/types.hpp")."""
        header: str = self.config.alias_header
        return bool(header) and (relative == header or relative.endswith('/' + header))

    def exempt(self, relative: str, chosen: Pass) -> bool:
        """Whether the pass leaves the file out. The integer rewrite always
        leaves out the alias header: its definitions are where the basic
        types are spelled, and rewritten they named themselves
        (`using i32 = int;` became `using i32 = i32;`, rollup 2)."""
        if 'integer' in chosen.rules and self.declares_aliases(relative):
            return True
        zone: str
        for zone in chosen.exempt:
            if zone == 'generated':
                if self.generated(relative):
                    return True
            elif zone in self.config.zones:
                if any(matches(relative, pattern) for pattern in self.config.zones[zone]):
                    return True
            elif matches(relative, zone):
                return True
        return False

    def in_scope(self, relative: str | None, chosen: Pass) -> bool:
        """Whether the pass checks and changes the file."""
        return relative is not None and self.scanned(relative) and not self.exempt(relative, chosen)

    def files(self, chosen: Pass) -> list[str]:
        """The repository's source files in the pass's scope, sorted."""
        found: list[str] = []
        directory: str
        for directory in self.config.scanned:
            base: Path = self.config.root / directory
            if base.is_file():
                candidates: list[Path] = [base]
            elif base.is_dir():
                candidates = sorted(base.rglob('*'))
            else:
                continue
            candidate: Path
            for candidate in candidates:
                if candidate.suffix not in SOURCE_SUFFIXES or not candidate.is_file():
                    continue
                relative: str | None = self.relative(candidate)
                if self.in_scope(relative, chosen):
                    assert relative is not None
                    found.append(relative)
        return sorted(set(found))


# ---------------------------------------------------------------------------
# Findings and baselines


@dataclasses.dataclass(frozen=True)
class Finding:
    """One violation of one rule at one site."""
    identifier: str
    path: str
    line: int
    column: int
    rule: str
    message: str
    text: str

    def key(self) -> tuple[str, str, str]:
        """The baseline key: file, rule and the site's source line, spaces collapsed."""
        return (self.path, self.rule, self.text)


def collapse(text: str) -> str:
    """`text` with runs of whitespace as one space, trimmed; tabs never survive."""
    return ' '.join(text.split())


@dataclasses.dataclass
class Baseline:
    """A pass's baseline: its state and its verdicts, one per site."""
    state: str
    entries: list[tuple[str, str, str, str]]

    def keys(self) -> collections.Counter[tuple[str, str, str]]:
        """How many times each site key is recorded."""
        return collections.Counter((path, rule, text) for path, rule, text, _ in self.entries)


def read_baseline(path: Path) -> Baseline:
    """Reads a baseline file; a missing file is a pending baseline."""
    if not path.is_file():
        return Baseline(state=PENDING, entries=[])
    state: str = PENDING
    entries: list[tuple[str, str, str, str]] = []
    number: int
    line: str
    for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        if not line.strip():
            continue
        if line.startswith('#'):
            match: re.Match[str] | None = re.match(r'#\s*state:\s*(\w+)', line)
            if match:
                state = match.group(1)
            continue
        fields: list[str] = line.split('\t')
        if len(fields) != 4 or not fields[3].strip():
            raise PassError(f'{path}:{number}: a baseline line is path<TAB>rule<TAB>source line<TAB>verdict')
        entries.append((fields[0], fields[1], fields[2], fields[3]))
    if state not in (PENDING, RECORDED):
        raise PassError(f'{path}: state is {PENDING} or {RECORDED}')
    return Baseline(state=state, entries=entries)


def write_baseline(path: Path, chosen: Pass, baseline: Baseline) -> None:
    """Writes a baseline, its entries sorted."""
    lines: list[str] = [
        f'# STXC {chosen.item} {chosen.identifier}: {chosen.what}',
        '# Shrink-only verdicts (tools/stxc_passes/README.md): path<TAB>rule<TAB>source line<TAB>verdict.',
        f'# state: {baseline.state}',
    ]
    lines.extend('\t'.join(entry) for entry in sorted(baseline.entries))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(lines) + '\n', encoding='utf-8')


@dataclasses.dataclass
class Verdict:
    """What `check` found for one pass."""
    new: list[Finding]
    stale: list[tuple[str, str, str, str]]
    pending: bool


def compare(findings: list[Finding], baseline: Baseline, checked_paths: set[str] | None) -> Verdict:
    """The findings the baseline does not hold, and the entries no finding matches.

    `checked_paths`, when given, limits the stale entries to files the run
    read (a pull request's selection reads only some)."""
    remaining: collections.Counter[tuple[str, str, str]] = baseline.keys()
    new: list[Finding] = []
    finding: Finding
    for finding in sorted(findings, key=lambda each: (each.path, each.line, each.column, each.rule)):
        if remaining[finding.key()] > 0:
            remaining[finding.key()] -= 1
        else:
            new.append(finding)
    stale: list[tuple[str, str, str, str]] = []
    spare: collections.Counter[tuple[str, str, str]] = collections.Counter(
        {key: count for key, count in remaining.items() if count > 0})
    entry: tuple[str, str, str, str]
    for entry in baseline.entries:
        key: tuple[str, str, str] = (entry[0], entry[1], entry[2])
        if spare[key] > 0 and (checked_paths is None or entry[0] in checked_paths):
            spare[key] -= 1
            stale.append(entry)
    return Verdict(new=new, stale=stale, pending=baseline.state == PENDING)


def recorded(findings: list[Finding], baseline: Baseline) -> Baseline:
    """The baseline `record` writes: every finding, keeping the verdicts of
    sites already recorded; a recorded baseline only shrinks."""
    verdicts: dict[tuple[str, str, str], list[str]] = collections.defaultdict(list)
    path: str
    rule: str
    text: str
    verdict: str
    for path, rule, text, verdict in baseline.entries:
        verdicts[(path, rule, text)].append(verdict)
    entries: list[tuple[str, str, str, str]] = []
    grown: list[Finding] = []
    finding: Finding
    for finding in sorted(findings, key=lambda each: (each.path, each.line, each.column)):
        kept: list[str] = verdicts.get(finding.key(), [])
        if kept:
            entries.append((*finding.key(), kept.pop(0)))
        elif baseline.state == RECORDED:
            grown.append(finding)
        else:
            entries.append((*finding.key(), f'{UNREVIEWED}: {collapse(finding.message)}'))
    if grown:
        named: str = '\n'.join(f'  {each.path}:{each.line}: {each.message}' for each in grown[:20])
        raise PassError(f'a recorded baseline only shrinks; {len(grown)} new site(s) need a fix, '
                        f'not a verdict:\n{named}')
    return Baseline(state=RECORDED, entries=entries)


# ---------------------------------------------------------------------------
# Text rules


def blank_source(text: str) -> str:
    """`text` with comments and the contents of string and character literals
    replaced by spaces; newlines and every offset are kept."""
    out: list[str] = list(text)
    index: int = 0
    length: int = len(text)

    def blank(start: int, end: int) -> None:
        position: int
        for position in range(start, min(end, length)):
            if out[position] != '\n':
                out[position] = ' '

    while index < length:
        character: str = text[index]
        if character == '/' and text.startswith('//', index):
            end: int = text.find('\n', index)
            end = length if end < 0 else end
            blank(index, end)
            index = end
        elif character == '/' and text.startswith('/*', index):
            end = text.find('*/', index + 2)
            end = length if end < 0 else end + 2
            blank(index, end)
            index = end
        elif character == 'R' and text.startswith('R"', index) and (index == 0 or not (text[index - 1].isalnum()
                                                                                   or text[index - 1] == '_')
                                                                    or text[index - 1] in 'uUL8'):
            open_paren: int = text.find('(', index + 2)
            delimiter: str = text[index + 2:open_paren] if open_paren >= 0 else ''
            if open_paren < 0 or len(delimiter) > 16 or any(c in delimiter for c in ' ()\\\n'):
                index += 1
                continue
            close: int = text.find(')' + delimiter + '"', open_paren + 1)
            close = length if close < 0 else close
            blank(open_paren + 1, close)
            index = close + len(delimiter) + 2
        elif character in '"\'':
            if character == "'" and index > 0 and (text[index - 1].isalnum()) and index + 1 < length \
                    and text[index + 1].isalnum():
                index += 1  # a digit separator: 1'000'000
                continue
            position: int = index + 1
            while position < length and text[position] != character and text[position] != '\n':
                position += 2 if text[position] == '\\' else 1
            blank(index + 1, position)
            index = position + 1
        else:
            index += 1
    return ''.join(out)


def line_starts(text: str) -> list[int]:
    """The offset of each line's first character."""
    starts: list[int] = [0]
    position: int = text.find('\n')
    while position >= 0:
        starts.append(position + 1)
        position = text.find('\n', position + 1)
    return starts


def locate(starts: list[int], offset: int) -> tuple[int, int]:
    """The 1-based line and column of `offset`."""
    low: int = 0
    high: int = len(starts) - 1
    while low < high:
        middle: int = (low + high + 1) // 2
        if starts[middle] <= offset:
            low = middle
        else:
            high = middle - 1
    return low + 1, offset - starts[low] + 1


def source_line(text: str, starts: list[int], line: int) -> str:
    """Line `line` of `text`, spaces collapsed."""
    start: int = starts[line - 1]
    end: int = text.find('\n', start)
    return collapse(text[start:end if end >= 0 else len(text)])


CCTYPE_FUNCTIONS: str = (r'isalnum|isalpha|isblank|iscntrl|isdigit|isgraph|islower|isprint|ispunct|isspace|'
                         r'isupper|isxdigit|tolower|toupper|iswalnum|iswalpha|iswblank|iswcntrl|iswdigit|'
                         r'iswgraph|iswlower|iswprint|iswpunct|iswspace|iswupper|iswxdigit|towlower|towupper')
CCTYPE_INCLUDE: re.Pattern[str] = re.compile(r'^[ \t]*#[ \t]*include[ \t]*<(cctype|ctype\.h|cwctype|wctype\.h)>',
                                             re.MULTILINE)
CCTYPE_CALL: re.Pattern[str] = re.compile(r'(?:\bstd\s*::\s*|(?<![\w.>:]))(' + CCTYPE_FUNCTIONS + r')\s*\(')


def rule_cctype(text: str, blanked: str) -> list[tuple[int, str, str]]:
    """No <cctype>: its functions follow the C locale and are undefined for a
    negative char other than EOF; STXlib's ascii.hpp is locale-free."""
    found: list[tuple[int, str, str]] = []
    match: re.Match[str]
    for match in CCTYPE_INCLUDE.finditer(text):
        if blanked[match.start():match.end()].strip():
            found.append((match.start(), 'include', f'includes <{match.group(1)}>'))
    for match in CCTYPE_CALL.finditer(blanked):
        if re.match(r'\s*#\s*define', blanked[blanked.rfind('\n', 0, match.start()) + 1:match.start()]):
            continue
        found.append((match.start(1), 'call', f'calls {match.group(1)} (use stxlib/ascii.hpp)'))
    return found


def matching(blanked: str, open_index: int) -> int:
    """The index of the bracket closing the one at `open_index`, or -1."""
    pairs: dict[str, str] = {'(': ')', '[': ']', '{': '}'}
    stack: list[str] = []
    index: int
    for index in range(open_index, len(blanked)):
        character: str = blanked[index]
        if character in pairs:
            stack.append(pairs[character])
        elif character in ')]}':
            if not stack or stack.pop() != character:
                return -1
            if not stack:
                return index
    return -1


def matching_backward(blanked: str, close_index: int) -> int:
    """The index of the bracket opening the one at `close_index`, or -1."""
    pairs: dict[str, str] = {')': '(', ']': '[', '}': '{'}
    stack: list[str] = []
    index: int
    for index in range(close_index, -1, -1):
        character: str = blanked[index]
        if character in pairs:
            stack.append(pairs[character])
        elif character in '([{':
            if not stack or stack.pop() != character:
                return -1
            if not stack:
                return index
    return -1


def has_default_argument(parameters: str) -> bool:
    """Whether a parameter list holds a default argument: an `=` at its top level."""
    depth: int = 0
    index: int
    character: str
    for index, character in enumerate(parameters):
        if character in '([{':
            depth += 1
        elif character in ')]}':
            depth -= 1
        elif character == '=' and depth == 0:
            before: str = parameters[index - 1] if index > 0 else ''
            after: str = parameters[index + 1] if index + 1 < len(parameters) else ''
            if before not in '=!<>' and after != '=':
                return True
    return False


VIRTUAL_WORD: re.Pattern[str] = re.compile(r'\bvirtual\b')
OVERRIDE_WORD: re.Pattern[str] = re.compile(r'\b(override|final)\b')
# What may stand between a parameter list's `)` and override/final.
AFTER_PARAMETERS: re.Pattern[str] = re.compile(
    r'^(?:\s|\bconst\b|\bvolatile\b|&&|&|\bnoexcept\b(?:\s*\(\s*\w*\s*\))?|->[^;{=]*?|\[\[[^\]]*\]\])*$')


def rule_virtual_default_argument(text: str, blanked: str) -> list[tuple[int, str, str]]:
    """No default argument on a virtual function or an overrider: the default
    is chosen by the static type, so a call through the base and one through
    the derived class can pass different values (AUTOSAR M8-3-1, A8-4-?:
    google-default-arguments). A non-virtual overload supplies it instead."""
    found: dict[int, tuple[int, str, str]] = {}
    match: re.Match[str]
    for match in VIRTUAL_WORD.finditer(blanked):
        index: int = match.end()
        # The first top-level `(` before the declaration ends.
        while index < len(blanked) and blanked[index] not in '(;{}':
            index += 1
        if index >= len(blanked) or blanked[index] != '(':
            continue
        if re.search(r'\boperator\s*$', blanked[match.end():index]):
            continue
        if re.search(r'~\s*\w+\s*$', blanked[match.end():index]):
            continue
        close: int = matching(blanked, index)
        if close > 0 and has_default_argument(blanked[index + 1:close]):
            found[index] = (index, 'virtual', 'a default argument on a virtual function')
    for match in OVERRIDE_WORD.finditer(blanked):
        close = match.start() - 1
        while close >= 0 and blanked[close] != ')':
            if blanked[close] in ';{}=:,':
                close = -1
                break
            close -= 1
        if close < 0 or not AFTER_PARAMETERS.match(blanked[close + 1:match.start()]):
            continue
        # A `noexcept(...)` or attribute ends in `)` too: step over it to the parameter list.
        opening: int = matching_backward(blanked, close)
        while opening > 0 and re.search(r'\bnoexcept\s*$', blanked[:opening]):
            close = blanked.rfind(')', 0, opening)
            opening = matching_backward(blanked, close) if close > 0 else -1
        if opening > 0 and opening not in found and has_default_argument(blanked[opening + 1:close]):
            found[opening] = (opening, 'override', 'a default argument on an overrider')
    return sorted(found.values())


DEFINE: re.Pattern[str] = re.compile(r'^[ \t]*#[ \t]*define[ \t]+(\w+)(\()?([^\n]*)', re.MULTILINE)
GUARD: re.Pattern[str] = re.compile(r'^[ \t]*#[ \t]*ifndef[ \t]+(\w+)[ \t]*\n[ \t]*#[ \t]*define[ \t]+\1[ \t]*$',
                                    re.MULTILINE)


def rule_macro(text: str, blanked: str) -> list[tuple[int, str, str]]:
    """No #define beyond an include guard: a constant is constexpr and a
    function is a function (JSF AV 29-31, MISRA 19.0.2). Attributes,
    platform switches read by #if and configuration of foreign code stay,
    each with its verdict."""
    guards: set[str] = {match.group(1) for match in GUARD.finditer(blanked)}
    found: list[tuple[int, str, str]] = []
    match: re.Match[str]
    for match in DEFINE.finditer(blanked):
        name: str = match.group(1)
        if name in guards:
            continue
        if match.group(2):
            found.append((match.start(1), 'function', f'function-like macro {name}'))
        elif match.group(3).strip() in ('', '\\'):
            found.append((match.start(1), 'flag', f'macro flag {name}'))
        else:
            found.append((match.start(1), 'object', f'macro constant {name}'))
    return found


TEXT_RULES: dict[str, object] = {
    'cctype': rule_cctype,
    'virtual-default-argument': rule_virtual_default_argument,
    'macro': rule_macro,
}
TOOL_RULES: frozenset[str] = frozenset(('comma', 'public-data', 'integer', 'cond-init', 'narrow-multiply',
                                        'array-decay', 'dangerous-conversion', 'virtual-base', 'managed-profile'))
# The rules that judge a whole program (rewrite/managed_profile.hpp): one
# stxc_rewrite run over every unit they read, in shard 1 only, never per
# unit or per selection.
WHOLE_PROGRAM_RULES: frozenset[str] = frozenset(('managed-profile',))
# The define stxlib_managed_profile adds to a content unit
# (cmake/StxlibManagedProfile.cmake): the managed-profile check reads only
# the units that carry it.
MANAGED_PROFILE_DEFINE: str = 'STXLIB_MANAGED_PROFILE'
# The coverage key the whole-program run's counts are kept under.
WHOLE_PROGRAM_KEY: str = '(whole program)'

# The conversion bans (integrity upgrade, section 3): gates only, run in
# their own stxc_rewrite invocation.
CONVERSION_RULES: frozenset[str] = frozenset(('narrow-multiply', 'array-decay', 'dangerous-conversion',
                                              'virtual-base'))
# The tool rules whose pass names helpers (`[pass.options] helpers`), and the
# stxc_rewrite option that carries them.
HELPER_OPTIONS: dict[str, str] = {'array-decay': '--decay-helpers', 'virtual-base': '--virtual-base-helpers'}
# The extent checks an array-decay pass names (`[pass.options]
# extent_checks`): constructors whose local, made from an array, registers it.
EXTENT_OPTIONS: dict[str, str] = {'array-decay': '--extent-checks'}
# Every list of names a pass may carry, by its key in `[pass.options]`.
NAME_LISTS: dict[str, dict[str, str]] = {'helpers': HELPER_OPTIONS, 'extent_checks': EXTENT_OPTIONS}
# stxc_rewrite's coverage lines: stxc-coverage<TAB>key<TAB>count.
COVERAGE_LINE: re.Pattern[str] = re.compile(r'^stxc-coverage\t(?P<key>[\w-]+)\t(?P<count>\d+)$')
# What the cond-init trace cannot see (rewrite/cond_init.hpp), printed with
# its counts: its findings are what it saw on the units it read, never more.
COND_INIT_LIMITS: tuple[str, ...] = (
    'values whose address escapes (taken, bound to a reference, captured, passed on to a callee not '
    'summarised as an out-parameter) are not traced: locals-escaped, members-escaped, buffers-escaped',
    'class types other than std::array are not traced (locals-class-type); std::optional is the construction fix',
    'aliasing through pointers and references is not followed; a member is traced only inside a constructor, '
    'and a call that hands `this` on, or a member function without a body in the unit, counts as writing '
    'every member on some paths (member-calls-unknown)',
    'out-parameters are summarised only from callees with a body in the unit, outside system headers, '
    'not virtual (out-arguments-unknown counts as written on some paths)',
    'templates are traced in their first instantiation only (templates-not-traced, instantiations-not-traced)',
    'buffer indices that are not constants are judged against the whole buffer (buffer-variable-index)',
    'conservative joins: conditions dropped past fixed counts (facts-joined-without-conditions), and functions '
    'too large to trace (functions-not-traced); the first rejects more reads, never fewer',
    'struct_size is known only from comparisons with constants on the path; a helper that checks it is not followed',
)


def text_findings(config: Config, chosen: Pass, scope: Scope, only: set[str] | None = None) -> list[Finding]:
    """The findings of a text pass over its files (only those in `only`, when given)."""
    findings: list[Finding] = []
    relative: str
    for relative in scope.files(chosen):
        if only is not None and relative not in only:
            continue
        try:
            text: str = (config.root / relative).read_text(encoding='utf-8', errors='replace')
        except OSError as error:
            raise PassError(f'{relative}: {error}') from error
        blanked: str = blank_source(text)
        starts: list[int] = line_starts(text)
        rule: str
        for rule in chosen.rules:
            function = TEXT_RULES[rule]
            offset: int
            kind: str
            message: str
            for offset, kind, message in function(text, blanked):  # type: ignore[operator]
                line, column = locate(starts, offset)
                findings.append(Finding(identifier=chosen.identifier, path=relative, line=line, column=column,
                                        rule=f'{rule}.{kind}', message=message,
                                        text=source_line(text, starts, line)))
    return findings


# ---------------------------------------------------------------------------
# The build: units, clang-tidy, stxc_rewrite


def read_database(build: Path) -> list[dict[str, object]]:
    """The build's compile_commands.json; PassError when it is missing."""
    database: Path = build / 'compile_commands.json'
    if not database.is_file():
        raise PassError(f'{database} is missing: configure with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON and build first')
    try:
        loaded: object = json.loads(database.read_text(encoding='utf-8'))
    except (OSError, json.JSONDecodeError) as error:
        raise PassError(f'{database}: {error}') from error
    if not isinstance(loaded, list):
        raise PassError(f'{database}: not a list of entries')
    return loaded


def entry_path(entry: dict[str, object]) -> Path:
    """The absolute path of the source an entry compiles."""
    path: Path = Path(str(entry['file']))
    return path if path.is_absolute() else Path(str(entry.get('directory', '.'))) / path


def entry_compiler(entry: dict[str, object]) -> str:
    """The compiler an entry runs."""
    arguments: object = entry.get('arguments')
    if isinstance(arguments, list) and arguments:
        return str(arguments[0])
    words: list[str] = shlex.split(str(entry.get('command', '')))
    return words[0] if words else ''


def entry_words(entry: dict[str, object]) -> list[str]:
    """An entry's command line, word by word."""
    arguments: object = entry.get('arguments')
    if isinstance(arguments, list):
        return [str(word) for word in arguments]
    return shlex.split(str(entry.get('command', '')))


def managed_profiled(entry: dict[str, object]) -> bool:
    """Whether an entry's unit is compiled under the ManagedThread profile:
    its command line defines STXLIB_MANAGED_PROFILE (-DNAME, -DNAME=VALUE,
    or -D NAME...)."""
    words: list[str] = entry_words(entry)
    index: int
    word: str
    for index, word in enumerate(words):
        defined: str = ''
        if word.startswith('-D') and len(word) > 2:
            defined = word[2:]
        elif word == '-D' and index + 1 < len(words):
            defined = words[index + 1]
        if defined == MANAGED_PROFILE_DEFINE or defined.startswith(MANAGED_PROFILE_DEFINE + '='):
            return True
    return False


def profiled_units(database: list[dict[str, object]]) -> set[Path]:
    """The units compiled under the ManagedThread profile."""
    return {entry_path(entry) for entry in database if managed_profiled(entry)}


def units(database: list[dict[str, object]], scope: Scope, chosen: Pass, cxx_only: bool) -> list[Path]:
    """The pass's translation units: the repository's own sources, each once."""
    seen: set[Path] = set()
    chosen_units: list[Path] = []
    entry: dict[str, object]
    for entry in database:
        path: Path = entry_path(entry)
        suffixes: frozenset[str] = CXX_UNIT_SUFFIXES if cxx_only else UNIT_SUFFIXES
        if path.suffix not in suffixes or path in seen:
            continue
        if not scope.in_scope(scope.relative(path), chosen):
            continue
        seen.add(path)
        chosen_units.append(path)
    return chosen_units


def beside_compiler(database: list[dict[str, object]], name: str) -> str:
    """A program of the compiler's own LLVM (clang-tidy, clang-apply-replacements,
    clang), else the one on PATH; '' when there is none."""
    if database:
        compiler: str = entry_compiler(database[0])
        if os.path.isabs(compiler):
            candidate: Path = Path(compiler).resolve().parent / name
            if candidate.is_file() and os.access(candidate, os.X_OK):
                return str(candidate)
    found: str | None = shutil.which(name)
    return found or ''


def run_units(command_of, unit_list: list[Path], jobs: int) -> list[tuple[Path, int, str]]:
    """Runs one command per unit, `jobs` at a time: (unit, status, output)."""
    def one(unit: Path) -> tuple[Path, int, str]:
        completed: subprocess.CompletedProcess[str] = subprocess.run(
            command_of(unit), capture_output=True, text=True, errors='replace')
        return unit, completed.returncode, completed.stdout + completed.stderr

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        return list(pool.map(one, unit_list))


# special-members (cppcoreguidelines-special-member-functions) asks a class
# that declares one special member for all five. The rule is there for the
# class that can be copied or moved by accident: one that frees in its
# destructor while an implicit copy shares what it frees. Two of its asks
# say nothing, and are not findings:
# - the move members of a class whose copy constructor and copy assignment
#   are deleted (passes.toml, AllowMissingMoveFunctionsWhenCopyIsDeleted): a
#   user-declared copy suppresses the implicit move, so an rvalue finds the
#   deleted copy and the class is not moved;
# - the destructor of a class whose declared copy and move members are all
#   deleted (special_members_say_nothing): it is neither copied nor moved,
#   and its implicit destructor is the only one it can have.
# A class with a copy or move that is not deleted, or with a destructor and
# implicit copies, is still reported.
SPECIAL_MEMBERS_CHECK: str = 'cppcoreguidelines-special-member-functions'
ONLY_DESTRUCTOR_MISSING: re.Pattern[str] = re.compile(
    r"^class '(?P<name>\w+)' defines (?P<defined>.+) but does not define a destructor$")


def special_members_say_nothing(message: str, lines: list[str], line: int) -> bool:
    """Whether a special-members finding asks only for the destructor of a
    class, at `line` of the file `lines`, whose copy constructor and copy
    assignment are deleted, and its move members too where it declares them."""
    match: re.Match[str] | None = ONLY_DESTRUCTOR_MISSING.match(message)
    if match is None or not 0 < line <= len(lines):
        return False
    defined: str = match.group('defined')
    if 'copy constructor' not in defined or 'copy assignment operator' not in defined:
        return False
    blanked: str = blank_source('\n'.join(lines))
    open_index: int = blanked.find('{', line_starts(blanked)[line - 1])
    if open_index < 0:
        return False
    close_index: int = matching(blanked, open_index)
    if close_index < 0:
        return False
    body: str = blanked[open_index + 1:close_index]
    name: str = re.escape(match.group('name'))
    deleted: str = r'\s*\)\s*=\s*delete\s*;'
    required: list[str] = [rf'\b{name}\s*\(\s*(?:const\s+)?{name}\s*&\s*\w*' + deleted,
                           rf'\boperator\s*=\s*\(\s*(?:const\s+)?{name}\s*&\s*\w*' + deleted]
    if 'move constructor' in defined:
        required.append(rf'\b{name}\s*\(\s*{name}\s*&&\s*\w*' + deleted)
    if 'move assignment operator' in defined:
        required.append(rf'\boperator\s*=\s*\(\s*{name}\s*&&\s*\w*' + deleted)
    result: bool = all(re.search(pattern, body) is not None for pattern in required)
    return result


def parse_findings(output: str, scope: Scope, by_check: dict[str, Pass], text_cache: dict[str, list[str]],
                   passes_in_scope: dict[str, Pass]) -> tuple[list[Finding], list[str]]:
    """The findings in one unit's clang-tidy or stxc_rewrite output, and the
    lines that say the unit did not parse."""
    findings: list[Finding] = []
    broken: list[str] = []
    line: str
    for line in output.splitlines():
        match: re.Match[str] | None = FINDING_LINE.match(line.strip())
        if not match:
            continue
        check: str
        for check in match.group('checks').split(','):
            if check == 'clang-diagnostic-error':
                broken.append(line.strip())
                continue
            chosen: Pass | None = pass_for_check(check, by_check)
            if chosen is None:
                continue
            relative: str | None = scope.relative(match.group('path'))
            if relative is None or not scope.in_scope(relative, passes_in_scope[chosen.identifier]):
                continue
            if relative not in text_cache:
                try:
                    text_cache[relative] = (scope.config.root / relative).read_text(
                        encoding='utf-8', errors='replace').splitlines()
                except OSError:
                    text_cache[relative] = []
            number: int = int(match.group('line'))
            lines: list[str] = text_cache[relative]
            text: str = collapse(lines[number - 1]) if 0 < number <= len(lines) else ''
            if check == SPECIAL_MEMBERS_CHECK and special_members_say_nothing(match.group('message'), lines, number):
                continue
            findings.append(Finding(identifier=chosen.identifier, path=relative, line=number,
                                    column=int(match.group('column')), rule=check,
                                    message=match.group('message'), text=text))
    return findings, broken


def pass_for_check(check: str, by_check: dict[str, Pass]) -> Pass | None:
    """The pass a reported check belongs to: an exact name, or a pattern ending in `*`."""
    if check in by_check:
        return by_check[check]
    pattern: str
    chosen: Pass
    for pattern, chosen in by_check.items():
        if pattern.endswith('*') and check.startswith(pattern[:-1]):
            return chosen
    return None


def tidy_command(tidy: str, build: Path, chosen_passes: list[Pass], scope: Scope, fixes: Path | None,
                 fixing: bool, headers: list[str] | None = None) -> list[str]:
    """The clang-tidy command line (without the unit) for these passes;
    `headers`: where the build compiler's own headers are (header_arguments)."""
    checks: list[str] = []
    warnings: list[str] = []
    options: dict[str, object] = {}
    chosen: Pass
    for chosen in chosen_passes:
        checks.extend(chosen.fix_checks if fixing else chosen.checks)
        warnings.extend(chosen.warnings)
        options.update(chosen.options)
    root: str = re.escape(str(scope.config.root))
    header_filter: str = root + '/(' + '|'.join(re.escape(d) for d in scope.config.scanned) + ')/'
    command: list[str] = [tidy, '-p', str(build), '--quiet', '--checks=-*,' + ','.join(checks),
                          '--header-filter=' + header_filter, '--extra-arg=-Wno-error',
                          '--extra-arg=-Wno-unknown-warning-option']
    # Vendored headers under any third_party directory stay as they are:
    # the header filter alone once let a sweep rewrite a vendored copy
    # whose provenance hash is pinned. apply_fixes also drops their fixes
    # after the run.
    excluded: list[str] = [root + '/(.*/)?third_party/', *exempt_patterns(scope, chosen_passes)]
    command.append('--exclude-header-filter=' + '|'.join(excluded))
    command.extend('--extra-arg=' + warning for warning in warnings)
    if options:
        command.append('--config=' + json.dumps({'CheckOptions': {k: str(v).lower() if isinstance(v, bool) else
                                                                  str(v) for k, v in options.items()}}))
    if fixes is not None:
        command.append('--export-fixes=' + str(fixes))
    command.extend(headers or [])
    return command


def exempt_patterns(scope: Scope, chosen_passes: list[Pass]) -> list[str]:
    """Regular expressions of the headers every one of these passes leaves out
    (a header left out by only some is filtered after the run)."""
    root: str = re.escape(str(scope.config.root))
    common: set[str] | None = None
    chosen: Pass
    for chosen in chosen_passes:
        patterns: set[str] = set()
        zone: str
        for zone in chosen.exempt:
            entries: tuple[str, ...] = scope.config.zones.get(zone, (zone,)) if zone != 'generated' else \
                scope.config.zones.get('generated', ())
            entry: str
            for entry in entries:
                suffix: re.Match[str] | None = re.fullmatch(r'\*(\.\w+)', entry)
                if suffix:
                    patterns.add(root + '/.*' + re.escape(suffix.group(1)) + '$')
                    continue
                if any(character in entry for character in '*?['):
                    continue
                patterns.add(root + '/' + re.escape(entry.rstrip('/')) + '(/|$)')
        common = patterns if common is None else common & patterns
    patterns_list: list[str] = sorted(common or set())
    patterns_list.extend(root + '/' + re.escape(relative) + '$' for relative in exempt_files(scope, chosen_passes))
    return patterns_list


def exempt_files(scope: Scope, chosen_passes: list[Pass]) -> list[str]:
    """The files, named one by one, that every one of these passes leaves
    out: the generated files when each exempts `generated`, and the alias
    header when each runs the integer rewrite."""
    found: set[str] = set()
    if chosen_passes and all('generated' in chosen.exempt for chosen in chosen_passes):
        found.update(generated_files(scope))
    if chosen_passes and all('integer' in chosen.rules for chosen in chosen_passes):
        found.update(alias_header_files(scope))
    return sorted(found)


def alias_header_files(scope: Scope) -> list[str]:
    """Every scanned file that is the header declaring the alias spellings."""
    if not scope.config.alias_header:
        return []
    name: str = Path(scope.config.alias_header).name
    found: list[str] = []
    directory: str
    for directory in scope.config.scanned:
        base: Path = scope.config.root / directory
        if not base.is_dir():
            continue
        candidate: Path
        for candidate in base.rglob(name):
            relative: str | None = scope.relative(candidate)
            if candidate.is_file() and relative is not None and scope.declares_aliases(relative):
                found.append(relative)
    return sorted(set(found))


def generated_files(scope: Scope) -> list[str]:
    """Every scanned header whose first lines say it is generated."""
    found: list[str] = []
    directory: str
    for directory in scope.config.scanned:
        base: Path = scope.config.root / directory
        if not base.is_dir():
            continue
        candidate: Path
        for candidate in base.rglob('*'):
            if candidate.suffix in SOURCE_SUFFIXES and candidate.is_file():
                relative: str | None = scope.relative(candidate)
                if relative is not None and scope.scanned(relative) and scope.generated(relative):
                    found.append(relative)
    return sorted(found)


def tool_path(config: Config) -> Path:
    """Where `build-tool` puts stxc_rewrite."""
    override: str = os.environ.get('STXC_REWRITE', '')
    return Path(override) if override else config.root / config.tool_build / 'stxc_rewrite'


def uses_libcxx(database: list[dict[str, object]]) -> bool:
    """Whether the build's C++ units compile against libc++ (any unit says so:
    the first may be a C unit, which never does)."""
    entry: dict[str, object]
    for entry in database:
        arguments: object = entry.get('arguments')
        words: list[str] = [str(argument) for argument in arguments] if isinstance(arguments, list) \
            else str(entry.get('command', '')).split()
        if '-stdlib=libc++' in words:
            return True
    return False


def libcxx_include_directories(clang: str) -> list[str]:
    """The libc++ header directories the build's clang searches, in its order
    (from its own include search list): a multiarch LLVM has two, the
    target's (its __config_site) before the shared headers; none when it names none."""
    completed: subprocess.CompletedProcess[str] = subprocess.run(
        [clang, '-x', 'c++', '-stdlib=libc++', '-E', '-v', os.devnull],
        capture_output=True, text=True, errors='replace')
    found: list[str] = []
    searching: bool = False
    line: str
    for line in completed.stderr.splitlines():
        if line.startswith('#include <...> search starts here:'):
            searching = True
        elif line.startswith('End of search list.'):
            break
        elif searching and line.strip().replace('\\', '/').endswith('c++/v1'):
            found.append(line.strip())
    return found


def header_arguments(extra: list[str]) -> list[str]:
    """tool_extra_arguments without -w, for clang-tidy, whose passes read the
    units' warnings: LibTooling takes its install directory from the compile
    command's first word without resolving a link, so neither it nor
    stxc_rewrite finds a symlinked compiler's own headers unaided."""
    return [argument for argument in extra if argument != '--extra-arg=-w']


def tool_extra_arguments(database: list[dict[str, object]]) -> list[str]:
    """The resource directory of the build's own clang, and on macOS the SDK,
    which a LibTooling program needs to find the compiler's headers."""
    # -w: the units' own warnings are not this run's business; errors still are.
    extra: list[str] = ['--extra-arg=-w']
    clang: str = beside_compiler(database, 'clang')
    if clang:
        completed: subprocess.CompletedProcess[str] = subprocess.run(
            [clang, '-print-resource-dir'], capture_output=True, text=True)
        if completed.returncode == 0 and completed.stdout.strip():
            extra.append('--extra-arg=-resource-dir=' + completed.stdout.strip())
        # A build on libc++ finds its headers beside the compiler's real
        # install (the driver resolves itself); the tool does not, so it is told.
        directory: str
        for directory in libcxx_include_directories(clang) if uses_libcxx(database) else []:
            extra.append('--extra-arg=-stdlib++-isystem' + directory)
    if platform.system() == 'Darwin':
        completed = subprocess.run(['xcrun', '--show-sdk-path'], capture_output=True, text=True)
        if completed.returncode == 0 and completed.stdout.strip():
            extra.append('--extra-arg=-isysroot' + completed.stdout.strip())
    return extra


def write_paths_file(scope: Scope, chosen_passes: list[Pass], directory: Path) -> Path:
    """The scope file stxc_rewrite reads: `scope DIR` lines, then `exempt PATH`
    lines for what every one of these passes leaves out, the files of
    exempt_files included (a path only some leave out, or a zone glob the
    file cannot carry, is filtered after the run)."""
    lines: list[str] = ['root ' + str(scope.config.root)]
    lines.extend('scope ' + directory_name for directory_name in scope.config.scanned)
    lines.extend('exempt ' + excluded for excluded in scope.config.excluded if '*' not in excluded)
    common: set[str] | None = None
    chosen: Pass
    for chosen in chosen_passes:
        paths: set[str] = set()
        zone: str
        for zone in chosen.exempt:
            entries: tuple[str, ...] = scope.config.zones.get(zone, (zone,))
            paths.update(entry for entry in entries if not any(c in entry for c in '*?['))
            paths.update('suffix ' + entry[1:] for entry in entries if re.fullmatch(r'\*\.\w+', entry))
        common = paths if common is None else common & paths
    common = (common or set()) | set(exempt_files(scope, chosen_passes))
    lines.extend(('exempt-' + path) if path.startswith('suffix ') else ('exempt ' + path)
                 for path in sorted(common or set()))
    target: Path = directory / 'stxc_scope.txt'
    target.write_text('\n'.join(lines) + '\n', encoding='utf-8')
    return target


def spelling_argument(config: Config) -> str:
    """The integer rewrite's spelling map for stxc_rewrite: name=spelling;..."""
    return ';'.join(f'{name}={spelling}' for name, spelling in sorted(config.spelling.items()))


def helper_arguments(config: Config, rules: list[str]) -> list[str]:
    """stxc_rewrite's name lists for `rules`: the `helpers` (array-decay,
    virtual-base) and `extent_checks` (array-decay) of every pass using a
    rule that has them, joined by ;."""
    arguments: list[str] = []
    key: str
    carried: dict[str, str]
    for key, carried in NAME_LISTS.items():
        rule: str
        for rule in sorted(set(rules) & set(carried)):
            names: list[str] = []
            chosen: Pass
            for chosen in config.passes:
                if rule in chosen.rules:
                    names.extend(str(name) for name in chosen.options.get(key, []))
            if names:
                arguments.extend([carried[rule], ';'.join(sorted(set(names)))])
    return arguments


def tool_command(config: Config, build: Path, rules: list[str], mode: str, paths_file: Path,
                 extra: list[str], fixes: Path | None = None, names: Path | None = None) -> list[str]:
    """The stxc_rewrite command line (without the unit)."""
    tool: Path = tool_path(config)
    command: list[str] = [str(tool), '-p', str(build), '--mode', mode, '--rules', ','.join(rules),
                          '--paths', str(paths_file), '--spelling', spelling_argument(config)]
    command.extend(helper_arguments(config, rules))
    if config.alias_namespace:
        command.extend(['--alias-namespace', config.alias_namespace])
    if fixes is not None:
        command.extend(['--export-fixes', str(fixes)])
    if names is not None:
        command.extend(['--names', str(names)])
    command.extend(extra)
    return command


@dataclasses.dataclass
class BuildContext:
    """What the clang passes need: the build, its database and its programs."""
    build: Path
    database: list[dict[str, object]]
    jobs: int
    tidy: str = ''
    apply_replacements: str = ''
    extra: list[str] = dataclasses.field(default_factory=list)

    @staticmethod
    def open(build: Path, jobs: int) -> 'BuildContext':
        database: list[dict[str, object]] = read_database(build)
        context: BuildContext = BuildContext(build=build, database=database, jobs=jobs)
        context.tidy = beside_compiler(database, 'clang-tidy')
        context.apply_replacements = beside_compiler(database, 'clang-apply-replacements')
        context.extra = tool_extra_arguments(database)
        return context


def parse_coverage(output: str) -> dict[str, int]:
    """The coverage counts in one unit's stxc_rewrite output."""
    counts: dict[str, int] = {}
    line: str
    for line in output.splitlines():
        match: re.Match[str] | None = COVERAGE_LINE.match(line.strip())
        if match:
            counts[match.group('key')] = counts.get(match.group('key'), 0) + int(match.group('count'))
    return counts


def clang_findings(config: Config, scope: Scope, chosen_passes: list[Pass], context: BuildContext,
                   selection: set[Path] | None,
                   coverage: dict[str, dict[str, int]] | None = None,
                   whole_program: bool = True) -> tuple[list[Finding], set[str]]:
    """The findings of the tidy and tool passes over the build's units (only
    those in `selection`, when given), and the files the units read; the
    tool's coverage counts per unit go into `coverage`, when given. A
    whole-program rule (WHOLE_PROGRAM_RULES) runs once over every unit it
    reads, whatever the selection, and only when `whole_program` (shard 1
    of a sharded check)."""
    findings: list[Finding] = []
    text_cache: dict[str, list[str]] = {}
    by_identifier: dict[str, Pass] = {chosen.identifier: chosen for chosen in chosen_passes}
    tidy_passes: list[Pass] = [chosen for chosen in chosen_passes if chosen.kind == 'tidy']
    tool_passes: list[Pass] = [chosen for chosen in chosen_passes if chosen.kind == 'tool']
    read_paths: set[str] = set()
    broken: list[str] = []
    if tidy_passes:
        if not context.tidy:
            raise PassError('no clang-tidy beside the build\'s compiler or on PATH')
        by_check: dict[str, Pass] = {}
        chosen: Pass
        for chosen in tidy_passes:
            by_check.update({check: chosen for check in chosen.checks})
        any_scope: Pass = loosest(tidy_passes)
        unit_list: list[Path] = [unit for unit in units(context.database, scope, any_scope, cxx_only=False)
                                 if selection is None or unit in selection]
        base: list[str] = tidy_command(context.tidy, context.build, tidy_passes, scope, None, fixing=False,
                                         headers=header_arguments(context.extra))
        result: tuple[Path, int, str]
        for result in run_units(lambda unit: [*base, str(unit)], unit_list, context.jobs):
            found, unit_broken = parse_findings(result[2], scope, by_check, text_cache, by_identifier)
            findings.extend(found)
            broken.extend(unit_broken)
            read_paths.add(scope.relative(result[0]) or '')
    whole_passes: list[Pass] = [chosen for chosen in tool_passes if set(chosen.rules) <= WHOLE_PROGRAM_RULES]
    unit_passes: list[Pass] = [chosen for chosen in tool_passes if chosen not in whole_passes]
    tool_groups: list[list[Pass]] = [group for group in (
        [chosen for chosen in unit_passes if set(chosen.rules) <= CONVERSION_RULES],
        [chosen for chosen in unit_passes if not set(chosen.rules) <= CONVERSION_RULES]) if group]
    if tool_groups or (whole_passes and whole_program):
        tool: Path = tool_path(config)
        if not tool.is_file():
            raise PassError(f'{tool} is missing: run `stxc_passes.py build-tool` first')
    # The conversion bans run on their own invocation, with their own scope
    # file and helper lists, apart from the rules that fix.
    group: list[Pass]
    for group in tool_groups:
        by_rule: dict[str, Pass] = {}
        for chosen in group:
            by_rule.update({'stxc-' + rule: chosen for rule in chosen.rules})
            by_rule.update({'stxc-' + rule + '-*': chosen for rule in chosen.rules})
        rules: list[str] = sorted({rule for chosen in group for rule in chosen.rules})
        any_scope = loosest(group)
        unit_list = [unit for unit in units(context.database, scope, any_scope, cxx_only=True)
                     if selection is None or unit in selection]
        with tempfile.TemporaryDirectory(prefix='stxc-') as temporary:
            paths_file: Path = write_paths_file(scope, group, Path(temporary))
            base = tool_command(config, context.build, rules, 'check', paths_file, context.extra)
            for result in run_units(lambda unit: [*base, str(unit)], unit_list, context.jobs):
                found, unit_broken = parse_findings(result[2], scope, by_rule, text_cache, by_identifier)
                findings.extend(found)
                broken.extend(unit_broken)
                if result[1] != 0:
                    broken.append(f'{result[0]}: stxc_rewrite exited {result[1]}')
                read_paths.add(scope.relative(result[0]) or '')
                if coverage is not None:
                    counts: dict[str, int] = parse_coverage(result[2])
                    if counts:
                        coverage[scope.relative(result[0]) or str(result[0])] = counts
    # The whole-program rules: one run over every profiled unit in scope.
    if whole_passes and whole_program:
        by_rule = {}
        for chosen in whole_passes:
            by_rule.update({'stxc-' + rule: chosen for rule in chosen.rules})
            by_rule.update({'stxc-' + rule + '-*': chosen for rule in chosen.rules})
        rules = sorted({rule for chosen in whole_passes for rule in chosen.rules})
        profiled: set[Path] = profiled_units(context.database)
        unit_list = [unit for unit in units(context.database, scope, loosest(whole_passes), cxx_only=True)
                     if unit in profiled]
        if unit_list:
            with tempfile.TemporaryDirectory(prefix='stxc-') as temporary:
                paths_file = write_paths_file(scope, whole_passes, Path(temporary))
                base = tool_command(config, context.build, rules, 'check', paths_file, context.extra)
                completed: subprocess.CompletedProcess[str] = subprocess.run(
                    [*base, *[str(unit) for unit in unit_list]], capture_output=True, text=True, errors='replace')
            output: str = completed.stdout + completed.stderr
            found, unit_broken = parse_findings(output, scope, by_rule, text_cache, by_identifier)
            findings.extend(found)
            broken.extend(unit_broken)
            if completed.returncode != 0:
                broken.append(f'stxc_rewrite ({", ".join(rules)}) exited {completed.returncode}')
            read_paths.update(scope.relative(unit) or '' for unit in unit_list)
            if coverage is not None:
                whole_counts: dict[str, int] = parse_coverage(output)
                if whole_counts:
                    coverage[WHOLE_PROGRAM_KEY] = whole_counts
    if broken:
        raise PassError('units did not parse:\n  ' + '\n  '.join(sorted(set(broken))[:40]))
    unique: dict[tuple[str, str, int, int, str], Finding] = {}
    finding: Finding
    for finding in findings:
        unique.setdefault((finding.identifier, finding.path, finding.line, finding.column, finding.rule), finding)
    read_paths.update(finding.path for finding in unique.values())
    return list(unique.values()), read_paths


def loosest(chosen_passes: list[Pass]) -> Pass:
    """A pass whose exemptions are those every pass shares: the widest unit selection."""
    shared: set[str] = set(chosen_passes[0].exempt)
    chosen: Pass
    for chosen in chosen_passes[1:]:
        shared &= set(chosen.exempt)
    return dataclasses.replace(chosen_passes[0], exempt=tuple(sorted(shared)))


# ---------------------------------------------------------------------------
# A pull request's selection


def changed_selection(config: Config, scope: Scope, context: BuildContext, reference: str) -> set[Path] | None:
    """The units a change since `reference` can affect, or None for every unit:
    the changed units, and the units whose recorded header dependencies (ninja
    -t deps) name a changed file. A change to the build's configuration, to
    these passes, or a tree without dependency records checks every unit."""
    completed: subprocess.CompletedProcess[str] = subprocess.run(
        ['git', '-C', str(config.root), 'diff', '--name-only', f'{reference}...HEAD'],
        capture_output=True, text=True)
    if completed.returncode != 0:
        raise PassError(f'git cannot compare with {reference}: {completed.stderr.strip()}')
    changed: set[str] = {line.strip() for line in completed.stdout.splitlines() if line.strip()}
    if any(path == 'CMakeLists.txt' or path.startswith(('cmake/', 'tools/stxc_passes/', '.clang-tidy'))
           for path in changed):
        return None
    ninja: str = shutil.which('ninja') or ''
    if not ninja:
        return None
    deps: subprocess.CompletedProcess[str] = subprocess.run([ninja, '-C', str(context.build), '-t', 'deps'],
                                                            capture_output=True, text=True, errors='replace')
    if deps.returncode != 0 or not deps.stdout.strip():
        return None
    changed_absolute: set[str] = {str((config.root / path).resolve()) for path in changed}
    by_object: dict[str, set[str]] = collections.defaultdict(set)
    current: str = ''
    line: str
    for line in deps.stdout.splitlines():
        if line and not line.startswith(' '):
            current = line.split(':', 1)[0]
        elif line.strip() and current:
            dependency: str = line.strip()
            path: Path = Path(dependency)
            if not path.is_absolute():
                path = context.build / path
            by_object[current].add(str(path.resolve()))
    selection: set[Path] = set()
    entry: dict[str, object]
    for entry in context.database:
        unit: Path = entry_path(entry).resolve()
        if str(unit) in changed_absolute:
            selection.add(unit)
            continue
        output: str = str(entry.get('output', ''))
        if output and by_object.get(output, set()) & changed_absolute:
            selection.add(unit)
    return selection


# ---------------------------------------------------------------------------
# Fixers


def apply_fixes(config: Config, scope: Scope, gated: Pass, context: BuildContext) -> int:
    """Runs one pass's fixer over every unit and applies the fixes once each.
    Returns the number of fix files written."""
    # The fixer leaves out the gate's exemptions and its own (fix_exempt).
    chosen: Pass = gated.fixer()
    with tempfile.TemporaryDirectory(prefix='stxc-fixes-') as temporary:
        directory: Path = Path(temporary)
        converted_names: list[str] = []
        if chosen.kind == 'tidy':
            if not context.tidy:
                raise PassError('no clang-tidy beside the build\'s compiler or on PATH')
            unit_list: list[Path] = units(context.database, scope, chosen, cxx_only=False)
            numbering: dict[Path, int] = {unit: index for index, unit in enumerate(unit_list)}

            def tidy_fix(unit: Path) -> list[str]:
                return [*tidy_command(context.tidy, context.build, [chosen], scope,
                                      directory / f'{numbering[unit]}.yaml', fixing=True,
                                      headers=header_arguments(context.extra)), str(unit)]

            report_broken(run_units(tidy_fix, unit_list, context.jobs))
        elif chosen.kind == 'tool':
            tool: Path = tool_path(config)
            if not tool.is_file():
                raise PassError(f'{tool} is missing: run `stxc_passes.py build-tool` first')
            unit_list = units(context.database, scope, chosen, cxx_only=True)
            numbering = {unit: index for index, unit in enumerate(unit_list)}
            paths_file: Path = write_paths_file(scope, [chosen], directory)
            names: Path | None = None
            if 'public-data' in chosen.rules:
                # Phase one: every unit names the classes it defines that
                # convert; phase two rewrites every declaration of them.
                names = directory / 'names.txt'
                collected: set[str] = set()
                base: list[str] = tool_command(config, context.build, list(chosen.rules), 'collect', paths_file,
                                               context.extra)
                result: tuple[Path, int, str]
                for result in run_units(lambda unit: [*base, str(unit)], unit_list, context.jobs):
                    collected.update(line.split('\t', 1)[1] for line in result[2].splitlines()
                                     if line.startswith('candidate\t'))
                names.write_text('\n'.join(sorted(collected)) + '\n', encoding='utf-8')
                converted_names = [line.split('\t', 1)[1] for line in sorted(collected) if '\t' in line]

            def tool_fix(unit: Path) -> list[str]:
                return [*tool_command(config, context.build, list(chosen.rules), 'fix', paths_file, context.extra,
                                      directory / f'{numbering[unit]}.yaml', names), str(unit)]

            report_broken(run_units(tool_fix, unit_list, context.jobs))
            (directory / 'stxc_scope.txt').unlink(missing_ok=True)
            if names is not None:
                names.unlink(missing_ok=True)
        else:
            return 0
        written: list[Path] = sorted(path for path in directory.glob('*.yaml') if path.stat().st_size > 0)
        if not written:
            return 0
        if not context.apply_replacements:
            raise PassError('no clang-apply-replacements beside the build\'s compiler or on PATH')
        dropped: int = drop_exempt_fixes(directory, lambda path: not fixable(scope, chosen, path))
        if dropped:
            print(f'{chosen.identifier}: left {dropped} fixes alone in files outside the fixer\'s scope '
                  f'(third_party, excluded or exempt)')
        changed: set[Path] = normalise_fix_files(directory)
        completed: subprocess.CompletedProcess[str] = subprocess.run(
            [context.apply_replacements, '--ignore-insert-conflict', str(directory)], capture_output=True, text=True)
        if completed.returncode != 0:
            raise PassError(f'clang-apply-replacements failed:\n{completed.stdout}{completed.stderr}')
        if chosen.kind == 'tool' and 'integer' in chosen.rules:
            add_integer_includes(config, scope, chosen)
            add_alias_includes(config, scope, chosen, changed)
        if converted_names:
            residue: list[str] = forward_declaration_residue(config, scope, converted_names)
            if residue:
                print(f'{chosen.identifier}: these `class` declarations, in the namespace of a converted class, '
                      f'name it in a file no unit of this build compiled, or a namesake: check each by hand '
                      f'(the same class: make it `struct`; another class: leave it)')
                print('  ' + '\n  '.join(residue))
        return len(written)


# A namespace opening, a brace, or a `class Name` declaration (in blanked text).
RESIDUE_EVENT: re.Pattern[str] = re.compile(
    r'\b(?P<inline>inline\s+)?namespace\s+(?P<namespace>[\w:]*)\s*\{|(?P<open>\{)|(?P<close>\})'
    r'|\bclass\s+(?P<class>\w+)(?=\s*(?:;|final\b|:|\{))')


def namespaces_at(stack: list[tuple[tuple[str, ...], bool] | None]) -> set[str]:
    """The qualified names the namespace stack may print as: with and without
    its inline namespaces."""
    full: list[str] = []
    shown: list[str] = []
    entry: tuple[tuple[str, ...], bool] | None
    for entry in stack:
        if entry is None:
            continue
        full.extend(entry[0])
        if not entry[1]:
            shown.extend(entry[0])
    return {'::'.join(full), '::'.join(shown)}


def may_name(namespaces: set[str], qualified: str) -> bool:
    """Whether `class Name` written in one of `namespaces` may declare the
    class `qualified`: its namespace is the one written in, or lies inside it
    (a class nested in a class); the global namespace may name any."""
    parent: str = qualified.rsplit('::', 1)[0] if '::' in qualified else ''
    return any(current == '' or parent == current or parent.startswith(current + '::') for current in namespaces)


def forward_declaration_residue(config: Config, scope: Scope, qualified_names: list[str]) -> list[str]:
    """The `class Name` declarations left after the class to struct rewrite
    that may name one of the converted classes: a declaration in a file this
    build did not compile (another platform's host), or a namesake. A
    declaration in a namespace no converted class of that name lives in (or
    inside) names another class, so it is not listed (STXlib's
    syntax::Document and xml::Document beside markdown::Document)."""
    by_name: dict[str, list[str]] = collections.defaultdict(list)
    name: str
    for name in qualified_names:
        if name:
            by_name[name.rsplit('::', 1)[-1]].append(name)
    if not by_name:
        return []
    found: list[str] = []
    directory: str
    for directory in config.scanned:
        base: Path = config.root / directory
        if not base.is_dir():
            continue
        candidate: Path
        for candidate in sorted(base.rglob('*')):
            relative: str | None = scope.relative(candidate)
            if candidate.suffix not in SOURCE_SUFFIXES or relative is None or not scope.scanned(relative):
                continue
            text: str = blank_source(candidate.read_text(encoding='utf-8', errors='replace'))
            stack: list[tuple[tuple[str, ...], bool] | None] = []
            match: re.Match[str]
            for match in RESIDUE_EVENT.finditer(text):
                if match.group('namespace') is not None:
                    names: tuple[str, ...] = tuple(part for part in match.group('namespace').split('::') if part) \
                        or ('(anonymous namespace)',)
                    stack.append((names, bool(match.group('inline'))))
                elif match.group('open'):
                    stack.append(None)
                elif match.group('close'):
                    if stack:
                        stack.pop()
                else:
                    short: str = match.group('class')
                    if short not in by_name or re.search(r'\benum\s*$', text[max(0, match.start() - 32):match.start()]):
                        continue
                    if any(may_name(namespaces_at(stack), qualified) for qualified in by_name[short]):
                        found.append(f'{relative}:{text.count(chr(10), 0, match.start()) + 1}: class {short}')
    return found


def report_broken(results: list[tuple[Path, int, str]]) -> None:
    """PassError naming the units a fixer could not parse."""
    broken: list[str] = []
    unit: Path
    status: int
    output: str
    for unit, status, output in results:
        if 'clang-diagnostic-error' in output or status >= 2:
            broken.append(f'{unit}: {next((l for l in output.splitlines() if "error:" in l), "failed")}')
    if broken:
        raise PassError('units did not parse:\n  ' + '\n  '.join(broken[:40]))


INCLUDE_LINE: re.Pattern[str] = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"]+)[>"]', re.MULTILINE)


def ensure_include(text: str, header: str, quoted: bool = False) -> str:
    """`text` with `#include <header>` among its system includes (or, quoted,
    `#include "header"` among its project includes, beside those of the same
    directory), in order; unchanged when it is there already (idempotent)."""
    includes: list[re.Match[str]] = list(INCLUDE_LINE.finditer(text))
    if any(match.group(2) == header for match in includes):
        return text
    if quoted:
        group: list[re.Match[str]] = [match for match in includes if match.group(1) == '"']
        family: str = header.split('/', 1)[0] + '/' if '/' in header else ''
        same: list[re.Match[str]] = [match for match in group if family and match.group(2).startswith(family)]
        group = same or group
        line: str = f'#include "{header}"\n'
    else:
        group = [match for match in includes if match.group(1) == '<'
                 and '/' not in match.group(2) and '.' not in match.group(2)]
        line = f'#include <{header}>\n'
    if group:
        after: re.Match[str] | None = None
        match: re.Match[str]
        for match in group:
            if match.group(2) < header:
                after = match
        if after is None:
            position: int = group[0].start()
            return text[:position] + line + text[position:]
        end: int = text.find('\n', after.end())
        end = len(text) if end < 0 else end + 1
        return text[:end] + line + text[end:]
    if includes and quoted:
        # Project includes come before the system ones.
        position = includes[0].start()
        return text[:position] + line + '\n' + text[position:]
    if includes:
        end = text.find('\n', includes[-1].end())
        end = len(text) if end < 0 else end + 1
        return text[:end] + line + text[end:]
    pragma: re.Match[str] | None = re.search(r'^[ \t]*#[ \t]*pragma[ \t]+once[^\n]*\n', text, re.MULTILINE)
    position = pragma.end() if pragma else 0
    return text[:position] + '\n' + line + text[position:]


def add_integer_includes(config: Config, scope: Scope, chosen: Pass) -> list[str]:
    """After the integer rewrite: each file that now names a std:: fixed-width
    type or std::size_t includes <cstdint> or <cstddef> itself; .inc
    fragments are left to the file that includes them. Returns the files changed."""
    if config.alias_namespace:
        return []
    changed: list[str] = []
    relative: str
    for relative in scope.files(chosen):
        if relative.endswith(('.inc', '.c', '.h')):
            continue
        path: Path = config.root / relative
        text: str = path.read_text(encoding='utf-8')
        blanked: str = blank_source(text)
        updated: str = text
        if re.search(r'\bstd::u?int(8|16|32|64)_t\b', blanked):
            updated = ensure_include(updated, 'cstdint')
        if re.search(r'\bstd::size_t\b', blanked):
            updated = ensure_include(updated, 'cstddef')
        if updated != text:
            path.write_text(updated, encoding='utf-8')
            changed.append(relative)
    return changed


def add_alias_includes(config: Config, scope: Scope, chosen: Pass, changed: set[Path]) -> list[str]:
    """After the integer rewrite with alias spellings (STXlib's i32, usize):
    each file the rewrite changed that names an alias includes the header
    declaring them (alias_header) itself, so the alias is declared wherever
    the file is included; a header the aliases reached only through what
    one unit included before it broke every other unit (require.hpp's i32,
    rollup 2). .inc fragments are left to the file that includes them.
    Returns the files changed."""
    if not config.alias_namespace or not config.alias_header:
        return []
    aliases: list[str] = sorted({spelling for spelling in config.spelling.values() if re.fullmatch(r'\w+', spelling)})
    if not aliases:
        return []
    named: re.Pattern[str] = re.compile(r'\b(?:' + '|'.join(map(re.escape, aliases)) + r')\b')
    updated_files: list[str] = []
    path: Path
    for path in sorted(changed):
        relative: str | None = scope.relative(path)
        if relative is None or not scope.in_scope(relative, chosen) or relative.endswith(('.inc', '.c', '.h')):
            continue
        if relative == config.alias_header or relative.endswith('/' + config.alias_header):
            continue
        text: str = path.read_text(encoding='utf-8')
        if not named.search(blank_source(text)):
            continue
        updated: str = ensure_include(text, config.alias_header, quoted=True)
        if updated != text:
            path.write_text(updated, encoding='utf-8')
            updated_files.append(relative)
    return updated_files


# A path in a fix file: a replacement's (`- FilePath:`), a diagnostic's or the unit's.
FIX_FILE_PATH: re.Pattern[str] = re.compile(
    r'^(?P<lead>[ \t]*(?P<item>-[ \t]+)?(?:FilePath|MainSourceFile):[ \t]*)(?P<value>\S.*?)[ \t]*$', re.MULTILINE)


def yaml_scalar(value: str) -> str:
    """The text of a YAML scalar as LLVM's YAML writer prints a path: plain,
    single-quoted ('' for ') or double-quoted (backslash escapes)."""
    if len(value) >= 2 and value[0] == "'" and value[-1] == "'":
        return value[1:-1].replace("''", "'")
    if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
        return re.sub(r'\\(.)', lambda escaped: escaped.group(1), value[1:-1])
    return value


# A replacement's first line (`- FilePath:`), its text's key, and the
# `Replacements:` key of a list that may have lost every item.
FIX_ITEM: re.Pattern[str] = re.compile(r'^(?P<indent>[ \t]*)-[ \t]+FilePath:[ \t]*(?P<value>\S.*?)[ \t]*$')
FIX_TEXT: re.Pattern[str] = re.compile(r'^[ \t]*ReplacementText:[ \t]*(?P<value>.*?)[ \t]*$')
FIX_LIST: re.Pattern[str] = re.compile(r'^(?P<lead>[ \t]*Replacements:)[ \t]*$')


def vendored(path: str, root: Path) -> bool:
    """Whether a fix's file lies under a third_party directory (vendored
    code, never rewritten): judged below the repository root when the file
    is under it, so a checkout inside a third_party directory still fixes."""
    real: str = os.path.realpath(path) if os.path.isabs(path) else path
    try:
        spelled: str = Path(real).relative_to(root.resolve()).as_posix()
    except ValueError:
        spelled = real
    return 'third_party' in re.split(r'[\\/]', spelled)


def scalar_end(lines: list[str], index: int, value: str) -> int:
    """The index of the line where the YAML scalar `value`, which starts on
    line `index`, ends: a quoted scalar runs over lines until its closing
    quote ('' and backslash escapes do not close it)."""
    if not value or value[0] not in '\'"':
        return index
    quote: str = value[0]
    text: str = value[1:]
    line_index: int = index
    while True:
        position: int = 0
        while position < len(text):
            character: str = text[position]
            if quote == '"' and character == '\\':
                position += 2
                continue
            if character == quote:
                if quote == "'" and text[position + 1:position + 2] == "'":
                    position += 2
                    continue
                return line_index
            position += 1
        line_index += 1
        if line_index >= len(lines):
            return len(lines) - 1
        text = lines[line_index]


def fixable(scope: Scope, chosen: Pass, path: str) -> bool:
    """Whether the fixer `chosen` may change the file `path`, as a fix file
    names it: a file of the repository in the pass's scope. The header
    filters keep most headers out of the run; this judges every file a
    fix reaches, headers reached through an #include as well as units, by
    the same exemptions (zones whose globs no filter carries, fix_exempt,
    the alias header), and vendored files by vendored()."""
    real: str = os.path.realpath(path) if os.path.isabs(path) else path
    if vendored(real, scope.config.root):
        return False
    return scope.in_scope(scope.relative(real), chosen)


def drop_exempt_fixes(directory: Path, exempt: Callable[[str], bool]) -> int:
    """Removes from the fix files every replacement in a file `exempt`
    (called with the path as the fix file names it) says to leave alone:
    vendored code, which a sweep once rewrote through the header filter,
    and the pass's exempt files, of which the integer rewrite once
    rewrote the alias header reached through an #include (rollup 2).
    Returns how many it removed. A list left without items is written `[]`."""
    dropped: int = 0
    fix_file: Path
    for fix_file in sorted(directory.glob('*.yaml')):
        text: str = fix_file.read_text(encoding='utf-8')
        lines: list[str] = text.splitlines(keepends=True)
        bare: list[str] = [line.rstrip('\r\n') for line in lines]
        kept: list[str] = []
        index: int = 0
        while index < len(lines):
            item: re.Match[str] | None = FIX_ITEM.match(bare[index])
            if item is None or not exempt(yaml_scalar(item.group('value'))):
                kept.append(lines[index])
                index += 1
                continue
            # The item's keys run to its ReplacementText, the last one
            # LLVM's writer prints; stop early at a line no deeper than
            # the item's dash (a malformed item loses only its own lines).
            depth: int = len(item.group('indent'))
            end: int = index
            following: int
            for following in range(index + 1, len(lines)):
                line: str = bare[following]
                if line.strip() and len(line) - len(line.lstrip()) <= depth:
                    break
                end = following
                replacement_text: re.Match[str] | None = FIX_TEXT.match(line)
                if replacement_text is not None:
                    end = scalar_end(bare, following, replacement_text.group('value'))
                    break
            dropped += 1
            index = end + 1
        if len(kept) == len(lines):
            continue
        position: int
        for position in range(len(kept)):
            empty: re.Match[str] | None = FIX_LIST.match(kept[position].rstrip('\r\n'))
            if empty is None:
                continue
            depth = len(kept[position]) - len(kept[position].lstrip())
            following_line: str = kept[position + 1].rstrip('\r\n') if position + 1 < len(kept) else ''
            stripped: str = following_line.lstrip()
            if not (re.match(r'-(\s|$)', stripped) and len(following_line) - len(stripped) >= depth):
                ending: str = kept[position][len(kept[position].rstrip('\r\n')):]
                kept[position] = empty.group('lead') + '    []' + ending
        fix_file.write_text(''.join(kept), encoding='utf-8')
    return dropped


def normalise_fix_files(directory: Path) -> set[Path]:
    """Spells every absolute path in the fix files as its real path, and
    returns the files the fixes change.

    clang-tidy names a header by the spelling of the #include that reached
    it (`lifecycle/../accelerator/x.hpp` from one unit, `accelerator/x.hpp`
    from another), and clang-apply-replacements merges the same fix from
    several units only when the spellings agree; two spellings applied it
    twice: `connected_ && window_` became `((window_ != nullptr) != nullptr)`
    (accelerator_attachment.hpp, rollup 2). stxc_rewrite already writes real
    paths."""
    changed: set[Path] = set()

    def respell(match: re.Match[str]) -> str:
        raw: str = yaml_scalar(match.group('value'))
        if not os.path.isabs(raw):
            return match.group(0)
        real: str = os.path.realpath(raw)
        if match.group('item'):
            changed.add(Path(real))
        return match.group('lead') + "'" + real.replace("'", "''") + "'"

    fix_file: Path
    for fix_file in sorted(directory.glob('*.yaml')):
        text: str = fix_file.read_text(encoding='utf-8')
        updated: str = FIX_FILE_PATH.sub(respell, text)
        if updated != text:
            fix_file.write_text(updated, encoding='utf-8')
    return changed


# ---------------------------------------------------------------------------
# Commands


def selected_passes(config: Config, names: list[str] | None) -> list[Pass]:
    """The passes named, in configuration order; all of them when none is named."""
    if not names:
        return list(config.passes)
    wanted: set[str] = set(names)
    chosen_passes: list[Pass] = [chosen for chosen in config.passes if chosen.identifier in wanted]
    missing: set[str] = wanted - {chosen.identifier for chosen in chosen_passes}
    if missing:
        raise PassError(f'no pass named {", ".join(sorted(missing))}')
    return chosen_passes


def gather(config: Config, chosen_passes: list[Pass], build: Path | None, jobs: int,
           reference: str = '', coverage: dict[str, dict[str, int]] | None = None
           ) -> tuple[dict[str, list[Finding]], dict[str, set[str] | None]]:
    """Every chosen pass's findings, and per pass the files read (None: all)."""
    scope: Scope = Scope(config)
    findings: dict[str, list[Finding]] = {chosen.identifier: [] for chosen in chosen_passes}
    read: dict[str, set[str] | None] = {chosen.identifier: None for chosen in chosen_passes}
    chosen: Pass
    for chosen in chosen_passes:
        if chosen.kind == 'text':
            findings[chosen.identifier] = text_findings(config, chosen, scope)
    clang_passes: list[Pass] = [chosen for chosen in chosen_passes if chosen.kind != 'text']
    if clang_passes:
        if build is None:
            raise PassError('the tidy and tool passes need --build (or --text-only)')
        context: BuildContext = BuildContext.open(build, jobs)
        selection: set[Path] | None = changed_selection(config, scope, context, reference) if reference else None
        found, read_paths = clang_findings(config, scope, clang_passes, context, selection, coverage)
        finding: Finding
        for finding in found:
            findings[finding.identifier].append(finding)
        for chosen in clang_passes:
            read[chosen.identifier] = read_paths if selection is not None else None
    return findings, read


def gather_shard(config: Config, chosen_passes: list[Pass], build: Path, jobs: int, reference: str,
                 shard: tuple[int, int], report: Path) -> None:
    """One shard of `check`: the clang passes over shard K of N of the selected
    units, the text passes in shard 1, written to `report` (gate_shards.py)."""
    scope: Scope = Scope(config)
    findings: list[Finding] = []
    coverage: dict[str, dict[str, int]] = {}
    chosen: Pass
    if shard[0] == 1:
        for chosen in chosen_passes:
            if chosen.kind == 'text':
                findings.extend(text_findings(config, chosen, scope))
    clang_passes: list[Pass] = [chosen for chosen in chosen_passes if chosen.kind != 'text']
    affected: list[Path] = []
    checked: list[Path] = []
    read_paths: set[str] = set()
    every: bool = True
    if clang_passes:
        context: BuildContext = BuildContext.open(build, jobs)
        selection: set[Path] | None = changed_selection(config, scope, context, reference) if reference else None
        every = selection is None
        affected = [unit for unit in units(context.database, scope, loosest(clang_passes), cxx_only=False)
                    if selection is None or unit in selection]
        checked = gate_shards.shard_by_cost(affected, shard[0], shard[1],
                                            gate_shards.unit_costs(context.database, build))
        print(f'stxc_passes: shard {shard[0]}/{shard[1]}: {len(checked)} of {len(affected)} unit(s)', flush=True)
        found, read_paths = clang_findings(config, scope, clang_passes, context, set(checked), coverage,
                                           whole_program=shard[0] == 1)
        findings.extend(found)
    gate_shards.write_report(
        report, 'stxc', shard, every, [scope.relative(unit) or str(unit) for unit in affected],
        [scope.relative(unit) or str(unit) for unit in checked], [],
        [dataclasses.asdict(finding) for finding in findings],
        {'passes': [chosen.identifier for chosen in chosen_passes], 'read': sorted(read_paths),
         'coverage': coverage})


def joined_shards(reports: list[dict[str, object]], chosen_passes: list[Pass]
                  ) -> tuple[dict[str, list[Finding]], dict[str, set[str] | None]]:
    """The findings of a gate's shard reports, joined, by pass, and per pass the files read (None: all)."""
    findings: dict[str, list[Finding]] = {chosen.identifier: [] for chosen in chosen_passes}
    unique: dict[tuple[str, str, int, int, str], Finding] = {}
    report: dict[str, object]
    for report in reports:
        fields: dict[str, object]
        for fields in report['findings']:
            finding: Finding = Finding(**fields)
            unique.setdefault((finding.identifier, finding.path, finding.line, finding.column, finding.rule), finding)
    each: Finding
    for each in unique.values():
        if each.identifier in findings:
            findings[each.identifier].append(each)
    every: bool = all(bool(report['every']) for report in reports)
    read_paths: set[str] = set()
    for report in reports:
        read_paths.update(str(path) for path in report.get('read', []))
    # A clang finding's file was read by a unit; a text pass reads every file
    # whatever the selection, so its findings say nothing of what the units
    # read, and must not make another pass's baseline entries stale there.
    clang: set[str] = {chosen.identifier for chosen in chosen_passes if chosen.kind != 'text'}
    read_paths.update(each.path for each in unique.values() if each.identifier in clang)
    read: dict[str, set[str] | None] = {
        chosen.identifier: None if every or chosen.kind == 'text' else read_paths for chosen in chosen_passes}
    return findings, read


def command_check_shards(config: Config, arguments: argparse.Namespace) -> int:
    chosen_passes: list[Pass] = checked_passes(config, arguments.passes)
    try:
        by_gate: dict[str, list[dict[str, object]]] = gate_shards.read_reports(list(arguments.reports))
    except (OSError, ValueError, KeyError) as error:
        raise PassError(f'the shard reports cannot be read: {error}') from error
    reports: list[dict[str, object]] = by_gate.get('stxc', [])
    count: int = int(reports[0]['shard'][1]) if reports else 0
    problems: list[str] = gate_shards.shard_problems('stxc', reports, count) if reports else ['stxc: no shard report']
    if problems:
        print('\n'.join(problems), file=sys.stderr)
        return 2
    passes: set[str] = {str(identifier) for identifier in reports[0].get('passes', [])}
    chosen_passes = [chosen for chosen in chosen_passes if chosen.identifier in passes]
    findings, read = joined_shards(reports, chosen_passes)
    coverage: dict[str, dict[str, int]] = {}
    report: dict[str, object]
    for report in reports:
        shard_coverage: object = report.get('coverage') or {}
        if isinstance(shard_coverage, dict):
            coverage.update({str(unit): dict(counts) for unit, counts in shard_coverage.items()})
    return report_verdicts(config, chosen_passes, findings, read, coverage, arguments.coverage)


def command_check(config: Config, arguments: argparse.Namespace) -> int:
    chosen_passes: list[Pass] = checked_passes(config, arguments.passes)
    if arguments.text_only:
        chosen_passes = [chosen for chosen in chosen_passes if chosen.kind == 'text']
    if arguments.shard or arguments.report:
        if not (arguments.shard and arguments.report) or arguments.build is None:
            raise PassError('check --shard takes --report and --build')
        try:
            shard: tuple[int, int] = gate_shards.parse_shard(arguments.shard)
        except ValueError as error:
            raise PassError(str(error)) from error
        gather_shard(config, chosen_passes, arguments.build, arguments.jobs, arguments.changed_from or '', shard,
                     arguments.report)
        return 0
    coverage: dict[str, dict[str, int]] = {}
    findings, read = gather(config, chosen_passes, arguments.build, arguments.jobs, arguments.changed_from or '',
                            coverage)
    return report_verdicts(config, chosen_passes, findings, read, coverage, arguments.coverage)


def unreviewed_entries(baseline: Baseline) -> list[tuple[str, str, str, str]]:
    """The entries that still carry no verdict."""
    return [entry for entry in baseline.entries if entry[3].startswith(UNREVIEWED)]


def gating(config: Config, chosen: Pass) -> bool:
    """Whether a check of every pass includes `chosen`: always, unless its gate
    is after-review and its baseline is pending or holds an entry without a verdict."""
    if not chosen.gate_after_review:
        return True
    baseline: Baseline = read_baseline(config.baseline_path(chosen.identifier))
    result: bool = baseline.state == RECORDED and not unreviewed_entries(baseline)
    return result


def checked_passes(config: Config, names: list[str] | None) -> list[Pass]:
    """The passes a check runs: those named, or every pass that gates (`gating`)."""
    chosen_passes: list[Pass] = selected_passes(config, names)
    if names:
        return chosen_passes
    chosen: Pass
    for chosen in chosen_passes:
        if not gating(config, chosen):
            print(f'{chosen.identifier}: not gating yet (gate = "after-review"): its baseline is pending or has '
                  f'entries without a verdict; `check --pass {chosen.identifier}` runs it')
    return [chosen for chosen in chosen_passes if gating(config, chosen)]


def coverage_lines(chosen: Pass, coverage: dict[str, dict[str, int]]) -> list[str]:
    """What a covering pass traced, over how many units, and what it cannot see."""
    totals: dict[str, int] = {}
    counts: dict[str, int]
    for counts in coverage.values():
        key: str
        value: int
        for key, value in counts.items():
            totals[key] = totals.get(key, 0) + value
    listed: str = ', '.join(f'{key} {totals[key]}' for key in sorted(totals) if key != 'units')
    lines: list[str] = [f'{chosen.identifier}: traced {len(coverage)} unit(s): {listed or "nothing"}',
                        f'{chosen.identifier}: its findings cover what it saw on those units; it cannot see:']
    lines.extend(f'  - {limit}' for limit in COND_INIT_LIMITS)
    return lines


def report_verdicts(config: Config, chosen_passes: list[Pass], findings: dict[str, list[Finding]],
                    read: dict[str, set[str] | None], coverage: dict[str, dict[str, int]] | None = None,
                    coverage_file: Path | None = None) -> int:
    """Compares each pass's findings with its baseline, prints the verdicts, and returns the exit status."""
    status: int = 0
    if coverage_file is not None and coverage is not None:
        coverage_file.parent.mkdir(parents=True, exist_ok=True)
        coverage_file.write_text(json.dumps(coverage, indent=1, sort_keys=True) + '\n', encoding='utf-8')
    chosen: Pass
    for chosen in chosen_passes:
        baseline_file: Path = config.baseline_path(chosen.identifier)
        baseline: Baseline = read_baseline(baseline_file)
        verdict: Verdict = compare(findings[chosen.identifier], baseline, read[chosen.identifier])
        if 'cond-init' in chosen.rules and coverage is not None:
            print('\n'.join(coverage_lines(chosen, coverage)))
        if verdict.pending:
            print(f'{chosen.identifier}: the baseline {baseline_file.name} is pending: apply the pass, then '
                  f'`stxc_passes.py record --pass {chosen.identifier}`')
            status = 1
            continue
        finding: Finding
        for finding in verdict.new:
            print(f'{finding.path}:{finding.line}:{finding.column}: {chosen.identifier}: {finding.message} '
                  f'[{finding.rule}]')
        entry: tuple[str, str, str, str]
        for entry in verdict.stale:
            print(f'{entry[0]}: {chosen.identifier}: the baseline entry "{entry[2]}" ({entry[1]}) matches no '
                  f'site any more: remove it from {baseline_file.name}')
        if verdict.new or verdict.stale:
            status = 1
        unreviewed: list[tuple[str, str, str, str]] = unreviewed_entries(baseline) if chosen.verdicts_required else []
        for entry in unreviewed:
            print(f'{entry[0]}: {chosen.identifier}: the baseline entry "{entry[2]}" ({entry[1]}) has no verdict: '
                  f'fix the site by construction, or write the reason in {baseline_file.name}')
        if unreviewed:
            status = 1
        print(f'{chosen.identifier}: {len(findings[chosen.identifier])} site(s), {len(verdict.new)} new, '
              f'{len(verdict.stale)} stale' + (f', {len(unreviewed)} without a verdict' if unreviewed else ''))
    return status


def command_apply(config: Config, arguments: argparse.Namespace) -> int:
    chosen_passes: list[Pass] = [chosen for chosen in selected_passes(config, arguments.passes) if chosen.fix]
    if not chosen_passes:
        print('no chosen pass has a fixer')
        return 0
    context: BuildContext = BuildContext.open(arguments.build, arguments.jobs)
    scope: Scope = Scope(config)
    changed_by: list[str] = []
    chosen: Pass
    for chosen in chosen_passes:
        try:
            written: int = apply_fixes(config, scope, chosen, context)
        except PassError as error:
            if changed_by:
                # A unit that parsed before this run and not now was broken
                # by a pass of this run: name them, so the cause is not
                # sought in the build's flags.
                raise PassError(f'{chosen.identifier}: {error}\n(this run already applied '
                                f'{", ".join(changed_by)}; a unit those fixes broke fails here)') from error
            raise
        # Flushed: a later error goes to stderr, and the log keeps the order.
        print(f'{chosen.identifier}: {written} unit(s) had fixes', flush=True)
        if written:
            changed_by.append(chosen.identifier)
        if arguments.commit:
            commit_pass(config, chosen)
    return 0


def commit_pass(config: Config, chosen: Pass) -> None:
    """Commits what the pass changed, as one commit of its own."""
    status: subprocess.CompletedProcess[str] = subprocess.run(
        ['git', '-C', str(config.root), 'status', '--porcelain', '--untracked-files=no'],
        capture_output=True, text=True)
    if not status.stdout.strip():
        return
    subprocess.run(['git', '-C', str(config.root), 'add', '-u'], check=True)
    message: str = (f'STXC {chosen.item} {chosen.identifier}: applied by tools/stxc_passes\n\n'
                    f'{chosen.what}\n\n'
                    f'Rerun: python3 -B tools/stxc_passes/stxc_passes.py apply --pass {chosen.identifier} '
                    f'--build <build>\n')
    subprocess.run(['git', '-C', str(config.root), 'commit', '--quiet', '-m', message], check=True)


def command_record(config: Config, arguments: argparse.Namespace) -> int:
    chosen_passes: list[Pass] = selected_passes(config, arguments.passes)
    findings, read = gather(config, chosen_passes, arguments.build, arguments.jobs)
    chosen: Pass
    for chosen in chosen_passes:
        baseline_file: Path = config.baseline_path(chosen.identifier)
        updated: Baseline = recorded(findings[chosen.identifier], read_baseline(baseline_file))
        write_baseline(baseline_file, chosen, updated)
        print(f'{chosen.identifier}: {len(updated.entries)} verdict(s) in {baseline_file.name}')
    return 0


def grown_entries(before: Baseline, after: Baseline) -> list[tuple[str, str, str, str]]:
    """The entries `after` holds beyond `before`, counted per site key; none
    when `before` was pending (a first record may hold any site)."""
    if before.state != RECORDED:
        return []
    remaining: collections.Counter[tuple[str, str, str]] = before.keys()
    grown: list[tuple[str, str, str, str]] = []
    entry: tuple[str, str, str, str]
    for entry in after.entries:
        key: tuple[str, str, str] = (entry[0], entry[1], entry[2])
        if remaining[key] > 0:
            remaining[key] -= 1
        else:
            grown.append(entry)
    return grown


def baseline_at(config: Config, identifier: str, reference: str) -> Baseline:
    """A pass's baseline as it was at the git commit `reference`; pending when it did not exist there."""
    path: Path = config.baseline_path(identifier).resolve()
    completed: subprocess.CompletedProcess[str] = subprocess.run(
        ['git', '-C', str(path.parent), 'show', f'{reference}:./{path.name}'], capture_output=True, text=True)
    if completed.returncode != 0:
        return Baseline(state=PENDING, entries=[])
    with tempfile.TemporaryDirectory(prefix='stxc-baseline-') as temporary:
        copy: Path = Path(temporary) / path.name
        copy.write_text(completed.stdout, encoding='utf-8')
        return read_baseline(copy)


def command_shrinks(config: Config, arguments: argparse.Namespace) -> int:
    status: int = 0
    chosen: Pass
    for chosen in selected_passes(config, arguments.passes):
        grown: list[tuple[str, str, str, str]] = grown_entries(
            baseline_at(config, chosen.identifier, arguments.against),
            read_baseline(config.baseline_path(chosen.identifier)))
        entry: tuple[str, str, str, str]
        for entry in grown:
            print(f'{entry[0]}: {chosen.identifier}: the baseline grew since {arguments.against}: "{entry[2]}" '
                  f'({entry[1]}); a new site needs a fix, not a verdict')
        if grown:
            status = 1
    return status


def command_list(config: Config, arguments: argparse.Namespace) -> int:
    chosen: Pass
    for chosen in config.passes:
        baseline: Baseline = read_baseline(config.baseline_path(chosen.identifier))
        fixer: str = 'fixer' if chosen.fix else 'gate only'
        print(f'{chosen.identifier:28} {chosen.item:3} {chosen.kind:5} {fixer:9} '
              f'baseline {baseline.state} ({len(baseline.entries)})  {chosen.what}')
    return 0


def command_build_tool(config: Config, arguments: argparse.Namespace) -> int:
    build: Path = config.root / config.tool_build
    llvm_dir: str = arguments.llvm_dir or os.environ.get('STXC_LLVM_DIR', '')
    if not llvm_dir:
        candidates: list[str] = ['/opt/homebrew/opt/llvm@23/lib/cmake/llvm', '/usr/lib/llvm-23/lib/cmake/llvm']
        llvm_dir = next((candidate for candidate in candidates if Path(candidate).is_dir()), '')
    if not llvm_dir:
        raise PassError('no LLVM 23 CMake package: pass --llvm-dir DIR/lib/cmake/llvm')
    clang_dir: str = str(Path(llvm_dir).parent / 'clang')
    configure: list[str] = ['cmake', '-S', str(HERE / 'rewrite'), '-B', str(build), '-G', 'Ninja',
                            '-DCMAKE_BUILD_TYPE=Release', f'-DLLVM_DIR={llvm_dir}', f'-DClang_DIR={clang_dir}']
    llvm_root: Path = Path(llvm_dir).parents[2]
    if (llvm_root / 'bin' / 'clang++').is_file():
        configure.append(f'-DCMAKE_CXX_COMPILER={llvm_root / "bin" / "clang++"}')
    subprocess.run(configure, check=True)
    subprocess.run(['cmake', '--build', str(build)], check=True)
    print(f'built {tool_path(config)}')
    return 0


def main(argv: list[str] | None = None) -> int:
    parser: argparse.ArgumentParser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--config', type=Path, default=DEFAULT_CONFIG)
    commands = parser.add_subparsers(dest='command', required=True)
    commands.add_parser('list')
    check: argparse.ArgumentParser = commands.add_parser('check')
    check.add_argument('--pass', dest='passes', action='append')
    check.add_argument('--build', type=Path)
    check.add_argument('--text-only', action='store_true')
    check.add_argument('--changed-from', default='')
    check.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    check.add_argument('--shard', default='', help='K/N: the clang passes over shard K of N of the selected units')
    check.add_argument('--report', type=Path, default=None, help='with --shard: write the shard\'s findings here')
    check.add_argument('--coverage', type=Path, default=None, help='write the tool rules\' coverage per unit here')
    check_shards: argparse.ArgumentParser = commands.add_parser('check-shards')
    check_shards.add_argument('reports', type=Path, nargs='+')
    check_shards.add_argument('--pass', dest='passes', action='append')
    check_shards.add_argument('--coverage', type=Path, default=None)
    shrinks: argparse.ArgumentParser = commands.add_parser('shrinks')
    shrinks.add_argument('--against', required=True, help='the git commit whose baselines these may only shrink')
    shrinks.add_argument('--pass', dest='passes', action='append')
    apply: argparse.ArgumentParser = commands.add_parser('apply')
    apply.add_argument('--pass', dest='passes', action='append')
    apply.add_argument('--build', type=Path, required=True)
    apply.add_argument('--commit', action='store_true')
    apply.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    record: argparse.ArgumentParser = commands.add_parser('record')
    record.add_argument('--pass', dest='passes', action='append', required=True)
    record.add_argument('--build', type=Path)
    record.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    build_tool: argparse.ArgumentParser = commands.add_parser('build-tool')
    build_tool.add_argument('--llvm-dir', default='')
    arguments: argparse.Namespace = parser.parse_args(argv)
    handlers = {'list': command_list, 'check': command_check, 'check-shards': command_check_shards,
                'apply': command_apply, 'record': command_record, 'build-tool': command_build_tool,
                'shrinks': command_shrinks}
    try:
        config: Config = load_config(arguments.config.resolve())
        return handlers[arguments.command](config, arguments)
    except PassError as error:
        print(f'stxc_passes: {error}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
