// STXC special-members, classes that can be copied or moved by accident:
// each reported on its head line.
namespace fixtures {

void release(int* value) noexcept;

// A destructor that frees, and implicit copies that share what it frees.
class Owner final { // expect: cppcoreguidelines-special-member-functions
public:
    explicit Owner(int* value) noexcept : value_(value) {}
    ~Owner() { release(value_); }

private:
    int* value_ = nullptr;
};

// A copy that is not deleted, and no move: an rvalue copies.
class Copied final { // expect: cppcoreguidelines-special-member-functions
public:
    explicit Copied(int* value) noexcept : value_(value) {}
    ~Copied() { release(value_); }
    Copied(const Copied& other) noexcept : value_(other.value_) {}
    Copied& operator=(const Copied& other) noexcept {
        value_ = other.value_;
        return *this;
    }

private:
    int* value_ = nullptr;
};

// Copy deleted, but a move that is not deleted and no destructor declared.
class Moved final { // expect: cppcoreguidelines-special-member-functions
public:
    explicit Moved(int* value) noexcept : value_(value) {}
    Moved(const Moved&) = delete;
    Moved& operator=(const Moved&) = delete;
    Moved(Moved&& other) noexcept : value_(other.value_) { other.value_ = nullptr; }
    Moved& operator=(Moved&& other) noexcept {
        value_ = other.value_;
        other.value_ = nullptr;
        return *this;
    }

private:
    int* value_ = nullptr;
};

// Only the copy constructor deleted: the copy assignment is implicit.
class Half final { // expect: cppcoreguidelines-special-member-functions
public:
    explicit Half(int* value) noexcept : value_(value) {}
    ~Half() { release(value_); }
    Half(const Half&) = delete;

private:
    int* value_ = nullptr;
};

} // namespace fixtures
