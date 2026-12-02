# Production synthesis and PlaySuite adoption

## Current: STXlib's shifted FFT (2026-12-01)

**GIVEN, owner direction 2026-12-01:** stx no longer pins BFFT, because STXlib
has an in-house FFT; stx_vorbis's vendored BFFT copy is replaced by
`stxlib::fft`.

**IMPLEMENTED:** `Synthesis::automatic` computes the inverse MDCT through
`stxlib::fft::Plan64` in `Mode::shifted` (the PSFT's shifted walk at every Vorbis size),
with the transform identity, rotations, factor and operation order of the
BFFT adapter below. `src/shifted_imdct.hpp` writes down the identity and the
bin, sign and scale mapping: both take the M/2 independent bins with the
same layout and forward sign, and each inverse exactly undoes the same
forward, so the inverse sequence is the same. Explicit `scalar`, `neon`,
`sse2` and `avx2` keep the original complex FFT, unchanged.

Ownership. The shifted plans are made per decoder when the setup header is
accepted (`prepare_workspace`, right after `parse_setup`), one per distinct
block size, and replaced on reset and on each chained stream; no packet makes
or allocates one. They live in the decoder's workspace, not in the shared
const Setup, because a shifted transform runs on its plan's own workspace.
The rotations and conversion buffers use the decoder's bounded resource and
are reported in `workspace_bytes`. The plans' state, tables and workspace
come from STXlib's allocator (`fft.hpp` takes no memory resource), so the
decoder asks STXlib for their exact bytes first (`Plan64::bytes`, equal to
what `make` allocates and keeps) and charges both plans' sum to its memory
accounting before making either (owner, 2026-12-01: count them, and raise
the default budget by as much). A charge over `memory_bytes` is
refused like any allocation, as `resource_limit`; the memory report includes
the plans (`workspace_bytes`, `current_bytes`, `peak_bytes`, and
`transform_plan_bytes` alone), and the charge is returned when the plans go
(reset, the next chained stream, the decoder's end). The default budget is
128 MiB (`base_memory_bytes`) plus the largest legal stream's plans
(`transform_plan_bytes()`: blocks 4096 and 8192, float64, computed from the
same query on the running machine), so a caller on the default sees no new
refusal; the C adapter's caller-buffer cap and the fuzz budget rise by the
same bytes. A refused plan fails the setup with `allocation_failed`
(STXlib's allocator) or `unsupported`.

Dependency. stx_vorbis links `stxlib::algorithms` PUBLIC (the shifted FFT,
and the CPU detection the explicit AVX2 synthesis already used). A standalone
configure finds an installed STXlib (`find_package(stxlib CONFIG REQUIRED)`);
the stx root builds it from `stxlib.lock` and builds stx_vorbis only with
`STX_WITH_STXLIB`. The installed `stx_vorbisConfig.cmake` finds STXlib. The
installed licence files are `share/licenses/stx_vorbis/LICENSE` and STXlib's
own under `share/licenses/stxlib`; the BFFT licence and provenance files are
gone. The stx-vorbis workflow installs STXlib from `cmake/stxlib-package`
before the standalone build, and installs it beside the relocated SDK.

Validation is the same set of gates: `stx_vorbis_shifted_imdct` (every block
size, float32 and float64, against a long-double cosine sum and, in float64,
the complex FFT, with the BODFT test's 1e-9), the provisioning, streaming and
differential tests, and the full PCM check
([`../bench/shifted_fft/`](../bench/shifted_fft/README.md)) with its
thresholds unchanged.

## History: BFFT integration (2026-10-08 to 2026-12-01)

The rest of this page is the record of the BFFT BODFT integration, which
vendored BFFT `0f75ca79fbdc9176af729fc67afed59dca436ff1` (PR #90) privately in
the codec archive with a configure-time provenance hash check and installed
`BFFT-LICENSE.txt` and `BFFT-provenance.json`. Its measurements below were
taken on that path.

**GIVEN, 2026-10-08:** finish production wiring, with PlaySuite as the first
consumer. BFFT's numerical kernel was already accepted; this change integrated
the bounded adapter into the shipping codec and its installation contract.

**OBSERVED then:** Setup owned immutable BODFT plans and rotation
coefficients; Workspace owned scratch and conversion arrays. All allocations,
the provider's plan and workspace bytes included, used the bounded memory
resource. The old source-projection harness is retired. Its exact version and
historical measurement commands remain at GUI.Forms commit
`b89c21134bf321d91e9953df8f193b27c97f5328`; recorded results were preserved.

## PlaySuite adoption

PlaySuite continues including `<gui_forms/audio/audio.hpp>` and linking only
`GUIForms::Audio`. There is no application-side decoder or FFT selector to add.
Build the provider with audio enabled and `GUI_FORMS_AUDIO_VORBIS_BACKEND=stx`.
Fresh builds already default to stx; specify it explicitly when reusing an older
CMake cache. Rebuild and reinstall the SDK before rebuilding the consumer.
The explicit `stb` fallback remains available.

Use the provider's LLVM 22.1.x toolchain contract for both the SDK and its C++
consumer. Do not mix the historical PlaySuite GCC/LLVM 20 archives with the new
SDK. The full PlaySuite source build also uses GUI.Forms text-mask/bar-audio
surfaces beyond the installed Audio component; this audio validation does not
claim that the entire application has migrated to an installed-only SDK.

Consumer adoption must explicitly review its toolkit revision, compiler/cache
selection and notices. `games/tools/package_common.py` currently assumes the
stb license; an stx package must carry the stx_vorbis and STXlib notices above
plus the existing miniaudio notice. Preserve frozen toolkit snapshots and old SDKs.
This provider change does not update File Manager or PlaySuite dependency pins.

## Validation and review (BFFT path, 2026-10-08)

Native environment: Shadow Windows x64, AMD EPYC 9354 guest, Clang 22.1.8,
CMake 4.4.4, Ninja 1.13.2; release builds use the existing strict numerical flags.

**MEASURED:** nine standalone release tests pass; seven codec tests pass under
ASan/UBSan. Tests exercise all supported transform block sizes, an independent
cosine oracle, full streaming output, available explicit SIMD modes, unavailable
mode rejection, exact allocation reporting, one-byte-short budgets, allocation
failure sweeps, reset and chains. Transform execution requests no allocations.
Fifteen generated/checked-in/chained files pass the libvorbis differential gates.
Two ten-second benchmark inputs additionally pass full PCM comparisons against
explicit scalar and libvorbis. The relocated installed-package streaming and
independent-BFFT coexistence tests both pass.

**MEASURED first consumer:** PlaySuite revision
`15d7b74119e7d1d2ddc95e270a4328b1aedf6d7c`, unmodified
`tests/audio_tests.cpp`, compiled with LLVM 22.1.8 against the newly installed
GUI.Forms SDK using only `find_package(GUIForms CONFIG REQUIRED COMPONENTS Audio)`
and `GUIForms::Audio`. With the existing `.build/runtime-040` Ogg assets, all
424 files decoded. All 27 music loops had the exact asserted frame count and
zero measured offline playback-seam error. This is an audio consumer test,
not a full PlaySuite installer or interactive device test. Its source tree and
frozen SDK/toolkit inputs were not changed.

Full PCM from all 17 generated, checked-in, chained and benchmark inputs was
byte-identical to the preserved pre-BFFT shipping decoder on this Windows host.
Raw [comparison and PlaySuite results](../bench/results/2026-10-08-production/)
are checked in. The native GUI.Forms build and `gui_forms_audio_tests` also pass.

After builds finished, a shipping-path timing check used three warmups and 21
complete decodes per case, sequentially, with input bytes already in memory:

| Ten-second input | Automatic BODFT | Explicit AVX2 old FFT | libvorbis |
|---|---:|---:|---:|
| Stereo | 14.1728 ms | 18.7245 ms | 17.0387 ms |
| Six channels | 37.6397 ms | 52.2079 ms | 43.4320 ms |

These are median total decoder times on this Windows host, including decoder
setup. This is a production-path sanity measurement, not a cross-platform speed
claim or a replacement for the earlier alternating-round benchmark evidence.
Raw observations are in the same results directory. Commands use
`stx_bench input.ogg 21 3 automatic`, `stx_bench input.ogg 21 3 avx2`, and
`stx_bench_libvorbis input.ogg 21 3` from `.build/stx-production/bench/`.

Reproduction build commands are:

```sh
cmake -S stx_vorbis -B .build/stx-production -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
  -DCMAKE_BUILD_TYPE=Release -DSTX_VORBIS_REFERENCE=ON -DSTX_VORBIS_BENCHMARKS=ON
cmake --build .build/stx-production --parallel 2
ctest --test-dir .build/stx-production --output-on-failure
cmake --install .build/stx-production --prefix /absolute/path/to/sdk
cmake -S stx_vorbis/tests/installed -B .build/stx-installed -G Ninja \
  -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_PREFIX_PATH=/absolute/path/to/sdk
cmake --build .build/stx-installed --parallel 2
ctest --test-dir .build/stx-installed --output-on-failure
```

House-style review scope: first-party production adapter/wrappers, setup and
workspace selection, memory-report changes, migrated/new tests, fuzz routing,
decode CLI option, comparison tool and CMake/workflow changes. Reviewed explicit
types, named callbacks, plan/resource ownership, call-bounded borrows, failure
cleanup, conversion bounds, initialization and repeated-loop storage. The C++
spelling scan reports zero findings; it does not certify semantic compliance.
The seven pinned vendor files are unmodified and excluded from first-party
style claims. No claim is made about unrelated legacy GUI.Forms or PlaySuite
source style. Cross-platform CI outcomes belong to the new provider PR.
