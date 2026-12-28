#pragma once

#include "memory.hpp"
#include "restrict.hpp"
#include <stxlib/fft.hpp>
#include <stxlib/math.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory_resource>
#include <numbers>
#include <span>
#include <vector>

// The inverse MDCT of Synthesis::automatic, through STXlib's shifted
// (odd-frequency) real FFT, stxlib::fft::Plan64/Plan32 in Mode::shifted.
//
// Transform identity. Let the Vorbis block be N samples, M = N/2 spectral
// lines X[0..M) and Q = M/2. The IMDCT is the unnormalized M-point DCT-IV y of
// X, unfolded: y[Q..M), then the negated reverse of all of y, then -y[0..Q).
// y comes from one M-point inverse shifted transform of Q complex bins:
//
//   phi[k] = pi (k + 1/2) / N,                        0 <= k < Q
//   H[k]   = (X[k] - i X[M-1-k]) e^(i phi[k])
//   z      = irfft_M(H)                               (STXlib, Mode::shifted)
//   y[2j]       =  Q z[j]
//   y[M-1-2j]   = -Q z[Q+j],                          0 <= j < Q
//
// Mapping from BFFT's prepared BODFT (bodft_inverse_prepared at 0f75ca7, the
// provider this replaces), checked against fft.hpp's stated conventions:
// - bins: both take the Q = M/2 independent bins H[0..Q), k-th bin at
//   index k, real part then imaginary part (bfft_complex{re, im} and
//   fft::Complex64{re, im} have the same layout); both leave the upper half
//   to H[M-1-k] = conj H[k];
// - sign: both forwards are H[k] = sum_n x[n] e^(-2 pi i (k + 1/2) n / M), so
//   both inverses take e^(+2 pi i (k + 1/2) n / M);
// - scale: BFFT's inverse scales by 2/M over the packed half-spectrum;
//   STXlib's irfft is (1/M) times the inverse sum over all M bins, which with
//   the conjugate half is the same 2/M over the packed half. Each is the
//   exact inverse of the same forward, so z is the same sequence and the
//   rotation and the factor Q above are unchanged from the BFFT adapter.
// The decoder runs float64, as it ran BODFT_PRECISION_F64; float32 is
// instantiated by the transform test only.

namespace stx_vorbis::detail {

template <typename Real>
struct ShiftedPlanTypes;
template <>
struct ShiftedPlanTypes<double> final {
    using Plan = stxlib::fft::Plan64;
    using Complex = stxlib::fft::Complex64;
};
template <>
struct ShiftedPlanTypes<float> final {
    using Plan = stxlib::fft::Plan32;
    using Complex = stxlib::fft::Complex32;
};

// Why STXlib refused a plan, as the decoder's status: its allocator refused
// (allocation_failed), this build or machine has no kernel for it
// (unsupported), or the block shape is not one the plan takes (invalid_header;
// identification parsing already admits only powers of two 64..8192).
inline Status plan_failure_status(const stxlib::ErrorKind kind) noexcept {
    if (kind == stxlib::ErrorKind::out_of_memory) return Status::allocation_failed;
    if (kind == stxlib::ErrorKind::invalid_argument || kind == stxlib::ErrorKind::limit_exceeded)
        return Status::invalid_header;
    return Status::unsupported;
}

// The block sizes identification parsing admits: powers of two in this range.
inline constexpr std::uint32_t smallest_vorbis_block = 64;
inline constexpr std::uint32_t largest_vorbis_block = 8192;

inline bool vorbis_block(const std::uint32_t block) noexcept {
    const bool result = block >= smallest_vorbis_block && block <= largest_vorbis_block && (block & (block - 1)) == 0;
    return result;
}

// Decoder-owned inverse MDCT for a stream's two block sizes, reused across
// packets and channels. prepare is setup-only: it makes one shifted plan per
// distinct block size (M = block/2 points) and the rotations, and sizes the
// conversion buffers for the larger block. execute allocates nothing.
//
// Storage. The rotations and conversion buffers use the decoder's bounded
// resource. Each plan's state, tables and workspace come from STXlib's
// allocator (fft.hpp takes no memory resource); prepare asks STXlib for
// their exact bytes before making them (Plan::bytes) and charges the sum to
// the decoder's Memory, so the byte limit bounds them and the memory report
// counts them (owner, 2026-12-01). bytes() counts both; plan_bytes() the
// plans alone. The charge is returned when the plans are released.
//
// Threads: one at a time. Mode::shifted has no *_with_work form, so each
// irfft runs on its plan's own workspace; the plans live here, in the
// decoder's mutable workspace, never in the shared const Setup.
//
// Failure. prepare throws DecodeFailure (plan_failure_status) when STXlib
// refuses a plan or its byte query, and std::bad_alloc when the decoder's
// resource refuses (a buffer, or the plans' charge, which is refused before
// either plan is made), releasing the plans and their charge; the object is
// then unusable until a prepare succeeds. execute is noexcept and ends the process on a broken invariant
// (a buffer of the wrong shape, an unprepared index, or an irfft failure,
// which these checks rule out), as the codec's overlap assertions do.
template <typename Real>
class ShiftedImdct final {
public:
    using Plan = typename ShiftedPlanTypes<Real>::Plan;
    using Complex = typename ShiftedPlanTypes<Real>::Complex;

