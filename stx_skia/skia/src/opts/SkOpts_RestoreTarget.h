/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

// Include guards are intentionally omitted

#include "include/private/SkFeatures.h"
// stx: the target values. In a unit that does not include them every SK_OPTS_TARGET_* name
// would be 0 in #if, and DEFAULT would equal AUTOVEC.
#include "src/core/SkOptsTargets.h"

#if SK_OPTS_TARGET == SK_OPTS_TARGET_AUTOVEC || SK_OPTS_TARGET == SK_OPTS_TARGET_AUTOVEC_ML3

    // stx: undoes SkOpts_SetTarget.h's autovectorized region, restoring the saved macros to the
    // values they had (the levels by their named value).
    #if !defined(STX_SKIA_AUTOVEC)
        #error Include SkOpts_SetTarget before including SkOpts_RestoreTarget
    #endif
    #undef STX_SKIA_AUTOVEC
    #undef STX_SKIA_AUTOVEC_LANES
    #if defined(SK_OPTS_AUTOVEC_SAVED_X64_LEVEL)
        #define SK_CPU_X64_LEVEL SK_OPTS_AUTOVEC_SAVED_X64_LEVEL
    #endif
    #if defined(SK_OPTS_AUTOVEC_SAVED_LSX_LEVEL)
        #define SK_CPU_LSX_LEVEL SK_OPTS_AUTOVEC_SAVED_LSX_LEVEL
    #endif
    #if defined(SK_OLD_ARM_HAS_NEON)
        #define SK_ARM_HAS_NEON
        #undef SK_OLD_ARM_HAS_NEON
    #endif
    #if defined(SK_OLD_CPU_WASM_SIMD128)
        #define SK_CPU_WASM_SIMD128
        #undef SK_OLD_CPU_WASM_SIMD128
    #endif
    #if SK_OPTS_TARGET == SK_OPTS_TARGET_AUTOVEC_ML3
        #if defined(__clang__)
            #pragma clang attribute pop
        #elif defined(__GNUC__)
            #pragma GCC pop_options
        #endif
    #endif

#elif SK_OPTS_TARGET == SK_OPTS_TARGET_DEFAULT
    // Nothing to do here
#else

    #if !defined(SK_OLD_CPU_X64_LEVEL)
        #error Include SkOpts_SetTarget before including SkOpts_RestoreTarget
    #endif

    #undef SK_CPU_X64_LEVEL
    #define SK_CPU_X64_LEVEL SK_OLD_CPU_X64_LEVEL
    #undef SK_OLD_CPU_X64_LEVEL

    #if defined(__clang__)
        #pragma clang attribute pop
    #elif defined(__GNUC__)
        #pragma GCC pop_options
    #endif

#endif
