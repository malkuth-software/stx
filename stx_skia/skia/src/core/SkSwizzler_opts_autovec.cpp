/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
// stx_skia: the autovectorized swizzlers at the build's baseline (include/stx_skia/simd.hpp,
// Path::autovectorized; docs/ISA_PROFILES.md, "SIMD paths"). Derived from
// SkSwizzler_opts_ml3.cpp. The kernel file's own includes come first, outside the target
// region; inside it no intrinsic level is defined, so every kernel in namespace autovec is
// the portable code or its STX_SKIA_AUTOVEC block, which the compiler vectorizes.
#include "include/private/SkFeatures.h"
#include "src/core/SkColorData.h"
#include "src/core/SkOptsTargets.h"
#include "src/core/SkSwizzlePriv.h"
#include "src/core/SkUtils.h"
#include "src/core/SkVx.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#if !defined(SK_ENABLE_OPTIMIZE_SIZE)

#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC
#include "src/opts/SkOpts_SetTarget.h"

#include "src/opts/SkSwizzler_opts.inc"  // IWYU pragma: keep

#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_Swizzler_autovec() {
        RGBA_to_BGRA = autovec::RGBA_to_BGRA;
        RGBA_to_rgbA = autovec::RGBA_to_rgbA;
        RGBA_to_bgrA = autovec::RGBA_to_bgrA;
        rgbA_to_RGBA = autovec::rgbA_to_RGBA;
        rgbA_to_BGRA = autovec::rgbA_to_BGRA;
        RGB_to_RGB1 = autovec::RGB_to_RGB1;
        RGB_to_BGR1 = autovec::RGB_to_BGR1;
        gray_to_RGB1 = autovec::gray_to_RGB1;
        grayA_to_RGBA = autovec::grayA_to_RGBA;
        grayA_to_rgbA = autovec::grayA_to_rgbA;
        inverted_CMYK_to_RGB1 = autovec::inverted_CMYK_to_RGB1;
        inverted_CMYK_to_BGR1 = autovec::inverted_CMYK_to_BGR1;
    }
}  // namespace SkOpts

#endif
