#!/usr/bin/env python3
"""STXC smell triggers (summary group E): detectors with reviewed-verdict baselines.

A smell is code that needs one human look, not code that is wrong. Each
detector below finds its smell; each finding is either in the detector's
baseline file, with the verdict of the look it had, or it fails the run.
Only new smells fail. A baseline line that no longer matches a finding is
stale and fails too (remove it, or run --write-baseline, which drops stale
lines and adds new findings with the verdict TODO; a TODO still fails until
someone writes the verdict).

Detectors (baseline files in tools/stxc_smells/):
  recursion        E1. Every function the audit's call graph puts in a cycle
                   (tools/stxc_smells/recursion_cycles.txt, written from the
                   audit's analysis.json by --import-cycles) carries, in the
                   comment block above its definition, the line
                       // recursion-bound: <constant>; stack <N> bytes per level
                   naming a constant defined in the scanned code (the
                   enforced limit) and the stack its frame adds per level.
                   A cycle whose recursion is re-entry, not a walk over
                   runtime-shaped data, carries one verdict instead, in
                   recursion.txt (key: `cycle <first member> > <second>`).
                   The limit may be a sum or product of constants
                   (`a + b`); --report prints each cycle's levels, stack
                   per level and worst case.
  float_equality   E2. `==` and `!=` with a floating operand. Cleared without
                   a look: a compare with exact zero or an infinity, any
                   compare inside an `operator==`/`operator!=` (value-type
                   equality) and change detection (the compare guards an
                   early return or the assignment of the compared value).
  raw_new          E3. A `new` expression not handed straight to an owner
                   (a smart pointer's constructor, `reset`, or a factory
                   argument that takes ownership). Placement new is not a
                   smell here (it is MISRA 21.6.3's deviation).
  implicit_ctor    E5. A constructor callable with one argument that is not
                   `explicit` (copy and move constructors and deleted ones
                   excepted).
  dynamic_cast     E6. A `dynamic_cast` outside the generated C ABI
                   catalogue. Verdicts start with `dispatch:` (a polymorphic
                   downcast at a dispatch boundary, admitted by house style)
                   or `value:` (a hand-written property-value conversion
                   that belongs on `as_type`, STXC H1). A downcast made only
                   because a typed accessor is missing is fixed instead.

Other repositories (STXlib, stx, the devkit) carry a copy of this script and
of tools/check_globals.py, byte for byte, and say what differs in
tools/stxc_smells/scope.json: the scanned roots ("roots"), path parts left out
("skipped_parts"), the detectors a plain run checks ("detectors"), the type
names that own a new expression besides the standard ones ("owners", Skia's
sk_sp in stx), the files E6 exempts ("dynamic_cast_exempt") and the prefix
of the repository's entries in the audit's analysis.json ("repository").
Without the file the GUI.Forms defaults below hold.

Baseline lines are `<path> | <key> | <verdict>`. The key is the finding's
code line with comments and literals blanked and spaces collapsed, plus
` #<n>` for the n-th identical line in a file. Lines starting with `#` are
comments.

The readers are lexical, not a compiler (the comment and literal stripper is
tools/check_globals.py's): they see both sides of an #if, do not see code made
by macros, and the float detector knows a name is floating only from a
declaration it can read (see float_names). The audit's clang facts
(~/Developer/work/audit, gfsym) are the cross-check of their recall.

Usage:
  python3 -B tools/check_stxc_smells.py [--root .] [--only NAME,...]
      [--write-baseline] [--list]
  python3 -B tools/check_stxc_smells.py --import-cycles <analysis.json>

Exit status: 0 clean; 1 findings, stale or unreviewed lines; 2 usage errors.
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_globals import strip  # noqa: E402

ROOTS = ('src', 'include', 'demo', 'examples', 'lab')
SOURCE_SUFFIXES = {'.cpp', '.hpp', '.h', '.cc', '.inc', '.mm'}
SKIPPED_PARTS = ('/third_party/',)
# The generated C ABI catalogue (tools/abi_event_catalog.py) is E6's one
# exemption: its casts are the catalogue's dispatch, written by a generator.
DYNAMIC_CAST_EXEMPT = {'src/abi/stable/events/abi_event_catalog.hpp'}
BASELINE_DIR = Path('tools/stxc_smells')
CYCLES_FILE = BASELINE_DIR / 'recursion_cycles.txt'
DETECTORS = ('recursion', 'float_equality', 'raw_new', 'implicit_ctor', 'dynamic_cast')
SCOPE_FILE = BASELINE_DIR / 'scope.json'
# What a plain run checks, and whose cycles --import-cycles keeps.
DEFAULT_DETECTORS = DETECTORS
REPOSITORY = 'gui_forms'
OWNERS: tuple[str, ...] = ()


def apply_scope(root: Path) -> None:
    """Reads tools/stxc_smells/scope.json when there is one (see the module text)."""
    global ROOTS, SKIPPED_PARTS, DYNAMIC_CAST_EXEMPT, DEFAULT_DETECTORS, REPOSITORY, OWNERS, OWNER_BEFORE
    path = root / SCOPE_FILE
    if not path.is_file():
        return
    scope = json.loads(path.read_text(encoding='utf-8'))
    ROOTS = tuple(scope.get('roots', ROOTS))
    SKIPPED_PARTS = tuple(scope.get('skipped_parts', SKIPPED_PARTS))
    DYNAMIC_CAST_EXEMPT = set(scope.get('dynamic_cast_exempt', DYNAMIC_CAST_EXEMPT))
    DEFAULT_DETECTORS = tuple(scope.get('detectors', DEFAULT_DETECTORS))
    REPOSITORY = scope.get('repository', REPOSITORY)
    OWNERS = tuple(scope.get('owners', OWNERS))
    OWNER_BEFORE = owner_pattern(OWNERS)


@dataclass(frozen=True)
class Finding:
    detector: str
    path: str
    line: int
    key: str


@dataclass
class Source:
    path: str
    text: str
    shown: str  # stripped: comments, literals and preprocessor lines blanked
    starts: list[int]

    def line_of(self, offset: int) -> int:
        low, high = 0, len(self.starts) - 1
        while low < high:
            middle = (low + high + 1) // 2
            if self.starts[middle] <= offset:
                low = middle
            else:
                high = middle - 1
        return low + 1

    def shown_line(self, line: int) -> str:
        begin = self.starts[line - 1]
        end = self.starts[line] - 1 if line < len(self.starts) else len(self.shown)
        return self.shown[begin:end]


def load(root: Path, relative: str) -> Source:
    text = (root / relative).read_text(encoding='utf-8', errors='replace')
    shown = strip(text)
    starts = [0]
    for index, char in enumerate(shown):
        if char == '\n':
            starts.append(index + 1)
    return Source(relative, text, shown, starts)


def source_files(root: Path) -> list[str]:
    found: list[str] = []
    for top in ROOTS:
        base = root / top
        if not base.is_dir():
            continue
        for path in sorted(base.rglob('*')):
            if path.suffix in SOURCE_SUFFIXES and path.is_file():
                relative = path.relative_to(root).as_posix()
                if not any(part in '/' + relative for part in SKIPPED_PARTS):
                    found.append(relative)
    return found


def keyed(source: Source, detector: str, lines: list[int]) -> list[Finding]:
    """Findings with their keys; the n-th identical line in a file gets ` #n`."""
    seen: dict[str, int] = defaultdict(int)
    out: list[Finding] = []
    for line in lines:
        key = ' '.join(source.shown_line(line).split())
        seen[key] += 1
        if seen[key] > 1:
            key += f' #{seen[key]}'
        out.append(Finding(detector, source.path, line, key))
    return out


def balanced(text: str, index: int, opening: str = '(', closing: str = ')') -> int:
    """The index just past the bracket that closes the one at index."""
    depth = 0
    length = len(text)
    while index < length:
        char = text[index]
        if char == opening:
            depth += 1
        elif char == closing:
            depth -= 1
            if depth == 0:
                return index + 1
        index += 1
    return length


def split_top(text: str, separator: str = ',') -> list[str]:
    parts: list[str] = []
    depth = 0
    current: list[str] = []
    for char in text:
        if char in '(<[{':
            depth += 1
        elif char in ')>]}':
            depth -= 1
        if char == separator and depth == 0:
            parts.append(''.join(current))
            current = []
        else:
            current.append(char)
    parts.append(''.join(current))
    return [part.strip() for part in parts if part.strip()]


# ---------------------------------------------------------------- E6

DYNAMIC_CAST = re.compile(r'\bdynamic_cast\s*<')


def find_dynamic_casts(source: Source) -> list[Finding]:
    if source.path in DYNAMIC_CAST_EXEMPT:
        return []
    lines = [source.line_of(match.start()) for match in DYNAMIC_CAST.finditer(source.shown)]
    return keyed(source, 'dynamic_cast', lines)


# ---------------------------------------------------------------- E3

NEW = re.compile(r'(?<![\w.>:])new\b')
# What a new expression may be handed to straight away: an owner's
# constructor (a smart pointer, or a type named ...Ptr or ...Owner), the
# declaration of a named owner, or an owner's reset.
# A repository's scope may name more owners (stx: Skia's sk_sp).
def owner_pattern(extra: tuple[str, ...]) -> re.Pattern[str]:
    names = ''.join('|\\b' + re.escape(name) + '\\b' for name in extra)
    return re.compile(
        r'(?:\b(?:std::)?(?:unique_ptr|shared_ptr)\b|\b(?:stxlib::)?(?:Unique|Shared)\b|\b\w*(?:Ptr|Owner)\b'
        + names + r')'
        r'\s*(?:<(?:[^<>;]|<(?:[^<>;]|<[^<>;]*>)*>)*>)?\s*(?:const\s+)?(?:\w+\s*)?[({]\s*$'
        r'|\.reset\s*\(\s*$')


OWNER_BEFORE = owner_pattern(())


def statement_before(shown: str, index: int) -> str:
    """The statement's text up to index (from the last `;` or `}`)."""
    window = shown[max(0, index - 400):index]
    cut = max(window.rfind(';'), window.rfind('}'))
    return window[cut + 1:]


