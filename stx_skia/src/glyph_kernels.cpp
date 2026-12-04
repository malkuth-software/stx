// Glyph runs (include/stx_skia/glyph_kernels.hpp): the pieces of a run
// blended without the run-wide plane.
//
// A row is sorted once: the pieces it meets are counted, and a row met by one
// piece alone is part of a band blended straight from that piece (one
// blend_coverage call per band); a row met by two or more is combined in the
// lent row buffer, in piece order, and blended alone.

#include "stx_skia/glyph_kernels.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>

namespace stx_skia::glyph {

namespace {

[[nodiscard]] bool valid_piece(const CoveragePiece& piece) noexcept {
    if (piece.width == 0U || piece.height == 0U) return true;
    if (piece.width > blit::maximum_extent || piece.height > blit::maximum_extent || piece.row_bytes < piece.width) {
        return false;
    }
    const std::size_t needed = (static_cast<std::size_t>(piece.height) - 1U) * piece.row_bytes + piece.width;
    return piece.pixels.size() >= needed;
}

[[nodiscard]] bool empty_piece(const CoveragePiece& piece) noexcept {
    return piece.width == 0U || piece.height == 0U;
}

[[nodiscard]] bool meets_row(const CoveragePiece& piece, const std::int64_t y) noexcept {
    return !empty_piece(piece) && y >= piece.top && y < piece.top + static_cast<std::int64_t>(piece.height);
}

// The piece rows [first, last) of one piece as their own coverage.
[[nodiscard]] blit::CoverageSource band_of(const CoveragePiece& piece, const std::int64_t first,
                                           const std::int64_t last) noexcept {
    const std::size_t offset = static_cast<std::size_t>(first - piece.top) * piece.row_bytes;
    const std::size_t rows = static_cast<std::size_t>(last - first);
    const std::size_t bytes = (rows - 1U) * piece.row_bytes + piece.width;
    blit::CoverageSource band{};
    band.pixels = piece.pixels.subspan(offset, bytes);
    band.width = piece.width;
    band.height = static_cast<std::uint32_t>(rows);
    band.row_bytes = piece.row_bytes;
    band.left = piece.left;
    band.top = first;
    return band;
}

} // namespace

blit::BlitStatus blend_run(const blit::BlitTarget& target, const blit::BlitClip& clip,
                           const std::span<const CoveragePiece> pieces, const blit::StraightColour colour,
                           const std::span<std::uint8_t> row) noexcept {
    if (!blit::valid_target(target)) return blit::BlitStatus::invalid_geometry;
    std::int64_t left = std::numeric_limits<std::int64_t>::max();
    std::int64_t top = std::numeric_limits<std::int64_t>::max();
    std::int64_t right = std::numeric_limits<std::int64_t>::min();
    std::int64_t bottom = std::numeric_limits<std::int64_t>::min();
    for (const CoveragePiece& piece : pieces) {
        if (!valid_piece(piece)) return blit::BlitStatus::invalid_geometry;
        if (empty_piece(piece)) continue;
        left = std::min(left, piece.left);
        top = std::min(top, piece.top);
        right = std::max(right, piece.left + static_cast<std::int64_t>(piece.width));
        bottom = std::max(bottom, piece.top + static_cast<std::int64_t>(piece.height));
    }
    if (right <= left) return blit::BlitStatus::success;
    if (right - left > static_cast<std::int64_t>(blit::maximum_extent)) return blit::BlitStatus::invalid_geometry;
    // Whether any row is shared: then the row buffer must hold the union.
    bool shared = false;
    for (std::size_t first = 0U; first < pieces.size() && !shared; ++first) {
        for (std::size_t second = first + 1U; second < pieces.size(); ++second) {
            const CoveragePiece& one = pieces[first];
            const CoveragePiece& two = pieces[second];
            if (empty_piece(one) || empty_piece(two)) continue;
            const bool apart = one.top + static_cast<std::int64_t>(one.height) <= two.top ||
                               two.top + static_cast<std::int64_t>(two.height) <= one.top;
            if (!apart) {
                shared = true;
                break;
            }
        }
    }
    if (shared && row.size() < static_cast<std::size_t>(right - left)) return blit::BlitStatus::invalid_geometry;
    blit::CoverageRow blended{};
    blended.colour = colour;
    // Validates the target and clip once more on each call; the first call's
    // answer stands for all (nothing has been written before it).
    std::int64_t y = top;
    while (y < bottom) {
        std::size_t meeting = 0U;
        std::size_t only = 0U;
        for (std::size_t index = 0U; index < pieces.size(); ++index) {
            if (!meets_row(pieces[index], y)) continue;
            ++meeting;
            only = index;
        }
        if (meeting == 0U) {
            ++y;
            continue;
        }
        if (meeting == 1U) {
            // The band of rows this piece alone meets.
            const CoveragePiece& piece = pieces[only];
            std::int64_t end = y + 1;
            const std::int64_t piece_end = piece.top + static_cast<std::int64_t>(piece.height);
            while (end < piece_end) {
                bool alone = true;
                for (std::size_t index = 0U; index < pieces.size(); ++index) {
                    if (index != only && meets_row(pieces[index], end)) {
                        alone = false;
                        break;
                    }
                }
                if (!alone) break;
                ++end;
            }
            blended.coverage = band_of(piece, y, end);
            const blit::BlitStatus status =
                blit::blend_coverage(target, clip, std::span<const blit::CoverageRow>(&blended, 1U));
            if (status != blit::BlitStatus::success) return status;
            y = end;
            continue;
        }
        // Two or more: combined over the union's width, in piece order.
        const std::size_t width = static_cast<std::size_t>(right - left);
        std::memset(row.data(), 0, width);
        for (const CoveragePiece& piece : pieces) {
            if (!meets_row(piece, y)) continue;
            const std::uint8_t* const source =
                piece.pixels.data() + static_cast<std::size_t>(y - piece.top) * piece.row_bytes;
            std::uint8_t* const into = row.data() + static_cast<std::size_t>(piece.left - left);
            for (std::uint32_t column = 0U; column < piece.width; ++column) {
                const std::uint32_t coverage = source[column];
                const std::uint32_t previous = into[column];
                into[column] = static_cast<std::uint8_t>(coverage + previous * (255U - coverage) / 255U);
            }
        }
        blended.coverage = blit::CoverageSource{std::span<const std::uint8_t>(row.data(), width),
                                                static_cast<std::uint32_t>(width), 1U, width, left, y};
        const blit::BlitStatus status =
            blit::blend_coverage(target, clip, std::span<const blit::CoverageRow>(&blended, 1U));
        if (status != blit::BlitStatus::success) return status;
        ++y;
    }
    return blit::BlitStatus::success;
}

}  // namespace stx_skia::glyph
