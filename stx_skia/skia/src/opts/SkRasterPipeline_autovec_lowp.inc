/*
 * Copyright 2018 Google LLC
 * Copyright 2026 stx_skia contributors
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

// Keep the same fixed-point blend and Q15 rounding on every target.
SI U16 section_div255(U16 v) { return generic_div255(v); }
SI U16 section_div255_accurate(U16 v) { return generic_div255_accurate(v); }
SI F section_max_intr(F x, F y) { return x > y ? x : y; }
SI F section_min_intr(F x, F y) { return x < y ? x : y; }
SI I32 section_max_intr(I32 x, I32 y) { return generic_max_intr(x, y); }
SI I32 section_min_intr(I32 x, I32 y) { return generic_min_intr(x, y); }
SI U16 section_max_intr(U16 x, U16 y) { return generic_max_intr(x, y); }
SI U16 section_min_intr(U16 x, U16 y) { return generic_min_intr(x, y); }

SI F section_rcp_precise(F x) { return generic_rcp_precise(x); }
SI F section_sqrt(F x) { return __builtin_elementwise_sqrt(x); }
SI F section_floor(F x) {
    const F whole = cast<F>(bit_cast_lanes<I32>(trunc_(x)));
    const F result = whole - if_then_else(whole > x, F_(1), F_(0));
    return result;
}

SI I16 section_scaled_mult(I16 a, I16 b) { return generic_scaled_mult(a, b); }

template <typename D, typename T>
SI D section_gather(const T* ptr, U32 ix) {
    return generic_gather<D, T>(ptr, ix);
}
template <typename D, typename T>
SI D section_gather_unaligned(const T* ptr, U32 ix) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(ptr);
    D result{};
    SK_UNROLL
    for (size_t i = 0; i < N; ++i) result[i] = sk_unaligned_load<T>(bytes + ix[i]*sizeof(T));
    return result;
}

SI void section_from_8888(U32 rgba, U16* r, U16* g, U16* b, U16* a) {
    generic_from_8888(rgba, r, g, b, a);
}
SI void section_load_8888_(const uint32_t* ptr, U16* r, U16* g, U16* b, U16* a) {
    generic_load_8888_(ptr, r, g, b, a);
}
SI void section_store_8888_(uint32_t* ptr, U16 r, U16 g, U16 b, U16 a) {
    generic_store_8888_(ptr, r, g, b, a);
}
SI void section_load_88_(const uint16_t* ptr, U16* r, U16* g) {
    generic_load_88_(ptr, r, g);
}
SI void section_store_88_(uint16_t* ptr, U16 r, U16 g) {
    generic_store_88_(ptr, r, g);
}
SI void section_gradient_lookup(const SkRasterPipelineContexts::GradientCtx* c, U32 idx, F t,
                                U16* r, U16* g, U16* b, U16* a) {
    // A run inside one interval shares all eight coefficients. Reduce
    // the XOR of every index with the first to detect that case, even
    // when the positions are not monotone. Keep each lane's own t.
    const uint32_t stop = idx[0];
    if (stop < (*c).stopCount && __builtin_reduce_or(idx ^ stop) == 0) {
        const F red = mad(t, (*c).factors[0][stop], (*c).biases[0][stop]);
        const F green = mad(t, (*c).factors[1][stop], (*c).biases[1][stop]);
        const F blue = mad(t, (*c).factors[2][stop], (*c).biases[2][stop]);
        const F alpha = mad(t, (*c).factors[3][stop], (*c).biases[3][stop]);
        round_F_to_U16(red, green, blue, alpha, r, g, b, a);
        return;
    }
    generic_gradient_lookup(c, idx, t, r, g, b, a);
}
