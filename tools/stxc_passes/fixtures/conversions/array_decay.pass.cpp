// STXC array-decay, allowed forms: indexing keeps the bound, a range for
// and sizeof read it, a string literal carries it as its terminator, and
// a constant array a literal initializes is that literal under a name,
// a named helper (fixtures::Bounded, in the test's helper list) keeps it
// beside the pointer, and an extent check (a local Bounded made from the
// array: the test also names it an extent check) registers the array for
// the rest of its block. A plain call that passes the array's own element
// count beside it keeps the bound with the pointer.
namespace fixtures {

struct Bounded final {
    template <unsigned long Count>
    explicit Bounded(const int (&array)[Count]) noexcept : data(array), count(Count) {}

    const int* data = nullptr;
    unsigned long count = 0U;
};

int indexed() {
    const int table[3] = {1, 2, 3};
    const int total = table[0] + table[2];
    return total;
}

int nested_index() {
    const int grid[2][2] = {{1, 2}, {3, 4}};
    const int corner = grid[1][1];
    return corner;
}

int ranged() {
    const int table[3] = {1, 2, 3};
    int total = 0;
    for (const int value : table) {
        total += value;
    }
    return total;
}

unsigned long counted() {
    const int table[3] = {1, 2, 3};
    const unsigned long count = sizeof(table) / sizeof(table[0]);
    return count;
}

const char* literal() {
    const char* const text = "text";
    return text;
}

// Arms of one length: the conditional is the char[3] that decays.
const char* chosen_literal(const bool on) {
    const char* const text = on ? "on" : "no";
    return text;
}

const char* nested_literal(const int level) {
    const char* const text = level == 0 ? "low" : (level == 1 ? "mid" : "top");
    return text;
}

// A constant array a string literal initializes is that literal under a
// name: as terminated, and it cannot change.
inline constexpr char named_message[] = "index out of range";

const char* named_literal() {
    const char* const text = named_message;
    return text;
}

const char* local_named_literal(const bool posix) {
    constexpr char posix_directory[] = "posix/";
    static const char right_directory[] = "right/";
    const char* const text = posix ? posix_directory : right_directory;
    return text;
}

const char* function_name() {
    const char* const name = __func__;
    return name;
}

int through_helper() {
    const int table[2] = {1, 2};
    const Bounded bounded(table);
    const int last = bounded.data[bounded.count - 1U];
    return last;
}

int sum_pointer(const int* const values, const unsigned long count) {
    int total = 0;
    for (unsigned long index = 0U; index < count; ++index) {
        total += values[index];
    }
    return total;
}

int registered_by_extent_check() {
    const int table[2] = {1, 2};
    const Bounded extent(table);
    const int total = sum_pointer(table, 2U) + static_cast<int>(extent.count);
    return total;
}

int registered_in_a_block() {
    int total = 0;
    {
        const int table[2] = {1, 2};
        const Bounded extent(table);
        total = sum_pointer(table, extent.count);
    }
    return total;
}

int passed_with_its_own_size() {
    const int table[4] = {1, 2, 3, 4};
    const int total = sum_pointer(table, 4U);
    return total;
}

constexpr unsigned long chunk_count = 3U;

int passed_with_its_named_size() {
    int table[chunk_count] = {1, 2, 3};
    const int total = sum_pointer(table, chunk_count);
    return total;
}

unsigned long fill(char* const bytes, const unsigned long count) {
    for (unsigned long index = 0U; index < count; ++index) {
        bytes[index] = 'x';
    }
    return count;
}

unsigned long passed_with_sizeof_of_chars() {
    char buffer[8] = {};
    const unsigned long filled = fill(buffer, sizeof(buffer));
    return filled + static_cast<unsigned long>(buffer[0]);
}

int reference_parameter(const int (&values)[4]) {
    const int first = values[0];
    return first;
}

} // namespace fixtures
