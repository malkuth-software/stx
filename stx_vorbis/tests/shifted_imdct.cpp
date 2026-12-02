// The inverse MDCT of Synthesis::automatic through STXlib's shifted FFT
// (src/shifted_imdct.hpp), float64 and float32, for every Vorbis block size
// 64..8192: against a long-double direct cosine sum (the IMDCT's definition),
// and in float64 also against the explicit modes' complex-FFT inverse_mdct,
// with BFFT's tolerances (1e-9 absolute), unchanged from the BODFT test this
// replaces. Each size runs once as the large block beside a 64-sample small
// block (two plans) and once with both sizes equal (one plan). Then a timing
// CSV, one row per round and implementation ("current" the complex FFT,
// "stxlib" and "stxlib-f32" the shifted path), in the old test's columns,
// so a run of this binary and of stx_vorbis_bodft before it compare kernel
// speed.
#include "shifted_imdct.hpp"
#include "synthesis.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <numbers>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

void check(const bool condition, const char* const message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::abort();
}

template <typename Real>
void fill_pattern(const std::span<Real> input, const unsigned int pattern) {
    if (pattern == 0) {
        std::fill(input.begin(), input.end(), Real{0});
        return;
    }
    if (pattern == 1) {
        std::fill(input.begin(), input.end(), Real{0});
        input[input.size() / 2] = Real{1};
        return;
    }
    if (pattern == 2) {
        std::fill(input.begin(), input.end(), Real{1});
        return;
    }
    if (pattern == 3) {
        for (std::size_t index = 0; index < input.size(); ++index)
            input[index] = index % 2 == 0 ? Real{1} : Real{-1};
        return;
    }
    for (std::size_t index = 0; index < input.size(); ++index)
        input[index] = static_cast<Real>(std::sin(static_cast<double>(index) * 0.17));
}

// The IMDCT's definition at one output sample, in long double:
// y[n] = sum_k X[k] cos(pi/(2N) (2n + 1 + N/2)(2k + 1)). The rational phase is
// reduced modulo 2 pi in integer arithmetic, avoiding large-angle libm
// reduction noise in this direct sum.
template <typename Real>
long double reference_sample(const std::span<const Real> input, const unsigned int block, const unsigned int sample) {
    long double reference = 0.0L;
    for (unsigned int bin = 0; bin < block / 2; ++bin) {
        const std::uint64_t numerator = std::uint64_t{2 * sample + 1 + block / 2} * (2 * bin + 1);
        const std::uint64_t phase = numerator % (4 * block);
        const long double angle = std::numbers::pi_v<long double> * static_cast<long double>(phase) / (2 * block);
        reference += static_cast<long double>(input[bin]) * std::cos(angle);
    }
    return reference;
}

// The largest difference allowed against the long-double sum. float64 keeps
// the BODFT test's 1e-9. float32: the unnormalized DCT-IV is sqrt(M/2) times
// an orthogonal map (M = N/2), and an FFT's rounding error grows with
// log2(M) times the output norm, so the bound is eight float epsilons times
// log2(M) sqrt(M/2) ||X||_2; this covers the rounded rotations, the factor
// M/2 and the output's own rounding.
template <typename Real>
double tolerance(const std::span<const Real> input, const unsigned int block);
template <>
double tolerance<double>(const std::span<const double>, const unsigned int) {
    return 1e-9;
}
template <>
double tolerance<float>(const std::span<const float> input, const unsigned int block) {
    double energy = 0.0;
    for (const float value : input) energy += static_cast<double>(value) * static_cast<double>(value);
    const double points = static_cast<double>(block / 2);
    const double bound = 8.0 * static_cast<double>(std::numeric_limits<float>::epsilon()) * std::log2(points)
        * std::sqrt(points / 2.0) * std::sqrt(energy);
    return std::max(bound, static_cast<double>(std::numeric_limits<float>::min()));
}

// One block size through `imdct` at `index` against the cosine sum, every
// pattern; returns the largest error seen.
template <typename Real>
double check_against_definition(stx_vorbis::detail::ShiftedImdct<Real>& imdct, const unsigned int index,
                                const unsigned int block, std::vector<Real>& input, std::vector<Real>& output,
                                const char* const label) {
    double maximum = 0.0;
    const std::span<Real> spectrum = std::span<Real>(input).first(block / 2);
    const std::span<Real> time = std::span<Real>(output).first(block);
    for (unsigned int pattern = 0; pattern < 5; ++pattern) {
        fill_pattern<Real>(spectrum, pattern);
        std::fill(time.begin(), time.end(), std::numeric_limits<Real>::quiet_NaN());
        imdct.execute(index, spectrum, time);
        const std::span<const Real> observed(spectrum);
        const double allowed = tolerance<Real>(observed, block);
        // Every sample of the smaller blocks; a stride of N/128 above 1024.
        const unsigned int step = block <= 1024 ? 1U : block / 128;
        for (unsigned int sample = 0; sample < block; ++sample) {
            check(std::isfinite(static_cast<double>(time[sample])), "shifted IMDCT nonfinite sample");
            if (sample % step != 0) continue;
            const long double reference = reference_sample<Real>(observed, block, sample);
            const double error = static_cast<double>(std::fabs(static_cast<long double>(time[sample]) - reference));
            maximum = std::max(maximum, error);
            if (error >= allowed)
                std::fprintf(stderr, "%s block=%u index=%u pattern=%u sample=%u actual=%.17g oracle=%.17Lg allowed=%.3g\n",
                    label, block, index, pattern, sample, static_cast<double>(time[sample]), reference, allowed);
            check(error < allowed, "shifted IMDCT/direct cosine definition disagreement");
        }
    }
    return maximum;
}

