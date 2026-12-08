#pragma once
// peekPixels returns std::optional<SkPixmap>; peek_pixels names that for the tests that read
// pixels.

#include "include/core/SkPixmap.h"

#include <optional>

template <typename Source>
std::optional<SkPixmap> peek_pixels(Source& source) {
    return source.peekPixels();
}
