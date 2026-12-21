// An unprofiled unit (README.md): its definition does not cover the call.
#include "project.hpp"

void unprofiled_helper(int value) {
    static_cast<void>(value);
}
