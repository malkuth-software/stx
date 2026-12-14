// Stage 2: members during construction.
#include <optional>

namespace fixture {

class Gauge {
public:
    explicit Gauge(const bool calibrated) { // expect: cond-init-member
        if (calibrated) {
            offset_ = 4;
        }
    }
    [[nodiscard]] int offset() const {
        return offset_;
    }

private:
    int offset_;
};

class Meter {
public:
    explicit Meter(const bool calibrated) : offset_(calibrated ? 4 : 1) {}
    [[nodiscard]] int offset() const {
        return offset_;
    }

private:
    int offset_;
};

class Reading {
public:
    Reading(const bool present, const int raw) { // expect: cond-init-member-state
        if (present) {
            value_ = raw * 2;
        }
    }
    [[nodiscard]] int value() const {
        return value_;
    }

private:
    int value_ = 0;
};

class CarriedReading {
public:
    CarriedReading(const bool present, const int raw) {
        if (present) {
            value_ = raw * 2;
        }
    }
    [[nodiscard]] int value() const {
        const int result = value_.value_or(-1);
        return result;
    }

private:
    std::optional<int> value_;
};

class Accumulator {
public:
    explicit Accumulator(const int start) {
        doubled_ = base_ * 2; // expect: cond-init-member
        base_ = start;
    }
    [[nodiscard]] int doubled() const {
        return doubled_;
    }

private:
    int base_;
    int doubled_;
};

class Window {
public:
    Window() {
        reset();
    }
    void reset() {
        width_ = 640;
        height_ = 480;
    }
    [[nodiscard]] int area() const {
        return width_ * height_;
    }

private:
    int width_;
    int height_;
};

int use_members() {
    const Gauge gauge(true);
    const Meter meter(false);
    const Reading reading(true, 3);
    const CarriedReading carried(false, 2);
    const Accumulator accumulator(5);
    const Window window;
    const int result = gauge.offset() + meter.offset() + reading.value() + carried.value() + accumulator.doubled()
                       + window.area();
    return result;
}

} // namespace fixture
