"""Unit tests for check_stxc_smells.py (the STXC smell triggers, summary group E)."""
from __future__ import annotations

from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_stxc_smells as smells  # noqa: E402


def source(text: str, path: str = 'src/sample.cpp') -> smells.Source:
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / path).parent.mkdir(parents=True, exist_ok=True)
        (root / path).write_text(text, encoding='utf-8')
        return smells.load(root, path)


def lines(findings: list[smells.Finding]) -> list[int]:
    return [finding.line for finding in findings]


class StripTests(unittest.TestCase):
    def test_lines_survive_prefixed_and_unterminated_literals(self) -> None:
        text = "char32_t c = U'x';\nint n = 1'000;\nauto s = \"open\nint m;\n"
        shown = smells.strip(text)
        self.assertEqual(shown.count('\n'), text.count('\n'))
        self.assertIn("1 000", shown)
        self.assertNotIn('x', shown.split('\n')[0].split('=')[1])


class DynamicCastTests(unittest.TestCase):
    def test_finds_casts_outside_the_catalogue(self) -> None:
        text = 'void f(Control& c) {\n    auto* b = dynamic_cast<Button*>(&c);\n}\n'
        self.assertEqual(lines(smells.find_dynamic_casts(source(text))), [2])

    def test_the_generated_catalogue_is_exempt(self) -> None:
        text = 'auto* b = dynamic_cast<Button*>(&c);\n'
        found = smells.find_dynamic_casts(source(text, 'src/abi/stable/events/abi_event_catalog.hpp'))
        self.assertEqual(found, [])

    def test_comments_and_literals_do_not_count(self) -> None:
        text = '// dynamic_cast<A*>(b)\nconst char* t = "dynamic_cast<A*>";\n'
        self.assertEqual(smells.find_dynamic_casts(source(text)), [])


class RawNewTests(unittest.TestCase):
    def test_owned_new_is_not_a_smell(self) -> None:
        text = ('std::unique_ptr<A> a(new A());\n'
                'std::shared_ptr<B> b{new B};\n'
                'holder.reset(new C);\n'
                'return CursorImagesPtr(new CursorImages());\n'
                'new (storage) D();\n'
                'void* operator new(std::size_t);\n')
        self.assertEqual(smells.find_raw_new(source(text)), [])

    def test_unowned_new_is_a_smell(self) -> None:
        text = 'static Registry* const value = new Registry();\nWork* w = new Work{};\n'
        self.assertEqual(lines(smells.find_raw_new(source(text))), [1, 2])

    def test_identical_lines_are_numbered(self) -> None:
        text = 'Work* w = new Work{};\nWork* w = new Work{};\n'
        keys = [finding.key for finding in smells.find_raw_new(source(text))]
        self.assertEqual(keys, ['Work* w = new Work{};', 'Work* w = new Work{}; #2'])


class ImplicitConstructorTests(unittest.TestCase):
    def test_single_argument_constructor_without_explicit(self) -> None:
        text = ('class A {\npublic:\n    A(int value);\n    explicit A(double value);\n'
                '    A(const A&) = default;\n    A(A&&) noexcept;\n    A(int a, int b);\n'
                '    A(std::nullptr_t) = delete;\n};\n')
        self.assertEqual(lines(smells.find_implicit_ctors(source(text))), [3])

    def test_defaults_and_rebinding_templates_count(self) -> None:
        text = ('template <class T> class Alloc {\npublic:\n    template <class U>\n'
                '    Alloc(const Alloc<U>&) noexcept {}\n    Alloc(int a, int b = 0);\n};\n')
        self.assertEqual(lines(smells.find_implicit_ctors(source(text))), [4, 5])

    def test_own_specialisation_spelt_out_is_a_copy_or_move(self) -> None:
        text = ('template <class Scalar, int N = 2> class Plan {\npublic:\n'
                '    Plan(Plan<Scalar, N>&& other) noexcept;\n    Plan(const Plan<Scalar, N>& other);\n'
                '    template <class Other> Plan(const Plan<Other, N>& other);\n};\n')
        self.assertEqual(lines(smells.find_implicit_ctors(source(text))), [5])

    def test_constrained_converting_constructor_counts(self) -> None:
        text = ('template <class T> class Weak {\npublic:\n    template <class U>\n'
                '        requires(Converts<U, T>::value)\n    Weak(const Shared<U>& owner) noexcept;\n'
                '    template <class U> requires Same<U, T> Weak(U* raw);\n};\n')
        self.assertEqual(lines(smells.find_implicit_ctors(source(text))), [5, 6])

    def test_attributes_on_the_class_head_do_not_hide_it(self) -> None:
        # [[clang::trivial_abi]] on Unique, Shared and Weak (stxlib 358ca39):
        # the head must still be read, or every converting constructor in
        # the class goes unseen.
        text = ('template <class T> class [[clang::trivial_abi]] Owner final {\npublic:\n'
                '    template <class Other> Owner(Owner<Other>&& other) noexcept;\n'
                '    Owner(Owner&& other) noexcept;\n};\n'
                'struct alignas(16) [[nodiscard]] Box {\n    Box(int value);\n};\n'
                'class EXPORT_MACRO Named {\npublic:\n    Named(int value);\n};\n')
        self.assertEqual(lines(smells.find_implicit_ctors(source(text))), [3, 7, 11])

    def test_member_function_named_like_a_type_is_not_a_constructor(self) -> None:
        text = 'struct A {\n    B make(int value);\n    static A A_from(int);\n};\n'
        self.assertEqual(smells.find_implicit_ctors(source(text)), [])


