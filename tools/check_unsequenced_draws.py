#!/usr/bin/env python3
"""No expression draws twice, unsequenced, from one generator.

The test drivers' generators (corpus::Sequence and its kin) change their
state on every draw. C++ leaves the order in which a call's arguments, or
an operator's operands, are evaluated unspecified: Clang evaluates call
arguments left to right under the Itanium ABI and right to left under the
Microsoft ABI. A call such as `SkMatrix::Translate(pick(sequence),
pick(sequence))` therefore gets its two values swapped on Windows, and a
corpus recorded on Linux differs on Windows for no fault in the code under
test (stx#42: thirteen stx_skia corpora, the cause traced on the NUC and on
raven-win). Clang has no switch that reverses the order to show it, so
this source check is the gate.

A draw is a call that names a generator: a member call on a generator
variable (`sequence.next()`, `sequence.pick(n)`), a call that passes one
as an argument (`random_path(sequence)`), or a call of a drawing function
(DRAWING_FUNCTIONS: free functions that advance state passed by
reference). Generator variables are those declared with a GENERATOR_TYPES
type, parameters included. Two draws in one full expression are reported
when nothing sequences them: they sit in different arguments of one call
(parentheses after a name, or a constructor's), or in one operand chain
joined only by operators without a sequence point (+, -, *, /, %, &, |, ^,
comparisons, indexing). Braced initializer lists, the comma operator, &&,
||, ?:, assignment and the shift operators (C++17) sequence their
operands, and a draw nested inside another draw's arguments runs first.

Usage: check_unsequenced_draws.py [--root DIR] [FILE ...]
Exits 1 and prints file:line for each finding.
"""
from __future__ import annotations
import argparse
from dataclasses import dataclass, field
from pathlib import Path
import re
import sys

GENERATOR_TYPES: tuple[str, ...] = ('Sequence',)
# Free functions that advance integer generator state passed by reference
# (the xorshift steps of the json fuzzer, the fontpack tests and the zlib
# benchmarks).
DRAWING_FUNCTIONS: tuple[str, ...] = ('next_random', 'random_next')
# Where the drivers live; stx_vorbis is left to its own branch.
SCAN_GLOBS: tuple[str, ...] = ('stx_*/tests/**/*.cpp', 'stx_*/tests/**/*.h', 'stx_*/tests/**/*.hpp',
                               'stx_*/fuzz/**/*.cpp', 'stx_*/bench/**/*.cpp')
EXCLUDED_PACKAGES: tuple[str, ...] = ('stx_vorbis',)

TOKEN = re.compile(r'''
    (?P<space>\s+)
  | (?P<identifier>[A-Za-z_]\w*)
  | (?P<number>\.?\d[\w.']*(?:[eEpP][+-]\d+)?\w*)
  | (?P<operator>->\*?|<<=|>>=|<=>|::|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||[-+*/%&|^!=<>]=|[-+*/%&|^~!=<>?:.,;(){}\[\]#])
  | (?P<other>.)
''', re.VERBOSE)
SEQUENCING: frozenset[str] = frozenset({'&&', '||', '?', ':', '=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=',
                                         '<<=', '>>=', '<<', '>>'})
CONTROL: frozenset[str] = frozenset({'if', 'while', 'for', 'switch', 'return', 'else', 'do', 'case', 'default'})
BLOCK_BEFORE: frozenset[str] = frozenset({')', ';', '{', '}', 'else', 'do', 'try', 'const', 'noexcept', 'override',
                                          'final', ':'})
TYPE_HEADS: frozenset[str] = frozenset({'struct', 'class', 'namespace', 'enum', 'union'})


@dataclass
class Token:
    text: str
    kind: str
    line: int


def stripped(source: str) -> str:
    """The source with comments, string and character literals and
    preprocessor lines blanked, line breaks kept."""
    out: list[str] = []
    index = 0
    length = len(source)
    at_line_start = True
    while index < length:
        char = source[index]
        if at_line_start and char == '#':
            while index < length and source[index] != '\n':
                if source[index] == '\\' and index + 1 < length and source[index + 1] == '\n':
                    out.append(' \n')
                    index += 2
                    continue
                out.append(' ')
                index += 1
            continue
        if source.startswith('//', index):
            while index < length and source[index] != '\n':
                out.append(' ')
                index += 1
            continue
        if source.startswith('/*', index):
            end = source.find('*/', index + 2)
            end = length if end < 0 else end + 2
            out.append(''.join('\n' if c == '\n' else ' ' for c in source[index:end]))
            index = end
            continue
        if char == 'R' and source.startswith('R"', index):
            delimiter_end = source.find('(', index + 2)
            delimiter = source[index + 2:delimiter_end]
            end = source.find(')' + delimiter + '"', delimiter_end)
            end = length if end < 0 else end + len(delimiter) + 2
            out.append('0')
            out.append(''.join('\n' if c == '\n' else ' ' for c in source[index + 1:end]))
            index = end
            continue
        if char in '"\'':
            # A digit separator (1'000) is not a character literal.
            if char == "'" and index > 0 and source[index - 1].isalnum():
                out.append(' ')
                index += 1
                continue
            end = index + 1
            while end < length and source[end] != char:
                end += 2 if source[end] == '\\' else 1
            out.append('0')
            out.append(' ' * (min(end, length - 1) - index))
            index = end + 1
            at_line_start = False
            continue
        out.append(char)
        if char == '\n':
            at_line_start = True
        elif not char.isspace():
            at_line_start = False
        index += 1
    return ''.join(out)


