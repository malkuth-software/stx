// Stage 4: out-parameters, through per-function summaries.
#include <optional>

namespace fixture {

bool parse_digit(const char text, int& digit) {
    if (text >= '0' && text <= '9') {
        digit = text - '0';
        return true;
    }
    return false;
}

int digit_unchecked(const char text) {
    int digit = 0;
    static_cast<void>(parse_digit(text, digit));
    return digit; // expect: cond-init-out
}

int digit_checked(const char text) {
    int digit = 0;
    if (parse_digit(text, digit)) {
        return digit;
    }
    return -1;
}

int digit_checked_later(const char text) {
    int digit = 0;
    const bool parsed = parse_digit(text, digit);
    if (parsed) {
        return digit;
    }
    return -1;
}

bool find_slot(const int key, int* slot) {
    if (key < 0) {
        return false;
    }
    *slot = key * 2;
    return true;
}

int slot_checked(const int key) {
    int slot = 0;
    if (find_slot(key, &slot)) {
        return slot;
    }
    return 0;
}

int slot_unchecked(const int key) {
    int slot = 0;
    static_cast<void>(find_slot(key, &slot));
    return slot; // expect: cond-init-out
}

// No body in this unit: the trace cannot establish when it writes, so a
// read after it is rejected, tested or not.
bool read_sensor(int& reading);

int sensor_tested(const int fallback) {
    int reading = 0;
    if (!read_sensor(reading)) {
        return fallback;
    }
    return reading; // expect: cond-init-out
}

std::optional<int> digit_of(const char text) {
    if (text >= '0' && text <= '9') {
        return text - '0';
    }
    return std::nullopt;
}

int digit_carried(const char text) {
    const std::optional<int> digit = digit_of(text);
    const int result = digit.value_or(-1);
    return result;
}

} // namespace fixture
