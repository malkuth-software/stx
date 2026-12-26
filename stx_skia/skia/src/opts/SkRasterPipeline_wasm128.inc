// The highp section of SkRasterPipeline_opts.h for wasm SIMD128 (SKRP_CPU_WASM128): 4 lanes,
// included inside namespace SK_OPTS_NS, so it includes no header (<wasm_simd128.h> comes from
// the header block). It defines the SSE2 section's list and gives the x86-64 SSE2 section's
// bits (SKRP_CPU_SSE2, the vector128 profile):
// - min and max are _mm_min_ps and _mm_max_ps (a < b ? a : b and a > b ? a : b), which are
//   f32x4.pmin and f32x4.pmax with the operands swapped. f32x4.min and f32x4.max differ from
//   them for NaN and for zeros of opposite sign.
// - iround, round, trunc_, floor_, ceil_ and the integer division give 0x80000000 for NaN and
//   out-of-range lanes, as cvtps2dq, cvttps2dq and cvttpd2dq do; wasm's own conversions
//   saturate, and give 0 for NaN.
// - mad and nmad multiply, then add: wasm SIMD128 has no fused multiply-add outside relaxed
//   SIMD, whose results depend on the engine.
// - Reciprocals and square roots are IEEE division and f32x4.sqrt, as on x86.
// Derived from the SSE2 section (Copyright 2018 Google LLC; the BSD-style licence in
// LICENSE-Skia).

template <typename T> using V = Vec<4, T>;
using F   = V<float   >;
using I32 = V< int32_t>;
using U64 = V<uint64_t>;
using U32 = V<uint32_t>;
using U16 = V<uint16_t>;
using U8  = V<uint8_t >;

// A 128-bit lane vector's bits as v128_t, and back.
template <typename T>
SI v128_t bits128(T v) { return bit_cast_lanes<v128_t>(v); }
template <typename T>
SI T lanes128(v128_t v) { return bit_cast_lanes<T>(v); }

// A 64-bit lane vector (U16 at 4 lanes) in the low half of a v128_t, the high half zero; and
// the low half back.
SI v128_t low_bits128(U16 v) { return wasm_i64x2_make(bit_cast_lanes<int64_t>(v), 0); }
SI U16 low_u16(v128_t v) { return bit_cast_lanes<U16>(wasm_i64x2_extract_lane(v, 0)); }
SI U16 high_u16(v128_t v) { return bit_cast_lanes<U16>(wasm_i64x2_extract_lane(v, 1)); }

SI F if_then_else(I32 c, F t, F e) {
    return lanes128<F>(wasm_v128_bitselect(bits128(t), bits128(e), bits128(c)));
}
SI I32 if_then_else(I32 c, I32 t, I32 e) {
    return lanes128<I32>(wasm_v128_bitselect(bits128(t), bits128(e), bits128(c)));
}

// pmin(b, a) is a < b ? a : b, and pmax(b, a) is a > b ? a : b.
SI F   min(F a, F b)     { return lanes128<F>(wasm_f32x4_pmin(bits128(b), bits128(a))); }
SI F   max(F a, F b)     { return lanes128<F>(wasm_f32x4_pmax(bits128(b), bits128(a))); }
SI I32 min(I32 a, I32 b) { return lanes128<I32>(wasm_i32x4_min(bits128(a), bits128(b))); }
SI U32 min(U32 a, U32 b) { return lanes128<U32>(wasm_u32x4_min(bits128(a), bits128(b))); }
SI I32 max(I32 a, I32 b) { return lanes128<I32>(wasm_i32x4_max(bits128(a), bits128(b))); }
SI U32 max(U32 a, U32 b) { return lanes128<U32>(wasm_u32x4_max(bits128(a), bits128(b))); }

SI F   mad(F f, F m, F a)  { return a+f*m; }
SI F  nmad(F f, F m, F a)  { return a-f*m; }
// _mm_and_ps(v, 0-v): the magnitude, and for NaN the NaN that 0-v propagates.
SI F   abs_(F v)           { return lanes128<F>(wasm_v128_and(bits128(v), bits128(0-v))); }
SI I32 abs_(I32 v)         { return lanes128<I32>(wasm_i32x4_abs(bits128(v))); }
// IEEE division, as on x86 (the notes above); use rcp_fast instead.
SI F   rcp_approx(F v)     { return lanes128<F>(wasm_f32x4_div(wasm_f32x4_splat(1.0f), bits128(v))); }
SI F   rcp_precise (F v)   { return rcp_approx(v); }
SI F   rsqrt_approx(F v) {
    return lanes128<F>(wasm_f32x4_div(wasm_f32x4_splat(1.0f), wasm_f32x4_sqrt(bits128(v))));
}
SI F    sqrt_(F v)         { return lanes128<F>(wasm_f32x4_sqrt(bits128(v))); }