def tokens_of(source: str) -> list[Token]:
    result: list[Token] = []
    line = 1
    for match in TOKEN.finditer(stripped(source)):
        kind = match.lastgroup or 'other'
        text = match.group()
        if kind != 'space':
            result.append(Token(text, kind, line))
        line += text.count('\n')
    return result


def generator_variables(tokens: list[Token]) -> set[str]:
    names: set[str] = set()
    for index, token in enumerate(tokens):
        if token.text not in GENERATOR_TYPES:
            continue
        cursor = index + 1
        while cursor < len(tokens) and tokens[cursor].text in ('&', '*', 'const'):
            cursor += 1
        if cursor < len(tokens) and tokens[cursor].kind == 'identifier':
            names.add(tokens[cursor].text)
    return names


def drawing_functions(tokens: list[Token]) -> set[str]:
    """DRAWING_FUNCTIONS and every function with a generator parameter."""
    names: set[str] = set(DRAWING_FUNCTIONS)
    for index in range(len(tokens) - 1):
        if tokens[index].kind != 'identifier' or tokens[index + 1].text != '(':
            continue
        depth = 0
        cursor = index + 1
        has_generator = False
        while cursor < len(tokens):
            text = tokens[cursor].text
            if text == '(':
                depth += 1
            elif text == ')':
                depth -= 1
                if depth == 0:
                    break
            elif text in GENERATOR_TYPES and cursor + 1 < len(tokens) and tokens[cursor + 1].text in ('&', '*'):
                has_generator = True
            cursor += 1
        # A definition: the parameter list is followed by a body.
        follow = cursor + 1
        while follow < len(tokens) and tokens[follow].text in ('const', 'noexcept', 'override'):
            follow += 1
        if has_generator and follow < len(tokens) and tokens[follow].text == '{':
            names.add(tokens[index].text)
    return names


@dataclass
class Group:
    opener: str
    call: bool
    slot: int = 0
    # The header of if, while, for or switch: a full expression of its own.
    control: bool = False


@dataclass
class Draw:
    line: int
    # The enclosing groups at the draw: (group id, slot) pairs, outermost
    # first, ending with the draw's own argument group.
    path: list[tuple[int, int]]
    start: int
    end: int


@dataclass
class Statement:
    tokens: list[Token] = field(default_factory=list)


def is_call_paren(previous: Token | None) -> bool:
    if previous is None:
        return False
    if previous.kind == 'identifier':
        return previous.text not in CONTROL and previous.text not in ('sizeof', 'alignof', 'decltype', 'noexcept')
    return previous.text in (')', ']', '>')


def is_block_brace(tokens: list[Token], index: int, statement_start: int) -> bool:
    previous = tokens[index - 1] if index > 0 else None
    if previous is None or previous.text in BLOCK_BEFORE:
        return True
    # struct X final {, namespace name {, class X : public Y {
    for cursor in range(statement_start, index):
        if tokens[cursor].text in TYPE_HEADS:
            return True
    return False


