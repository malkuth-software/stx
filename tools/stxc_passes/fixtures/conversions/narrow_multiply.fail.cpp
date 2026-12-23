// STXC narrow-multiply, forbidden forms: a product computed in int from a
// promoted unsigned operand narrower than int, which can overflow int.
using u16 = unsigned short;

namespace fixtures {

int product_of_two(const u16 width, const u16 height) {
    const int area = width * height; // expect: stxc-narrow-multiply
    return area;
}

int product_of_utf16(const char16_t unit, const char16_t scale) {
    const int product = unit * scale; // expect: stxc-narrow-multiply
    return product;
}

int product_with_int(const unsigned short count, const int stride) {
    const int product = count * stride; // expect: stxc-narrow-multiply
    return product;
}

int product_with_large_constant(const u16 count) {
    const int product = count * 40000; // expect: stxc-narrow-multiply
    return product;
}

void scaled_in_place(u16& value, const u16 factor) {
    value *= factor; // expect: stxc-narrow-multiply
}

// A template is judged as instantiated: Element is u16 below.
template <typename Element>
Element squared(const Element value) {
    const Element result = static_cast<Element>(value * value); // expect: stxc-narrow-multiply
    return result;
}

#define FIXTURE_AREA(width, height) ((width) * (height))

int product_in_macro(const u16 width, const u16 height) {
    const int area = FIXTURE_AREA(width, height); // expect: stxc-narrow-multiply
    return area;
}

u16 use_squared(const u16 value) {
    const u16 result = squared<u16>(value);
    return result;
}

} // namespace fixtures