// cvttps2dq: toward zero, and 0x80000000 for NaN and for lanes at or above 2^31 (below -2^31
// the saturated conversion already gives it).
SI I32 cvtt_epi32(F v) {
    v128_t truncated = wasm_i32x4_trunc_sat_f32x4(bits128(v));
    v128_t below = wasm_f32x4_lt(bits128(v), wasm_f32x4_splat(2147483648.0f));
    return lanes128<I32>(wasm_v128_bitselect(truncated, wasm_i32x4_splat(INT32_MIN), below));
}
// cvtps2dq under the default rounding mode: to nearest, ties to even, with cvtt_epi32's value
// for NaN and out-of-range lanes.
SI I32 cvt_epi32(F v) {
    v128_t nearest = wasm_f32x4_nearest(bits128(v));
    v128_t truncated = wasm_i32x4_trunc_sat_f32x4(nearest);
    v128_t below = wasm_f32x4_lt(nearest, wasm_f32x4_splat(2147483648.0f));
    return lanes128<I32>(wasm_v128_bitselect(truncated, wasm_i32x4_splat(INT32_MIN), below));
}

// cvttpd2dq on two pairs of doubles: four int32 lanes, toward zero, and 0x80000000 for NaN and
// for quotients at or above 2^31 (division by zero, INT_MIN / -1).
SI v128_t cvttpd_epi32(v128_t lo, v128_t hi) {
    v128_t limit = wasm_f64x2_splat(2147483648.0);
    v128_t truncated = wasm_i64x2_shuffle(wasm_i32x4_trunc_sat_f64x2_zero(lo),
                                          wasm_i32x4_trunc_sat_f64x2_zero(hi), 0, 2);
    v128_t below = wasm_i32x4_shuffle(wasm_f64x2_lt(lo, limit), wasm_f64x2_lt(hi, limit),
                                      0, 2, 4, 6);
    return wasm_v128_bitselect(truncated, wasm_i32x4_splat(INT32_MIN), below);
}

// Integer division in double precision, as the SSE2 section does: a double holds any int32
// exactly, so each quotient is the exact one, truncated.
SI v128_t div_f64x2(v128_t d, v128_t s) {
    v128_t dHigh = wasm_i64x2_shuffle(d, d, 1, 1);
    v128_t sHigh = wasm_i64x2_shuffle(s, s, 1, 1);
    v128_t lo = wasm_f64x2_div(wasm_f64x2_convert_low_i32x4(d), wasm_f64x2_convert_low_i32x4(s));
    v128_t hi = wasm_f64x2_div(wasm_f64x2_convert_low_i32x4(dHigh),
                               wasm_f64x2_convert_low_i32x4(sHigh));
    return cvttpd_epi32(lo, hi);
}
SI void div_fn(I32* dst, I32* src) {
    *dst = lanes128<I32>(div_f64x2(bits128(*dst), bits128(*src)));
}
#define SKRP_SUPPORTS_OPTIMIZED_DIV_INT

// Unsigned lanes at or above 2^31 are clamped to INT_MAX first, as the SSE2 section does.
SI void div_fn(U32* dst, U32* src) {
    v128_t maxSafe = wasm_i32x4_splat(0x7FFFFFFF);
    v128_t d = wasm_u32x4_min(bits128(*dst), maxSafe);
    v128_t s = wasm_u32x4_min(bits128(*src), maxSafe);
    *dst = lanes128<U32>(div_f64x2(d, s));
}
#define SKRP_SUPPORTS_OPTIMIZED_DIV_UINT

SI I32 iround(F v)         { return cvt_epi32(v); }
SI U32 round(F v)          { return bit_cast_lanes<U32>(cvt_epi32(v)); }

// The low 16 bits of each lane, which is what the SSE2 section's sign extension and
// _mm_packs_epi32 leave.
SI U16 pack(U32 v) {
    v128_t p = wasm_i16x8_shuffle(bits128(v), bits128(v), 0, 2, 4, 6, 0, 2, 4, 6);
    return low_u16(p);
}
// Saturated to [0, 255] as signed 16-bit lanes, as _mm_packus_epi16.
SI U8 pack(U16 v) {
    v128_t r = low_bits128(v);
    r = wasm_u8x16_narrow_i16x8(r, r);
    return bit_cast_lanes<U8>(wasm_i32x4_extract_lane(r, 0));
}

// NOTE: This only checks the top bit of each lane, as _mm_movemask_ps, and is incorrect with
// non-mask values.
SI bool any(I32 c) { return wasm_i32x4_bitmask(bits128(c)) != 0b0000; }
SI bool all(I32 c) { return wasm_i32x4_bitmask(bits128(c)) == 0b1111; }

// SSE2's round trip through cvttps2dq: -2^31 for NaN and out-of-range lanes, and +0 for
// negative zero.
SI F floor_(F v) {
    F roundtrip = __builtin_convertvector(cvtt_epi32(v), F);
    return roundtrip - if_then_else(roundtrip > v, F() + 1, F() + 0);
}

SI F ceil_(F v) {
    F roundtrip = __builtin_convertvector(cvtt_epi32(v), F);
    return roundtrip + if_then_else(roundtrip < v, F() + 1, F() + 0);
}

