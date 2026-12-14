// stx_svg::Pack (include/stx_svg/pack.hpp).

#include "stx_svg/pack.hpp"

#include <algorithm>
#include <cstring>

namespace stx_svg {

namespace {

std::size_t rounded_up(const std::size_t bytes) noexcept {
    const std::size_t rounded = (bytes + (block_alignment - 1U)) & ~(block_alignment - 1U);
    return rounded;
}

struct InputOrder final {
    bool operator()(const PackInput& left, const PackInput& right) const noexcept { return left.name < right.name; }
};

} // namespace

Pack Pack::open(const std::span<const std::byte> block, OpenError& error) noexcept {
    Pack empty{};
    error = OpenError::truncated;
    if (block.size() < sizeof(PackHeader) || (reinterpret_cast<std::uintptr_t>(block.data()) % block_alignment) != 0U) {
        return empty;
    }
    PackHeader header{};
    std::memcpy(&header, block.data(), sizeof(header));
    if (header.magic != pack_magic) {
        error = OpenError::bad_magic;
        return empty;
    }
    if (header.byte_order != 0x0102U) {
        error = OpenError::bad_byte_order;
        return empty;
    }
    if (header.version != pack_version) {
        error = OpenError::bad_version;
        return empty;
    }
    if (header.bytes < sizeof(PackHeader) || header.bytes > block.size()) return empty;
    const std::span<const std::byte> own = block.first(header.bytes);
    error = OpenError::bad_table;
    const std::size_t entry_bytes = static_cast<std::size_t>(header.count) * sizeof(PackEntry);
    if (header.entries_offset < sizeof(PackHeader) || (header.entries_offset % alignof(PackEntry)) != 0U) return empty;
    if (entry_bytes > own.size() || header.entries_offset > own.size() - entry_bytes) return empty;
    const std::size_t entries_end = static_cast<std::size_t>(header.entries_offset) + entry_bytes;
    if (header.names_offset < entries_end || header.names_offset > own.size() ||
        header.names_bytes > own.size() - header.names_offset) return empty;
    const std::size_t names_end = static_cast<std::size_t>(header.names_offset) + header.names_bytes;
    std::size_t next_drawing = rounded_up(names_end);
    if (next_drawing > own.size()) return empty;
    const PackEntry* const first = reinterpret_cast<const PackEntry*>(own.data() + header.entries_offset);
    const std::span<const PackEntry> entries(first, header.count);
    const std::string_view names(reinterpret_cast<const char*>(own.data() + header.names_offset), header.names_bytes);
    error = OpenError::bad_record;
    std::string_view previous{};
    for (std::size_t index = 0U; index < entries.size(); ++index) {
        const PackEntry& entry = entries[index];
        const std::size_t name_end = static_cast<std::size_t>(entry.name_offset) + entry.name_bytes;
        if (entry.name_bytes == 0U || name_end > names.size()) return empty;
        const std::string_view name = names.substr(entry.name_offset, entry.name_bytes);
        if (index > 0U && !(previous < name)) return empty;
        previous = name;
        const std::size_t drawing_end = static_cast<std::size_t>(entry.drawing_offset) + entry.drawing_bytes;
        // Each drawing follows the names and the preceding drawing. A
        // shared or overlapping run would make the pack's declared layout
        // ambiguous even if its bytes happened to open as a drawing.
        if (entry.drawing_offset < next_drawing || drawing_end > own.size() ||
            (entry.drawing_offset % block_alignment) != 0U) return empty;
        next_drawing = rounded_up(drawing_end);
        if (next_drawing > own.size()) return empty;
        OpenError drawing_error = OpenError::none;
        const Drawing drawing = Drawing::open(own.subspan(entry.drawing_offset, entry.drawing_bytes), drawing_error);
        if (!drawing.valid()) return empty;
    }
    Pack pack{};
    pack.bytes_ = own;
    pack.entries_ = entries;
    error = OpenError::none;
    return pack;
}

std::string_view Pack::name(const std::size_t index) const noexcept {
    if (index >= entries_.size()) return std::string_view();
    PackHeader header{};
    std::memcpy(&header, bytes_.data(), sizeof(header));
    const PackEntry& entry = entries_[index];
    const std::string_view text(reinterpret_cast<const char*>(bytes_.data() + header.names_offset + entry.name_offset),
                                entry.name_bytes);
    return text;
}

Drawing Pack::drawing(const std::size_t index) const noexcept {
    if (index >= entries_.size()) return Drawing{};
    const PackEntry& entry = entries_[index];
    OpenError error = OpenError::none;
    const Drawing drawing = Drawing::open(bytes_.subspan(entry.drawing_offset, entry.drawing_bytes), error);
    return drawing;
}

std::size_t Pack::find(const std::string_view wanted) const noexcept {
    std::size_t low = 0U;
    std::size_t high = entries_.size();
    while (low < high) {
        const std::size_t middle = low + (high - low) / 2U;
        const std::string_view at = name(middle);
        if (at == wanted) return middle;
        if (at < wanted) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return entries_.size();
}

bool write_pack(const std::span<const PackInput> inputs, std::vector<std::byte>& pack) {
    pack.clear();
    std::vector<PackInput> sorted(inputs.begin(), inputs.end());
    std::sort(sorted.begin(), sorted.end(), InputOrder{});
    std::size_t names_bytes = 0U;
    for (std::size_t index = 0U; index < sorted.size(); ++index) {
        if (sorted[index].name.empty()) return false;
        if (index > 0U && sorted[index].name == sorted[index - 1U].name) return false;
        names_bytes += sorted[index].name.size();
    }
    PackHeader header{};
    header.count = static_cast<std::uint32_t>(sorted.size());
    header.entries_offset = static_cast<std::uint32_t>(rounded_up(sizeof(PackHeader)));
    const std::size_t names_offset = header.entries_offset + sorted.size() * sizeof(PackEntry);
    std::size_t at = rounded_up(names_offset + names_bytes);
    std::vector<PackEntry> entries(sorted.size());
    std::size_t name_at = 0U;
    for (std::size_t index = 0U; index < sorted.size(); ++index) {
        entries[index].name_offset = static_cast<std::uint32_t>(name_at);
        entries[index].name_bytes = static_cast<std::uint32_t>(sorted[index].name.size());
        entries[index].drawing_offset = static_cast<std::uint32_t>(at);
        entries[index].drawing_bytes = static_cast<std::uint32_t>(sorted[index].drawing.size());
        name_at += sorted[index].name.size();
        at = rounded_up(at + sorted[index].drawing.size());
        if (at > 0xFFFFFFFFU) return false;
    }
    header.names_offset = static_cast<std::uint32_t>(names_offset);
    header.names_bytes = static_cast<std::uint32_t>(names_bytes);
    header.bytes = static_cast<std::uint32_t>(at);
    pack.assign(at, std::byte{0});
    std::memcpy(pack.data(), &header, sizeof(header));
    if (!entries.empty()) {
        std::memcpy(pack.data() + header.entries_offset, entries.data(), entries.size() * sizeof(PackEntry));
    }
    for (std::size_t index = 0U; index < sorted.size(); ++index) {
        std::memcpy(pack.data() + names_offset + entries[index].name_offset, sorted[index].name.data(),
                    sorted[index].name.size());
        if (!sorted[index].drawing.empty()) {
            std::memcpy(pack.data() + entries[index].drawing_offset, sorted[index].drawing.data(),
                        sorted[index].drawing.size());
        }
    }
    return true;
}

} // namespace stx_svg
