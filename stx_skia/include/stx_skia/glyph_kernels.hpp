#pragma once
// Glyph runs: a run's prepared coverage blended in one colour, with no
// run-wide plane between the pieces and the raster.
//
// GUI.Forms rasterizes a text run (GlyphRunRasterizer, src/render/text/
// glyph_run) into pieces, one per font run, each STXlib's coverage of that
// run's glyphs. The old painter then lays the pieces into one plane the size
// of their union (a pixel that has p and gets c becomes c + p * (255 - c) /
// 255, in piece order) and blends the plane with composite_text_coverage,
// which is blit_kernels.hpp's blend_coverage. This kernel computes the same
// bytes without the plane: a run of one piece (the usual run) is blended
// straight from the piece, and where pieces meet, each row is combined in a
// row buffer the caller lends and blended at once.
//
// Validation, threads and allocation are as blit_kernels.hpp states.

#include "stx_skia/blit_kernels.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace stx_skia::glyph {

// One piece: `width` x `height` coverage bytes, `row_bytes` apart, its
// top-left pixel at (left, top) in device pixels (blit::CoverageSource).
using CoveragePiece = blit::CoverageSource;

// The pieces combined in order and blended in `colour` (source-over, as
// blend_coverage blends one coverage). `row` must hold at least the width of
// the pieces' union when two or more pieces share a row; otherwise it is not
// read. invalid_geometry, with nothing written, for an invalid target or
// clip, a piece whose bytes do not hold its rows, a union wider than
// maximum_extent, or a row buffer too short.
[[nodiscard]] blit::BlitStatus blend_run(const blit::BlitTarget& target, const blit::BlitClip& clip,
                                         std::span<const CoveragePiece> pieces, blit::StraightColour colour,
                                         std::span<std::uint8_t> row) noexcept;

}  // namespace stx_skia::glyph
