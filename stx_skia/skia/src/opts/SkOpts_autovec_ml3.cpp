/*
 * Copyright 2015 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
// stx_skia: instantiate the portable stage tables, keeping the shared
// headers outside the target region as in SkOpts_ml3.cpp.
#include "include/core/SkSpan.h"
#include "include/core/SkTypes.h"
#include "include/private/SkFeatures.h"
#include "include/private/SkMalloc.h"
#include "include/private/SkAttributes.h"
#include "include/private/SkTemplates.h"
#include "modules/skcms/skcms.h"
#include "src/core/SkOpts.h"
#include "src/core/SkOptsTargets.h"
#include "src/core/SkRasterPipeline.h"
#include "src/core/SkRasterPipelineOpContextTypes.h"
#include "src/shaders/SkPerlinNoiseShaderType.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

#if defined(SK_CPU_X86) && !defined(SK_ENABLE_OPTIMIZE_SIZE)

#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC_ML3
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkRasterPipeline_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_autovec_ml3() {
        raster_pipeline_lowp_stride  = SK_OPTS_NS::raster_pipeline_lowp_stride();
        raster_pipeline_highp_stride = SK_OPTS_NS::raster_pipeline_highp_stride();

    #define M(st) ops_highp[static_cast<size_t>(SkRasterPipelineOp::st)] =                     \
            reinterpret_cast<StageFn>(                                                       \
                    SK_OPTS_NS::kHighpStages[static_cast<size_t>(SkRasterPipelineOp::st)].stage);
        SK_RASTER_PIPELINE_OPS_ALL(M)
        just_return_highp = reinterpret_cast<StageFn>(SK_OPTS_NS::just_return);
        start_pipeline_highp = SK_OPTS_NS::start_pipeline;
    #undef M

    #define M(st) ops_lowp[static_cast<size_t>(SkRasterPipelineOp::st)] =                      \
            reinterpret_cast<StageFn>(SK_OPTS_NS::lowp::kLowpStages[                         \
                    static_cast<size_t>(SkRasterPipelineOp::st)].stage);
        SK_RASTER_PIPELINE_OPS_LOWP(M)
        just_return_lowp = reinterpret_cast<StageFn>(SK_OPTS_NS::lowp::just_return);
        start_pipeline_lowp = SK_OPTS_NS::lowp::start_pipeline;
    #undef M
    }
}  // namespace SkOpts

#endif
