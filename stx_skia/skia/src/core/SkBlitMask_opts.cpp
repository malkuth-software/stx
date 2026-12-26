/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/private/SkFeatures.h"
#include "src/core/SkBlitMask.h"
#include "src/core/SkCpu.h"
#include "stx_skia/simd.hpp"
#include "src/core/SkOptsTargets.h"

#define SK_OPTS_TARGET SK_OPTS_TARGET_DEFAULT
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkBlitMask_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    DEFINE_DEFAULT(blit_mask_d32_a8);

    void Init_BlitMask_ssse3();
    void Init_BlitMask_autovec();

    static bool init() {
    #if defined(SK_ENABLE_OPTIMIZE_SIZE)
        // All Init_foo functions are omitted when optimizing for size
    #elif defined(STX_SKIA_SIMD_TIERS)
        // stx_skia's tiers and paths (include/stx_skia/simd.hpp; docs/ISA_PROFILES.md, "SIMD
        // paths"): the static defaults above are the baseline intrinsics, and the family's
        // autovec unit, where it exists (cmake/prune.cmake), the autovectorized form. These
        // kernels have no variant above the baseline. One form is installed, once.
        stx_skia::simd::Offer offer{};
        #if defined(STX_SKIA_AUTOVEC_BLITMASK)
            offer.autovectorized128 = true;
        #endif
        switch (stx_skia::simd::select_variant(offer)) {
        case stx_skia::simd::Variant::intrinsics128:
            break;
        case stx_skia::simd::Variant::intrinsics_avx2_fma:
            break;
        case stx_skia::simd::Variant::autovectorized128:
        #if defined(STX_SKIA_AUTOVEC_BLITMASK)
            Init_BlitMask_autovec();
        #endif
            break;
        case stx_skia::simd::Variant::autovectorized_avx2_fma:
            break;
        }
    #elif defined(SK_CPU_X86)
        #if SK_CPU_X64_LEVEL < SK_CPU_X64_LEVEL_SSSE3
            if (SkCpu::Supports(SkX64::SSSE3)) { Init_BlitMask_ssse3(); }
        #endif
    #endif
      return true;
    }

    void Init_BlitMask() {
        [[maybe_unused]] static bool gInitialized = init();
    }
}  // namespace SkOpts
