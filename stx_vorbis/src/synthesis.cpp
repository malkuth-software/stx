#include "synthesis.hpp"
#include "restrict.hpp"
#include <stxlib/math.hpp>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#if defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif
#include <stxlib/simd.hpp>
namespace stx_vorbis {
bool synthesis_available(const Synthesis implementation) noexcept {
    if (implementation == Synthesis::automatic || implementation == Synthesis::scalar) return true;
    if (implementation == Synthesis::autovectorized) return true;
#if defined(__wasm_simd128__)
    if (implementation == Synthesis::wasm128) return true;
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    if (implementation == Synthesis::neon) return true;
#endif
#if defined(__x86_64__) || defined(_M_X64)
    if (implementation == Synthesis::sse2) return true;
#if defined(__clang__) || defined(__GNUC__)
    // STXlib's detection (CPUID with the operating system's AVX state),
    // lowered by STX_SIMD_LEVEL, as stx_fft dispatches.
    if (implementation == Synthesis::avx2) {
        return static_cast<std::int32_t>(stxlib::simd::selected_level()) >=
               static_cast<std::int32_t>(stxlib::simd::Level::avx2_fma);
    }
#endif
#endif
    return false;
}
namespace detail {
void prepare_transform(Transform& transform, const std::uint32_t block) {
    transform.block = block;
    transform.fft_size = block;
    const std::uint32_t size = transform.fft_size;
    const std::uint32_t bits = ilog(size - 1);
    transform.permutation.resize(size);
    for (std::uint32_t index = 0; index < size; ++index) {
        std::uint32_t source = index;
        std::uint32_t destination = 0;
        for (std::uint32_t bit = 0; bit < bits; ++bit) { destination = 2 * destination + (source & 1U); source >>= 1; }
        transform.permutation[index] = destination;
    }
    // Stage-major twiddles: each butterfly kernel reads contiguous coefficients.
    transform.cosine.resize(size - 1); transform.sine.resize(size - 1);
    for (std::uint32_t width = 2; width <= size; width *= 2) {
        const std::uint32_t half = width / 2;
        for (std::uint32_t index = 0; index < half; ++index) {
            // The angle 2 pi index / width as a fraction of pi, exact (width is
            // a power of two), through STXlib's half-turn kernels.
            const double turns = 2.0 * index / width;
            transform.cosine[half - 1 + index] = stxlib::math::cospi(turns);
            transform.sine[half - 1 + index] = stxlib::math::sinpi(turns);
        }
    }
    transform.pre_cosine.resize(block / 2); transform.pre_sine.resize(block / 2);
    transform.post_cosine.resize(block); transform.post_sine.resize(block);
    for (std::uint32_t index = 0; index < block / 2; ++index) {
        const double turns = static_cast<double>(index) / block;
        transform.pre_cosine[index] = stxlib::math::cospi(turns); transform.pre_sine[index] = stxlib::math::sinpi(turns);
    }
    for (std::uint32_t index = 0; index < block; ++index) {
        const double turns = (index + block / 4 + 0.5) / block;
        transform.post_cosine[index] = stxlib::math::cospi(turns); transform.post_sine[index] = stxlib::math::sinpi(turns);
    }
    prepare_window(transform, block);
}
void prepare_window(Transform& transform, const std::uint32_t block) {
    transform.block = block;
    transform.window.resize(block / 2);
    for (std::uint32_t index = 0; index < block / 2; ++index) {
        // sin(pi/2 sin^2(pi (index + 1/2) / block)), both as fractions of pi.
        const double inner = stxlib::math::sinpi((static_cast<double>(index) + 0.5) / block);
        transform.window[index] = stxlib::math::sinpi(0.5 * inner * inner);
    }
}
namespace {
// Restricted parameters: no element is reached through two of them
// (scalar_butterfly checks it).
void butterfly_pass(double* STX_VORBIS_RESTRICT const real, double* STX_VORBIS_RESTRICT const imaginary,
                    const double* STX_VORBIS_RESTRICT const cosine, const double* STX_VORBIS_RESTRICT const sine,
                    const std::size_t half, const std::size_t size) noexcept {
    for (std::size_t base = 0; base < size; base += 2 * half) {
        for (std::size_t index = 0; index < half; ++index) {
            const std::size_t left = base + index;
            const std::size_t right = left + half;
            const double c = cosine[index]; const double s = sine[index];
            const double product_real = real[right] * c - imaginary[right] * s;
            const double product_imaginary = real[right] * s + imaginary[right] * c;
            const double left_real = real[left]; const double left_imaginary = imaginary[left];
            real[left] = left_real + product_real; imaginary[left] = left_imaginary + product_imaginary;
            real[right] = left_real - product_real; imaginary[right] = left_imaginary - product_imaginary;
        }
    }
}
// The butterflies' overlap rule: real and imaginary (size elements each)
// share no element with each other or with the half-element cosine and sine
// tables (asserted in debug and sanitizer builds); inverse_mdct passes the
// workspace's two vectors and the plan's tables.
void require_butterfly_disjoint(const double* const real, const double* const imaginary, const double* const cosine,
                                const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    const std::span<const double> real_part(real, size);
    const std::span<const double> imaginary_part(imaginary, size);
    detail::require_disjoint(real_part, imaginary_part);
    detail::require_disjoint(real_part, std::span<const double>(cosine, half));
    detail::require_disjoint(real_part, std::span<const double>(sine, half));
    detail::require_disjoint(imaginary_part, std::span<const double>(cosine, half));
    detail::require_disjoint(imaginary_part, std::span<const double>(sine, half));
}
}
// Overlap rule: require_butterfly_disjoint's.
void scalar_butterfly(double* const real, double* const imaginary, const double* const cosine,
                      const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    butterfly_pass(real, imaginary, cosine, sine, half, size);
}
// Overlap rule: require_butterfly_disjoint's. butterfly_pass is a plain counted loop over
// restricted pointers, with the SSE2 pass's operations in its order (unfused; the build
// forbids contraction), and the compiler vectorizes it: two lanes of SSE2 on x86-64, NEON on
// arm64 and f64x2 on wasm. scalar_butterfly runs the same loop; this member names it as the
// autovectorized path for Synthesis::automatic.
void autovectorized_butterfly(double* const real, double* const imaginary, const double* const cosine,
                              const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    butterfly_pass(real, imaginary, cosine, sine, half, size);
}
#if defined(__wasm_simd128__)
namespace {
// The SSE2 pass in wasm SIMD128: the same operations, lane for lane.
// Restricted parameters: no element is reached through two of them
// (wasm128_butterfly checks it).
void wasm128_pass(double* STX_VORBIS_RESTRICT const real, double* STX_VORBIS_RESTRICT const imaginary,
                  const double* STX_VORBIS_RESTRICT const cosine, const double* STX_VORBIS_RESTRICT const sine,
                  const std::size_t half, const std::size_t size) noexcept {
    if (half < 2) { scalar_butterfly(real, imaginary, cosine, sine, half, size); return; }
    for (std::size_t base = 0; base < size; base += 2 * half) {
        for (std::size_t index = 0; index < half; index += 2) {
            const std::size_t left = base + index;
            const std::size_t right = left + half;
            const v128_t c = wasm_v128_load(cosine + index); const v128_t s = wasm_v128_load(sine + index);
            const v128_t rr = wasm_v128_load(real + right); const v128_t ri = wasm_v128_load(imaginary + right);
            const v128_t pr = wasm_f64x2_sub(wasm_f64x2_mul(rr, c), wasm_f64x2_mul(ri, s));
            const v128_t pi = wasm_f64x2_add(wasm_f64x2_mul(rr, s), wasm_f64x2_mul(ri, c));
            const v128_t lr = wasm_v128_load(real + left); const v128_t li = wasm_v128_load(imaginary + left);
            wasm_v128_store(real + left, wasm_f64x2_add(lr, pr)); wasm_v128_store(imaginary + left, wasm_f64x2_add(li, pi));
            wasm_v128_store(real + right, wasm_f64x2_sub(lr, pr)); wasm_v128_store(imaginary + right, wasm_f64x2_sub(li, pi));
        }
    }
}
}
// Overlap rule: require_butterfly_disjoint's.
void wasm128_butterfly(double* const real, double* const imaginary, const double* const cosine,
                       const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    wasm128_pass(real, imaginary, cosine, sine, half, size);
}
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
namespace {
// Restricted parameters: no element is reached through two of them
// (neon_butterfly checks it).
void neon_pass(double* STX_VORBIS_RESTRICT const real, double* STX_VORBIS_RESTRICT const imaginary,
               const double* STX_VORBIS_RESTRICT const cosine, const double* STX_VORBIS_RESTRICT const sine,
               const std::size_t half, const std::size_t size) noexcept {
    if (half < 2) { scalar_butterfly(real, imaginary, cosine, sine, half, size); return; }
    for (std::size_t base = 0; base < size; base += 2 * half) {
        for (std::size_t index = 0; index < half; index += 2) {
            const std::size_t left = base + index;
            const std::size_t right = left + half;
            const float64x2_t c = vld1q_f64(cosine + index); const float64x2_t s = vld1q_f64(sine + index);
            const float64x2_t rr = vld1q_f64(real + right); const float64x2_t ri = vld1q_f64(imaginary + right);
            const float64x2_t pr = vsubq_f64(vmulq_f64(rr, c), vmulq_f64(ri, s));
            const float64x2_t pi = vaddq_f64(vmulq_f64(rr, s), vmulq_f64(ri, c));
            const float64x2_t lr = vld1q_f64(real + left); const float64x2_t li = vld1q_f64(imaginary + left);
            vst1q_f64(real + left, vaddq_f64(lr, pr)); vst1q_f64(imaginary + left, vaddq_f64(li, pi));
            vst1q_f64(real + right, vsubq_f64(lr, pr)); vst1q_f64(imaginary + right, vsubq_f64(li, pi));
        }
    }
}
}
// Overlap rule: require_butterfly_disjoint's.
void neon_butterfly(double* const real, double* const imaginary, const double* const cosine,
                    const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    neon_pass(real, imaginary, cosine, sine, half, size);
}
#endif
#if defined(__x86_64__) || defined(_M_X64)
namespace {
// Restricted parameters: no element is reached through two of them
// (sse2_butterfly checks it).
void sse2_pass(double* STX_VORBIS_RESTRICT const real, double* STX_VORBIS_RESTRICT const imaginary,
               const double* STX_VORBIS_RESTRICT const cosine, const double* STX_VORBIS_RESTRICT const sine,
               const std::size_t half, const std::size_t size) noexcept {
    if (half < 2) { scalar_butterfly(real, imaginary, cosine, sine, half, size); return; }
    for (std::size_t base = 0; base < size; base += 2 * half) {
        for (std::size_t index = 0; index < half; index += 2) {
            const std::size_t left = base + index;
            const std::size_t right = left + half;
            const __m128d c = _mm_loadu_pd(cosine + index); const __m128d s = _mm_loadu_pd(sine + index);
            const __m128d rr = _mm_loadu_pd(real + right); const __m128d ri = _mm_loadu_pd(imaginary + right);
            const __m128d pr = _mm_sub_pd(_mm_mul_pd(rr, c), _mm_mul_pd(ri, s));
            const __m128d pi = _mm_add_pd(_mm_mul_pd(rr, s), _mm_mul_pd(ri, c));
            const __m128d lr = _mm_loadu_pd(real + left); const __m128d li = _mm_loadu_pd(imaginary + left);
            _mm_storeu_pd(real + left, _mm_add_pd(lr, pr)); _mm_storeu_pd(imaginary + left, _mm_add_pd(li, pi));
            _mm_storeu_pd(real + right, _mm_sub_pd(lr, pr)); _mm_storeu_pd(imaginary + right, _mm_sub_pd(li, pi));
        }
    }
}
}
// Overlap rule: require_butterfly_disjoint's.
void sse2_butterfly(double* const real, double* const imaginary, const double* const cosine,
                    const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    sse2_pass(real, imaginary, cosine, sine, half, size);
}
#if defined(__clang__) || defined(__GNUC__)
// Four independent adjacent groups share the first-stage coefficient. Pack
// their left/right values in registers; storage stays in its original order.
// The stage contract supplies an even size and disjoint real/imaginary arrays.
__attribute__((target("avx2")))
void avx2_first_stage(double* const real, double* const imaginary,
                      const double* const cosine, const double* const sine,
                      const std::size_t size) noexcept {
    const std::size_t paired = size - size % 8;
    const __m256d c = _mm256_set1_pd(cosine[0]);
    const __m256d s = _mm256_set1_pd(sine[0]);
    for (std::size_t base = 0; base < paired; base += 8) {
        const __m256d real_first = _mm256_loadu_pd(real + base);
        const __m256d real_second = _mm256_loadu_pd(real + base + 4);
        const __m256d imaginary_first = _mm256_loadu_pd(imaginary + base);
        const __m256d imaginary_second = _mm256_loadu_pd(imaginary + base + 4);
        const __m256d lr = _mm256_unpacklo_pd(real_first, real_second);
        const __m256d rr = _mm256_unpackhi_pd(real_first, real_second);
        const __m256d li = _mm256_unpacklo_pd(imaginary_first, imaginary_second);
        const __m256d ri = _mm256_unpackhi_pd(imaginary_first, imaginary_second);
        const __m256d pr = _mm256_sub_pd(_mm256_mul_pd(rr, c), _mm256_mul_pd(ri, s));
        const __m256d pi = _mm256_add_pd(_mm256_mul_pd(rr, s), _mm256_mul_pd(ri, c));
        const __m256d real_sum = _mm256_add_pd(lr, pr);
        const __m256d real_difference = _mm256_sub_pd(lr, pr);
        const __m256d imaginary_sum = _mm256_add_pd(li, pi);
        const __m256d imaginary_difference = _mm256_sub_pd(li, pi);
        _mm256_storeu_pd(real + base, _mm256_unpacklo_pd(real_sum, real_difference));
        _mm256_storeu_pd(real + base + 4, _mm256_unpackhi_pd(real_sum, real_difference));
        _mm256_storeu_pd(imaginary + base, _mm256_unpacklo_pd(imaginary_sum, imaginary_difference));
        _mm256_storeu_pd(imaginary + base + 4, _mm256_unpackhi_pd(imaginary_sum, imaginary_difference));
    }
    if (paired != size) {
        sse2_butterfly(real + paired, imaginary + paired, cosine, sine, 1, size - paired);
    }
}
namespace {
// Restricted parameters: no element is reached through two of them
// (avx2_butterfly checks it).
__attribute__((target("avx2")))
void avx2_pass(double* STX_VORBIS_RESTRICT const real, double* STX_VORBIS_RESTRICT const imaginary,
               const double* STX_VORBIS_RESTRICT const cosine, const double* STX_VORBIS_RESTRICT const sine,
               const std::size_t half, const std::size_t size) noexcept {
    if (half == 1) { avx2_first_stage(real, imaginary, cosine, sine, size); return; }
    if (half < 4) { sse2_butterfly(real, imaginary, cosine, sine, half, size); return; }
    for (std::size_t base = 0; base < size; base += 2 * half) {
        for (std::size_t index = 0; index < half; index += 4) {
            const std::size_t left = base + index;
            const std::size_t right = left + half;
            const __m256d c = _mm256_loadu_pd(cosine + index); const __m256d s = _mm256_loadu_pd(sine + index);
            const __m256d rr = _mm256_loadu_pd(real + right); const __m256d ri = _mm256_loadu_pd(imaginary + right);
            const __m256d pr = _mm256_sub_pd(_mm256_mul_pd(rr, c), _mm256_mul_pd(ri, s));
            const __m256d pi = _mm256_add_pd(_mm256_mul_pd(rr, s), _mm256_mul_pd(ri, c));
            const __m256d lr = _mm256_loadu_pd(real + left); const __m256d li = _mm256_loadu_pd(imaginary + left);
            _mm256_storeu_pd(real + left, _mm256_add_pd(lr, pr)); _mm256_storeu_pd(imaginary + left, _mm256_add_pd(li, pi));
            _mm256_storeu_pd(real + right, _mm256_sub_pd(lr, pr)); _mm256_storeu_pd(imaginary + right, _mm256_sub_pd(li, pi));
        }
    }
}
}
// Overlap rule: require_butterfly_disjoint's.
__attribute__((target("avx2")))
__attribute__((target("avx2")))
void avx2_butterfly(double* const real, double* const imaginary, const double* const cosine,
                    const double* const sine, const std::size_t half, const std::size_t size) noexcept {
    require_butterfly_disjoint(real, imaginary, cosine, sine, half, size);
    avx2_pass(real, imaginary, cosine, sine, half, size);
}
#endif
#endif
namespace {
// The butterfly of Synthesis::automatic (automatic decoding itself runs STXlib's shifted FFT;
// the butterfly serves the explicit modes' comparisons): the form stxlib::simd::select_variant
// picks, at STXlib's selected level and path, from the forms this build offers.
Butterfly automatic_butterfly() noexcept {
    stxlib::simd::Offer offer{};
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64) || defined(__wasm_simd128__)
    offer.intrinsics128 = true;
#endif
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    offer.intrinsics_avx2_fma = true;
#endif
    offer.autovectorized128 = true;
    const stxlib::simd::Variant variant = stxlib::simd::select_variant(offer);
    Butterfly chosen = scalar_butterfly;
    switch (variant) {
    case stxlib::simd::Variant::scalar:
        chosen = scalar_butterfly;
        break;
    case stxlib::simd::Variant::intrinsics128:
#if defined(__aarch64__) || defined(_M_ARM64)
        chosen = neon_butterfly;
#elif defined(__x86_64__) || defined(_M_X64)
        chosen = sse2_butterfly;
#elif defined(__wasm_simd128__)
        chosen = wasm128_butterfly;
#endif
        break;
    case stxlib::simd::Variant::intrinsics_avx2_fma:
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
        chosen = avx2_butterfly;
#endif
        break;
    case stxlib::simd::Variant::autovectorized128:
    case stxlib::simd::Variant::autovectorized_avx2_fma:
        chosen = autovectorized_butterfly;
        break;
    }
    return chosen;
}
}
Butterfly select_butterfly(const Synthesis requested) {
    require(synthesis_available(requested), Status::unsupported);
    if (requested == Synthesis::automatic) return automatic_butterfly();
    if (requested == Synthesis::autovectorized) return autovectorized_butterfly;
#if defined(__aarch64__) || defined(_M_ARM64)
    if (requested == Synthesis::neon) return neon_butterfly;
#endif
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__clang__) || defined(__GNUC__)
    if (requested == Synthesis::avx2) return avx2_butterfly;
#endif
    if (requested == Synthesis::sse2) return sse2_butterfly;
#endif
#if defined(__wasm_simd128__)
    if (requested == Synthesis::wasm128) return wasm128_butterfly;
#endif
    return scalar_butterfly;
}
namespace {
// Restricted parameters: no element is reached through two of them
// (inverse_mdct checks it).
void inverse_mdct_parts(const Transform& plan, const double* STX_VORBIS_RESTRICT spectrum_data,
                        const std::size_t spectrum_size, double* STX_VORBIS_RESTRICT time_data,
                        const std::size_t time_size, double* STX_VORBIS_RESTRICT real_data,
                        const std::size_t real_size, double* STX_VORBIS_RESTRICT imaginary_data,
                        const std::size_t imaginary_size, const Butterfly butterfly) noexcept {
    const std::span<const double> spectrum(spectrum_data, spectrum_size);
    const std::span<double> time(time_data, time_size);
    const std::span<double> real(real_data, real_size);
    const std::span<double> imaginary(imaginary_data, imaginary_size);
    const std::uint32_t size = plan.fft_size;
    std::fill_n(real.begin(), size, 0.0); std::fill_n(imaginary.begin(), size, 0.0);
    const std::uint32_t bins = plan.block / 2;
    for (std::uint32_t index = 0; index < bins; ++index) {
        const std::uint32_t destination = plan.permutation[index];
        real[destination] = spectrum[index] * plan.pre_cosine[index];
        imaginary[destination] = spectrum[index] * plan.pre_sine[index];
    }
    for (std::uint32_t width = 2; width <= size; width *= 2) {
        const std::uint32_t half = width / 2;
        const double* const cosine = plan.cosine.data() + half - 1;
        const double* const sine = plan.sine.data() + half - 1;
        butterfly(real.data(), imaginary.data(), cosine, sine, half, size);
    }
    // Expand cos(pi/M*(t+1/2+M/2)*(k+1/2)), M=N/2, into input
    // modulation, an N-point positive FFT, and output modulation. No transpose.
    // Two contiguous regions replace a runtime remainder for every sample.
    const std::uint32_t offset = plan.block / 4;
    const std::uint32_t split = size - offset;
    for (std::uint32_t index = 0; index < split; ++index) {
        const std::uint32_t source = index + offset;
        time[index] = real[source] * plan.post_cosine[index] - imaginary[source] * plan.post_sine[index];
    }
    for (std::uint32_t index = split; index < size; ++index) {
        const std::uint32_t source = index - split;
        time[index] = real[source] * plan.post_cosine[index] - imaginary[source] * plan.post_sine[index];
    }
}
}
// Overlap rule: time, real and imaginary share no element with each other or
// with spectrum (asserted in debug and sanitizer builds); the decoder passes
// separate workspace vectors.
void inverse_mdct(const Transform& plan, const std::span<const double> spectrum, const std::span<double> time,
                  const std::span<double> real, const std::span<double> imaginary, const Butterfly butterfly) noexcept {
    detail::require_disjoint(time, spectrum);
    detail::require_disjoint(real, spectrum);
    detail::require_disjoint(imaginary, spectrum);
    detail::require_disjoint(time, real);
    detail::require_disjoint(time, imaginary);
    detail::require_disjoint(real, imaginary);
    inverse_mdct_parts(plan, spectrum.data(), spectrum.size(), time.data(), time.size(), real.data(), real.size(),
                       imaginary.data(), imaginary.size(), butterfly);
}
} // namespace detail
} // namespace stx_vorbis
