// STXC special-members, asks that say nothing: no finding.
namespace fixtures {

void release(int* value) noexcept;

// Copy deleted, destructor declared, no move declared: the user-declared
// copy suppresses the implicit move, so the class is not moved either.
class Scope final {
public:
    explicit Scope(int* value) noexcept : value_(value) {}
    ~Scope() { release(value_); }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    int* value_ = nullptr;
};

// Copy and move all deleted, no destructor declared: neither copied nor
// moved, and its implicit destructor is the only one it can have.
class Hold final {
public:
    Hold() noexcept {}
    Hold(const Hold&) = delete;
    Hold& operator=(const Hold&) = delete;
    Hold(Hold&&) = delete;
    Hold& operator=(Hold&&) = delete;
};

// All five declared.
class Whole final {
public:
    Whole() noexcept = default;
    ~Whole() = default;
    Whole(const Whole&) = default;
    Whole& operator=(const Whole&) = default;
    Whole(Whole&&) noexcept = default;
    Whole& operator=(Whole&&) noexcept = default;
};

// None declared.
struct Plain final {
    int value = 0;
};

} // namespace fixtures
