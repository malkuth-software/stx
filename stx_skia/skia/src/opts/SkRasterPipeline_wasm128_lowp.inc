// The lowp section hooks of SkRasterPipeline_opts.h for wasm SIMD128 (SKRP_CPU_WASM128): 8
// lanes, a U16 in one v128_t and an F, I32 or U32 in two. Included at the end of namespace
// lowp, so it includes no header. Each hook gives the x86-64 SSE2 lowp stages' bits: where
// those stages call the highp section per half (min_intr and max_intr on F, rcp_precise,
// sqrt_), the hook calls this target's highp section per half; where they run the generic
// form, the hook either calls generic_<name> (its wasm code is already one SIMD128 operation
// per step) or reproduces it with byte shuffles, which move the same bits.

SI v128_t bits128(U16 v) { return bit_cast_lanes<v128_t>(v); }
SI v128_t bits128(I16 v) { return bit_cast_lanes<v128_t>(v); }

// div255 and div255_accurate: the generic forms are an i16x8.add and a u16x8.shr per step.
SI U16 section_div255(U16 v) { return generic_div255(v); }
SI U16 section_div255_accurate(U16 v) { return generic_div255_accurate(v); }

// F as the SSE2 stages compute it, _mm_max_ps and _mm_min_ps per half: the highp section's
// max and min. The integer forms are exact, so u16x8 and i32x4 max and min give the generic
// form's bits.
SI F section_max_intr(F x, F y) {
    SK_OPTS_NS::F xLo;
    SK_OPTS_NS::F xHi;
    SK_OPTS_NS::F yLo;
    SK_OPTS_NS::F yHi;
    split(x, &xLo, &xHi);
    split(y, &yLo, &yHi);
    return join<F>(SK_OPTS_NS::max(xLo, yLo), SK_OPTS_NS::max(xHi, yHi));
}
SI F section_min_intr(F x, F y) {
    SK_OPTS_NS::F xLo;
    SK_OPTS_NS::F xHi;
    SK_OPTS_NS::F yLo;
    SK_OPTS_NS::F yHi;
    split(x, &xLo, &xHi);
    split(y, &yLo, &yHi);
    return join<F>(SK_OPTS_NS::min(xLo, yLo), SK_OPTS_NS::min(xHi, yHi));
}
SI I32 section_max_intr(I32 x, I32 y) {
    SK_OPTS_NS::I32 xLo;
    SK_OPTS_NS::I32 xHi;
    SK_OPTS_NS::I32 yLo;
    SK_OPTS_NS::I32 yHi;
    split(x, &xLo, &xHi);
    split(y, &yLo, &yHi);
    return join<I32>(SK_OPTS_NS::max(xLo, yLo), SK_OPTS_NS::max(xHi, yHi));
}
SI I32 section_min_intr(I32 x, I32 y) {
    SK_OPTS_NS::I32 xLo;
    SK_OPTS_NS::I32 xHi;
    SK_OPTS_NS::I32 yLo;
    SK_OPTS_NS::I32 yHi;
    split(x, &xLo, &xHi);
    split(y, &yLo, &yHi);
    return join<I32>(SK_OPTS_NS::min(xLo, yLo), SK_OPTS_NS::min(xHi, yHi));
}
SI U16 section_max_intr(U16 x, U16 y) {
    return bit_cast_lanes<U16>(wasm_u16x8_max(bits128(x), bits128(y)));
}
SI U16 section_min_intr(U16 x, U16 y) {
    return bit_cast_lanes<U16>(wasm_u16x8_min(bits128(x), bits128(y)));
}

SI F section_rcp_precise(F x) {
    SK_OPTS_NS::F lo;
    SK_OPTS_NS::F hi;
    split(x, &lo, &hi);
    return join<F>(SK_OPTS_NS::rcp_precise(lo), SK_OPTS_NS::rcp_precise(hi));
}

SI F section_sqrt(F x) {
    SK_OPTS_NS::F lo;
    SK_OPTS_NS::F hi;
    split(x, &lo, &hi);
    return join<F>(SK_OPTS_NS::sqrt_(lo), SK_OPTS_NS::sqrt_(hi));
}

// The x86 stages' generic floor converts through cvttps2dq, which is the highp section's
// floor_ (NaN and out-of-range lanes included).
SI F section_floor(F x) {
    SK_OPTS_NS::F lo;
    SK_OPTS_NS::F hi;
    split(x, &lo, &hi);
    return join<F>(SK_OPTS_NS::floor_(lo), SK_OPTS_NS::floor_(hi));
}

// The generic form, (a*b + 2^14) >> 15 truncated to 16 bits, is i16x8.q15mulr_sat_s except at
// a == b == -32768, where the generic form wraps to -32768 and q15mulr saturates to 32767.
// That one lane is flipped back: 32767 ^ 0xFFFF is -32768.
SI I16 section_scaled_mult(I16 a, I16 b) {
    v128_t product = wasm_i16x8_q15mulr_sat(bits128(a), bits128(b));
    v128_t lowest = wasm_i16x8_splat(INT16_MIN);
    v128_t both = wasm_v128_and(wasm_i16x8_eq(bits128(a), lowest),
                                wasm_i16x8_eq(bits128(b), lowest));
    return bit_cast_lanes<I16>(wasm_v128_xor(product, both));
}

// wasm SIMD128 has no gather instruction.
template <typename V, typename T>
SI V section_gather(const T* ptr, U32 ix) {
    return generic_gather<V, T>(ptr, ix);
}
template <typename V, typename T>
SI V section_gather_unaligned(const T* ptr, U32 ix) {
    return generic_gather_unaligned<V, T>(ptr, ix);
}

