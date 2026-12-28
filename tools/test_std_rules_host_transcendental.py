#!/usr/bin/env python3
"""The host-transcendental rule of tools/std_rules.toml, against probes.

Negative control for the rule that keeps stx_vorbis's decoder off the host
libm: stx's own configuration, pointed at a scratch root holding the same
paths, must fail a probe in stx_vorbis/src that calls std::sin and a bare
exp, and must pass the same file calling stxlib::math, std::sqrt, a member
named cos and names that only end in sin or cos. (A declaration of a
function named like one, `double cos(double)`, reads as a call: the rule
has no use for one.) The rule must not apply outside
its paths (a probe in another package passes).

Run: python3 -B -m unittest discover -s tools -p test_std_rules_host_transcendental.py
"""
from __future__ import annotations

from pathlib import Path
import re
import sys
import tempfile
import unittest

TOOLS: Path = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import check_std_rules  # noqa: E402

CALLING: str = """#include <cmath>
double a(double x) { return std::sin(x); }
double b(double x) { return exp(x); }
"""

CLEAN: str = """#include <cmath>
#include <stxlib/math.hpp>
struct Shape;
double shape_cos(const Shape& shape, double x);
double a(double x) { return stxlib::math::sin(x) + stxlib::math::cospi(x); }
double b(double x) { return std::sqrt(x); }
double c(const Shape* shape, double x) { return shape->cos(x) + shape_cos(*shape, x); }
double engine_sin(double x);
double d(double x) { return engine_sin(x); }
// std::sin(x) in a comment is prose.
const char* e = "std::exp(x)";
"""


class HostTranscendentalTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        text: str = (TOOLS / 'std_rules.toml').read_text(encoding='utf-8')
        text = re.sub(r'(?m)^root = .*$', 'root = "."', text)
        text = re.sub(r'(?m)^allowance = .*$', 'allowance = "allowance.txt"', text)
        text = re.sub(r'(?m)^paths = .*$', 'paths = ["stx_vorbis/src", "stx_png/src"]', text)
        self.config = self.root / 'std_rules.toml'
        self.config.write_text(text, encoding='utf-8')
        (self.root / 'stx_vorbis' / 'src').mkdir(parents=True)
        (self.root / 'stx_png' / 'src').mkdir(parents=True)
        (self.root / 'stx_png' / 'src' / 'other.cpp').write_text(CALLING, encoding='utf-8')

    def tearDown(self) -> None:
        self.directory.cleanup()

    def run_rules(self) -> int:
        result: int = check_std_rules.main(['--config', str(self.config)])
        return result

    def test_host_calls_fail(self) -> None:
        (self.root / 'stx_vorbis' / 'src' / 'probe.cpp').write_text(CALLING, encoding='utf-8')
        self.assertEqual(self.run_rules(), 1)

    def test_owned_calls_pass(self) -> None:
        (self.root / 'stx_vorbis' / 'src' / 'probe.cpp').write_text(CLEAN, encoding='utf-8')
        self.assertEqual(self.run_rules(), 0)


if __name__ == '__main__':
    unittest.main()