class ScopeTests(unittest.TestCase):
    def test_scope_file_sets_roots_owners_and_detectors(self) -> None:
        saved = (smells.ROOTS, smells.SKIPPED_PARTS, smells.DYNAMIC_CAST_EXEMPT, smells.DEFAULT_DETECTORS,
                 smells.REPOSITORY, smells.OWNERS, smells.OWNER_BEFORE)
        try:
            with tempfile.TemporaryDirectory() as folder:
                root = Path(folder)
                (root / smells.BASELINE_DIR).mkdir(parents=True)
                (root / smells.SCOPE_FILE).write_text(
                    '{"roots": ["pkg"], "owners": ["sk_sp"], "detectors": ["raw_new"], "repository": "stx"}',
                    encoding='utf-8')
                (root / 'pkg').mkdir()
                (root / 'pkg/a.cpp').write_text('sk_sp<A> a(new A());\nA* b = new A();\n', encoding='utf-8')
                (root / 'src').mkdir()
                (root / 'src/b.cpp').write_text('A* c = new A();\n', encoding='utf-8')
                smells.apply_scope(root)
                self.assertEqual(smells.source_files(root), ['pkg/a.cpp'])
                self.assertEqual(smells.DEFAULT_DETECTORS, ('raw_new',))
                self.assertEqual(smells.REPOSITORY, 'stx')
                self.assertEqual(lines(smells.find_raw_new(smells.load(root, 'pkg/a.cpp'))), [2])
        finally:
            (smells.ROOTS, smells.SKIPPED_PARTS, smells.DYNAMIC_CAST_EXEMPT, smells.DEFAULT_DETECTORS,
             smells.REPOSITORY, smells.OWNERS, smells.OWNER_BEFORE) = saved


