/*
 * Copyright 2015 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef SkBlitRow_opts_DEFINED
#define SkBlitRow_opts_DEFINED

#include "src/core/SkColorData.h"
#include "src/core/SkMSAN.h"
#include "src/core/SkVx.h"

#include <cstring>

// Helpers for blit_row_s32a_opaque(),
// then blit_row_s32a_opaque() itself,
// then unrelated blit_row_color32() at the bottom.
//
// To keep Skia resistant to timing attacks, it's important not to branch on pixel data.
// In particular, don't be tempted to [v]ptest, pmovmskb, etc. to branch on the source alpha.

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_AVX2
    #include <immintrin.h>

    static inline __m256i SkPMSrcOver_AVX2(const __m256i& src, const __m256i& dst) {
        // Abstractly srcover is
        //     b = s + d*(1-srcA)
        //
        // In terms of unorm8 bytes, that works out to
        //     b = s + (d*(255-srcA) + 127) / 255
        //
        // But we approximate that to within a bit with
        //     b = s + (d*(255-srcA) + d) / 256
        // a.k.a
        //     b = s + (d*(256-srcA)) >> 8

        // The bottleneck of this math is the multiply, and we want to do it as
        // narrowly as possible, here getting inputs into 16-bit lanes and
        // using 16-bit multiplies.  We can do twice as many multiplies at once
        // as using naive 32-bit multiplies, and on top of that, the 16-bit multiplies
        // are themselves a couple cycles quicker.  Win-win.

        // We'll get everything in 16-bit lanes for two multiplies, one
        // handling dst red and blue, the other green and alpha.  (They're
        // conveniently 16-bits apart, you see.) We don't need the individual
        // src channels beyond alpha until the very end when we do the "s + "
        // add, and we don't even need to unpack them; the adds cannot overflow.

        // Shuffle each pixel's srcA to the low byte of each 16-bit half of the pixel.
        const int _ = -1;   // fills a literal 0 byte.
        __m256i srcA_x2 = _mm256_shuffle_epi8(src,
                _mm256_setr_epi8(3,_,3,_, 7,_,7,_, 11,_,11,_, 15,_,15,_,
                                 3,_,3,_, 7,_,7,_, 11,_,11,_, 15,_,15,_));
        __m256i scale_x2 = _mm256_sub_epi16(_mm256_set1_epi16(256),
                                            srcA_x2);

        // Scale red and blue, leaving results in the low byte of each 16-bit lane.
        __m256i rb = _mm256_and_si256(_mm256_set1_epi32(0x00ff00ff), dst);
        rb = _mm256_mullo_epi16(rb, scale_x2);
        rb = _mm256_srli_epi16 (rb, 8);

        // Scale green and alpha, leaving results in the high byte, masking off the low bits.
        __m256i ga = _mm256_srli_epi16(dst, 8);
        ga = _mm256_mullo_epi16(ga, scale_x2);
        ga = _mm256_andnot_si256(_mm256_set1_epi32(0x00ff00ff), ga);

        return _mm256_adds_epu8(src, _mm256_or_si256(rb, ga));
    }
#endif

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE2
    #include <immintrin.h>

    static inline __m128i SkPMSrcOver_SSE2(const __m128i& src, const __m128i& dst) {
        __m128i scale = _mm_sub_epi32(_mm_set1_epi32(256),
                                      _mm_srli_epi32(src, 24));
        __m128i scale_x2 = _mm_or_si128(_mm_slli_epi32(scale, 16), scale);

        __m128i rb = _mm_and_si128(_mm_set1_epi32(0x00ff00ff), dst);
        rb = _mm_mullo_epi16(rb, scale_x2);
        rb = _mm_srli_epi16(rb, 8);

        __m128i ga = _mm_srli_epi16(dst, 8);
        ga = _mm_mullo_epi16(ga, scale_x2);
        ga = _mm_andnot_si128(_mm_set1_epi32(0x00ff00ff), ga);

        return _mm_adds_epu8(src, _mm_or_si128(rb, ga));
    }
#endif

#if defined(SK_ARM_HAS_NEON)
    #include <arm_neon.h>

    // Match SSE2's floor(d * (256 - a) / 256) without representing
    // 256 in a byte. Subtract a*d from d<<8 and keep the high byte.
    static inline uint8x8_t destination_share_neon8(const uint8x8_t alpha, const uint8x8_t dst) {
        const uint16x8_t product = vmull_u8(alpha, dst);
        const uint16x8_t full = vshll_n_u8(dst, 8);
        const uint8x8_t share = vsubhn_u16(full, product);
        return share;
    }

    static inline uint8x8x4_t SkPMSrcOver_neon8(const uint8x8x4_t dst, const uint8x8x4_t src) {
        const uint8x8_t alpha = src.val[3];
        uint8x8x4_t result{};
        for (int channel = 0; channel < 4; ++channel) {
            const uint8x8_t share = destination_share_neon8(alpha, dst.val[channel]);
            result.val[channel] = vqadd_u8(src.val[channel], share);
        }
        return result;
    }

    // Variant assuming dst and src contain the color components of two consecutive pixels.
    static inline uint8x8_t SkPMSrcOver_neon2(const uint8x8_t dst, const uint8x8_t src) {
        const uint8x8_t alpha_indices = vcreate_u8(0x0707070703030303);
        const uint8x8_t alpha = vtbl1_u8(src, alpha_indices);
        const uint8x8_t share = destination_share_neon8(alpha, dst);
        const uint8x8_t result = vqadd_u8(src, share);
        return result;
    }

#endif

#if defined(SK_CPU_WASM_SIMD128)
    #include <wasm_simd128.h>

    // stx: SkPMSrcOver_SSE2 in wasm SIMD128, operation for operation (wasm_v128_andnot(a, b) is
    // a & ~b, the reverse of _mm_andnot_si128's operand order).
    static inline v128_t SkPMSrcOver_wasm128(v128_t src, v128_t dst) {
        const v128_t scale = wasm_i32x4_sub(wasm_i32x4_splat(256), wasm_u32x4_shr(src, 24));
        const v128_t scale_x2 = wasm_v128_or(wasm_i32x4_shl(scale, 16), scale);
        const v128_t mask = wasm_i32x4_splat(0x00ff00ff);

        v128_t rb = wasm_v128_and(mask, dst);
        rb = wasm_i16x8_mul(rb, scale_x2);
        rb = wasm_u16x8_shr(rb, 8);

        v128_t ga = wasm_u16x8_shr(dst, 8);
        ga = wasm_i16x8_mul(ga, scale_x2);
        ga = wasm_v128_andnot(ga, mask);

        return wasm_u8x16_add_sat(src, wasm_v128_or(rb, ga));
    }
#endif

#if defined(STX_SKIA_AUTOVEC)
    // stx: the autovectorized form, SkPMSrcOver_SSE2's arithmetic and layout on every target:
    // b = sat(s + ((d*(256 - sa)) >> 8)) in each byte. Four pixels are one 16-byte vector in
    // clang's portable vectors, each pixel's red and blue, then its green and alpha, in two
    // sixteen-bit lanes; no intrinsic is named. A loop over a pixel's four channels would
    // vectorize across pixels instead, which needs a deinterleaving load that wasm lacks. The
    // last len % 4 pixels take the same arithmetic one at a time; saturation keeps noncanonical
    // input channels local.
    using srcover_pixels = uint32_t __attribute__((ext_vector_type(4)));
    using srcover_pairs = uint16_t __attribute__((ext_vector_type(8)));
    using srcover_bytes = uint8_t __attribute__((ext_vector_type(16)));

    static inline srcover_pixels SkPMSrcOver_autovec4(srcover_pixels s, srcover_pixels d) {
        static_assert(SK_A32_SHIFT == 24, "the vector form reads alpha from each pixel's top byte");
        const srcover_pixels mask = 0x00FF00FFu;
        const srcover_pixels scale = 256u - (s >> 24);
        const srcover_pairs scale_x2 = __builtin_bit_cast(srcover_pairs, (scale << 16) | scale);
        const srcover_pairs rb = (__builtin_bit_cast(srcover_pairs, d & mask) * scale_x2) >> 8;
        const srcover_pairs ga = (__builtin_bit_cast(srcover_pairs, d) >> 8) * scale_x2;
        const srcover_pixels share = __builtin_bit_cast(srcover_pixels, rb) |
                                     (__builtin_bit_cast(srcover_pixels, ga) & ~mask);
        const srcover_bytes blended = __builtin_elementwise_add_sat(
            __builtin_bit_cast(srcover_bytes, s), __builtin_bit_cast(srcover_bytes, share));
        return __builtin_bit_cast(srcover_pixels, blended);
    }

    static inline void SkPMSrcOver_autovec(SkPMColor* dst, const SkPMColor* src, int len) {
        while (len >= 4) {
            srcover_pixels source;
            srcover_pixels target;
            std::memcpy(&source, src, sizeof(source));
            std::memcpy(&target, dst, sizeof(target));
            const srcover_pixels blended = SkPMSrcOver_autovec4(source, target);
            std::memcpy(dst, &blended, sizeof(blended));
            src += 4;
            dst += 4;
            len -= 4;
        }
        for (int index = 0; index < len; ++index) {
            uint8_t source[4]{};
            uint8_t target[4]{};
            uint8_t blended[4]{};
            std::memcpy(source, src + index, sizeof(source));
            std::memcpy(target, dst + index, sizeof(target));
            const uint16_t remaining = static_cast<uint16_t>(256U - source[SK_A32_SHIFT / 8]);
            for (int channel = 0; channel < 4; ++channel) {
                const uint16_t product = static_cast<uint16_t>(target[channel] * remaining);
                const uint16_t share = static_cast<uint16_t>(product >> 8);
                const uint16_t sum = static_cast<uint16_t>(source[channel] + share);
                blended[channel] = static_cast<uint8_t>(sum < 255U ? sum : 255U);
            }
            std::memcpy(dst + index, blended, sizeof(blended));
        }
    }
#endif

#if SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    #include <lasxintrin.h>

    static inline __m256i SkPMSrcOver_LASX(const __m256i& src, const __m256i& dst) {
        __m256i val = __lasx_xvreplgr2vr_w(256);
        __m256i scale = __lasx_xvsub_w(val, __lasx_xvsrli_w(src, 24));
        __m256i scale_x2 = __lasx_xvor_v(__lasx_xvslli_w(scale, 16), scale);

        val = __lasx_xvreplgr2vr_w(0x00ff00ff);
        __m256i rb = __lasx_xvand_v(val, dst);
        rb = __lasx_xvmul_h(rb, scale_x2);
        rb = __lasx_xvsrli_h(rb, 8);

        __m256i ga = __lasx_xvsrli_h(dst, 8);
        ga = __lasx_xvmul_h(ga, scale_x2);
        ga = __lasx_xvandn_v(val, ga);

        return __lasx_xvsadd_bu(src, __lasx_xvor_v(rb, ga));
    }
#endif

#if SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    #include <lsxintrin.h>

    static inline __m128i SkPMSrcOver_LSX(const __m128i& src, const __m128i& dst) {
        __m128i val = __lsx_vreplgr2vr_w(256);
        __m128i scale = __lsx_vsub_w(val, __lsx_vsrli_w(src, 24));
        __m128i scale_x2 = __lsx_vor_v(__lsx_vslli_w(scale, 16), scale);

        val = __lsx_vreplgr2vr_w(0x00ff00ff);
        __m128i rb = __lsx_vand_v(val, dst);
        rb = __lsx_vmul_h(rb, scale_x2);
        rb = __lsx_vsrli_h(rb, 8);

        __m128i ga = __lsx_vsrli_h(dst, 8);
        ga = __lsx_vmul_h(ga, scale_x2);
        ga = __lsx_vandn_v(val, ga);

        return __lsx_vsadd_bu(src, __lsx_vor_v(rb, ga));
    }
#endif

namespace SK_OPTS_NS {

/*not static*/
inline void blit_row_s32a_opaque(SkPMColor* dst, const SkPMColor* src, int len, U8CPU alpha) {
    SkASSERT(alpha == 0xFF);
    sk_msan_assert_initialized(src, src+len);

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_AVX2
    while (len >= 8) {
        _mm256_storeu_si256((__m256i*)dst,
                            SkPMSrcOver_AVX2(_mm256_loadu_si256((const __m256i*)src),
                                             _mm256_loadu_si256((const __m256i*)dst)));
        src += 8;
        dst += 8;
        len -= 8;
    }
#endif

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE2
    while (len >= 4) {
        _mm_storeu_si128((__m128i*)dst, SkPMSrcOver_SSE2(_mm_loadu_si128((const __m128i*)src),
                                                         _mm_loadu_si128((const __m128i*)dst)));
        src += 4;
        dst += 4;
        len -= 4;
    }
#endif

#if defined(SK_ARM_HAS_NEON)
    while (len >= 8) {
        vst4_u8((uint8_t*)dst, SkPMSrcOver_neon8(vld4_u8((const uint8_t*)dst),
                                                 vld4_u8((const uint8_t*)src)));
        src += 8;
        dst += 8;
        len -= 8;
    }

    while (len >= 2) {
        vst1_u8((uint8_t*)dst, SkPMSrcOver_neon2(vld1_u8((const uint8_t*)dst),
                                                 vld1_u8((const uint8_t*)src)));
        src += 2;
        dst += 2;
        len -= 2;
    }

    if (len != 0) {
        uint8x8_t result = SkPMSrcOver_neon2(vcreate_u8((uint64_t)*dst),
                                             vcreate_u8((uint64_t)*src));
        vst1_lane_u32(dst, vreinterpret_u32_u8(result), 0);
    }
    return;
#endif

#if SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    while (len >= 8) {
        __lasx_xvst(SkPMSrcOver_LASX(__lasx_xvld(src, 0),
                                     __lasx_xvld(dst, 0)), (__m256i*)dst, 0);
        src += 8;
        dst += 8;
        len -= 8;
    }
