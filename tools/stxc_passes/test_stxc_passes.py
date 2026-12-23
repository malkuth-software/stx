#!/usr/bin/env python3
"""Tests of the STXC sweeping passes' driver (stxc_passes.py).

    python3 -B -m unittest discover -s tools/stxc_passes -p test_stxc_passes.py

The tidy and tool passes need a build and LLVM; most of these tests cover
what runs without one: the text rules, the baselines, the scope and zones,
the parsing of clang-tidy's and stxc_rewrite's findings, the fix files'
paths, the include steps of the integer rewrite, the class residue, and
that the repository's own configuration loads and its text passes are
clean; that a pass whose verdicts are required holds none unreviewed, and
that no baseline grew since STXC_SHRINK_BASE (default HEAD). FixtureTests run the fixers on a small tree holding each shape the
first sweep broke (rollup 2) and compile the result; they need LLVM 23
(STXC_LLVM_BIN, or Homebrew's or Debian's llvm-23) and, for the integer
rewrite, a built stxc_rewrite (STXC_REWRITE, or `build-tool`'s), and are
skipped without them or under STXC_FIXTURES=0. CondInitFixtureTests run
stxc_rewrite's cond-init trace over fixtures/cond_init, one file per stage,
and need the same; so do ManagedProfileFixtureTests, which run the
managed-profile check once over the small program in
fixtures/managed_profile. ManagedProfileSelectionTests need nothing.
"""
from __future__ import annotations

import contextlib
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gate_shards  # noqa: E402
import stxc_passes as passes  # noqa: E402

CONFIG_TEXT: str = textwrap.dedent('''\
    format = 1
    root = ".."
    scanned = ["include", "src"]
    excluded = ["src/vendored"]

    [zones]
    host = ["src/host"]
    generated = ["src/generated"]
    c_language = ["*.h"]

    [spelling]
    "int" = "std::int32_t"
    "size" = "std::size_t"

    [[pass]]
    id = "cctype"
    item = "D1"
    kind = "text"
    rules = ["cctype"]
    what = "no cctype"
    exempt = ["generated"]

    [[pass]]
    id = "virtual-default-argument"
    item = "D1"
    kind = "text"
    rules = ["virtual-default-argument"]
    what = "no default on a virtual"
    exempt = ["generated"]

    [[pass]]
    id = "macro"
    item = "D1"
    kind = "text"
    rules = ["macro"]
    what = "no macro"
    exempt = ["host", "generated"]

    [[pass]]
    id = "shadow"
    item = "D1"
    kind = "tidy"
    checks = ["clang-diagnostic-shadow", "clang-diagnostic-shadow-field"]
    warnings = ["-Wshadow-all"]
    what = "no shadowing"
    exempt = ["generated"]

    [[pass]]
    id = "integer-types"
    item = "D2"
    kind = "tool"
    rules = ["integer"]
    fix = true
    what = "fixed width"
    exempt = ["host", "generated", "c_language"]
    ''')


# The fixers' configuration for the alias spellings (STXlib's shape), with
# the zones the rollup-2 failures need.
FIXER_CONFIG_TEXT: str = textwrap.dedent('''\
    format = 1
    root = ".."
    scanned = ["include", "src"]
    excluded = []

    [zones]
    host = ["src/host"]
    generated = ["src/generated"]
    c_language = ["*.h", "*.c", "*.m"]
    objc = ["*.mm", "*.m"]

    [spelling]
    "int" = "i32"
    "unsigned int" = "u32"
    "size" = "usize"
    alias_namespace = "lib"
    alias_header = "lib/types.hpp"

    [[pass]]
    id = "initialised"
    item = "D1"
    kind = "tidy"
    checks = ["cppcoreguidelines-init-variables"]
    fix = true
    what = "initialised"
    exempt = ["generated", "objc"]
    fix_exempt = ["host"]
    [pass.options]
    "cppcoreguidelines-init-variables.MathHeader" = "<cmath>"

    [[pass]]
    id = "implicit-bool"
    item = "D1"
    kind = "tidy"
    checks = ["readability-implicit-bool-conversion"]
    fix = true
    what = "no implicit bool"
    exempt = ["host", "generated", "c_language", "objc"]
    [pass.options]
    "readability-implicit-bool-conversion.AllowIntegerConditions" = false
    "readability-implicit-bool-conversion.AllowPointerConditions" = false

    [[pass]]
    id = "integer-types"
    item = "D2"
    kind = "tool"
    rules = ["integer"]
    fix = true
    what = "fixed width"
    exempt = ["host", "generated", "c_language"]
    ''')


class Tree:
    """A repository in a temporary directory, with its configuration in tools/."""

    def __init__(self, files: dict[str, str], config_text: str = CONFIG_TEXT) -> None:
        self.directory: tempfile.TemporaryDirectory[str] = tempfile.TemporaryDirectory()
        self.root: Path = Path(self.directory.name).resolve()
        (self.root / 'tools').mkdir()
        (self.root / 'tools' / 'passes.toml').write_text(config_text, encoding='utf-8')
        relative: str
        text: str
        for relative, text in files.items():
            path: Path = self.root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(textwrap.dedent(text), encoding='utf-8')
        self.config: passes.Config = passes.load_config(self.root / 'tools' / 'passes.toml')
        self.scope: passes.Scope = passes.Scope(self.config)

    def close(self) -> None:
        self.directory.cleanup()

    def findings(self, identifier: str) -> list[passes.Finding]:
        return passes.text_findings(self.config, self.config.pass_named(identifier), self.scope)


class BlankTests(unittest.TestCase):
    def test_comments_and_literals_blank_and_offsets_stay(self) -> None:
        text: str = 'int a; // isalpha(x)\nconst char* s = "toupper(c)"; /* isdigit(\n */ char c = \'(\';\n'
        blanked: str = passes.blank_source(text)
        self.assertEqual(len(blanked), len(text))
        self.assertEqual(blanked.count('\n'), text.count('\n'))
        self.assertNotIn('isalpha', blanked)
        self.assertNotIn('toupper', blanked)
        self.assertNotIn('isdigit', blanked)
        self.assertIn('int a;', blanked)
        self.assertEqual(blanked.count('('), 0)

    def test_raw_strings_and_digit_separators(self) -> None:
        text: str = 'auto s = R"x(isalpha(")x"; long n = 1\'000\'000; int m = isspace(c);'
        blanked: str = passes.blank_source(text)
        self.assertNotIn('isalpha', blanked)
        self.assertIn('1\'000\'000', blanked)
        self.assertIn('isspace(c)', blanked)


class TextRuleTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tree: Tree = Tree({
            'src/a.cpp': '''\
                #include <cctype>
                #include <cstdio>
                // std::isalpha in a comment is fine
                bool f(char c) { return std::isalpha(static_cast<unsigned char>(c)) != 0; }
                bool g(char c) { return isspace(c) != 0; }
                bool h(const Text& t) { return t.isalpha() && t->toupper() && ::isdigit(1); }
                ''',
            'src/generated/table.cpp': '#include <cctype>\n',
            'src/vendored/v.cpp': '#include <cctype>\n',
            'include/p.hpp': '''\
                #pragma once
                class Painter {
                public:
                    virtual void draw(int image, double opacity = 1.0) = 0;
                    virtual void plain(int image) = 0;
                    virtual ~Painter() = default;
                    virtual bool equal(int a, int b = (1 == 2)) const noexcept;
                    void nonvirtual(int a = 3);
                    virtual void compare(int a, bool flag = a <= 2);
                };
                class Child : public Painter {
                public:
                    void draw(int image, double opacity = 0.5) override;
                    void plain(int image) final;
                    bool equal(int a, int b) const noexcept override;
                    void compare(int a, bool flag) noexcept(true) override;
                };
                ''',
            'src/m.cpp': '''\
                #ifndef M_HPP
                #define M_HPP
                #define WIDTH 4
                #define TWICE(x) ((x) * 2)
                #define FLAG
                #endif
                ''',
            'src/host/h.cpp': '#define NOMINMAX\n',
        })

    def tearDown(self) -> None:
        self.tree.close()

    def test_cctype_finds_includes_and_calls_only(self) -> None:
        found: list[passes.Finding] = self.tree.findings('cctype')
        self.assertEqual([(f.path, f.line, f.rule) for f in found],
                         [('src/a.cpp', 1, 'cctype.include'), ('src/a.cpp', 4, 'cctype.call'),
                          ('src/a.cpp', 5, 'cctype.call')])

    def test_virtual_default_arguments(self) -> None:
        found: list[passes.Finding] = self.tree.findings('virtual-default-argument')
        self.assertEqual([(f.line, f.rule) for f in found],
                         [(4, 'virtual-default-argument.virtual'), (7, 'virtual-default-argument.virtual'),
                          (9, 'virtual-default-argument.virtual'), (13, 'virtual-default-argument.override')])

    def test_macros_skip_guards_and_exempt_zones(self) -> None:
        found: list[passes.Finding] = self.tree.findings('macro')
        self.assertEqual([(f.path, f.line, f.rule) for f in found],
                         [('src/m.cpp', 3, 'macro.object'), ('src/m.cpp', 4, 'macro.function'),
                          ('src/m.cpp', 5, 'macro.flag')])
        self.assertEqual(found[0].text, '#define WIDTH 4')