def find_raw_new(source: Source) -> list[Finding]:
    lines: list[int] = []
    shown = source.shown
    for match in NEW.finditer(shown):
        before = statement_before(shown, match.start())
        if re.search(r'\boperator\s*$', before):
            continue  # operator new, declared or called by name
        if shown[match.end():].lstrip().startswith('('):
            continue  # placement new (and new (std::nothrow), also placement syntax)
        if OWNER_BEFORE.search(before):
            continue
        lines.append(source.line_of(match.start()))
    return keyed(source, 'raw_new', lines)


# ---------------------------------------------------------------- E5

CLASS_HEAD = re.compile(r'\b(?:class|struct)\s+(?:[A-Z_]+\s+)*(\w+)\s*(?:final\s*)?(?::[^;{()]*)?\{')


TEMPLATE_HEAD = re.compile(r'\btemplate\s*<((?:[^<>;{}]|<(?:[^<>;{}]|<[^<>;{}]*>)*>)*)>\s*$')


def template_parameters(shown: str, head: int) -> tuple[str, ...]:
    """The parameter names of the template head just before a class head, if any."""
    match = TEMPLATE_HEAD.search(shown[max(0, head - 400):head])
    if not match:
        return ()
    names = []
    for item in split_top(match.group(1)):
        found = re.findall(r'[A-Za-z_]\w*', item.split('=', 1)[0])
        if found:
            names.append(found[-1])
    return tuple(names)


