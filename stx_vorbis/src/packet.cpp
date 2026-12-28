#include "packet.hpp"
#include "restrict.hpp"
#include <stxlib/math.hpp>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
namespace stx_vorbis::detail {
namespace {
void charge(Workspace& workspace, const std::uint64_t count) {
    require(count <= workspace.operation_limit - workspace.operations, Status::resource_limit);
    workspace.operations += count;
}
std::uint32_t packet_bits(BitReader& reader, const std::uint32_t count) {
    std::uint32_t value = 0;
    require(reader.read(count, value), Status::truncated, reader.position());
    return value;
}
std::uint32_t symbol(Workspace& workspace, BitReader& reader, const Codebook& book) {
    charge(workspace, 1);
    std::uint32_t entry = 0;
    const Status status = book.decode(reader, entry);
    require(status == Status::ok, status, reader.position());
    return entry;
}
std::int32_t predict(const std::int32_t x, const std::int32_t x0, const std::int32_t x1, const std::int32_t y0, const std::int32_t y1) noexcept {
    const std::int32_t dy = y1 - y0;
    const std::int32_t offset = std::abs(dy) * (x - x0) / (x1 - x0);
    const std::int32_t result = dy < 0 ? y0 - offset : y0 + offset;
    return result;
}
void line(std::span<double> curve, const std::array<double, 256>& inverse_db,
          const std::int32_t x0, const std::int32_t x1, const std::int32_t y0, const std::int32_t y1) {
    const std::int32_t dx = x1 - x0;
    const std::int32_t dy = y1 - y0;
    const std::int32_t base = dy / dx;
    const std::int32_t step = dy < 0 ? base - 1 : base + 1;
    const std::int32_t remainder = std::abs(dy) - std::abs(base) * dx;
    std::int32_t error = 0;
    std::int32_t y = y0;
    const std::int32_t end = std::min(x1, static_cast<std::int32_t>(curve.size()));
    for (std::int32_t x = x0; x < end; ++x) {
        require(y >= 0 && y < 256, Status::invalid_packet);
        curve[static_cast<std::size_t>(x)] = inverse_db[static_cast<std::size_t>(y)];
        error += remainder;
        if (error >= dx) { error -= dx; y += step; }
        else y += base;
    }
}
bool floor1(Workspace& workspace, const Setup& setup, const Floor& floor,
            BitReader& reader, const std::span<double> curve) {
    if (packet_bits(reader, 1) == 0) return false;
    constexpr std::array<std::uint32_t, 4> ranges{256, 128, 86, 64};
    const std::uint32_t range = ranges[floor.multiplier - 1];
    const std::uint32_t bits = ilog(range - 1);
    workspace.floor_y[0] = static_cast<std::int32_t>(packet_bits(reader, bits));
    workspace.floor_y[1] = static_cast<std::int32_t>(packet_bits(reader, bits));
    require(workspace.floor_y[0] < static_cast<std::int32_t>(range) && workspace.floor_y[1] < static_cast<std::int32_t>(range), Status::invalid_packet);
    std::uint32_t point = 2;
    for (std::uint32_t part = 0; part < floor.partitions; ++part) {
        const FloorClass& configuration = floor.classes[floor.partition_class[part]];
        std::uint32_t classes = 0;
        if (configuration.subclasses != 0) classes = symbol(workspace, reader, setup.books[configuration.master]);
        const std::uint32_t mask = (1U << configuration.subclasses) - 1;
        for (std::uint32_t index = 0; index < configuration.dimensions; ++index) {
            const std::int32_t book = configuration.books[classes & mask];
            classes >>= configuration.subclasses;
            workspace.floor_y[point] = book < 0 ? 0 : static_cast<std::int32_t>(symbol(workspace, reader, setup.books[static_cast<std::size_t>(book)]));
            ++point;
        }
    }
    workspace.floor_active.fill(false);
    workspace.floor_active[0] = true; workspace.floor_active[1] = true;
    for (std::uint32_t index = 2; index < floor.points; ++index) {
        const std::uint32_t low = floor.low[index]; const std::uint32_t high = floor.high[index];
        const std::int32_t predicted = predict(floor.x[index], floor.x[low], floor.x[high], workspace.floor_y[low], workspace.floor_y[high]);
        const std::int32_t high_room = static_cast<std::int32_t>(range) - predicted;
        const std::int32_t room = 2 * std::min(high_room, predicted);
        const std::int32_t value = workspace.floor_y[index];
        std::int32_t result = predicted;
        if (value != 0) {
            workspace.floor_active[low] = true; workspace.floor_active[high] = true; workspace.floor_active[index] = true;
            if (value >= room) result = high_room > predicted ? value : predicted - value + high_room - 1;
            else if ((value & 1) != 0) result = predicted - (value + 1) / 2;
            else result = predicted + value / 2;
        }
        require(result >= 0 && result < static_cast<std::int32_t>(range), Status::invalid_packet, reader.position());
        workspace.floor_y[index] = result;
    }
    std::int32_t last_x = 0; std::int32_t last_y = workspace.floor_y[0] * static_cast<std::int32_t>(floor.multiplier);
    for (std::uint32_t sorted = 1; sorted < floor.points; ++sorted) {
        const std::uint32_t index = floor.sorted[sorted];
        if (!workspace.floor_active[index]) continue;
        const std::int32_t y = workspace.floor_y[index] * static_cast<std::int32_t>(floor.multiplier);
        line(curve, setup.inverse_db, last_x, floor.x[index], last_y, y);
        last_x = floor.x[index]; last_y = y;
    }
    require(last_y >= 0 && last_y < 256, Status::invalid_packet);
    for (std::size_t index = static_cast<std::size_t>(last_x); index < curve.size(); ++index)
        curve[index] = setup.inverse_db[static_cast<std::size_t>(last_y)];
    return true;
}
bool floor0(Workspace& workspace, const Setup& setup, const Floor& floor,
            BitReader& reader, const std::span<double> curve, const bool large) {
    std::uint64_t raw = 0;
    require(reader.read64(floor.amplitude_bits, raw), Status::truncated, reader.position());
    if (raw == 0) return false;
    const std::uint64_t maximum = (std::uint64_t{1} << floor.amplitude_bits) - 1;
    const double amplitude = static_cast<double>(raw) * floor.amplitude_db / static_cast<double>(maximum);
    const std::uint32_t selected = packet_bits(reader, ilog(floor.book_count));
    require(selected < floor.book_count, Status::invalid_packet, reader.position());
    const Codebook& book = setup.books[floor.books[selected]];
    double last = 0;
    std::uint32_t position = 0;
    while (position < floor.order) {
        const std::uint32_t entry = symbol(workspace, reader, book);
        const std::size_t base = std::size_t{entry} * book.dimensions;
        const std::uint32_t count = std::min(book.dimensions, floor.order - position);
        charge(workspace, count);
        for (std::uint32_t index = 0; index < count; ++index) workspace.lsp[position + index] = book.values[base + index] + last;
        position += count;
        last = workspace.lsp[position - 1];
    }
    for (std::uint32_t index = 0; index < floor.order; ++index) workspace.lsp[index] = 2 * stxlib::math::cos(workspace.lsp[index]);
    const std::pmr::vector<double>& bark = large ? floor.bark1 : floor.bark0;
    charge(workspace, std::uint64_t{curve.size()} * floor.order);
    const double db_scale = stxlib::math::log(10.0) / 20.0;
    for (std::size_t bin = 0; bin < curve.size(); ++bin) {
        const double w = bark[bin];
        double p = 0.5; double q = 0.5;
        std::uint32_t index = 1;
        for (; index < floor.order; index += 2) { q *= w - workspace.lsp[index - 1]; p *= w - workspace.lsp[index]; }
        if (index == floor.order) {
            q *= w - workspace.lsp[index - 1]; p *= p * (4 - w * w); q *= q;
        } else { p *= p * (2 - w); q *= q * (2 + w); }
        const double denominator = p + q;
        require(denominator > 0 && std::isfinite(denominator), Status::invalid_packet);
        const double value = stxlib::math::exp((amplitude / std::sqrt(denominator) - floor.amplitude_db) * db_scale);
        require(std::isfinite(value), Status::invalid_packet);
        curve[bin] = value;
    }
    return true;
}
void residue(Workspace& workspace, const Setup& setup, const Residue& configuration,
             BitReader& reader, const std::uint32_t channels, const std::uint32_t bins) {
    if (channels == 0) return;
    const std::uint32_t vectors = configuration.type == 2 ? 1 : channels;
    const std::uint32_t extent = configuration.type == 2 ? bins * channels : bins;
    const std::uint32_t begin = std::min(configuration.begin, extent);
    const std::uint32_t end = std::min(configuration.end, extent);
    const std::uint32_t partitions = (end - begin) / configuration.partition_size;
    if (partitions == 0) return;
    const Codebook& classbook = setup.books[configuration.classbook];
    const std::uint32_t class_stride = partitions;
    require(std::size_t{partitions} * vectors <= workspace.classifications.size(), Status::resource_limit);
    for (std::uint32_t pass = 0; pass < 8; ++pass) {
        std::uint32_t partition = 0;
        while (partition < partitions) {
            if (pass == 0) {
                for (std::uint32_t channel = 0; channel < vectors; ++channel) {
                    std::uint32_t value = symbol(workspace, reader, classbook);
                    // The most significant classification describes the first partition.
                    // Digits beyond the final partial group are still consumed/validated.
                    for (unsigned int digit = classbook.dimensions; digit > 0; --digit) {
                        const std::uint32_t classification = value % configuration.classifications;
                        value /= configuration.classifications;
                        const std::uint32_t destination = partition + digit - 1;
                        if (destination < partitions) workspace.classifications[channel * class_stride + destination] = classification;
                    }
                    charge(workspace, classbook.dimensions);
                    require(value == 0, Status::invalid_packet, reader.position());
                }
            }
            const std::uint32_t group = std::min(classbook.dimensions, partitions - partition);
            for (std::uint32_t within = 0; within < group; ++within, ++partition) {
                const std::uint32_t offset = begin + partition * configuration.partition_size;
                for (std::uint32_t channel = 0; channel < vectors; ++channel) {
                    const std::uint32_t classification = workspace.classifications[channel * class_stride + partition];
                    const std::int32_t selected = configuration.books[classification][pass];
                    if (selected < 0) continue;
                    const Codebook& book = setup.books[static_cast<std::size_t>(selected)];
                    if (configuration.type == 0) {
                        const std::uint32_t step = configuration.partition_size / book.dimensions;
                        for (std::uint32_t column = 0; column < step; ++column) {
                            const std::uint32_t entry = symbol(workspace, reader, book);
                            charge(workspace, book.dimensions);
                            const std::size_t source = std::size_t{entry} * book.dimensions;
                            const std::size_t base = std::size_t{workspace.bundle[channel]} * workspace.stride + offset + column;
                            for (std::uint32_t row = 0; row < book.dimensions; ++row)
                                workspace.spectrum[base + std::size_t{row} * step] += book.values[source + row];
                        }
                    } else {
                        std::uint32_t position = 0;
                        while (position < configuration.partition_size) {
                            const std::uint32_t entry = symbol(workspace, reader, book);
                            const std::uint32_t count = std::min(book.dimensions, configuration.partition_size - position);
                            charge(workspace, count);
                            const std::size_t source = std::size_t{entry} * book.dimensions;
                            if (configuration.type == 1) {
                                const std::size_t destination = std::size_t{workspace.bundle[channel]} * workspace.stride + offset + position;
                                for (std::uint32_t index = 0; index < count; ++index) workspace.spectrum[destination + index] += book.values[source + index];
                            } else {
                                for (std::uint32_t index = 0; index < count; ++index) {
                                    const std::uint32_t interleaved = offset + position + index;
                                    const std::uint32_t output_channel = workspace.bundle[interleaved % channels];
                                    const std::size_t destination = std::size_t{output_channel} * workspace.stride + interleaved / channels;
                                    workspace.spectrum[destination] += book.values[source + index];
                                }
                            }
                            position += count;
                        }
                    }
                }
            }
        }
    }
}
void window(std::span<double> samples, const Setup& setup, const bool large,
            const bool previous_large, const bool next_large) noexcept {
    const std::uint32_t size = static_cast<std::uint32_t>(samples.size());
    const std::uint32_t left_size = large && !previous_large ? setup.identification.blocks[0] : size;
    const std::uint32_t right_size = large && !next_large ? setup.identification.blocks[0] : size;
    const std::uint32_t left_begin = size / 4 - left_size / 4;
    const std::uint32_t left_end = left_begin + left_size / 2;
    const std::uint32_t right_begin = 3 * size / 4 - right_size / 4;
    const std::uint32_t right_end = right_begin + right_size / 2;
    const Transform& left = setup.transforms[left_size == setup.identification.blocks[0] ? 0 : 1];
    const Transform& right = setup.transforms[right_size == setup.identification.blocks[0] ? 0 : 1];
    std::fill(samples.begin(), samples.begin() + left_begin, 0.0);
    for (std::uint32_t index = left_begin; index < left_end; ++index) samples[index] *= left.window[index - left_begin];
    for (std::uint32_t index = right_begin; index < right_end; ++index) samples[index] *= right.window[right_end - index - 1];
    std::fill(samples.begin() + right_end, samples.end(), 0.0);
}
}
namespace {
// Restricted parameters: no element is reached through both (inverse_couple
// checks it).
void inverse_couple_bins(double* STX_VORBIS_RESTRICT magnitudes, double* STX_VORBIS_RESTRICT angles,
                         const std::size_t bins) noexcept {
    for (std::size_t bin = 0; bin < bins; ++bin) {
        const double magnitude = magnitudes[bin];
        const double angle = angles[bin];
        const bool positive_magnitude = magnitude > 0.0;
        const bool positive_angle = angle > 0.0;
        const bool subtract_angle = positive_magnitude == positive_angle;
        // Select the original add/subtract operation; do not negate the angle
        // or reassociate the expression, which could change signed zero.
        const double adjusted = subtract_angle ? magnitude - angle : magnitude + angle;
        const double left = positive_angle ? magnitude : adjusted;
        const double right = positive_angle ? adjusted : magnitude;
        magnitudes[bin] = left;
        angles[bin] = right;
    }
}
}
// Overlap rule: the magnitude and angle channels share no element (asserted
// in debug and sanitizer builds); setup requires distinct coupled channels,
// each its own stride of the spectrum.
void inverse_couple(const std::span<double> magnitudes, const std::span<double> angles) noexcept {
    assert(magnitudes.size() == angles.size());
    detail::require_disjoint(magnitudes, angles);
    inverse_couple_bins(magnitudes.data(), angles.data(), magnitudes.size());
}
namespace {
// The Setup is not read: the shifted plans are the workspace's (shifted_imdct.hpp).
void synthesize_shifted(Workspace& workspace, const Setup&, const std::uint32_t index,
                        const std::span<const double> spectrum, const std::span<double> time) {
    workspace.imdct.execute(index, spectrum, time);
}
void synthesize_fft(Workspace& workspace, const Setup& setup, const std::uint32_t index,
                    const std::span<const double> spectrum, const std::span<double> time) {
    inverse_mdct(setup.transforms[index], spectrum, time, workspace.real, workspace.imaginary, workspace.butterfly);
}
}
void prepare_workspace(Workspace& workspace, const Setup& setup, const Limits& limits) {
    const std::uint32_t channels = setup.identification.channels;
    const std::uint32_t block = setup.identification.blocks[1];
    workspace.stride = block / 2;
    require(workspace.stride <= limits.output_frames, Status::resource_limit);
    const std::size_t count = product(channels, workspace.stride, limits.memory_bytes / sizeof(double));
    workspace.spectrum.resize(count); workspace.floor_curve.resize(count); workspace.previous.resize(count);
    workspace.overlap_clear = false;
    workspace.time.resize(count * 2); workspace.pcm.resize(count); workspace.classifications.resize(count);
    if (setup.synthesis == Synthesis::automatic) {
        workspace.imdct.prepare(setup.identification.blocks[0], block);
        workspace.synthesize = synthesize_shifted;
    } else {
        workspace.real.resize(block); workspace.imaginary.resize(block);
        workspace.butterfly = select_butterfly(setup.synthesis);
        workspace.synthesize = synthesize_fft;
    }
    workspace.operation_limit = limits.packet_operations;
}
void reset_overlap(Workspace& workspace) noexcept {
    workspace.previous_block = 0; workspace.frames = 0;
    if (workspace.overlap_clear) return;
    std::fill(workspace.previous.begin(), workspace.previous.end(), 0.0);
    workspace.overlap_clear = true;
}
void decode_packet(Workspace& workspace, const Setup& setup, const std::span<const std::uint8_t> packet) {
    workspace.operations = 0; workspace.frames = 0;
    BitReader reader(packet);
    require(packet_bits(reader, 1) == 0, Status::invalid_packet);
    const std::uint32_t mode_index = packet_bits(reader, ilog(static_cast<std::uint32_t>(setup.modes.size() - 1)));
    require(mode_index < setup.modes.size(), Status::invalid_packet, reader.position());
    const Mode& mode = setup.modes[mode_index];
    const std::uint32_t block = setup.identification.blocks[mode.large ? 1 : 0];
    const std::uint32_t bins = block / 2;
    const std::uint32_t channels = setup.identification.channels;
    charge(workspace, std::uint64_t{channels} * block * 4);
    bool previous_large = false; bool next_large = false;
    if (mode.large) { previous_large = packet_bits(reader, 1) != 0; next_large = packet_bits(reader, 1) != 0; }
    const Mapping& mapping = setup.mappings[mode.mapping];
    charge(workspace, std::uint64_t{mapping.couplings.size()} * bins);
    std::fill(workspace.spectrum.begin(), workspace.spectrum.end(), 0.0);
    for (std::uint32_t channel = 0; channel < channels; ++channel) {
        const Floor& floor = setup.floors[mapping.floors[mapping.mux[channel]]];
        const std::span<double> curve(workspace.floor_curve.data() + std::size_t{channel} * workspace.stride, bins);
        bool present = false;
        try {
            if (floor.type == 1) present = floor1(workspace, setup, floor, reader, curve);
            else present = floor0(workspace, setup, floor, reader, curve, mode.large);
        } catch (const DecodeFailure& error) {
            if (error.status != Status::truncated) throw;
            // Vorbis packet peeling permits an exhausted floor to become silence.
        }
        workspace.floor_present[channel] = present; workspace.residue_present[channel] = present;
    }
    for (const Coupling& coupling : mapping.couplings) {
        if (workspace.residue_present[coupling.magnitude] || workspace.residue_present[coupling.angle]) {
            workspace.residue_present[coupling.magnitude] = true; workspace.residue_present[coupling.angle] = true;
        }
    }
    try {
        for (std::uint32_t submap = 0; submap < mapping.submaps; ++submap) {
            const Residue& configuration = setup.residues[mapping.residues[submap]];
            std::uint32_t bundled = 0; bool any = false;
            for (std::uint32_t channel = 0; channel < channels; ++channel) {
                if (mapping.mux[channel] != submap) continue;
                if (workspace.residue_present[channel]) any = true;
                if (configuration.type == 2 || workspace.residue_present[channel]) workspace.bundle[bundled++] = channel;
            }
            if (any) residue(workspace, setup, configuration, reader, bundled, bins);
        }
    } catch (const DecodeFailure& error) {
        if (error.status != Status::truncated) throw;
        // Unspecified residue after a peeled packet remains zero.
    }
    for (std::size_t index = mapping.couplings.size(); index > 0; --index) {
        const Coupling& coupling = mapping.couplings[index - 1];
        const std::size_t magnitude_base = std::size_t{coupling.magnitude} * workspace.stride;
        const std::size_t angle_base = std::size_t{coupling.angle} * workspace.stride;
        const std::span<double> magnitudes(workspace.spectrum.data() + magnitude_base, bins);
        const std::span<double> angles(workspace.spectrum.data() + angle_base, bins);
        inverse_couple(magnitudes, angles);
    }
    const std::uint32_t frames = workspace.previous_block == 0 ? 0 : (workspace.previous_block + block) / 4;
    // The packet's block size selects one of the setup's two transforms.
    const std::uint32_t transform = mode.large ? 1 : 0;
    for (std::uint32_t channel = 0; channel < channels; ++channel) {
        const std::size_t base = std::size_t{channel} * workspace.stride;
        const std::span<double> spectrum(workspace.spectrum.data() + base, bins);
        const std::span<double> time(workspace.time.data() + 2 * base, block);
        if (workspace.floor_present[channel]) {
            charge(workspace, std::uint64_t{block} * ilog(block - 1));
            for (std::uint32_t bin = 0; bin < bins; ++bin) {
                spectrum[bin] *= workspace.floor_curve[base + bin];
                require(std::isfinite(spectrum[bin]), Status::invalid_packet);
            }
            workspace.synthesize(workspace, setup, transform, spectrum, time);
            window(time, setup, mode.large, previous_large, next_large);
        } else std::fill(time.begin(), time.end(), 0.0);
        const std::int32_t current_start = (static_cast<std::int32_t>(block) - static_cast<std::int32_t>(workspace.previous_block)) / 4;
        for (std::uint32_t index = 0; index < frames; ++index) {
            const std::int32_t current = current_start + static_cast<std::int32_t>(index);
            double value = index < workspace.previous_block / 2 ? workspace.previous[base + index] : 0;
            if (current >= 0 && current < static_cast<std::int32_t>(block)) value += time[static_cast<std::size_t>(current)];
            require(std::isfinite(value) && std::abs(value) <= std::numeric_limits<float>::max(), Status::invalid_packet);
            workspace.pcm[base + index] = static_cast<float>(value);
        }
        std::copy(time.begin() + bins, time.end(), workspace.previous.begin() + static_cast<std::ptrdiff_t>(base));
        workspace.overlap_clear = false;
    }
    workspace.previous_block = block;
    workspace.frames = frames;
}
} // namespace stx_vorbis::detail
