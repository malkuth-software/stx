// The process-scope class (include/stx_skia/process_scope.hpp): everything
// Skia keeps for the process (the resource cache's records and what the
// bitmap, mipmap and mask caches add to it, the invalidation registry, the
// shared empty data, every SkOnce result) is allocated while the host's
// process scope is open on the filling thread. A host that reclaims a
// thread's memory with the thread (STXlib's ManagedThread) otherwise leaves
// the process pointing at freed memory; 3053854 fixed that class, and
// until now only gui_forms_tests' gui_forms_managed_thread_skia_tests,
// three repositories down, could see it.
//
// How it is seen here, with no host: this program replaces the global
// operator new and delete. On a worker thread that has not touched Skia
// before, every allocation made while no process scope is open is
// recorded, and every release removes its record. The worker draws what
// fills each process cache (a blurred rounded rectangle: the mask cache; a
// lazy image: the bitmap cache; a downscaled raster image with mipmaps: the
// mipmap cache; sRGB and the empty data: SkOnce results), then destroys
// every object it made and ends. A record left after it ends is memory the
// worker allocated outside a scope that the process still holds.
//
//   process_scope hooked   installs counting hooks; requires no such record.
//   process_scope control  the negative control: installs no hooks, so the
//                          same draws must leave records; a run that left
//                          none would mean the draws fill no process state
//                          and the hooked run proves nothing.
//   process_scope concurrent  hooked, with four workers released together
//                          by a barrier, so every process singleton and
//                          cache is first touched by several threads at
//                          once (68479bd: a guarded static's publication
//                          that ThreadSanitizer could not see, reported in
//                          GUI.Forms' macOS TSan run). Under TSan a race on
//                          a first touch is a failure; in any build the
//                          scope property must still hold.
//
//   process_scope managed  hooked, with the worker run as an STXlib
//                          ManagedThread and the hooks opening STXlib's own
//                          process scope (as GUI.Forms installs them). The
//                          records above see only operator new; Skia's
//                          sk_malloc family goes to STXlib's allocator
//                          (SkMemory_malloc.cpp), which on a run serves the
//                          run's arena outside a scope. So here the reclaim
//                          is the detector for that half: once the run has
//                          ended, its arena must lend nothing out, or the
//                          process kept an sk_ block filled outside a scope.
//   process_scope managed-control  the negative control of that half: no
//                          hooks, and the worker also keeps one sk_malloc
//                          block for the process with no operator-new
//                          companion; the run's arena must be seen lending
//                          it, so a 0 above is Skia's, not a blind eye.
//
// Every mode runs in a fresh process (one CTest entry each), since a
// process singleton is made once.
#include "include/core/SkBlurTypes.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColor.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkData.h"
#include "include/core/SkImage.h"
#include "include/core/SkImageGenerator.h"
#include "include/core/SkImageInfo.h"
#include "include/core/SkMaskFilter.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkRRect.h"
#include "include/core/SkRect.h"
#include "include/core/SkRefCnt.h"
#include "include/core/SkSamplingOptions.h"
#include "include/core/SkSurface.h"
#include "include/private/SkMalloc.h"
#include "stx_skia/process_scope.hpp"
#include "stxlib/managed_thread.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <thread>
#include <vector>