class ScopeTests(unittest.TestCase):
    def test_zones_globs_and_generated_marks(self) -> None:
        tree: Tree = Tree({
            'src/plain.cpp': 'int a;\n',
            'src/marked.cpp': '// Generated by tools/make_table.py; do not edit.\nint b;\n',
            'src/host/h.cpp': 'int c;\n',
            'src/c_api.h': 'int d;\n',
            'src/vendored/v.cpp': 'int e;\n',
            'other/o.cpp': 'int f;\n',
        })
        try:
            integer: passes.Pass = tree.config.pass_named('integer-types')
            self.assertEqual(tree.scope.files(integer), ['src/plain.cpp'])
            cctype: passes.Pass = tree.config.pass_named('cctype')
            self.assertEqual(tree.scope.files(cctype), ['src/c_api.h', 'src/host/h.cpp', 'src/plain.cpp'])
        finally:
            tree.close()

    def test_fix_exempt_zones_are_gated_but_not_fixed(self) -> None:
        tree: Tree = Tree({'src/plain.cpp': 'int a;\n', 'src/host/signals.cpp': 'int b;\n',
                           'src/host_mac/view.mm': 'int c;\n'}, FIXER_CONFIG_TEXT)
        try:
            initialised: passes.Pass = tree.config.pass_named('initialised')
            self.assertEqual(initialised.fix_exempt, ('host',))
            self.assertEqual(tree.scope.files(initialised), ['src/host/signals.cpp', 'src/plain.cpp'])
            self.assertEqual(tree.scope.files(initialised.fixer()), ['src/plain.cpp'])
            implicit: passes.Pass = tree.config.pass_named('implicit-bool')
            self.assertEqual(tree.scope.files(implicit.fixer()), ['src/plain.cpp'])
        finally:
            tree.close()

    def test_alias_namespace_needs_its_header(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path: Path = Path(directory) / 'passes.toml'
            path.write_text(FIXER_CONFIG_TEXT.replace('alias_header = "lib/types.hpp"\n', ''), encoding='utf-8')
            with self.assertRaises(passes.PassError):
                passes.load_config(path)

    def test_unknown_zone_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path: Path = Path(directory) / 'passes.toml'
            path.write_text(CONFIG_TEXT.replace('exempt = ["host", "generated"]', 'exempt = ["nowhere"]'),
                            encoding='utf-8')
            with self.assertRaises(passes.PassError):
                passes.load_config(path)


def finding(path: str, rule: str, text: str, line: int = 1) -> passes.Finding:
    return passes.Finding(identifier='p', path=path, line=line, column=1, rule=rule, message='m', text=text)


class BaselineTests(unittest.TestCase):
    def test_new_and_stale_and_counts(self) -> None:
        baseline: passes.Baseline = passes.Baseline(state=passes.RECORDED, entries=[
            ('a.cpp', 'r', 'x = 1;', 'sound'), ('a.cpp', 'r', 'x = 1;', 'sound'), ('b.cpp', 'r', 'gone();', 'ok')])
        verdict: passes.Verdict = passes.compare(
            [finding('a.cpp', 'r', 'x = 1;', 3), finding('a.cpp', 'r', 'x = 1;', 9),
             finding('a.cpp', 'r', 'x = 1;', 12), finding('c.cpp', 'r', 'y;')], baseline, None)
        self.assertEqual([(f.path, f.line) for f in verdict.new], [('a.cpp', 12), ('c.cpp', 1)])
        self.assertEqual(verdict.stale, [('b.cpp', 'r', 'gone();', 'ok')])

    def test_stale_limited_to_files_read(self) -> None:
        baseline: passes.Baseline = passes.Baseline(state=passes.RECORDED, entries=[('b.cpp', 'r', 'z;', 'ok')])
        self.assertEqual(passes.compare([], baseline, {'a.cpp'}).stale, [])
        self.assertEqual(len(passes.compare([], baseline, {'b.cpp'}).stale), 1)

    def test_record_keeps_verdicts_and_only_shrinks(self) -> None:
        pending: passes.Baseline = passes.Baseline(state=passes.PENDING, entries=[])
        first: passes.Baseline = passes.recorded([finding('a.cpp', 'r', 'x;'), finding('b.cpp', 'r', 'y;')], pending)
        self.assertEqual(first.state, passes.RECORDED)
        self.assertTrue(all(entry[3].startswith(passes.UNREVIEWED) for entry in first.entries))
        reviewed: passes.Baseline = passes.Baseline(state=passes.RECORDED, entries=[
            ('a.cpp', 'r', 'x;', 'sound: checked'), ('b.cpp', 'r', 'y;', 'sound: too')])
        shrunk: passes.Baseline = passes.recorded([finding('a.cpp', 'r', 'x;')], reviewed)
        self.assertEqual(shrunk.entries, [('a.cpp', 'r', 'x;', 'sound: checked')])
        with self.assertRaises(passes.PassError):
            passes.recorded([finding('a.cpp', 'r', 'x;'), finding('c.cpp', 'r', 'new;')], reviewed)

    def test_file_round_trip(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            path: Path = Path(directory) / 'p.txt'
            chosen: passes.Pass = passes.Pass(identifier='p', item='D1', kind='text', what='w', rules=(),
                                              checks=(), warnings=(), options={}, fix=False, fix_checks=(),
                                              exempt=())
            passes.write_baseline(path, chosen, passes.Baseline(state=passes.RECORDED,
                                                                entries=[('a.cpp', 'r', 'x;', 'ok')]))
            read: passes.Baseline = passes.read_baseline(path)
            self.assertEqual(read.state, passes.RECORDED)
            self.assertEqual(read.entries, [('a.cpp', 'r', 'x;', 'ok')])
            self.assertEqual(passes.read_baseline(Path(directory) / 'missing.txt').state, passes.PENDING)


class ParseTests(unittest.TestCase):
    def test_tidy_and_tool_lines_map_to_passes(self) -> None:
        tree: Tree = Tree({'src/a.cpp': 'int main() {\n    int value = 0;\n}\n', 'src/host/h.cpp': 'int x;\n'})
        try:
            shadow: passes.Pass = tree.config.pass_named('shadow')
            integer: passes.Pass = tree.config.pass_named('integer-types')
            by_check: dict[str, passes.Pass] = {'clang-diagnostic-shadow': shadow, 'stxc-integer': integer,
                                                'stxc-integer-*': integer}
            root: Path = tree.root
            output: str = '\n'.join([
                f'{root}/src/a.cpp:2:9: warning: declaration shadows a local variable [clang-diagnostic-shadow]',
                f'{root}/src/a.cpp:2:5: warning: a basic integer type [stxc-integer]',
                f'{root}/src/a.cpp:2:5: warning: a count-down loop counter [stxc-integer-count-down]',
                f'{root}/src/host/h.cpp:1:1: warning: a basic integer type [stxc-integer]',
                f'{root}/src/a.cpp:1:1: warning: unused [-Wunused-variable]',
                '/usr/include/x.h:1:1: warning: elsewhere [clang-diagnostic-shadow]',
            ])
            found, broken = passes.parse_findings(output, tree.scope, by_check, {},
                                                  {'shadow': shadow, 'integer-types': integer})
            self.assertEqual(broken, [])
            self.assertEqual([(f.identifier, f.rule, f.text) for f in found],
                             [('shadow', 'clang-diagnostic-shadow', 'int value = 0;'),
                              ('integer-types', 'stxc-integer', 'int value = 0;'),
                              ('integer-types', 'stxc-integer-count-down', 'int value = 0;')])
            _, broken = passes.parse_findings(f'{root}/src/a.cpp:1:1: error: no type [clang-diagnostic-error]',
                                              tree.scope, by_check, {}, {'shadow': shadow})
            self.assertEqual(len(broken), 1)
        finally:
            tree.close()


class IncludeTests(unittest.TestCase):
    def test_ensure_include_orders_and_is_idempotent(self) -> None:
        text: str = '#pragma once\n\n#include "a.hpp"\n\n#include <array>\n#include <vector>\n\nint x;\n'
        once: str = passes.ensure_include(text, 'cstdint')
        self.assertEqual(once, '#pragma once\n\n#include "a.hpp"\n\n#include <array>\n#include <cstdint>\n'
                               '#include <vector>\n\nint x;\n')
        self.assertEqual(passes.ensure_include(once, 'cstdint'), once)
        self.assertEqual(passes.ensure_include('#include <zlib>\n', 'cstddef'), '#include <cstddef>\n#include <zlib>\n')
        self.assertEqual(passes.ensure_include('#pragma once\nint x;\n', 'cstdint'),
                         '#pragma once\n\n#include <cstdint>\nint x;\n')


    def test_quoted_include_joins_its_directory_or_follows_pragma_once(self) -> None:
        header: str = '#pragma once\n\n// Preconditions.\n\nnamespace lib::detail {\nvoid f(i32 line);\n}\n'
        once: str = passes.ensure_include(header, 'lib/types.hpp', quoted=True)
        self.assertEqual(once, '#pragma once\n\n#include "lib/types.hpp"\n\n// Preconditions.\n\n'
                               'namespace lib::detail {\nvoid f(i32 line);\n}\n')
        self.assertEqual(passes.ensure_include(once, 'lib/types.hpp', quoted=True), once)
        grouped: str = '#include "other/a.hpp"\n#include "lib/require.hpp"\n#include "lib/view.hpp"\n\n#include <new>\n'
        self.assertEqual(passes.ensure_include(grouped, 'lib/types.hpp', quoted=True),
                         '#include "other/a.hpp"\n#include "lib/require.hpp"\n#include "lib/types.hpp"\n'
                         '#include "lib/view.hpp"\n\n#include <new>\n')
        self.assertEqual(passes.ensure_include('#include <new>\nint x;\n', 'lib/types.hpp', quoted=True),
                         '#include "lib/types.hpp"\n\n#include <new>\nint x;\n')


class AliasIncludeTests(unittest.TestCase):
    def test_changed_files_naming_an_alias_include_its_header(self) -> None:
        tree: Tree = Tree({
            'include/lib/types.hpp': '#pragma once\nnamespace lib {\nusing i32 = int;\n}\n',
            # The rewrite wrote i32 where only another unit's includes declared it (require.hpp, rollup 2).
            'include/lib/require.hpp': '#pragma once\n\nnamespace lib::detail {\n'
                                       'void failed(const char* file, i32 line) noexcept;\n}\n',
            'src/count.cpp': '#include "lib/require.hpp"\n\nnamespace lib {\nusize count();\n}\n',
            'src/fragment.inc': 'i32 table[2];\n',
            'src/untouched.cpp': 'namespace lib {\ni32 value();\n}\n',
            'src/host/h.cpp': 'namespace lib {\ni32 host();\n}\n',
            'src/words.cpp': '// i32 in a comment\nint words();\n',
        }, FIXER_CONFIG_TEXT)
        try:
            integer: passes.Pass = tree.config.pass_named('integer-types')
            changed: set[Path] = {tree.root / name for name in ('include/lib/types.hpp', 'include/lib/require.hpp',
                                                                 'src/count.cpp', 'src/fragment.inc', 'src/host/h.cpp',
                                                                 'src/words.cpp')}
            updated: list[str] = passes.add_alias_includes(tree.config, tree.scope, integer, changed)
            self.assertEqual(updated, ['include/lib/require.hpp', 'src/count.cpp'])
            self.assertIn('#include "lib/types.hpp"\n', (tree.root / 'include/lib/require.hpp').read_text())
            self.assertEqual((tree.root / 'src/count.cpp').read_text(),
                             '#include "lib/require.hpp"\n#include "lib/types.hpp"\n\nnamespace lib {\nusize count();\n}\n')
            self.assertNotIn('#include', (tree.root / 'src/untouched.cpp').read_text())
            # Idempotent: a second run changes nothing.
            self.assertEqual(passes.add_alias_includes(tree.config, tree.scope, integer, changed), [])
        finally:
            tree.close()


def fix_file(main: str, path: str, offset: int, text: str, quote: str = "'") -> str:
    """A clang-tidy export-fixes file holding one insertion."""
    lines: list[str] = [
        '---',
        f'MainSourceFile:  {quote}{main}{quote}',
        'Diagnostics:',
        '  - DiagnosticName:  readability-implicit-bool-conversion',
        '    DiagnosticMessage:',
        "      Message:         'implicit conversion ''Window *'' -> ''bool'''",
        f'      FilePath:        {quote}{path}{quote}',
        f'      FileOffset:      {offset}',
        '      Replacements:',
        f'        - FilePath:        {quote}{path}{quote}',
        f'          Offset:          {offset}',
        '          Length:          0',
        f"          ReplacementText: '{text}'",
        '    Level:           Warning',
        "    BuildDirectory:  '/build'",
        '...',
    ]
    return '\n'.join(lines) + '\n'


class FixFileTests(unittest.TestCase):
    def test_two_spellings_of_one_header_become_one(self) -> None:
        # accelerator_attachment.hpp, rollup 2: reached as accelerator/x.hpp
        # and as lifecycle/../accelerator/x.hpp, its fix was applied twice.
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory).resolve()
            header: Path = root / 'src' / 'accelerator' / 'attachment.hpp'
            header.parent.mkdir(parents=True)
            (root / 'src' / 'lifecycle').mkdir()
            header.write_text('if (connected_ && window_) {}\n', encoding='utf-8')
            fixes: Path = root / 'fixes'
            fixes.mkdir()
            (fixes / '0.yaml').write_text(fix_file(f'{root}/src/accelerator/token.cpp', str(header), 24,
                                                   ' != nullptr'), encoding='utf-8')
            (fixes / '1.yaml').write_text(fix_file(f'{root}/src/lifecycle/lifecycle.cpp',
                                                   f'{root}/src/lifecycle/../accelerator/attachment.hpp', 24,
                                                   ' != nullptr', quote=''), encoding='utf-8')
            changed: set[Path] = passes.normalise_fix_files(fixes)
            self.assertEqual(changed, {header})
            first: str = (fixes / '0.yaml').read_text(encoding='utf-8')
            second: str = (fixes / '1.yaml').read_text(encoding='utf-8')
            replacement: str = f"- FilePath:        '{header}'"
            self.assertIn(replacement, first)
            self.assertIn(replacement, second)
            self.assertNotIn('/../', second)
            self.assertIn("Message:         'implicit conversion ''Window *'' -> ''bool'''", second)
            # Idempotent.
            self.assertEqual(passes.normalise_fix_files(fixes), {header})
            self.assertEqual((fixes / '1.yaml').read_text(encoding='utf-8'), second)

    def test_fixes_in_third_party_files_are_dropped(self) -> None:
        # stx_vorbis/third_party/bfft, rollup 2: the header filter let
        # implicit-bool, c-style-cast and one-declarator rewrite the pinned
        # BODFT copy, and stx's provenance check refused it at configure.
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory).resolve()
            vendored: Path = root / 'stx_vorbis' / 'third_party' / 'bfft' / 'src' / 'detail' / 'bodft_kernel.hpp'
            own: Path = root / 'stx_vorbis' / 'src' / 'codec.hpp'
            vendored.parent.mkdir(parents=True)
            own.parent.mkdir(parents=True)
            vendored.write_text('if (p) {}\n', encoding='utf-8')
            own.write_text('if (q) {}\n', encoding='utf-8')
            fixes: Path = root / 'fixes'
            fixes.mkdir()
            unit: str = f'{root}/stx_vorbis/src/codec.cpp'
            (fixes / '0.yaml').write_text(fix_file(unit, str(vendored), 5, ' != nullptr'), encoding='utf-8')
            (fixes / '1.yaml').write_text(fix_file(unit, str(own), 5, ' != nullptr'), encoding='utf-8')
            # One diagnostic with a vendored replacement whose text runs over
            # lines, between two of the repository's own. Its path is
            # double-quoted as LLVM's YAML writer quotes it, with each
            # backslash escaped (a Windows path's separators).
            quoted: str = str(vendored).replace('\\', '\\\\').replace('"', '\\"')
            mixed: list[str] = [
                '---',
                f"MainSourceFile:  '{unit}'",
                'Diagnostics:',
                '  - DiagnosticName:  readability-one-declarator',
                '    DiagnosticMessage:',
                "      Message:         'split'",
                f"      FilePath:        '{own}'",
                '      FileOffset:      1',
                '      Replacements:',
                f"        - FilePath:        '{own}'",
                '          Offset:          1',
                '          Length:          0',
                "          ReplacementText: 'a'",
                f'        - FilePath:        "{quoted}"',
                '          Offset:          2',
                '          Length:          0',
                "          ReplacementText: 'int it''s;",
                '',
                "int b;'",
                f"        - FilePath:        '{own}'",
                '          Offset:          3',
                '          Length:          0',
                "          ReplacementText: 'c'",
                '    Level:           Warning',
                "    BuildDirectory:  '/build'",
                '...',
            ]
            (fixes / '2.yaml').write_text('\n'.join(mixed) + '\n', encoding='utf-8')
            kept: str = (fixes / '1.yaml').read_text(encoding='utf-8')
            self.assertEqual(passes.drop_exempt_fixes(fixes, lambda path: passes.vendored(path, root)), 2)
            first: str = (fixes / '0.yaml').read_text(encoding='utf-8')
            self.assertNotIn('- FilePath:', first)
            self.assertIn('      Replacements:    []\n', first)
            # The repository's own header keeps its fix, byte for byte.
            self.assertEqual((fixes / '1.yaml').read_text(encoding='utf-8'), kept)
            third: str = (fixes / '2.yaml').read_text(encoding='utf-8')
            self.assertNotIn('third_party', third.split('Replacements:')[1])
            self.assertNotIn('int b;', third)
            self.assertEqual(third.count(f"- FilePath:        '{own}'"), 2)
            self.assertIn("ReplacementText: 'c'\n    Level:", third)
            self.assertEqual(passes.normalise_fix_files(fixes), {own})
            # Idempotent.
            self.assertEqual(passes.drop_exempt_fixes(fixes, lambda path: passes.vendored(path, root)), 0)

    def test_third_party_is_judged_below_the_root(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory).resolve() / 'third_party' / 'checkout'
            root.mkdir(parents=True)
            self.assertFalse(passes.vendored(str(root / 'src' / 'a.hpp'), root))
            self.assertTrue(passes.vendored(str(root / 'src' / 'third_party' / 'a.hpp'), root))
            self.assertFalse(passes.vendored(str(root / 'src' / 'third_party_notes' / 'a.hpp'), root))

    def test_yaml_scalars(self) -> None:
        self.assertEqual(passes.yaml_scalar("'/a/it''s.hpp'"), "/a/it's.hpp")
        self.assertEqual(passes.yaml_scalar('"/a/b\\\\c.hpp"'), '/a/b\\c.hpp')
        self.assertEqual(passes.yaml_scalar('/a/b.hpp'), '/a/b.hpp')


