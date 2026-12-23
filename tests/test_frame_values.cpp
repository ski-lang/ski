#include "frame_values.h"

#include "valuetype.h"

#include <cstdio>
#include <utility>

namespace {

bool check(bool condition, const char *message) {
    if (!condition)
        std::fprintf(stderr, "%s\n", message);
    return condition;
}

} // namespace

int main() {
    ski::frame_values values;
    values.resize(2);
    values.reset(0, newintval(1));
    values.reset(1, newintval(2));
    if (!check(values.size() == 2, "resize failed") ||
        !check(((struct int_value_t *)values[0])->value == 1,
               "store failed"))
        return 1;

    values.reset(0, newintval(3));
    if (!check(((struct int_value_t *)values[0])->value == 3,
               "replace failed"))
        return 1;

    struct value_t *taken = values.take(1);
    if (!check(taken != nullptr && values[1] == nullptr, "take failed"))
        return 1;
    freeval(taken);

    values.push_back(newintval(4));
    values.clear();
    if (!check(values.empty(), "clear failed"))
        return 1;

    values.resize(1);
    values.reset(0, newintval(5));
    ski::frame_values moved(std::move(values));
    if (!check(moved.size() == 1 &&
                   ((struct int_value_t *)moved[0])->value == 5,
               "move failed"))
        return 1;

    values.resize(1);
    values.reset(0, newintval(6));
    if (!check(((struct int_value_t *)values[0])->value == 6,
               "moved-from reuse failed"))
        return 1;

    std::printf("ok: frame values\n");
    return 0;
}
