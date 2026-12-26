/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
// stx_skia: the autovectorized form of the row blitters at the build's baseline
// (include/stx_skia/simd.hpp, Path; docs/ISA_PROFILES.md, "SIMD paths"). It has the shape of
// SkBlitRow_opts_ml3.cpp: the kernel header's own includes come first, outside the region, so
// only the kernels in namespace autovec are compiled with every intrinsic gate hidden.
// cmake/prune.cmake compiles it where it exists, and SkBlitRow_opts.cpp installs it when
// select_variant names autovectorized128.
#include "include/private/SkFeatures.h"
#include "src/core/SkBlitRow.h"
#include "src/core/SkColorData.h"
#include "src/core/SkMSAN.h"
#include "src/core/SkOptsTargets.h"
#include "src/core/SkVx.h"

#include <cstring>

#if !defined(SK_ENABLE_OPTIMIZE_SIZE)

#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkBlitRow_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_BlitRow_autovec() {
        blit_row_color32 = autovec::blit_row_color32;
        blit_row_s32a_opaque = autovec::blit_row_s32a_opaque;
    }
}  // namespace SkOpts

#endif
