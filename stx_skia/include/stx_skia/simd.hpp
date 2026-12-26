#pragma once
// The SIMD tier stx_skia's raster kernels run at, chosen once per process.
//
// The tiers follow STXlib's (stxlib/simd.hpp, after BFFT): a scalar
// reference, one 128-bit tier (SSE2 on x86-64, NEON on arm64, the
// architecture's baseline, and wasm's SIMD128 in a build compiled with
// -msimd128), and AVX2 with FMA at 256 bits. There is no AVX tier without
// AVX2, no SSE4 or SSSE3 tier and no AVX-512 tier.
//
// stx_skia compiles its raster pipeline, row blitters and swizzlers at the
// build's baseline and, on x86-64 builds of the baseline profile, a second
// time for avx2_fma; the first raster use selects one table and keeps it for
// the process. The scalar reference is a separate build (the STX_SKIA_ISA
// scalar profile, docs/ISA_PROFILES.md), not a run-time tier: a request for
// scalar runs vector128, and selected_level() says so.
//
// Requests, in order: request_level() before the first selection, then the
// environment variable STX_SIMD_LEVEL (scalar, vector128 or avx2_fma), read
// once at the first selection. A request above what the machine and the
// build can run is lowered to it; an unrecognised value is ignored.
//
// Beside the level, the path chooses which form of each kernel family runs
// at it: the hand-written intrinsics (SSE2, NEON or wasm SIMD128; AVX2) or
// the autovectorized portable code, the default. It mirrors STXlib's Path,
// since stx_skia does not link STXlib: the same names, the same rule, the
// same environment variable (STX_SIMD_PATH) and the same CMake default
// (STX_SIMD_DEFAULT_PATH), so one override drives both libraries. Every form
// gives the same pixels, or stays within a bound tests/simd_path_bounds.txt
// names (docs/ISA_PROFILES.md, "SIMD paths").

#include <cstdint>

namespace stx_skia::simd {

// Ordered: a higher level can run every lower level's code.
enum class Level : std::uint8_t {
    scalar = 0,
    vector128 = 1,
    avx2_fma = 2,
};

// The highest level this machine can run and this build carries.
[[nodiscard]] Level hardware_level() noexcept;

// The level stx_skia's kernels use for the rest of the process. Fixed at
// the first call; SkGraphics::Init() makes that call.
[[nodiscard]] Level selected_level() noexcept;

// Asks for `level` before the first selection; a later request replaces an
// earlier one. Returns false, and changes nothing, once the level is fixed,
// or for a value outside Level. For tests and benchmarks.
bool request_level(Level level) noexcept;

// "scalar", "sse2-128", "neon-128", "wasm-simd-128" or "avx2-fma-256"
// (BFFT's names, with wasm's named the same way).
[[nodiscard]] const char* level_name(Level level) noexcept;

// Which form of a kernel runs at the selected level.
enum class Path : std::uint8_t {
    // The default (CMake STX_SIMD_DEFAULT_PATH).
    autovectorized = 0,
    intrinsics = 1,
};

// The path for the rest of the process: the build's default, replaced by a
// request. Fixed at the first call; SkGraphics::Init() makes that call.
// Requests, in order: request_path() before the first selection, then
// STX_SIMD_PATH (autovectorized or intrinsics), read once at the first
// selection. An unrecognised value is ignored.
[[nodiscard]] Path selected_path() noexcept;

// Asks for `path` before the first selection; a later request replaces an
// earlier one. Returns false, and changes nothing, once the path is fixed,
// or for a value outside Path. For tests and benchmarks; a test that
// requests a path also requests it from STXlib (stxlib::simd::request_path).
bool request_path(Path path) noexcept;

// "autovectorized" or "intrinsics".
[[nodiscard]] const char* path_name(Path path) noexcept;

// The kernel forms one family compiled into this build. The baseline
// intrinsics are always compiled (the static defaults of the SkOpts
// tables), so intrinsics128 is the floor and has no flag here.
struct Offer final {
    // stx_skia's avx2_fma units (STX_SKIA_ML3_UNITS), x86-64 baseline builds.
    bool intrinsics_avx2_fma{false};
    // The family's autovec unit (namespace autovec).
    bool autovectorized128{false};
    // The family's autovec_ml3 unit, x86-64 baseline builds.
    bool autovectorized_avx2_fma{false};
};

// One form of one family. No scalar: the scalar reference is the
// STX_SKIA_ISA=scalar profile, whose static defaults are its only form.
enum class Variant : std::uint8_t {
    intrinsics128 = 0,
    intrinsics_avx2_fma = 1,
    autovectorized128 = 2,
    autovectorized_avx2_fma = 3,
};

// The form a family offering `offer` runs at `level` on `path`, by STXlib's
// rule (stxlib/simd.hpp, variant_for) with intrinsics128 as the floor:
//   path autovectorized           -> autovectorized_avx2_fma if level is
//                                    avx2_fma and it is offered, else
//                                    autovectorized128 if offered, else as
//                                    for intrinsics
//   path intrinsics (or fallback) -> intrinsics_avx2_fma if level is
//                                    avx2_fma and it is offered, else
//                                    intrinsics128
// At scalar (the scalar profile's only level), intrinsics128. A pure
// function; families call select_variant.
[[nodiscard]] Variant variant_for(Level level, Path path, Offer offer) noexcept;

// variant_for(selected_level(), selected_path(), offer): the form a family
// installs, once, in its SkOpts init().
[[nodiscard]] Variant select_variant(Offer offer) noexcept;

// "sse2-128", "neon-128", "wasm-simd-128", "avx2-fma-256", "autovec-128" or
// "autovec-avx2-fma-256".
[[nodiscard]] const char* variant_name(Variant variant) noexcept;

} // namespace stx_skia::simd