    // Borrows memory for the object's lifetime; memory must outlive it.
    explicit ShiftedImdct(Memory& memory)
        : memory_(&memory), rotations_(&memory), spectrum_(&memory), samples_(&memory), dct_(&memory) {}
    ShiftedImdct(const ShiftedImdct&) = delete;
    ShiftedImdct& operator=(const ShiftedImdct&) = delete;
    ~ShiftedImdct() { release(); }

    // The heap bytes STXlib's shifted plan for one block takes (M = block/2
    // points), as prepare charges it. Throws DecodeFailure when STXlib
    // refuses the query.
    static std::size_t plan_bytes_for(const std::uint32_t block) {
        stxlib::OperationResult<stxlib::usize> counted = Plan::bytes(block / 2, stxlib::fft::Mode::shifted);
        if (counted.failed()) {
            const stxlib::ErrorRecord* const record = counted.error();
            require(false, record == nullptr ? Status::unsupported : plan_failure_status((*record).kind()));
        }
        const std::size_t result = *counted.value();
        return result;
    }

    // The most prepare charges for any legal stream: over every pair of
    // block sizes identification admits (small <= large; one plan when they
    // are equal), the plans' bytes on this machine. Computed from STXlib's
    // query, never recorded: the bytes depend on this machine's first-level
    // data cache (fft.hpp, Plan64::bytes). 0 when STXlib refuses a query
    // (prepare then fails the same way).
    static std::size_t largest_plan_bytes() noexcept {
        constexpr std::uint32_t block_count = 8; // 64, 128, ..., 8192
        static_assert(smallest_vorbis_block << (block_count - 1) == largest_vorbis_block);
        std::array<std::size_t, block_count> each{};
        for (std::uint32_t index = 0; index < block_count; ++index) {
            const std::uint32_t block = smallest_vorbis_block << index;
            stxlib::OperationResult<stxlib::usize> counted = Plan::bytes(block / 2, stxlib::fft::Mode::shifted);
            if (counted.failed()) return 0;
            each[index] = *counted.value();
        }
        std::size_t largest = 0;
        for (std::uint32_t small = 0; small < block_count; ++small) {
            for (std::uint32_t large = small; large < block_count; ++large) {
                const std::size_t total = small == large ? each[small] : each[small] + each[large];
                largest = std::max(largest, total);
            }
        }
        return largest;
    }

    void prepare(const std::uint32_t small, const std::uint32_t large) {
        release();
        require(vorbis_block(small) && vorbis_block(large) && small <= large, Status::invalid_header);
        const bool same_shape = small == large;
        const std::uint32_t count = same_shape ? 1U : 2U;
        const std::array<std::uint32_t, 2> blocks{small, large};
        std::size_t rotation_count = 0;
        for (std::uint32_t index = 0; index < count; ++index) rotation_count += blocks[index] / 4;
        rotations_.resize(rotation_count);
        spectrum_.resize(large / 4);
        samples_.resize(large / 2);
        dct_.resize(large / 2);
        // Both plans' bytes are charged before either is made.
        std::size_t charge = 0;
        for (std::uint32_t index = 0; index < count; ++index) charge += plan_bytes_for(blocks[index]);
        (*memory_).charge(charge);
        plan_bytes_ = charge;
        std::size_t offset = 0;
        for (std::uint32_t index = 0; index < count; ++index) {
            const std::uint32_t block = blocks[index];
            stxlib::OperationResult<Plan> made = Plan::make(block / 2, stxlib::fft::Mode::shifted);
            if (made.failed()) {
                const stxlib::ErrorRecord* const record = made.error();
                const Status status = record == nullptr ? Status::unsupported : plan_failure_status((*record).kind());
                release();
                require(false, status);
            }
            plans_[index] = static_cast<stxlib::OperationResult<Plan>&&>(made).take_value();
            blocks_[index] = block;
            offsets_[index] = offset;
            const std::uint32_t quarter = block / 4;
            for (std::uint32_t bin = 0; bin < quarter; ++bin) {
                const double turns = (static_cast<double>(bin) + 0.5) / block;
                rotations_[offset + bin] =
                    Complex{static_cast<Real>(stxlib::math::cospi(turns)), static_cast<Real>(stxlib::math::sinpi(turns))};
            }
            offset += quarter;
        }
        same_shape_ = same_shape;
    }

