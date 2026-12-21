// STXC virtual-base, forbidden forms: a derived-to-base conversion through
// a virtual base of an object reached through a pointer or a reference.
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

int through_pointer(const Joined* const joined) {
    const Base* const base = joined; // expect: stxc-virtual-base
    const int value = (*base).read();
    return value;
}

int member_through_reference(const Left& left) {
    const int value = left.read(); // expect: stxc-virtual-base
    return value;
}

int written_cast(const Joined& joined) {
    const Base& base = static_cast<const Base&>(joined); // expect: stxc-virtual-base
    const int value = base.state;
    return value;
}

} // namespace fixtures
