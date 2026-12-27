# Instruction-set profiles

GUI.Forms ships stx_skia at the compiler's baseline, SSE2 on x86-64, NEON on arm64 and SIMD128 on
WebAssembly, plus one wider tier on x86-64: AVX2 with FMA, chosen at run time (see "SIMD tiers"
below). At each tier a kernel family runs one of two forms, its hand-written intrinsics or
autovectorized portable code (see "SIMD paths"). Skia's own
run-time dispatch is otherwise removed (`cmake/prune.cmake`, `STX_SKIA_SIMD_TIERS`). Each
baseline path that ships is checked here against a scalar build of the same source, first for
its pixels and then for its speed, and the AVX2 tier against the baseline. Wider x86 builds are
measured beside them, so a decision about the baseline can rest on numbers. They are never
shipped.

## The profiles

`STX_SKIA_ISA` (`cmake/isa.cmake`) selects one; `tools/build_native.sh` names each profile.

| Profile | `STX_SKIA_ISA` | What is compiled |
|---|---|---|
| `candidate` | `baseline` | SSE2, NEON or Wasm SIMD128 |
| `candidate-scalar` | `scalar` | no intrinsics, no vectors, no fused multiply-add |
| `candidate-x86-64-v2` | `x86-64-v2` | SSE4.2 (x86-64 only) |
| `candidate-x86-64-v3` | `x86-64-v3` | AVX2 and FMA (x86-64 only), the avx2_fma tier's unfused rounding |

**The scalar reference** uses Skia's own switches and takes vectors away from the compiler too:
- **skvx** stores plain arrays (`SKVX_DISABLE_SIMD`).
- **The raster pipeline** compiles its portable one-pixel stages (`SKRP_CPU_SCALAR`). It then has
  no low-precision stages, so it renders every pipeline at high precision.
- **Hand-written SSE2 blocks** (blitters, row and mask kernels) are not compiled on x86-64:
  `SK_CPU_X64_LEVEL=0` is below every SSE level. Scalar floating point still uses SSE
  registers there, which is not SIMD.
- **NEON blocks** are not compiled on arm64: `-march=armv8.5-a+nosimd` leaves `__ARM_NEON`
  undefined, so `SK_ARM_HAS_NEON` is never defined.
- **The compiler** neither vectorizes nor contracts: `-fno-vectorize -fno-slp-vectorize
  -ffp-contract=off`, for the tests' inline Skia code as well as the library.
- **STXlib**, whose `stxlib::math` gives stx_skia its transcendental functions, is the same
  build in every profile: it is configured in its own tree (`tools/build_native.sh`,
  `<root>/stxlib`) with its own flags, which turn contraction off, so none of these flags
  reaches it.

The flags apply to every target in the stx_skia directory, so the tests and the library agree
on vector layouts. A profile other than `baseline` is for standalone stx_skia builds only;
CMake refuses it inside GUI.Forms.

## SIMD tiers

`include/stx_skia/simd.hpp` names three levels, after STXlib's (and BFFT's): `scalar`,
`vector128` (SSE2, NEON or wasm SIMD128, the baseline) and `avx2_fma` (AVX2 and FMA at 256 bits). There is no
AVX-only, SSSE3, SSE4 or AVX-512 tier.
- **What has two tiers.** On x86-64 builds of the `baseline` profile, `cmake/prune.cmake` adds
  stx_skia's own avx2_fma units: the raster pipeline (`skia/src/opts/SkOpts_ml3.cpp`), the row
  blitters and the swizzlers (`SkBlitRow_opts_ml3.cpp`, `SkSwizzler_opts_ml3.cpp`), and defines
  `STX_SKIA_ML3_UNITS`. Each includes every header its kernels need before the target region, so
  only the kernels in namespace `ml3` are compiled for AVX2 (an audit of the objects found no VEX code
  outside it). Memset and the mask blitters keep the baseline only. arm64 builds have one tier.
