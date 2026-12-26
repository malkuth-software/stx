/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/private/SkFeatures.h"
#include "src/core/SkCpu.h"
#include "src/core/SkOptsTargets.h"
#include "stx_skia/simd.hpp"
#include "src/core/SkMemset.h"

#define SK_OPTS_TARGET SK_OPTS_TARGET_DEFAULT
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkMemset_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    DEFINE_DEFAULT(memset16);
    DEFINE_DEFAULT(memset32);
    DEFINE_DEFAULT(memset64);

    DEFINE_DEFAULT(rect_memset16);
    DEFINE_DEFAULT(rect_memset32);
    DEFINE_DEFAULT(rect_memset64);

    void Init_Memset_avx();
    void Init_Memset_erms();
    void Init_Memset_autovec();

    static bool init() {
    #if defined(SK_ENABLE_OPTIMIZE_SIZE)
        // All Init_foo functions are omitted when optimizing for size
    #elif defined(STX_SKIA_SIMD_TIERS)
        // stx_skia's tiers and paths (include/stx_skia/simd.hpp; docs/ISA_PROFILES.md, "SIMD
        // paths"): the static defaults above are the baseline intrinsics, and the family's
        // autovec unit, where it exists (cmake/prune.cmake), the autovectorized form. These
        // kernels have no variant above the baseline. One form is installed, once.
        stx_skia::simd::Offer offer{};
        #if defined(STX_SKIA_AUTOVEC_MEMSET)
            offer.autovectorized128 = true;
        #endif
        switch (stx_skia::simd::select_variant(offer)) {
        case stx_skia::simd::Variant::intrinsics128:
            break;
        case stx_skia::simd::Variant::intrinsics_avx2_fma:
            break;
        case stx_skia::simd::Variant::autovectorized128:
        #if defined(STX_SKIA_AUTOVEC_MEMSET)
            Init_Memset_autovec();
        #endif
            break;
        case stx_skia::simd::Variant::autovectorized_avx2_fma:
            break;
        }
    #elif defined(SK_CPU_X86)
        #if SK_CPU_X64_LEVEL < SK_CPU_X64_LEVEL_AVX
            if (SkCpu::Supports(SkX64::AVX)) { Init_Memset_avx(); }
        #endif

        if (SkCpu::Supports(SkX64::ERMS)) { Init_Memset_erms(); }
    #endif
        return true;
    }

    void Init_Memset() {
        [[maybe_unused]] static bool gInitialized = init();
    }
}  // namespace SkOpts