def findings_in(tokens: list[Token], generators: set[str], functions: set[str]) -> list[int]:
    lines: list[int] = []
    groups: list[Group] = []
    group_ids: list[int] = []
    next_id = 0
    draws: list[Draw] = []
    open_draws: list[tuple[int, Draw]] = []
    statement_start = 0
    # Token positions of sequencing operators, with the path at them.
    sequencers: list[tuple[int, list[tuple[int, int]]]] = []

    def path() -> list[tuple[int, int]]:
        return [(group_ids[level], groups[level].slot) for level in range(len(groups))]

    def finish() -> None:
        lines.extend(unsequenced_pairs(draws, sequencers))
        draws.clear()
        sequencers.clear()

    for index, token in enumerate(tokens):
        text = token.text
        previous = tokens[index - 1] if index > 0 else None
        if text in ('(', '[') or (text == '{' and groups and not is_block_brace(tokens, index, statement_start)) or \
                (text == '{' and not groups and not is_block_brace(tokens, index, statement_start)):
            call = text == '(' and is_call_paren(previous)
            control = text == '(' and previous is not None and previous.text in ('if', 'while', 'for', 'switch')
            groups.append(Group(text, call, 0, control))
            group_ids.append(next_id)
            next_id += 1
            # A draw opens here: name.method( on a generator, or a drawing function.
            if text == '(' and previous is not None and previous.kind == 'identifier':
                member_of = tokens[index - 3] if index >= 3 and tokens[index - 2].text in ('.', '->') else None
                if previous.text in functions or (member_of is not None and member_of.text in generators):
                    open_draws.append((len(groups), Draw(token.line, path(), index, index)))
            continue
        if text == '{':
            # A block: the statement before it ends.
            finish()
            statement_start = index + 1
            continue
        if text in (')', ']', '}') and groups:
            depth = len(groups)
            if open_draws and open_draws[-1][0] == depth:
                draw = open_draws.pop()[1]
                draw.end = index
                draws.append(draw)
            elif text == ')' and groups[-1].call:
                # A call that is handed a generator: name(..., sequence, ...).
                begin = index - 1
                level = 0
                while begin >= 0:
                    if tokens[begin].text in (')', ']', '}'):
                        level += 1
                    elif tokens[begin].text in ('(', '[', '{'):
                        if level == 0:
                            break
                        level -= 1
                    begin -= 1
                handed = False
                level = 0
                for cursor in range(begin + 1, index):
                    inner = tokens[cursor].text
                    if inner in ('(', '[', '{'):
                        level += 1
                    elif inner in (')', ']', '}'):
                        level -= 1
                    elif level == 0 and inner in generators:
                        after = tokens[cursor + 1].text if cursor + 1 < index else ','
                        if after in (',', ')') or cursor + 1 == index:
                            handed = True
                if handed:
                    groups_path = path()
                    draws.append(Draw(tokens[begin].line, groups_path, begin, index))
            closed = groups.pop()
            group_ids.pop()
            if closed.control and not groups:
                finish()
            continue
        if text == '}':
            finish()
            statement_start = index + 1
            continue
        if text == ';' and not groups:
            finish()
            statement_start = index + 1
            continue
        if text == ',' and groups:
            if groups[-1].call or groups[-1].opener == '[':
                groups[-1].slot += 1
            else:
                # The comma operator, or a braced list's separator: sequenced.
                sequencers.append((index, path()))
            continue
        if text == ',' and not groups:
            sequencers.append((index, path()))
            continue
        if text == ';' and groups:
            # A for header's parts are full expressions.
            sequencers.append((index, path()))
            continue
        if text in SEQUENCING:
            sequencers.append((index, path()))
            continue
        if text in CONTROL and text not in ('return',):
            finish()
            continue
    finish()
    return lines


def draw_start(draw: Draw) -> int:
    return draw.start


def unsequenced_pairs(draws: list[Draw], sequencers: list[tuple[int, list[tuple[int, int]]]]) -> list[int]:
    lines: list[int] = []
    ordered = sorted(draws, key=draw_start)
    for first_index in range(len(ordered)):
        for second_index in range(first_index + 1, len(ordered)):
            first = ordered[first_index]
            second = ordered[second_index]
            # Nested: the inner draw is part of the outer one's arguments.
            if second.start < first.end:
                continue
            common = 0
            while common < len(first.path) and common < len(second.path) and \
                    first.path[common][0] == second.path[common][0]:
                common += 1
            first_slot = first.path[common - 1][1] if common > 0 else 0
            second_slot = second.path[common - 1][1] if common > 0 else 0
            if first_slot != second_slot:
                # Different arguments of one call, or indices of one subscript.
                lines.append(second.line)
                continue
            # One operand chain: unsequenced unless a sequencing operator
            # lies between them at the common level.
            level_path = first.path[:common]
            sequenced = False
            for position, at in sequencers:
                if first.end < position < second.start and at == level_path:
                    sequenced = True
                    break
            if not sequenced:
                lines.append(second.line)
    return lines


def check_file(path: Path) -> list[int]:
    tokens = tokens_of(path.read_text(encoding='utf-8', errors='replace'))
    generators = generator_variables(tokens)
    functions = drawing_functions(tokens)
    if not generators and not (functions - set(DRAWING_FUNCTIONS)) and \
            not any(token.text in DRAWING_FUNCTIONS for token in tokens):
        return []
    # A header's drawing functions reach the files that include it.
    return sorted(set(findings_in(tokens, generators, functions | shared_functions)))


shared_functions: set[str] = set()


def scanned_files(root: Path) -> list[Path]:
    files: set[Path] = set()
    for pattern in SCAN_GLOBS:
        for path in root.glob(pattern):
            if path.parts[len(root.parts)] in EXCLUDED_PACKAGES:
                continue
            files.add(path)
    return sorted(files)


def check(root: Path, files: list[Path] | None = None) -> list[str]:
    chosen = files if files else scanned_files(root)
    shared_functions.clear()
    for path in chosen:
        if path.suffix in ('.h', '.hpp'):
            shared_functions.update(drawing_functions(tokens_of(path.read_text(encoding='utf-8', errors='replace'))))
    findings: list[str] = []
    for path in chosen:
        for line in check_file(path):
            shown = path.relative_to(root) if path.is_relative_to(root) else path
            findings.append(f'{shown}:{line}: two unsequenced draws from one generator in one expression')
    return findings


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument('files', nargs='*', type=Path)
    arguments = parser.parse_args(argv)
    findings = check(arguments.root, [path.resolve() for path in arguments.files])
    for finding in findings:
        print(finding)
    if findings:
        print(f'{len(findings)} findings: draw each value into a named local, in order, before the call')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