class TidyCommandTests(unittest.TestCase):
    def test_third_party_headers_are_left_out(self) -> None:
        tree: Tree = Tree({'src/a.cpp': 'void a();\n'})
        try:
            command: list[str] = passes.tidy_command('clang-tidy', Path('/build'), [tree.config.pass_named('shadow')],
                                                     tree.scope, None, fixing=True)
            filters: list[str] = [argument.split('=', 1)[1] for argument in command
                                  if argument.startswith('--exclude-header-filter=')]
            self.assertEqual(len(filters), 1, command)
            root: str = re.escape(str(tree.config.root))
            self.assertIn(root + '/(.*/)?third_party/', filters[0].split('|'))
            self.assertIsNotNone(re.search(filters[0], f'{tree.root}/src/codec/third_party/bfft/k.hpp'))
            self.assertIsNotNone(re.search(filters[0], f'{tree.root}/third_party/k.hpp'))
            self.assertIsNone(re.search(filters[0], f'{tree.root}/src/codec/k.hpp'))
            self.assertIsNone(re.search(filters[0], f'{tree.root}/src/third_party_notes/k.hpp'))
        finally:
            tree.close()


# The fixture tree's headers, each reached by an #include from a unit the
# fixers run on, and the alias header.
EXEMPT_HEADER_FILES: dict[str, str] = {
    'include/lib/types.hpp': '#pragma once\nnamespace lib {\nusing i32 = int;\n}\n',
    'include/lib/require.hpp': '#pragma once\nnamespace lib::detail {\nvoid failed(int line) noexcept;\n}\n',
    'src/host/signals.hpp': '#pragma once\nint blocked_count();\n',
    'src/host_mac/shapes.mm': 'int shapes_count() { int count; count = 0; return count; }\n',
    'src/core/plain.hpp': '#pragma once\ninline int plain() { int value; value = 0; return value; }\n',
    'src/core/unit.cpp': '#include "plain.hpp"\n#include "../host/signals.hpp"\n#include "../host_mac/shapes.mm"\n',
}


