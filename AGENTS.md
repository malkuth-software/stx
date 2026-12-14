# stx implementation guardrails

This repository holds the stx libraries (README.md). Each package directory
is self-contained: it may not include, link or depend on another repository's
sources, and depends on another stx package only through that package's
installed CMake config (`stx_png` on `stx_zlib`). No package includes a
GUI.Forms header.

## Code style (mandatory)

All first-party C++ follows the programming house style, kept in
`falseywinchnet/EpistemicGPT` as `programming-house-style.md` (GUI.Forms
carries a verbatim copy as `planning/PROGRAMMING_HOUSE_STYLE.md`). Read it in
full before writing or changing code. Before committing, run the checkers
from the pinned template_harness over everything you touched:

```text
python3 template_harness/harness/lock.py --lock harness.lock checkout template_harness
python3 -B template_harness/harness/check_house_style.py stx_zlib stx_png stx_map stx_fontpack stx_rtf2md stx_vorbis stx_svg stx_json
python3 -B template_harness/harness/check_lifetime_rules.py stx_map stx_fontpack stx_skia stx_svg stx_json
python3 -B tools/check_stx_skia_style.py
```

`stx_skia/skia/` holds files imported from Skia that are still being
converted; `tools/check_stx_skia_style.py` checks every C++ file in
`stx_skia/` against the shrink-only allowance `stx_skia/house_style_allowance.txt`
(`stx_skia/AGENTS.md`).

## Boundaries

- C++20; C only where a package already has it (`stx_vorbis`).
- `stx_skia` is CPU only: no Ganesh, Graphite, GL, Vulkan, Metal, Direct3D,
  Dawn or WebGPU is compiled, linked or probed.
- No GPU, no platform UI, no network access at build or run time.
- A package's public headers carry no third-party types.
- Each package keeps its LICENSE (and PROVENANCE.md, where it has one) current;
  a change derived from other work names it there.
- Memory errors and undefined behaviour are defects; the sanitizer jobs in
  `.github/workflows/` (dispatch) and the local sanitizer runs must stay clean.

## Workflow

Workers commit on local branches and never push; the coordinator folds and
lands them (template_harness `docs/workflow.md`).

## M4 CPU kernel checks

Run from the stx root. The check runs blit, gradient and glyph contracts in
release and with ASan plus UBSan. The second run compares gradient and glyph
outputs and timings against the pinned GUI.Forms intake. Keep the reference
outside the package so the style gate sees only the current sources.

```sh
cxx=/Volumes/Storage/gui_forms_integration/san-399797694/.toolchain/llvm-23.1.7-gf1-macos-arm64-1f451cec03ff7e8f/bin/clang++
~/.local/bin/m4build -- env CXX="$cxx" bash stx_skia/tools/compare_rows.sh check
ref=$(mktemp -d .row-reference.XXXXXX)
for kind in gradient glyph; do
    git show "f02cbd9a6ece4de6df60c87805ee0275b237fce9:stx_skia/src/${kind}_kernels.cpp" > "$ref/base-$kind.cpp"
done
~/.local/bin/m4build -- env CXX="$cxx" bash stx_skia/tools/compare_rows.sh rows "$ref"
rm "$ref/base-gradient.cpp" "$ref/base-glyph.cpp"
rmdir "$ref"
```

The mirror retains the checked reference under stx_skia/build/tune for
repeat runs. That directory also holds rows.csv and the compiler's loop
vectorization reports.

For the CPU gradient, mask, blur and shadow comparison, run from the STX
root. Run save once on the baseline before editing the kernels. It keeps
the four source files in stx_skia/build/paint-sweep/reference on the M4
and refuses to replace an existing reference. Reuse it for repeat runs.

```sh
~/.local/bin/m4build -- /opt/homebrew/bin/python3 -B stx_skia/tools/paint_sweep.py save
~/.local/bin/m4build -- bash -ec '
    export PATH=/opt/homebrew/opt/llvm/bin:/opt/homebrew/bin:$PATH
    cd stx_skia
    b=build/paint-sweep/native
    cmake -G Ninja -S . -B "$b" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang \
        -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++ \
        -DSTX_SKIA_TESTS=OFF -DSTX_SKIA_INSTALL=OFF
    cmake --build "$b" -j7'
~/.local/bin/m4build -- /opt/homebrew/bin/python3 -B stx_skia/tools/paint_sweep.py before after checked
```

Both variants link the same native Release archives. The checked run
instruments the four kernel objects and the probe with ASan and UBSan
(excluding vptr). Compare Release timings only. Both runs compare all
captured bytes against the reference.