def class_bodies(shown: str) -> list[tuple[str, int, int, tuple[str, ...]]]:
    out: list[tuple[str, int, int, tuple[str, ...]]] = []
    for match in CLASS_HEAD.finditer(shown):
        open_index = match.end() - 1
        out.append((match.group(1), open_index + 1, balanced(shown, open_index, '{', '}') - 1,
                    template_parameters(shown, match.start())))
    return out


def depth_one(shown: str, begin: int, end: int) -> list[tuple[int, int]]:
    """Spans of the class body at nesting depth one (member declarations)."""
    spans: list[tuple[int, int]] = []
    depth = 0
    start = begin
    for index in range(begin, end):
        char = shown[index]
        if char == '{':
            if depth == 0:
                spans.append((start, index + 1))
            depth += 1
        elif char == '}':
            depth -= 1
            if depth == 0:
                start = index + 1
    spans.append((start, end))
    return spans


def required_parameters(parameters: list[str]) -> int:
    return sum(1 for item in parameters if '=' not in item and not item.endswith('...') and '...' not in item)


def is_copy_or_move(name: str, parameter: str, own: tuple[str, ...] = ()) -> bool:
    flat = ' '.join(parameter.replace('&', ' & ').split())
    flat = re.sub(r'\s+\w+$', '', flat) if not flat.endswith('&') else flat
    # A constructor template taking another specialisation (an allocator's
    # rebinding constructor) is a converting constructor, never a copy; the
    # class's own specialisation spelt out (Plan<Scalar>&& in a template
    # <class Scalar> class Plan) is its copy or move.
    spelt = r'(?:\s*<\s*' + r'\s*,\s*'.join(re.escape(item) for item in own) + r'\s*>)?' if own else ''
    return bool(re.fullmatch(r'(?:const\s+)?' + re.escape(name) + spelt + r'\s*&(?:\s*&)?(?:\s*\w+)?', flat))


