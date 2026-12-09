#pragma once
// SkDashPathEffect::Make returns SkDashPathEffectResult and SkDashPath::CheckDashPath names a
// rejection; effect_of and dash_valid give the effect and whether the dash is accepted, for a
// test that only dashes.

#include "include/effects/SkDashPathEffect.h"
#include "src/utils/SkDashPathPriv.h"

#include <utility>

inline sk_sp<SkPathEffect> effect_of(SkDashPathEffectResult made) {
    sk_sp<SkPathEffect> effect = std::move(made.effect);
    return effect;
}
inline bool dash_valid(SkScalar phase, SkSpan<const SkScalar> intervals) {
    const bool valid = SkDashPath::CheckDashPath(phase, intervals) == SkDashRejection::kNone;
    return valid;
}