- **Selection.** `SkGraphics::Init()` selects once per process (GUI.Forms' `SkiaRaster` calls
  it): the highest level the machine runs (SkCpu's AVX2, FMA, BMI1, BMI2 and F16C flags, and
  the operating system's saving of the AVX registers), lowered by `request_level()` or the
  environment variable `STX_SIMD_LEVEL` (`scalar`, `vector128` or `avx2_fma`). A request is
  kept between the build's floor and the machine's ceiling, so `scalar` runs `vector128`.
  The SkOpts tables retain their baseline entries until initialization.
- **Same pixels.** The AVX2, ARM64 and Wasm pipelines follow SSE2. The `mad` and `nmad` stages round the
  product before the add, the reciprocal uses division, and half floats convert in
  software, truncating and flushing subnormals, not through F16C
  (`STX_SKIA_ML3_VECTOR128_ROUNDING`). With Skia's fused `mad` the two tiers differed on the
  workload's high-precision cases (measured 2026-11-03, Windows x64): `scaled_nearest` 560
  pixels by up to 255 (a sample on a texel boundary takes the neighbouring texel),
  `scaled_linear` 525 pixels by 1, `gradients` and `clipped` one pixel each by 1; the
  low-precision cases matched. Unfused, every case matches, at no measurable cost (below).
  The row blitters and swizzlers are integer code.
- **The check.** `stx_skia_simd_tier_contract_<path>` (`cmake/simd_tiers.cmake`) records the workload
  at each tier, through the raster pipeline at both precisions and through Skia's own blitter
  choice, and compares them against `tests/simd_tier_bounds.txt`, which names no case. It is
  skipped on a machine without AVX2. A test program reaches the avx2_fma tier only after
  `SkGraphics::Init()`; running GUI.Forms' raster tests with `STX_SIMD_LEVEL=vector128` and
  `avx2_fma` covers both.
- **Why no run-time scalar tier.** The scalar reference is more than the pipeline's one-pixel
  stages: skvx without vectors (`SKVX_DISABLE_SIMD`), no hand-written SSE2 blocks, and no
  compiler vectorization, across the whole library and its tests. skvx is a header of
  templates used in nearly every unit, so a second, vector-free copy in the same program
  would break the one-definition rule, and the hand-written blocks have no scalar variant to
  dispatch to. A run-time "scalar" could therefore cover the pipeline stages only and would
  not reproduce the reference's pixels. The `scalar` profile stays the reference build.
- **Speed.** `stx_skia_isa_workload_tests --dispatch --benchmark` at 1280×800, seven rotated
  trials, median frame time (Windows x64, 2026-11-03), avx2_fma against vector128: fills,
  gradients, image copies and scaling, and clipped draws 0.51 to 0.60 of the time; rounded
  rectangles 0.63 to 0.70; paths 0.71 to 0.78; glyph masks 0.73 (default) and 0.94 (high
  precision); clears and opaque fills 1.00; strokes 1.05 to 1.08. The unfused form was within
  0.03 of the fused one on every case. In GUI.Forms, the ranges-and-progress page's process CPU
  fell from about 15% to about 10.5% at avx2_fma (private desktop, three rounds).

## SIMD paths

Beside the level, `include/stx_skia/simd.hpp` names two paths, as STXlib's `Path` does:
`autovectorized`, the default, and `intrinsics`. They choose between a family's two forms at the
selected level:
- **The intrinsics form** is the hand-written code: SSE2 or NEON blocks at `vector128`, the wasm
  SIMD128 blocks (`<wasm_simd128.h>`, under `SK_CPU_WASM_SIMD128`) on WebAssembly, and the
  `ml3` units at `avx2_fma`. These are the static defaults of the SkOpts tables.
- **The autovectorized form** is portable code: plain counted loops, plain-lane structs, clang's
  vector extensions and compiler builtins. Shared SkVx helpers may use the target's native
  instructions. Portable stage tables are compiled in `SkOpts_SetTarget.h`'s
  `SK_OPTS_TARGET_AUTOVEC` region (namespace `autovec`, at the build's baseline) and, on x86-64,
  in its `SK_OPTS_TARGET_AUTOVEC_ML3` region (namespace `autovec_ml3`, under the ML3 target).
  Inside both regions the x86 and LoongArch levels, `SK_ARM_HAS_NEON` and
  `SK_CPU_WASM_SIMD128` are hidden and restored afterwards, so every opts header compiles its
  portable branch. `STX_SKIA_AUTOVEC` and `STX_SKIA_AUTOVEC_LANES` (4, or 8 in `autovec_ml3`)
  are defined there.
- **The units.** Each family's autovectorized form is its own unit, beside its ml3 unit:

  | Family | Units | Installed by |
  |---|---|---|
  | raster pipeline | `skia/src/opts/SkOpts_autovec.cpp`, `SkOpts_autovec_ml3.cpp` | `Init_autovec`, `Init_autovec_ml3` |
  | row blitters | `skia/src/core/SkBlitRow_opts_autovec.cpp`, `..._autovec_ml3.cpp` | `Init_BlitRow_autovec`, `Init_BlitRow_autovec_ml3` |
  | swizzlers | `skia/src/core/SkSwizzler_opts_autovec.cpp`, `..._autovec_ml3.cpp` | `Init_Swizzler_autovec`, `Init_Swizzler_autovec_ml3` |
  | mask blitter | `skia/src/core/SkBlitMask_opts_autovec.cpp` | `Init_BlitMask_autovec` |
  | memset | `skia/src/core/SkMemset_opts_autovec.cpp` | `Init_Memset_autovec` |

  In the `baseline` profile `cmake/prune.cmake` compiles each unit that exists (the ml3 ones on
  x86-64 only). The portable raster units require Clang with vector square root and
  nearest-even rounding on x86-64, ARM64 or Wasm SIMD128. `CMakeLists.txt` defines `STX_SKIA_AUTOVEC_<FAMILY>` and
  `STX_SKIA_AUTOVEC_ML3_<FAMILY>` for them (`RP`, `BLITROW`, `SWIZZLER`, `BLITMASK`, `MEMSET`).
  A family's form is offered exactly when its unit is compiled.
- **Selection.** `SkGraphics::Init()` runs each family's `init()` once, which installs the form
  `select_variant` names from the level, the path and what the family compiled. On the
  autovectorized path: `autovec_ml3` at `avx2_fma` where it exists, else `autovec`, else the
  intrinsics. On the intrinsics path: `ml3` at `avx2_fma` where it exists, else the baseline.
  The path is the build's default, CMake's `STX_SIMD_DEFAULT_PATH` (`autovectorized` or
  `intrinsics`, the same cache entry as STXlib's), replaced by `request_path()` or the
  environment variable `STX_SIMD_PATH` and fixed once per process. One variable drives
  stx_skia and STXlib. D32 and LCD rows resolve separately on first use, even without
  `SkGraphics::Init()`. SkVx is inline. To keep one definition across users, its Wasm choice
  follows the CMake setting through the target's public compile definition. A runtime
  request changes the tables and cannot change previously compiled inline code.
- **WebAssembly.** The web build passes `-msimd128` and no `-msse*`, so no x86 intrinsic
  path is compiled. `SK_CPU_WASM_SIMD128` (`SkFeatures.h`, from `__wasm_simd128__`) selects the
  wasm blocks, the baseline unit's namespace is `wasm128`, and the level is `vector128`, named
  `wasm-simd-128`. Wasm passes v128 arguments by value and runs the wide stages. The baseline
  unit uses `SKRP_CPU_WASM128`. A build without SIMD128 retains the scalar pipeline.
- **The raster pipeline's sections.** `SkRasterPipeline_opts.h` selects `SKRP_CPU_AUTOVEC` in the
  autovectorized regions and `SKRP_CPU_WASM128` on wasm. Each includes its section files in
  namespace `SK_OPTS_NS`: `SkRasterPipeline_autovec.inc` or `SkRasterPipeline_wasm128.inc` holds
  the SSE2 block's list of types and lane operations, and `..._autovec_lowp.inc` or
  `..._wasm128_lowp.inc` the low-precision hooks. Every low-precision function whose gate has an
  SSE2, SSE4.1, AVX, AVX2, ML4 or NEON branch calls its `section_<name>` hook in both forms; the
  list is in the header at the hook prototypes. Each gate's portable body is a named
  `generic_<name>` function a hook may call. The NEON gates of the header test `SKRP_CPU_NEON`
  with `SK_CPU_ARM64`, so arm64's autovectorized form never reaches a NEON intrinsic.
- **Same pixels.** Every form must give its reference's bytes:

  | Form | Target | Reference |
  |---|---|---|
  | `autovec` | x86-64 | `sse2` on the same machine |
  | `autovec_ml3` | x86-64 | `sse2`, which `ml3` equals |
  | `autovec`, `neon` | arm64 | `sse2` on x86-64 |
  | `autovec`, `wasm128` | wasm | `sse2` on x86-64 |

  On x86-64, ARM64 and Wasm `min` and `max` are SSE2's `minps` and `maxps` (`a < b ? a : b`), `mad`
  is unfused, rounding to an integer is half to even with SSE2's value for NaN and out of
  range, and reciprocals and square roots divide. A difference the code cannot avoid is a
  bound in `tests/simd_path_bounds.txt`, with its case, its size and its reason; the file
  names none. A bound may hold on one architecture only (`arch=`).
- **The checks.** `stx_skia_simd_path_contract` (`cmake/simd_paths.cmake`) records the workload on
  both paths at each level the build has (`vector128`, and `avx2_fma` on x86-64 baseline
  builds, skipped on a machine without it), through the raster pipeline at both precisions and
  through Skia's own blitter choice, and compares each pair against
  `tests/simd_path_bounds.txt`. All three recordings must also match the shared SHA-256
  digests in `cmake/simd_paths.cmake`. The raster pipeline tests check both installed stage
  pointers and lane counts at vector128, including a run with no path override.
  The 64-bit ARM tables use separate multiply and add, the same fast and accurate
  division-by-255 formulas, and the same wrapped Q15 endpoint as SSE2. LCD16 rows
  group pixels by the offset from the pixmap origin so the allocator cannot select
  a different coverage computation. The conical gradient scale uses float square
  root. Matrix and atlas rotations round their sine and cosine to float from
  double before computing pixel coordinates.
  `tools/compare_isa.py --tiers` runs every corpus program at each
  tier on each path and requires the same bytes from all of them.
  `tools/check_corpora.py <tree> --host wasm32` holds a wasm build's corpora to
  `recorded/wasm32/`, and `tools/check_records.py` holds every host's record to every other's
  outside the layout files (below). Running GUI.Forms' raster tests with `STX_SIMD_PATH=intrinsics` and
  `=autovectorized` covers both paths there, as `STX_SIMD_LEVEL` covers the tiers.

## The workload

`tests/isa_workload.cpp` draws twelve cases that follow GUI.Forms' paint profile: clears,
opaque and translucent rectangle fills, antialiased rounded rectangles, strokes, gradients,
image copies, linear and nearest image scaling, tinted A8 masks (text-like coverage), clipped
draws and antialiased paths. It draws into BGRA premultiplied surfaces, the format GUI.Forms
renders in.
- **Corpus:** with two file names it draws each case at 320×200, once as the library chooses
  (low precision wherever a pipeline allows it) and once with the pipeline forced to high
  precision, and writes the pixels. It is listed in `tests/corpora.txt`, so the reference and
  candidate profiles must also agree on it byte for byte.
- **Timing:** with `--benchmark` it draws each case at 1280×800 and prints the median frame
  time per case and precision.

## Correctness: `tools/compare_isa.py`

`compare_isa.py <scalar tree> <simd tree>` compares every corpus file of a SIMD profile with
the scalar profile's. Workload cases are compared pixel by pixel; the report gives the pixels
that differ, the largest difference in each channel and a histogram. Every other corpus file is
compared byte for byte.

With `--tiers` it first prints the CPU (vendor, model and the flags the dispatch reads), then runs
every corpus program of the SIMD tree again at each tier the machine can run on each path
(`STX_SIMD_LEVEL` and `STX_SIMD_PATH`, which `tests/corpus_tier.cpp`, linked into every corpus
program, honours by calling `SkGraphics::Init()`): vector128, and avx2_fma on x86-64, each with
the intrinsics and the autovectorized path. Each run's files are compared with the scalar
profile as above, and every run must write the same bytes as every other. Output
that depends on the tier, or on the CPU that runs it, is a defect to fix in the kernel, never a
second record or a pinned tier. `--cpu` prints only the CPU; CI prints it before the corpora.

`tests/isa_bounds.txt` holds what may differ, and why. Anything it does not name must match the
scalar profile exactly. A SIMD profile can differ from the scalar one for these known reasons:
- **Low precision.** The SIMD pipelines run 8- and 16-bit fixed-point stages wherever every
  stage has one. Their rounding differs from the float stages by at most one or two per channel.
- **Rounding ties.** SIMD stages round halves to even. Scalar stages round them up.
- **NaN signs and hand-written code.** A NaN that propagates through vector code can keep a
  different operand's sign. The legacy blit rows have their own NEON and SSE2 versions.

Every SIMD profile and tier on every architecture computes pixels with one arithmetic, the
SSE2 reference: a multiply and an add rounded separately, division for reciprocals and a square root then division for reciprocal roots,
SSE2's truncation and half-to-even rounding, and the software half conversion. wasm runs SIMD128
with no relaxed operations. The compiler never contracts (`-ffp-contract=off` everywhere); a
kernel calls a fused multiply-add explicitly only where the product is exact, so the result is
the unfused one, as in STXlib's math. So a profile's pixels are the same bytes on x86-64, arm64 and wasm,
and `tests/isa_bounds.txt` names only differences between that arithmetic and the scalar
profile, which are the same on every architecture. Scalar geometry, colour conversion and
filter weights call STXlib's transcendental functions (`stxlib::math`: sine, cosine, arc
tangent, exponential, logarithm, power, cube root and the rest), never the C library's, so
they are the same bits on every architecture, compiler and C library too (PROVENANCE.md,
"Transcendental functions"). STXlib compiles in its own tree with its own flags, so the
scalar profile's flags do not reach it and every profile computes the same values with it.
Outputs that are not pixels can still differ between targets:
- **Memory layouts:** pointer size, `alignof(std::max_align_t)` and each C library's malloc
  size classes. `tests/layout_corpora.txt` names the seven corpus files that record them, and
  why; each host keeps its own record of those (`recorded/<host>/`, and `recorded/wasm32/` for
  WebAssembly). Every other corpus file has the same digest in every host's record, which
  `tools/check_records.py` checks. A `size_t` count is written as 8 bytes on every target.
- **The sign of a NaN** an operation produces, which IEEE 754 leaves to the target: x86-64
  produces a negative NaN, arm64 a positive one, and wasm takes the machine's. No record holds
  a NaN: the corpus writers (`tests/differential_corpus.h`) write every NaN float or double as
  +0. The pass runs in the writers, never in the library.

The sign of a zero is the same everywhere: no bound, minimum or maximum takes the C library's
`fmin` or `fmax`, which C leaves free to return either zero for +0 and -0 (x86-64's `minps`
keeps the second operand's, arm64's `fminnm` orders -0 first). `SkRect::Bounds`,
`SkPathPriv::ComputeTightBounds` and the scalar pipeline's `min` and `max` compare and select
(`a < b ? a : b` and `a > b ? a : b`, SSE2's answer), and `tools/check_stx_skia_style.py`
refuses `fmin` and `fmax`.

## Speed: `tools/measure_isa.py`

`measure_isa.py <tree> [<tree> ...]` runs the workload's `--benchmark` in each tree, rotating
the order over seven trials, and reports the median frame time per case and precision with
each tree's ratio to the first. A ratio within about 0.06 of one is inside the noise of the
hosts measured so far.

## Recorded workloads in CI

`tools/run_recorded_workloads.py` runs, after the reference and candidate profiles are built,
every `measure_*.py` tool that backs a timing claim in `results/`, then `measure_isa.py`. It
writes each tool's output and JSON to one folder with a summary. The stx_skia profiles job
runs it on each CI host (Linux x64, Linux arm64, Windows x64 CLANG64) and uploads the folder, so
claims measured only on the M4 get numbers from the other hosts. Its timings are evidence, not a
gate: the job fails only if a tool cannot run.