class FloatEqualityTests(unittest.TestCase):
    def check(self, text: str) -> list[int]:
        found = source(text)
        return lines(smells.find_float_equality(found, smells.TypeIndex([found])))

    def tree(self, files: dict[str, str]) -> dict[str, list[int]]:
        """Each file's float findings, the index read from all of files."""
        loaded = [source(text, path) for path, text in files.items()]
        index = smells.TypeIndex(loaded)
        return {found.path: lines(smells.find_float_equality(found, index)) for found in loaded}

    def test_computed_compare_is_a_smell(self) -> None:
        self.assertEqual(self.check('bool f(double a, double b) {\n    return a * 2.0 == b;\n}\n'), [2])

    def test_zero_infinity_and_integers_are_cleared(self) -> None:
        text = ('bool f(double a, int n) {\n    if (a == 0.0) return true;\n'
                '    if (a == std::numeric_limits<double>::infinity()) return true;\n'
                '    return n == 3;\n}\n')
        self.assertEqual(self.check(text), [])

    def test_value_type_equality_is_cleared(self) -> None:
        text = ('struct P { double x; double y; };\n'
                'bool operator==(const P& left, const P& right) noexcept {\n'
                '    return left.x == right.x && left.y == right.y;\n}\n')
        self.assertEqual(self.check(text), [])

    def test_change_detection_is_cleared(self) -> None:
        text = ('void Box::set_width(double width) {\n    if (width == width_) return;\n    width_ = width;\n}\n'
                'struct Box { double width_; };\n')
        self.assertEqual(self.check(text), [])

    def test_pointer_tests_and_enumerators_are_not_floating(self) -> None:
        text = ('bool f(const double* a, Mode m) {\n    if (a == nullptr) return false;\n'
                '    return m == Mode::wide;\n}\n')
        self.assertEqual(self.check(text), [])

    def test_an_enumerator_clears_a_member_named_like_a_float(self) -> None:
        text = ('struct R { double maximum; };\nstruct T { double maximum; };\n'
                'bool f(const F& function) {\n    return function.maximum == Breadth::fixed;\n}\n')
        self.assertEqual(self.check(text), [])
        called = 'struct I { double height; };\nbool g(double estimate) {\n    return I::height(2.0) * 2.0 == estimate;\n}\n'
        self.assertEqual(self.check(called), [3])

    def test_a_local_declaration_wins_over_other_files(self) -> None:
        text = 'struct S { double count; };\nbool f(int count) {\n    return count == 4;\n}\n'
        self.assertEqual(self.check(text), [])

    NOISE = ''.join(f'struct Pixel{number} {{ std::uint32_t y; std::uint32_t level; std::uint32_t scale_; }};\n'
                    f'std::uint32_t level = {number}U;\n' for number in range(6))

    def test_a_name_resolves_per_file_not_by_tree_majority(self) -> None:
        floating = ('struct Box { double y; };\ndouble level = 1.0;\ndouble other_level = 2.0;\n'
                    'bool f(Box box, Box other) {\n    return box.y == other.y;\n}\n'
                    'bool g() {\n    return level == other_level;\n}\n')
        integral = ('struct Pixel { std::uint32_t y; };\nbool h(Pixel p, Pixel q) {\n    return p.y == q.y;\n}\n')
        found = self.tree({'src/box.cpp': floating, 'src/pixel.cpp': integral,
                           **{f'src/noise{number}.cpp': self.NOISE for number in range(4)}})
        self.assertEqual(found['src/box.cpp'], [5, 8])
        self.assertEqual(found['src/pixel.cpp'], [])

    def test_a_member_resolves_from_its_class_header(self) -> None:
        header = ('class Widget {\npublic:\n    bool matches(const Widget& other) const;\n'
                  '    double scale() const noexcept;\nprivate:\n    double scale_{1.0};\n    std::uint32_t count_{};\n};\n')
        body = ('bool Widget::matches(const Widget& other) const {\n'
                '    if (count_ != other.count_) return false;\n'
                '    return scale_ == other.scale_ && scale() == other.scale();\n}\n')
        found = self.tree({'include/gui_forms/widget.hpp': header, 'src/widget.cpp': body,
                           **{f'src/noise{number}.cpp': self.NOISE for number in range(4)}})
        self.assertEqual(found['src/widget.cpp'], [3, 3])

    def test_pointers_iterators_durations_and_enums_are_not_floating(self) -> None:
        text = ('enum class Level { low, high };\n'
                'bool f(const double* p, const double* end) {\n    return p == end;\n}\n'
                'bool g(std::vector<double>::const_iterator it, std::vector<double>::const_iterator last) {\n'
                '    return it != last;\n}\n'
                'bool h(std::chrono::steady_clock::duration elapsed, std::chrono::duration<double> budget) {\n'
                '    return elapsed == budget;\n}\n'
                'bool k(Level level, Level wanted) {\n    return level == wanted;\n}\n'
                'bool m(const double* p, const double* end) {\n    return *p == *end;\n}\n')
        self.assertEqual(self.check(text), [15])

    def test_arithmetic_is_not_a_pointer_declaration(self) -> None:
        text = 'double f(double a, double b) {\n    const double c = a * b;\n    return c == b * 0.5;\n}\n'
        self.assertEqual(self.check(text), [3])

    def test_auto_locals_take_their_initialisers_type(self) -> None:
        text = ('struct Box { double y; std::uint32_t row; };\n'
                'double measured(int count);\n'
                'bool f(Box box, const std::vector<double>& values, int n) {\n'
                '    const auto literal = 1.5;\n'
                '    const auto& chained = box.y;\n'
                '    const auto cast = static_cast<double>(n);\n'
                '    const auto called = measured(n);\n'
                '    const auto floored = std::floor(box.y);\n'
                '    const auto sine = stxlib::math::sin(box.y);\n'
                '    const auto row = box.row;\n'
                '    const auto count = 3;\n'
                '    for (const auto& value : values) {\n'
                '        if (value == literal) continue;\n'
                '    }\n'
                '    const bool a = chained == cast;\n'
                '    const bool b = called == floored;\n'
                '    const bool c = sine == literal;\n'
                '    const bool d = row == count;\n'
                '    return a && b && c && d;\n}\n')
        self.assertEqual(self.check(text), [13, 15, 16, 17])

    def test_an_alias_reaches_its_class(self) -> None:
        header = 'struct Point { double x; double y; };\nusing GFPoint = Point;\n'
        body = ('void move(GFPoint at, Point area) {\n    GFPoint kept = at;\n    kept.x = area.x * 2.0;\n'
                '    if (kept.x != at.x || kept.y != at.y) warp(kept);\n}\n')
        found = self.tree({'include/gui_forms/point.hpp': header, 'src/surface/move.mm': body})
        self.assertEqual(found['src/surface/move.mm'], [4, 4])

    def test_unrelated_declarations_elsewhere_do_not_change_a_file(self) -> None:
        code = ('struct Box { double y; double height; };\nstruct Cell { std::uint32_t y; };\n'
                'bool f(Box a, Box b, Cell c, Cell d, std::uint32_t height) {\n'
                '    const bool row = a.y == b.y || c.y == d.y;\n    return row && a.height == b.height && height == 4U;\n}\n')
        alone = self.tree({'src/code.cpp': code})['src/code.cpp']
        floating = ''.join(f'double y{number};\ndouble y = {number}.5;\ndouble height = 1.0;\n' for number in range(8))
        crowded = self.tree({'src/code.cpp': code, 'src/noise.cpp': self.NOISE, 'src/floating.cpp': floating})
        self.assertEqual(alone, [4, 5])
        self.assertEqual(crowded['src/code.cpp'], alone)


