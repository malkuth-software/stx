/*
 * Copyright 2015 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include "src/core/SkOpts.h"

#include "include/private/SkFeatures.h"
#include "src/core/SkCpu.h"
#include "src/core/SkOptsTargets.h"
#include "stx_skia/simd.hpp"

#define SK_OPTS_TARGET SK_OPTS_TARGET_DEFAULT
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkRasterPipeline_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    // Define default function pointer values here...
    // If our global compile options are set high enough, these defaults might even be
    // CPU-specialized, e.g. a typical x86-64 machine might start with SSE2 defaults.
    // They'll still get a chance to be replaced with even better ones, e.g. using SSE4.1.
    size_t raster_pipeline_lowp_stride  = SK_OPTS_NS::raster_pipeline_lowp_stride();
    size_t raster_pipeline_highp_stride = SK_OPTS_NS::raster_pipeline_highp_stride();

    // The kernel header's stage tables are in SkRasterPipelineOp order; each entry's typed stage
    // is erased to StageFn here.
#define M(st) reinterpret_cast<StageFn>(                                                          \
        SK_OPTS_NS::kHighpStages[static_cast<size_t>(SkRasterPipelineOp::st)].stage),
    StageFn ops_highp[] = { SK_RASTER_PIPELINE_OPS_ALL(M) };
    StageFn just_return_highp = reinterpret_cast<StageFn>(SK_OPTS_NS::just_return);
    void (*start_pipeline_highp)(size_t, size_t, size_t, size_t, SkRasterPipelineStage*,
                                 SkSpan<SkRasterPipelineContexts::MemoryCtxPatch>) =
            SK_OPTS_NS::start_pipeline;
#undef M

#define M(st) reinterpret_cast<StageFn>(                                                          \
        SK_OPTS_NS::lowp::kLowpStages[static_cast<size_t>(SkRasterPipelineOp::st)].stage),
    StageFn ops_lowp[] = { SK_RASTER_PIPELINE_OPS_LOWP(M) };
    StageFn just_return_lowp = reinterpret_cast<StageFn>(SK_OPTS_NS::lowp::just_return);
    void (*start_pipeline_lowp)(size_t, size_t, size_t, size_t, SkRasterPipelineStage*,
                                SkSpan<SkRasterPipelineContexts::MemoryCtxPatch>) =
            SK_OPTS_NS::lowp::start_pipeline;
#undef M

    // Each Init_foo() is defined in src/opts/SkOpts_foo.cpp.
    void Init_ml3();
    void Init_ml4();
    void Init_lasx();
    void Init_autovec();
    void Init_autovec_ml3();

    static bool init() {
    #if defined(SK_ENABLE_OPTIMIZE_SIZE)
        // All Init_foo functions are omitted when optimizing for size
    #elif defined(STX_SKIA_SIMD_TIERS)
        // stx_skia's tiers and paths (include/stx_skia/simd.hpp; docs/ISA_PROFILES.md, "SIMD
        // paths"): the static defaults above are the baseline intrinsics; CMake compiled the
        // avx2_fma units on x86-64 baseline builds and each family's autovec units that exist
        // (cmake/prune.cmake). One form is installed, once.
        stx_skia::simd::Offer offer{};
        #if defined(STX_SKIA_ML3_UNITS)
            offer.intrinsics_avx2_fma = true;
        #endif
        #if defined(STX_SKIA_AUTOVEC_RP)
            offer.autovectorized128 = true;
        #endif
        #if defined(STX_SKIA_AUTOVEC_ML3_RP)
            offer.autovectorized_avx2_fma = true;
        #endif
        switch (stx_skia::simd::select_variant(offer)) {
        case stx_skia::simd::Variant::intrinsics128:
            break;
        case stx_skia::simd::Variant::intrinsics_avx2_fma:
        #if defined(STX_SKIA_ML3_UNITS)
            Init_ml3();
        #endif
            break;
        case stx_skia::simd::Variant::autovectorized128:
        #if defined(STX_SKIA_AUTOVEC_RP)
            Init_autovec();
        #endif
            break;
        case stx_skia::simd::Variant::autovectorized_avx2_fma:
        #if defined(STX_SKIA_AUTOVEC_ML3_RP)
            Init_autovec_ml3();
        #endif
            break;
        }
    #elif defined(SK_CPU_X86)
        #if SK_CPU_X64_LEVEL < SK_CPU_X64_LEVEL_AVX2
            if (SkCpu::Supports(SkX64::ML3)) { Init_ml3(); }
        #endif

        #if (SK_CPU_X64_LEVEL < SK_CPU_X64_LEVEL_ML4)
            // TODO(kjlubick): Remove the SK_ENABLE_AVX512_OPTS flag in favor of the disable one
            #if defined(SK_ENABLE_AVX512_OPTS) && !defined(SK_DISABLE_AVX512_OPTS)
                if (SkCpu::Supports(SkX64::ML4)) { Init_ml4(); }
            #endif
        #endif

    #elif defined(SK_CPU_LOONGARCH)
        #if SK_CPU_LSX_LEVEL < SK_CPU_LSX_LEVEL_LASX
            if (SkCpu::Supports(SkLoongArch::ASX)) { Init_lasx(); }
        #endif
    #endif
        return true;
    }

    void Init() {
        [[maybe_unused]] static bool gInitialized = init();
    }
}  // namespace SkOpts