    // Whether a prepare succeeded and nothing released it since.
    bool prepared() const noexcept { return !plans_[0].empty(); }

    // Bytes charged to the decoder's Memory: the buffers taken from it and
    // the plans' charge.
    std::size_t bytes() const noexcept {
        const std::size_t total = (rotations_.capacity() + spectrum_.capacity()) * sizeof(Complex)
            + (samples_.capacity() + dct_.capacity()) * sizeof(Real) + plan_bytes_;
        return total;
    }

    // The plans' charge alone (0 while unprepared).
    std::size_t plan_bytes() const noexcept { return plan_bytes_; }

    // Drops the plans and returns their charge; the buffers keep their
    // capacity for the next prepare.
    void release() noexcept {
        plans_[0] = Plan();
        plans_[1] = Plan();
        (*memory_).discharge(plan_bytes_);
        plan_bytes_ = 0;
        blocks_ = {};
        offsets_ = {};
        same_shape_ = false;
    }

    // Input N/2 spectral lines, output N samples, for block size `index`
    // (0 small, 1 large); borrows both only for this call.
    // Overlap rule: output shares no element with input, and neither shares
    // one with this object's own rotations, spectrum, samples or DCT storage
    // (asserted in debug and sanitizer builds).
    void execute(const std::uint32_t index, const std::span<const Real> input, const std::span<Real> output) noexcept {
        detail::require_disjoint(input, output);
        const std::span<const Complex> rotations(rotations_);
        const std::span<const Complex> spectrum(spectrum_);
        const std::span<const Real> samples(samples_);
        const std::span<const Real> dct(dct_);
        detail::require_disjoint(input, rotations);
        detail::require_disjoint(input, spectrum);
        detail::require_disjoint(input, samples);
        detail::require_disjoint(input, dct);
        detail::require_disjoint(output, rotations);
        detail::require_disjoint(output, spectrum);
        detail::require_disjoint(output, samples);
        detail::require_disjoint(output, dct);
        execute_parts(index, input.data(), input.size(), output.data(), output.size());
    }

private:
    // execute's work. Restricted parameters: no element is reached through
    // both, nor through this object's members (execute checks it).
    void execute_parts(const std::uint32_t index, const Real* STX_VORBIS_RESTRICT input_data,
                       const std::size_t input_size, Real* STX_VORBIS_RESTRICT output_data,
                       const std::size_t output_size) noexcept {
        if (index >= 2 || !prepared()) std::abort();
        const std::uint32_t slot = same_shape_ ? 0U : index;
        Plan& plan = plans_[slot];
        const std::uint32_t block = blocks_[slot];
        const std::uint32_t bins = block / 2;
        const std::uint32_t quarter = block / 4;
        if (input_size != bins || output_size != block || plan.size() != bins || plan.bins() != quarter
            || spectrum_.size() < quarter || samples_.size() < bins || dct_.size() < bins)
            std::abort();
        const std::span<const Real> input(input_data, input_size);
        const std::span<Real> output(output_data, output_size);
        const std::span<const Complex> rotations = std::span<const Complex>(rotations_).subspan(offsets_[slot], quarter);
        for (std::uint32_t bin = 0; bin < quarter; ++bin) {
            const Real low = input[bin];
            const Real high = input[bins - 1 - bin];
            const Complex rotation = rotations[bin];
            spectrum_[bin].re = low * rotation.re + high * rotation.im;
            spectrum_[bin].im = low * rotation.im - high * rotation.re;
        }
        const stxlib::OperationStatus status = plan.irfft(stxlib::View<Complex>(spectrum_.data(), quarter),
                                                          stxlib::MutableView<Real>(samples_.data(), bins));
        if (status.failed()) std::abort();
        const Real scale = static_cast<Real>(quarter);
        for (std::uint32_t bin = 0; bin < quarter; ++bin) {
            dct_[2 * bin] = scale * samples_[bin];
            dct_[bins - 1 - 2 * bin] = -scale * samples_[quarter + bin];
        }
        for (std::uint32_t sample = 0; sample < quarter; ++sample) output[sample] = dct_[quarter + sample];
        for (std::uint32_t sample = 0; sample < bins; ++sample) output[quarter + sample] = -dct_[bins - 1 - sample];
        for (std::uint32_t sample = 0; sample < quarter; ++sample) output[3 * quarter + sample] = -dct_[sample];
    }

    Memory* memory_;
    std::size_t plan_bytes_{0};
    std::array<Plan, 2> plans_{};
    std::array<std::uint32_t, 2> blocks_{};
    std::array<std::size_t, 2> offsets_{};
    std::pmr::vector<Complex> rotations_;
    std::pmr::vector<Complex> spectrum_;
    std::pmr::vector<Real> samples_;
    std::pmr::vector<Real> dct_;
    bool same_shape_{false};
};

} // namespace stx_vorbis::detail
