/*
 * Copyright 2016 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "src/core/SkColorData.h"
#include "src/core/SkSwizzlePriv.h"
#include "src/core/SkUtils.h"
#include "src/core/SkVx.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE1
    #include <immintrin.h>
#elif defined(SK_ARM_HAS_NEON)
    #include <arm_neon.h>
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    #include <lasxintrin.h>
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    #include <lsxintrin.h>
#elif defined(SK_CPU_WASM_SIMD128)
    #include <wasm_simd128.h>
#endif

// This file is included in multiple translation units with different #defines set enabling
// different instruction use for different CPU architectures.
//
// A pair of files controls what #defines are defined: SkOpts_SetTarget.h set the flags, and
// SkOpts_RestoreTarget.h restores them. SkOpts_SetTarget is controlled by setting the
// SK_OPTS_TARGET define before included it.
//
// SkOpts_SetTarget also sets the #define SK_OPTS_NS to the unique namespace for this code.
//
// stx_skia: each kernel has three forms (docs/ISA_PROFILES.md, "SIMD paths"). The intrinsics
// are the NEON, AVX2 and SSSE3 blocks, and the wasm SIMD128 block (SK_CPU_WASM_SIMD128, the
// wasm baseline). The autovectorized form (STX_SKIA_AUTOVEC, units SkSwizzler_opts_autovec*.cpp)
// defines no intrinsic level and includes no intrinsic header: it takes the portable code, and
// the STX_SKIA_AUTOVEC blocks where a plain loop does not vectorize. The wasm SIMD128 and
// autovectorized forms write the x86-64 baseline's bytes, as arm64 NEON does; the scalar
// reference profile rounds unpremultiplied halves up (pixel_round_as_RP).

#if defined(__clang__) || defined(__GNUC__)
#define SI __attribute__((always_inline)) static inline
#else
#define SI static inline
#endif

namespace SK_OPTS_NS {

#if defined(SK_USE_FAST_UNPREMUL_324099025)
constexpr bool kFastUnpremul = true;
#else
constexpr bool kFastUnpremul = false;
#endif

SI float reciprocal_alpha_times_255_portable(float a) {
    return a != 0 ? 255.0f / a : 0.0f;
}

SI float reciprocal_alpha_portable(float a) {
    return a != 0 ? 1.0f / a : 0.0f;
}

#if defined(SK_ARM_HAS_NEON)
// -- NEON -- Harden against timing attacks
// For neon, the portable versions create branchless code.
SI float reciprocal_alpha_times_255(float a) {
    return reciprocal_alpha_times_255_portable(a);
}

SI float reciprocal_alpha(float a) {
    return reciprocal_alpha_portable(a);
}
#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE1 && (defined(__clang__) || !defined(_MSC_VER))
// -- SSE -- Harden against timing attacks -- MSVC is not supported.
using F4 = __m128;

SK_NO_SANITIZE("float-divide-by-zero")
SI float reciprocal_alpha_times_255(float a) {
    SkASSERT(0 <= a && a <= 255);
    F4 vA{a, a, a, a};
    const F4 q = F4{255.0f} / vA;
    return _mm_and_ps(sk_bit_cast<__m128>(vA != F4{0.0f}), q)[0];
}

SK_NO_SANITIZE("float-divide-by-zero")
SI float reciprocal_alpha(float a) {
    SkASSERT(0 <= a && a <= 1);
    F4 vA{a, a, a, a};
    const F4 q = F4{1.0f} / vA;
    return _mm_and_ps(sk_bit_cast<__m128>(vA != F4{0.0f}), q)[0];
}
#elif defined(SK_CPU_WASM_SIMD128)
// -- wasm SIMD128 -- Harden against timing attacks, as SSE does: the quotient is masked by
// a != 0, not chosen by a branch. The bits are the portable form's.
SK_NO_SANITIZE("float-divide-by-zero")
SI float reciprocal_alpha_times_255(float a) {
    SkASSERT(0 <= a && a <= 255);
    const v128_t vA = wasm_f32x4_splat(a);
    const v128_t q = wasm_f32x4_div(wasm_f32x4_splat(255.0f), vA);
    const v128_t nonzero = wasm_f32x4_ne(vA, wasm_f32x4_splat(0.0f));
    const v128_t masked = wasm_v128_and(nonzero, q);
    const float reciprocal = wasm_f32x4_extract_lane(masked, 0);
    return reciprocal;
}

SK_NO_SANITIZE("float-divide-by-zero")
SI float reciprocal_alpha(float a) {
    SkASSERT(0 <= a && a <= 1);
    const v128_t vA = wasm_f32x4_splat(a);
    const v128_t q = wasm_f32x4_div(wasm_f32x4_splat(1.0f), vA);
    const v128_t nonzero = wasm_f32x4_ne(vA, wasm_f32x4_splat(0.0f));
    const v128_t masked = wasm_v128_and(nonzero, q);
    const float reciprocal = wasm_f32x4_extract_lane(masked, 0);
    return reciprocal;
}
#else
// -- Portable -- *Not* hardened against timing attacks
SI float reciprocal_alpha_times_255(float a) {
    return reciprocal_alpha_times_255_portable(a);
}

SI float reciprocal_alpha(float a) {
    return reciprocal_alpha_portable(a);
}
#endif

static void RGBA_to_rgbA_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t a = (src[i] >> 24) & 0xFF,
                b = (src[i] >> 16) & 0xFF,
                g = (src[i] >>  8) & 0xFF,
                r = (src[i] >>  0) & 0xFF;
        b = (b*a+127)/255;
        g = (g*a+127)/255;
        r = (r*a+127)/255;
        dst[i] = (uint32_t)a << 24
               | (uint32_t)b << 16
               | (uint32_t)g <<  8
               | (uint32_t)r <<  0;
    }
}

// RP uses the following rounding routines in store_8888. There are three different
// styles of rounding:
//   1) +0.5 and floor - used by scalar and ARMv7
//   2) round to even for sure - ARMv8
//   3) round to even maybe - intel. The rounding on intel depends on MXCSR which
//                            defaults to round to even.
//
// Note: that vrndns_f32 is the single float version of vcvtnq_u32_f32.
//
// stx_skia: wasm SIMD128 and the autovectorized form round half to even, as x86-64 and ARMv8
// do. n is in [0, 255] (unpremul_simulating_RP clamps it, and nothing it is computed from is
// negative or NaN), so every form's conversion to an integer is exact. The scalar reference
// profile keeps +0.5 and truncation (docs/ISA_PROFILES.md, "Vector approximations").

SI uint32_t pixel_round_as_RP(float n) {
#if defined(SK_ARM_HAS_NEON) && defined(SK_CPU_ARM64)
    return vrndns_f32(n);
#elif defined(SK_ARM_HAS_NEON) && !defined(SK_CPU_ARM64)
    float32x4_t vN{n + 0.5f};
    return vcvtq_u32_f32(vN)[0];
#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE2 && (defined(__clang__) || !defined(_MSC_VER))
    return _mm_cvtps_epi32(__m128{n})[0];
#elif defined(SK_CPU_WASM_SIMD128)
    const v128_t vN = wasm_f32x4_splat(n);
    const v128_t rounded = wasm_f32x4_nearest(vN);
    const v128_t integer = wasm_i32x4_trunc_sat_f32x4(rounded);
    const uint32_t result = (uint32_t)wasm_i32x4_extract_lane(integer, 0);
    return result;
#elif defined(STX_SKIA_AUTOVEC)
    // Adding and then subtracting 1.5 * 2^23 rounds to an integer under the default rounding
    // mode, half to even, exactly for |n| <= 2^22; two adds on every target, no library call.
    const float shifted = n + 0x1.8p23f;
    const float rounded = shifted - 0x1.8p23f;
    const uint32_t result = (uint32_t)(int32_t)rounded;
    return result;
#else
    return (uint32_t)(n + 0.5f);
#endif
}

// Doing the math for an original color b resulting in a premul color x,
//   x = ⌊(b * a + 127) / 255⌋,
//   x ≤ (b * a + 127) / 255 < x + 1,
//   255 * x ≤ b * a + 127 < 255 * (x + 1),
//   255 * x - 127 ≤ b * a < 255 * (x + 1) - 127,
//   255 * x - 127 ≤ b * a < 255 * x + 128,
//   (255 * x - 127) / a ≤ b < (255 * x + 128) / a.
// So, given a premul value x < a, the original color b can be in the above range.
// We can pick the middle of that range as
//   b = 255 * x / a
//   b = x * (255 / a)
SI uint32_t unpremul_quick(float reciprocalA, float c) {
    return (uint32_t)std::min(255.0f, (c * reciprocalA + 0.5f));
}

// Similar to unpremul but simulates Raster Pipeline by normalizing the pixel on the interval
// [0, 1] and uses round-to-even in most cases instead of round-up.
SI uint32_t unpremul_simulating_RP(float reciprocalA, float c) {
    const float normalizedC = c * (1.0f / 255.0f);
    const float answer = std::min(255.0f, normalizedC * reciprocalA * 255.0f);
    return pixel_round_as_RP(answer);
}

SI uint32_t rgbA_to_CCCA(float c00, float c08, float c16, float a) {
    if constexpr (kFastUnpremul) {
        const float reciprocalA = reciprocal_alpha_times_255(a);
        return (uint32_t) a << 24
               | unpremul_quick(reciprocalA, c16) << 16
               | unpremul_quick(reciprocalA, c08) <<  8
               | unpremul_quick(reciprocalA, c00) <<  0;
    } else {
        const float normalizedA = a * (1.0f / 255.0f);
        const float reciprocalA = reciprocal_alpha(normalizedA);
        return (uint32_t) a << 24
               | unpremul_simulating_RP(reciprocalA, c16) << 16
               | unpremul_simulating_RP(reciprocalA, c08) <<  8
               | unpremul_simulating_RP(reciprocalA, c00) <<  0;
    }
}

static void rgbA_to_RGBA_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        const uint32_t p = src[i];

        const float a = (p >> 24) & 0xFF,
                    b = (p >> 16) & 0xFF,
                    g = (p >>  8) & 0xFF,
                    r = (p >>  0) & 0xFF;

        dst[i] = rgbA_to_CCCA(r, g, b, a);
    }
}

static void rgbA_to_BGRA_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        const uint32_t p = src[i];

        const uint32_t a = (p >> 24) & 0xFF,
                       b = (p >> 16) & 0xFF,
                       g = (p >>  8) & 0xFF,
                       r = (p >>  0) & 0xFF;

        dst[i] = rgbA_to_CCCA(b, g, r, a);
    }
}

static void RGBA_to_bgrA_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t a = (src[i] >> 24) & 0xFF,
                b = (src[i] >> 16) & 0xFF,
                g = (src[i] >>  8) & 0xFF,
                r = (src[i] >>  0) & 0xFF;
        b = (b*a+127)/255;
        g = (g*a+127)/255;
        r = (r*a+127)/255;
        dst[i] = (uint32_t)a << 24
               | (uint32_t)r << 16
               | (uint32_t)g <<  8
               | (uint32_t)b <<  0;
    }
}

static void RGBA_to_BGRA_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t a = (src[i] >> 24) & 0xFF,
                b = (src[i] >> 16) & 0xFF,
                g = (src[i] >>  8) & 0xFF,
                r = (src[i] >>  0) & 0xFF;
        dst[i] = (uint32_t)a << 24
               | (uint32_t)r << 16
               | (uint32_t)g <<  8
               | (uint32_t)b <<  0;
    }
}

static void grayA_to_RGBA_portable(uint32_t dst[], const uint8_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t g = src[0],
                a = src[1];
        src += 2;
        dst[i] = (uint32_t)a << 24
               | (uint32_t)g << 16
               | (uint32_t)g <<  8
               | (uint32_t)g <<  0;
    }
}

static void grayA_to_rgbA_portable(uint32_t dst[], const uint8_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t g = src[0],
                a = src[1];
        src += 2;
        g = (g*a+127)/255;
        dst[i] = (uint32_t)a << 24
               | (uint32_t)g << 16
               | (uint32_t)g <<  8
               | (uint32_t)g <<  0;
    }
}

static void inverted_CMYK_to_RGB1_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t k = (src[i] >> 24) & 0xFF,
                y = (src[i] >> 16) & 0xFF,
                m = (src[i] >>  8) & 0xFF,
                c = (src[i] >>  0) & 0xFF;
        // See comments in SkSwizzler.cpp for details on the conversion formula.
        uint8_t b = (y*k+127)/255,
                g = (m*k+127)/255,
                r = (c*k+127)/255;
        dst[i] = (uint32_t)0xFF << 24
               | (uint32_t)   b << 16
               | (uint32_t)   g <<  8
               | (uint32_t)   r <<  0;
    }
}

static void inverted_CMYK_to_BGR1_portable(uint32_t* dst, const uint32_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t k = (src[i] >> 24) & 0xFF,
                y = (src[i] >> 16) & 0xFF,
                m = (src[i] >>  8) & 0xFF,
                c = (src[i] >>  0) & 0xFF;
        uint8_t b = (y*k+127)/255,
                g = (m*k+127)/255,
                r = (c*k+127)/255;
        dst[i] = (uint32_t)0xFF << 24
               | (uint32_t)   r << 16
               | (uint32_t)   g <<  8
               | (uint32_t)   b <<  0;
    }
}

#if defined(STX_SKIA_AUTOVEC)
// The compiler's portable vectors (GCC's and clang's vector_size) for the autovectorized blocks:
// sixteen bytes, eight bytes, and eight 16-bit lanes. Bytes move in and out through std::memcpy,
// so no alignment is needed.
using AutovecBytes = uint8_t __attribute__((vector_size(16)));
using AutovecHalfBytes = uint8_t __attribute__((vector_size(8)));
using AutovecWords = uint16_t __attribute__((vector_size(16)));

SI AutovecBytes opaque_bytes() {
    const AutovecBytes bytes = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    return bytes;
}

// 0xFF in the alpha byte (the fourth) of each of four pixels.
SI AutovecBytes alpha_mask_bytes() {
    const AutovecBytes bytes = {0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF};
    return bytes;
}

// (x+127)/255 for x <= 255*255 in 16-bit lanes. With t = x+128, (t + (t>>8)) >> 8 equals
// SSSE3's ((x+128)*257)>>16, and no lane exceeds 65407.
SI AutovecWords div255_round_words(AutovecWords products) {
    const AutovecWords t = products + 128;
    const AutovecWords high = t >> 8;
    const AutovecWords sum = t + high;
    const AutovecWords quotient = sum >> 8;
    return quotient;
}

// Each byte of colors scaled by the byte of multipliers in its place, (c*m+127)/255, in 16-bit
// lanes (sixteen products, eight to a vector).
SI AutovecBytes scale_bytes(AutovecBytes colors, AutovecBytes multipliers) {
    const AutovecHalfBytes colors_low = __builtin_shufflevector(colors, colors, 0, 1, 2, 3, 4, 5, 6, 7);
    const AutovecHalfBytes colors_high = __builtin_shufflevector(colors, colors, 8, 9, 10, 11, 12, 13, 14, 15);
    const AutovecHalfBytes multipliers_low = __builtin_shufflevector(multipliers, multipliers, 0, 1, 2, 3, 4, 5, 6, 7);
    const AutovecHalfBytes multipliers_high = __builtin_shufflevector(multipliers, multipliers, 8, 9, 10, 11, 12, 13, 14, 15);
    const AutovecWords color_words_low = __builtin_convertvector(colors_low, AutovecWords);
    const AutovecWords color_words_high = __builtin_convertvector(colors_high, AutovecWords);
    const AutovecWords multiplier_words_low = __builtin_convertvector(multipliers_low, AutovecWords);
    const AutovecWords multiplier_words_high = __builtin_convertvector(multipliers_high, AutovecWords);
    const AutovecWords products_low = color_words_low * multiplier_words_low;
    const AutovecWords products_high = color_words_high * multiplier_words_high;
    const AutovecWords scaled_low = div255_round_words(products_low);
    const AutovecWords scaled_high = div255_round_words(products_high);
    const AutovecHalfBytes bytes_low = __builtin_convertvector(scaled_low, AutovecHalfBytes);
    const AutovecHalfBytes bytes_high = __builtin_convertvector(scaled_high, AutovecHalfBytes);
    const AutovecBytes scaled = __builtin_shufflevector(bytes_low, bytes_high,
                                                        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    return scaled;
}

// Each pixel's fourth byte (alpha, or black) for its first three bytes, and 255 for the fourth.
SI AutovecBytes fourth_byte_multipliers(AutovecBytes pixels) {
    const AutovecBytes opaque = opaque_bytes();
    const AutovecBytes multipliers = __builtin_shufflevector(pixels, opaque,
                                                             3,3,3,16, 7,7,7,16, 11,11,11,16, 15,15,15,16);
    return multipliers;
}

// The premultiplying swizzlers' four-pixel blocks. The plain loops vectorize, but on wasm they
// divide by 255 lane by lane; here the division is adds and shifts. Alpha is scaled by 255,
// which keeps it. dst and src hold 4*blocks pixels and may be the same.
template <bool kSwapRB>
static void premul_blocks(uint32_t* dst, const uint32_t* src, int blocks) {
    for (int block = 0; block < blocks; block++) {
        AutovecBytes pixels{};
        std::memcpy(&pixels, src + 4*block, sizeof(pixels));
        AutovecBytes colors{};
        if constexpr (kSwapRB) {
            colors = __builtin_shufflevector(pixels, pixels, 2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);
        } else {
            colors = pixels;
        }
        const AutovecBytes multipliers = fourth_byte_multipliers(pixels);
        const AutovecBytes premultiplied = scale_bytes(colors, multipliers);
        std::memcpy(dst + 4*block, &premultiplied, sizeof(premultiplied));
    }
}

// The inverted CMYK swizzlers' four-pixel blocks, as premul_blocks: cyan, magenta and yellow
// scaled by black into red, green and blue (blue, green and red for BGR1), and 255 scaled by
// 255, which is 255, for alpha. dst and src hold 4*blocks pixels and may be the same.
template <bool kBGR1>
static void inverted_cmyk_blocks(uint32_t* dst, const uint32_t* src, int blocks) {
    const AutovecBytes opaque = opaque_bytes();
    for (int block = 0; block < blocks; block++) {
        AutovecBytes pixels{};
        std::memcpy(&pixels, src + 4*block, sizeof(pixels));
        AutovecBytes colors{};
        if constexpr (kBGR1) {
            colors = __builtin_shufflevector(pixels, opaque, 2,1,0,16, 6,5,4,16, 10,9,8,16, 14,13,12,16);
        } else {
            colors = __builtin_shufflevector(pixels, opaque, 0,1,2,16, 4,5,6,16, 8,9,10,16, 12,13,14,16);
        }
        const AutovecBytes multipliers = fourth_byte_multipliers(pixels);
        const AutovecBytes converted = scale_bytes(colors, multipliers);
        std::memcpy(dst + 4*block, &converted, sizeof(converted));
    }
}

// grayA_to_rgbA's eight-pixel blocks. The plain loop's stride-2 byte loads do not vectorize at
// the x86-64 baseline (the cost model refuses them); here the grays and alphas are separated
// by shuffles, widened, premultiplied and shuffled back. dst holds 8*blocks pixels and src
// 16*blocks bytes.
static void grayA_to_rgbA_blocks(uint32_t dst[], const uint8_t* src, int blocks) {
    for (int block = 0; block < blocks; block++) {
        const uint8_t* const block_src = src + 16*block;
        uint32_t* const block_dst = dst + 8*block;
        AutovecBytes ga{};
        std::memcpy(&ga, block_src, sizeof(ga));

        // Premultiply the eight grays in 16-bit lanes.
        const AutovecHalfBytes grays = __builtin_shufflevector(ga, ga, 0, 2, 4, 6, 8, 10, 12, 14);
        const AutovecHalfBytes alphas = __builtin_shufflevector(ga, ga, 1, 3, 5, 7, 9, 11, 13, 15);
        const AutovecWords gray_words = __builtin_convertvector(grays, AutovecWords);
        const AutovecWords alpha_words = __builtin_convertvector(alphas, AutovecWords);
        const AutovecWords products = gray_words * alpha_words;
        const AutovecWords scaled = div255_round_words(products);
        const AutovecHalfBytes premultiplied = __builtin_convertvector(scaled, AutovecHalfBytes);
        const AutovecBytes premultiplied_twice = __builtin_shufflevector(premultiplied, premultiplied,
                                                                         0, 1, 2, 3, 4, 5, 6, 7,
                                                                         0, 1, 2, 3, 4, 5, 6, 7);

        // Premultiplied gray into red, green and blue (bytes 0-7); alpha from the source
        // (bytes 17, 19, ... 31).
        const AutovecBytes ggga_low = __builtin_shufflevector(premultiplied_twice, ga,
                                                              0,0,0,17, 1,1,1,19, 2,2,2,21, 3,3,3,23);
        const AutovecBytes ggga_high = __builtin_shufflevector(premultiplied_twice, ga,
                                                               4,4,4,25, 5,5,5,27, 6,6,6,29, 7,7,7,31);

        std::memcpy(block_dst + 0, &ggga_low, sizeof(ggga_low));
        std::memcpy(block_dst + 4, &ggga_high, sizeof(ggga_high));
    }
}
#endif

#if defined(SK_ARM_HAS_NEON)
// -- NEON -----------------------------------------------------------------------------------------
// Rounded divide by 255, (x + 127) / 255
SI uint8x8_t div255_round(uint16x8_t x) {
    // result = (x + 127) / 255
    // result = (x + 127) / 256 + error1
    //
    // error1 = (x + 127) / (255 * 256)
    // error1 = (x + 127) / (256 * 256) + error2
    //
    // error2 = (x + 127) / (255 * 256 * 256)
    //
    // The maximum value of error2 is too small to matter.  Thus:
    // result = (x + 127) / 256 + (x + 127) / (256 * 256)
    // result = ((x + 127) / 256 + x + 127) / 256
    // result = ((x + 127) >> 8 + x + 127) >> 8
    //
    // Use >>> to represent "rounded right shift" which, conveniently,
    // NEON supports in one instruction.
    // result = ((x >>> 8) + x) >>> 8
    //
    // Note that the second right shift is actually performed as an
    // "add, round, and narrow back to 8-bits" instruction.
    return vraddhn_u16(x, vrshrq_n_u16(x, 8));
}

// Scale a byte by another, (x * y + 127) / 255
SI uint8x8_t scale(uint8x8_t x, uint8x8_t y) {
    return div255_round(vmull_u8(x, y));
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        // Load 8 pixels.
        uint8x8x4_t rgba = vld4_u8((const uint8_t*) src);

        uint8x8_t a = rgba.val[3],
                  b = rgba.val[2],
                  g = rgba.val[1],
                  r = rgba.val[0];

        // Premultiply.
        b = scale(b, a);
        g = scale(g, a);
        r = scale(r, a);

        // Store 8 premultiplied pixels.
        if (kSwapRB) {
            rgba.val[2] = r;
            rgba.val[1] = g;
            rgba.val[0] = b;
        } else {
            rgba.val[2] = b;
            rgba.val[1] = g;
            rgba.val[0] = r;
        }
        vst4_u8((uint8_t*) dst, rgba);
        src += 8;
        dst += 8;
        count -= 8;
    }

    // Call portable code to finish up the tail of [0,8) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    using std::swap;
    while (count >= 16) {
        // Load 16 pixels.
        uint8x16x4_t rgba = vld4q_u8((const uint8_t*) src);

        // Swap r and b.
        swap(rgba.val[0], rgba.val[2]);

        // Store 16 pixels.
        vst4q_u8((uint8_t*) dst, rgba);
        src += 16;
        dst += 16;
        count -= 16;
    }

    if (count >= 8) {
        // Load 8 pixels.
        uint8x8x4_t rgba = vld4_u8((const uint8_t*) src);

        // Swap r and b.
        swap(rgba.val[0], rgba.val[2]);

        // Store 8 pixels.
        vst4_u8((uint8_t*) dst, rgba);
        src += 8;
        dst += 8;
        count -= 8;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

static void expand_grayA(bool kPremul, uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 16) {
        // Load 16 pixels.
        uint8x16x2_t ga = vld2q_u8(src);

        // Premultiply if requested.
        if (kPremul) {
            ga.val[0] = vcombine_u8(
                    scale(vget_low_u8(ga.val[0]),  vget_low_u8(ga.val[1])),
                    scale(vget_high_u8(ga.val[0]), vget_high_u8(ga.val[1])));
        }

        // Set each of the color channels.
        uint8x16x4_t rgba;
        rgba.val[0] = ga.val[0];
        rgba.val[1] = ga.val[0];
        rgba.val[2] = ga.val[0];
        rgba.val[3] = ga.val[1];

        // Store 16 pixels.
        vst4q_u8((uint8_t*) dst, rgba);
        src += 16*2;
        dst += 16;
        count -= 16;
    }

    if (count >= 8) {
        // Load 8 pixels.
        uint8x8x2_t ga = vld2_u8(src);

        // Premultiply if requested.
        if (kPremul) {
            ga.val[0] = scale(ga.val[0], ga.val[1]);
        }

        // Set each of the color channels.
        uint8x8x4_t rgba;
        rgba.val[0] = ga.val[0];
        rgba.val[1] = ga.val[0];
        rgba.val[2] = ga.val[0];
        rgba.val[3] = ga.val[1];

        // Store 8 pixels.
        vst4_u8((uint8_t*) dst, rgba);
        src += 8*2;
        dst += 8;
        count -= 8;
    }

    decltype(&grayA_to_rgbA_portable) proc = kPremul ? grayA_to_rgbA_portable : grayA_to_RGBA_portable;
    proc(dst, src, count);
}

void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    expand_grayA(false, dst, src, count);
}

void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    expand_grayA(true, dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        // Load 8 cmyk pixels.
        uint8x8x4_t pixels = vld4_u8((const uint8_t*) src);

        uint8x8_t k = pixels.val[3],
                  y = pixels.val[2],
                  m = pixels.val[1],
                  c = pixels.val[0];

        // Scale to r, g, b.
        uint8x8_t b = scale(y, k);
        uint8x8_t g = scale(m, k);
        uint8x8_t r = scale(c, k);

        // Store 8 rgba pixels.
        if (kBGR1 == format) {
            pixels.val[3] = vdup_n_u8(0xFF);
            pixels.val[2] = r;
            pixels.val[1] = g;
            pixels.val[0] = b;
        } else {
            pixels.val[3] = vdup_n_u8(0xFF);
            pixels.val[2] = b;
            pixels.val[1] = g;
            pixels.val[0] = r;
        }
        vst4_u8((uint8_t*) dst, pixels);
        src += 8;
        dst += 8;
        count -= 8;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

// Rounds to the nearest integer, as RP does.
SI uint32x4_t round_neon(float32x4_t v) {
    #if defined(SK_CPU_ARM64)
        return vcvtnq_u32_f32(v);
    #else
        return vcvtq_u32_f32(v + 0.5f);
    #endif
}

SI float32x4_t to_normalized_neon(uint16x4_t v) {
    static constexpr float kN = 1.0f / 255.0f;
    return vcvtq_f32_u32(vmovl_u16(v)) * kN;
}

SI uint16x4_t unpremul_half_neon(float32x4_t invA, uint16x4_t v) {
    const float32x4_t normalizedV = to_normalized_neon(v);
    const float32x4_t divided = invA * normalizedV;
    const float32x4_t denormalized = divided * 255.0f;
    const uint32x4_t rounded = round_neon(denormalized);
    return vqmovn_u32(rounded);
}

// 1/a, or 0 where a is 0.
SI float32x4_t reciprocal_neon(float32x4_t a) {
    uint32x4_t mask = sk_bit_cast<uint32x4_t>(a != float32x4_t{0, 0, 0, 0});
    const float32x4_t recip = 1.0f / a;
    return sk_bit_cast<float32x4_t>(mask & sk_bit_cast<uint32x4_t>(recip));
}

SI uint8x8_t unpremul_neon(uint8x8_t v, float32x4_t invALow, float32x4_t invAHigh) {
    const uint16x8_t to16 = vmovl_u8(v);

    const uint16x4_t low = unpremul_half_neon(invALow, vget_low_u16(to16));
    const uint16x4_t high = unpremul_half_neon(invAHigh, vget_high_u16(to16));

    const uint16x8_t combined = vcombine_u16(low, high);
    return vqmovn_u16(combined);
}

template <bool swapRB>
static void common_rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {

    // Only use the SIMD code if simulating RP, otherwise the quick code auto-vectorizes will
    // enough on ARM to not need a SIMD implementation.
    if constexpr (!kFastUnpremul) {
        while (count >= 8) {
            const uint8x8x4_t in = vld4_u8((const uint8_t*)src);

            const uint8x8_t a = in.val[3];
            const uint16x8_t intA = vmovl_u8(a);
            const float32x4_t invALow = reciprocal_neon(to_normalized_neon(vget_low_u16(intA)));
            const float32x4_t invAHigh = reciprocal_neon(to_normalized_neon(vget_high_u16(intA)));

            const uint8x8_t b = unpremul_neon(in.val[2], invALow, invAHigh);
            const uint8x8_t g = unpremul_neon(in.val[1], invALow, invAHigh);
            const uint8x8_t r = unpremul_neon(in.val[0], invALow, invAHigh);

            if constexpr (swapRB) {
                const uint8x8x4_t out{b, g, r, a};
                vst4_u8((uint8_t*)dst, out);
            } else {
                const uint8x8x4_t out{r, g, b, a};
                vst4_u8((uint8_t*)dst, out);
            }

            src += 8;
            dst += 8;
            count -= 8;
        }
    }

    // Handle the tail. Count will be < 8.
    if constexpr (swapRB) {
        rgbA_to_BGRA_portable(dst, src, count);
    } else {
        rgbA_to_RGBA_portable(dst, src, count);
    }
}

void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    common_rgbA_to_RGBA</*swapRB=*/false>(dst, src, count);
}