class ExemptHeaderTests(unittest.TestCase):
    """Every exemption holds for a header reached through an #include, not
    only for the units: the alias header the integer rewrite once made name
    itself (`using i32 = i32;`, rollup 2), the host zone and Objective-C."""

    def setUp(self) -> None:
        self.tree: Tree = Tree(EXEMPT_HEADER_FILES, FIXER_CONFIG_TEXT)
        self.root: Path = self.tree.root

    def tearDown(self) -> None:
        self.tree.close()

    def fix_files(self, targets: list[str]) -> Path:
        fixes: Path = self.root / 'fixes'
        fixes.mkdir()
        index: int
        target: str
        for index, target in enumerate(targets):
            (fixes / f'{index}.yaml').write_text(fix_file(f'{self.root}/src/core/unit.cpp', str(self.root / target),
                                                          0, 'x'), encoding='utf-8')
        return fixes

    def test_alias_header_is_exempt_from_the_integer_rewrite_only(self) -> None:
        integer: passes.Pass = self.tree.config.pass_named('integer-types')
        initialised: passes.Pass = self.tree.config.pass_named('initialised')
        self.assertTrue(self.tree.scope.exempt('include/lib/types.hpp', integer))
        self.assertFalse(self.tree.scope.exempt('include/lib/require.hpp', integer))
        self.assertFalse(self.tree.scope.exempt('include/lib/types.hpp', initialised))
        self.assertNotIn('include/lib/types.hpp', self.tree.scope.files(integer))
        self.assertEqual(passes.alias_header_files(self.tree.scope), ['include/lib/types.hpp'])

    def test_alias_header_is_in_the_exclude_filter_and_the_scope_file(self) -> None:
        integer: passes.Pass = self.tree.config.pass_named('integer-types')
        filters: list[str] = passes.exempt_patterns(self.tree.scope, [integer.fixer()])
        joined: str = '|'.join(filters)
        self.assertIsNotNone(re.search(joined, f'{self.root}/include/lib/types.hpp'))
        self.assertIsNone(re.search(joined, f'{self.root}/include/lib/require.hpp'))
        # Not for a pass that does not rewrite integers.
        initialised: passes.Pass = self.tree.config.pass_named('initialised')
        self.assertIsNone(re.search('|'.join(passes.exempt_patterns(self.tree.scope, [initialised.fixer()])),
                                    f'{self.root}/include/lib/types.hpp'))
        with tempfile.TemporaryDirectory() as directory:
            scope_file: Path = passes.write_paths_file(self.tree.scope, [integer.fixer()], Path(directory))
            lines: list[str] = scope_file.read_text(encoding='utf-8').splitlines()
        self.assertIn('exempt include/lib/types.hpp', lines)
        self.assertIn('exempt src/host', lines)
        self.assertNotIn('exempt include/lib/require.hpp', lines)

    def test_fix_aimed_at_the_alias_header_is_dropped(self) -> None:
        integer: passes.Pass = self.tree.config.pass_named('integer-types').fixer()
        fixes: Path = self.fix_files(['include/lib/types.hpp', 'include/lib/require.hpp'])
        kept: str = (fixes / '1.yaml').read_text(encoding='utf-8')
        self.assertEqual(passes.drop_exempt_fixes(fixes, lambda path: not passes.fixable(self.tree.scope, integer,
                                                                                          path)), 1)
        self.assertNotIn('- FilePath:', (fixes / '0.yaml').read_text(encoding='utf-8'))
        self.assertEqual((fixes / '1.yaml').read_text(encoding='utf-8'), kept)

    def test_host_and_objc_files_reached_by_include_are_dropped(self) -> None:
        # initialised: host is fix_exempt, objc exempt; the filters judge a
        # header the way they judge a unit.
        initialised: passes.Pass = self.tree.config.pass_named('initialised').fixer()
        self.assertTrue(self.tree.scope.exempt('src/host/signals.hpp', initialised))
        self.assertTrue(self.tree.scope.exempt('src/host_mac/shapes.mm', initialised))
        joined: str = '|'.join(passes.exempt_patterns(self.tree.scope, [initialised]))
        self.assertIsNotNone(re.search(joined, f'{self.root}/src/host/signals.hpp'))
        self.assertIsNotNone(re.search(joined, f'{self.root}/src/host_mac/shapes.mm'))
        self.assertIsNone(re.search(joined, f'{self.root}/src/core/plain.hpp'))
        fixes: Path = self.fix_files(['src/host/signals.hpp', 'src/host_mac/shapes.mm', 'src/core/plain.hpp',
                                      'src/core/../host/signals.hpp'])
        kept: str = (fixes / '2.yaml').read_text(encoding='utf-8')
        self.assertEqual(passes.drop_exempt_fixes(
            fixes, lambda path: not passes.fixable(self.tree.scope, initialised, path)), 3)
        self.assertEqual((fixes / '2.yaml').read_text(encoding='utf-8'), kept)
        # The gate reads the host zone; only the fixer leaves it alone.
        gated: passes.Pass = self.tree.config.pass_named('initialised')
        self.assertTrue(passes.fixable(self.tree.scope, gated, str(self.root / 'src/host/signals.hpp')))
        self.assertFalse(passes.fixable(self.tree.scope, gated, str(self.root / 'src/host_mac/shapes.mm')))

    def test_files_outside_the_repository_or_vendored_are_not_fixable(self) -> None:
        integer: passes.Pass = self.tree.config.pass_named('integer-types').fixer()
        self.assertFalse(passes.fixable(self.tree.scope, integer, '/usr/include/stdio.h'))
        self.assertFalse(passes.fixable(self.tree.scope, integer, str(self.root / 'src/third_party/k.hpp')))
        self.assertTrue(passes.fixable(self.tree.scope, integer, str(self.root / 'src/core/plain.hpp')))


class ResidueTests(unittest.TestCase):
    def test_namesakes_in_other_namespaces_are_not_listed(self) -> None:
        tree: Tree = Tree({
            'include/markdown.hpp': 'namespace lib::markdown {\nstruct Document final {\npublic:\n    int a;\n};\n}\n',
            # STXlib's syntax::Document and xml::Document: other classes.
            'include/syntax.hpp': 'namespace lib::syntax {\nnamespace detail {\nstruct State;\n}\n'
                                  'class Document final {\n    int b;\n};\n} // namespace lib::syntax\n',
            'include/kinds.hpp': 'namespace lib::markdown {\nenum class Document { one };\n}\n',
            # A declaration of the converted class in a file no unit compiled.
            'src/host/other.cpp': 'namespace lib {\nnamespace markdown {\nclass Document;\n}\n}\n',
            'src/friend.cpp': 'namespace lib::markdown {\nclass Reader {\n    friend class Document;\n};\n}\n',
            'src/global.cpp': 'class Document;\n',
        })
        try:
            residue: list[str] = passes.forward_declaration_residue(tree.config, tree.scope,
                                                                    ['lib::markdown::Document'])
            self.assertEqual(residue, ['src/friend.cpp:3: class Document', 'src/global.cpp:1: class Document',
                                       'src/host/other.cpp:3: class Document'])
        finally:
            tree.close()


