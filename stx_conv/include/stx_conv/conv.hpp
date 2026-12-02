#pragma once
// stx_conv's result codes, which its CONV surface (surface.hpp) reports. The
// 1-D plans, profiles and workspaces, the image resize, the stream and the
// kernel collection that this header and its siblings declared moved to
// deprecated_code (STXC J9, "replaced by stxlib::conv").

#include <limits>

namespace stx_conv {
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559
              && std::numeric_limits<double>::digits == 53);

enum class Status { ok, invalid_shape, insufficient_storage, overlap, nonfinite_input,
                    input_out_of_range, unprepared_profile, numerical_failure };
} // namespace stx_conv
