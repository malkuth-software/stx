/*
 * Copyright 2011 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/core/SkColor.h"
#include "include/core/SkTypes.h"
#include "include/private/SkCPUTypes.h"
#include "src/core/SkBlitRow.h"
#include "src/core/SkColorData.h"
#include "src/core/SkColorPriv.h"
#include "src/core/SkMemset.h"
#include "stx_skia/simd.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>

// Everyone agrees memcpy() is the best way to do this.
static void blit_row_s32_opaque(SkPMColor* dst,
                                const SkPMColor* src,
                                int count,
                                U8CPU alpha) {
    SkASSERT(255 == alpha);
    memcpy(dst, src, count * sizeof(SkPMColor));
}

// We have SSE2, NEON, wasm SIMD128 and portable implementations of
// blit_row_s32_blend() and blit_row_s32a_blend(), and autovectorized forms below them.

// TODO(mtklein): can we do better in NEON than 2 pixels at a time?

#if SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_SSE2
    #include <emmintrin.h>
    #include <xmmintrin.h>

    static inline __m128i SkPMLerp_SSE2(const __m128i& src,
                                        const __m128i& dst,
                                        const unsigned src_scale) {
        // Computes dst + (((src - dst)*src_scale)>>8)
        const __m128i mask = _mm_set1_epi32(0x00FF00FF);

        // Unpack the 16x8-bit source into 2 8x16-bit splayed halves.
        __m128i src_rb = _mm_and_si128(mask, src);
        __m128i src_ag = _mm_srli_epi16(src, 8);
        __m128i dst_rb = _mm_and_si128(mask, dst);
        __m128i dst_ag = _mm_srli_epi16(dst, 8);

        // Compute scaled differences.
        __m128i diff_rb = _mm_sub_epi16(src_rb, dst_rb);
        __m128i diff_ag = _mm_sub_epi16(src_ag, dst_ag);
        __m128i s = _mm_set1_epi16(src_scale);
        diff_rb = _mm_mullo_epi16(diff_rb, s);
        diff_ag = _mm_mullo_epi16(diff_ag, s);

        // Pack the differences back together.
        diff_rb = _mm_srli_epi16(diff_rb, 8);
        diff_ag = _mm_andnot_si128(mask, diff_ag);
        __m128i diff = _mm_or_si128(diff_rb, diff_ag);

        // Add difference to destination.
        return _mm_add_epi8(dst, diff);
    }


    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m128i* src4 = (const __m128i*)src;
        __m128i* dst4 = (__m128i*)dst;

        while (count >= 4) {
            _mm_storeu_si128(dst4, SkPMLerp_SSE2(_mm_loadu_si128(src4),
                                                 _mm_loadu_si128(dst4),
                                                 SkAlpha255To256(alpha)));
            src4++;
            dst4++;
            count -= 4;
        }

        src = (const SkPMColor*)src4;
        dst = (      SkPMColor*)dst4;

        while (count-- > 0) {
            *dst = SkPMLerp(*src, *dst, SkAlpha255To256(alpha));
            src++;
            dst++;
        }
    }

    static inline __m128i SkBlendARGB32_SSE2(const __m128i& src,
                                             const __m128i& dst,
                                             const unsigned aa) {
        unsigned alpha = SkAlpha255To256(aa);
        __m128i src_scale = _mm_set1_epi16(alpha);
        // SkAlphaMulInv256(SkGetPackedA32(src), src_scale)
        __m128i dst_scale = _mm_srli_epi32(src, 24);
        // High words in dst_scale are 0, so it's safe to multiply with 16-bit src_scale.
        dst_scale = _mm_mullo_epi16(dst_scale, src_scale);
        dst_scale = _mm_sub_epi32(_mm_set1_epi32(0xFFFF), dst_scale);
        dst_scale = _mm_add_epi32(dst_scale, _mm_srli_epi32(dst_scale, 8));
        dst_scale = _mm_srli_epi32(dst_scale, 8);
        // Duplicate scales into 2x16-bit pattern per pixel.
        dst_scale = _mm_shufflelo_epi16(dst_scale, _MM_SHUFFLE(2, 2, 0, 0));
        dst_scale = _mm_shufflehi_epi16(dst_scale, _MM_SHUFFLE(2, 2, 0, 0));

        const __m128i mask = _mm_set1_epi32(0x00FF00FF);

        // Unpack the 16x8-bit source/destination into 2 8x16-bit splayed halves.
        __m128i src_rb = _mm_and_si128(mask, src);
        __m128i src_ag = _mm_srli_epi16(src, 8);
        __m128i dst_rb = _mm_and_si128(mask, dst);
        __m128i dst_ag = _mm_srli_epi16(dst, 8);

        // Scale them.
        src_rb = _mm_mullo_epi16(src_rb, src_scale);
        src_ag = _mm_mullo_epi16(src_ag, src_scale);
        dst_rb = _mm_mullo_epi16(dst_rb, dst_scale);
        dst_ag = _mm_mullo_epi16(dst_ag, dst_scale);

        // Add the scaled source and destination.
        dst_rb = _mm_add_epi16(src_rb, dst_rb);
        dst_ag = _mm_add_epi16(src_ag, dst_ag);

        // Unsplay the halves back together.
        dst_rb = _mm_srli_epi16(dst_rb, 8);
        dst_ag = _mm_andnot_si128(mask, dst_ag);
        return _mm_or_si128(dst_rb, dst_ag);
    }

    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m128i* src4 = (const __m128i*)src;
        __m128i* dst4 = (__m128i*)dst;

        while (count >= 4) {
            _mm_storeu_si128(dst4, SkBlendARGB32_SSE2(_mm_loadu_si128(src4),
                                                      _mm_loadu_si128(dst4),
                                                      alpha));
            src4++;
            dst4++;
            count -= 4;
        }

        src = (const SkPMColor*)src4;
        dst = (      SkPMColor*)dst4;

        while (count-- > 0) {
            *dst = SkBlendARGB32(*src, *dst, alpha);
            src++;
            dst++;
        }
    }

#elif defined(SK_ARM_HAS_NEON)
    #include <arm_neon.h>

    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);

        uint16_t src_scale = SkAlpha255To256(alpha);
        uint16_t dst_scale = 256 - src_scale;

        while (count >= 2) {
            uint8x8_t vsrc, vdst, vres;
            uint16x8_t vsrc_wide, vdst_wide;

            vsrc = vreinterpret_u8_u32(vld1_u32(src));
            vdst = vreinterpret_u8_u32(vld1_u32(dst));

            vsrc_wide = vmovl_u8(vsrc);
            vsrc_wide = vmulq_u16(vsrc_wide, vdupq_n_u16(src_scale));

            vdst_wide = vmull_u8(vdst, vdup_n_u8(dst_scale));

            vdst_wide += vsrc_wide;
            vres = vshrn_n_u16(vdst_wide, 8);

            vst1_u32(dst, vreinterpret_u32_u8(vres));

            src += 2;
            dst += 2;
            count -= 2;
        }

        if (count == 1) {
            uint8x8_t vsrc = vdup_n_u8(0), vdst = vdup_n_u8(0), vres;
            uint16x8_t vsrc_wide, vdst_wide;

            vsrc = vreinterpret_u8_u32(vld1_lane_u32(src, vreinterpret_u32_u8(vsrc), 0));
            vdst = vreinterpret_u8_u32(vld1_lane_u32(dst, vreinterpret_u32_u8(vdst), 0));

            vsrc_wide = vmovl_u8(vsrc);
            vsrc_wide = vmulq_u16(vsrc_wide, vdupq_n_u16(src_scale));
            vdst_wide = vmull_u8(vdst, vdup_n_u8(dst_scale));
            vdst_wide += vsrc_wide;
            vres = vshrn_n_u16(vdst_wide, 8);

            vst1_lane_u32(dst, vreinterpret_u32_u8(vres), 0);
        }
    }

    // Match the four-pixel SSE2 groups, including the full 17-bit
    // numerator in SkAlphaMulInv256 and the packed scalar remainder.
    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);
        static_assert(SK_A32_SHIFT == 24);
        const uint16_t srcScale = static_cast<uint16_t>(SkAlpha255To256(alpha));
        const uint16x8_t lowBytes = vdupq_n_u16(255);
        while (count >= 4) {
            const uint32x4_t source = vld1q_u32(src);
            const uint32x4_t target = vld1q_u32(dst);
            const uint32x4_t sa = vshrq_n_u32(source, 24);
            const uint32x4_t inverse = vmlsq_n_u32(vdupq_n_u32(0xffff), sa, srcScale);
            const uint32x4_t numerator = vsraq_n_u32(inverse, inverse, 8);
            const uint32x4_t scale = vshrq_n_u32(numerator, 8);
            const uint32x4_t paired = vorrq_u32(scale, vshlq_n_u32(scale, 16));
            const uint16x8_t dstScale = vreinterpretq_u16_u32(paired);

            const uint16x8_t s = vreinterpretq_u16_u32(source);
            const uint16x8_t d = vreinterpretq_u16_u32(target);
            const uint16x8_t srcRB = vmulq_n_u16(vandq_u16(s, lowBytes), srcScale);
            const uint16x8_t srcAG = vmulq_n_u16(vshrq_n_u16(s, 8), srcScale);
            const uint16x8_t rb = vmlaq_u16(srcRB, vandq_u16(d, lowBytes), dstScale);
            const uint16x8_t ag = vmlaq_u16(srcAG, vshrq_n_u16(d, 8), dstScale);
            const uint16x8_t result = vorrq_u16(vshrq_n_u16(rb, 8), vbicq_u16(ag, lowBytes));
            vst1q_u32(dst, vreinterpretq_u32_u16(result));
            src += 4;
            dst += 4;
            count -= 4;
        }
        for (int index = 0; index < count; ++index) {
            dst[index] = SkBlendARGB32(src[index], dst[index], alpha);
        }
    }

#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LASX
    #include <lasxintrin.h>

    static inline __m256i SkPMLerp_LASX(const __m256i& src,
                                        const __m256i& dst,
                                        const unsigned src_scale) {
        // Computes dst + (((src - dst)*src_scale)>>8)
        const __m256i mask = __lasx_xvreplgr2vr_w(0x00FF00FF);

        // Unpack the 16x16-bit source into 4 8x16-bit splayed halves.
        __m256i src_rb = __lasx_xvand_v(mask, src);
        __m256i src_ag = __lasx_xvsrli_h(src, 8);
        __m256i dst_rb = __lasx_xvand_v(mask, dst);
        __m256i dst_ag = __lasx_xvsrli_h(dst, 8);

        // Compute scaled differences.
        __m256i diff_rb = __lasx_xvsub_h(src_rb, dst_rb);
        __m256i diff_ag = __lasx_xvsub_h(src_ag, dst_ag);
        __m256i s = __lasx_xvreplgr2vr_h(src_scale);
        diff_rb = __lasx_xvmul_h(diff_rb, s);
        diff_ag = __lasx_xvmul_h(diff_ag, s);

        // Pack the differences back together.
        diff_rb = __lasx_xvsrli_h(diff_rb, 8);
        diff_ag = __lasx_xvandn_v(mask, diff_ag);
        __m256i diff = __lasx_xvor_v(diff_rb, diff_ag);

        // Add difference to destination.
        return __lasx_xvadd_b(dst, diff);
    }


    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m256i* src8 = (const __m256i*)src;
        __m256i* dst8 = (__m256i*)dst;

        while (count >= 8) {
            __lasx_xvst(SkPMLerp_LASX(__lasx_xvld(src8, 0),
                                      __lasx_xvld(dst8, 0),
                                      SkAlpha255To256(alpha)), dst8, 0);
            src8++;
            dst8++;
            count -= 8;
        }

        src = (const SkPMColor*)src8;
        dst = (      SkPMColor*)dst8;

        while (count-- > 0) {
            *dst = SkPMLerp(*src, *dst, SkAlpha255To256(alpha));
            src++;
            dst++;
        }
    }

    static inline __m256i SkBlendARGB32_LASX(const __m256i& src,
                                             const __m256i& dst,
                                             const unsigned aa) {
        unsigned alpha = SkAlpha255To256(aa);
        __m256i src_scale = __lasx_xvreplgr2vr_h(alpha);
        __m256i dst_scale = __lasx_xvsrli_w(src, 24);
        // High words in dst_scale are 0, so it's safe to multiply with 16-bit src_scale.
        dst_scale = __lasx_xvmul_h(dst_scale, src_scale);
        dst_scale = __lasx_xvsub_w(__lasx_xvreplgr2vr_w(0xFFFF), dst_scale);
        dst_scale = __lasx_xvadd_w(dst_scale, __lasx_xvsrli_w(dst_scale, 8));
        dst_scale = __lasx_xvsrli_w(dst_scale, 8);
        // Duplicate scales into 2x16-bit pattern per pixel.
        dst_scale = __lasx_xvshuf4i_h(dst_scale, 0xA0);

        const __m256i mask = __lasx_xvreplgr2vr_w(0x00FF00FF);

        // Unpack the 16x16-bit source/destination into 4 8x16-bit splayed halves.
        __m256i src_rb = __lasx_xvand_v(mask, src);
        __m256i src_ag = __lasx_xvsrli_h(src, 8);
        __m256i dst_rb = __lasx_xvand_v(mask, dst);
        __m256i dst_ag = __lasx_xvsrli_h(dst, 8);

        // Scale them.
        src_rb = __lasx_xvmul_h(src_rb, src_scale);
        src_ag = __lasx_xvmul_h(src_ag, src_scale);
        dst_rb = __lasx_xvmul_h(dst_rb, dst_scale);
        dst_ag = __lasx_xvmul_h(dst_ag, dst_scale);

        // Add the scaled source and destination.
        dst_rb = __lasx_xvadd_h(src_rb, dst_rb);
        dst_ag = __lasx_xvadd_h(src_ag, dst_ag);

        // Unsplay the halves back together.
        dst_rb = __lasx_xvsrli_h(dst_rb, 8);
        dst_ag = __lasx_xvandn_v(mask, dst_ag);
        return __lasx_xvor_v(dst_rb, dst_ag);
    }

    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m256i* src8 = (const __m256i*)src;
        __m256i* dst8 = (__m256i*)dst;

        while (count >= 8) {
            __lasx_xvst(SkBlendARGB32_LASX(__lasx_xvld(src8, 0),
                                           __lasx_xvld(dst8, 0),
                                           alpha), dst8, 0);
            src8++;
            dst8++;
            count -= 8;
        }

        src = (const SkPMColor*)src8;
        dst = (      SkPMColor*)dst8;

        while (count-- > 0) {
            *dst = SkBlendARGB32(*src, *dst, alpha);
            src++;
            dst++;
        }
    }

#elif SK_CPU_LSX_LEVEL >= SK_CPU_LSX_LEVEL_LSX
    #include <lsxintrin.h>

    static inline __m128i SkPMLerp_LSX(const __m128i& src,
                                       const __m128i& dst,
                                       const unsigned src_scale) {
        // Computes dst + (((src - dst)*src_scale)>>8)
        const __m128i mask = __lsx_vreplgr2vr_w(0x00FF00FF);

        // Unpack the 16x8-bit source into 2 8x16-bit splayed halves.
        __m128i src_rb = __lsx_vand_v(mask, src);
        __m128i src_ag = __lsx_vsrli_h(src, 8);
        __m128i dst_rb = __lsx_vand_v(mask, dst);
        __m128i dst_ag = __lsx_vsrli_h(dst, 8);

        // Compute scaled differences.
        __m128i diff_rb = __lsx_vsub_h(src_rb, dst_rb);
        __m128i diff_ag = __lsx_vsub_h(src_ag, dst_ag);
        __m128i s = __lsx_vreplgr2vr_h(src_scale);
        diff_rb = __lsx_vmul_h(diff_rb, s);
        diff_ag = __lsx_vmul_h(diff_ag, s);

        // Pack the differences back together.
        diff_rb = __lsx_vsrli_h(diff_rb, 8);
        diff_ag = __lsx_vandn_v(mask, diff_ag);
        __m128i diff = __lsx_vor_v(diff_rb, diff_ag);

        // Add difference to destination.
        return __lsx_vadd_b(dst, diff);
    }


    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m128i* src4 = (const __m128i*)src;
        __m128i* dst4 = (__m128i*)dst;

        while (count >= 4) {
            __lsx_vst(SkPMLerp_LSX(__lsx_vld(src4, 0),
                                   __lsx_vld(dst4, 0),
                                   SkAlpha255To256(alpha)), dst4, 0);
            src4++;
            dst4++;
            count -= 4;
        }

        src = (const SkPMColor*)src4;
        dst = (      SkPMColor*)dst4;

        while (count-- > 0) {
            *dst = SkPMLerp(*src, *dst, SkAlpha255To256(alpha));
            src++;
            dst++;
        }
    }

    static inline __m128i SkBlendARGB32_LSX(const __m128i& src,
                                            const __m128i& dst,
                                            const unsigned aa) {
        unsigned alpha = SkAlpha255To256(aa);
        __m128i src_scale = __lsx_vreplgr2vr_h(alpha);
        __m128i dst_scale = __lsx_vsrli_w(src, 24);
        // High words in dst_scale are 0, so it's safe to multiply with 16-bit src_scale.
        dst_scale = __lsx_vmul_h(dst_scale, src_scale);
        dst_scale = __lsx_vsub_w(__lsx_vreplgr2vr_w(0xFFFF), dst_scale);
        dst_scale = __lsx_vadd_w(dst_scale, __lsx_vsrli_w(dst_scale, 8));
        dst_scale = __lsx_vsrli_w(dst_scale, 8);
        // Duplicate scales into 2x16-bit pattern per pixel.
        dst_scale = __lsx_vshuf4i_h(dst_scale, 0xA0);

        const __m128i mask = __lsx_vreplgr2vr_w(0x00FF00FF);

        // Unpack the 16x8-bit source/destination into 2 8x16-bit splayed halves.
        __m128i src_rb = __lsx_vand_v(mask, src);
        __m128i src_ag = __lsx_vsrli_h(src, 8);
        __m128i dst_rb = __lsx_vand_v(mask, dst);
        __m128i dst_ag = __lsx_vsrli_h(dst, 8);

        // Scale them.
        src_rb = __lsx_vmul_h(src_rb, src_scale);
        src_ag = __lsx_vmul_h(src_ag, src_scale);
        dst_rb = __lsx_vmul_h(dst_rb, dst_scale);
        dst_ag = __lsx_vmul_h(dst_ag, dst_scale);

        // Add the scaled source and destination.
        dst_rb = __lsx_vadd_h(src_rb, dst_rb);
        dst_ag = __lsx_vadd_h(src_ag, dst_ag);

        // Unsplay the halves back together.
        dst_rb = __lsx_vsrli_h(dst_rb, 8);
        dst_ag = __lsx_vandn_v(mask, dst_ag);
        return __lsx_vor_v(dst_rb, dst_ag);
    }

    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);

        const __m128i* src4 = (const __m128i*)src;
        __m128i* dst4 = (__m128i*)dst;

        while (count >= 4) {
            __lsx_vst(SkBlendARGB32_LSX(__lsx_vld(src4, 0),
                                        __lsx_vld(dst4, 0),
                                        alpha), dst4, 0);
            src4++;
            dst4++;
            count -= 4;
        }

        src = (const SkPMColor*)src4;
        dst = (      SkPMColor*)dst4;

        while (count-- > 0) {
            *dst = SkBlendARGB32(*src, *dst, alpha);
            src++;
            dst++;
        }
    }

#elif defined(SK_CPU_WASM_SIMD128)
    #include <wasm_simd128.h>

    // stx: the SSE2 rows above in wasm SIMD128, operation for operation, so wasm writes x86-64's
    // bytes (wasm_v128_andnot(a, b) is a & ~b, the reverse of _mm_andnot_si128's order).
    static inline v128_t SkPMLerp_wasm128(v128_t src, v128_t dst, const unsigned src_scale) {
        // Computes dst + (((src - dst)*src_scale)>>8)
        const v128_t mask = wasm_i32x4_splat(0x00FF00FF);

        v128_t src_rb = wasm_v128_and(mask, src);
        v128_t src_ag = wasm_u16x8_shr(src, 8);
        v128_t dst_rb = wasm_v128_and(mask, dst);
        v128_t dst_ag = wasm_u16x8_shr(dst, 8);

        v128_t diff_rb = wasm_i16x8_sub(src_rb, dst_rb);
        v128_t diff_ag = wasm_i16x8_sub(src_ag, dst_ag);
        const v128_t s = wasm_i16x8_splat(static_cast<int16_t>(src_scale));
        diff_rb = wasm_i16x8_mul(diff_rb, s);
        diff_ag = wasm_i16x8_mul(diff_ag, s);

        diff_rb = wasm_u16x8_shr(diff_rb, 8);
        diff_ag = wasm_v128_andnot(diff_ag, mask);
        const v128_t diff = wasm_v128_or(diff_rb, diff_ag);

        return wasm_i8x16_add(dst, diff);
    }

    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);

        while (count >= 4) {
            wasm_v128_store(dst, SkPMLerp_wasm128(wasm_v128_load(src), wasm_v128_load(dst),
                                                  SkAlpha255To256(alpha)));
            src += 4;
            dst += 4;
            count -= 4;
        }

        while (count-- > 0) {
            *dst = SkPMLerp(*src, *dst, SkAlpha255To256(alpha));
            src++;
            dst++;
        }
    }

    static inline v128_t SkBlendARGB32_wasm128(v128_t src, v128_t dst, const unsigned aa) {
        const unsigned alpha = SkAlpha255To256(aa);
        const v128_t src_scale = wasm_i16x8_splat(static_cast<int16_t>(alpha));
        // SkAlphaMulInv256(SkGetPackedA32(src), src_scale)
        v128_t dst_scale = wasm_u32x4_shr(src, 24);
        // High words in dst_scale are 0, so it's safe to multiply with 16-bit src_scale.
        dst_scale = wasm_i16x8_mul(dst_scale, src_scale);
        dst_scale = wasm_i32x4_sub(wasm_i32x4_splat(0xFFFF), dst_scale);
        dst_scale = wasm_i32x4_add(dst_scale, wasm_u32x4_shr(dst_scale, 8));
        dst_scale = wasm_u32x4_shr(dst_scale, 8);
        // Duplicate scales into 2x16-bit pattern per pixel (_MM_SHUFFLE(2, 2, 0, 0) on each half).
        dst_scale = wasm_i16x8_shuffle(dst_scale, dst_scale, 0, 0, 2, 2, 4, 4, 6, 6);

        const v128_t mask = wasm_i32x4_splat(0x00FF00FF);

        v128_t src_rb = wasm_v128_and(mask, src);
        v128_t src_ag = wasm_u16x8_shr(src, 8);
        v128_t dst_rb = wasm_v128_and(mask, dst);
        v128_t dst_ag = wasm_u16x8_shr(dst, 8);

        src_rb = wasm_i16x8_mul(src_rb, src_scale);
        src_ag = wasm_i16x8_mul(src_ag, src_scale);
        dst_rb = wasm_i16x8_mul(dst_rb, dst_scale);
        dst_ag = wasm_i16x8_mul(dst_ag, dst_scale);

        dst_rb = wasm_i16x8_add(src_rb, dst_rb);
        dst_ag = wasm_i16x8_add(src_ag, dst_ag);

        dst_rb = wasm_u16x8_shr(dst_rb, 8);
        dst_ag = wasm_v128_andnot(dst_ag, mask);
        return wasm_v128_or(dst_rb, dst_ag);
    }

    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);

        while (count >= 4) {
            wasm_v128_store(dst, SkBlendARGB32_wasm128(wasm_v128_load(src), wasm_v128_load(dst),
                                                       alpha));
            src += 4;
            dst += 4;
            count -= 4;
        }

        while (count-- > 0) {
            *dst = SkBlendARGB32(*src, *dst, alpha);
            src++;
            dst++;
        }
    }

#else
    static void blit_row_s32_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                              U8CPU alpha) {
        SkASSERT(alpha <= 255);
        while (count-- > 0) {
            *dst = SkPMLerp(*src, *dst, SkAlpha255To256(alpha));
            src++;
            dst++;
        }
    }

    static void blit_row_s32a_blend_intrinsics(SkPMColor* dst, const SkPMColor* src, int count,
                                               U8CPU alpha) {
        SkASSERT(alpha <= 255);
        while (count-- > 0) {
            *dst = SkBlendARGB32(*src, *dst, alpha);
            src++;
            dst++;
        }
    }
#endif

// stx: the autovectorized forms (include/stx_skia/simd.hpp, Path). They give the intrinsics
// rows' bytes for every input on the same machine, and on wasm x86-64's. Four pixels are one
// 16-byte vector in clang's portable vectors; no intrinsic is named, and each target lowers the
// shuffles, extends and sixteen-bit multiplies to its own instructions. A loop over a pixel's four
// channels would vectorize across pixels instead, which needs a deinterleaving load that wasm
// lacks. Each row takes the layout measured fastest on wasm (2048x1536 rows, against the
// intrinsics).
using row_bytes = uint8_t __attribute__((ext_vector_type(16)));
using row_words = uint16_t __attribute__((ext_vector_type(16)));
using row_pixels = uint32_t __attribute__((ext_vector_type(4)));
using row_pairs = uint16_t __attribute__((ext_vector_type(8)));

// blit_row_s32_blend: every row above computes d + (((s - d)*scale mod 2^16) >> 8) in each byte,
// which is SkPMLerp's d + floor((s - d)*scale/256) (and NEON's (s*scale + d*(256 - scale)) >> 8),
// so one form serves every target. Each byte widens to its own sixteen-bit lane. The last
// count % 4 pixels take the same arithmetic one at a time. The sixteen-bit vectors stay inside
// the row: as a function's argument or result they would change the ABI on targets without AVX.
static void blit_row_s32_blend_autovec(SkPMColor* dst, const SkPMColor* src, int count,
                                       U8CPU alpha) {
    SkASSERT(alpha <= 255);
    const uint16_t scale = static_cast<uint16_t>(SkAlpha255To256(alpha));
    const row_words scales = scale;
    const int lanes = count - count % 4;
    for (int index = 0; index < lanes; index += 4) {
        row_bytes source;
        row_bytes target;
        std::memcpy(&source, src + index, sizeof(source));
        std::memcpy(&target, dst + index, sizeof(target));
        const row_words s16 = __builtin_convertvector(source, row_words);
        const row_words d16 = __builtin_convertvector(target, row_words);
        const row_words moved = (s16 - d16) * scales;
        const row_bytes blended = __builtin_convertvector(d16 + (moved >> 8), row_bytes);
        std::memcpy(dst + index, &blended, sizeof(blended));
    }
    for (int index = lanes; index < count; ++index) {
        uint8_t source[4];
        uint8_t target[4];
        uint8_t blended[4];
        std::memcpy(source, src + index, sizeof(source));
        std::memcpy(target, dst + index, sizeof(target));
        for (int channel = 0; channel < 4; ++channel) {
            const int difference = source[channel] - target[channel];
            const uint16_t moved = static_cast<uint16_t>(static_cast<uint32_t>(difference) * scale);
            blended[channel] = static_cast<uint8_t>(target[channel] + (moved >> 8));
        }
        std::memcpy(dst + index, blended, sizeof(blended));
    }
}

// blit_row_s32a_blend: the vector rows compute (s*alpha256 + d*dst_scale) mod 2^16 >> 8 in each
// byte, dst_scale being SkAlphaMulInv256(sa, alpha256). SSE2, NEON and wasm do so for each
// group of four and finish the row with SkBlendARGB32, whose 32-bit sums
// carry between channels where a source is not premultiplied.
//
// The layout is SSE2's: each pixel's red and blue, then its alpha and green, as two sixteen-bit
// lanes of one vector, and dst_scale computed once per pixel in 32-bit lanes, then copied into
// both of its sixteen-bit lanes.
static void blit_row_s32a_blend_autovec(SkPMColor* dst, const SkPMColor* src, int count,
                                        U8CPU alpha) {
    SkASSERT(alpha <= 255);
    static_assert(SK_A32_SHIFT == 24, "the vector form reads alpha from each pixel's top byte");
    const uint32_t src_scale = SkAlpha255To256(alpha);
    const row_pairs src_scales = static_cast<uint16_t>(src_scale);
    const row_pixels mask = 0x00FF00FFu;
    const int lanes = count - count % 4;
    for (int index = 0; index < lanes; index += 4) {
        row_pixels source;
        row_pixels target;
        std::memcpy(&source, src + index, sizeof(source));
        std::memcpy(&target, dst + index, sizeof(target));
        const row_pixels inverse = 0xFFFFu - (source >> 24) * src_scale;
        const row_pixels dst_scale = (inverse + (inverse >> 8)) >> 8;
        const row_pairs halves = __builtin_bit_cast(row_pairs, dst_scale);
        const row_pairs dst_scales = __builtin_shufflevector(halves, halves, 0, 0, 2, 2, 4, 4, 6, 6);
        const row_pairs rb = __builtin_bit_cast(row_pairs, source & mask) * src_scales +
                             __builtin_bit_cast(row_pairs, target & mask) * dst_scales;
        const row_pairs ag = (__builtin_bit_cast(row_pairs, source) >> 8) * src_scales +
                             (__builtin_bit_cast(row_pairs, target) >> 8) * dst_scales;
        const row_pixels blended = __builtin_bit_cast(row_pixels, rb >> 8) |
                                   (__builtin_bit_cast(row_pixels, ag) & ~mask);
        std::memcpy(dst + index, &blended, sizeof(blended));
    }
    for (int index = lanes; index < count; ++index) {
        dst[index] = SkBlendARGB32(src[index], dst[index], alpha);
    }
}

namespace {

// Whether this unit's rows run their autovectorized forms: chosen once, at the first
// SkBlitRow::Factory32, from stx_skia::simd::select_variant. 0 until chosen, then 1 for the
// intrinsics and 2 for the autovectorized forms; two first calls store the same value.
std::atomic<uint8_t> gRowForm{0};

bool autovectorized_rows() {
    uint8_t form = gRowForm.load(std::memory_order_relaxed);
    if (form == 0) {
        stx_skia::simd::Offer offer{};
        offer.autovectorized128 = true;
        const stx_skia::simd::Variant variant = stx_skia::simd::select_variant(offer);
        form = variant == stx_skia::simd::Variant::autovectorized128 ? 2 : 1;
        gRowForm.store(form, std::memory_order_relaxed);
    }
    const bool autovectorized = form == 2;
    return autovectorized;
}

}  // namespace

SkBlitRow::Proc32 SkBlitRow::Factory32(unsigned flags) {
    const bool autovectorized = autovectorized_rows();
    const SkBlitRow::Proc32 kProcs[] = {
        blit_row_s32_opaque,
        autovectorized ? blit_row_s32_blend_autovec : blit_row_s32_blend_intrinsics,
        nullptr,  // blit_row_s32a_opaque is in SkOpts
        autovectorized ? blit_row_s32a_blend_autovec : blit_row_s32a_blend_intrinsics
    };

    SkASSERT(flags < std::size(kProcs));
    flags &= std::size(kProcs) - 1;  // just to be safe

    return flags == Flags32::kSrcPixelAlpha_Flag32 ? SkOpts::blit_row_s32a_opaque : kProcs[flags];
}

void SkBlitRow::Color32(SkPMColor dst[], int count, SkPMColor color) {
    switch (SkGetPackedA32(color)) {
        case   0: /* Nothing to do */                  return;
        case 255: SkOpts::memset32(dst, color, count); return;
    }
    return SkOpts::blit_row_color32(dst, count, color);
}
