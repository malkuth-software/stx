/*
 * stx_skia port layer: the host's process scope (include/stx_skia/process_scope.hpp).
 */

#include "include/private/SkProcessScope.h"

#include "stx_skia/process_scope.hpp"

#include <atomic>

namespace {

using ScopeHook = void (*)(void* storage) noexcept;

// Installed once before drawing; read on every lock, so relaxed loads of a
// pair published with release.
constinit std::atomic<ScopeHook> gOpen{nullptr};
constinit std::atomic<ScopeHook> gClose{nullptr};

} // namespace

void stx_skia::set_process_scope_hooks(const ProcessScopeHooks hooks) noexcept {
    gClose.store(hooks.close, std::memory_order_release);
    gOpen.store(hooks.open, std::memory_order_release);
}

void SkProcessScopeSlot::open() noexcept {
    const ScopeHook opener = gOpen.load(std::memory_order_acquire);
    if (opener == nullptr) return;
    const ScopeHook closer = gClose.load(std::memory_order_acquire);
    if (closer == nullptr) return;
    opener(static_cast<void*>(fStorage));
    fClose = closer;
}

void SkProcessScopeSlot::close() noexcept {
    const ScopeHook closer = fClose;
    if (closer == nullptr) return;
    fClose = nullptr;
    closer(static_cast<void*>(fStorage));
}
