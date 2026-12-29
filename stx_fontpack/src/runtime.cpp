// stx_fontpack: the two default capabilities (runtime.hpp).
#include "stx_fontpack/runtime.hpp"

#include "stxlib/memory.hpp"

#include <cstddef>
#include <cstdint>

namespace stx_fontpack {

namespace {

// The default is STXlib's allocator, as every allocation inside the
// membrane is (owner, 2026-12-15), at the alignment malloc gives.
void* standard_allocate(void* context, std::size_t size) {
    static_cast<void>(context);
    return stxlib::memory::allocate(size, alignof(std::max_align_t));
}

void standard_release(void* context, void* memory, std::size_t size) {
    static_cast<void>(context);
    static_cast<void>(size);
    stxlib::memory::release(memory);
}

void serial_run_workers(void* context, const WorkerTask& task) {
    static_cast<void>(context);
    for (std::uint32_t worker = 0; worker < task.worker_count; worker += 1) {
        task.run(task.context, worker);
    }
}

}  // namespace

Allocator standard_allocator() noexcept {
    Allocator allocator;
    allocator.allocate = standard_allocate;
    allocator.release = standard_release;
    allocator.context = nullptr;
    return allocator;
}

Executor serial_executor() noexcept {
    Executor executor;
    executor.run_workers = serial_run_workers;
    executor.context = nullptr;
    executor.worker_count = 1;
    return executor;
}

}  // namespace stx_fontpack