void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    common_rgbA_to_RGBA</*swapRB=*/true>(dst, src, count);
}

#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_AVX2
// -- AVX2 -----------------------------------------------------------------------------------------

// Scale a byte by another.
// Inputs are stored in 16-bit lanes, but are not larger than 8-bits.
static __m256i scale(__m256i x, __m256i y) {
    const __m256i _128 = _mm256_set1_epi16(128);
    const __m256i _257 = _mm256_set1_epi16(257);

    // (x+127)/255 == ((x+128)*257)>>16 for 0 <= x <= 255*255.
    return _mm256_mulhi_epu16(_mm256_add_epi16(_mm256_mullo_epi16(x, y), _128), _257);
}

static void premul8(bool kSwapRB, __m256i* lo, __m256i* hi) {
    const __m256i zeros = _mm256_setzero_si256();
    __m256i planar;
    if (kSwapRB) {
        planar = _mm256_setr_epi8(2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15,
                                  2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15);
    } else {
        planar = _mm256_setr_epi8(0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15,
                                  0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = _mm256_shuffle_epi8(*lo, planar);             // rrrrgggg bbbbaaaa rrrrgggg bbbbaaaa
    *hi = _mm256_shuffle_epi8(*hi, planar);             // RRRRGGGG BBBBAAAA RRRRGGGG BBBBAAAA
    __m256i rg = _mm256_unpacklo_epi32(*lo, *hi),       // rrrrRRRR ggggGGGG rrrrRRRR ggggGGGG
            ba = _mm256_unpackhi_epi32(*lo, *hi);       // bbbbBBBB aaaaAAAA bbbbBBBB aaaaAAAA

    // Unpack to 16-bit planar.
    __m256i r = _mm256_unpacklo_epi8(rg, zeros),        // r_r_r_r_ R_R_R_R_ r_r_r_r_ R_R_R_R_
            g = _mm256_unpackhi_epi8(rg, zeros),        // g_g_g_g_ G_G_G_G_ g_g_g_g_ G_G_G_G_
            b = _mm256_unpacklo_epi8(ba, zeros),        // b_b_b_b_ B_B_B_B_ b_b_b_b_ B_B_B_B_
            a = _mm256_unpackhi_epi8(ba, zeros);        // a_a_a_a_ A_A_A_A_ a_a_a_a_ A_A_A_A_

    // Premultiply!
    r = scale(r, a);
    g = scale(g, a);
    b = scale(b, a);

    // Repack into interlaced pixels.
    rg = _mm256_or_si256(r, _mm256_slli_epi16(g, 8));   // rgrgrgrg RGRGRGRG rgrgrgrg RGRGRGRG
    ba = _mm256_or_si256(b, _mm256_slli_epi16(a, 8));   // babababa BABABABA babababa BABABABA
    *lo = _mm256_unpacklo_epi16(rg, ba);                // rgbargba rgbargba rgbargba rgbargba
    *hi = _mm256_unpackhi_epi16(rg, ba);                // RGBARGBA RGBARGBA RGBARGBA RGBARGBA
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 16) {
        __m256i lo = _mm256_loadu_si256((const __m256i*) (src + 0)),
                hi = _mm256_loadu_si256((const __m256i*) (src + 8));

        premul8(kSwapRB, &lo, &hi);

        _mm256_storeu_si256((__m256i*) (dst + 0), lo);
        _mm256_storeu_si256((__m256i*) (dst + 8), hi);

        src += 16;
        dst += 16;
        count -= 16;
    }

    if (count >= 8) {
        __m256i lo = _mm256_loadu_si256((const __m256i*) src),
                hi = _mm256_setzero_si256();

        premul8(kSwapRB, &lo, &hi);

        _mm256_storeu_si256((__m256i*) dst, lo);

        src += 8;
        dst += 8;
        count -= 8;
    }

    // Call portable code to finish up the tail of [0,8) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    const __m256i swapRB = _mm256_setr_epi8(2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15,
                                            2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);

    while (count >= 8) {
        __m256i rgba = _mm256_loadu_si256((const __m256i*) src);
        __m256i bgra = _mm256_shuffle_epi8(rgba, swapRB);
        _mm256_storeu_si256((__m256i*) dst, bgra);

        src += 8;
        dst += 8;
        count -= 8;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 16) {
        __m256i ga = _mm256_loadu_si256((const __m256i*) src);

        __m256i gg = _mm256_or_si256(_mm256_and_si256(ga, _mm256_set1_epi16(0x00FF)),
                                     _mm256_slli_epi16(ga, 8));

        __m256i ggga_lo = _mm256_unpacklo_epi16(gg, ga);
        __m256i ggga_hi = _mm256_unpackhi_epi16(gg, ga);

        // Shuffle for pixel reorder
        // Note. 'p' stands for 'ggga'
        // Before shuffle:
        // ggga_lo = p0 p1 p2 p3 | p8  p9  p10 p11
        // ggga_hi = p4 p5 p6 p7 | p12 p13 p14 p15
        //
        // After shuffle:
        // ggga_lo_shuffle = p0 p1 p2  p3  | p4  p5  p6  p7
        // ggga_hi_shuffle = p8 p9 p10 p11 | p12 p13 p14 p15
        __m256i ggga_lo_shuffle = _mm256_permute2x128_si256(ggga_lo, ggga_hi, 0x20),
                ggga_hi_shuffle = _mm256_permute2x128_si256(ggga_lo, ggga_hi, 0x31);

        _mm256_storeu_si256((__m256i*) (dst +  0), ggga_lo_shuffle);
        _mm256_storeu_si256((__m256i*) (dst +  8), ggga_hi_shuffle);

        src += 16*2;
        dst += 16;
        count -= 16;
    }

    grayA_to_RGBA_portable(dst, src, count);
}

