#pragma once

// stx_svg::Pack: many named drawings in one block, the pre-baked form
// ("build time compilation AND run time parsability are both honored. the
// first creates a pre-baked system", DESIGN.md). A build reads its SVG
// files once with the pack tool (tools/svg_pack.cpp, stx_svg::pack_tool)
// into a pack it embeds or ships; a program opens the pack and draws its
// drawings with no SVG parse at run time. GUI.Forms' stock icons and Plan
// Paint's ribbon icons are packs (DESIGN_OUTPUT_FIRST.md, Q1 and Q7).
//
// Layout: a header, the entries sorted by name, the names, then each
// drawing's block aligned to block_alignment. Pack::open validates the
// header, every entry and every drawing before anything is used.

#include "stx_svg/drawing.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace stx_svg {

inline constexpr std::uint32_t pack_magic = 0x50475653U; // "SVGP" little-endian
inline constexpr std::uint16_t pack_version = 1U;

struct PackHeader final {
    std::uint32_t magic{pack_magic};
    std::uint16_t version{pack_version};
    std::uint16_t byte_order{0x0102U};
    std::uint32_t bytes{0U};
    std::uint32_t count{0U};
    std::uint32_t entries_offset{0U};
    std::uint32_t names_offset{0U};
    std::uint32_t names_bytes{0U};
    std::uint32_t reserved{0U};
};

struct PackEntry final {
    std::uint32_t name_offset{0U};
    std::uint32_t name_bytes{0U};
    std::uint32_t drawing_offset{0U};
    std::uint32_t drawing_bytes{0U};
};

class Pack final {
public:
    Pack() noexcept = default;

    // Validates and borrows `block`; an empty pack with the error
    // otherwise (bad_record for an entry or a drawing that does not open).
    [[nodiscard]] static Pack open(std::span<const std::byte> block, OpenError& error) noexcept;

    [[nodiscard]] bool valid() const noexcept { return !bytes_.empty(); }
    [[nodiscard]] std::size_t count() const noexcept { return entries_.size(); }
    [[nodiscard]] std::string_view name(std::size_t index) const noexcept;
    // The drawing at `index` (sorted by name), or an invalid one.
    [[nodiscard]] Drawing drawing(std::size_t index) const noexcept;
    // The index of `name`, or count() without it.
    [[nodiscard]] std::size_t find(std::string_view name) const noexcept;

private:
    std::span<const std::byte> bytes_{};
    std::span<const PackEntry> entries_{};
};

// One drawing for write_pack: its name and its block (a written drawing).
struct PackInput final {
    std::string_view name{};
    std::span<const std::byte> drawing{};
};

// The pack of `inputs` (any order; sorted by name in the pack). False, with
// `pack` empty, for two inputs of one name, an empty name, or a pack past
// 4 GiB. A build-time tool's call: it allocates.
[[nodiscard]] bool write_pack(std::span<const PackInput> inputs, std::vector<std::byte>& pack);

} // namespace stx_svg