def find_implicit_ctors(source: Source) -> list[Finding]:
    lines: list[int] = []
    shown = source.shown
    for name, begin, end, own in class_bodies(shown):
        constructor = re.compile(r'(?<![\w~:])' + re.escape(name) + r'\s*\(')
        for span_begin, span_end in depth_one(shown, begin, end):
            for match in constructor.finditer(shown, span_begin, span_end):
                head = shown[max(span_begin, match.start() - 200):match.start()]
                statement_head = re.split(r'[;{}]|\b(?:public|private|protected)\s*:', head)[-1]
                if re.search(r'\bexplicit\b', statement_head):
                    continue
                statement_head = re.sub(r'\btemplate\s*<(?:[^<>]|<(?:[^<>]|<[^<>]*>)*>)*>', ' ', statement_head)
                # A constraint between the template head and the name (requires(...) or requires Concept<T>).
                statement_head = re.sub(r'\brequires\s*(?:\((?:[^()]|\((?:[^()]|\([^()]*\))*\))*\)'
                                        r'|[\w:]+(?:\s*<(?:[^<>]|<[^<>]*>)*>)?(?:::\w+)?)', ' ', statement_head)
                if statement_head.strip() and not re.fullmatch(
                        r'(?:\s*(?:constexpr|consteval|inline|'
                        r'\[\[[^\]]*\]\]|[A-Z][A-Z0-9_]*(?:\([^()]*\))?))*\s*', statement_head):
                    continue  # something precedes the name: a return type, so not a constructor
                close = balanced(shown, match.end() - 1)
                parameters = split_top(shown[match.end():close - 1])
                if not parameters or parameters == ['void']:
                    continue
                if required_parameters(parameters) > 1:
                    continue
                if len(parameters) == 1 and is_copy_or_move(name, parameters[0], own):
                    continue
                tail = shown[close:close + 80]
                if re.match(r'\s*(?:noexcept\s*(?:\([^()]*\))?\s*)?=\s*delete\b', tail):
                    continue
                lines.append(source.line_of(match.start()))
    return keyed(source, 'implicit_ctor', sorted(set(lines)))


# ---------------------------------------------------------------- E2

FLOAT_TYPE = re.compile(r'^(?:long\s+)?(?:float|double|(?:stxlib::)?f(?:32|64))$')
FLOAT_LITERAL = re.compile(r'(?<![\w.])(?:\d+\.\d*|\.\d+|\d+(?=[eE][-+]?\d))(?:[eE][-+]?\d+)?[fFlL]?(?![\w.])')
FLOAT_CAST = re.compile(r'\b(?:static_cast\s*<\s*(?:const\s+)?(?:float|double|f32|f64)\s*>|\b(?:float|double)\s*[({])')
ZERO_LITERAL = re.compile(r'^\(?\s*[-+]?(?:0+\.?0*|\.0+)(?:[eE][-+]?\d+)?[fFlLuU]*\s*\)?$')
INFINITY = re.compile(r'\binfinity\s*\(|\bHUGE_VALF?\b|\bINFINITY\b|\bquiet_NaN\b|\bmax\s*\(\s*\)|\blowest\s*\(\s*\)')
EQUALITY = re.compile(r'(?<![=!<>])(==|!=)(?!=)')
# A declaration `Type name` (with an optional pointer or reference) ending at
# an initialiser, a separator or the end of a parameter.
DECLARATION = re.compile(r'(?<![\w:.>])((?:[A-Za-z_]\w*::)*[A-Za-z_]\w*)\s*(?:<(?:[^<>;()]|<[^<>;()]*>)*>)?\s*(?:[*&]{1,2}\s*(?:const\s+)?|\s)\s*'
                         r'([A-Za-z_]\w*)\s*(?=[=;,){\[]|:(?!:))')
NOT_TYPES = {'return', 'delete', 'new', 'throw', 'case', 'goto', 'else', 'do', 'using', 'typedef', 'namespace',
             'struct', 'class', 'enum', 'union', 'public', 'private', 'protected', 'const', 'static',
             'constexpr', 'inline', 'virtual', 'explicit', 'friend', 'operator', 'sizeof', 'co_return', 'and',
             'or', 'not', 'template', 'typename', 'volatile', 'mutable', 'extern', 'override', 'final'}
POINTER_OR_CLASS = re.compile(r'^(?:nullptr|nil|Nil|NULL|[A-Z]\w*(?:::[A-Z]\w*)*(?:<.*>)?)$')
MATH = re.compile(r'^(?:std::)?(?:floor|ceil|round|trunc|abs|fabs|sqrt|min|max|clamp|fmod|nearbyint|rint|lerp)\s*\(')


class FloatNames:
    """What the lexical reader knows of names: per name, how many readable
    declarations give it a floating type and how many give it another."""

    def __init__(self, texts: list[str]) -> None:
        self.floating: dict[str, int] = defaultdict(int)
        self.other: dict[str, int] = defaultdict(int)
        for text in texts:
            for match in DECLARATION.finditer(text):
                kind, name = match.group(1), match.group(2)
                if kind in NOT_TYPES or name in NOT_TYPES:
                    continue
                if FLOAT_TYPE.match(kind):
                    self.floating[name] += 1
                else:
                    self.other[name] += 1

    def is_float(self, name: str) -> bool:
        return self.floating.get(name, 0) > 0 and self.floating[name] >= self.other.get(name, 0)