// prepare(small, large) then both indices, as the decoder calls them.
template <typename Real>
double check_pair(stx_vorbis::detail::Memory& memory, const unsigned int small, const unsigned int large,
                  const char* const label) {
    stx_vorbis::detail::ShiftedImdct<Real> imdct(memory);
    check(!imdct.prepared(), "a new transform is unprepared");
    imdct.prepare(small, large);
    check(imdct.prepared(), "prepare makes the plans");
    std::vector<Real> input(large / 2, Real{0});
    std::vector<Real> output(large, Real{0});
    const double small_error = check_against_definition<Real>(imdct, 0, small, input, output, label);
    const double large_error = check_against_definition<Real>(imdct, 1, large, input, output, label);
    return std::max(small_error, large_error);
}

// Shapes the decoder never passes are refused before any plan is made.
struct BlockShape final {
    unsigned int small{0};
    unsigned int large{0};
};
void check_refusals(stx_vorbis::detail::Memory& memory) {
    const std::array<BlockShape, 4> shapes{BlockShape{32, 64}, BlockShape{64, 16384}, BlockShape{96, 256},
                                           BlockShape{512, 256}};
    for (const BlockShape& shape : shapes) {
        stx_vorbis::detail::ShiftedImdct<double> imdct(memory);
        bool refused = false;
        try { imdct.prepare(shape.small, shape.large); }
        catch (const stx_vorbis::detail::DecodeFailure& failure) { refused = failure.status == stx_vorbis::Status::invalid_header; }
        check(refused && !imdct.prepared(), "invalid block shape refused as invalid_header");
        check(imdct.plan_bytes() == 0, "a refused shape charges no plan bytes");
    }
}

void run(const unsigned int block) {
    // The transform charges its plans to a decoder Memory; unlimited here.
    stx_vorbis::detail::Memory memory(std::numeric_limits<std::size_t>::max(), nullptr);
    const unsigned int small = std::min(64U, block);
    const double error64 = std::max(check_pair<double>(memory, small, block, "f64"),
                                    check_pair<double>(memory, block, block, "f64"));
    const double error32 = std::max(check_pair<float>(memory, small, block, "f32"),
                                    check_pair<float>(memory, block, block, "f32"));

    // float64 against the explicit modes' complex FFT, at every sample.
    stx_vorbis::detail::Transform original(&memory);
    stx_vorbis::detail::prepare_transform(original, block);
    stx_vorbis::detail::ShiftedImdct<double> candidate(memory);
    candidate.prepare(block, block);
    stx_vorbis::detail::ShiftedImdct<float> candidate32(memory);
    candidate32.prepare(block, block);
    const stx_vorbis::detail::Butterfly butterfly =
        stx_vorbis::detail::select_butterfly(stx_vorbis::Synthesis::automatic);
    std::vector<double> input(block / 2, 0.0);
    std::vector<double> expected(block, 0.0);
    std::vector<double> actual(block, 0.0);
    std::vector<double> real(block, 0.0);
    std::vector<double> imaginary(block, 0.0);
    std::vector<float> input32(block / 2, 0.0F);
    std::vector<float> actual32(block, 0.0F);
    double maximum = 0.0;
    for (unsigned int pattern = 0; pattern < 5; ++pattern) {
        fill_pattern<double>(input, pattern);
        stx_vorbis::detail::inverse_mdct(original, input, expected, real, imaginary, butterfly);
        candidate.execute(0, input, actual);
        for (unsigned int index = 0; index < block; ++index) {
            const double error = std::abs(actual[index] - expected[index]);
            maximum = std::max(maximum, error);
            check(std::isfinite(actual[index]) && error < 1e-9, "shifted/current IMDCT disagreement");
        }
    }
    std::fprintf(stderr, "block=%u max_error: f64 definition %.3g, f64 current %.3g, f32 definition %.3g\n",
        block, error64, maximum, error32);
    for (std::size_t index = 0; index < input32.size(); ++index) input32[index] = static_cast<float>(input[index]);

    constexpr unsigned int iterations = 1000;
    double probe = 0.0;
    for (unsigned int round = 0; round < 7; ++round) {
        for (unsigned int entry = 0; entry < 3; ++entry) {
            const unsigned int implementation = (round + entry) % 3;
            const Clock::time_point start = Clock::now();
            if (implementation == 0) {
                for (unsigned int iteration = 0; iteration < iterations; ++iteration) {
                    stx_vorbis::detail::inverse_mdct(original, input, actual, real, imaginary, butterfly);
                    probe += actual[iteration % block];
                }
            } else if (implementation == 1) {
                for (unsigned int iteration = 0; iteration < iterations; ++iteration) {
                    candidate.execute(0, input, actual);
                    probe += actual[iteration % block];
                }
            } else {
                for (unsigned int iteration = 0; iteration < iterations; ++iteration) {
                    candidate32.execute(0, input32, actual32);
                    probe += static_cast<double>(actual32[iteration % block]);
                }
            }
            const Clock::time_point end = Clock::now();
            const double elapsed = std::chrono::duration<double, std::micro>(end - start).count();
            const double per_call = elapsed / iterations;
            const char* const name = implementation == 0 ? "current" : implementation == 1 ? "stxlib" : "stxlib-f32";
            std::printf("%u,%u,%s,%.9f,%.12g,%.12g\n", block, round, name, per_call, maximum, probe);
        }
    }
}
} // namespace

int main() {
    std::fputs("STXlib shifted-FFT inverse MDCT\n", stderr);
    stx_vorbis::detail::Memory refusals(std::numeric_limits<std::size_t>::max(), nullptr);
    check_refusals(refusals);
    std::puts("block,round,implementation,microseconds,max_baseline_error,probe");
    for (unsigned int block = 64; block <= 8192; block *= 2) run(block);
    return 0;
}
