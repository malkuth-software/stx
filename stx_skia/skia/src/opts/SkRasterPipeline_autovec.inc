/*
 * Copyright 2018 Google LLC
 * Copyright 2026 stx_skia contributors
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

// High precision lanes for the two autovectorized stage tables. The same
// arithmetic runs on four lanes (baseline) or eight (x86-64 ML3). The stage
// ABI uses vectors directly, including for groups narrower than a register.
static constexpr int kLanes = STX_SKIA_AUTOVEC_LANES;
template <typename T> using V = Vec<kLanes, T>;
using F   = V<float>;
using I32 = V<int32_t>;
using U64 = V<uint64_t>;
using U32 = V<uint32_t>;
using U16 = V<uint16_t>;
using U8  = V<uint8_t>;

SI I32 if_then_else(I32 c, I32 t, I32 e) {
    const I32 selected = (c & t) | (~c & e);
    return selected;
}

SI F if_then_else(I32 c, F t, F e) {
    const I32 selected = if_then_else(c, bit_cast_lanes<I32>(t), bit_cast_lanes<I32>(e));
    const F result = bit_cast_lanes<F>(selected);
    return result;
}

SI I32 min(I32 a, I32 b) { return a < b ? a : b; }
SI U32 min(U32 a, U32 b) { return a < b ? a : b; }
SI I32 max(I32 a, I32 b) { return a > b ? a : b; }
SI U32 max(U32 a, U32 b) { return a > b ? a : b; }

// Negation wraps at INT_MIN in both reference implementations.
SI I32 abs_(I32 v) {
    const U32 negated = 0u - bit_cast_lanes<U32>(v);
    const I32 magnitude = max(v, bit_cast_lanes<I32>(negated));
    return magnitude;
}

SI F sqrt_(F v) { return __builtin_elementwise_sqrt(v); }

// All targets choose the second operand on a tie or unordered comparison.
// As in the existing ML3 unit, keep the product rounding separate.
SI F min(F a, F b) { return a < b ? a : b; }
SI F max(F a, F b) { return a > b ? a : b; }
SI F mad(F f, F m, F a) { return a + f*m; }
SI F nmad(F f, F m, F a) { return a - f*m; }
SI F abs_(F v) {
    const F negated = 0 - v;
    const I32 magnitude = bit_cast_lanes<I32>(v) & bit_cast_lanes<I32>(negated);
    const F result = bit_cast_lanes<F>(magnitude);
    return result;
}
SI F rcp_approx(F v) { return 1.0f / v; }
SI F rcp_precise(F v) { return 1.0f / v; }
SI F rsqrt_approx(F v) { return 1.0f / sqrt_(v); }
SI bool any(I32 c) { return __builtin_reduce_or(c) < 0; }
SI bool all(I32 c) { return __builtin_reduce_and(c) < 0; }

// SSE2's indefinite int32 for NaNs and out-of-range lanes. Mask the
// floating-point operand before conversion, including for trunc_.
SI I32 convert_toward_zero(F v) {
    const I32 valid = (v >= -0x1p31f) & (v < 0x1p31f);
    const F bounded = valid ? v : F{};
    const I32 converted = __builtin_convertvector(bounded, I32);
    const I32 result = converted | (~valid & INT32_MIN);
    return result;
}

SI I32 iround(F v) {
#if defined(SK_CPU_ARM64) || defined(__wasm_simd128__) || STX_SKIA_AUTOVEC_LANES == 8
    const F rounded = __builtin_elementwise_roundeven(v);
#else
    // SSE2 has no nearest-even vector round. Below 2^23 the sum's
    // low bit has weight one. Larger floats are already integral.
    const U32 bits = bit_cast_lanes<U32>(v);
    const U32 sign = bits & 0x80000000u;
    const F magnitude = bit_cast_lanes<F>(bits ^ sign);
    const F shift = bit_cast_lanes<F>((magnitude < 0x1p23f) & 0x4b000000);
    const F integer = (magnitude + shift) - shift;
    const F rounded = bit_cast_lanes<F>(bit_cast_lanes<U32>(integer) | sign);
#endif
    const I32 result = convert_toward_zero(rounded);
    return result;
}
SI U32 round(F v) {
    const U32 result = bit_cast_lanes<U32>(iround(v));
    return result;
}

// Keep SSE2's round trip through int32, including its exceptional lanes.
SI F floor_(F v) {
    const F whole = __builtin_convertvector(convert_toward_zero(v), F);
    const F result = whole - if_then_else(whole > v, F{} + 1, F{});
    return result;
}
SI F ceil_(F v) {
    const F whole = __builtin_convertvector(convert_toward_zero(v), F);
    const F result = whole + if_then_else(whole < v, F{} + 1, F{});
    return result;
}
SI U8 pack(U16 v) {
    using S16 = V<int16_t>;
    const S16 lanes = bit_cast_lanes<S16>(v);
    const S16 positive = lanes < 0 ? S16{} : lanes;
    const S16 bounded = positive > 255 ? S16{} + 255 : positive;
    const U8 result = __builtin_convertvector(bounded, U8);
    return result;
}

SI U16 pack(U32 v) { return __builtin_convertvector(v, U16); }

template <typename T>
SI V<T> gather(const T* p, U32 ix) {
    V<T> result{};
    SK_UNROLL
    for (int i = 0; i < kLanes; ++i) result[i] = p[ix[i]];
    return result;
}

// Each lane indexes an entire element, even when its address is unaligned.
template <typename T>
SI V<T> gather_unaligned(const T* p, U32 ix) {
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(p);
    V<T> result{};
    SK_UNROLL
    for (int i = 0; i < kLanes; ++i) result[i] = sk_unaligned_load<T>(bytes + ix[i]*sizeof(T));
    return result;
}
SI void scatter_masked(I32 src, int* dst, U32 ix, I32 mask) {
    const I32 before = gather(dst, ix);
    const I32 after = if_then_else(mask, src, before);
    SK_UNROLL
    for (int i = 0; i < kLanes; ++i) dst[ix[i]] = after[i];
}

// One interleaved vector, deinterleaved with compile-time shuffle indices.
// The same mapping works for four and eight pixels, with float or u16 channels.
template <typename T, size_t... I>
SI void deinterleave4(const T* ptr, V<T>* r, V<T>* g, V<T>* b, V<T>* a, std::index_sequence<I...>) {
    using Pixels = Vec<4 * kLanes, T>;
    const Pixels v = sk_unaligned_load<Pixels>(ptr);
    *r = __builtin_shufflevector(v, v, (4*I)...);
    *g = __builtin_shufflevector(v, v, (4*I + 1)...);
    *b = __builtin_shufflevector(v, v, (4*I + 2)...);
    *a = __builtin_shufflevector(v, v, (4*I + 3)...);
}
template <typename T>
SI void load4(const T* ptr, V<T>* r, V<T>* g, V<T>* b, V<T>* a) {
    deinterleave4(ptr, r, g, b, a, std::make_index_sequence<kLanes>{});
}

template <typename T, size_t... I>
SI Vec<2 * kLanes, T> join_channels(V<T> first, V<T> second, std::index_sequence<I...>) {
    const Vec<2 * kLanes, T> pair = __builtin_shufflevector(first, second, I...);
    return pair;
}

template <typename T, size_t... I>
SI void interleave4(T* ptr, V<T> r, V<T> g, V<T> b, V<T> a, std::index_sequence<I...>) {
    using Pair = Vec<2 * kLanes, T>;
    using Pixels = Vec<4 * kLanes, T>;
    const Pair rg = join_channels(r, g, std::make_index_sequence<2 * kLanes>{});
    const Pair ba = join_channels(b, a, std::make_index_sequence<2 * kLanes>{});
    const Pixels rgba = __builtin_shufflevector(rg, ba, (I/4 + (I%4)*kLanes)...);
    sk_unaligned_store(ptr, rgba);
}
template <typename T>
SI void store4(T* ptr, V<T> r, V<T> g, V<T> b, V<T> a) {
    interleave4(ptr, r, g, b, a, std::make_index_sequence<4 * kLanes>{});
}

template <size_t... I>
SI void deinterleave2(const uint16_t* ptr, U16* r, U16* g, std::index_sequence<I...>) {
    using Pair = Vec<2 * kLanes, uint16_t>;
    const Pair rg = sk_unaligned_load<Pair>(ptr);
    *r = __builtin_shufflevector(rg, rg, (2*I)...);
    *g = __builtin_shufflevector(rg, rg, (2*I+1)...);
}
SI void load2(const uint16_t* ptr, U16* r, U16* g) {
    deinterleave2(ptr, r, g, std::make_index_sequence<kLanes>{});
}

template <size_t... I>
SI void interleave2(uint16_t* ptr, U16 r, U16 g, std::index_sequence<I...>) {
    using Pair = Vec<2 * kLanes, uint16_t>;
    const Pair rg = __builtin_shufflevector(r, g, (I/2 + (I%2)*kLanes)...);
    sk_unaligned_store(ptr, rg);
}
SI void store2(uint16_t* ptr, U16 r, U16 g) {
    interleave2(ptr, r, g, std::make_index_sequence<2 * kLanes>{});
}