template <typename T>
SI V<T> gather(const T* p, U32 ix) {
    return V<T>{p[ix[0]], p[ix[1]], p[ix[2]], p[ix[3]]};
}
template <typename T>
SI V<T> gather_unaligned(const T* p, U32 ix) {
    return gather(p, ix);
}
SI void scatter_masked(I32 src, int* dst, U32 ix, I32 mask) {
    I32 before = gather(dst, ix);
    I32 after = if_then_else(mask, src, before);
    dst[ix[0]] = after[0];
    dst[ix[1]] = after[1];
    dst[ix[2]] = after[2];
    dst[ix[3]] = after[3];
}
SI void load2(const uint16_t* ptr, U16* r, U16* g) {
    v128_t rg = wasm_v128_load(ptr);                               // r0 g0 r1 g1 r2 g2 r3 g3
    rg = wasm_i16x8_shuffle(rg, rg, 0, 2, 4, 6, 1, 3, 5, 7);       // r0 r1 r2 r3 g0 g1 g2 g3
    *r = low_u16(rg);
    *g = high_u16(rg);
}
SI void store2(uint16_t* ptr, U16 r, U16 g) {
    v128_t rg = wasm_i64x2_make(bit_cast_lanes<int64_t>(r), bit_cast_lanes<int64_t>(g));
    wasm_v128_store(ptr, wasm_i16x8_shuffle(rg, rg, 0, 4, 1, 5, 2, 6, 3, 7));
}

SI void load4(const uint16_t* ptr, U16* r, U16* g, U16* b, U16* a) {
    v128_t _01 = wasm_v128_load(ptr + 0);                          // r0 g0 b0 a0 r1 g1 b1 a1
    v128_t _23 = wasm_v128_load(ptr + 8);                          // r2 g2 b2 a2 r3 g3 b3 a3
    v128_t rg = wasm_i16x8_shuffle(_01, _23, 0, 4, 8, 12, 1, 5, 9, 13);   // r0 r1 r2 r3 g0 g1 g2 g3
    v128_t ba = wasm_i16x8_shuffle(_01, _23, 2, 6, 10, 14, 3, 7, 11, 15); // b0 b1 b2 b3 a0 a1 a2 a3
    *r = low_u16(rg);
    *g = high_u16(rg);
    *b = low_u16(ba);
    *a = high_u16(ba);
}

SI void store4(uint16_t* ptr, U16 r, U16 g, U16 b, U16 a) {
    v128_t rg = wasm_i64x2_make(bit_cast_lanes<int64_t>(r), bit_cast_lanes<int64_t>(g));
    v128_t ba = wasm_i64x2_make(bit_cast_lanes<int64_t>(b), bit_cast_lanes<int64_t>(a));
    wasm_v128_store(ptr + 0, wasm_i16x8_shuffle(rg, ba, 0, 4, 8, 12, 1, 5, 9, 13));
    wasm_v128_store(ptr + 8, wasm_i16x8_shuffle(rg, ba, 2, 6, 10, 14, 3, 7, 11, 15));
}

// _MM_TRANSPOSE4_PS: four rows of {r,g,b,a} to four columns, and back.
SI void transpose4(v128_t* row0, v128_t* row1, v128_t* row2, v128_t* row3) {
    v128_t rg01 = wasm_i32x4_shuffle(*row0, *row1, 0, 4, 1, 5);    // r0 r1 g0 g1
    v128_t rg23 = wasm_i32x4_shuffle(*row2, *row3, 0, 4, 1, 5);    // r2 r3 g2 g3
    v128_t ba01 = wasm_i32x4_shuffle(*row0, *row1, 2, 6, 3, 7);    // b0 b1 a0 a1
    v128_t ba23 = wasm_i32x4_shuffle(*row2, *row3, 2, 6, 3, 7);    // b2 b3 a2 a3
    *row0 = wasm_i64x2_shuffle(rg01, rg23, 0, 2);
    *row1 = wasm_i64x2_shuffle(rg01, rg23, 1, 3);
    *row2 = wasm_i64x2_shuffle(ba01, ba23, 0, 2);
    *row3 = wasm_i64x2_shuffle(ba01, ba23, 1, 3);
}

SI void load4(const float* ptr, F* r, F* g, F* b, F* a) {
    v128_t _0 = wasm_v128_load(ptr + 0);
    v128_t _1 = wasm_v128_load(ptr + 4);
    v128_t _2 = wasm_v128_load(ptr + 8);
    v128_t _3 = wasm_v128_load(ptr +12);
    transpose4(&_0, &_1, &_2, &_3);
    *r = lanes128<F>(_0);
    *g = lanes128<F>(_1);
    *b = lanes128<F>(_2);
    *a = lanes128<F>(_3);
}

SI void store4(float* ptr, F r, F g, F b, F a) {
    v128_t _0 = bits128(r);
    v128_t _1 = bits128(g);
    v128_t _2 = bits128(b);
    v128_t _3 = bits128(a);
    transpose4(&_0, &_1, &_2, &_3);
    wasm_v128_store(ptr + 0, _0);
    wasm_v128_store(ptr + 4, _1);
    wasm_v128_store(ptr + 8, _2);
    wasm_v128_store(ptr +12, _3);
}