void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 16) {
        __m256i grayA = _mm256_loadu_si256((const __m256i*) src);

        __m256i g0 = _mm256_and_si256(grayA, _mm256_set1_epi16(0x00FF));
        __m256i a0 = _mm256_srli_epi16(grayA, 8);

        // Premultiply
        g0 = scale(g0, a0);

        __m256i gg = _mm256_or_si256(g0, _mm256_slli_epi16(g0, 8));
        __m256i ga = _mm256_or_si256(g0, _mm256_slli_epi16(a0, 8));

        __m256i ggga_lo = _mm256_unpacklo_epi16(gg, ga);
        __m256i ggga_hi = _mm256_unpackhi_epi16(gg, ga);

        // Shuffle for pixel reorder, similar as grayA_to_RGBA
        __m256i ggga_lo_shuffle = _mm256_permute2x128_si256(ggga_lo, ggga_hi, 0x20),
                ggga_hi_shuffle = _mm256_permute2x128_si256(ggga_lo, ggga_hi, 0x31);

        _mm256_storeu_si256((__m256i*) (dst +  0), ggga_lo_shuffle);
        _mm256_storeu_si256((__m256i*) (dst +  8), ggga_hi_shuffle);

        src += 16*2;
        dst += 16;
        count -= 16;
    }

    grayA_to_rgbA_portable(dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void convert8(Format format, __m256i* lo, __m256i* hi) {
    const __m256i zeros = _mm256_setzero_si256();
    __m256i planar;
    if (kBGR1 == format) {
        planar = _mm256_setr_epi8(2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15,
                                  2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15);
    } else {
        planar = _mm256_setr_epi8(0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15,
                                  0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = _mm256_shuffle_epi8(*lo, planar);            // ccccmmmm yyyykkkk ccccmmmm yyyykkkk
    *hi = _mm256_shuffle_epi8(*hi, planar);            // CCCCMMMM YYYYKKKK CCCCMMMM YYYYKKKK
    __m256i cm = _mm256_unpacklo_epi32(*lo, *hi),      // ccccCCCC mmmmMMMM ccccCCCC mmmmMMMM
            yk = _mm256_unpackhi_epi32(*lo, *hi);      // yyyyYYYY kkkkKKKK yyyyYYYY kkkkKKKK

    // Unpack to 16-bit planar.
    __m256i c = _mm256_unpacklo_epi8(cm, zeros),       // c_c_c_c_ C_C_C_C_ c_c_c_c_ C_C_C_C_
            m = _mm256_unpackhi_epi8(cm, zeros),       // m_m_m_m_ M_M_M_M_ m_m_m_m_ M_M_M_M_
            y = _mm256_unpacklo_epi8(yk, zeros),       // y_y_y_y_ Y_Y_Y_Y_ y_y_y_y_ Y_Y_Y_Y_
            k = _mm256_unpackhi_epi8(yk, zeros);       // k_k_k_k_ K_K_K_K_ k_k_k_k_ K_K_K_K_

    // Scale to r, g, b.
    __m256i r = scale(c, k),
            g = scale(m, k),
            b = scale(y, k);

    // Repack into interlaced pixels:
    //     rg = rgrgrgrg RGRGRGRG rgrgrgrg RGRGRGRG
    //     ba = b1b1b1b1 B1B1B1B1 b1b1b1b1 B1B1B1B1
    __m256i rg = _mm256_or_si256(r, _mm256_slli_epi16(g, 8)),
            ba = _mm256_or_si256(b, _mm256_set1_epi16((uint16_t) 0xFF00));
    *lo = _mm256_unpacklo_epi16(rg, ba);               // rgb1rgb1 rgb1rgb1 rgb1rgb1 rgb1rgb1
    *hi = _mm256_unpackhi_epi16(rg, ba);               // RGB1RGB1 RGB1RGB1 RGB1RGB1 RGB1RGB1
}

static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 16) {
        __m256i lo = _mm256_loadu_si256((const __m256i*) (src + 0)),
                hi = _mm256_loadu_si256((const __m256i*) (src + 8));

        convert8(format, &lo, &hi);

        _mm256_storeu_si256((__m256i*) (dst + 0), lo);
        _mm256_storeu_si256((__m256i*) (dst + 8), hi);

        src += 16;
        dst += 16;
        count -= 16;
    }

    if (count >= 8) {
        __m256i lo = _mm256_loadu_si256((const __m256i*) src),
                hi = _mm256_setzero_si256();

        convert8(format, &lo, &hi);

        _mm256_storeu_si256((__m256i*) dst, lo);

        src += 8;
        dst += 8;
        count -= 8;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_RGBA_portable(dst, src, count);
}

void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_BGRA_portable(dst, src, count);
}

#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSSE3
// -- SSSE3 ----------------------------------------------------------------------------------------

// Scale a byte by another.
// Inputs are stored in 16-bit lanes, but are not larger than 8-bits.
static __m128i scale(__m128i x, __m128i y) {
    const __m128i _128 = _mm_set1_epi16(128);
    const __m128i _257 = _mm_set1_epi16(257);

    // (x+127)/255 == ((x+128)*257)>>16 for 0 <= x <= 255*255.
    return _mm_mulhi_epu16(_mm_add_epi16(_mm_mullo_epi16(x, y), _128), _257);
}

static void premul8(bool kSwapRB, __m128i* lo, __m128i* hi) {
    const __m128i zeros = _mm_setzero_si128();
    __m128i planar;
    if (kSwapRB) {
        planar = _mm_setr_epi8(2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15);
    } else {
        planar = _mm_setr_epi8(0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = _mm_shuffle_epi8(*lo, planar);                      // rrrrgggg bbbbaaaa
    *hi = _mm_shuffle_epi8(*hi, planar);                      // RRRRGGGG BBBBAAAA
    __m128i rg = _mm_unpacklo_epi32(*lo, *hi),                // rrrrRRRR ggggGGGG
            ba = _mm_unpackhi_epi32(*lo, *hi);                // bbbbBBBB aaaaAAAA

    // Unpack to 16-bit planar.
    __m128i r = _mm_unpacklo_epi8(rg, zeros),                 // r_r_r_r_ R_R_R_R_
            g = _mm_unpackhi_epi8(rg, zeros),                 // g_g_g_g_ G_G_G_G_
            b = _mm_unpacklo_epi8(ba, zeros),                 // b_b_b_b_ B_B_B_B_
            a = _mm_unpackhi_epi8(ba, zeros);                 // a_a_a_a_ A_A_A_A_

    // Premultiply!
    r = scale(r, a);
    g = scale(g, a);
    b = scale(b, a);

    // Repack into interlaced pixels.
    rg = _mm_or_si128(r, _mm_slli_epi16(g, 8));               // rgrgrgrg RGRGRGRG
    ba = _mm_or_si128(b, _mm_slli_epi16(a, 8));               // babababa BABABABA
    *lo = _mm_unpacklo_epi16(rg, ba);                         // rgbargba rgbargba
    *hi = _mm_unpackhi_epi16(rg, ba);                         // RGBARGBA RGBARGBA
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        __m128i lo = _mm_loadu_si128((const __m128i*) (src + 0)),
                hi = _mm_loadu_si128((const __m128i*) (src + 4));

        premul8(kSwapRB, &lo, &hi);

        _mm_storeu_si128((__m128i*) (dst + 0), lo);
        _mm_storeu_si128((__m128i*) (dst + 4), hi);

        src += 8;
        dst += 8;
        count -= 8;
    }

    if (count >= 4) {
        __m128i lo = _mm_loadu_si128((const __m128i*) src),
                hi = _mm_setzero_si128();

        premul8(kSwapRB, &lo, &hi);

        _mm_storeu_si128((__m128i*) dst, lo);

        src += 4;
        dst += 4;
        count -= 4;
    }

    // Call portable code to finish up the tail of [0,4) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    const __m128i swapRB = _mm_setr_epi8(2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);

    while (count >= 4) {
        __m128i rgba = _mm_loadu_si128((const __m128i*) src);
        __m128i bgra = _mm_shuffle_epi8(rgba, swapRB);
        _mm_storeu_si128((__m128i*) dst, bgra);

        src += 4;
        dst += 4;
        count -= 4;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 8) {
        __m128i ga = _mm_loadu_si128((const __m128i*) src);

        __m128i gg = _mm_or_si128(_mm_and_si128(ga, _mm_set1_epi16(0x00FF)),
                                  _mm_slli_epi16(ga, 8));

        __m128i ggga_lo = _mm_unpacklo_epi16(gg, ga);
        __m128i ggga_hi = _mm_unpackhi_epi16(gg, ga);

        _mm_storeu_si128((__m128i*) (dst +  0), ggga_lo);
        _mm_storeu_si128((__m128i*) (dst +  4), ggga_hi);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_RGBA_portable(dst, src, count);
}

void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 8) {
        __m128i grayA = _mm_loadu_si128((const __m128i*) src);

        __m128i g0 = _mm_and_si128(grayA, _mm_set1_epi16(0x00FF));
        __m128i a0 = _mm_srli_epi16(grayA, 8);

        // Premultiply
        g0 = scale(g0, a0);

        __m128i gg = _mm_or_si128(g0, _mm_slli_epi16(g0, 8));
        __m128i ga = _mm_or_si128(g0, _mm_slli_epi16(a0, 8));


        __m128i ggga_lo = _mm_unpacklo_epi16(gg, ga);
        __m128i ggga_hi = _mm_unpackhi_epi16(gg, ga);

        _mm_storeu_si128((__m128i*) (dst +  0), ggga_lo);
        _mm_storeu_si128((__m128i*) (dst +  4), ggga_hi);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_rgbA_portable(dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void convert8(Format format, __m128i* lo, __m128i* hi) {
    const __m128i zeros = _mm_setzero_si128();
    __m128i planar;
    if (kBGR1 == format) {
        planar = _mm_setr_epi8(2,6,10,14, 1,5,9,13, 0,4,8,12, 3,7,11,15);
    } else {
        planar = _mm_setr_epi8(0,4,8,12, 1,5,9,13, 2,6,10,14, 3,7,11,15);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = _mm_shuffle_epi8(*lo, planar);                                 // ccccmmmm yyyykkkk
    *hi = _mm_shuffle_epi8(*hi, planar);                                 // CCCCMMMM YYYYKKKK
    __m128i cm = _mm_unpacklo_epi32(*lo, *hi),                           // ccccCCCC mmmmMMMM
            yk = _mm_unpackhi_epi32(*lo, *hi);                           // yyyyYYYY kkkkKKKK

    // Unpack to 16-bit planar.
    __m128i c = _mm_unpacklo_epi8(cm, zeros),                            // c_c_c_c_ C_C_C_C_
            m = _mm_unpackhi_epi8(cm, zeros),                            // m_m_m_m_ M_M_M_M_
            y = _mm_unpacklo_epi8(yk, zeros),                            // y_y_y_y_ Y_Y_Y_Y_
            k = _mm_unpackhi_epi8(yk, zeros);                            // k_k_k_k_ K_K_K_K_

    // Scale to r, g, b.
    __m128i r = scale(c, k),
            g = scale(m, k),
            b = scale(y, k);

    // Repack into interlaced pixels.
    __m128i rg = _mm_or_si128(r, _mm_slli_epi16(g, 8)),                  // rgrgrgrg RGRGRGRG
            ba = _mm_or_si128(b, _mm_set1_epi16((uint16_t) 0xFF00));     // b1b1b1b1 B1B1B1B1
    *lo = _mm_unpacklo_epi16(rg, ba);                                    // rgbargba rgbargba
    *hi = _mm_unpackhi_epi16(rg, ba);                                    // RGB1RGB1 RGB1RGB1
}

static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        __m128i lo = _mm_loadu_si128((const __m128i*) (src + 0)),
                hi = _mm_loadu_si128((const __m128i*) (src + 4));

        convert8(format, &lo, &hi);

        _mm_storeu_si128((__m128i*) (dst + 0), lo);
        _mm_storeu_si128((__m128i*) (dst + 4), hi);

        src += 8;
        dst += 8;
        count -= 8;
    }

    if (count >= 4) {
        __m128i lo = _mm_loadu_si128((const __m128i*) src),
                hi = _mm_setzero_si128();

        convert8(format, &lo, &hi);

        _mm_storeu_si128((__m128i*) dst, lo);

        src += 4;
        dst += 4;
        count -= 4;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_RGBA_portable(dst, src, count);
}

void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_BGRA_portable(dst, src, count);
}

#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
// -- LASX ----------------------------------------------------------------------------------------

// Scale a byte by another.
// Inputs are stored in 16-bit lanes, but are not larger than 8-bits.
// (x+127)/255 == ((x+128)*257)>>16
SI __m256i scale(__m256i x, __m256i y) {
    const __m256i _128 = __lasx_xvreplgr2vr_h(128);
    const __m256i _257 = __lasx_xvreplgr2vr_h(257);

    // (x+127)/255 == ((x+128)*257)>>16
    return __lasx_xvmuh_hu(__lasx_xvadd_h(__lasx_xvmul_h(x, y), _128), _257);
}

static void premul8(bool kSwapRB, __m256i* lo, __m256i* hi) {
    const __m256i zeros = __lasx_xvldi(0);
    __m256i planar = __lasx_xvldi(0);
    if (kSwapRB) {
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010e0a0602 ,0);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030c080400 ,1);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010e0a0602 ,2);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030c080400 ,3);
    } else {
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010c080400 ,0);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030e0a0602 ,1);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010c080400 ,2);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030e0a0602 ,3);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = __lasx_xvshuf_b(zeros, *lo, planar);      // rrrrgggg bbbbaaaa rrrrgggg bbbbaaaa
    *hi = __lasx_xvshuf_b(zeros, *hi, planar);      // RRRRGGGG BBBBAAAA RRRRGGGG BBBBAAAA
    __m256i rg = __lasx_xvilvl_w(*hi, *lo),         // rrrrRRRR ggggGGGG rrrrRRRR ggggGGGG
            ba = __lasx_xvilvh_w(*hi, *lo);         // bbbbBBBB aaaaAAAA bbbbBBBB aaaaAAAA

    // Unpack to 16-bit planar.
    __m256i r = __lasx_xvilvl_b(zeros, rg),         // r_r_r_r_ R_R_R_R_ r_r_r_r_ R_R_R_R_
            g = __lasx_xvilvh_b(zeros, rg),         // g_g_g_g_ G_G_G_G_ g_g_g_g_ G_G_G_G_
            b = __lasx_xvilvl_b(zeros, ba),         // b_b_b_b_ B_B_B_B_ b_b_b_b_ B_B_B_B_
            a = __lasx_xvilvh_b(zeros, ba);         // a_a_a_a_ A_A_A_A_ a_a_a_a_ A_A_A_A_

    // Premultiply!
    r = scale(r, a);
    g = scale(g, a);
    b = scale(b, a);

    // Repack into interlaced pixels.
    rg = __lasx_xvor_v(r, __lasx_xvslli_h(g, 8));   // rgrgrgrg RGRGRGRG rgrgrgrg RGRGRGRG
    ba = __lasx_xvor_v(b, __lasx_xvslli_h(a, 8));   // babababa BABABABA babababa BABABABA
    *lo = __lasx_xvilvl_h(ba, rg);                  // rgbargba rgbargba rgbargba rgbargba
    *hi = __lasx_xvilvh_h(ba, rg);                  // RGBARGBA RGBARGBA RGBARGBA RGBARGBA
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 16) {
        __m256i lo = __lasx_xvld(src, 0),
                hi = __lasx_xvld(src, 32);

        premul8(kSwapRB, &lo, &hi);

        __lasx_xvst(lo, dst, 0);
        __lasx_xvst(hi, dst, 32);

        src += 16;
        dst += 16;
        count -= 16;
    }

    if (count >= 8) {
        __m256i lo = __lasx_xvld(src, 0),
                hi = __lasx_xvldi(0);

        premul8(kSwapRB, &lo, &hi);

        __lasx_xvst(lo, dst, 0);

        src += 8;
        dst += 8;
        count -= 8;
    }

    // Call portable code to finish up the tail of [0,4) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

