/*
 * Copyright 2011 Google Inc.
 *
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

// stx: Skia's allocation calls take STXlib's allocator (stxlib::memory), as
// every allocation inside the membrane does (owner, 2026-12-15). Each block
// carries one header of block_header bytes in front of the caller's bytes,
// holding the usable byte count, so sk_realloc_throw knows what to keep and
// sk_malloc_size answers without a platform query. Every sk_ call pairs with
// another sk_ call: nothing in stx_skia frees an sk_ block with free() or
// hands one from malloc() to sk_free.

#include "include/private/SkAssert.h"
#include "include/private/SkDebug.h"
#include "include/private/SkFeatures.h"
#include "include/private/SkMalloc.h"

#include "stxlib/memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#if defined(SK_DEBUG) && defined(SK_BUILD_FOR_WIN)
#include <intrin.h>
#ifndef FAST_FAIL_FATAL_APP_EXIT
#define FAST_FAIL_FATAL_APP_EXIT 7
#endif
#endif

namespace {
// The header keeps the caller's bytes at the alignment malloc gives.
constexpr size_t block_alignment = alignof(std::max_align_t);
constexpr size_t block_header = block_alignment;
static_assert(block_header >= sizeof(size_t));

[[noreturn]] void allocation_failure(size_t size) {
    SkDEBUGFAILF("sk_out_of_memory (asked for %zu bytes)", size);
    std::abort();
}

void* require_allocation(size_t size, void* storage) {
    if (size != 0 && storage == nullptr) allocation_failure(size);
    return storage;
}

unsigned char* base_of(void* storage) { return static_cast<unsigned char*>(storage) - block_header; }

size_t usable_of(void* storage) {
    size_t usable = 0;
    std::memcpy(&usable, base_of(storage), sizeof(usable));
    return usable;
}

void* caller_bytes(unsigned char* base, size_t usable) {
    std::memcpy(base, &usable, sizeof(usable));
    return base + block_header;
}

// A block of at least `size` caller bytes, or null.
void* allocate_block(size_t size) {
    if (size > SIZE_MAX - block_header) return nullptr;
    const stxlib::memory::SizedBlock block = stxlib::memory::allocate_at_least(size + block_header, block_alignment);
    if (block.address == nullptr) return nullptr;
    return caller_bytes(static_cast<unsigned char*>(block.address), block.bytes - block_header);
}
}

void sk_abort_no_print() {
#if defined(SK_DEBUG) && defined(SK_BUILD_FOR_WIN)
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
#elif defined(__clang__)
    __builtin_trap();
#else
    std::abort();
#endif
}

void sk_out_of_memory() {
    SkDEBUGFAIL("sk_out_of_memory");
    std::abort();
}

void* sk_realloc_throw(void* previous, size_t size) {
    if (size == 0) {
        sk_free(previous);
        return nullptr;
    }
    if (previous == nullptr) return require_allocation(size, allocate_block(size));
    const size_t kept = usable_of(previous);
    if (size <= kept) return previous;
    if (size <= SIZE_MAX - block_header) {
        const size_t grown = stxlib::memory::resize_in_place(base_of(previous), size + block_header);
        if (grown != 0) return caller_bytes(base_of(previous), grown - block_header);
    }
    void* const storage = require_allocation(size, allocate_block(size));
    std::memcpy(storage, previous, kept);
    sk_free(previous);
    return storage;
}

void sk_free(void* storage) {
    if (storage != nullptr) stxlib::memory::release(base_of(storage));
}

void* sk_malloc_flags(size_t size, unsigned flags) {
    void* const storage = allocate_block(size);
    if (storage != nullptr && (flags & SK_MALLOC_ZERO_INITIALIZE) != 0) std::memset(storage, 0, size);
    if ((flags & SK_MALLOC_THROW) != 0) return require_allocation(size, storage);
    return storage;
}

size_t sk_malloc_size(void* storage, size_t requested) {
    const size_t usable = usable_of(storage);
    SkASSERT(usable >= requested);
    return usable;
}