class RepositoryTests(unittest.TestCase):
    def test_configuration_loads_and_every_pass_has_a_baseline(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        self.assertTrue(config.passes)
        chosen: passes.Pass
        for chosen in config.passes:
            self.assertTrue(config.baseline_path(chosen.identifier).is_file(), chosen.identifier)
            passes.read_baseline(config.baseline_path(chosen.identifier))

    def test_objective_c_is_left_to_hand_fixes(self) -> None:
        # clang-tidy's init-variables and implicit-bool fix-its broke every
        # Objective-C++ unit they touched (rollup 2); see passes.toml, zone objc.
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        scope: passes.Scope = passes.Scope(config)
        source: str = config.scanned[0] + '/objc_probe.mm'
        for chosen in config.passes:
            if chosen.identifier in ('initialised', 'implicit-bool'):
                self.assertTrue(scope.exempt(source, chosen.fixer()), chosen.identifier)

    def test_text_passes_are_clean(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        scope: passes.Scope = passes.Scope(config)
        for chosen in config.passes:
            if chosen.kind != 'text':
                continue
            baseline: passes.Baseline = passes.read_baseline(config.baseline_path(chosen.identifier))
            verdict: passes.Verdict = passes.compare(passes.text_findings(config, chosen, scope), baseline, None)
            self.assertFalse(verdict.pending, chosen.identifier)
            self.assertEqual([(f.path, f.line) for f in verdict.new], [], chosen.identifier)
            self.assertEqual(verdict.stale, [], chosen.identifier)

    def test_required_verdicts_are_given(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        for chosen in config.passes:
            if chosen.verdicts_required:
                baseline: passes.Baseline = passes.read_baseline(config.baseline_path(chosen.identifier))
                self.assertEqual(passes.unreviewed_entries(baseline), [], chosen.identifier)

    def test_baselines_only_shrink(self) -> None:
        # Against STXC_SHRINK_BASE (CI: the merge base; default HEAD, which
        # checks the working tree's edits).
        if not shutil.which('git'):
            self.skipTest('needs git')
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        base: str = os.environ.get('STXC_SHRINK_BASE', 'HEAD')
        for chosen in config.passes:
            grown: list[tuple[str, str, str, str]] = passes.grown_entries(
                passes.baseline_at(config, chosen.identifier, base),
                passes.read_baseline(config.baseline_path(chosen.identifier)))
            self.assertEqual(grown, [], chosen.identifier)

COND_INIT_PASS_TEXT: str = textwrap.dedent('''\

    [[pass]]
    id = "cond-init"
    item = "I2"
    kind = "tool"
    rules = ["cond-init"]
    verdicts = "required"
    gate = "after-review"
    what = "every path reaching a read establishes its write"
    exempt = ["generated"]
    ''')


class VerdictsRequiredTests(unittest.TestCase):
    """A pass whose verdicts are required fails while an entry has none."""

    def setUp(self) -> None:
        self.tree: Tree = Tree({}, CONFIG_TEXT + COND_INIT_PASS_TEXT)
        self.chosen: passes.Pass = self.tree.config.pass_named('cond-init')

    def tearDown(self) -> None:
        self.tree.close()

    def verdict_status(self, verdict: str) -> int:
        passes.write_baseline(self.tree.config.baseline_path('cond-init'), self.chosen, passes.Baseline(
            state=passes.RECORDED, entries=[('src/a.cpp', 'stxc-cond-init-local', 'return value;', verdict)]))
        found: list[passes.Finding] = [passes.Finding(identifier='cond-init', path='src/a.cpp', line=4, column=5,
                                                      rule='stxc-cond-init-local', message='m',
                                                      text='return value;')]
        with contextlib.redirect_stdout(io.StringIO()):
            status: int = passes.report_verdicts(self.tree.config, [self.chosen], {'cond-init': found},
                                                 {'cond-init': None}, {'src/a.cpp': {'units': 1}})
        return status

    def test_configuration(self) -> None:
        self.assertTrue(self.chosen.verdicts_required)
        self.assertFalse(self.tree.config.pass_named('shadow').verdicts_required)
        broken: Path = self.tree.root / 'tools' / 'broken.toml'
        broken.write_text(CONFIG_TEXT + COND_INIT_PASS_TEXT.replace('"required"', '"optional"'), encoding='utf-8')
        with self.assertRaises(passes.PassError):
            passes.load_config(broken)

    def test_unreviewed_entry_fails_and_a_verdict_passes(self) -> None:
        self.assertEqual(self.verdict_status(passes.UNREVIEWED + ': m'), 1)
        self.assertEqual(self.verdict_status('a construction fix is queued: the caller tests ready first'), 0)

    def test_coverage_names_its_limits_and_never_claims_more(self) -> None:
        lines: list[str] = passes.coverage_lines(self.chosen, {'src/a.cpp': {'units': 1, 'reads-judged': 3},
                                                               'src/b.cpp': {'units': 1, 'locals-escaped': 2}})
        self.assertIn('traced 2 unit(s)', lines[0])
        self.assertIn('reads-judged 3', lines[0])
        self.assertIn('locals-escaped 2', lines[0])
        self.assertEqual(len(lines), 2 + len(passes.COND_INIT_LIMITS))
        text: str = '\n'.join(lines).lower()
        word: str
        for word in ('proved', 'proven', 'proof', 'guarantee', 'sound'):
            self.assertNotIn(word, text)

    def test_gate_after_review_waits_for_every_verdict(self) -> None:
        # Pending, then recorded with an unreviewed entry: left out of a
        # check of every pass, run when named; every verdict given: gating.
        config: passes.Config = self.tree.config
        path: Path = config.baseline_path('cond-init')

        def every_pass() -> list[str]:
            with contextlib.redirect_stdout(io.StringIO()):
                return [chosen.identifier for chosen in passes.checked_passes(config, None)]

        self.assertTrue(self.chosen.gate_after_review)
        self.assertFalse(path.exists())
        self.assertNotIn('cond-init', every_pass())
        self.assertIn('shadow', every_pass())
        entries: list[tuple[str, str, str, str]] = [('src/a.cpp', 'stxc-cond-init-local', 'return value;',
                                                     passes.UNREVIEWED + ': m'),
                                                    ('src/b.cpp', 'stxc-cond-init-out', 'return digit;',
                                                     'fixed by construction in the next stage')]
        passes.write_baseline(path, self.chosen, passes.Baseline(state=passes.PENDING, entries=[]))
        self.assertNotIn('cond-init', every_pass())
        passes.write_baseline(path, self.chosen, passes.Baseline(state=passes.RECORDED, entries=entries))
        self.assertNotIn('cond-init', every_pass())
        self.assertEqual([chosen.identifier for chosen in passes.checked_passes(config, ['cond-init'])],
                         ['cond-init'])
        entries[0] = entries[0][:3] + ('the caller tests ready first',)
        passes.write_baseline(path, self.chosen, passes.Baseline(state=passes.RECORDED, entries=entries))
        self.assertIn('cond-init', every_pass())
        passes.write_baseline(path, self.chosen, passes.Baseline(state=passes.RECORDED, entries=[]))
        self.assertIn('cond-init', every_pass())
        self.assertTrue(passes.gating(config, config.pass_named('shadow')))
        broken: Path = self.tree.root / 'tools' / 'broken_gate.toml'
        broken.write_text(CONFIG_TEXT + COND_INIT_PASS_TEXT.replace('"after-review"', '"later"'), encoding='utf-8')
        with self.assertRaises(passes.PassError):
            passes.load_config(broken)

    def test_parse_coverage(self) -> None:
        output: str = ('/r/src/a.cpp:3:4: warning: m [stxc-cond-init-local]\n'
                       'stxc-coverage\treads-judged\t4\nstxc-coverage\tunits\t1\nnoise\n')
        self.assertEqual(passes.parse_coverage(output), {'reads-judged': 4, 'units': 1})


class ShrinkTests(unittest.TestCase):
    """A recorded baseline only shrinks: a site it did not hold is growth."""

    def test_growth_is_found_per_site_key(self) -> None:
        before: passes.Baseline = passes.Baseline(state=passes.RECORDED, entries=[
            ('a.cpp', 'r', 'x;', 'ok'), ('a.cpp', 'r', 'x;', 'ok'), ('b.cpp', 'r', 'y;', 'ok')])
        self.assertEqual(passes.grown_entries(before, passes.Baseline(state=passes.RECORDED, entries=[
            ('a.cpp', 'r', 'x;', 'ok'), ('b.cpp', 'r', 'y;', 'changed verdict')])), [])
        grown: list[tuple[str, str, str, str]] = passes.grown_entries(before, passes.Baseline(
            state=passes.RECORDED, entries=[('a.cpp', 'r', 'x;', 'ok'), ('a.cpp', 'r', 'x;', 'ok'),
                                            ('a.cpp', 'r', 'x;', 'ok'), ('c.cpp', 'r', 'z;', 'ok')]))
        self.assertEqual(grown, [('a.cpp', 'r', 'x;', 'ok'), ('c.cpp', 'r', 'z;', 'ok')])

    def test_a_pending_baseline_may_be_recorded_with_any_site(self) -> None:
        pending: passes.Baseline = passes.Baseline(state=passes.PENDING, entries=[])
        self.assertEqual(passes.grown_entries(pending, passes.Baseline(state=passes.RECORDED, entries=[
            ('a.cpp', 'r', 'x;', 'unreviewed: m')])), [])

    def test_shrinks_against_a_commit(self) -> None:
        if not shutil.which('git'):
            self.skipTest('needs git')
        tree: Tree = Tree({}, CONFIG_TEXT + COND_INIT_PASS_TEXT)
        try:
            chosen: passes.Pass = tree.config.pass_named('cond-init')
            path: Path = tree.config.baseline_path('cond-init')
            passes.write_baseline(path, chosen, passes.Baseline(state=passes.RECORDED,
                                                                entries=[('a.cpp', 'r', 'x;', 'ok')]))
            git: list[str] = ['git', '-C', str(tree.root), '-c', 'user.name=t', '-c', 'user.email=t@t']
            subprocess.run(git + ['init', '-q'], check=True)
            subprocess.run(git + ['add', '-A'], check=True)
            subprocess.run(git + ['commit', '-q', '-m', 'base'], check=True)
            arguments: list[str] = ['--config', str(tree.root / 'tools' / 'passes.toml'), 'shrinks', '--against',
                                    'HEAD', '--pass', 'cond-init']
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(passes.main(arguments), 0)
            passes.write_baseline(path, chosen, passes.Baseline(state=passes.RECORDED, entries=[
                ('a.cpp', 'r', 'x;', 'ok'), ('b.cpp', 'r', 'y;', 'ok')]))
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(passes.main(arguments), 1)
        finally:
            tree.close()


def llvm_bin() -> Path | None:
    """The directory of LLVM 23's clang++, clang-tidy and clang-apply-replacements, or None
    (always None under STXC_FIXTURES=0, on a machine that must not run a compiler)."""
    if os.environ.get('STXC_FIXTURES', '') == '0':
        return None
    candidates: list[str] = [os.environ.get('STXC_LLVM_BIN', ''), '/opt/homebrew/opt/llvm@23/bin',
                             '/usr/lib/llvm-23/bin']
    candidate: str
    for candidate in candidates:
        if candidate and all((Path(candidate) / name).is_file()
                             for name in ('clang++', 'clang', 'clang-tidy', 'clang-apply-replacements')):
            return Path(candidate)
    return None


def rewrite_tool() -> Path | None:
    """A built stxc_rewrite, or None."""
    override: str = os.environ.get('STXC_REWRITE', '')
    if override:
        return Path(override) if Path(override).is_file() else None
    try:
        built: Path = passes.tool_path(passes.load_config(passes.DEFAULT_CONFIG))
    except passes.PassError:
        return None
    return built if built.is_file() else None


def sdk_path() -> str:
    """macOS's SDK, or ''."""
    if platform.system() != 'Darwin' or not shutil.which('xcrun'):
        return ''
    completed: subprocess.CompletedProcess[str] = subprocess.run(['xcrun', '--show-sdk-path'], capture_output=True,
                                                                 text=True)
    return completed.stdout.strip() if completed.returncode == 0 else ''


# The shapes the rollup-2 sweep broke, one file each. Every unit must still
# compile after `apply`, and a second `apply` must change nothing.
FIXTURE_FILES: dict[str, str] = {
    'include/lib/types.hpp': '''\
        #pragma once

        namespace lib {
        using i32 = int;
        using u32 = unsigned int;
        using usize = __SIZE_TYPE__;
        } // namespace lib
        ''',
    # integer-types: the alias is declared only where a unit included
    # types.hpp first (include/stxlib/require.hpp:18, rollup 2).
    'include/lib/require.hpp': '''\
        #pragma once

        // Preconditions.

        namespace lib::detail {

        [[noreturn]] void requirement_failed(const char* message, const char* file, int line) noexcept;

        } // namespace lib::detail
        ''',
    'src/require.cpp': '''\
        #include "lib/require.hpp"

        #include <cstdlib>

        namespace lib::detail {

        void requirement_failed(const char* const message, const char* const file, const int line) noexcept {
            static_cast<void>(message);
            static_cast<void>(file);
            static_cast<void>(line);
            std::abort();
        }

        } // namespace lib::detail
        ''',
    # implicit-bool: reached by two spellings of its path, the header got
    # each fix twice (accelerator_attachment.hpp:18, rollup 2); and a
    # conversion inside a unary minus, where precedence matters.
    'src/core/accelerator/attachment.hpp': '''\
        #pragma once

        struct Window final {
            bool open{true};
        };

        inline void close_window(Window& window) noexcept { window.open = false; }

        struct Attachment final {
            Window* window_{};
            bool connected_{true};

            void disconnect() noexcept {
                if (connected_ && window_) close_window(*window_);
            }

            [[nodiscard]] static unsigned flip(const int m) noexcept { return static_cast<unsigned>(-(m > 1)) & 1U; }
        };
        ''',
    'src/core/accelerator/token.cpp': '''\
        #include "attachment.hpp"

        void disconnect_token(Attachment& attachment) noexcept { attachment.disconnect(); }
        ''',
    'src/core/lifecycle/lifecycle.cpp': '''\
        #include "../accelerator/attachment.hpp"

        void disconnect_lifecycle(Attachment& attachment) noexcept { attachment.disconnect(); }
        ''',
    # A vendored header (stx_vorbis's pinned BODFT copy, rollup 2): every
    # fixer has a finding in it, and it must stay byte-identical.
    'src/core/third_party/bodft/kernel.hpp': '''\
        #pragma once

        namespace vendored {
        inline int count_set(const int* values, int size) {
            int total, index;
            total = 0;
            for (index = 0; index < size; ++index) if (values[index]) total += 1;
            return values ? total : 0;
        }
        } // namespace vendored
        ''',
    'src/core/codec.cpp': '''\
        #include "third_party/bodft/kernel.hpp"

        bool codec_ready(const bool ready) noexcept { return ready && vendored::count_set(nullptr, 0) == 0; }
        ''',
    # initialised: the host's platform types, a pointer or an integer or a
    # struct by target (pthread_t, sigset_t; rollup 2 wrote `= NULL`, `= 0`).
    'src/host/signals.cpp': '''\
        #include <csignal>
        #include <pthread.h>

        int blocked_count() {
            sigset_t mask;
            sigemptyset(&mask);
            pthread_t thread;
            static_cast<void>(&thread);
            return sigismember(&mask, SIGINT);
        }
        ''',
}

# Objective-C++ (macOS only): fast enumeration followed by a property
# assignment, a readonly property, a message send and `continue`, where
# init-variables wrote ` = nullptr` (rollup 2: application_menu.mm,
# macos_application_run.mm, macos_window_delegates.mm,
# appkit_host_services.mm, macos_view_accessibility.mm, macos_view_input.mm);
# and an object pointer as a condition, for implicit-bool.
OBJC_FIXTURE: str = '''\
    #import <Foundation/Foundation.h>

    #include <algorithm>

    @interface FixtureHolder : NSObject
    @property(nonatomic, strong) id target;
    @property(nonatomic, readonly) double height;
    @end

    @implementation FixtureHolder
    - (double)height {
        return 2.0;
    }
    @end

    double fixture_tallest(NSArray<FixtureHolder*>* holders, FixtureHolder* sink) {
        double top = 0.0;
        for (FixtureHolder* holder in holders) {
            top = std::max(top, holder.height);
        }
        for (FixtureHolder* holder in holders) {
            sink.target = holder;
        }
        for (NSString* key in @[@"CFBundleDisplayName", @"CFBundleName"]) {
            if (key.length == 0) continue;
            const id answer = [sink target];
            if (answer) top += 1.0;
        }
        return top;
    }
    '''


class ShardTests(unittest.TestCase):
    """check --shard K/N --report FILE and check-shards (gate_shards.py)."""

    @staticmethod
    def report(shard: int, count: int, findings: list[dict[str, object]], read: list[str],
               every: bool = True) -> dict[str, object]:
        return {'version': gate_shards.REPORT_VERSION, 'gate': 'stxc', 'shard': [shard, count], 'every': every,
                'affected': ['src/a.cpp', 'src/b.cpp'], 'checked': [['src/a.cpp'], ['src/b.cpp']][shard - 1],
                'broken': [], 'findings': findings, 'passes': [], 'read': read}

    def test_the_shards_cover_every_unit_once_balanced_by_cost(self) -> None:
        units: list[Path] = [Path(f'/r/src/u{number:02}.cpp') for number in range(30)]
        costs: dict[Path, int] = {unit: 1 + (index * 5) % 11 for index, unit in enumerate(units)}
        seen: list[Path] = []
        loads: list[int] = []
        index: int
        for index in (1, 2, 3):
            shard: list[Path] = gate_shards.shard_units(units, index, 3, costs)
            self.assertEqual(shard, [unit for unit in units if unit in shard])
            seen.extend(shard)
            loads.append(sum(costs[unit] for unit in shard))
        self.assertEqual(sorted(seen), units)
        self.assertLessEqual(max(loads) - min(loads), max(costs.values()))
        self.assertEqual(gate_shards.parse_shard('2/3'), (2, 3))
        with self.assertRaises(ValueError):
            gate_shards.parse_shard('4/3')

    def test_joined_shards_drop_repeated_header_findings_and_read_everything_on_a_whole_pass(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        chosen: list[passes.Pass] = [each for each in config.passes if each.kind != 'text'][:1]
        self.assertTrue(chosen)
        identifier: str = chosen[0].identifier
        site: dict[str, object] = {'identifier': identifier, 'path': 'include/x.hpp', 'line': 3, 'column': 1,
                                   'rule': 'r', 'message': 'm', 'text': 'int x;'}
        other: dict[str, object] = dict(site, path='src/b.cpp', line=1)
        reports: list[dict[str, object]] = [self.report(1, 2, [site], ['src/a.cpp']),
                                            self.report(2, 2, [site, other], ['src/b.cpp'])]
        findings, read = passes.joined_shards(reports, chosen)
        self.assertEqual(sorted((each.path, each.line) for each in findings[identifier]),
                         [('include/x.hpp', 3), ('src/b.cpp', 1)])
        self.assertIsNone(read[identifier])
        narrowed: list[dict[str, object]] = [dict(each, every=False) for each in reports]
        findings, read = passes.joined_shards(narrowed, chosen)
        self.assertEqual(read[identifier], {'src/a.cpp', 'src/b.cpp', 'include/x.hpp'})

    def test_no_units_read_leaves_live_baseline_entries_alone(self) -> None:
        # A pull request touching no C++: the narrowed selection holds no unit,
        # and shard 1's text passes still find a baselined site in a file whose
        # tool-pass entries are live. Nothing is stale.
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        text: passes.Pass = next(each for each in config.passes if each.kind == 'text')
        tool: passes.Pass = next(each for each in config.passes if each.kind != 'text')
        site: dict[str, object] = {'identifier': text.identifier, 'path': 'src/g.cpp', 'line': 4, 'column': 1,
                                   'rule': 'r', 'message': 'm', 'text': '#define X 1'}
        reports: list[dict[str, object]] = [
            dict(self.report(1, 2, [site], [], every=False), affected=[], checked=[]),
            dict(self.report(2, 2, [], [], every=False), affected=[], checked=[])]
        findings, read = passes.joined_shards(reports, [text, tool])
        self.assertEqual(findings[tool.identifier], [])
        self.assertEqual(read[tool.identifier], set())
        baseline: passes.Baseline = passes.Baseline(state=passes.RECORDED, entries=[
            ('src/g.cpp', 'stxc-x', 'long y;', 'ok'), ('src/g.cpp', 'stxc-x', 'long z;', 'ok')])
        self.assertEqual(passes.compare(findings[tool.identifier], baseline, read[tool.identifier]).stale, [])

    def test_check_shards_refuses_an_incomplete_set(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            path: Path = Path(scratch) / 'stxc-1.json'
            path.write_text(json.dumps(self.report(1, 2, [], [])), encoding='utf-8')
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(passes.main(['check-shards', str(path)]), 2)


@unittest.skipUnless(llvm_bin() is not None, 'needs LLVM 23 (STXC_LLVM_BIN)')
class FixtureTests(unittest.TestCase):
    """The fixers on the shapes the first sweep broke: compiling and idempotent."""

    def setUp(self) -> None:
        self.llvm: Path = llvm_bin() or Path()
        self.sdk: str = sdk_path()
        self.tool: Path | None = rewrite_tool()
        files: dict[str, str] = dict(FIXTURE_FILES)
        if self.sdk:
            files['src/host_mac/objc_shapes.mm'] = OBJC_FIXTURE
        self.tree: Tree = Tree(files, FIXER_CONFIG_TEXT)
        self.build: Path = self.tree.root / 'build'
        self.build.mkdir()
        entries: list[dict[str, object]] = []
        relative: str
        for relative in sorted(files):
            if relative.endswith(('.cpp', '.mm')):
                source: str = str(self.tree.root / relative)
                entries.append({'directory': str(self.build), 'file': source,
                                'arguments': self.compile_arguments(relative) + ['-c', source, '-o',
                                                                                 relative.replace('/', '_') + '.o']})
        (self.build / 'compile_commands.json').write_text(json.dumps(entries, indent=1), encoding='utf-8')

    def tearDown(self) -> None:
        self.tree.close()

    def compile_arguments(self, relative: str) -> list[str]:
        arguments: list[str] = [str(self.llvm / 'clang++'), '-std=c++20', f'-I{self.tree.root / "include"}']
        if relative.endswith('.mm'):
            arguments.extend(['-x', 'objective-c++', '-fobjc-arc'])
        if self.sdk:
            arguments.extend(['-isysroot', self.sdk])
        return arguments

    def snapshot(self) -> dict[str, str]:
        found: dict[str, str] = {}
        directory: str
        for directory in ('include', 'src'):
            path: Path
            for path in sorted((self.tree.root / directory).rglob('*')):
                if path.is_file():
                    found[path.relative_to(self.tree.root).as_posix()] = path.read_text(encoding='utf-8')
        return found

    def apply(self, chosen: list[str]) -> str:
        arguments: list[str] = ['--config', str(self.tree.root / 'tools' / 'passes.toml'), 'apply', '--build',
                                str(self.build), '--jobs', '4']
        identifier: str
        for identifier in chosen:
            arguments.extend(['--pass', identifier])
        out: io.StringIO = io.StringIO()
        saved: str | None = os.environ.get('STXC_REWRITE')
        try:
            if self.tool is not None:
                os.environ['STXC_REWRITE'] = str(self.tool)
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                status: int = passes.main(arguments)
        finally:
            if saved is None:
                os.environ.pop('STXC_REWRITE', None)
            else:
                os.environ['STXC_REWRITE'] = saved
        self.assertEqual(status, 0, out.getvalue())
        return out.getvalue()

    def assert_compiles(self) -> None:
        probe: Path = self.tree.root / 'src' / 'probe.cpp'
        probe.write_text('#include "lib/require.hpp"\n#include "core/accelerator/attachment.hpp"\n', encoding='utf-8')
        try:
            relative: str
            for relative in [name for name in self.snapshot() if name.endswith(('.cpp', '.mm'))]:
                completed: subprocess.CompletedProcess[str] = subprocess.run(
                    self.compile_arguments(relative) + ['-fsyntax-only', str(self.tree.root / relative)],
                    capture_output=True, text=True)
                self.assertEqual(completed.returncode, 0, f'{relative}:\n{completed.stderr}')
        finally:
            probe.unlink()

    def test_fixers_keep_every_shape_compiling_and_are_idempotent(self) -> None:
        chosen: list[str] = ['initialised', 'implicit-bool'] + (['integer-types'] if self.tool is not None else [])
        before: dict[str, str] = self.snapshot()
        self.apply(chosen)
        after: dict[str, str] = self.snapshot()
        self.assert_compiles()
        attachment: str = after['src/core/accelerator/attachment.hpp']
        self.assertEqual(attachment.count('nullptr'), 1, attachment)
        # Vendored code stays byte-identical.
        self.assertEqual(after['src/core/third_party/bodft/kernel.hpp'],
                         before['src/core/third_party/bodft/kernel.hpp'])
        # Left to hand fixes: the host's platform types and Objective-C++.
        self.assertEqual(after['src/host/signals.cpp'], before['src/host/signals.cpp'])
        if self.sdk:
            self.assertEqual(after['src/host_mac/objc_shapes.mm'], before['src/host_mac/objc_shapes.mm'])
        if self.tool is not None:
            require: str = after['include/lib/require.hpp']
            self.assertIn('i32 line', require)
            self.assertIn('#include "lib/types.hpp"', require)
        # Idempotent: a second apply changes nothing.
        self.apply(chosen)
        self.assertEqual(self.snapshot(), after)

    def test_rewrite_never_touches_a_spellings_definition(self) -> None:
        # stxc_rewrite on its own, with a scope file that does not exempt the
        # alias header: an alias named for a spelling (i32, in any
        # namespace) keeps its definition; another alias is rewritten.
        if self.tool is None:
            self.skipTest('needs a built stxc_rewrite (STXC_REWRITE)')
        unit: Path = self.tree.root / 'src' / 'aliases.cpp'
        unit.write_text('#include "lib/types.hpp"\n\nnamespace other {\ntypedef unsigned int u32;\n}\n\n'
                        'namespace lib {\nusing count = int;\n}\n', encoding='utf-8')
        database: list[dict[str, object]] = json.loads((self.build / 'compile_commands.json').read_text())
        database.append({'directory': str(self.build), 'file': str(unit),
                         'arguments': self.compile_arguments('src/aliases.cpp') + ['-c', str(unit), '-o', 'a.o']})
        (self.build / 'compile_commands.json').write_text(json.dumps(database, indent=1), encoding='utf-8')
        scope_file: Path = self.build / 'scope.txt'
        scope_file.write_text(f'root {self.tree.root}\nscope include\nscope src\n', encoding='utf-8')
        fixes: Path = self.build / 'aliases.yaml'
        saved: str | None = os.environ.get('STXC_REWRITE')
        os.environ['STXC_REWRITE'] = str(self.tool)
        try:
            command: list[str] = passes.tool_command(self.tree.config, self.build, ['integer'], 'fix', scope_file,
                                                     passes.tool_extra_arguments(database), fixes)
        finally:
            if saved is None:
                os.environ.pop('STXC_REWRITE', None)
            else:
                os.environ['STXC_REWRITE'] = saved
        completed: subprocess.CompletedProcess[str] = subprocess.run(command + [str(unit)], capture_output=True,
                                                                     text=True)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        written: str = fixes.read_text(encoding='utf-8')
        self.assertNotIn('types.hpp', written)
        self.assertIn('aliases.cpp', written)
        self.assertEqual(written.count('- FilePath:'), 1, written)
        self.assertIn("ReplacementText: i32", written.replace("'", ''))


class ConversionConfigTests(unittest.TestCase):
    """The conversion bans' wiring, without a build: helpers and check names."""

    CONFIG: str = textwrap.dedent('''\
        format = 1
        root = ".."
        scanned = ["src"]

        [zones]
        host = ["src/host"]
        generated = ["generated"]

        [[pass]]
        id = "array-decay"
        item = "IU3"
        kind = "tool"
        rules = ["array-decay"]
        what = "no decay"
        exempt = ["host", "generated"]
        [pass.options]
        helpers = ["lib::View::View", "lib::Array::*"]
        extent_checks = ["lib::Extent::Extent"]

        [[pass]]
        id = "virtual-base"
        item = "IU3"
        kind = "tool"
        rules = ["virtual-base"]
        what = "no virtual base"
        exempt = ["host", "generated"]

        [[pass]]
        id = "dangerous-conversion"
        item = "IU3"
        kind = "tool"
        rules = ["dangerous-conversion"]
        what = "dangerous"
        exempt = ["host", "generated"]
        ''')

    def test_helpers_reach_the_tool_for_their_rule_only(self) -> None:
        tree: Tree = Tree({'src/a.cpp': 'int a;\n'}, self.CONFIG)
        try:
            command: list[str] = passes.tool_command(tree.config, tree.root, ['array-decay', 'dangerous-conversion',
                                                                              'virtual-base'], 'check',
                                                     tree.root / 'scope.txt', [])
            self.assertIn('--decay-helpers', command)
            self.assertEqual(command[command.index('--decay-helpers') + 1], 'lib::Array::*;lib::View::View')
            self.assertEqual(command[command.index('--extent-checks') + 1], 'lib::Extent::Extent')
            # virtual-base names no helpers here, so its option is left out.
            self.assertNotIn('--virtual-base-helpers', command)
            command = passes.tool_command(tree.config, tree.root, ['dangerous-conversion'], 'check',
                                          tree.root / 'scope.txt', [])
            self.assertNotIn('--decay-helpers', command)
            self.assertNotIn('--extent-checks', command)
        finally:
            tree.close()

    def test_helpers_only_on_a_pass_whose_rule_has_them(self) -> None:
        text: str = self.CONFIG.replace('what = "dangerous"', 'what = "dangerous"\n[pass.options]\nhelpers = ["x"]')
        with self.assertRaises(passes.PassError):
            Tree({'src/a.cpp': 'int a;\n'}, text)

    def test_extent_checks_only_on_an_array_decay_pass(self) -> None:
        text: str = self.CONFIG.replace('what = "no virtual base"',
                                        'what = "no virtual base"\n[pass.options]\nextent_checks = ["x"]')
        with self.assertRaises(passes.PassError):
            Tree({'src/a.cpp': 'int a;\n'}, text)

    def test_each_check_maps_to_its_pass(self) -> None:
        tree: Tree = Tree({'src/a.cpp': 'int value[4];\nint* p = value;\n'}, self.CONFIG)
        try:
            by_rule: dict[str, passes.Pass] = {}
            chosen: passes.Pass
            for chosen in tree.config.passes:
                rule: str
                for rule in chosen.rules:
                    by_rule['stxc-' + rule] = chosen
                    by_rule['stxc-' + rule + '-*'] = chosen
            root: Path = tree.root
            output: str = '\n'.join([
                f'{root}/src/a.cpp:2:10: warning: an array decays [stxc-array-decay]',
                f'{root}/src/a.cpp:1:5: warning: an array parameter [stxc-array-decay-parameter]',
                f'{root}/src/a.cpp:1:1: warning: a narrowing [stxc-dangerous-conversion-narrowing]',
                f'{root}/src/a.cpp:1:1: warning: a view [stxc-dangerous-conversion-view-temporary]',
            ])
            found, broken = passes.parse_findings(output, tree.scope, by_rule, {},
                                                  {chosen.identifier: chosen for chosen in tree.config.passes})
            self.assertEqual(broken, [])
            self.assertEqual([(f.identifier, f.rule) for f in found],
                             [('array-decay', 'stxc-array-decay'), ('array-decay', 'stxc-array-decay-parameter'),
                              ('dangerous-conversion', 'stxc-dangerous-conversion-narrowing'),
                              ('dangerous-conversion', 'stxc-dangerous-conversion-view-temporary')])
        finally:
            tree.close()

    def test_repository_conversion_baselines_hold_no_unreviewed_entry(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        chosen: passes.Pass
        for chosen in config.passes:
            if not set(chosen.rules) & passes.CONVERSION_RULES:
                continue
            baseline: passes.Baseline = passes.read_baseline(config.baseline_path(chosen.identifier))
            self.assertEqual(baseline.state, passes.RECORDED, chosen.identifier)
            entry: tuple[str, str, str, str]
            for entry in baseline.entries:
                self.assertFalse(entry[3].startswith(passes.UNREVIEWED), entry)


# The fixtures of the four conversion bans (fixtures/conversions/README.md).
CONVERSION_FIXTURES: Path = Path(__file__).resolve().parent / 'fixtures' / 'conversions'
CONVERSION_HELPERS: dict[str, str] = {'--decay-helpers': 'fixtures::Bounded::Bounded;fixtures::Viewed::Viewed',
                                      '--extent-checks': 'fixtures::Bounded::Bounded',
                                      '--virtual-base-helpers': 'fixtures::read_through'}
EXPECT_MARK: re.Pattern[str] = re.compile(r'// expect: (stxc-[a-z-]+)')


class ConversionBanTests(unittest.TestCase):
    """stxc_rewrite's four conversion bans on their fixtures: each forbidden
    form found on its marked line, nothing found in an allowed form or in
    the value-preserving conversions."""

    def setUp(self) -> None:
        self.llvm: Path | None = llvm_bin()
        self.tool: Path | None = rewrite_tool()
        if self.llvm is None or self.tool is None:
            self.skipTest('needs LLVM 23 and a built stxc_rewrite (STXC_REWRITE)')
        self.directory: tempfile.TemporaryDirectory[str] = tempfile.TemporaryDirectory()
        self.root: Path = Path(self.directory.name).resolve()
        self.source: Path = self.root / 'src' / 'conversions'
        shutil.copytree(CONVERSION_FIXTURES, self.source)

    def tearDown(self) -> None:
        self.directory.cleanup()

    def findings(self, unit: Path) -> set[tuple[int, str]]:
        arguments: list[str] = [str((self.llvm or Path()) / 'clang++'), '-std=c++20', '-w',
                                f'-I{self.source}']
        sdk: str = sdk_path()
        if sdk:
            arguments.extend(['-isysroot', sdk])
        build: Path = self.root / 'build'
        build.mkdir(exist_ok=True)
        database: list[dict[str, object]] = [{'directory': str(build), 'file': str(unit),
                                              'arguments': arguments + ['-c', str(unit), '-o', 'unit.o']}]
        (build / 'compile_commands.json').write_text(json.dumps(database), encoding='utf-8')
        scope_file: Path = build / 'scope.txt'
        scope_file.write_text(f'root {self.root}\nscope src\n', encoding='utf-8')
        command: list[str] = [str(self.tool), '-p', str(build), '--mode', 'check', '--rules',
                              'narrow-multiply,array-decay,dangerous-conversion,virtual-base', '--paths',
                              str(scope_file)]
        option: str
        value: str
        for option, value in CONVERSION_HELPERS.items():
            command.extend([option, value])
        command.extend(passes.tool_extra_arguments(database))
        completed: subprocess.CompletedProcess[str] = subprocess.run(command + [str(unit)], capture_output=True,
                                                                     text=True)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        found: set[tuple[int, str]] = set()
        line: str
        for line in completed.stdout.splitlines():
            match: re.Match[str] | None = passes.FINDING_LINE.match(line.strip())
            if match and Path(match.group('path')).name == unit.name:
                found.add((int(match.group('line')), match.group('checks')))
        return found

    @staticmethod
    def expected(unit: Path) -> set[tuple[int, str]]:
        marks: set[tuple[int, str]] = set()
        number: int
        text: str
        for number, text in enumerate(unit.read_text(encoding='utf-8').splitlines(), 1):
            match: re.Match[str] | None = EXPECT_MARK.search(text)
            if match:
                marks.add((number, match.group(1)))
        return marks

    def test_forbidden_forms_are_found_where_marked(self) -> None:
        unit: Path
        for unit in sorted(self.source.glob('*.fail.cpp')):
            with self.subTest(fixture=unit.name):
                marks: set[tuple[int, str]] = self.expected(unit)
                self.assertTrue(marks, unit.name)
                self.assertEqual(self.findings(unit), marks)

    def test_allowed_forms_and_value_preserving_conversions_are_not_caught(self) -> None:
        unit: Path
        for unit in sorted(self.source.glob('*.pass.cpp')):
            with self.subTest(fixture=unit.name):
                self.assertEqual(self.expected(unit), set(), unit.name)
                self.assertEqual(self.findings(unit), set())


# The fixtures of the special-members pass (fixtures/special_members/README.md).
SPECIAL_MEMBER_FIXTURES: Path = Path(__file__).resolve().parent / 'fixtures' / 'special_members'
SPECIAL_MEMBER_MARK: re.Pattern[str] = re.compile(r'// expect: (cppcoreguidelines-special-member-functions)')


@unittest.skipUnless(llvm_bin() is not None, 'needs LLVM 23 (STXC_LLVM_BIN)')
class SpecialMemberTests(unittest.TestCase):
    """clang-tidy's special-member check with the repository's options, then
    special_members_say_nothing: each class that can be copied or moved by
    accident found on its head line, nothing found for an ask that says
    nothing."""

    def findings(self, unit: Path) -> set[tuple[int, str]]:
        llvm: Path = llvm_bin() or Path()
        chosen: passes.Pass = passes.load_config(passes.DEFAULT_CONFIG).pass_named('special-members')
        options: dict[str, str] = {key: str(value).lower() if isinstance(value, bool) else str(value)
                                   for key, value in chosen.options.items()}
        command: list[str] = [str(llvm / 'clang-tidy'), '--quiet', '--checks=-*,' + ','.join(chosen.checks),
                              '--config=' + json.dumps({'CheckOptions': options}), str(unit), '--',
                              '-std=c++20']
        sdk: str = sdk_path()
        if sdk:
            command.extend(['-isysroot', sdk])
        completed: subprocess.CompletedProcess[str] = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        lines: list[str] = unit.read_text(encoding='utf-8').splitlines()
        found: set[tuple[int, str]] = set()
        line: str
        for line in completed.stdout.splitlines():
            match: re.Match[str] | None = passes.FINDING_LINE.match(line.strip())
            if match is None or Path(match.group('path')).name != unit.name:
                continue
            number: int = int(match.group('line'))
            if passes.special_members_say_nothing(match.group('message'), lines, number):
                continue
            found.add((number, match.group('checks')))
        return found

    @staticmethod
    def expected(unit: Path) -> set[tuple[int, str]]:
        marks: set[tuple[int, str]] = set()
        number: int
        text: str
        for number, text in enumerate(unit.read_text(encoding='utf-8').splitlines(), 1):
            match: re.Match[str] | None = SPECIAL_MEMBER_MARK.search(text)
            if match:
                marks.add((number, match.group(1)))
        return marks

    def test_accidental_copies_and_moves_are_found_where_marked(self) -> None:
        unit: Path = SPECIAL_MEMBER_FIXTURES / 'special_members.fail.cpp'
        marks: set[tuple[int, str]] = self.expected(unit)
        self.assertTrue(marks)
        self.assertEqual(self.findings(unit), marks)

    def test_asks_that_say_nothing_are_not_findings(self) -> None:
        unit: Path = SPECIAL_MEMBER_FIXTURES / 'special_members.pass.cpp'
        self.assertEqual(self.expected(unit), set())
        self.assertEqual(self.findings(unit), set())


COND_INIT_FIXTURES: Path = Path(__file__).resolve().parent / 'fixtures' / 'cond_init'
EXPECT: re.Pattern[str] = re.compile(r'//\s*expect:\s*(?P<rule>cond-init[\w-]*)\s*$')


@unittest.skipUnless(llvm_bin() is not None and rewrite_tool() is not None,
                     'needs LLVM 23 and a built stxc_rewrite (STXC_REWRITE)')
class CondInitFixtureTests(unittest.TestCase):
    """The cond-init trace on one fixture per stage: every `// expect:` line
    is reported with its rule, and no other line is; each unit's coverage
    says what it traced."""

    def run_fixture(self, name: str) -> None:
        llvm: Path = llvm_bin() or Path()
        tool: Path = rewrite_tool() or Path()
        source_text: str = (COND_INIT_FIXTURES / name).read_text(encoding='utf-8')
        expected: set[tuple[int, str]] = set()
        number: int
        line: str
        for number, line in enumerate(source_text.splitlines(), 1):
            match: re.Match[str] | None = EXPECT.search(line)
            if match:
                expected.add((number, 'stxc-' + match.group('rule')))
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory).resolve()
            unit: Path = root / 'src' / name
            unit.parent.mkdir()
            unit.write_text(source_text, encoding='utf-8')
            build: Path = root / 'build'
            build.mkdir()
            arguments: list[str] = [str(llvm / 'clang++'), '-std=c++20']
            sdk: str = sdk_path()
            if sdk:
                arguments.extend(['-isysroot', sdk])
            database: list[dict[str, object]] = [{'directory': str(build), 'file': str(unit),
                                                  'arguments': arguments + ['-c', str(unit), '-o', 'unit.o']}]
            (build / 'compile_commands.json').write_text(json.dumps(database), encoding='utf-8')
            scope_file: Path = build / 'scope.txt'
            scope_file.write_text(f'root {root}\nscope src\n', encoding='utf-8')
            command: list[str] = [str(tool), '-p', str(build), '--mode', 'check', '--rules', 'cond-init',
                                  '--paths', str(scope_file), *passes.tool_extra_arguments(database), str(unit)]
            completed: subprocess.CompletedProcess[str] = subprocess.run(command, capture_output=True, text=True)
        output: str = completed.stdout + completed.stderr
        self.assertEqual(completed.returncode, 0, output)
        found: set[tuple[int, str]] = set()
        for line in output.splitlines():
            match = passes.FINDING_LINE.match(line.strip())
            if match:
                found.add((int(match.group('line')), match.group('checks')))
        self.assertEqual(sorted(found - expected), [], f'reported, not expected:\n{output}')
        self.assertEqual(sorted(expected - found), [], f'expected, not reported:\n{output}')
        coverage: dict[str, int] = passes.parse_coverage(output)
        self.assertEqual(coverage.get('units'), 1, output)
        self.assertGreater(coverage.get('functions', 0), 0, output)
        self.assertGreater(coverage.get('reads-judged', 0) + coverage.get('abi-accesses', 0), 0, output)

    def test_stage_1_placeholder_locals(self) -> None:
        self.run_fixture('locals.cpp')

    def test_stage_2_members(self) -> None:
        self.run_fixture('members.cpp')

    def test_stage_3_partly_filled_buffers(self) -> None:
        self.run_fixture('buffers.cpp')

    def test_stage_4_out_parameters(self) -> None:
        self.run_fixture('out_parameters.cpp')

    def test_stage_5_struct_size_records(self) -> None:
        self.run_fixture('abi.cpp')


class ManagedProfileSelectionTests(unittest.TestCase):
    """The managed-profile check reads exactly the units compiled with
    STXLIB_MANAGED_PROFILE, however the define is spelled."""

    def test_defines_select_units(self) -> None:
        database: list[dict[str, object]] = [
            {'directory': '/b', 'file': '/r/a.cpp', 'arguments': ['clang++', '-DSTXLIB_MANAGED_PROFILE=1', '-c']},
            {'directory': '/b', 'file': '/r/b.cpp', 'command': 'clang++ -D STXLIB_MANAGED_PROFILE -c /r/b.cpp'},
            {'directory': '/b', 'file': '/r/c.cpp', 'arguments': ['clang++', '-DSTXLIB_MANAGED_PROFILE_X=1']},
            {'directory': '/b', 'file': '/r/d.cpp', 'arguments': ['clang++', '-DOTHER', '-c']},
        ]
        self.assertEqual({path.name for path in passes.profiled_units(database)}, {'a.cpp', 'b.cpp'})

    def test_rule_is_whole_program(self) -> None:
        self.assertIn('managed-profile', passes.TOOL_RULES)
        self.assertIn('managed-profile', passes.WHOLE_PROGRAM_RULES)


MANAGED_PROFILE_FIXTURES: Path = Path(__file__).resolve().parent / 'fixtures' / 'managed_profile'
MANAGED_EXPECT: re.Pattern[str] = re.compile(r'//\s*expect:\s*(?P<rule>managed-[\w-]+)\s*$')


@unittest.skipUnless(llvm_bin() is not None and rewrite_tool() is not None,
                     'needs LLVM 23 and a built stxc_rewrite (STXC_REWRITE)')
class ManagedProfileFixtureTests(unittest.TestCase):
    """The managed-profile check over fixtures/managed_profile in one run:
    every `// expect:` line is reported with its rule and no other line is
    (a boundary's and an unreached function's sites included); the counts
    say what it read."""

    def test_fixture_program(self) -> None:
        llvm: Path = llvm_bin() or Path()
        tool: Path = rewrite_tool() or Path()
        with tempfile.TemporaryDirectory() as directory:
            root: Path = Path(directory).resolve()
            shutil.copytree(MANAGED_PROFILE_FIXTURES, root, dirs_exist_ok=True)
            expected: set[tuple[str, int, str]] = set()
            unit_name: str
            for unit_name in ('content.cpp', 'exceptions.cpp', 'plain.cpp'):
                number: int
                line: str
                for number, line in enumerate((root / 'src' / unit_name).read_text(encoding='utf-8').splitlines(),
                                              1):
                    match: re.Match[str] | None = MANAGED_EXPECT.search(line)
                    if match:
                        expected.add((unit_name, number, 'stxc-' + match.group('rule')))
            build: Path = root / 'build'
            build.mkdir()
            base: list[str] = [str(llvm / 'clang++'), '-std=c++20']
            sdk: str = sdk_path()
            if sdk:
                base.extend(['-isysroot', sdk])
            flags: dict[str, list[str]] = {
                'content.cpp': ['-DSTXLIB_MANAGED_PROFILE=1', '-fno-exceptions'],
                'exceptions.cpp': ['-DSTXLIB_MANAGED_PROFILE=1', '-fexceptions'],
                'plain.cpp': [],
            }
            database: list[dict[str, object]] = []
            unit_paths: list[str] = []
            for unit_name, unit_flags in flags.items():
                unit: Path = root / 'src' / unit_name
                unit_paths.append(str(unit))
                database.append({'directory': str(build), 'file': str(unit),
                                 'arguments': [*base, *unit_flags, '-c', str(unit), '-o', unit_name + '.o']})
            (build / 'compile_commands.json').write_text(json.dumps(database), encoding='utf-8')
            scope_file: Path = build / 'scope.txt'
            scope_file.write_text(f'root {root}\nscope src\n', encoding='utf-8')
            command: list[str] = [str(tool), '-p', str(build), '--mode', 'check', '--rules', 'managed-profile',
                                  '--paths', str(scope_file), *passes.tool_extra_arguments(database), *unit_paths]
            completed: subprocess.CompletedProcess[str] = subprocess.run(command, capture_output=True, text=True)
        output: str = completed.stdout + completed.stderr
        self.assertEqual(completed.returncode, 0, output)
        found: set[tuple[str, int, str]] = set()
        for line in output.splitlines():
            match = passes.FINDING_LINE.match(line.strip())
            if match:
                found.add((Path(match.group('path')).name, int(match.group('line')), match.group('checks')))
        self.assertEqual(sorted(found - expected), [], f'reported, not expected:\n{output}')
        self.assertEqual(sorted(expected - found), [], f'expected, not reported:\n{output}')
        coverage: dict[str, int] = passes.parse_coverage(output)
        self.assertEqual(coverage.get('managed-units-profiled'), 2, output)
        self.assertEqual(coverage.get('managed-units-unprofiled'), 1, output)
        self.assertEqual(coverage.get('managed-roots'), 1, output)
        self.assertGreaterEqual(coverage.get('managed-boundaries', 0), 1, output)
        self.assertGreaterEqual(coverage.get('managed-loops-covered', 0), 1, output)
        self.assertGreaterEqual(coverage.get('managed-calls-aware', 0), 1, output)
        self.assertGreaterEqual(coverage.get('managed-calls-boundary', 0), 1, output)
        self.assertGreaterEqual(coverage.get('managed-calls-covered', 0), 1, output)


if __name__ == '__main__':
    unittest.main()
