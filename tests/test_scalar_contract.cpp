#include "scalar_contract.h"

#include "runtime_context.h"
#include "value_runtime.h"
#include "valuetype.h"

#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::string g_error;

void capture_error(const char *message) {
    g_error = message ? message : "";
}

struct value_guard {
    struct value_t *value = nullptr;
    explicit value_guard(struct value_t *v = nullptr) : value(v) {}
    ~value_guard() {
        if (value)
            freeval(value);
    }
    value_guard(const value_guard &) = delete;
    value_guard &operator=(const value_guard &) = delete;
    struct value_t *release() {
        struct value_t *result = value;
        value = nullptr;
        return result;
    }
};

bool both_float_equal(double a, double b) {
    if (std::isnan(a) && std::isnan(b))
        return true;
    if (a == 0.0 && b == 0.0)
        return std::signbit(a) == std::signbit(b);
    return a == b;
}

bool same_value(const struct value_t *a, const struct value_t *b) {
    if (!a || !b)
        return a == b;
    if (a->type != b->type)
        return false;
    switch (a->type) {
        case T_int:
            return ((const struct int_value_t *)a)->value ==
                   ((const struct int_value_t *)b)->value;
        case T_float:
            return both_float_equal(
                ((const struct float_value_t *)a)->value,
                ((const struct float_value_t *)b)->value);
        case T_bool:
            return ((const struct bool_value_t *)a)->value ==
                   ((const struct bool_value_t *)b)->value;
        case T_null:
            return true;
        default:
            return false;
    }
}

bool compare_apply(const char *label, struct value_t *reference,
                   struct value_t *actual, const std::string &ref_error,
                   const std::string &actual_error) {
    const bool ok = same_value(reference, actual) &&
                    ref_error == actual_error;
    if (!ok) {
        std::fprintf(stderr,
                     "scalar contract mismatch: %s (ref_error='%s' "
                     "actual_error='%s')\n",
                     label, ref_error.c_str(), actual_error.c_str());
    }
    if (reference)
        freeval(reference);
    if (actual)
        freeval(actual);
    return ok;
}

bool test_int_binary() {
    const long long values[] = {
        0LL, 1LL, -1LL, 2LL, -2LL, 7LL, -7LL, 63LL, 64LL, -64LL,
        LLONG_MAX, LLONG_MIN, LLONG_MIN + 1, LLONG_MAX - 1,
        0x12345678LL, -0x12345678LL,
    };
    const char ops[] = {'+', '-', '*', '/', '%', '&', '|', '^',
                        's', 'r', 'z'};
    bool ok = true;
    for (char op : ops) {
        for (long long lhs : values) {
            for (long long rhs : values) {
                value_guard left(newintval(lhs));
                value_guard right(newintval(rhs));
                g_error.clear();
                value_guard ref(apply_binary_value(op, left.value, right.value));
                const std::string ref_error = g_error;
                g_error.clear();
                value_guard actual(
                    ski::scalar::apply_int_binary(op, lhs, rhs));
                const std::string actual_error = g_error;
                char label[128];
                std::snprintf(label, sizeof(label),
                              "int %lld %c %lld", lhs, op, rhs);
                if (!compare_apply(label, ref.release(), actual.release(),
                                   ref_error, actual_error))
                    ok = false;
            }
        }
    }
    return ok;
}

bool test_float_binary() {
    const double values[] = {
        0.0, -0.0, 1.0, -1.0, 2.5, -2.5, INFINITY, -INFINITY,
        NAN, 1e300, -1e300, 1e-300,
    };
    const char ops[] = {'+', '-', '*', '/', '%'};
    bool ok = true;
    for (char op : ops) {
        for (double lhs : values) {
            for (double rhs : values) {
                value_guard left(newfloatval(lhs));
                value_guard right(newfloatval(rhs));
                g_error.clear();
                value_guard ref(apply_binary_value(op, left.value, right.value));
                const std::string ref_error = g_error;
                g_error.clear();
                value_guard actual(
                    ski::scalar::apply_float_binary(op, lhs, rhs));
                const std::string actual_error = g_error;
                char label[128];
                std::snprintf(label, sizeof(label),
                              "float %g %c %g", lhs, op, rhs);
                if (!compare_apply(label, ref.release(), actual.release(),
                                   ref_error, actual_error))
                    ok = false;
            }
        }
    }
    return ok;
}

