// The regression fixture: the value-preserving conversions the four bans
// leave allowed (integrity upgrade, section 3), implicit user-defined ones
// included. No rule reports any of them.
#include <memory>
#include <string>
#include <string_view>

namespace fixtures {

enum Colour { red, green, blue };

struct Shape {
    int sides = 0;
};

struct Circle final : Shape {};

double widened_integer(const int value) {
    const double result = value;
    return result;
}

double widened_float(const float value) {
    const double result = value;
    return result;
}

int enumerator_value(const Colour colour) {
    const int result = colour;
    return result;
}

const void* erased_pointer(const int* const pointer) {
    const void* const result = pointer;
    return result;
}

bool mixed_comparison(const int left, const double right) {
    const bool result = left < right;
    return result;
}

long long widened_signed(const int value) {
    const long long result = value;
    return result;
}

unsigned int promoted_unsigned(const unsigned short value) {
    const unsigned int result = value;
    return result;
}

int promoted_sum(const unsigned short left, const unsigned short right) {
    const int result = left + right;
    return result;
}

const Shape& non_virtual_base(const Circle& circle) {
    const Shape& shape = circle;
    return shape;
}

double product_of_doubles(const float scale, const double value) {
    const double result = scale * value;
    return result;
}

class Distance final {
public:
    Distance(const double metres) noexcept : metres_(metres) {}

    operator double() const noexcept {
        return metres_;
    }

private:
    double metres_ = 0.0;
};

double implicit_widening(const int metres) {
    const Distance distance = metres;
    const double result = distance;
    return result;
}

struct Node {
    virtual ~Node() = default;
};

struct Leaf final : Node {};

bool owner_to_virtual_base() {
    const std::unique_ptr<Node> node = std::make_unique<Leaf>();
    const bool result = node != nullptr;
    return result;
}

std::string copied_text(const std::string_view text) {
    const std::string result(text);
    return result;
}

} // namespace fixtures