/*not static*/ inline void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

/*not static*/ inline void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

/*not static*/ inline void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        __m256i rgba = __lasx_xvld(src, 0);
        __m256i bgra = __lasx_xvshuf4i_b(rgba, 0xC6);
        __lasx_xvst(bgra, dst, 0);

        src += 8;
        dst += 8;
        count -= 8;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

/*not static*/ inline void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 16) {
        __m256i ga = __lasx_xvld(src, 0);

        __m256i gg = __lasx_xvor_v(__lasx_xvand_v(ga, __lasx_xvreplgr2vr_h(0x00FF)),
                                   __lasx_xvslli_h(ga, 8));

        __m256i ggga_lo = __lasx_xvilvl_h(ga, gg);
        __m256i ggga_hi = __lasx_xvilvh_h(ga, gg);

        __lasx_xvst(__lasx_xvpermi_q(ggga_lo, ggga_hi, 0x02), dst, 0);
        __lasx_xvst(__lasx_xvpermi_q(ggga_lo, ggga_hi, 0x13), dst, 32);

        src += 16*2;
        dst += 16;
        count -= 16;
    }

    grayA_to_RGBA_portable(dst, src, count);
}

/*not static*/ inline void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 16) {
        __m256i grayA = __lasx_xvld(src, 0);

        __m256i val = __lasx_xvreplgr2vr_h(0x00FF);

        __m256i g0 = __lasx_xvand_v(grayA, val);
        __m256i a0 = __lasx_xvsrli_h(grayA, 8);

        // Premultiply
        g0 = scale(g0, a0);

        __m256i gg = __lasx_xvor_v(g0, __lasx_xvslli_h(g0, 8));
        __m256i ga = __lasx_xvor_v(g0, __lasx_xvslli_h(a0, 8));

        __m256i ggga_lo = __lasx_xvilvl_h(ga, gg);
        __m256i ggga_hi = __lasx_xvilvh_h(ga, gg);

        val = __lasx_xvpermi_q(ggga_lo, ggga_hi, 0x02);
        __lasx_xvst(val, dst, 0);

        val = __lasx_xvpermi_q(ggga_lo, ggga_hi, 0x13);
        __lasx_xvst(val, dst, 32);

        src += 16*2;
        dst += 16;
        count -= 16;
    }

    grayA_to_rgbA_portable(dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void convert8(Format format, __m256i *lo, __m256i* hi) {
    const __m256i zeros = __lasx_xvldi(0);
    __m256i planar = __lasx_xvldi(0);
    if (kBGR1 == format) {
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010e0a0602 ,0);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030c080400 ,1);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010e0a0602 ,2);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030c080400 ,3);
    } else {
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010c080400 ,0);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030e0a0602 ,1);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0d0905010c080400 ,2);
        planar = __lasx_xvinsgr2vr_d(planar, 0x0f0b07030e0a0602 ,3);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = __lasx_xvshuf_b(zeros, *lo, planar);   // ccccmmmm yyyykkkk ccccmmmm yyyykkkk
    *hi = __lasx_xvshuf_b(zeros, *hi, planar);   // CCCCMMMM YYYYKKKK CCCCMMMM YYYYKKKK
    __m256i cm = __lasx_xvilvl_w(*hi, *lo),      // ccccCCCC mmmmMMMM ccccCCCC mmmmMMMM
            yk = __lasx_xvilvh_w(*hi, *lo);      // yyyyYYYY kkkkKKKK yyyyYYYY kkkkKKKK

    // Unpack to 16-bit planar.
    __m256i c = __lasx_xvilvl_b(zeros, cm),      // c_c_c_c_ C_C_C_C_ c_c_c_c_ C_C_C_C_
            m = __lasx_xvilvh_b(zeros, cm),      // m_m_m_m_ M_M_M_M_ m_m_m_m_ M_M_M_M_
            y = __lasx_xvilvl_b(zeros, yk),      // y_y_y_y_ Y_Y_Y_Y_ y_y_y_y_ Y_Y_Y_Y_
            k = __lasx_xvilvh_b(zeros, yk);      // k_k_k_k_ K_K_K_K_ k_k_k_k_ K_K_K_K_

    // Scale to r, g, b.
    __m256i r = scale(c, k),
            g = scale(m, k),
            b = scale(y, k);

    // Repack into interlaced pixels:
    //     rg = rgrgrgrg RGRGRGRG rgrgrgrg RGRGRGRG
    //     ba = b1b1b1b1 B1B1B1B1 b1b1b1b1 B1B1B1B1
    __m256i rg = __lasx_xvor_v(r, __lasx_xvslli_h(g, 8)),
            ba = __lasx_xvor_v(b, __lasx_xvreplgr2vr_h(0xff00));
    *lo = __lasx_xvilvl_h(ba, rg);               // rgb1rgb1 rgb1rgb1 rgb1rgb1 rgb1rgb1
    *hi = __lasx_xvilvh_h(ba, rg);               // RGB1RGB1 RGB1RGB1 RGB1RGB1 RGB1RGB1
}