def operand(shown: str, index: int, step: int) -> str:
    """The operand of the equality at index, read left (step -1) or right (+1) to an
    unmatched bracket or an operator of lower precedence."""
    depth = 0
    position = index
    limit = 240
    while 0 <= position < len(shown) and limit > 0:
        char = shown[position]
        if (char in '([' and step < 0) or (char in ')]' and step > 0):
            if depth == 0:
                break
            depth -= 1
        elif (char in ')]' and step < 0) or (char in '([' and step > 0):
            depth += 1
        elif depth == 0:
            pair = shown[position:position + 2] if step > 0 else shown[position - 1:position + 1]
            if char in ';{},?' or pair in ('&&', '||') or (char in '<>' and pair not in ('->', '<<', '>>')
                                                            and not re.match(r'[\w:]', shown[position - 1] if step > 0 else shown[position + 1])):
                break
        position += step
        limit -= 1
    piece = shown[position + 1:index + 1] if step < 0 else shown[index:position]
    pieces = re.split(r'\breturn\b|(?<![=!<>+\-*/%&|^])=(?!=)', piece)
    return ' '.join(pieces[-1 if step < 0 else 0].split())


def terms(text: str) -> list[str]:
    """The operand split at top-level binary arithmetic."""
    out: list[str] = []
    depth = 0
    current: list[str] = []
    previous = ''
    for char in text:
        if char in '([{<':
            depth += 1
        elif char in ')]}>' and depth > 0:
            depth -= 1
        if depth == 0 and char in '+-*/%' and previous not in ('', '(', '-', '>') and previous.strip():
            out.append(''.join(current))
            current = []
        else:
            current.append(char)
        if not char.isspace():
            previous = char
    out.append(''.join(current))
    return [item.strip(' !~-+*&()') for item in out if item.strip(' !~-+*&()')]


def local_type(scope: str, name: str) -> str | None:
    found = None
    for match in DECLARATION.finditer(scope):
        if match.group(2) == name and match.group(1) not in NOT_TYPES:
            found = match.group(1)
    return found


def term_is_float(term: str, scope: str, names: FloatNames) -> bool:
    if FLOAT_LITERAL.search(term) or FLOAT_CAST.search(term):
        return True
    math = MATH.match(term)
    if math:
        inner = term[math.end():term.rfind(')')] if ')' in term else ''
        return any(term_is_float(part, scope, names) for part in split_top(inner) for part in terms(part))
    if term.endswith(')') or '""' in term or "''" in term:
        return False  # a call: its type is not readable here
    chain = re.split(r'\.|->', re.sub(r'\[[^\]]*\]', '', term))
    last = chain[-1].strip()
    if not re.fullmatch(r'[A-Za-z_]\w*', last):
        return False
    if len(chain) == 1:
        declared = local_type(scope, last)
        if declared is not None:
            return bool(FLOAT_TYPE.match(declared))
    return names.is_float(last)


def is_enumerator(side: str) -> bool:
    # A qualified lower-case name that is not called (Mode::wide, not Index::height(...)).
    return bool(re.search(r'\b[A-Z]\w*::[a-z_]\w*\b(?!\s*[(<])', side)) and not FLOAT_LITERAL.search(side)


def side_is_float(side: str, scope: str, names: FloatNames) -> bool:
    if is_enumerator(side):
        return False
    return any(term_is_float(term, scope, names) for term in terms(side))


CONTROL_HEAD = re.compile(r'\b(?:if|for|while|switch|catch)\s*\((?:[^()]|\((?:[^()]|\([^()]*\))*\))*\)\s*$')


def enclosing_function(shown: str, index: int) -> tuple[str, int]:
    """The head before the innermost function body around index, and the body's start."""
    depth = 0
    position = index
    while position > 0:
        position -= 1
        char = shown[position]
        if char == '}':
            depth += 1
        elif char == '{':
            if depth == 0:
                head = shown[max(0, position - 400):position]
                if re.search(r'\)\s*(?:const\s*)?(?:noexcept\s*(?:\([^()]*\))?\s*)?(?:override\s*|final\s*)*'
                             r'(?:->[^{;]*)?(?::[^{;]*)?$', head) and not CONTROL_HEAD.search(head):
                    return head, position
            else:
                depth -= 1
    return '', 0


def is_change_detection(shown: str, start: int, end: int, left: str, right: str) -> bool:
    """`if (a == b) return;`, `if (a != b) { a = b; ... }`, `changed = a != b` and their kin."""
    before = shown[max(0, start - 300):start]
    if re.search(r'\b(?:changed|same|unchanged|differs?|dirty|moved|resized)\w*\s*=\s*[^;]*$', before):
        return True
    statement_start = before.rfind('if')
    if statement_start < 0:
        return False
    statement_start += max(0, start - 300)
    condition_open = shown.find('(', statement_start)
    if condition_open < 0 or condition_open > start:
        return False
    condition_close = balanced(shown, condition_open)
    if condition_close <= end:
        return False
    after = shown[condition_close:condition_close + 400]
    if re.match(r'\s*\{?\s*return\b', after):
        return True
    if after.lstrip().startswith('{'):
        body = after[:balanced(after, after.find('{'), '{', '}')]
    else:
        body = after[:after.find(';') + 1]
    for name in (left, right):
        if name and re.search(r'(?<![=!<>\w.])' + re.escape(name) + r'\s*=(?!=)', body):
            return True
        if name and re.search(r'\b(?:set_\w+|write|assign)\s*\(', body):
            return True
    return False


