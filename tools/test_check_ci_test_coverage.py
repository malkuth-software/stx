#!/usr/bin/env python3
"""Tests of check_ci_test_coverage.py: a package whose tests no CI job runs is reported.

The negative controls build small trees in a temporary directory: a package
with tests and a workflow that never runs them must be reported; the same
tree with a ctest of the package's own build, of the root, or a package
script that calls ctest must not; a root build that leaves the package out,
or a -R filter that selects none of its tests, must be reported again. The
last test runs the check on this repository.
"""
from __future__ import annotations
from pathlib import Path
import tempfile
import unittest

import check_ci_test_coverage

PACKAGE_CMAKE: str = 'add_test(NAME stx_demo_tests COMMAND stx_demo_tests)\n'
OTHER_CMAKE: str = 'add_test(NAME stx_other_tests COMMAND stx_other_tests)\n'


def make_tree(root: Path, workflow: str) -> None:
    (root / 'stx_demo').mkdir()
    (root / 'stx_demo' / 'CMakeLists.txt').write_text(PACKAGE_CMAKE, encoding='utf-8')
    (root / 'stx_other').mkdir()
    (root / 'stx_other' / 'CMakeLists.txt').write_text(OTHER_CMAKE, encoding='utf-8')
    (root / 'stx_quiet').mkdir()
    (root / 'stx_quiet' / 'CMakeLists.txt').write_text('add_library(stx_quiet x.cpp)\n', encoding='utf-8')
    (root / '.github' / 'workflows').mkdir(parents=True)
    (root / '.github' / 'workflows' / 'ci.yml').write_text(workflow, encoding='utf-8')


OTHER_RUN: str = (
    'jobs:\n  build:\n    steps:\n'
    '      - name: Other\n        run: |\n'
    '          cmake -S stx_other -B .build/other -G Ninja\n'
    '          ctest --test-dir .build/other --output-on-failure\n')


class CoverageTests(unittest.TestCase):
    def findings(self, workflow: str) -> list[str]:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            make_tree(root, workflow)
            result = check_ci_test_coverage.check(root)
        return result

    def test_unrun_package_is_reported(self) -> None:
        findings = self.findings(OTHER_RUN)
        self.assertEqual(len(findings), 1)
        self.assertTrue(findings[0].startswith('stx_demo:'))

    def test_package_without_tests_is_not_reported(self) -> None:
        findings = self.findings(OTHER_RUN)
        self.assertFalse(any(finding.startswith('stx_quiet') for finding in findings))

    def test_own_build_covers(self) -> None:
        workflow = OTHER_RUN + (
            '      - name: Demo\n        run: |\n'
            '          cmake -S "$GITHUB_WORKSPACE/stx_demo" -B "$GITHUB_WORKSPACE/.build/demo" \\\n'
            '            -G Ninja\n'
            '          ctest --test-dir .build/demo --output-on-failure\n')
        self.assertEqual(self.findings(workflow), [])

    def test_loop_covers(self) -> None:
        workflow = (
            'jobs:\n  build:\n    steps:\n'
            '      - name: All\n        run: |\n'
            '          for package in stx_demo stx_other; do\n'
            '            cmake -S $package -B .build/$package -G Ninja\n'
            '            ctest --test-dir .build/$package --output-on-failure\n'
            '          done\n')
        self.assertEqual(self.findings(workflow), [])

    def test_root_build_covers_and_switches_leave_out(self) -> None:
        workflow = (
            'jobs:\n  build:\n    steps:\n'
            '      - name: Root\n        run: |\n'
            '          cmake -S . -B .build/root -G Ninja -DSTX_BUILD_TESTS=ON\n'
            '          ctest --test-dir .build/root\n')
        self.assertEqual(self.findings(workflow), [])
        without_tests = workflow.replace('-DSTX_BUILD_TESTS=ON', '-DSTX_BUILD_TESTS=OFF')
        self.assertEqual(len(self.findings(without_tests)), 2)

    def test_filter_that_selects_nothing_is_reported(self) -> None:
        workflow = (
            'jobs:\n  build:\n    steps:\n'
            '      - name: Root\n        run: |\n'
            '          cmake -S . -B .build/root -G Ninja\n'
            "          ctest --test-dir .build/root -R '^stx_other'\n")
        findings = self.findings(workflow)
        self.assertEqual(len(findings), 1)
        self.assertTrue(findings[0].startswith('stx_demo:'))

    def test_configure_without_ctest_is_reported(self) -> None:
        workflow = OTHER_RUN + (
            '      - name: Demo build only\n        run: |\n'
            '          cmake -S stx_demo -B .build/demo -G Ninja\n'
            '          cmake --build .build/demo\n')
        self.assertEqual(len(self.findings(workflow)), 1)

    def test_package_script_with_ctest_covers(self) -> None:
        workflow = OTHER_RUN + (
            '      - name: Demo script\n        working-directory: stx_demo\n'
            '        run: sh tools/build.sh candidate\n')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            make_tree(root, workflow)
            (root / 'stx_demo' / 'tools').mkdir()
            (root / 'stx_demo' / 'tools' / 'build.sh').write_text('ctest --test-dir "$tree"\n', encoding='utf-8')
            self.assertEqual(check_ci_test_coverage.check(root), [])
            # The same script without a ctest covers nothing.
            (root / 'stx_demo' / 'tools' / 'build.sh').write_text('cmake --build "$tree"\n', encoding='utf-8')
            self.assertEqual(len(check_ci_test_coverage.check(root)), 1)

    def test_this_repository(self) -> None:
        root = Path(__file__).resolve().parent.parent
        self.assertEqual(check_ci_test_coverage.check(root), [])


if __name__ == '__main__':
    unittest.main()
