# stx_conv

The CONV surface: a standalone C++20 tensor CONV interpolant through a lattice
of nodes. No GUI.Forms, BFFT, operating-system, thread-pool or GPU dependency.

The one- and two-dimensional resampling this package began with (the line
plans, profiles and workspaces, the image resize, the streaming resizer and the
kernel collection) moved to `malkuth-software/deprecated_code` (STXC J9,
"replaced by `stxlib::conv`"; entry `J9`). `stxlib::conv` is the one canonical
CONV: its field and transfers replace the resize, its `LineField` the line
plans, and its `Surface` restates this package's surface bit for bit. GUI.Forms'
3D plots (through `stx_raster3d`) draw `stxlib::conv::Surface`;
`stx_raster3d/tests/surface_parity.cpp` compares the two while both exist.

## Surfaces

`stx_conv/surface.hpp` (namespace `stx_conv::surface`) is a tensor CONV
interpolant through a lattice of nodes: up to four channels, open or
periodic along u, seams along node rows and columns, the paper or the
cubic-exact closure, and no bubble, the standard bubble or the continuous
one. `Surface` compiles once (allocation-free after construction) and
evaluates values, or values with both first derivatives, from any number of
threads. It passes through every node; monotone data gives a monotone
surface that never overshoots (tests/surface). The single line cell is
public too (`compile_line_cell`, `evaluate_line_cell`). Binary64 only, with
floating-point contraction disabled. `conv.hpp` holds the `Status` codes it
reports.

## Build and install

```sh
cmake -S stx_conv -B build/stx-conv-release -DCMAKE_BUILD_TYPE=Release
cmake --build build/stx-conv-release --parallel
ctest --test-dir build/stx-conv-release --output-on-failure
cmake --install build/stx-conv-release --prefix build/stx-conv-prefix
```

Use `add_subdirectory(stx_conv)` or installed `find_package(stx_conv CONFIG)`
and link `stx_conv::stx_conv`. `tests/installed` is a consumer of an installed
prefix (configure it with `-DCMAKE_PREFIX_PATH=<prefix>` and the library's
compiler, then run `ctest`). No third-party package is required.

Use a separate adjacent build with `-DSTX_CONV_SANITIZE=ON` for
instrumentation; `tools/sanitizer_check.py` runs its suite and records the
result.
