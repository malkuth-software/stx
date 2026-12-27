/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
// stx_skia: the autovectorized form of the mask blitter (include/stx_skia/simd.hpp, Path;
// docs/ISA_PROFILES.md, "SIMD paths"): SkBlitMask_opts.h's Sk4px kernels, with the NEON gate
// hidden. The kernel header's own includes come first, outside the region. cmake/prune.cmake
// compiles it where it exists, and SkBlitMask_opts.cpp installs it when select_variant names
// autovectorized128.
#include "include/private/SkFeatures.h"
#include "src/core/Sk4px.h"
#include "src/core/SkBlitMask.h"
#include "src/core/SkOptsTargets.h"

#if !defined(SK_ENABLE_OPTIMIZE_SIZE)

#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkBlitMask_opts.h"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_BlitMask_autovec() {
        blit_mask_d32_a8 = autovec::blit_mask_d32_a8;
    }
}  // namespace SkOpts

#endif