static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 16) {
        __m256i lo = __lasx_xvld(src, 0),
                hi = __lasx_xvld(src, 32);

        convert8(format, &lo, &hi);

        __lasx_xvst(lo, dst, 0);
        __lasx_xvst(hi, dst, 32);

        src += 16;
        dst += 16;
        count -= 16;
    }

    while (count >= 8) {
        __m256i lo = __lasx_xvld(src, 0),
                hi = __lasx_xvldi(0);

        convert8(format, &lo, &hi);

        __lasx_xvst(lo, dst, 0);

        src += 8;
        dst += 8;
        count -= 8;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

/*not static*/ inline void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

/*not static*/ inline void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

/*not static*/ inline void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_RGBA_portable(dst, src, count);
}

/*not static*/ inline void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_BGRA_portable(dst, src, count);
}

#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
// -- LSX -----------------------------------------------------------------------------------------

// Scale a byte by another.
// Inputs are stored in 16-bit lanes, but are not larger than 8-bits.
SI __m128i scale(__m128i x, __m128i y) {
    const __m128i _128 = __lsx_vreplgr2vr_h(128);
    const __m128i _257 = __lsx_vreplgr2vr_h(257);

    // (x+127)/255 == ((x+128)*257)>>16
    return __lsx_vmuh_hu(__lsx_vadd_h(__lsx_vmul_h(x, y), _128), _257);
}

static void premul8(bool kSwapRB, __m128i *lo, __m128i *hi) {
    const __m128i zeros = __lsx_vldi(0);
    __m128i planar = __lsx_vldi(0);
    if (kSwapRB) {
        planar = __lsx_vinsgr2vr_d(planar, 0x0d0905010e0a0602, 0);
        planar = __lsx_vinsgr2vr_d(planar, 0x0f0b07030c080400, 1);
    } else {
        planar = __lsx_vinsgr2vr_d(planar, 0x0d0905010c080400, 0);
        planar = __lsx_vinsgr2vr_d(planar, 0x0f0b07030e0a0602, 1);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = __lsx_vshuf_b(zeros, *lo, planar);             // rrrrgggg bbbbaaaa
    *hi = __lsx_vshuf_b(zeros, *hi, planar);             // RRRRGGGG BBBBAAAA
    __m128i rg = __lsx_vilvl_w(*hi, *lo),                // rrrrRRRR ggggGGGG
            ba = __lsx_vilvh_w(*hi, *lo);                // bbbbBBBB aaaaAAAA

    // Unpack to 16-bit planar.
    __m128i r = __lsx_vilvl_b(zeros, rg),                 // r_r_r_r_ R_R_R_R_
            g = __lsx_vilvh_b(zeros, rg),                 // g_g_g_g_ G_G_G_G_
            b = __lsx_vilvl_b(zeros, ba),                 // b_b_b_b_ B_B_B_B_
            a = __lsx_vilvh_b(zeros, ba);                 // a_a_a_a_ A_A_A_A_

    // Premultiply!
    r = scale(r, a);
    g = scale(g, a);
    b = scale(b, a);

    // Repack into interlaced pixels.
    rg = __lsx_vor_v(r, __lsx_vslli_h(g, 8));             // rgrgrgrg RGRGRGRG
    ba = __lsx_vor_v(b, __lsx_vslli_h(a, 8));             // babababa BABABABA
    *lo = __lsx_vilvl_h(ba, rg);                          // rgbargba rgbargba
    *hi = __lsx_vilvh_h(ba, rg);                          // RGBARGBA RGBARGBA
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        __m128i lo = __lsx_vld(src ,0),
                hi = __lsx_vld(src ,16);

        premul8(kSwapRB, &lo, &hi);

        __lsx_vst(lo, dst, 0);
        __lsx_vst(hi, dst, 16);

        src += 8;
        dst += 8;
        count -= 8;
    }

    if (count >= 4) {
        __m128i lo = __lsx_vld(src, 0),
                hi = __lsx_vldi(0);

        premul8(kSwapRB, &lo, &hi);

        __lsx_vst(lo, dst, 0);

        src += 4;
        dst += 4;
        count -= 4;
    }

    // Call portable code to finish up the tail of [0,4) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

/*not static*/ inline void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

/*not static*/ inline void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

/*not static*/ inline void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    __m128i swapRB = __lsx_vldi(0);
    swapRB = __lsx_vinsgr2vr_d(swapRB, 0x0704050603000102, 0);
    swapRB = __lsx_vinsgr2vr_d(swapRB, 0x0f0c0d0e0b08090a, 1);

    while (count >= 4) {
        __m128i rgba = __lsx_vld(src, 0);
        __m128i bgra = __lsx_vshuf4i_b(rgba, 0xC6);
        __lsx_vst(bgra, dst, 0);

        src += 4;
        dst += 4;
        count -= 4;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

/*not static*/ inline void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 8) {
        __m128i ga = __lsx_vld(src, 0);

        __m128i gg = __lsx_vor_v(__lsx_vand_v(ga, __lsx_vreplgr2vr_h(0x00FF)),
                                 __lsx_vslli_h(ga, 8));

        __m128i ggga_lo = __lsx_vilvl_h(ga, gg);
        __m128i ggga_hi = __lsx_vilvh_h(ga, gg);

        __lsx_vst(ggga_lo, dst, 0);
        __lsx_vst(ggga_hi, dst, 16);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_RGBA_portable(dst, src, count);
}

/*not static*/ inline void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 8) {
        __m128i grayA = __lsx_vld(src, 0);

        __m128i g0 = __lsx_vand_v(grayA, __lsx_vreplgr2vr_h(0x00FF));
        __m128i a0 = __lsx_vsrli_h(grayA, 8);

        // Premultiply
        g0 = scale(g0, a0);

        __m128i gg = __lsx_vor_v(g0, __lsx_vslli_h(g0, 8));
        __m128i ga = __lsx_vor_v(g0, __lsx_vslli_h(a0, 8));

        __m128i ggga_lo = __lsx_vilvl_h(ga, gg);
        __m128i ggga_hi = __lsx_vilvh_h(ga, gg);

        __lsx_vst(ggga_lo, dst, 0);
        __lsx_vst(ggga_hi, dst, 16);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_rgbA_portable(dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void convert8(Format format, __m128i *lo, __m128i* hi) {
    const __m128i zeros = __lsx_vldi(0);
    __m128i planar = __lsx_vldi(0);
    if (kBGR1 == format) {
        planar = __lsx_vinsgr2vr_d(planar, 0x0d0905010e0a0602, 0);
        planar = __lsx_vinsgr2vr_d(planar, 0x0f0b07030c080400, 1);
    } else {
        planar = __lsx_vinsgr2vr_d(planar, 0x0d0905010c080400, 0);
        planar = __lsx_vinsgr2vr_d(planar, 0x0f0b07030e0a0602, 1);
    }

    // Swizzle the pixels to 8-bit planar.
    *lo = __lsx_vshuf_b(zeros, *lo, planar);              // ccccmmmm yyyykkkk
    *hi = __lsx_vshuf_b(zeros, *hi, planar);              // CCCCMMMM YYYYKKKK
    __m128i cm = __lsx_vilvl_w(*hi, *lo),                 // ccccCCCC mmmmMMMM
            yk = __lsx_vilvh_w(*hi, *lo);                 // yyyyYYYY kkkkKKKK

    // Unpack to 16-bit planar.
    __m128i c = __lsx_vilvl_b(zeros, cm),                 // c_c_c_c_ C_C_C_C_
            m = __lsx_vilvh_b(zeros, cm),                 // m_m_m_m_ M_M_M_M_
            y = __lsx_vilvl_b(zeros, yk),                 // y_y_y_y_ Y_Y_Y_Y_
            k = __lsx_vilvh_b(zeros, yk);                 // k_k_k_k_ K_K_K_K_

    // Scale to r, g, b.
    __m128i r = scale(c, k),
            g = scale(m, k),
            b = scale(y, k);

    // Repack into interlaced pixels.
    // rgrgrgrg RGRGRGRG
    // b1b1b1b1 B1B1B1B1
    __m128i rg = __lsx_vor_v(r, __lsx_vslli_h(g, 8)),
            ba = __lsx_vor_v(b, __lsx_vreplgr2vr_h(0xff00));
    *lo = __lsx_vilvl_h(ba, rg);                          // rgbargba rgbargba
    *hi = __lsx_vilvl_h(ba, rg);                          // RGB1RGB1 RGB1RGB1
}

static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 8) {
        __m128i lo = __lsx_vld(src, 0),
                hi = __lsx_vld(src, 16);

        convert8(format, &lo, &hi);

        __lsx_vst(lo, dst, 0);
        __lsx_vst(hi, dst, 16);

        src += 8;
        dst += 8;
        count -= 8;
    }

    if (count >= 4) {
        __m128i lo = __lsx_vld(src, 0),
                hi = __lsx_vldi(0);

        convert8(format, &lo, &hi);

        __lsx_vst(lo, dst, 0);

        src += 4;
        dst += 4;
        count -= 4;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

/*not static*/ inline void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

/*not static*/ inline void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

/*not static*/ inline void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_RGBA_portable(dst, src, count);
}

/*not static*/ inline void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_BGRA_portable(dst, src, count);
}

#elif defined(SK_CPU_WASM_SIMD128)
// -- wasm SIMD128 ---------------------------------------------------------------------------------
// The SSSE3 forms' bytes from wasm's two-operand byte shuffle and 16-bit lanes. A kernel takes
// whole vectors and leaves the tail to the portable code. Each scaled byte is (x*y+127)/255.

