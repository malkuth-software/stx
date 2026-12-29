#!/bin/sh
# stx's wasm32 build and tests, the CI entry of .github/workflows/stx-web.yml
# (mirroring gui_forms tools/web_ci.sh, whose web build links this package).
#
#   sh tools/web_ci.sh emsdk <emsdk-dir>
#       emsdk at the release cmake/emscripten.cmake pins, from the official
#       repository (github.com/emscripten-core/emsdk), installed and activated
#       in <emsdk-dir>; nothing is done when it is there already.
#   sh tools/web_ci.sh test <emsdk-dir> <build-dir>
#       The stx root (STXlib at stxlib.lock) for wasm32 with every package's
#       tests but stx_vorbis's, built, then every test under Node.
#
# Python 3.10 or newer (emsdk.py). BUILD_JOBS sets the parallelism.
set -eu

tools=$(cd "$(dirname "$0")" && pwd)
source_dir=$(dirname "$tools")
jobs=${BUILD_JOBS:-4}
export CMAKE_BUILD_PARALLEL_LEVEL="$jobs"

pinned_emsdk() {
    sed -n 's/^set(STX_EMSDK_VERSION "\([0-9.]*\)".*$/\1/p' "$source_dir/cmake/emscripten.cmake"
}

# The Emscripten environment, and one threaded program with the web flags, so
# a compiler that cannot build one names its error before CMake hides it.
use_emsdk() {
    EMSDK=$(cd "$1" && pwd)
    export EMSDK
    export EM_CACHE="${EM_CACHE:-$EMSDK/cache}"
    if [ ! -f "$EMSDK/upstream/emscripten/emscripten-version.txt" ]; then
        echo "web_ci: $EMSDK holds no activated emsdk (run: web_ci.sh emsdk $1)" >&2
        exit 1
    fi
    probe=$(mktemp -d)
    printf '#include <pthread.h>\nint main(void) { return pthread_self() == 0; }\n' > "$probe/probe.c"
    if ! "$EMSDK/upstream/emscripten/emcc" -pthread -msimd128 -fwasm-exceptions -sSUPPORT_LONGJMP=wasm \
        "$probe/probe.c" -o "$probe/probe.js" > "$probe/probe.log" 2>&1; then
        echo "web_ci: emcc cannot build a threaded program:" >&2
        cat "$probe/probe.log" >&2
        exit 1
    fi
    rm -rf "$probe"
}

case "${1:-}" in
emsdk)
    target=${2:?emsdk directory}
    version=$(pinned_emsdk)
    if [ -f "$target/upstream/emscripten/emscripten-version.txt" ] &&
        grep -q "$version" "$target/upstream/emscripten/emscripten-version.txt"; then
        echo "web_ci: emsdk $version is in $target"
        exit 0
    fi
    if [ ! -d "$target/.git" ]; then
        git clone --quiet https://github.com/emscripten-core/emsdk.git "$target"
    fi
    (cd "$target" && ./emsdk install "$version" && ./emsdk activate "$version")
    ;;
test)
    use_emsdk "${2:?emsdk directory}"
    build=${3:?build directory}
    cmake -S "$source_dir" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$source_dir/cmake/emscripten.cmake" -DSTX_EMSDK="$EMSDK" \
        -DSTX_BUILD_TESTS=ON -DSTX_WITH_VORBIS=OFF -DSTXLIB_STATE_SHARED=OFF
    cmake --build "$build"
    # Not run under Node: the oracle tests, which hand a test program's path
    # to the host's Python. Every other failure fails the job; a wasm32
    # failure is fixed or named here with its reason.
    host_only='stx_zlib_deflate_oracle'
    ctest --test-dir "$build" -j "$jobs" --timeout 600 --output-on-failure -E "^($host_only)\$"
    ;;
*)
    echo "usage: web_ci.sh emsdk|test ... (see the script's header)" >&2
    exit 2
    ;;
esac