// Bytes 0, 1, 2 and 3 of each pixel, widened to 16 bits: the generic form's masks and shifts,
// as two byte shuffles and four widenings.
SI void section_from_8888(U32 rgba, U16* r, U16* g, U16* b, U16* a) {
    v128_t _0123;
    v128_t _4567;
    split(rgba, &_0123, &_4567);
    v128_t rg = wasm_i8x16_shuffle(_0123, _4567, 0, 4, 8, 12, 16, 20, 24, 28,
                                                 1, 5, 9, 13, 17, 21, 25, 29);
    v128_t ba = wasm_i8x16_shuffle(_0123, _4567, 2, 6, 10, 14, 18, 22, 26, 30,
                                                 3, 7, 11, 15, 19, 23, 27, 31);
    *r = bit_cast_lanes<U16>(wasm_u16x8_extend_low_u8x16(rg));
    *g = bit_cast_lanes<U16>(wasm_u16x8_extend_high_u8x16(rg));
    *b = bit_cast_lanes<U16>(wasm_u16x8_extend_low_u8x16(ba));
    *a = bit_cast_lanes<U16>(wasm_u16x8_extend_high_u8x16(ba));
}

SI void section_load_8888_(const uint32_t* ptr, U16* r, U16* g, U16* b, U16* a) {
    section_from_8888(load<U32>(ptr), r, g, b, a);
}

// Each channel clamped to 255, then the bytes interleaved: the generic form's shifts and ors.
SI void section_store_8888_(uint32_t* ptr, U16 r, U16 g, U16 b, U16 a) {
    v128_t limit = wasm_i16x8_splat(255);
    v128_t rg = wasm_u8x16_narrow_i16x8(wasm_u16x8_min(bits128(r), limit),
                                        wasm_u16x8_min(bits128(g), limit));
    v128_t ba = wasm_u8x16_narrow_i16x8(wasm_u16x8_min(bits128(b), limit),
                                        wasm_u16x8_min(bits128(a), limit));
    wasm_v128_store(ptr + 0, wasm_i8x16_shuffle(rg, ba, 0, 8, 16, 24, 1, 9, 17, 25,
                                                        2, 10, 18, 26, 3, 11, 19, 27));
    wasm_v128_store(ptr + 4, wasm_i8x16_shuffle(rg, ba, 4, 12, 20, 28, 5, 13, 21, 29,
                                                        6, 14, 22, 30, 7, 15, 23, 31));
}

// load_88_ and store_88_: the generic forms are a v128.and and a u16x8.shr, and two u16x8.min,
// an i16x8.shl and a v128.or.
SI void section_load_88_(const uint16_t* ptr, U16* r, U16* g) { generic_load_88_(ptr, r, g); }
SI void section_store_88_(uint16_t* ptr, U16 r, U16 g) { generic_store_88_(ptr, r, g); }

// Up to 8 stops: the factors and biases of each lane's stop are looked up with byte swizzles
// from the two v128_t of each table, which SkGradientBaseShader pads to at least 8 floats
// (kMaxRegisterSize). Byte index 4*idx + k reads byte k of float idx; i8x16.swizzle gives 0
// for an index of 16 or more, so the two lookups combine with an or. More stops take the
// generic gather.
SI SK_OPTS_NS::F lookup8(const float* table, v128_t lowIndex, v128_t highIndex) {
    v128_t _0123 = wasm_v128_load(table + 0);
    v128_t _4567 = wasm_v128_load(table + 4);
    v128_t found = wasm_v128_or(wasm_i8x16_swizzle(_0123, lowIndex),
                                wasm_i8x16_swizzle(_4567, highIndex));
    return bit_cast_lanes<SK_OPTS_NS::F>(found);
}
SI F lookup8(const float* table, v128_t lowIndex0, v128_t highIndex0, v128_t lowIndex1,
             v128_t highIndex1) {
    return join<F>(lookup8(table, lowIndex0, highIndex0), lookup8(table, lowIndex1, highIndex1));
}
SI void section_gradient_lookup(const SkRasterPipelineContexts::GradientCtx* c, U32 idx, F t,
                                U16* r, U16* g, U16* b, U16* a) {
    if ((*c).stopCount > 8) {
        generic_gradient_lookup(c, idx, t, r, g, b, a);
        return;
    }
    v128_t idx0;
    v128_t idx1;
    split(idx, &idx0, &idx1);
    v128_t bytes = wasm_i32x4_splat(0x04040404);
    v128_t offsets = wasm_i32x4_splat(0x03020100);
    v128_t sixteen = wasm_i8x16_splat(16);
    v128_t low0 = wasm_i32x4_add(wasm_i32x4_mul(idx0, bytes), offsets);
    v128_t low1 = wasm_i32x4_add(wasm_i32x4_mul(idx1, bytes), offsets);
    v128_t high0 = wasm_i8x16_sub(low0, sixteen);
    v128_t high1 = wasm_i8x16_sub(low1, sixteen);
    F fr = lookup8((*c).factors[0], low0, high0, low1, high1);
    F fg = lookup8((*c).factors[1], low0, high0, low1, high1);
    F fb = lookup8((*c).factors[2], low0, high0, low1, high1);
    F fa = lookup8((*c).factors[3], low0, high0, low1, high1);
    F br = lookup8((*c).biases[0], low0, high0, low1, high1);
    F bg = lookup8((*c).biases[1], low0, high0, low1, high1);
    F bb = lookup8((*c).biases[2], low0, high0, low1, high1);
    F ba = lookup8((*c).biases[3], low0, high0, low1, high1);
    round_F_to_U16(mad(t, fr, br),
                   mad(t, fg, bg),
                   mad(t, fb, bb),
                   mad(t, fa, ba),
                   r,g,b,a);
}
