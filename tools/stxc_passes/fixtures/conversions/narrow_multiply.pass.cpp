// STXC narrow-multiply, allowed forms: the product is unsigned, wider than
// int, or cannot exceed INT_MAX; addition and shifts are not reported.
using u16 = unsigned short;

namespace fixtures {

unsigned int widened_both(const u16 width, const u16 height) {
    const unsigned int area = static_cast<unsigned int>(width) * static_cast<unsigned int>(height);
    return area;
}

unsigned int widened_one(const u16 width, const u16 height) {
    const unsigned int area = static_cast<unsigned int>(width) * height;
    return area;
}

int doubled(const u16 count) {
    const int result = count * 2;
    return result;
}

int bytes_by_units(const unsigned char bytes, const u16 units) {
    const int result = bytes * units;
    return result;
}

int summed(const u16 left, const u16 right) {
    const int result = left + right;
    return result;
}

int shifted(const u16 value) {
    const int result = value << 4;
    return result;
}

unsigned long long wide_unsigned(const u16 count, const unsigned long long stride) {
    const unsigned long long result = count * stride;
    return result;
}

long long wide_signed(const u16 count, const long long stride) {
    const long long result = count * stride;
    return result;
}

template <typename Element>
Element squared(const Element value) {
    const Element result = value * value;
    return result;
}

unsigned int use_squared(const unsigned int value) {
    const unsigned int result = squared<unsigned int>(value);
    return result;
}

} // namespace fixtures
