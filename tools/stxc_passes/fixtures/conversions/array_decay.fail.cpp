// STXC array-decay, forbidden forms: an array becomes a pointer to its
// first element and its bound is lost, and no extent check, named helper or
// count of its own size beside it re-establishes it.
#include <string>

namespace fixtures {

// The named extent check (the test's lists name it a decay helper and an
// extent check) that registers an array, as the FFT kernels'
// CheckedLocalExtent does.
struct Bounded final {
    template <unsigned long Count>
    explicit Bounded(const int (&array)[Count]) noexcept : data(array), count(Count) {}

    const int* data = nullptr;
    unsigned long count = 0U;
};

int sum_pointer(const int* const values, const unsigned long count) {
    int total = 0;
    for (unsigned long index = 0U; index < count; ++index) {
        total += values[index];
    }
    return total;
}

// A conditional of named arrays of one length: the conditional is the
// array that decays, and neither arm is a literal.
const char* chosen_array(const bool first) {
    static const char left[3] = {'a', 'b', '\0'};
    static const char right[3] = {'c', 'd', '\0'};
    const char* const text = first ? left : right; // expect: stxc-array-decay
    return text;
}

// A mutable array a literal initializes is a buffer, not a literal: a
// write can remove its terminator.
const char* mutable_literal_copy() {
    static char buffer[] = "abc";
    const char* const text = buffer; // expect: stxc-array-decay
    return text;
}

int passed_as_pointer() {
    const int table[4] = {1, 2, 3, 4};
    const int total = sum_pointer(table, 3U); // expect: stxc-array-decay
    return total;
}

// A count beside the array that is not its size: computed, or the size
// in bytes of an array of wider elements.
int passed_with_a_computed_count(const unsigned long count) {
    const int table[4] = {1, 2, 3, 4};
    const int total = sum_pointer(table, count); // expect: stxc-array-decay
    return total;
}

int passed_with_its_size_in_bytes() {
    const int table[4] = {1, 2, 3, 4};
    const int total = sum_pointer(table, sizeof(table)); // expect: stxc-array-decay
    return total;
}

// The size given, but not beside it: the count comes first.
int count_first(const unsigned long count, const int* const values) {
    return count == 0U ? 0 : values[0];
}

int passed_after_its_size() {
    const int table[2] = {1, 2};
    const int first = count_first(2U, table); // expect: stxc-array-decay
    return first;
}

int held_as_pointer() {
    static const int table[2] = {1, 2};
    const int* const first = table; // expect: stxc-array-decay
    return *first;
}

int pointer_arithmetic() {
    const int table[3] = {1, 2, 3};
    const int* const end = table + 3; // expect: stxc-array-decay
    return *(end - 1);
}

int sum_parameter(const int values[4]) { // expect: stxc-array-decay-parameter
    const int total = values[0] + values[3];
    return total;
}

template <typename Element, unsigned long Count>
const Element* start_of(const Element (&array)[Count]) {
    const Element* const start = array; // expect: stxc-array-decay
    return start;
}

int use_start() {
    const int table[2] = {5, 6};
    const int first = *start_of(table);
    return first;
}

#define FIXTURE_FIRST(values) sum_pointer(values, 1U)

int decayed_in_macro() {
    const int table[2] = {7, 8};
    const int first = FIXTURE_FIRST(table); // expect: stxc-array-decay
    return first;
}

int decayed_before_its_check() {
    const int table[2] = {1, 2};
    const int total = sum_pointer(table, 1U); // expect: stxc-array-decay
    const Bounded extent(table);
    return total + static_cast<int>(extent.count);
}

int decayed_after_its_check_ended() {
    const int table[2] = {1, 2};
    {
        const Bounded extent(table);
        static_cast<void>(extent);
    }
    const int total = sum_pointer(table, 1U); // expect: stxc-array-decay
    return total;
}

int other_array_registered() {
    const int table[2] = {1, 2};
    const int other[2] = {3, 4};
    const Bounded extent(other);
    const int total = sum_pointer(table, 1U) + static_cast<int>(extent.count); // expect: stxc-array-decay
    return total;
}

// A helper that keeps the bound beside its pointer, but is not an extent
// check (the test names it a decay helper only): it registers nothing.
struct Viewed final {
    template <unsigned long Count>
    explicit Viewed(const int (&array)[Count]) noexcept : data(array), count(Count) {}

    const int* data = nullptr;
    unsigned long count = 0U;
};

int helper_is_not_a_check() {
    const int table[2] = {1, 2};
    const Viewed viewed(table);
    const int total = sum_pointer(table, viewed.count); // expect: stxc-array-decay
    return total;
}

// An array is never null, so text from one is not dangerous-conversion's;
// its decay still loses the bound.
unsigned long text_from_array() {
    const char letters[4] = {'a', 'b', 'c', '\0'};
    const std::string text(letters); // expect: stxc-array-decay
    return text.size();
}

} // namespace fixtures
