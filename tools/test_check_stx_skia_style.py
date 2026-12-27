"""check_stx_skia_style accepts exactly the allowance and refuses every growth.

Each case builds a small stx_skia-shaped tree in a temporary directory, with a
file whose findings are known (one `auto`, one `->`), and runs the checker's
main over it.
"""
from __future__ import annotations
import contextlib
import io
from pathlib import Path
import tempfile
import unittest

import check_stx_skia_style

# Two findings: explicit-type and arrow-or-trailing-return.
TWO_FINDINGS: str = 'int f(int* p) {\n    auto v = 1;\n    return p->x + v;\n}\n'
CLEAN: str = 'int g(int value) {\n    return value;\n}\n'


class AllowanceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory: tempfile.TemporaryDirectory[str] = tempfile.TemporaryDirectory()
        self.root: Path = Path(self.directory.name) / 'stx_skia'
        (self.root / 'skia' / 'src').mkdir(parents=True)
        (self.root / 'src').mkdir()
        (self.root / 'skia' / 'src' / 'imported.cpp').write_text(TWO_FINDINGS, encoding='utf-8')
        (self.root / 'src' / 'own.cpp').write_text(CLEAN, encoding='utf-8')

    def tearDown(self) -> None:
        self.directory.cleanup()

    def write_allowance(self, text: str) -> None:
        (self.root / check_stx_skia_style.ALLOWANCE_NAME).write_text(text, encoding='utf-8')

    def run_checker(self, extra: list[str] | None = None) -> tuple[int, str]:
        arguments: list[str] = ['--root', str(self.root)]
        if extra is not None:
            arguments.extend(extra)
        output: io.StringIO = io.StringIO()
        status: int = 0
        with contextlib.redirect_stdout(output):
            status = check_stx_skia_style.main(arguments)
        return status, output.getvalue()

    def test_exact_allowance_passes(self) -> None:
        self.write_allowance('# comment\n2 skia/src/imported.cpp\n')
        status, output = self.run_checker()
        self.assertEqual(status, 0, output)

    def test_unlisted_file_fails(self) -> None:
        self.write_allowance('2 skia/src/imported.cpp\n')
        (self.root / 'src' / 'own.cpp').write_text(TWO_FINDINGS, encoding='utf-8')
        status, output = self.run_checker()
        self.assertEqual(status, 1)
        self.assertIn('src/own.cpp: 2 findings in a file the allowance does not list', output)

    def test_raised_count_fails(self) -> None:
        self.write_allowance('1 skia/src/imported.cpp\n')
        status, output = self.run_checker()
        self.assertEqual(status, 1)
        self.assertIn('more than the 1 allowed', output)

    def test_lowered_count_fails_until_the_entry_is_lowered(self) -> None:
        self.write_allowance('3 skia/src/imported.cpp\n')
        status, output = self.run_checker()
        self.assertEqual(status, 1)
        self.assertIn('fewer than the 3 listed', output)

    def test_clean_listed_file_fails_until_removed(self) -> None:
        self.write_allowance('2 skia/src/imported.cpp\n1 src/own.cpp\n')
        status, output = self.run_checker()
        self.assertEqual(status, 1)
        self.assertIn('src/own.cpp: listed but has no findings', output)

    def test_malformed_line_is_refused(self) -> None:
        self.write_allowance('skia/src/imported.cpp 2\n')
        with self.assertRaises(ValueError):
            self.run_checker()

    def test_write_allowance_only_shrinks(self) -> None:
        self.write_allowance('5 skia/src/imported.cpp\n4 src/gone.cpp\n')
        status, output = self.run_checker(['--write-allowance'])
        self.assertEqual(status, 0, output)
        allowance: dict[str, int] = check_stx_skia_style.read_allowance(self.root / check_stx_skia_style.ALLOWANCE_NAME)
        self.assertEqual(allowance, {'skia/src/imported.cpp': 2})

    def test_write_allowance_refuses_growth(self) -> None:
        original: str = '1 skia/src/imported.cpp\n'
        self.write_allowance(original)
        status, output = self.run_checker(['--write-allowance'])
        self.assertEqual(status, 1)
        self.assertIn('may only shrink', output)
        written: str = (self.root / check_stx_skia_style.ALLOWANCE_NAME).read_text(encoding='utf-8')
        self.assertEqual(written, original)


