#pragma once

// The host's declarations (outside the check's scope).
struct Shape;

extern "C" void host_visit(void (*visitor)(int));
const Shape& host_shape();