def float_equalities(source: Source, names: FloatNames) -> list[tuple[int, str]]:
    """Every floating equality in source with its clearing reason ('' when none)."""
    out: list[tuple[int, str]] = []
    shown = source.shown
    for match in EQUALITY.finditer(shown):
        start, end = match.start(), match.end()
        if re.search(r'\boperator\s*$', shown[max(0, start - 20):start]):
            continue
        left = operand(shown, start - 1, -1)
        right = operand(shown, end, 1)
        head, body = enclosing_function(shown, start)
        scope = head[head.rfind('('):] + shown[body:start] if head else shown[max(0, start - 2000):start]
        if any(POINTER_OR_CLASS.match(side) for side in (left, right)):
            continue  # a pointer test, or a class value's operator== (Point{})
        if any(is_enumerator(side) for side in (left, right)):
            continue  # an enumerator compare: the other side is the enum, whatever its name says elsewhere
        if not (side_is_float(left, scope, names) or side_is_float(right, scope, names)):
            continue
        reason = ''
        if any(ZERO_LITERAL.match(side) for side in (left, right)):
            reason = 'zero'
        elif any(INFINITY.search(side) for side in (left, right)):
            reason = 'infinity'
        elif re.search(r'\boperator\s*(?:==|!=|<=>)\s*\(', head) or \
                re.search(r'\boperator\s*(?:==|!=)\s*\([^;{}]*$', shown[max(0, start - 1500):start]):
            reason = 'value-equality'  # in its body, or in its noexcept(...) expression
        elif is_change_detection(shown, start, end, left, right):
            reason = 'change-detection'
        out.append((source.line_of(start), reason))
    return out


def find_float_equality(source: Source, names: FloatNames) -> list[Finding]:
    return keyed(source, 'float_equality', [line for line, reason in float_equalities(source, names) if not reason])


# ---------------------------------------------------------------- E1

BOUND = re.compile(r'recursion-bound:\s*([A-Za-z_][\w:]*(?:\s*[+*]\s*[A-Za-z_][\w:]*)*)\s*;\s*stack\s+(\d+)\s+bytes per level')


@dataclass(frozen=True)
class Member:
    name: str
    path: str


def read_cycles(root: Path) -> list[list[Member]]:
    cycles: list[list[Member]] = []
    path = root / CYCLES_FILE
    if not path.is_file():
        return cycles
    current: list[Member] = []
    for line in path.read_text(encoding='utf-8').splitlines():
        if line.startswith('#'):
            continue
        if not line.strip():
            if current:
                cycles.append(current)
            current = []
            continue
        name, _, file = line.strip().partition(' @ ')
        current.append(Member(name, file))
    if current:
        cycles.append(current)
    return cycles


def import_cycles(root: Path, analysis: Path) -> int:
    data = json.loads(analysis.read_text(encoding='utf-8'))['recursion']
    groups: list[list[dict[str, str]]] = [[item] for item in data['direct']] + [cycle['members'] for cycle in data['cycles']]
    lines = ['# The call-graph cycles of the audit (~/Developer/work/audit, out/analysis.json, recursion),',
             '# one block per cycle (a one-line block is a function that calls itself), written by',
             f'# `tools/check_stxc_smells.py --import-cycles`. {REPOSITORY} entries only; refresh it from',
             '# each audit re-run (STXC K1). Lines: <qualified name> @ <file at the audit\'s commit>.', '']
    for group in groups:
        members = [m for m in group if m['file'].startswith(REPOSITORY + ':') and
                   m['file'].split(':', 1)[1].split('/', 1)[0] in ROOTS + ('tools',)]
        if len(members) != len(group):
            continue  # another repository's, each checked in its own repository (scope.json)
        for member in members:
            lines.append(f"{member['name']} @ {member['file'].split(':', 1)[1]}")
        lines.append('')
    (root / CYCLES_FILE).write_text('\n'.join(lines), encoding='utf-8')
    print(f'wrote {CYCLES_FILE}: {sum(1 for line in lines[5:] if not line)} cycles')
    return 0


