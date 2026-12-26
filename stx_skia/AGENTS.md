# stx_skia working contract

stx_skia is the CPU Skia derivative GUI.Forms draws with: the intake pruned to
the CPU closure GUI.Forms reaches, then converted to house style and measured.
It is the stx package `stx_skia/` (it lived in GUI.Forms until 2026-11-05;
GUI.Forms now consumes it through its stx.lock). The repository `AGENTS.md` and
the programming house style it names apply here in full; this file adds what is
particular to this directory.

Read docs/INTAKE.md, docs/PLAN.md and PROVENANCE.md before edits. Preserve the
actual consumer contract; do not substitute a rectangle-only renderer for the
required drawing library. No GPU backend is admitted. Codec and font-backend
ownership stays outside this library.

The imported files under `skia/` are third-party source being converted. The
house-style findings still in them are listed, file by file, in
`house_style_allowance.txt`; `tools/check_stx_skia_style.py` (at the stx
root) fails on any finding not listed, on a count that rises, and on an entry
that is now lower or clean, so the list only shrinks. New or rewritten C++
follows the full house style. Keep mechanical rewrites separate from algorithm
changes and keep upstream notices and source provenance.

Source inventory is not a link dependency proof. A function absent from direct
consumer calls can still be an internal prerequisite. Preserve upstream test
sources relevant to retained behavior. Record negative measurements too.

## Profiles

From this directory, with the pinned LLVM toolchain on the path:

```sh
sh tools/build_native.sh candidate
python3 tools/check_corpora.py build/candidate
sh tools/build_native.sh candidate-sanitize
```

`candidate` builds and tests this tree and writes its corpora.
`check_corpora.py` requires every corpus file to match stx_skia's own record
for the host, `recorded/<host>/corpora.json`; stx_skia is checked against what
it produced before, never against another library. `tools/check_records.py` requires every
host's record to equal every other host's, except the memory-layout files
`tests/layout_corpora.txt` names. A deliberate corpus change
is recorded again with `--record` in the same commit, whose message names the
files and the cause. The timing tools (`tools/measure_*.py`) check their
workloads' output digests and report medians against `recorded/<host>/timings/`
the same way (`tools/recorded.py`). `candidate-sanitize` runs the suite under
AddressSanitizer and UndefinedBehaviorSanitizer with diagnostics on the console;
a memory error or undefined behaviour is a defect to fix. Generated output goes
under `build/`.

The `stx_skia_*_stops_*` tests run a program in a mode that breaks a
Release-checked precondition; `cmake/expect_stop.cmake` passes only when the
program ends in the trap that check raises, not in any other crash. A negative
control (proving a test fails on the code it guards against) runs in a fresh
build tree, or after `cmake --build <tree> --clean-first`, so stale objects
cannot stand in for the code under test.

`tools/verify_installed.sh` requires fresh installation output directories.
No blanket fast-math, guessed restrict contracts, or unmeasured SIMD speed
claims. New SIMD work targets the common 128-bit SSE/NEON width and portable
compiler-visible kernels; imported upstream optimized code is retained as the
reference.
