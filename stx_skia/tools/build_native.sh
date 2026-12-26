#!/bin/sh
# Builds and tests one stx_skia profile, then writes its corpora. Run from the stx_skia
# directory. The tree is ${STX_SKIA_BUILD_ROOT:-build}/<profile>. STX_SKIA_CMAKE_ARGS, split
# on spaces, is passed to CMake as well (for example a cross target for x86-64 on arm64 macOS).
# stx_skia's one dependency, STXlib, is found at STX_SKIA_STXLIB_PREFIX when that is set.
# Otherwise the first profile built under the build root configures ../cmake/stxlib-package
# (STXlib at stxlib.lock's commit, as the stx root installs it, with a static state library:
# every test program is one module) in <root>/stxlib with the same compilers and
# STX_SKIA_CMAKE_ARGS, and installs it in <root>/stxlib-sdk for every profile there.
# STXlib compiles in that tree with its own flags, so no profile's flags reach it.
#   candidate           this tree's library
#   candidate-sanitize  this tree under AddressSanitizer and UBSan; diagnostics go to the
#                       console and the first one stops the run
#   candidate-scalar    this tree with no SIMD: the reference that tools/compare_isa.py
#                       checks the SIMD profiles against (docs/ISA_PROFILES.md)
#   candidate-x86-64-v2, candidate-x86-64-v3
#                       this tree for wider x86-64 levels, measured and never shipped
set -eu
profile=${1:-candidate}
isa=baseline
case "$profile" in
    candidate) sanitize=OFF ;;
    candidate-sanitize) sanitize=ON ;;
    candidate-scalar) sanitize=OFF; isa=scalar ;;
    candidate-x86-64-v2) sanitize=OFF; isa=x86-64-v2 ;;
    candidate-x86-64-v3) sanitize=OFF; isa=x86-64-v3 ;;
    *) echo 'Expected candidate, candidate-sanitize, candidate-scalar,' \
        'candidate-x86-64-v2 or candidate-x86-64-v3' >&2; exit 2 ;;
esac
root="${STX_SKIA_BUILD_ROOT:-build}"
tree="$root/$profile"
stxlib_prefix="${STX_SKIA_STXLIB_PREFIX:-}"
if [ -z "$stxlib_prefix" ]; then
    case "$root" in
        /*) stxlib_prefix="$root/stxlib-sdk" ;;
        *) stxlib_prefix="$(pwd)/$root/stxlib-sdk" ;;
    esac
    if [ ! -f "$root/stxlib/stx-skia-installed" ]; then
        cmake -S ../cmake/stxlib-package -B "$root/stxlib" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
            -DSTXLIB_STATE_SHARED=OFF ${STX_SKIA_CMAKE_ARGS:-}
        cmake --build "$root/stxlib" -j "${BUILD_JOBS:-6}"
        cmake --install "$root/stxlib" --prefix "$stxlib_prefix"
        : > "$root/stxlib/stx-skia-installed"
    fi
fi
cmake -S . -B "$tree" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="${CC:-clang}" -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
    -DCMAKE_PREFIX_PATH="$stxlib_prefix" \
    -DSTX_SKIA_SANITIZE="$sanitize" -DSTX_SKIA_ISA="$isa" ${STX_SKIA_CMAKE_ARGS:-}
cmake --build "$tree" -j "${BUILD_JOBS:-6}"
if [ "$sanitize" = ON ]; then
    # The MinGW runtime on Windows has no leak sanitizer, and ASan refuses
    # detect_leaks=1 there; every other report still stops the run.
    leaks=1
    case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) leaks=0 ;; esac
    ASAN_OPTIONS=detect_leaks=$leaks:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
        ctest --test-dir "$tree" --output-on-failure
    exit 0
fi
ctest --test-dir "$tree" --output-on-failure
# tests/corpora.txt: each line names a corpus program, then the files it writes.
grep -v '^#' tests/corpora.txt | while read -r program outputs; do
    set --
    for output in $outputs; do
        set -- "$@" "$tree/$output"
    done
    "$tree/$program" "$@"
done
