#!/bin/sh
set -eu
root=$(pwd)
if [ -e build/install-original ] || [ -e build/install-relocated ]; then
    echo 'Use a fresh build directory for installed verification' >&2
    exit 2
fi
cmake --install build/candidate --prefix "$root/build/install-original"
# STXlib beside it in the one prefix, as the stx root installs both: the STXlib that
# tools/build_native.sh installed for build/candidate, or the one at STX_SKIA_STXLIB_PREFIX.
if [ -n "${STX_SKIA_STXLIB_PREFIX:-}" ]; then
    stxlib_prefix="$STX_SKIA_STXLIB_PREFIX"
else
    cmake --install build/stxlib --prefix "$root/build/install-original"
    stxlib_prefix=""
fi
mv build/install-original build/install-relocated
cmake -S tests/installed -B build/installed-consumer -G Ninja \
    -DCMAKE_CXX_COMPILER="${CXX:-clang++}" \
    -DCMAKE_PREFIX_PATH="$root/build/install-relocated${stxlib_prefix:+;$stxlib_prefix}"
cmake --build build/installed-consumer
build/installed-consumer/consumer
build/installed-consumer/swizzle_only
