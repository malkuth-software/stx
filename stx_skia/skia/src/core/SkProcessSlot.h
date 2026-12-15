// Copyright (c) 2026 Joshuah Rainstar
// SPDX-License-Identifier: MIT
#ifndef SkProcessSlot_DEFINED
#define SkProcessSlot_DEFINED

#include "include/private/SkOnce.h"

// The static slot of one process singleton, declared `static constinit` inside the function
// that hands the slot out; a constant-initialized static takes no guard. The first get() makes
// the object with its maker and every get() returns the same slot; a release function empties
// it (src/core/SkGraphicsLifetime.h).
//
// It replaces a guarded function-local static (`static T* p = make();`). Both publish the
// object once, but a guarded static publishes through the C++ runtime's __cxa_guard functions,
// and in a program that links that runtime statically ThreadSanitizer neither intercepts nor
// instruments them, so it reports the first concurrent reads of the static as a data race.
// SkOnce publishes through atomics compiled into this code, which the sanitizer sees. The read
// path is one acquire load, as for the guard, and takes no lock.
template <typename T>
class SkProcessSlot {
public:
    using Maker = T* (*)();

    constexpr SkProcessSlot() = default;
    SkProcessSlot(const SkProcessSlot&) = delete;
    SkProcessSlot& operator=(const SkProcessSlot&) = delete;

    // Calls make() on the first get() only; a thread that arrives while it runs waits for it.
    T*& get(Maker make) {
        fOnce(&SkProcessSlot::Publish, *this, make);
        return fObject;
    }

private:
    static void Publish(SkProcessSlot& slot, Maker make) {
        slot.fObject = make();
    }

    SkOnce fOnce{};
    T* fObject = nullptr;
};

#endif
