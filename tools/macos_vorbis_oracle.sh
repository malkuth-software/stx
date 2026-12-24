#!/bin/sh
# Builds the test-only libvorbis oracle's libraries (libogg 1.3.5, libvorbis
# 1.3.7, static, with their pkg-config files) for macOS on the NUC, with the
# toolchain .github/actions/macos-cross set up (CMAKE_TOOLCHAIN_FILE in the
# environment). On a Mac the stx-vorbis job took them from Homebrew; built
# here from xiph.org's releases, pinned by the SHA-256 of their SHA256SUMS.
# They link only into stx_vorbis_reference and the reference benchmark
# (STX_VORBIS_REFERENCE), never into stx_vorbis.
#
# Usage: tools/macos_vorbis_oracle.sh PREFIX WORK
set -eu
prefix=$1
work=$2
: "${CMAKE_TOOLCHAIN_FILE:?run after .github/actions/macos-cross}"
mkdir -p "$work" "$prefix"

fetch() {
    name=$1 url=$2 sha256=$3
    curl -fsSL --retry 3 -o "$work/$name" "$url"
    echo "$sha256  $work/$name" | sha256sum -c -
    tar -xJf "$work/$name" -C "$work"
}

fetch libogg-1.3.5.tar.xz https://downloads.xiph.org/releases/ogg/libogg-1.3.5.tar.xz \
    c4d91be36fc8e54deae7575241e03f4211eb102afb3fc0775fbbc1b740016705
fetch libvorbis-1.3.7.tar.xz https://downloads.xiph.org/releases/vorbis/libvorbis-1.3.7.tar.xz \
    b33cc4934322bcbf6efcbacf49e3ca01aadbea4114ec9589d1b1e9d20f72954b

common="-G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DCMAKE_INSTALL_PREFIX=$prefix -DCMAKE_INSTALL_LIBDIR=lib"
# shellcheck disable=SC2086
cmake -S "$work/libogg-1.3.5" -B "$work/ogg-build" $common -DINSTALL_DOCS=OFF
cmake --build "$work/ogg-build" --parallel 4
cmake --install "$work/ogg-build"
# shellcheck disable=SC2086
cmake -S "$work/libvorbis-1.3.7" -B "$work/vorbis-build" $common -DCMAKE_PREFIX_PATH="$prefix" \
    -DSTXMAC_FIND_ROOTS="$prefix"
cmake --build "$work/vorbis-build" --parallel 4
cmake --install "$work/vorbis-build"
for pc in ogg vorbis vorbisenc vorbisfile; do
    test -f "$prefix/lib/pkgconfig/$pc.pc" || { echo "macos_vorbis_oracle: no $pc.pc in $prefix" >&2; exit 1; }
done
echo "macos_vorbis_oracle: $prefix"
