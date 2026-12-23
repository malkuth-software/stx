/*
 * stx_skia port layer: the host's process scope (include/stx_skia/process_scope.hpp).
 */

#ifndef SkProcessScope_DEFINED
#define SkProcessScope_DEFINED

// One open of the host's process scope, kept where its holder can find it
// again (an SkMutex's holder, an SkProcessScope's frame). Only the thread
// that opened it closes it. Nothing when the host installed no hooks.
class SkProcessScopeSlot {
public:
    constexpr SkProcessScopeSlot() = default;
    void open() noexcept;
    void close() noexcept;

private:
    alignas(8) unsigned char fStorage[8]{};
    // The hook that opened this slot; null while it is closed.
    void (*fClose)(void* storage) noexcept = nullptr;
};

// The host's process scope for a C++ scope: everything Skia allocates on
// this thread meanwhile is kept for the process, never in a reclaimable
// thread's memory.
class SkProcessScope {
public:
    SkProcessScope() noexcept { fSlot.open(); }
    ~SkProcessScope() { fSlot.close(); }
    SkProcessScope(const SkProcessScope&) = delete;
    SkProcessScope& operator=(const SkProcessScope&) = delete;

private:
    SkProcessScopeSlot fSlot{};
};

#endif  // SkProcessScope_DEFINED
