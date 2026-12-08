#pragma once
// SkMaskFilter::MakeBlur returns SkBlurMaskFilterResult; filter_of gives its filter, for a test
// that only draws with the blur.

#include "include/core/SkMaskFilter.h"

#include <utility>

inline sk_sp<SkMaskFilter> filter_of(SkBlurMaskFilterResult made) {
    sk_sp<SkMaskFilter> filter = std::move(made.filter);
    return filter;
}
