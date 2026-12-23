// The managed-profile check's main unit (README.md), compiled as
// stxlib_managed_profile compiles content.
#include "managed_thread.hpp"
#include "project.hpp"
#include "../host/host.hpp"

namespace {

int doubled(int value) {
    return value * 2;
}

void visit_one(int value) {
    unprofiled_helper(value); // expect: managed-uncovered-callee
}

template <typename Function>
void apply_all(Function function) {
    for (int index = 0; index < 4; ++index) {
        function(index);
    }
}

STXLIB_MANAGED_BOUNDARY void transaction(int value) {
    unprofiled_helper(value);
    asm volatile("" ::: "memory");
}

} // namespace

void never_started(int value) {
    unprofiled_helper(value);
    asm volatile("" ::: "memory");
}

int Shape::area() const {
    return 1;
}

void entry(const stxlib::StopSignal& stop, void* context) noexcept {
    static_cast<void>(stop);
    int* values = static_cast<int*>(context);
    values[0] = doubled(values[0]);
    apply_all([values](int index) {
        unprofiled_helper(values[index]); // expect: managed-uncovered-callee
    });
    transaction(values[1]);
    host_visit(visit_one); // expect: managed-foreign-callback
    int (*pointer)(int) = &twice; // expect: managed-inline-target
    values[2] = pointer(values[2]); // expect: managed-indirect-call
    const Shape& shape = host_shape();
    values[3] = shape.area(); // expect: managed-virtual-call
    asm volatile("" ::: "memory"); // expect: managed-inline-asm
    stxlib::ManagedThread::heartbeat();
}

void launch(int* values) {
    stxlib::ManagedThread::start(&entry, values);
}