def definition_sites(source: Source, qualified: str) -> list[int]:
    """Offsets of the definitions of qualified in source (lexical)."""
    parts = [p for p in qualified.split('::') if p and not p.startswith('(')]
    name = parts[-1]
    owner = parts[-2] if len(parts) >= 2 else ''
    shown = source.shown
    sites: list[int] = []
    patterns = []
    if owner and owner[0].isupper():
        patterns.append(re.compile(r'\b' + re.escape(owner) + r'\s*::\s*' + re.escape(name) + r'\s*\('))
    patterns.append(re.compile(r'(?<![\w:.>])' + re.escape(name) + r'\s*\('))
    for pattern in patterns:
        for match in pattern.finditer(shown):
            close = balanced(shown, match.end() - 1)
            tail = shown[close:close + 400]
            trailer = re.match(r'(?:\s*(?:const|noexcept(?:\s*\([^()]*\))?|override|final|&|&&|'
                               r'->\s*[\w:<>,\s*&]+?|requires[^{;]*))*\s*(?::[^;{]*?)?\{', tail)
            if not trailer:
                continue
            before = shown[max(0, match.start() - 120):match.start()]
            line_head = before.rsplit('\n', 1)[-1]
            if re.search(r'(?:[=(,!]|\breturn|\bif|\bwhile|\bfor|\bswitch|&&|\|\|)\s*$', line_head):
                continue
            if re.search(r'[.]\s*$|->\s*$', line_head):
                continue
            sites.append(match.start())
        if sites:
            return sites
    return sites


def comment_block_above(source: Source, offset: int) -> str:
    line = source.line_of(offset)
    original = source.text.split('\n')
    block: list[str] = []
    index = line - 2
    # Step over the declaration's own earlier lines (a template head, a return type).
    steps = 0
    while index >= 0 and steps < 3 and original[index].strip() and not original[index].strip().startswith('//') \
            and not original[index].rstrip().endswith((';', '}', '{')):
        index -= 1
        steps += 1
    while index >= 0 and original[index].strip().startswith('//'):
        block.append(original[index])
        index -= 1
    return '\n'.join(reversed(block)) + '\n' + original[line - 1]


def find_recursion(root: Path, sources: dict[str, Source], constants: dict[str, int | None],
                   baseline: dict[tuple[str, str], str],
                   report: list[tuple[str, str, str, int]] | None = None) -> list[Finding]:
    findings: list[Finding] = []
    for cycle in read_cycles(root):
        cycle_key = 'cycle ' + ' > '.join(member.name for member in cycle[:2])
        if (CYCLES_FILE.as_posix(), cycle_key) in baseline:
            findings.append(Finding('recursion', CYCLES_FILE.as_posix(), 0, cycle_key))
            continue
        for member in cycle:
            if member.path not in sources and (root / member.path).is_file():
                sources[member.path] = load(root, member.path)  # a cycle in tools/, outside ROOTS
                for name, value in defined_constants({member.path: sources[member.path]}).items():
                    constants.setdefault(name, value)
            candidates = [member.path] if member.path in sources else []
            candidates += [p for p in sources if p != member.path and p.endswith(Path(member.path).name)]
            located = None
            for path in candidates:
                sites = definition_sites(sources[path], member.name)
                if sites:
                    located = (sources[path], sites)
                    break
            if located is None:
                findings.append(Finding('recursion', member.path, 0, f'gone {member.name}'))
                continue
            source, sites = located
            for site in sites:
                block = comment_block_above(source, site)
                bound = BOUND.search(block)
                names = [n.split('::')[-1] for n in re.split(r'\s*[+*]\s*', bound.group(1))] if bound else []
                unknown = [n for n in names if n not in constants]
                if bound and not unknown:
                    if report is not None:
                        report.append((cycle_key, member.name, bound.group(1), int(bound.group(2))))
                    continue
                problem = 'unbounded' if not bound else f'unknown-limit {" ".join(unknown)}'
                findings.append(Finding('recursion', source.path, source.line_of(site), f'{problem} {member.name}'))
    return findings


CONSTANT = re.compile(r'\b(?:constexpr|const)\b[^;=(){}]*?\b(\w+)\s*(?:=|\{)\s*(\d+)?')


def defined_constants(sources: dict[str, Source]) -> dict[str, int | None]:
    """Every constant the scanned code defines, with its value when it is a plain integer."""
    names: dict[str, int | None] = {}
    for source in sources.values():
        for match in CONSTANT.finditer(source.shown):
            value = int(match.group(2)) if match.group(2) else None
            if names.get(match.group(1)) is None:
                names[match.group(1)] = value
    return names


def recursion_report(rows: list[tuple[str, str, str, int]], constants: dict[str, int | None]) -> None:
    """Per cycle: its limit, the stack one level of it takes, and the worst case."""
    by_cycle: dict[str, list[tuple[str, str, int]]] = defaultdict(list)
    for cycle, member, limit, stack in rows:
        by_cycle[cycle].append((member, limit, stack))
    for cycle, members in sorted(by_cycle.items()):
        limit = members[0][1]
        expression = re.sub(r'[A-Za-z_][\w:]*', lambda m: str(constants.get(m.group(0).split('::')[-1])), limit)
        try:
            levels = eval(expression, {'__builtins__': {}}) if 'None' not in expression else None  # noqa: S307
        except SyntaxError:
            levels = None
        per_level = sum(stack for _, _, stack in members)
        worst = f'{levels * per_level} bytes' if levels is not None else 'unknown'
        print(f'RECURSION {cycle[6:]}: {limit} = {levels} levels x {per_level} bytes = {worst}')


