# stx

The stx libraries: small, self-contained C++20 packages written for GUI.Forms
and usable without it. Each directory is a complete CMake package that can
be configured alone, or installed and consumed with
`find_package(<package> CONFIG)`.

[![stx packages](https://github.com/malkuth-software/stx/actions/workflows/stx-packages.yml/badge.svg)](https://github.com/malkuth-software/stx/actions/workflows/stx-packages.yml) [![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE) ![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)

**[Get started](#get-started)** ·
**[Building stx](docs/building.md)** ·
**[Packages](#packages)** ·
**[Contributing](#contributing)** ·
**[Licence](#licence)**

## Get started

Build and install every package in one tree:

```text
cmake -S . -B .build/stx -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=Release
cmake --build .build/stx
ctest --test-dir .build/stx --output-on-failure
cmake --install .build/stx --prefix <prefix>
```

[Building stx](docs/building.md) lists the options that leave packages
out, how STXlib is fetched, the pinned third-party sources and the
toolchain.

## Packages

| Package | What it is |
|---|---|
| `stx_zlib` | DEFLATE and zlib streams (inflate, deflate, checksums) |
| `stx_png` | PNG decoding and encoding (through `stx_zlib`) |
| `stx_raster3d` | deterministic CPU rendering of 3D plots (through `stxlib::conv::Surface`) |
| `stx_map` | a small built-in world map (Natural Earth 1:50m, TMAP 2) and its integer decoder |
| `stx_fontpack` | the font pack: packs font files into one compressed container (FPK3) and loads them back byte for byte (through STXlib's CRC-32C; needs `STX_WITH_STXLIB`) |
| `stx_svg` | the SVG reader: SVG text to a flat drawing in bounded memory, and packs of pre-read drawings (through STXlib's XML and path data readers; needs `STX_WITH_STXLIB`) |
| `stx_json` | JSON in standard C++ types over STXlib's one JSON reader core (`stxlib/json_tape.hpp`): RFC 8259 text to a flat value tape in bounded memory, numbers exact or correctly rounded, and a checked writer (needs `STX_WITH_STXLIB`) |
| `stx_rtf2md` | rich text: RTF and Markdown reading and writing |
| `stx_vorbis` | Ogg Vorbis decoding (its inverse MDCT through STXlib's shifted FFT; needs `STX_WITH_STXLIB`) |
| `stx_skia` | the CPU-only Skia derivative GUI.Forms draws with (pruned and converted from Skia `chrome/m152`) |

Each package's own README and LICENSE (and PROVENANCE.md, where it derives
from other work) describe it.

## The GUI.Forms family

To build an application, start with the devkit. To read the documentation
or change the toolkit, start with GUI.Forms.

| Repository | What it is |
|---|---|
| [GUI.Forms](https://github.com/malkuth-software/gui_forms) | The toolkit: controls, hosts, the CPU renderer, the C ABI and the SDK. |
| [gui_forms_devkit](https://github.com/malkuth-software/gui_forms_devkit) | Where applications are built: the devkit harness and app template, Pocket Reference, the Gallery and the demonstrators. |
| [STXlib](https://github.com/malkuth-software/stxlib) | The boundary library between GUI.Forms and the host: platform services, algorithms and the allocator. |
| **stx** (this repository) | Small self-contained C++20 packages: zlib, PNG, the CPU Skia derivative and others. |
| [template_harness](https://github.com/malkuth-software/template_harness) | The shared build harness: the pinned toolchain, caches, checkers and reusable CI. |
| [gui_forms_tests](https://github.com/malkuth-software/gui_forms_tests) | GUI.Forms' tests, built against the test cache its CI publishes. |
| [PyGUIForms](https://github.com/malkuth-software/pyguiforms) | Python over the C ABI. |

## Contributing

C++ follows the house style. [`AGENTS.md`](AGENTS.md) states the
repository's rules and the checkers to run before you push; `stx_skia/` has
its own `AGENTS.md` and style allowance.

## Licence

The stx libraries are MIT licensed ([`LICENSE`](LICENSE)); each package's
LICENSE also carries the notices of the work it derives from.
