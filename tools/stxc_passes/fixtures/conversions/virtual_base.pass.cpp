// STXC virtual-base, allowed forms: an object named by value or a
// temporary (its own expression establishes that it is alive), a
// non-virtual base, and a named helper (fixtures::read_through, in the
// test's helper list).
namespace fixtures {

struct Base {
    int state = 0;

    [[nodiscard]] int read() const noexcept {
        return state;
    }
};

struct Left : virtual Base {};
struct Right : virtual Base {};
struct Joined final : Left, Right {};
struct Plain final : Base {};

int read_through(const Left& left) {
    const int value = left.read();
    return value;
}

int by_value() {
    const Joined joined{};
    const int value = joined.read();
    return value;
}

int temporary() {
    const int value = Joined{}.read();
    return value;
}

int non_virtual(const Plain& plain) {
    const Base& base = plain;
    const int value = base.read();
    return value;
}

int helper_call(const Joined& joined) {
    const int value = read_through(joined);
    return value;
}

} // namespace fixtures