class RecursionTests(unittest.TestCase):
    def run_gate(self, code: str, cycles: str, verdicts: str = '') -> list[smells.Finding]:
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'src').mkdir()
            (root / 'src/walk.cpp').write_text(code, encoding='utf-8')
            (root / smells.BASELINE_DIR).mkdir(parents=True)
            (root / smells.CYCLES_FILE).write_text(cycles, encoding='utf-8')
            sources = {path: smells.load(root, path) for path in smells.source_files(root)}
            baseline: dict[tuple[str, str], str] = {}
            if verdicts:
                (root / smells.BASELINE_DIR / 'recursion.txt').write_text(verdicts, encoding='utf-8')
                baseline = smells.read_baseline(root / smells.BASELINE_DIR / 'recursion.txt')
            report: list[tuple[str, str, str, int]] = []
            return smells.find_recursion(root, sources, smells.defined_constants(sources), baseline, report)

    LIMIT = 'inline constexpr std::size_t maximum_walk_depth = 8U;\n'

    def test_annotated_member_passes(self) -> None:
        code = self.LIMIT + ('// Walks the tree.\n// recursion-bound: maximum_walk_depth; stack 64 bytes per level\n'
                             'void walk(Node& node) {\n    for (Node& child : node.children) walk(child);\n}\n')
        self.assertEqual(self.run_gate(code, 'walk @ src/walk.cpp\n'), [])

    def test_unannotated_member_fails(self) -> None:
        code = 'void walk(Node& node) {\n    for (Node& child : node.children) walk(child);\n}\n'
        found = self.run_gate(code, 'walk @ src/walk.cpp\n')
        self.assertEqual([f.key for f in found], ['unbounded walk'])

    def test_an_unknown_limit_fails(self) -> None:
        code = '// recursion-bound: no_such_limit; stack 64 bytes per level\nvoid walk(Node& node) {\n    walk(node);\n}\n'
        found = self.run_gate(code, 'walk @ src/walk.cpp\n')
        self.assertEqual([f.key for f in found], ['unknown-limit no_such_limit walk'])

    def test_a_reentry_verdict_covers_its_cycle(self) -> None:
        code = 'void a() {\n    b();\n}\nvoid b() {\n    a();\n}\n'
        verdicts = 'tools/stxc_smells/recursion_cycles.txt | cycle a > b | re-entry: once\n'
        found = self.run_gate(code, 'a @ src/walk.cpp\nb @ src/walk.cpp\n', verdicts)
        self.assertEqual([f.key for f in found], ['cycle a > b'])

    def test_a_vanished_member_is_reported(self) -> None:
        found = self.run_gate('void other() {\n}\n', 'walk @ src/walk.cpp\n')
        self.assertEqual([f.key for f in found], ['gone walk'])


if __name__ == '__main__':
    unittest.main()
