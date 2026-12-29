#ifndef SKI_VALUE_OPS_H
#define SKI_VALUE_OPS_H

#include "valuetype.h"

#include <cmath>
#include <cstddef>
#include <string>

bool is_numeric(const struct value_t *v);
double as_double(const struct value_t *v);

size_t utf8_sequence_length(unsigned char c);
size_t utf8_valid_sequence_length(const char *s, size_t available);
size_t utf8_length(const char *s);
bool utf8_char_at(const char *s, size_t index, std::string &out);

/* Cached codepoint operations for runtime string values.  Non-ASCII strings
 * above the sparse-index threshold build a sampled byte-offset table lazily;
 * ASCII strings and short strings are always handled directly. */
size_t string_length(const struct string_value_t *text);
bool string_codepoint_at(const struct string_value_t *text, size_t index,
                         unsigned int &codepoint);
void string_index_invalidate(struct string_value_t *text);

bool truthy(const struct value_t *v);
bool value_equals(struct value_t *a, struct value_t *b);
int compare_numeric(const struct value_t *a, const struct value_t *b,
                    bool &unordered);

/* Shared scalar comparison fast path.  The relation codes match do_compare():
 * 1 >, 2 <, 3 !=, 4 ==, 5 >=, 6 <=.  It returns false when the pair is not
 * handled here (non-scalar values or a scalar combination whose semantics
 * require the general equality/error path); callers then use do_compare().
 * This is the single definition of integer/byte/char/float/bool ordering and
 * equality semantics shared by the VM, JIT and native AOT backends. */
namespace ski {
namespace value_compare {

inline bool relation_from_cmp(int op, int cmp, bool &out) {
    switch (op) {
        case 1: out = cmp > 0; return true;
        case 2: out = cmp < 0; return true;
        case 3: out = cmp != 0; return true;
        case 4: out = cmp == 0; return true;
        case 5: out = cmp >= 0; return true;
        case 6: out = cmp <= 0; return true;
        default: return false;
    }
}

inline bool int_relation(int op, long long lhs, long long rhs, bool &out) {
    const int cmp = lhs < rhs ? -1 : (lhs > rhs ? 1 : 0);
    return relation_from_cmp(op, cmp, out);
}

inline bool float_relation(int op, double lhs, double rhs, bool &out) {
    if (op < 1 || op > 6)
        return false;
    if (std::isnan(lhs) || std::isnan(rhs)) {
        out = op == 3;
        return true;
    }
    const int cmp = lhs < rhs ? -1 : (lhs > rhs ? 1 : 0);
    return relation_from_cmp(op, cmp, out);
}

inline bool bool_relation(int op, bool lhs, bool rhs, bool &out) {
    if (op == 3) {
        out = lhs != rhs;
        return true;
    }
    if (op == 4) {
        out = lhs == rhs;
        return true;
    }
    return false;
}

inline bool try_scalar(const struct value_t *left,
                       const struct value_t *right, int op, bool &out) {
    if (!left || !right || op < 1 || op > 6)
        return false;
    if (left->type == T_int && right->type == T_int) {
        return int_relation(
            op, ((const struct int_value_t *)left)->value,
            ((const struct int_value_t *)right)->value, out);
    }
    const bool left_integer_like =
        left->type == T_int || left->type == T_byte;
    const bool right_integer_like =
        right->type == T_int || right->type == T_byte;
    if (left_integer_like && right_integer_like) {
        const long long lhs =
            left->type == T_byte
                ? (long long)((const struct byte_value_t *)left)->value
                : ((const struct int_value_t *)left)->value;
        const long long rhs =
            right->type == T_byte
                ? (long long)((const struct byte_value_t *)right)->value
                : ((const struct int_value_t *)right)->value;
        return int_relation(op, lhs, rhs, out);
    }
    if (left->type == T_float && right->type == T_float) {
        return float_relation(
            op, ((const struct float_value_t *)left)->value,
            ((const struct float_value_t *)right)->value, out);
    }
    if (left->type == T_char && right->type == T_char) {
        return int_relation(
            op, (long long)((const struct char_value_t *)left)->value,
            (long long)((const struct char_value_t *)right)->value, out);
    }
    if (left->type == T_bool && right->type == T_bool) {
        return bool_relation(op, ((const struct bool_value_t *)left)->value,
                             ((const struct bool_value_t *)right)->value,
                             out);
    }
    const bool left_numeric =
        left_integer_like || left->type == T_float;
    const bool right_numeric =
        right_integer_like || right->type == T_float;
    if (left_numeric && right_numeric) {
        bool unordered = false;
        const int cmp = compare_numeric(left, right, unordered);
        if (unordered) {
            out = op == 3;
            return true;
        }
        return relation_from_cmp(op, cmp, out);
    }
    return false;
}

} // namespace value_compare
} // namespace ski

#endif
