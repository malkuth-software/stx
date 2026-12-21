// STXC dangerous-conversion, allowed forms: implicit conversions that keep
// the value, narrowing ones (the D1 narrowing pass gates them through
// -Wconversion; reported once, there), views of named owners and views that end with the statement,
// views -Wdangling sees (the lifetimebound gate reports those, so this
// rule does not), owner upcasts that destroy as the type they made, and
// text from a pointer that cannot be null (an array is one too: the
// array-decay fixture holds it, since its decay is that rule's): literals,
// string and array buffers, what() of an exception, calls whose every
// return is one of those or that are marked returns_nonnull, and a pointer
// tested against null before the use.
#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fixtures {

class Wide final {
public:
    Wide(const long long value) noexcept : value_(value) {}

    [[nodiscard]] long long value() const noexcept {
        return value_;
    }

private:
    long long value_ = 0;
};

long long take_wide(const Wide wide) {
    return wide.value();
}

long long widened_argument(const int narrow) {
    const long long value = take_wide(narrow);
    return value;
}

long long constant_argument() {
    const long long value = take_wide(7);
    return value;
}

class Small final {
public:
    Small(const int value) noexcept : value_(value) {}

    [[nodiscard]] int value() const noexcept {
        return value_;
    }

private:
    int value_ = 0;
};

int take_small_value(const Small small) {
    return small.value();
}

int narrowed_argument(const double real) {
    const int value = take_small_value(real);
    return value;
}

int fitting_constant() {
    const Small small = 300L;
    return small.value();
}

class Checked final {
public:
    Checked(const long long value) noexcept : value_(static_cast<int>(value)) {}

    [[nodiscard]] int value() const noexcept {
        return value_;
    }

private:
    int value_ = 0;
};

// Narrowing through a user-defined conversion: D1 narrowing's, not this
// rule's.
class Stored final {
public:
    Stored(const long long value) noexcept : value_(value) {}

    operator unsigned int() const noexcept {
        return value_;
    }

private:
    int value_ = 0;
};

int stored_from_wide(const long long wide) {
    const Stored stored = wide;
    const int result = stored;
    return result;
}

class Count final {
public:
    operator bool() const noexcept {
        return count_ != 0U;
    }

    operator unsigned long long() const noexcept {
        return count_;
    }

private:
    unsigned int count_ = 0U;
};

unsigned long long counted(const Count count) {
    const unsigned long long value = count;
    return value;
}

template <typename Value>
class Rebound final {
public:
    Rebound() noexcept = default;

    template <typename Other>
    Rebound(const Rebound<Other>& other) noexcept : size_(other.size()) {}

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

private:
    std::size_t size_ = sizeof(Value);
};

std::size_t rebound() {
    const Rebound<int> ints;
    const Rebound<double> doubles = ints;
    return doubles.size();
}

class Text final {
public:
    explicit Text(const std::string_view text) : text_(text) {}

    operator std::string_view() const noexcept {
        return text_;
    }

private:
    std::string text_;
};

class Bound final {
public:
    explicit Bound(const std::string_view text) : text_(text) {}

    operator std::string_view() const noexcept [[clang::lifetimebound]] {
        return text_;
    }

private:
    std::string text_;
};

Text make_text() {
    return Text(std::string_view("made"));
}

Bound make_bound() {
    return Bound(std::string_view("made"));
}

std::size_t measure(const std::string_view text) {
    return text.size();
}

std::size_t passed_temporary() {
    const std::size_t size = measure(make_text());
    return size;
}

std::size_t named_owner() {
    const Text text = make_text();
    const std::string_view view = text;
    return view.size();
}

std::size_t seen_by_dangling() {
    const std::string_view standard = std::string("standard");
    const std::string_view bound = make_bound();
    return standard.size() + bound.size();
}

std::size_t span_of_named(const std::vector<int>& values) {
    const std::span<const int> view = values;
    return view.size();
}

std::string copied_view(const std::string_view text) {
    const std::string copy(text);
    return copy;
}