// (x+127)/255 for x <= 255*255 in 16-bit lanes. With t = x+128, (t + (t>>8)) >> 8 equals
// SSSE3's ((x+128)*257)>>16, and no lane exceeds 65407.
SI v128_t div255_round(v128_t products) {
    const v128_t t = wasm_i16x8_add(products, wasm_i16x8_splat(128));
    const v128_t high = wasm_u16x8_shr(t, 8);
    const v128_t sum = wasm_i16x8_add(t, high);
    const v128_t quotient = wasm_u16x8_shr(sum, 8);
    return quotient;
}

// Four pixels as eight 16-bit lanes of colors and of the multipliers that scale them, two
// pixels to a vector. The scaled bytes, narrowed back to four pixels.
SI v128_t scale_pixels(v128_t colors_low, v128_t colors_high,
                       v128_t multipliers_low, v128_t multipliers_high) {
    const v128_t products_low = wasm_i16x8_mul(colors_low, multipliers_low);
    const v128_t products_high = wasm_i16x8_mul(colors_high, multipliers_high);
    const v128_t scaled_low = div255_round(products_low);
    const v128_t scaled_high = div255_round(products_high);
    const v128_t pixels = wasm_u8x16_narrow_i16x8(scaled_low, scaled_high);
    return pixels;
}

// Byte 16 of the second shuffle operand is 0 and byte 17 is 255: a shuffle index 16 makes a
// lane's high byte zero, and 17 makes a lane 255.
SI v128_t zero_and_opaque() {
    const v128_t constants = wasm_u8x16_make(0, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    return constants;
}

// Multipliers: each pixel's alpha for its colors, and 255 for its alpha, which keeps it
// ((a*255+127)/255 is a).
SI v128_t alpha_multipliers_low(v128_t pixels) {
    const v128_t constants = zero_and_opaque();
    const v128_t multipliers = wasm_i8x16_shuffle(pixels, constants,
                                                  3,16, 3,16, 3,16, 17,16,  7,16, 7,16, 7,16, 17,16);
    return multipliers;
}

SI v128_t alpha_multipliers_high(v128_t pixels) {
    const v128_t constants = zero_and_opaque();
    const v128_t multipliers = wasm_i8x16_shuffle(pixels, constants,
                                                  11,16, 11,16, 11,16, 17,16,  15,16, 15,16, 15,16, 17,16);
    return multipliers;
}

static void premul_should_swapRB(bool kSwapRB, uint32_t* dst, const uint32_t* src, int count) {
    const v128_t constants = zero_and_opaque();
    while (count >= 4) {
        const v128_t pixels = wasm_v128_load(src);

        // Widen to 16-bit lanes, swapping red and blue if requested.
        v128_t colors_low{};
        v128_t colors_high{};
        if (kSwapRB) {
            colors_low = wasm_i8x16_shuffle(pixels, constants,
                                            2,16, 1,16, 0,16, 3,16,  6,16, 5,16, 4,16, 7,16);
            colors_high = wasm_i8x16_shuffle(pixels, constants,
                                             10,16, 9,16, 8,16, 11,16,  14,16, 13,16, 12,16, 15,16);
        } else {
            colors_low = wasm_i8x16_shuffle(pixels, constants,
                                            0,16, 1,16, 2,16, 3,16,  4,16, 5,16, 6,16, 7,16);
            colors_high = wasm_i8x16_shuffle(pixels, constants,
                                             8,16, 9,16, 10,16, 11,16,  12,16, 13,16, 14,16, 15,16);
        }
        const v128_t multipliers_low = alpha_multipliers_low(pixels);
        const v128_t multipliers_high = alpha_multipliers_high(pixels);

        // Premultiply.
        const v128_t premultiplied = scale_pixels(colors_low, colors_high, multipliers_low, multipliers_high);
        wasm_v128_store(dst, premultiplied);

        src += 4;
        dst += 4;
        count -= 4;
    }

    // Call portable code to finish up the tail of [0,4) pixels.
    decltype(&RGBA_to_bgrA_portable) proc = kSwapRB ? RGBA_to_bgrA_portable : RGBA_to_rgbA_portable;
    proc(dst, src, count);
}

void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(false, dst, src, count);
}

void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
    premul_should_swapRB(true, dst, src, count);
}

void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    while (count >= 4) {
        const v128_t rgba = wasm_v128_load(src);
        const v128_t bgra = wasm_i8x16_shuffle(rgba, rgba, 2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);
        wasm_v128_store(dst, bgra);

        src += 4;
        dst += 4;
        count -= 4;
    }

    RGBA_to_BGRA_portable(dst, src, count);
}

void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    while (count >= 8) {
        const v128_t ga = wasm_v128_load(src);

        // Gray into red, green and blue; alpha stays.
        const v128_t ggga_low = wasm_i8x16_shuffle(ga, ga, 0,0,0,1, 2,2,2,3, 4,4,4,5, 6,6,6,7);
        const v128_t ggga_high = wasm_i8x16_shuffle(ga, ga, 8,8,8,9, 10,10,10,11, 12,12,12,13, 14,14,14,15);

        wasm_v128_store(dst + 0, ggga_low);
        wasm_v128_store(dst + 4, ggga_high);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_RGBA_portable(dst, src, count);
}

void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
    const v128_t zeros = wasm_i32x4_splat(0);
    while (count >= 8) {
        const v128_t ga = wasm_v128_load(src);

        // Premultiply the eight grays in 16-bit lanes.
        const v128_t gray = wasm_i8x16_shuffle(ga, zeros, 0,16, 2,16, 4,16, 6,16, 8,16, 10,16, 12,16, 14,16);
        const v128_t alpha = wasm_i8x16_shuffle(ga, zeros, 1,16, 3,16, 5,16, 7,16, 9,16, 11,16, 13,16, 15,16);
        const v128_t products = wasm_i16x8_mul(gray, alpha);
        const v128_t scaled = div255_round(products);
        const v128_t premultiplied = wasm_u8x16_narrow_i16x8(scaled, scaled);

        // Premultiplied gray into red, green and blue (bytes 0-7); alpha from the source
        // (bytes 17, 19, ... 31).
        const v128_t ggga_low = wasm_i8x16_shuffle(premultiplied, ga,
                                                   0,0,0,17, 1,1,1,19, 2,2,2,21, 3,3,3,23);
        const v128_t ggga_high = wasm_i8x16_shuffle(premultiplied, ga,
                                                    4,4,4,25, 5,5,5,27, 6,6,6,29, 7,7,7,31);

        wasm_v128_store(dst + 0, ggga_low);
        wasm_v128_store(dst + 4, ggga_high);

        src += 8*2;
        dst += 8;
        count -= 8;
    }

    grayA_to_rgbA_portable(dst, src, count);
}

enum Format { kRGB1, kBGR1 };
static void inverted_cmyk_to(Format format, uint32_t* dst, const uint32_t* src, int count) {
    const v128_t constants = zero_and_opaque();
    while (count >= 4) {
        const v128_t pixels = wasm_v128_load(src);

        // Cyan, magenta and yellow scaled by black, as red, green and blue (blue, green and red
        // for BGR1). The fourth lane is 255 scaled by 255, which is 255.
        v128_t colors_low{};
        v128_t colors_high{};
        if (kBGR1 == format) {
            colors_low = wasm_i8x16_shuffle(pixels, constants,
                                            2,16, 1,16, 0,16, 17,16,  6,16, 5,16, 4,16, 17,16);
            colors_high = wasm_i8x16_shuffle(pixels, constants,
                                             10,16, 9,16, 8,16, 17,16,  14,16, 13,16, 12,16, 17,16);
        } else {
            colors_low = wasm_i8x16_shuffle(pixels, constants,
                                            0,16, 1,16, 2,16, 17,16,  4,16, 5,16, 6,16, 17,16);
            colors_high = wasm_i8x16_shuffle(pixels, constants,
                                             8,16, 9,16, 10,16, 17,16,  12,16, 13,16, 14,16, 17,16);
        }
        const v128_t multipliers_low = alpha_multipliers_low(pixels);
        const v128_t multipliers_high = alpha_multipliers_high(pixels);

        const v128_t converted = scale_pixels(colors_low, colors_high, multipliers_low, multipliers_high);
        wasm_v128_store(dst, converted);

        src += 4;
        dst += 4;
        count -= 4;
    }

    decltype(&inverted_CMYK_to_BGR1_portable) proc = (kBGR1 == format) ? inverted_CMYK_to_BGR1_portable : inverted_CMYK_to_RGB1_portable;
    proc(dst, src, count);
}

void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kRGB1, dst, src, count);
}

void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
    inverted_cmyk_to(kBGR1, dst, src, count);
}

// One channel of four pixels (the byte at `shift`) as floats.
SI v128_t channel_as_float(v128_t pixels, uint32_t shift) {
    const v128_t shifted = wasm_u32x4_shr(pixels, shift);
    const v128_t channel = wasm_v128_and(shifted, wasm_i32x4_splat(0xFF));
    const v128_t value = wasm_f32x4_convert_i32x4(channel);
    return value;
}

// unpremul_simulating_RP in four lanes, with its operations in its order: x86 divides, so
// reciprocalA is a quotient; std::min(255.0f, x) is x < 255 ? x : 255, which is
// pmin(255, x); f32x4.nearest rounds half to even, as _mm_cvtps_epi32 does.
SI v128_t unpremul_lanes(v128_t reciprocalA, v128_t c) {
    const v128_t normalizedC = wasm_f32x4_mul(c, wasm_f32x4_splat(1.0f / 255.0f));
    const v128_t divided = wasm_f32x4_mul(normalizedC, reciprocalA);
    const v128_t denormalized = wasm_f32x4_mul(divided, wasm_f32x4_splat(255.0f));
    const v128_t answer = wasm_f32x4_pmin(wasm_f32x4_splat(255.0f), denormalized);
    const v128_t rounded = wasm_f32x4_nearest(answer);
    const v128_t integer = wasm_i32x4_trunc_sat_f32x4(rounded);
    return integer;
}

template <bool swapRB>
static void common_rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    // As NEON: the vector code only when simulating RP; the quick code is the portable loop.
    if constexpr (!kFastUnpremul) {
        while (count >= 4) {
            const v128_t pixels = wasm_v128_load(src);

            // 1/a, or 0 where a is 0, as reciprocal_alpha computes it.
            const v128_t alphaBits = wasm_u32x4_shr(pixels, 24);
            const v128_t a = wasm_f32x4_convert_i32x4(alphaBits);
            const v128_t normalizedA = wasm_f32x4_mul(a, wasm_f32x4_splat(1.0f / 255.0f));
            const v128_t quotient = wasm_f32x4_div(wasm_f32x4_splat(1.0f), normalizedA);
            const v128_t nonzero = wasm_f32x4_ne(normalizedA, wasm_f32x4_splat(0.0f));
            const v128_t reciprocalA = wasm_v128_and(nonzero, quotient);

            const v128_t c00 = unpremul_lanes(reciprocalA, channel_as_float(pixels, 0));
            const v128_t c08 = unpremul_lanes(reciprocalA, channel_as_float(pixels, 8));
            const v128_t c16 = unpremul_lanes(reciprocalA, channel_as_float(pixels, 16));

            // rgbA_to_CCCA's packing; swapping red and blue exchanges bytes 0 and 2.
            const v128_t alpha = wasm_i32x4_shl(alphaBits, 24);
            const v128_t green = wasm_i32x4_shl(c08, 8);
            v128_t low{};
            v128_t high{};
            if constexpr (swapRB) {
                low = c16;
                high = wasm_i32x4_shl(c00, 16);
            } else {
                low = c00;
                high = wasm_i32x4_shl(c16, 16);
            }
            const v128_t alpha_green = wasm_v128_or(alpha, green);
            const v128_t low_high = wasm_v128_or(low, high);
            const v128_t unpremultiplied = wasm_v128_or(alpha_green, low_high);
            wasm_v128_store(dst, unpremultiplied);

            src += 4;
            dst += 4;
            count -= 4;
        }
    }

    // Handle the tail. Count will be < 4.
    if constexpr (swapRB) {
        rgbA_to_BGRA_portable(dst, src, count);
    } else {
        rgbA_to_RGBA_portable(dst, src, count);
    }
}

void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    common_rgbA_to_RGBA</*swapRB=*/false>(dst, src, count);
}

void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    common_rgbA_to_RGBA</*swapRB=*/true>(dst, src, count);
}

#else
// -- Portable -------------------------------------------------------------------------------------
// The scalar reference profile, and the autovectorized form (STX_SKIA_AUTOVEC): plain counted
// loops, which vectorize on x86-64, arm64 and wasm. The autovectorized form runs the
// premultiplying, grayA_to_rgbA and CMYK swizzlers in whole-vector blocks (above), and the
// plain loops for the tails.

void rgbA_to_RGBA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_RGBA_portable(dst, src, count);
}

void rgbA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    rgbA_to_BGRA_portable(dst, src, count);
}

void RGBA_to_rgbA(uint32_t* dst, const uint32_t* src, int count) {
#if defined(STX_SKIA_AUTOVEC)
    const int blocks = count / 4;
    premul_blocks</*kSwapRB=*/false>(dst, src, blocks);
    RGBA_to_rgbA_portable(dst + 4*blocks, src + 4*blocks, count - 4*blocks);
#else
    RGBA_to_rgbA_portable(dst, src, count);
#endif
}

