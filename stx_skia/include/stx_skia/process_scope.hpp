#pragma once

// The process-scope hook of stx_skia's port layer. Skia keeps caches for
// the whole process (the resource, bitmap, mipmap and mask caches, the
// invalidation registry, the shared empty data, every SkOnce result), and
// any thread may fill them. A host whose threads can be reclaimed with
// their memory (STXlib's ManagedThread: a run's allocations come from an
// arena that goes at its kill) installs these hooks, and Skia opens the
// host's process scope wherever it fills such state: while an SkMutex is
// held, while an SkOnce runs, while a process singleton is built and in
// the global caches' producers. Without hooks nothing changes.
//
// open builds the host's scope in `storage` (8 bytes, 8-aligned) on the
// calling thread; close ends it there. Both must not block, fail or
// allocate. Install once, before any drawing, from one thread.

namespace stx_skia {

struct ProcessScopeHooks final {
    void (*open)(void* storage) noexcept = nullptr;
    void (*close)(void* storage) noexcept = nullptr;
};

void set_process_scope_hooks(ProcessScopeHooks hooks) noexcept;

} // namespace stx_skia
