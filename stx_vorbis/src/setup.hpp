#pragma once
#include "stx_vorbis/bit_reader.hpp"
#include "memory.hpp"
#include <array>
#include <cstdint>
#include <vector>
#include <string>
#include <memory>
namespace stx_vorbis::detail {
struct Identification final {
    std::uint32_t rate{0};
    std::uint32_t channels{0};
    std::array<std::uint32_t, 2> blocks{};
};
struct HuffmanNode final { std::array<std::int32_t, 2> children{-1, -1}; std::int32_t entry{-1}; };
struct Prefix final { std::int32_t entry{-1}; std::uint8_t bits{0}; };
struct Codebook final {
    explicit Codebook(std::pmr::memory_resource* memory) : nodes(memory), values(memory) {}
    std::uint32_t dimensions{0};
    std::uint32_t entries{0};
    std::uint32_t used{0};
    std::pmr::vector<HuffmanNode> nodes;
    std::array<Prefix, 1024> prefix{};
    // Entry-major, dimensions contiguous. Empty for scalar-only books.
    std::pmr::vector<double> values;
    [[nodiscard]] Status decode(BitReader& reader, std::uint32_t& entry) const noexcept;
};
struct FloorClass final {
    std::uint32_t dimensions{0};
    std::uint32_t subclasses{0};
    std::uint32_t master{0};
    std::array<std::int32_t, 8> books{};
};
struct Floor final {
    explicit Floor(std::pmr::memory_resource* memory) : bark0(memory), bark1(memory) {}
    std::uint32_t type{0};
    std::uint32_t partitions{0};
    std::array<std::uint32_t, 31> partition_class{};
    std::array<FloorClass, 16> classes{};
    std::uint32_t multiplier{0};
    std::uint32_t points{0};
    std::array<std::int32_t, 250> x{};
    std::array<std::uint32_t, 250> low{};
    std::array<std::uint32_t, 250> high{};
    std::array<std::uint32_t, 250> sorted{};
    std::uint32_t order{0};
    std::uint32_t rate{0};
    std::uint32_t bark_size{0};
    std::uint32_t amplitude_bits{0};
    std::uint32_t amplitude_db{0};
    std::uint32_t book_count{0};
    std::array<std::uint32_t, 16> books{};
    // Precomputed 2*cos(pi*bark_bin/bark_size) per spectrum bin.
    std::pmr::vector<double> bark0;
    std::pmr::vector<double> bark1;
};
struct Residue final {
    std::uint32_t type{0};
    std::uint32_t begin{0};
    std::uint32_t end{0};
    std::uint32_t partition_size{0};
    std::uint32_t classifications{0};
    std::uint32_t classbook{0};
    std::array<std::array<std::int32_t, 8>, 64> books{};
};
struct Coupling final { std::uint32_t magnitude{0}; std::uint32_t angle{0}; };
struct Mapping final {
    explicit Mapping(std::pmr::memory_resource* memory) : couplings(memory) {}
    std::uint32_t submaps{0};
    std::array<std::uint32_t, 255> mux{};
    std::array<std::uint32_t, 16> floors{};
    std::array<std::uint32_t, 16> residues{};
    std::pmr::vector<Coupling> couplings;
};
struct Mode final { bool large{false}; std::uint32_t mapping{0}; };
struct Transform final {
    explicit Transform(std::pmr::memory_resource* memory)
        : permutation(memory), cosine(memory), sine(memory), pre_cosine(memory), pre_sine(memory),
          post_cosine(memory), post_sine(memory), window(memory) {}
    std::uint32_t block{0};
    std::uint32_t fft_size{0};
    std::pmr::vector<std::uint32_t> permutation;
    std::pmr::vector<double> cosine;
    std::pmr::vector<double> sine;
    std::pmr::vector<double> pre_cosine;
    std::pmr::vector<double> pre_sine;
    std::pmr::vector<double> post_cosine;
    std::pmr::vector<double> post_sine;
    std::pmr::vector<double> window;
};
struct Setup final {
    explicit Setup(std::pmr::memory_resource* memory)
        : books(memory), floors(memory), residues(memory), mappings(memory), modes(memory),
          transforms{Transform(memory), Transform(memory)} {}
    Identification identification{};
    std::pmr::vector<Codebook> books;
    std::pmr::vector<Floor> floors;
    std::pmr::vector<Residue> residues;
    std::pmr::vector<Mapping> mappings;
    std::pmr::vector<Mode> modes;
    std::array<Transform, 2> transforms;
    std::array<double, 256> inverse_db{};
    Synthesis synthesis{Synthesis::automatic};
};
struct SetupDeleter final {
    std::pmr::memory_resource* memory{nullptr};
    void operator()(const Setup* setup) const noexcept;
};
using SetupOwner = std::unique_ptr<const Setup, SetupDeleter>;
[[nodiscard]] Identification parse_identification(std::span<const std::uint8_t> packet, const Limits& limits);
void validate_header(std::span<const std::uint8_t> packet, std::uint32_t type);
void build_huffman(Codebook& book, std::span<const std::uint8_t> lengths);
void parse_setup(Setup& setup, std::span<const std::uint8_t> packet, const Limits& limits,
                 std::pmr::memory_resource* memory, Synthesis synthesis);
void prepare_transform(Transform& transform, std::uint32_t block);
void prepare_window(Transform& transform, std::uint32_t block);
} // namespace stx_vorbis::detail