namespace {

// The open scopes on this thread; the hooks count them.
thread_local int scope_depth = 0;
// Set on the worker while it draws: only its allocations are recorded.
thread_local bool recording = false;

void open_scope(void* storage) noexcept {
    static_cast<void>(storage);
    ++scope_depth;
}

void close_scope(void* storage) noexcept {
    static_cast<void>(storage);
    --scope_depth;
}

// The records: a fixed open-addressing table of addresses, so recording
// never allocates. A slot holds an address, or empty, or a tombstone.
constexpr std::size_t table_slots = std::size_t{1} << 16U;
constexpr std::uintptr_t empty_slot = 0U;
constexpr std::uintptr_t removed_slot = 1U;

struct Records final {
    std::atomic_flag lock{};
    std::array<std::uintptr_t, table_slots> slots{};
    std::size_t live = 0U;
    // Set if the table filled: the run cannot conclude.
    bool overflowed = false;
};

constinit Records records{};

// Holds the records' lock for a scope.
class RecordsLock final {
public:
    RecordsLock() noexcept {
        while (records.lock.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
    }
    ~RecordsLock() { records.lock.clear(std::memory_order_release); }
    RecordsLock(const RecordsLock&) = delete;
    RecordsLock& operator=(const RecordsLock&) = delete;
};

std::size_t slot_of(std::uintptr_t address) noexcept {
    const std::size_t mixed = static_cast<std::size_t>((address >> 4U) * 0x9E3779B97F4A7C15ULL);
    const std::size_t slot = mixed & (table_slots - 1U);
    return slot;
}

void record(void* storage) noexcept {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(storage);
    const RecordsLock held{};
    std::size_t slot = slot_of(address);
    for (std::size_t probe = 0U; probe < table_slots; ++probe) {
        const std::uintptr_t value = records.slots[slot];
        if (value == empty_slot || value == removed_slot) {
            records.slots[slot] = address;
            ++records.live;
            return;
        }
        slot = (slot + 1U) & (table_slots - 1U);
    }
    records.overflowed = true;
}

void forget(void* storage) noexcept {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(storage);
    const RecordsLock held{};
    std::size_t slot = slot_of(address);
    for (std::size_t probe = 0U; probe < table_slots; ++probe) {
        const std::uintptr_t value = records.slots[slot];
        if (value == empty_slot) return;
        if (value == address) {
            records.slots[slot] = removed_slot;
            --records.live;
            return;
        }
        slot = (slot + 1U) & (table_slots - 1U);
    }
}

std::size_t live_records() noexcept {
    const RecordsLock held{};
    const std::size_t live = records.live;
    return live;
}

bool records_overflowed() noexcept {
    const RecordsLock held{};
    const bool overflowed = records.overflowed;
    return overflowed;
}

void* allocate(std::size_t size) noexcept {
    void* storage = std::malloc(size == 0U ? 1U : size);
    if (storage == nullptr) std::abort();
    if (recording && scope_depth == 0) record(storage);
    return storage;
}

void release(void* storage) noexcept {
    if (storage == nullptr) return;
    forget(storage);
    std::free(storage);
}

// A lazy image's pixels, made on request: drawing it fills the bitmap cache.
class FilledGenerator final : public SkImageGenerator {
public:
    explicit FilledGenerator(const SkImageInfo& info) : SkImageGenerator(info) {}

protected:
    bool onGetPixels(const SkImageInfo& info, void* pixels, size_t rowBytes, const Options&) override {
        const SkPixmap destination(info, pixels, rowBytes);
        const bool filled = destination.erase(SK_ColorBLUE);
        return filled;
    }
};

// Everything here is destroyed before draw_caches returns.
void draw_caches() {
    const SkImageInfo target = SkImageInfo::MakeN32Premul(64, 64);
    sk_sp<SkSurface> surface = SkSurfaces::Raster(target);
    if (!surface) std::abort();
    SkCanvas& canvas = *(*surface).getCanvas();
    // SkOnce results.
    sk_sp<SkColorSpace> srgb = SkColorSpace::MakeSRGB();
    sk_sp<const SkData> empty = SkData::MakeEmpty();
    // The mask cache: a blurred rounded rectangle.
    SkPaint blurred{};
    blurred.setColor(SK_ColorBLACK);
    const SkBlurMaskFilterResult blur = SkMaskFilter::MakeBlur(kNormal_SkBlurStyle, 3.0F);
    blurred.setMaskFilter(blur.filter);
    canvas.drawRRect(SkRRect::MakeRectXY(SkRect::MakeXYWH(8.0F, 8.0F, 40.0F, 30.0F), 6.0F, 6.0F), blurred);
    // The bitmap cache: a lazy image.
    std::unique_ptr<SkImageGenerator> generator =
        std::make_unique<FilledGenerator>(SkImageInfo::MakeN32Premul(16, 16));
    sk_sp<SkImage> lazy = SkImages::DeferredFromGenerator(std::move(generator));
    if (!lazy) std::abort();
    canvas.drawImage(lazy.get(), 2.0F, 2.0F);
    // The mipmap cache: a raster image drawn at an eighth of its size.
    std::vector<std::uint32_t> pixels(128U * 128U, 0xFF336699U);
    const SkPixmap source(SkImageInfo::MakeN32Premul(128, 128), pixels.data(), 128U * 4U);
    sk_sp<SkImage> raster = SkImages::RasterFromPixmapCopy(source);
    if (!raster) std::abort();
    const SkSamplingOptions mipmapped(SkFilterMode::kLinear, SkMipmapMode::kLinear);
    canvas.drawImageRect(raster, SkRect::MakeXYWH(40.0F, 40.0F, 16.0F, 16.0F), mipmapped);
}

void worker() {
    recording = true;
    draw_caches();
    recording = false;
}

// STXlib's scopes for the managed modes, as GUI.Forms installs them
// (skia_raster.cpp): the process heap, and Skia's lock as a foreign lock.
struct ManagedScope final {
    stxlib::ProcessHeapScope heap;
    stxlib::ForeignLockScope foreign;
};
static_assert(sizeof(ManagedScope) <= 8U && alignof(ManagedScope) <= 8U, "stx_skia's scope storage holds it");

void open_managed_scope(void* storage) noexcept {
    ++scope_depth;
    static_cast<void>(::new (storage) ManagedScope());
}

void close_managed_scope(void* storage) noexcept {
    ManagedScope& held = *std::launder(static_cast<ManagedScope*>(storage));
    held.~ManagedScope();
    --scope_depth;
}

// The managed-control run's kept block: an sk_ block the process holds,
// made outside any scope, with no operator-new companion.
void* kept_sk_block = nullptr;

struct ManagedRun final {
    bool keep_sk_block{false};
};

void managed_worker(const stxlib::StopSignal& stop, void* context) noexcept {
    static_cast<void>(stop);
    const ManagedRun& run = *static_cast<const ManagedRun*>(context);
    worker();
    if (run.keep_sk_block) kept_sk_block = sk_malloc_throw(64U);
}

// Runs the worker as a ManagedThread to its end; answers the bytes its
// arena still lends out, or -1 when the run could not be made.
long long arena_left_by_managed_worker(const bool keep_sk_block) {
    if (stxlib::instantiate_managed_threads(stxlib::default_managed_thread_configuration()).failed()) return -1;
    ManagedRun run{.keep_sk_block = keep_sk_block};
    stxlib::ManagedThread thread;
    if (thread.start(&managed_worker, &run, stxlib::ManagedThreadBudget{}).failed()) return -1;
    thread.await_end();
    if (thread.state() != stxlib::ManagedThreadState::ended) return -1;
    const long long left = static_cast<long long>(thread.diagnostics().arena_bytes_in_use);
    return left;
}

constexpr std::ptrdiff_t concurrent_workers = 4;

// Releases the concurrent workers together.
struct Start final {
    std::barrier<> gate{concurrent_workers};
};

void concurrent_worker(Start& start) {
    start.gate.arrive_and_wait();
    worker();
}

} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void operator delete(void* storage) noexcept { release(storage); }
void operator delete[](void* storage) noexcept { release(storage); }
void operator delete(void* storage, std::size_t) noexcept { release(storage); }
void operator delete[](void* storage, std::size_t) noexcept { release(storage); }
void operator delete(void* storage, const std::nothrow_t&) noexcept { release(storage); }
void operator delete[](void* storage, const std::nothrow_t&) noexcept { release(storage); }

int main(int argc, char** argv) {
    const bool hooked = argc == 2 && std::strcmp(argv[1], "hooked") == 0;
    const bool control = argc == 2 && std::strcmp(argv[1], "control") == 0;
    const bool concurrent = argc == 2 && std::strcmp(argv[1], "concurrent") == 0;
    const bool managed = argc == 2 && std::strcmp(argv[1], "managed") == 0;
    const bool managed_control = argc == 2 && std::strcmp(argv[1], "managed-control") == 0;
    if (!hooked && !control && !concurrent && !managed && !managed_control) {
        std::fprintf(stderr, "usage: process_scope hooked|control|concurrent|managed|managed-control\n");
        return 2;
    }
    if (managed || managed_control) {
        if (managed) {
            stx_skia::ProcessScopeHooks hooks{};
            hooks.open = open_managed_scope;
            hooks.close = close_managed_scope;
            stx_skia::set_process_scope_hooks(hooks);
        }
        const long long arena_left = arena_left_by_managed_worker(managed_control);
        if (arena_left < 0) {
            std::fprintf(stderr, "process_scope: the managed run could not be made or did not end\n");
            return 1;
        }
        const std::size_t records_left = live_records();
        if (records_overflowed()) {
            std::fprintf(stderr, "process_scope: the record table filled\n");
            return 1;
        }
        std::printf("process_scope %s: %lld arena bytes and %zu allocations outside a scope outlived the run\n",
                    managed ? "managed" : "managed-control", arena_left, records_left);
        if (managed && (arena_left != 0 || records_left != 0U)) {
            std::fprintf(stderr, "process_scope: Skia kept process state filled outside the process scope\n");
            return 1;
        }
        if (managed_control && arena_left == 0) {
            std::fprintf(stderr, "process_scope: the run's arena did not show a kept sk_ block; the managed run "
                                 "proves nothing\n");
            return 1;
        }
        sk_free(kept_sk_block);
        return 0;
    }
    if (hooked || concurrent) {
        stx_skia::ProcessScopeHooks hooks{};
        hooks.open = open_scope;
        hooks.close = close_scope;
        stx_skia::set_process_scope_hooks(hooks);
    }
    if (concurrent) {
        // Made before the workers start, so its allocations are not recorded.
        std::unique_ptr<Start> start = std::make_unique<Start>();
        std::vector<std::thread> workers;
        workers.reserve(static_cast<std::size_t>(concurrent_workers));
        for (std::ptrdiff_t index = 0; index < concurrent_workers; ++index) {
            workers.emplace_back(concurrent_worker, std::ref(*start));
        }
        for (std::thread& drawing : workers) drawing.join();
    } else {
        std::thread drawing(worker);
        drawing.join();
    }
    const std::size_t left = live_records();
    if (records_overflowed()) {
        std::fprintf(stderr, "process_scope: the record table filled\n");
        return 1;
    }
    const char* const mode = hooked ? "hooked" : (control ? "control" : "concurrent");
    std::printf("process_scope %s: %zu allocations outside a scope outlived the workers\n", mode, left);
    if (!control && left != 0U) {
        std::fprintf(stderr, "process_scope: Skia kept process state filled outside the process scope\n");
        return 1;
    }
    if (control && left == 0U) {
        std::fprintf(stderr, "process_scope: the draws filled no process state; the hooked run proves nothing\n");
        return 1;
    }
    return 0;
}
