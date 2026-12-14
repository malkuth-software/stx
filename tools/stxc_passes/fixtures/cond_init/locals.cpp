// Stage 1: placeholder locals.
#include <optional>

namespace fixture {

int conditional_then_unguarded(const bool ready, const int input) {
    int value = 0;
    if (ready) {
        value = input * 2;
    }
    return value; // expect: cond-init-local
}

int conditional_then_guarded(const bool ready, const int input) {
    int value = 0;
    if (ready) {
        value = input * 2;
    }
    if (ready) {
        return value;
    }
    return -1;
}

int comparison_guard(const int count) {
    int total = 0;
    if (count > 0) {
        total = count * 3;
    }
    if (!(count <= 0)) {
        return total;
    }
    return 0;
}

int uninitialised_then_unguarded(const int count) {
    int total;
    if (count > 0) {
        total = count;
    }
    return total; // expect: cond-init-local
}

int guard_changes_between(bool ready, const int input) {
    int value = 0;
    if (ready) {
        value = input * 5;
    }
    ready = input > 3;
    if (ready) {
        return value; // expect: cond-init-local
    }
    return 0;
}

int found_in_loop(const int* values, const int count, const int wanted) {
    int index;
    for (int position = 0; position < count; ++position) {
        if (values[position] == wanted) {
            index = position;
        }
    }
    return index; // expect: cond-init-local
}

struct Node {
    int value = 0;
};

int pointer_tested(Node* candidate, const bool take) {
    Node* chosen = nullptr;
    if (take) {
        chosen = candidate;
    }
    if (chosen != nullptr) {
        return (*chosen).value;
    }
    return 0;
}

int pointer_untested(Node* candidate, const bool take) {
    Node* chosen = nullptr;
    if (take) {
        chosen = candidate;
    }
    return (*chosen).value; // expect: cond-init-local
}

std::optional<int> carried(const bool ready, const int input) {
    std::optional<int> value;
    if (ready) {
        value = input * 2;
    }
    return value;
}

int carried_read(const bool ready, const int input) {
    const std::optional<int> value = carried(ready, input);
    const int result = value.value_or(-1);
    return result;
}

} // namespace fixture