# C library transcendental calls, each on its own line: the checker must name all four.
C_LIBRARY_CALLS: str = ('float f(float x) {\n    return std::sin(x)\n        + powf(x, 2.0f)\n'
                        '        + ::cbrt(x)\n        + __builtin_expf(x);\n}\n')
# The same names where they are not C library calls: STXlib's functions, members, longer names,
# comments, strings and the exact functions that stay.
NOT_C_LIBRARY_CALLS: str = ('// std::sin(x) in a comment\n/* pow(x, y) */\n'
                            'float g(float x, S s) {\n    const char* t = "exp(x)";\n'
                            '    return stxlib::math::sin(x) + s.log(x) + s->exp(x) + approx_log2(x)\n'
                            '        + std::sqrt(x) + std::fmod(x, 2.0f) + std::floor(x) + sinpi_kernel(x);\n}\n')


# fmin and fmax in each form, and compare-and-select and longer names that are not calls.
MIN_MAX_CALLS: str = ('float h(float a, float b) {\n    return std::fminf(a, b)\n        + fmax(a, b)\n'
                      '        + __builtin_fmaxf(a, b)\n        + (a < b ? a : b) + fminimum_kernel(a);\n}\n')


class MathCallTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory: tempfile.TemporaryDirectory[str] = tempfile.TemporaryDirectory()
        self.root: Path = Path(self.directory.name) / 'stx_skia'
        (self.root / 'skia' / 'src').mkdir(parents=True)
        (self.root / check_stx_skia_style.ALLOWANCE_NAME).write_text('# none\n', encoding='utf-8')

    def tearDown(self) -> None:
        self.directory.cleanup()

    def test_c_library_calls_fail_with_their_lines(self) -> None:
        (self.root / 'skia' / 'src' / 'calls.h').write_text(C_LIBRARY_CALLS, encoding='utf-8')
        calls: list[check_stx_skia_style.MathCall] = check_stx_skia_style.c_library_math_calls(self.root)
        self.assertEqual([(call.line, call.name) for call in calls], [(2, 'sin'), (3, 'pow'), (4, 'cbrt'), (5, 'exp')])
        output: io.StringIO = io.StringIO()
        with contextlib.redirect_stdout(output):
            status: int = check_stx_skia_style.main(['--root', str(self.root)])
        self.assertEqual(status, 1)
        self.assertIn("skia/src/calls.h:2: calls the C library's sin", output.getvalue())

    def test_fmin_and_fmax_fail_with_their_lines(self) -> None:
        (self.root / 'skia' / 'src' / 'bounds.cpp').write_text(MIN_MAX_CALLS, encoding='utf-8')
        calls: list[check_stx_skia_style.MathCall] = check_stx_skia_style.c_library_math_calls(self.root)
        self.assertEqual([(call.line, call.name) for call in calls], [(2, 'fmin'), (3, 'fmax'), (4, 'fmax')])
        output: io.StringIO = io.StringIO()
        with contextlib.redirect_stdout(output):
            status: int = check_stx_skia_style.main(['--root', str(self.root)])
        self.assertEqual(status, 1)
        self.assertIn("skia/src/bounds.cpp:2: calls the C library's fmin; write a compare and select", output.getvalue())

    def test_stxlib_members_comments_and_exact_functions_pass(self) -> None:
        (self.root / 'skia' / 'src' / 'clean.cpp').write_text(NOT_C_LIBRARY_CALLS, encoding='utf-8')
        calls: list[check_stx_skia_style.MathCall] = check_stx_skia_style.c_library_math_calls(self.root)
        self.assertEqual(calls, [])


if __name__ == '__main__':
    unittest.main()
