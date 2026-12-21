#pragma once

// A stand-in for stxlib/managed_thread.hpp: what the check looks for.
#define STXLIB_MANAGED_BOUNDARY [[clang::annotate("stxlib.managed.boundary")]]

namespace stxlib {

class StopSignal;

class ManagedThread {
public:
    using Entry = void (*)(const StopSignal&, void*) noexcept;
    static void start(Entry entry, void* context);
    static void heartbeat();
};

} // namespace stxlib
