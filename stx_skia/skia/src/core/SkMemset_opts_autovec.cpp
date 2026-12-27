/*
 * Copyright 2023 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#include "include/private/SkFeatures.h"
#include "src/core/SkOptsTargets.h"
#include "src/core/SkMemset.h"

#if !defined(SK_ENABLE_OPTIMIZE_SIZE)
#define SK_OPTS_TARGET SK_OPTS_TARGET_AUTOVEC
#include "src/opts/SkOpts_SetTarget.h"
#include "src/opts/SkMemset_opts.h"
#include "src/opts/SkOpts_RestoreTarget.h"

namespace SkOpts {
    void Init_Memset_autovec() {
        memset16 = autovec::memset16;
        memset32 = autovec::memset32;
        memset64 = autovec::memset64;
        rect_memset16 = autovec::rect_memset16;
        rect_memset32 = autovec::rect_memset32;
        rect_memset64 = autovec::rect_memset64;
    }
}  // namespace SkOpts
#endif
