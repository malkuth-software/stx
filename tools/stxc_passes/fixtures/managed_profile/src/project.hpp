#pragma once

// The project's own declarations (in the check's scope).
void unprofiled_helper(int value);

inline int twice(int value) {
    return value * 2;
}

struct Shape {
    virtual int area() const;
};

struct Remote : Shape {
    int area() const override;
};