#endif

#if SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    while (len >= 4) {
        __lsx_vst(SkPMSrcOver_LSX(__lsx_vld(src, 0),
                                  __lsx_vld(dst, 0)), (__m128i*)dst, 0);
        src += 4;
        dst += 4;
        len -= 4;
    }
#endif

#if defined(SK_CPU_WASM_SIMD128)
    while (len >= 4) {
        wasm_v128_store(dst, SkPMSrcOver_wasm128(wasm_v128_load(src), wasm_v128_load(dst)));
        src += 4;
        dst += 4;
        len -= 4;
    }
#endif

#if defined(STX_SKIA_AUTOVEC)
    SkPMSrcOver_autovec(dst, src, len);
    return;
#endif

    while (len-- > 0) {
        *dst = SkPMSrcOver(*src, *dst);
        src++;
        dst++;
    }
}

// Blends the premultiplied constant color over N pixels. Its "src" is the existing pixel color.
struct BlitRowColor32Kernel {
    static constexpr int N = 4;  // 8, 16 also reasonable choices
    using U32 = skvx::Vec<  N, uint32_t>;
    using U16 = skvx::Vec<4*N, uint16_t>;
    using U8  = skvx::Vec<4*N, uint8_t>;

    SkPMColor color;

    U32 operator()(U32 src) const {
        unsigned invA = SkAlpha255To256(255 - SkGetPackedA32(color));
        SkASSERT(0 < invA && invA < 256);  // We handle alpha == 0 or alpha == 255 specially.

        // color is premul, so the channels have already been
        // scaled by alpha. We just need to scale src by (255 - a)
        // using the trick of adding 1 and dividing by 256 which is
        // much faster than dividing by 255. Then we can add that
        // to color to get the result.
        U8 s = sk_bit_cast<U8>(src),
           a = U8(invA);
        U16 c = skvx::cast<uint16_t>(sk_bit_cast<U8>(U32(color))),
            r = (mull(s,a) >> 8) + c;
        return sk_bit_cast<U32>(skvx::cast<uint8_t>(r));
    }
};

// Blend constant color over count dst pixels
/*not static*/
inline void blit_row_color32(SkPMColor* dst, int count, SkPMColor color) {
    constexpr int N = BlitRowColor32Kernel::N;
    using U32 = BlitRowColor32Kernel::U32;
    const BlitRowColor32Kernel kernel{color};

    while (count >= N) {
        kernel(U32::Load(dst)).store(dst);
        dst   += N;
        count -= N;
    }
    while (count-- > 0) {
        *dst = kernel(U32{*dst})[0];
        dst++;
    }
}

}  // namespace SK_OPTS_NS

#endif//SkBlitRow_opts_DEFINED