bool test_unary_and_increment() {
    const long long ints[] = {
        0LL, 1LL, -1LL, 42LL, -42LL, LLONG_MAX, LLONG_MIN,
    };
    const double floats[] = {0.0, -0.0, 1.5, -1.5, INFINITY, NAN};
    bool ok = true;
    for (long long value : ints) {
        value_guard input(newintval(value));
        g_error.clear();
        value_guard ref(apply_unary_negate(input.value));
        const std::string ref_error = g_error;
        g_error.clear();
        value_guard actual(ski::scalar::apply_int_negate(value));
        const std::string actual_error = g_error;
        char label[64];
        std::snprintf(label, sizeof(label), "int negate %lld", value);
        if (!compare_apply(label, ref.release(), actual.release(), ref_error,
                           actual_error))
            ok = false;
        for (int delta : {-1, 1}) {
            value_guard input_copy(newintval(value));
            g_error.clear();
            value_guard ref_inc(apply_increment(input_copy.value, delta));
            const std::string ref_inc_error = g_error;
            long long incremented = 0;
            char label2[64];
            std::snprintf(label2, sizeof(label2),
                          "increment %lld %+d", value, delta);
            if (!ski::scalar::increment_int(value, delta, incremented)) {
                if (ref_inc.value != nullptr ||
                    ref_inc_error != "integer overflow") {
                    std::fprintf(stderr,
                                 "increment error mismatch: %s err='%s'\n",
                                 label2, ref_inc_error.c_str());
                    ok = false;
                }
                continue;
            }
            value_guard actual_inc(newintval(incremented));
            if (!compare_apply(label2, ref_inc.release(),
                               actual_inc.release(), ref_inc_error, ""))
                ok = false;
        }
    }
    for (double value : floats) {
        value_guard input(newfloatval(value));
        g_error.clear();
        value_guard ref(apply_unary_negate(input.value));
        const std::string ref_error = g_error;
        g_error.clear();
        value_guard actual(ski::scalar::apply_float_negate(value));
        const std::string actual_error = g_error;
        char label[64];
        std::snprintf(label, sizeof(label), "float negate %g", value);
        if (!compare_apply(label, ref.release(), actual.release(), ref_error,
                           actual_error))
            ok = false;
        for (int delta : {-1, 1}) {
            value_guard input_copy(newfloatval(value));
            g_error.clear();
            value_guard ref_inc(apply_increment(input_copy.value, delta));
            const std::string ref_inc_error = g_error;
            double incremented = 0.0;
            ski::scalar::increment_float(value, delta, incremented);
            value_guard actual_inc(newfloatval(incremented));
            char label2[64];
            std::snprintf(label2, sizeof(label2),
                          "float increment %g %+d", value, delta);
            if (!compare_apply(label2, ref_inc.release(),
                               actual_inc.release(), ref_inc_error, ""))
                ok = false;
        }
    }
    return ok;
}

bool test_compare_and_truthy() {
    bool ok = true;
    const long long ints[] = {0LL, 1LL, -1LL, LLONG_MIN, LLONG_MAX};
    for (int code = 1; code <= 6; ++code) {
        for (long long lhs : ints) {
            for (long long rhs : ints) {
                value_guard left(newintval(lhs));
                value_guard right(newintval(rhs));
                value_guard ref(do_compare(code, left.value, right.value));
                bool actual = false;
                if (!ski::scalar::compare_int(code, lhs, rhs, actual)) {
                    std::fprintf(stderr, "compare_int failed\n");
                    ok = false;
                    continue;
                }
                const bool expected =
                    ref.value && ref.value->type == T_bool &&
                    ((const struct bool_value_t *)ref.value)->value;
                if (actual != expected) {
                    std::fprintf(stderr,
                                 "compare_int mismatch code=%d lhs=%lld "
                                 "rhs=%lld\n",
                                 code, lhs, rhs);
                    ok = false;
                }
            }
        }
    }
    const double floats[] = {0.0, -0.0, 1.0, -1.0, NAN, INFINITY};
    for (int code = 1; code <= 6; ++code) {
        for (double lhs : floats) {
            for (double rhs : floats) {
                value_guard left(newfloatval(lhs));
                value_guard right(newfloatval(rhs));
                value_guard ref(do_compare(code, left.value, right.value));
                bool actual = false;
                if (!ski::scalar::compare_float(code, lhs, rhs, actual)) {
                    std::fprintf(stderr, "compare_float failed\n");
                    ok = false;
                    continue;
                }
                const bool expected =
                    ref.value && ref.value->type == T_bool &&
                    ((const struct bool_value_t *)ref.value)->value;
                if (actual != expected) {
                    std::fprintf(stderr,
                                 "compare_float mismatch code=%d lhs=%g "
                                 "rhs=%g\n",
                                 code, lhs, rhs);
                    ok = false;
                }
            }
        }
    }
    for (int code : {3, 4}) {
        for (int lhs : {0, 1}) {
            for (int rhs : {0, 1}) {
                value_guard left(newboolval(lhs != 0));
                value_guard right(newboolval(rhs != 0));
                value_guard ref(do_compare(code, left.value, right.value));
                bool actual = false;
                if (!ski::scalar::compare_bool(code, lhs != 0, rhs != 0,
                                               actual)) {
                    std::fprintf(stderr, "compare_bool failed\n");
                    ok = false;
                    continue;
                }
                const bool expected =
                    ref.value && ref.value->type == T_bool &&
                    ((const struct bool_value_t *)ref.value)->value;
                if (actual != expected) {
                    std::fprintf(stderr, "compare_bool mismatch\n");
                    ok = false;
                }
            }
        }
    }
    if (ski::scalar::truthy_int(0) || !ski::scalar::truthy_int(-1) ||
        !ski::scalar::truthy_float(-0.5) ||
        ski::scalar::truthy_float(0.0) ||
        ski::scalar::truthy_float(-0.0) ||
        !ski::scalar::truthy_float(NAN)) {
        std::fprintf(stderr, "truthy mismatch\n");
        ok = false;
    }
    return ok;
}

} // namespace

int main() {
    struct ski_context context{};
    context.error = capture_error;
    ski_context_set(&context);
    const bool ok = test_int_binary() && test_float_binary() &&
                    test_unary_and_increment() &&
                    test_compare_and_truthy();
    ski_context_set(nullptr);
    if (!ok) {
        std::fprintf(stderr, "scalar contract test failed\n");
        return 1;
    }
    std::printf("ok: scalar contract differential\n");
    return 0;
}