struct Shape {
    virtual ~Shape() = default;
    int sides = 0;
};

struct Square final : Shape {
    Square() noexcept {
        sides = 4;
    }
};

struct Plain {
    int value = 0;
};

struct PlainChild final : Plain {
    int more = 0;
};

int owner_upcasts() {
    const std::unique_ptr<Shape> shape = std::make_unique<Square>();
    const std::shared_ptr<Plain> shared = std::make_shared<PlainChild>();
    const std::unique_ptr<Plain> same = std::make_unique<Plain>();
    const int result = (*shape).sides + (*shared).value + (*same).value;
    return result;
}

std::size_t safe_text(const std::string& named, const bool choice) {
    const std::string literal("literal");
    const std::string_view from_string = named.c_str();
    const std::string from_data(named.data());
    const std::string_view chosen = choice ? "yes" : "no";
    const std::string function(__func__);
    const std::array<char, 8> buffer{};
    const std::string from_buffer(buffer.data());
    const std::size_t result = literal.size() + from_string.size() + from_data.size()
                               + chosen.size() + function.size() + from_buffer.size();
    return result;
}

// what() of std::exception and of the classes derived from it: the standard
// makes it a null-terminated string.
class Refused final : public std::runtime_error {
public:
    explicit Refused(const std::string& reason) : std::runtime_error(reason) {}
};

std::string exception_texts(const std::exception& failure, const Refused& refused,
                            const std::invalid_argument& invalid) {
    std::string text(failure.what());
    text += refused.what();
    text.append(invalid.what());
    return text;
}

// A function whose every return is a literal (a name table), one that
// returns another such call, and one marked returns_nonnull.
enum class Shade : unsigned char { light, dark, unset };

const char* shade_name(const Shade shade) noexcept {
    switch (shade) {
    case Shade::light:
        return "light";
    case Shade::dark:
        return "dark";
    default:
        // unset, and a value outside the enumeration: a name either way.
        return shade == Shade::unset ? "unset" : "unknown";
    }
}

const char* shade_or_default(const Shade shade, const bool known) noexcept {
    if (!known) {
        return "default";
    }
    return shade_name(shade);
}

[[gnu::returns_nonnull]] const char* declared_name(int value) noexcept;

class Names final {
public:
    [[nodiscard]] const char* name() const noexcept {
        return "named";
    }
};

std::size_t named_texts(const Shade shade, const Names& names) {
    const std::string first(shade_name(shade));
    const std::string_view second = shade_or_default(shade, true);
    std::string third;
    third += declared_name(3);
    third += names.name();
    const std::size_t result = first.size() + second.size() + third.size();
    return result;
}

// A pointer tested against null before the use: the arm of a conditional,
// the right of && and ||, an if's branch, and after an if that leaves.
std::size_t checked_texts(const char* const text, const char* loose) {
    const std::string_view chosen = text != nullptr ? std::string_view(text) : std::string_view{};
    const std::string_view other = loose == nullptr ? std::string_view{} : std::string_view(loose);
    const bool same = text != nullptr && std::string_view(text) == "same";
    const bool empty = !text || std::string_view(text).empty();
    std::size_t result = chosen.size() + other.size();
    if (text) {
        const std::string copy(text);
        result += copy.size();
    } else {
        result += 1U;
    }
    if (same || empty) {
        result += 1U;
    }
    return result;
}

std::size_t kept_name(const Shade shade) {
    const char* const name = shade_name(shade);
    const char* const braced{"braced"};
    const std::string copy(name);
    const std::string_view view = braced;
    const std::size_t result = copy.size() + view.size();
    return result;
}

std::size_t after_guard(const char* const text) {
    if (text == nullptr) {
        return 0U;
    }
    const std::string copy(text);
    return copy.size();
}

class Site final {
public:
    [[nodiscard]] std::string_view site() const& noexcept {
        return site_ != nullptr ? std::string_view(site_) : std::string_view("none");
    }
    std::string_view site() const&& = delete;

private:
    const char* site_ = nullptr;
};

} // namespace fixtures