void RGBA_to_bgrA(uint32_t* dst, const uint32_t* src, int count) {
#if defined(STX_SKIA_AUTOVEC)
    const int blocks = count / 4;
    premul_blocks</*kSwapRB=*/true>(dst, src, blocks);
    RGBA_to_bgrA_portable(dst + 4*blocks, src + 4*blocks, count - 4*blocks);
#else
    RGBA_to_bgrA_portable(dst, src, count);
#endif
}

void RGBA_to_BGRA(uint32_t* dst, const uint32_t* src, int count) {
    RGBA_to_BGRA_portable(dst, src, count);
}

void grayA_to_RGBA(uint32_t dst[], const uint8_t* src, int count) {
    grayA_to_RGBA_portable(dst, src, count);
}

void grayA_to_rgbA(uint32_t dst[], const uint8_t* src, int count) {
#if defined(STX_SKIA_AUTOVEC)
    const int blocks = count / 8;
    grayA_to_rgbA_blocks(dst, src, blocks);
    grayA_to_rgbA_portable(dst + 8*blocks, src + 16*blocks, count - 8*blocks);
#else
    grayA_to_rgbA_portable(dst, src, count);
#endif
}

void inverted_CMYK_to_RGB1(uint32_t dst[], const uint32_t* src, int count) {
#if defined(STX_SKIA_AUTOVEC)
    const int blocks = count / 4;
    inverted_cmyk_blocks</*kBGR1=*/false>(dst, src, blocks);
    inverted_CMYK_to_RGB1_portable(dst + 4*blocks, src + 4*blocks, count - 4*blocks);
#else
    inverted_CMYK_to_RGB1_portable(dst, src, count);
#endif
}

void inverted_CMYK_to_BGR1(uint32_t dst[], const uint32_t* src, int count) {
#if defined(STX_SKIA_AUTOVEC)
    const int blocks = count / 4;
    inverted_cmyk_blocks</*kBGR1=*/true>(dst, src, blocks);
    inverted_CMYK_to_BGR1_portable(dst + 4*blocks, src + 4*blocks, count - 4*blocks);
#else
    inverted_CMYK_to_BGR1_portable(dst, src, count);
#endif
}
#endif


