# Building stx

The root `CMakeLists.txt` builds every stx package in one tree; each
package can also be built alone.

## Packages and the root build

Each directory is a complete CMake package: configure it alone, or install
it and consume it with `find_package(<package> CONFIG)`. Its own README and
LICENSE (and PROVENANCE.md, where it derives from other work) describe it. The root
`CMakeLists.txt` builds all of them in one tree:

```text
cmake -S . -B .build/stx -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build .build/stx
ctest --test-dir .build/stx --output-on-failure
cmake --install .build/stx --prefix <prefix>
```

`-DSTX_BUILD_TESTS=OFF` leaves the tests out; `-DSTX_WITH_VORBIS=OFF` leaves
out `stx_vorbis`, `-DSTX_WITH_SKIA=OFF` leaves out `stx_skia`, and
`-DSTX_SKIA_SWIZZLE_ONLY=ON` builds and installs only its red/blue swap kernel
(`stx_skia::swizzle`, for a consumer that draws without Skia). `stx_skia`'s
own profiles (the reference comparison, the instruction-set comparisons and
the recorded timings) are `.github/workflows/stx-skia.yml`; its README,
PROVENANCE.md and AGENTS.md describe it, and its house-style allowance is
checked by `tools/check_stx_skia_style.py`. The codecs'
oracle, fuzz and benchmark scripts are in `tools/` (`tools/CODEC_EXPERIMENTS.md`);
`codec-differential.yml` runs the oracle comparisons weekly and on dispatch.

## Third-party sources

`third_party/` holds pinned upstream sources that stx's consumers build from
a local copy instead of downloading them: the Unicode 17.0.0 grapheme
data's licence and provenance, and the Noto fallback fonts (FreeType, the
last third-party library, was removed on 2026-11-16). Each is the upstream tree at its pin, byte for byte,
except the paths its intake note leaves out; `third_party/README.md` lists them
with their licences.

## STXlib

STXlib (malkuth-software/stxlib, MIT) at the commit `stxlib.lock` pins is
fetched and built with the root (`cmake/Stxlib.cmake`; `-DSTX_WITH_STXLIB=OFF`
leaves it out): stx_raster3d, stx_fontpack and stx_vorbis build over it, and
the install carries STXlib's libraries, headers and its licences
(`share/licenses/stxlib`, under stx's `<component>-LICENSE` names;
`find_package(stxlib CONFIG)` sets `stxlib_LICENSE_DIR` and
`stxlib_LICENSE_FILES`) for consumers such as GUI.Forms, which take STXlib
from the stx install. `-DFETCHCONTENT_SOURCE_DIR_STXLIB=<dir>` builds a local
STXlib checkout instead.

## Toolchain and checkers

The toolchains (LLVM 22.1.8; on Windows the pinned windows-msvc archive of
template_harness's `windows-tools` action) and the house-style and lifetime
checkers come from template_harness at the commit `harness.lock` pins. Windows
builds target windows-msvc on STXlib's own runtime, not MinGW and not the
Windows SDK: `.github/actions/windows-own-runtime` builds it with STXlib's
`tools/windows_own_runtime.py` at `stxlib.lock`'s commit and sets
`CMAKE_TOOLCHAIN_FILE` to STXlib's `cmake/windows-msvc-own.cmake`. Locally,
run `python tools/windows_own_runtime.py build --out <dir>` in an STXlib
checkout and export the settings it prints, `CMAKE_TOOLCHAIN_FILE` set to its
`STXLIB_WINDOWS_TOOLCHAIN`.
