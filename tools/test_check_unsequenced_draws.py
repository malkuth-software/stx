"""Unit tests for check_unsequenced_draws.py: every form of two unsequenced
draws from one generator is found, and every sequenced form (the negative
controls) is left alone. The last test runs the check on the repository."""
from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_unsequenced_draws as draws  # noqa: E402

PRELUDE = '''
struct Sequence {
    unsigned next();
    unsigned pick(unsigned count);
};
float pick_float(Sequence& sequence) {
    return static_cast<float>(sequence.next());
}
void run(Sequence& sequence, unsigned long long state) {
'''
POSTLUDE = '\n}\n'


def findings(body: str) -> list[int]:
    """Lines (counted in body, from 1) reported for body inside run()."""
    offset = PRELUDE.count('\n')
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / 'driver.cpp'
        path.write_text(PRELUDE + body + POSTLUDE, encoding='utf-8')
        lines = draws.check_file(path)
    return [line - offset for line in lines]


class FoundTests(unittest.TestCase):
    """Each unsequenced form is reported."""

    def test_member_draws_in_two_arguments(self) -> None:
        self.assertEqual(findings('use(sequence.next(), sequence.next());\n'), [1])

    def test_helper_draws_in_two_arguments(self) -> None:
        self.assertEqual(findings('Point p = Point::Make(pick_float(sequence), pick_float(sequence));\n'), [1])

    def test_constructor_arguments(self) -> None:
        self.assertEqual(findings('const Point p(pick_float(sequence), pick_float(sequence));\n'), [1])

    def test_multi_line_call(self) -> None:
        body = 'matrix.setAll(pick_float(sequence),\n              1,\n              pick_float(sequence));\n'
        self.assertEqual(findings(body), [3])

    def test_draw_inside_a_cast_and_an_index(self) -> None:
        body = 'make(kInts[sequence.pick(4)], static_cast<int>(sequence.next() % 9));\n'
        self.assertEqual(findings(body), [1])

    def test_operands_of_plus(self) -> None:
        self.assertEqual(findings('const double x = sequence.pick(8) + sequence.pick(4) / 4.0;\n'), [1])

    def test_operands_of_comparison(self) -> None:
        self.assertEqual(findings('const bool b = sequence.next() < sequence.next();\n'), [1])

    def test_two_subscripts(self) -> None:
        self.assertEqual(findings('const int v = grid[sequence.pick(3)][sequence.pick(4)];\n'), [1])

    def test_generator_handed_to_two_calls(self) -> None:
        self.assertEqual(findings('use(make(sequence, 1), make(sequence, 2));\n'), [1])

    def test_free_drawing_function(self) -> None:
        self.assertEqual(findings('const unsigned long long v = next_random(state) ^ next_random(state);\n'), [1])

    def test_draw_in_return(self) -> None:
        self.assertEqual(findings('return Point::Make(pick_float(sequence), pick_float(sequence));\n'), [1])

    def test_each_statement_reported(self) -> None:
        body = 'use(sequence.next(), sequence.next());\nuse(sequence.next(), sequence.next());\n'
        self.assertEqual(findings(body), [1, 2])


class SequencedTests(unittest.TestCase):
    """Negative controls: sequenced draws are not reported."""

    def test_named_locals(self) -> None:
        body = 'const float x = pick_float(sequence);\nconst float y = pick_float(sequence);\nuse(x, y);\n'
        self.assertEqual(findings(body), [])

    def test_braced_list(self) -> None:
        self.assertEqual(findings('const Point p{pick_float(sequence), pick_float(sequence)};\n'), [])

    def test_braced_assignment(self) -> None:
        self.assertEqual(findings('point = {pick_float(sequence), pick_float(sequence)};\n'), [])

    def test_conditional_operator(self) -> None:
        self.assertEqual(findings('const unsigned v = sequence.pick(2) == 0 ? 7 : sequence.next();\n'), [])

    def test_logical_and(self) -> None:
        self.assertEqual(findings('const bool b = sequence.next() % 2 && sequence.next() % 3;\n'), [])

    def test_shift_chain(self) -> None:
        self.assertEqual(findings('stream << sequence.next() << sequence.next();\n'), [])

    def test_nested_draw(self) -> None:
        self.assertEqual(findings('const unsigned v = sequence.pick(1 + sequence.pick(3));\n'), [])

    def test_one_draw_per_call(self) -> None:
        self.assertEqual(findings('use(sequence.next(), 3, other.next());\n'), [])

    def test_condition_and_body(self) -> None:
        body = 'if (sequence.next() % 2) {\n    use(sequence.next());\n}\n'
        self.assertEqual(findings(body), [])

    def test_for_header(self) -> None:
        self.assertEqual(findings('for (unsigned i = sequence.next(); i < 4; i += sequence.next()) {\n}\n'), [])

    def test_comment_and_string(self) -> None:
        body = '// use(sequence.next(), sequence.next());\nlog("use(sequence.next(), sequence.next())");\n'
        self.assertEqual(findings(body), [])

    def test_unrelated_object_with_next(self) -> None:
        self.assertEqual(findings('use(forward.next(), backward.next());\n'), [])


class RepositoryTests(unittest.TestCase):
    def test_drivers_draw_in_order(self) -> None:
        root = Path(__file__).resolve().parents[1]
        self.assertTrue(draws.scanned_files(root))
        self.assertEqual(draws.check(root), [])


if __name__ == '__main__':
    unittest.main()