// Basically as above, but we found no benefit from AVX-512 for gray_to_RGB1.
static void gray_to_RGB1_portable(uint32_t dst[], const uint8_t* src, int count) {
    for (int i = 0; i < count; i++) {
        dst[i] = (uint32_t)0xFF   << 24
               | (uint32_t)src[i] << 16
               | (uint32_t)src[i] <<  8
               | (uint32_t)src[i] <<  0;
    }
}
#if defined(SK_ARM_HAS_NEON)
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        while (count >= 16) {
            // Load 16 pixels.
            uint8x16_t gray = vld1q_u8(src);

            // Set each of the color channels.
            uint8x16x4_t rgba;
            rgba.val[0] = gray;
            rgba.val[1] = gray;
            rgba.val[2] = gray;
            rgba.val[3] = vdupq_n_u8(0xFF);

            // Store 16 pixels.
            vst4q_u8((uint8_t*) dst, rgba);
            src += 16;
            dst += 16;
            count -= 16;
        }
        if (count >= 8) {
            // Load 8 pixels.
            uint8x8_t gray = vld1_u8(src);

            // Set each of the color channels.
            uint8x8x4_t rgba;
            rgba.val[0] = gray;
            rgba.val[1] = gray;
            rgba.val[2] = gray;
            rgba.val[3] = vdup_n_u8(0xFF);

            // Store 8 pixels.
            vst4_u8((uint8_t*) dst, rgba);
            src += 8;
            dst += 8;
            count -= 8;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_AVX2
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const __m256i alphas = _mm256_set1_epi8((uint8_t) 0xFF);
        while (count >= 32) {
            __m256i grays = _mm256_loadu_si256((const __m256i*) src);

            __m256i gg_lo = _mm256_unpacklo_epi8(grays, grays);
            __m256i gg_hi = _mm256_unpackhi_epi8(grays, grays);
            __m256i ga_lo = _mm256_unpacklo_epi8(grays, alphas);
            __m256i ga_hi = _mm256_unpackhi_epi8(grays, alphas);

            __m256i ggga0 = _mm256_unpacklo_epi16(gg_lo, ga_lo);
            __m256i ggga1 = _mm256_unpackhi_epi16(gg_lo, ga_lo);
            __m256i ggga2 = _mm256_unpacklo_epi16(gg_hi, ga_hi);
            __m256i ggga3 = _mm256_unpackhi_epi16(gg_hi, ga_hi);

            // Shuffle for pixel reorder.
            // Note. 'p' stands for 'ggga'
            // Before shuffle:
            //     ggga0 = p0  p1  p2  p3  | p16 p17 p18 p19
            //     ggga1 = p4  p5  p6  p7  | p20 p21 p22 p23
            //     ggga2 = p8  p9  p10 p11 | p24 p25 p26 p27
            //     ggga3 = p12 p13 p14 p15 | p28 p29 p30 p31
            //
            // After shuffle:
            //     ggga0_shuffle = p0  p1  p2  p3  | p4  p5  p6  p7
            //     ggga1_shuffle = p8  p9  p10 p11 | p12 p13 p14 p15
            //     ggga2_shuffle = p16 p17 p18 p19 | p20 p21 p22 p23
            //     ggga3_shuffle = p24 p25 p26 p27 | p28 p29 p30 p31
            __m256i ggga0_shuffle = _mm256_permute2x128_si256(ggga0, ggga1, 0x20),
                    ggga1_shuffle = _mm256_permute2x128_si256(ggga2, ggga3, 0x20),
                    ggga2_shuffle = _mm256_permute2x128_si256(ggga0, ggga1, 0x31),
                    ggga3_shuffle = _mm256_permute2x128_si256(ggga2, ggga3, 0x31);

            _mm256_storeu_si256((__m256i*) (dst +  0), ggga0_shuffle);
            _mm256_storeu_si256((__m256i*) (dst +  8), ggga1_shuffle);
            _mm256_storeu_si256((__m256i*) (dst + 16), ggga2_shuffle);
            _mm256_storeu_si256((__m256i*) (dst + 24), ggga3_shuffle);

            src += 32;
            dst += 32;
            count -= 32;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSSE3  // TODO: just check >= SSE2?
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const __m128i alphas = _mm_set1_epi8((uint8_t) 0xFF);
        while (count >= 16) {
            __m128i grays = _mm_loadu_si128((const __m128i*) src);

            __m128i gg_lo = _mm_unpacklo_epi8(grays, grays);
            __m128i gg_hi = _mm_unpackhi_epi8(grays, grays);
            __m128i ga_lo = _mm_unpacklo_epi8(grays, alphas);
            __m128i ga_hi = _mm_unpackhi_epi8(grays, alphas);

            __m128i ggga0 = _mm_unpacklo_epi16(gg_lo, ga_lo);
            __m128i ggga1 = _mm_unpackhi_epi16(gg_lo, ga_lo);
            __m128i ggga2 = _mm_unpacklo_epi16(gg_hi, ga_hi);
            __m128i ggga3 = _mm_unpackhi_epi16(gg_hi, ga_hi);

            _mm_storeu_si128((__m128i*) (dst +  0), ggga0);
            _mm_storeu_si128((__m128i*) (dst +  4), ggga1);
            _mm_storeu_si128((__m128i*) (dst +  8), ggga2);
            _mm_storeu_si128((__m128i*) (dst + 12), ggga3);

            src += 16;
            dst += 16;
            count -= 16;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    /*not static*/ inline void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const __m256i alphas = __lasx_xvreplgr2vr_b(0xFF);
        while (count >= 32) {
            __m256i grays = __lasx_xvld(src, 0);

            __m256i gg_lo = __lasx_xvilvl_b(grays, grays);
            __m256i gg_hi = __lasx_xvilvh_b(grays, grays);
            __m256i ga_lo = __lasx_xvilvl_b(alphas, grays);
            __m256i ga_hi = __lasx_xvilvh_b(alphas, grays);

            __m256i ggga0 = __lasx_xvilvl_h(ga_lo, gg_lo);
            __m256i ggga1 = __lasx_xvilvh_h(ga_lo, gg_lo);
            __m256i ggga2 = __lasx_xvilvl_h(ga_hi, gg_hi);
            __m256i ggga3 = __lasx_xvilvh_h(ga_hi, gg_hi);

            __m256i ggga_0 = __lasx_xvpermi_q(ggga0, ggga1, 0x02);
            __m256i ggga_1 = __lasx_xvpermi_q(ggga2, ggga3, 0x02);
            __m256i ggga_2 = __lasx_xvpermi_q(ggga0, ggga1, 0x13);
            __m256i ggga_3 = __lasx_xvpermi_q(ggga2, ggga3, 0x13);

            __lasx_xvst(ggga_0, dst,  0);
            __lasx_xvst(ggga_1, dst, 32);
            __lasx_xvst(ggga_2, dst, 64);
            __lasx_xvst(ggga_3, dst, 96);

            src += 32;
            dst += 32;
            count -= 32;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    /*not static*/ inline void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const __m128i alphas = __lsx_vreplgr2vr_b(0xFF);
        while (count >= 16) {
            __m128i grays = __lsx_vld(src, 0);

            __m128i gg_lo = __lsx_vilvl_b(grays, grays);
            __m128i gg_hi = __lsx_vilvh_b(grays, grays);
            __m128i ga_lo = __lsx_vilvl_b(alphas, grays);
            __m128i ga_hi = __lsx_vilvh_b(alphas, grays);

            __m128i ggga0 = __lsx_vilvl_h(ga_lo, gg_lo);
            __m128i ggga1 = __lsx_vilvh_h(ga_lo, gg_lo);
            __m128i ggga2 = __lsx_vilvl_h(ga_hi, gg_hi);
            __m128i ggga3 = __lsx_vilvh_h(ga_hi, gg_hi);

            __lsx_vst(ggga0, dst,  0);
            __lsx_vst(ggga1, dst, 16);
            __lsx_vst(ggga2, dst, 32);
            __lsx_vst(ggga3, dst, 48);

            src += 16;
            dst += 16;
            count -= 16;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif defined(SK_CPU_WASM_SIMD128)
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const v128_t alphas = wasm_i8x16_splat((int8_t) 0xFF);
        while (count >= 16) {
            const v128_t grays = wasm_v128_load(src);

            // Each gray three times, then an opaque alpha (byte 16, of alphas).
            const v128_t ggga0 = wasm_i8x16_shuffle(grays, alphas,
                                                    0,0,0,16, 1,1,1,16, 2,2,2,16, 3,3,3,16);
            const v128_t ggga1 = wasm_i8x16_shuffle(grays, alphas,
                                                    4,4,4,16, 5,5,5,16, 6,6,6,16, 7,7,7,16);
            const v128_t ggga2 = wasm_i8x16_shuffle(grays, alphas,
                                                    8,8,8,16, 9,9,9,16, 10,10,10,16, 11,11,11,16);
            const v128_t ggga3 = wasm_i8x16_shuffle(grays, alphas,
                                                    12,12,12,16, 13,13,13,16, 14,14,14,16, 15,15,15,16);

            wasm_v128_store(dst +  0, ggga0);
            wasm_v128_store(dst +  4, ggga1);
            wasm_v128_store(dst +  8, ggga2);
            wasm_v128_store(dst + 12, ggga3);

            src += 16;
            dst += 16;
            count -= 16;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#elif defined(STX_SKIA_AUTOVEC)
    // The plain loop's widening of bytes to words vectorizes poorly; whole vectors of bytes
    // and a two-operand shuffle are unpacks on SSE2, zips or a table lookup on arm64, and one
    // i8x16.shuffle on wasm.
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        const AutovecBytes alphas = opaque_bytes();
        while (count >= 16) {
            AutovecBytes grays{};
            std::memcpy(&grays, src, sizeof(grays));

            // Each gray three times, then an opaque alpha (byte 16, of alphas).
            const AutovecBytes ggga0 = __builtin_shufflevector(grays, alphas,
                                                               0,0,0,16, 1,1,1,16, 2,2,2,16, 3,3,3,16);
            const AutovecBytes ggga1 = __builtin_shufflevector(grays, alphas,
                                                               4,4,4,16, 5,5,5,16, 6,6,6,16, 7,7,7,16);
            const AutovecBytes ggga2 = __builtin_shufflevector(grays, alphas,
                                                               8,8,8,16, 9,9,9,16, 10,10,10,16, 11,11,11,16);
            const AutovecBytes ggga3 = __builtin_shufflevector(grays, alphas,
                                                               12,12,12,16, 13,13,13,16, 14,14,14,16, 15,15,15,16);

            std::memcpy(dst +  0, &ggga0, sizeof(ggga0));
            std::memcpy(dst +  4, &ggga1, sizeof(ggga1));
            std::memcpy(dst +  8, &ggga2, sizeof(ggga2));
            std::memcpy(dst + 12, &ggga3, sizeof(ggga3));

            src += 16;
            dst += 16;
            count -= 16;
        }
        gray_to_RGB1_portable(dst, src, count);
    }
#else
    void gray_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        gray_to_RGB1_portable(dst, src, count);
    }
#endif

// Again as above, this time not even finding benefit from AVX2 for RGB_to_{RGB,BGR}1.
static void RGB_to_RGB1_portable(uint32_t dst[], const uint8_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t r = src[0],
                g = src[1],
                b = src[2];
        src += 3;
        dst[i] = (uint32_t)0xFF << 24
               | (uint32_t)b    << 16
               | (uint32_t)g    <<  8
               | (uint32_t)r    <<  0;
    }
}
static void RGB_to_BGR1_portable(uint32_t dst[], const uint8_t* src, int count) {
    for (int i = 0; i < count; i++) {
        uint8_t r = src[0],
                g = src[1],
                b = src[2];
        src += 3;
        dst[i] = (uint32_t)0xFF << 24
               | (uint32_t)r    << 16
               | (uint32_t)g    <<  8
               | (uint32_t)b    <<  0;
    }
}
#if defined(SK_ARM_HAS_NEON)
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        while (count >= 16) {
            // Load 16 pixels.
            uint8x16x3_t rgb = vld3q_u8(src);

            // Insert an opaque alpha channel and swap if needed.
            uint8x16x4_t rgba;
            if (kSwapRB) {
                rgba.val[0] = rgb.val[2];
                rgba.val[2] = rgb.val[0];
            } else {
                rgba.val[0] = rgb.val[0];
                rgba.val[2] = rgb.val[2];
            }
            rgba.val[1] = rgb.val[1];
            rgba.val[3] = vdupq_n_u8(0xFF);

            // Store 16 pixels.
            vst4q_u8((uint8_t*) dst, rgba);
            src += 16*3;
            dst += 16;
            count -= 16;
        }

        if (count >= 8) {
            // Load 8 pixels.
            uint8x8x3_t rgb = vld3_u8(src);

            // Insert an opaque alpha channel and swap if needed.
            uint8x8x4_t rgba;
            if (kSwapRB) {
                rgba.val[0] = rgb.val[2];
                rgba.val[2] = rgb.val[0];
            } else {
                rgba.val[0] = rgb.val[0];
                rgba.val[2] = rgb.val[2];
            }
            rgba.val[1] = rgb.val[1];
            rgba.val[3] = vdup_n_u8(0xFF);

            // Store 8 pixels.
            vst4_u8((uint8_t*) dst, rgba);
            src += 8*3;
            dst += 8;
            count -= 8;
        }

        // Call portable code to finish up the tail of [0,8) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }

    void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#elif SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSSE3
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        const __m128i alphaMask = _mm_set1_epi32(0xFF000000);
        __m128i expand;
        const uint8_t X = 0xFF; // Used a placeholder.  The value of X is irrelevant.
        if (kSwapRB) {
            expand = _mm_setr_epi8(2,1,0,X, 5,4,3,X, 8,7,6,X, 11,10,9,X);
        } else {
            expand = _mm_setr_epi8(0,1,2,X, 3,4,5,X, 6,7,8,X, 9,10,11,X);
        }

        while (count >= 6) {
            // Load a vector.  While this actually contains 5 pixels plus an
            // extra component, we will discard all but the first four pixels on
            // this iteration.
            __m128i rgb = _mm_loadu_si128((const __m128i*) src);

            // Expand the first four pixels to RGBX and then mask to RGB(FF).
            __m128i rgba = _mm_or_si128(_mm_shuffle_epi8(rgb, expand), alphaMask);

            // Store 4 pixels.
            _mm_storeu_si128((__m128i*) dst, rgba);

            src += 4*3;
            dst += 4;
            count -= 4;
        }

        // Call portable code to finish up the tail of [0,4) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }

    void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        const __m256i alphaMask = __lasx_xvreplgr2vr_w(0xFF000000);

        __m256i expand = __lasx_xvldi(0);
        if (kSwapRB) {
            expand = __lasx_xvinsgr2vr_d(expand, 0x0503040502000102, 0);
            expand = __lasx_xvinsgr2vr_d(expand, 0x0b090a0b08060708, 1);
            expand = __lasx_xvinsgr2vr_d(expand, 0x110f10110e0c0d0e, 2);
            expand = __lasx_xvinsgr2vr_d(expand, 0x1715161714121314, 3);
        } else {
            expand = __lasx_xvinsgr2vr_d(expand, 0x0505040302020100, 0);
            expand = __lasx_xvinsgr2vr_d(expand, 0x0b0b0a0908080706, 1);
            expand = __lasx_xvinsgr2vr_d(expand, 0x1111100f0e0e0d0c, 2);
            expand = __lasx_xvinsgr2vr_d(expand, 0x1717161514141312, 3);
        }

        while (count >= 8) {
            // Load a vector.  While this actually contains 5 pixels plus an
            // extra component, we will discard all but the first four pixels on
            // this iteration.
            __m256i rgb = __lasx_xvld(src, 0);
            __m256i rgb_l = __lasx_xvpermi_d(rgb, 0x44);
            __m256i rgb_h = __lasx_xvpermi_d(rgb, 0xEE);

            // Expand the first four pixels to RGBX and then mask to RGB(FF).
            __m256i rgba = __lasx_xvor_v(__lasx_xvshuf_b(rgb_h, rgb_l, expand), alphaMask);

            // Store 8 pixels.
            __lasx_xvst(rgba, dst, 0);

            src += 4*6;
            dst += 8;
            count -= 8;
        }

        // Call portable code to finish up the tail of [0,4) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }
    /*not static*/ inline void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    /*not static*/ inline void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        const __m128i alphaMask = __lsx_vreplgr2vr_w(0xFF000000);

        __m128i expand = __lsx_vldi(0);
        if (kSwapRB) {
            expand = __lsx_vinsgr2vr_d(expand, 0x0503040502000102, 0);
            expand = __lsx_vinsgr2vr_d(expand, 0x0b090a0b08060708, 1);
        } else {
            expand = __lsx_vinsgr2vr_d(expand, 0x0505040302020100, 0);
            expand = __lsx_vinsgr2vr_d(expand, 0x0b0b0a0908080706, 1);
        }

        while (count >= 6) {
            // Load a vector.  While this actually contains 5 pixels plus an
            // extra component, we will discard all but the first four pixels on
            // this iteration.
            __m128i rgb = __lsx_vld(src, 0);

            // Expand the first four pixels to RGBX and then mask to RGB(FF).
            __m128i rgba = __lsx_vor_v(__lsx_vshuf_b(rgb, rgb, expand), alphaMask);

            // Store 4 pixels.
            __lsx_vst(rgba, dst, 0);

            src += 4*3;
            dst += 4;
            count -= 4;
        }

        // Call portable code to finish up the tail of [0,4) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }
    /*not static*/ inline void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    /*not static*/ inline void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#elif defined(SK_CPU_WASM_SIMD128)
    // Sixteen pixels from three whole vectors (48 bytes, so nothing past the pixels is read).
    // Each output vector takes its four pixels from one or two of them, and alphaMask makes
    // the fourth byte of each 255.
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        const v128_t alphaMask = wasm_i32x4_splat((int32_t) 0xFF000000);
        while (count >= 16) {
            const v128_t rgb0 = wasm_v128_load(src +  0);
            const v128_t rgb1 = wasm_v128_load(src + 16);
            const v128_t rgb2 = wasm_v128_load(src + 32);

            // Byte 0 stands where the alpha goes; alphaMask replaces it.
            v128_t rgbx0{};
            v128_t rgbx1{};
            v128_t rgbx2{};
            v128_t rgbx3{};
            if (kSwapRB) {
                rgbx0 = wasm_i8x16_shuffle(rgb0, rgb0, 2,1,0,0, 5,4,3,0, 8,7,6,0, 11,10,9,0);
                rgbx1 = wasm_i8x16_shuffle(rgb0, rgb1, 14,13,12,0, 17,16,15,0, 20,19,18,0, 23,22,21,0);
                rgbx2 = wasm_i8x16_shuffle(rgb1, rgb2, 10,9,8,0, 13,12,11,0, 16,15,14,0, 19,18,17,0);
                rgbx3 = wasm_i8x16_shuffle(rgb2, rgb2, 6,5,4,0, 9,8,7,0, 12,11,10,0, 15,14,13,0);
            } else {
                rgbx0 = wasm_i8x16_shuffle(rgb0, rgb0, 0,1,2,0, 3,4,5,0, 6,7,8,0, 9,10,11,0);
                rgbx1 = wasm_i8x16_shuffle(rgb0, rgb1, 12,13,14,0, 15,16,17,0, 18,19,20,0, 21,22,23,0);
                rgbx2 = wasm_i8x16_shuffle(rgb1, rgb2, 8,9,10,0, 11,12,13,0, 14,15,16,0, 17,18,19,0);
                rgbx3 = wasm_i8x16_shuffle(rgb2, rgb2, 4,5,6,0, 7,8,9,0, 10,11,12,0, 13,14,15,0);
            }
            const v128_t rgba0 = wasm_v128_or(rgbx0, alphaMask);
            const v128_t rgba1 = wasm_v128_or(rgbx1, alphaMask);
            const v128_t rgba2 = wasm_v128_or(rgbx2, alphaMask);
            const v128_t rgba3 = wasm_v128_or(rgbx3, alphaMask);

            wasm_v128_store(dst +  0, rgba0);
            wasm_v128_store(dst +  4, rgba1);
            wasm_v128_store(dst +  8, rgba2);
            wasm_v128_store(dst + 12, rgba3);

            src += 16*3;
            dst += 16;
            count -= 16;
        }

        // Call portable code to finish up the tail of [0,16) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }

    void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#elif defined(STX_SKIA_AUTOVEC)
    // The plain loops' stride-3 loads do not vectorize (the cost model refuses them). As the
    // wasm block: sixteen pixels from three whole vectors (48 bytes, nothing past the pixels
    // is read), each output vector shuffled from one or two of them, the alpha byte or-ed in.
    static void insert_alpha_should_swaprb(bool kSwapRB,
                                           uint32_t dst[], const uint8_t* src, int count) {
        const AutovecBytes alphaMask = alpha_mask_bytes();
        while (count >= 16) {
            AutovecBytes rgb0{};
            AutovecBytes rgb1{};
            AutovecBytes rgb2{};
            std::memcpy(&rgb0, src +  0, sizeof(rgb0));
            std::memcpy(&rgb1, src + 16, sizeof(rgb1));
            std::memcpy(&rgb2, src + 32, sizeof(rgb2));

            // Byte 0 stands where the alpha goes; alphaMask replaces it.
            AutovecBytes rgbx0{};
            AutovecBytes rgbx1{};
            AutovecBytes rgbx2{};
            AutovecBytes rgbx3{};
            if (kSwapRB) {
                rgbx0 = __builtin_shufflevector(rgb0, rgb0, 2,1,0,0, 5,4,3,0, 8,7,6,0, 11,10,9,0);
                rgbx1 = __builtin_shufflevector(rgb0, rgb1, 14,13,12,0, 17,16,15,0, 20,19,18,0, 23,22,21,0);
                rgbx2 = __builtin_shufflevector(rgb1, rgb2, 10,9,8,0, 13,12,11,0, 16,15,14,0, 19,18,17,0);
                rgbx3 = __builtin_shufflevector(rgb2, rgb2, 6,5,4,0, 9,8,7,0, 12,11,10,0, 15,14,13,0);
            } else {
                rgbx0 = __builtin_shufflevector(rgb0, rgb0, 0,1,2,0, 3,4,5,0, 6,7,8,0, 9,10,11,0);
                rgbx1 = __builtin_shufflevector(rgb0, rgb1, 12,13,14,0, 15,16,17,0, 18,19,20,0, 21,22,23,0);
                rgbx2 = __builtin_shufflevector(rgb1, rgb2, 8,9,10,0, 11,12,13,0, 14,15,16,0, 17,18,19,0);
                rgbx3 = __builtin_shufflevector(rgb2, rgb2, 4,5,6,0, 7,8,9,0, 10,11,12,0, 13,14,15,0);
            }
            const AutovecBytes rgba0 = rgbx0 | alphaMask;
            const AutovecBytes rgba1 = rgbx1 | alphaMask;
            const AutovecBytes rgba2 = rgbx2 | alphaMask;
            const AutovecBytes rgba3 = rgbx3 | alphaMask;

            std::memcpy(dst +  0, &rgba0, sizeof(rgba0));
            std::memcpy(dst +  4, &rgba1, sizeof(rgba1));
            std::memcpy(dst +  8, &rgba2, sizeof(rgba2));
            std::memcpy(dst + 12, &rgba3, sizeof(rgba3));

            src += 16*3;
            dst += 16;
            count -= 16;
        }

        // Call portable code to finish up the tail of [0,16) pixels.
        decltype(&RGB_to_BGR1_portable) proc = kSwapRB ? RGB_to_BGR1_portable : RGB_to_RGB1_portable;
        proc(dst, src, count);
    }

    void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(false, dst, src, count);
    }
    void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        insert_alpha_should_swaprb(true, dst, src, count);
    }
#else
    void RGB_to_RGB1(uint32_t dst[], const uint8_t* src, int count) {
        RGB_to_RGB1_portable(dst, src, count);
    }
    void RGB_to_BGR1(uint32_t dst[], const uint8_t* src, int count) {
        RGB_to_BGR1_portable(dst, src, count);
    }
#endif

}  // namespace SK_OPTS_NS

#undef SI
