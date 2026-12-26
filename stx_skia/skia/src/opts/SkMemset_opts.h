/*
 * Copyright 2017 Google LLC
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifndef SkUtils_opts_DEFINED
#define SkUtils_opts_DEFINED

#include <stdint.h>
#if defined(SK_CPU_WASM_SIMD128)
    #include <wasm_simd128.h>
#elif !defined(STX_SKIA_AUTOVEC)
    #include "src/core/SkVx.h"
#endif

namespace SK_OPTS_NS {

    template <typename T>
    static void memsetT(T buffer[], T value, int count) {
    #if defined(STX_SKIA_AUTOVEC)
        for (int index = 0; index < count; ++index) buffer[index] = value;
    #elif defined(SK_CPU_WASM_SIMD128)
        constexpr int lanes = 16 / sizeof(T);
        v128_t pattern{};
        // SkPixmap also calls this directly for A8 and RGBA_F32.
        if constexpr (sizeof(T) == 1) {
            pattern = wasm_v128_load8_splat(&value);
        } else if constexpr (sizeof(T) == 2) {
            pattern = wasm_v128_load16_splat(&value);
        } else if constexpr (sizeof(T) == 4) {
            pattern = wasm_v128_load32_splat(&value);
        } else if constexpr (sizeof(T) == 8) {
            pattern = wasm_v128_load64_splat(&value);
        } else {
            static_assert(sizeof(T) == 16);
            pattern = wasm_v128_load(&value);
        }
        while (count >= lanes) {
            wasm_v128_store(buffer, pattern);
            buffer += lanes;
            count -= lanes;
        }
        for (int index = 0; index < count; ++index) buffer[index] = value;
    #else
    #if defined(SK_CPU_X64_LEVEL) && SK_CPU_X64_LEVEL >= SK_CPU_X64_LEVEL_AVX
        static constexpr int VecSize = 32 / sizeof(T);
    #else
        static constexpr int VecSize = 16 / sizeof(T);
    #endif
        static_assert(VecSize > 0, "T is too big for memsetT");
        // Replicate one pixel across the vector.
        skvx::Vec<VecSize,T> wideValue(value);
        while (count >= VecSize) {
            // Copy the value into the destination buffer (VecSize elements at a time)
            wideValue.store(buffer);
            buffer += VecSize;
            count  -= VecSize;
        }
        // If count was not an even multiple of VecSize, take care of the last few.
        while (count-- > 0) {
            *buffer++ = value;
        }
    #endif
    }

    /*not static*/ inline void memset16(uint16_t buffer[], uint16_t value, int count) {
        memsetT(buffer, value, count);
    }
    /*not static*/ inline void memset32(uint32_t buffer[], uint32_t value, int count) {
        memsetT(buffer, value, count);
    }
    /*not static*/ inline void memset64(uint64_t buffer[], uint64_t value, int count) {
        memsetT(buffer, value, count);
    }

    template <typename T>
    static void rect_memsetT(T buffer[], T value, int count, size_t rowBytes, int height) {
        if (height <= 0 || count <= 0) return;
        memsetT(buffer, value, count);
        for (int row = 1; row < height; ++row) {
            buffer = reinterpret_cast<T*>(reinterpret_cast<char*>(buffer) + rowBytes);
            memsetT(buffer, value, count);
        }
    }

    /*not static*/ inline void rect_memset16(uint16_t buffer[], uint16_t value, int count,
                                             size_t rowBytes, int height) {
        rect_memsetT(buffer, value, count, rowBytes, height);
    }
    /*not static*/ inline void rect_memset32(uint32_t buffer[], uint32_t value, int count,
                                             size_t rowBytes, int height) {
        rect_memsetT(buffer, value, count, rowBytes, height);
    }
    /*not static*/ inline void rect_memset64(uint64_t buffer[], uint64_t value, int count,
                                             size_t rowBytes, int height) {
        rect_memsetT(buffer, value, count, rowBytes, height);
    }

}  // namespace SK_OPTS_NS

#endif//SkUtils_opts_DEFINED
