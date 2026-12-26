/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
// stx_skia: the autovectorized form of the row blitters under the avx2_fma target, x86-64 only
// (include/stx_skia/simd.hpp, Path; docs/ISA_PROFILES.md, "SIMD paths"). It has the shape of
// SkBlitRow_opts_ml3.cpp: the kernel header's own includes come first, outside the region, so
// only the kernels in namespace autovec_ml3 carry the AVX2 target, every intrinsic gate hidden.
// cmake/prune.cmake compiles it where it exists on x86-64, and SkBlitRow_opts.cpp installs it
// when select_variant names autovectorized_avx2_fma.
#include "include/private/SkFeatures.h"
#include "src/core/SkBlitRow.h"
#include "src/core/SkColorData.h"
#include "src/core/SkMSAN.h"
#include "src/core/SkOptsTargets.h"
#include "src/core/SkVx.h"

#include <cstring>

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(SK_ENABLE_OPTIMIZE_SIZE)

#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC_ML3
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkBlitRow_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_BlitRow_autovec_ml3() {
        blit_row_color32 = autovec_ml3::blit_row_color32;
        blit_row_s32a_opaque = autovec_ml3::blit_row_s32a_opaque;
    }
}  // namespace SkOpts

#endif