# ---------------------------------------------------------------- baseline and run

def read_baseline(path: Path) -> dict[tuple[str, str], str]:
    entries: dict[tuple[str, str], str] = {}
    if not path.is_file():
        return entries
    for line in path.read_text(encoding='utf-8').splitlines():
        if not line.strip() or line.startswith('#'):
            continue
        first = line.find(' | ')
        last = line.rfind(' | ')
        if first < 0 or last <= first:
            print(f'check_stxc_smells: malformed line in {path}: {line}', file=sys.stderr)
            continue
        entries[(line[:first], line[first + 3:last])] = line[last + 3:].strip()
    return entries


def write_baseline(path: Path, detector: str, findings: list[Finding], old: dict[tuple[str, str], str]) -> None:
    header_lines: list[str] = []
    if path.is_file():
        for line in path.read_text(encoding='utf-8').splitlines():
            if line.startswith('#'):
                header_lines.append(line)
            else:
                break
    if not header_lines:
        header_lines = [f'# STXC smell baseline: {detector} (tools/check_stxc_smells.py).',
                        '# <path> | <key> | <verdict>; a TODO verdict still fails.']
    rows = []
    for finding in sorted(findings, key=lambda f: (f.path, f.line)):
        if detector == 'recursion' and not finding.key.startswith('cycle '):
            continue  # a member needs its annotation, not a verdict
        rows.append(f'{finding.path} | {finding.key} | {old.get((finding.path, finding.key), "TODO")}')
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text('\n'.join(header_lines + sorted(set(rows), key=rows.index)) + '\n', encoding='utf-8')


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description='STXC smell triggers (summary group E).')
    parser.add_argument('--root', default='.')
    parser.add_argument('--only', help='detectors to run (default: all, or scope.json\'s "detectors")')
    parser.add_argument('--write-baseline', action='store_true')
    parser.add_argument('--list', action='store_true', help='print every finding, baselined or not')
    parser.add_argument('--import-cycles', metavar='ANALYSIS_JSON')
    parser.add_argument('--report', action='store_true',
                        help='recursion: print each annotated cycle\'s limit, stack per level and worst case')
    arguments = parser.parse_args(argv)
    root = Path(arguments.root).resolve()
    apply_scope(root)
    if arguments.import_cycles:
        return import_cycles(root, Path(arguments.import_cycles))
    chosen = [name for name in (arguments.only or ','.join(DEFAULT_DETECTORS)).split(',') if name]
    unknown = [name for name in chosen if name not in DETECTORS]
    if unknown:
        print('check_stxc_smells: unknown detector ' + ', '.join(unknown), file=sys.stderr)
        return 2
    sources = {path: load(root, path) for path in source_files(root)}
    status = 0
    for detector in chosen:
        baseline_path = root / BASELINE_DIR / f'{detector}.txt'
        baseline = read_baseline(baseline_path)
        findings: list[Finding] = []
        if detector == 'recursion':
            constants = defined_constants(sources)
            rows: list[tuple[str, str, str, int]] = []
            # find_recursion loads cycle members outside ROOTS into a copy, so the
            # lexical detectors keep to the scanned roots.
            findings = find_recursion(root, dict(sources), constants, baseline, rows)
            if arguments.report:
                recursion_report(rows, constants)
        elif detector == 'float_equality':
            names = FloatNames([source.shown for source in sources.values()])
            for source in sources.values():
                findings.extend(find_float_equality(source, names))
        else:
            finder = {'raw_new': find_raw_new, 'implicit_ctor': find_implicit_ctors,
                      'dynamic_cast': find_dynamic_casts}[detector]
            for source in sources.values():
                findings.extend(finder(source))
        keys = {(f.path, f.key) for f in findings}
        reported = unreviewed = 0
        for finding in findings:
            verdict = baseline.get((finding.path, finding.key))
            if arguments.list:
                print(f'{detector} {finding.path}:{finding.line}: {finding.key} => {verdict or "-"}')
            if verdict is None:
                print(f'SMELL {detector} {finding.path}:{finding.line}: {finding.key}')
                reported += 1
                status = 1
            elif not verdict or verdict == 'TODO':
                print(f'UNREVIEWED {detector} {finding.path}:{finding.line}: {finding.key}')
                unreviewed += 1
                status = 1
        stale = [entry for entry in baseline if entry not in keys]
        if arguments.write_baseline:
            write_baseline(baseline_path, detector, findings, baseline)
            stale = []
        for path, key in stale:
            print(f'STALE {detector} {path} | {key}')
            status = 1
        print(f'SUMMARY {detector}: {len(findings)} smells, {reported} new, {unreviewed} unreviewed, '
              f'{len(stale)} stale')
    return status


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
