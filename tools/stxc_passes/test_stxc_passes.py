#!/usr/bin/env python3
"""Tests of the STXC sweeping passes' driver (stxc_passes.py).

    python3 -B -m unittest discover -s tools/stxc_passes -p test_stxc_passes.py

The tidy and tool passes need a build and LLVM; these tests cover what runs
without one: the text rules, the baselines, the scope and zones, the
parsing of clang-tidy's and stxc_rewrite's findings, the include step of
the integer rewrite, and that the repository's own configuration loads and
its text passes are clean.
"""
from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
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


class Tree:
    """A repository in a temporary directory, with its configuration in tools/."""

    def __init__(self, files: dict[str, str]) -> None:
        self.directory: tempfile.TemporaryDirectory[str] = tempfile.TemporaryDirectory()
        self.root: Path = Path(self.directory.name).resolve()
        (self.root / 'tools').mkdir()
        (self.root / 'tools' / 'passes.toml').write_text(CONFIG_TEXT, encoding='utf-8')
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


class RepositoryTests(unittest.TestCase):
    def test_configuration_loads_and_every_pass_has_a_baseline(self) -> None:
        config: passes.Config = passes.load_config(passes.DEFAULT_CONFIG)
        self.assertTrue(config.passes)
        chosen: passes.Pass
        for chosen in config.passes:
            self.assertTrue(config.baseline_path(chosen.identifier).is_file(), chosen.identifier)
            passes.read_baseline(config.baseline_path(chosen.identifier))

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


if __name__ == '__main__':
    unittest.main()
