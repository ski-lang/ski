#include "typecheck_compound.h"

#include <vector>

namespace ski {
namespace typecheck {

using namespace detail;

bool compound_type_known(const TypeNode *type) {
    return type && type->kind != TYPE_ANY &&
           type->kind != TYPE_INVALID && type->kind != TYPE_VAR &&
           type->kind != TYPE_UNION;
}

bool compound_number(const TypeNode *type) {
    return type && (type->kind == TYPE_INT ||
                    type->kind == TYPE_FLOAT ||
                    type->kind == TYPE_NUMBER ||
                    type->kind == TYPE_BYTE);
}

bool compound_chars(const TypeNode *type) {
    return type && (type->kind == TYPE_STRING || type->kind == TYPE_CHAR);
}

bool compound_sequence(const TypeNode *type) {
    return type && (type->kind == TYPE_LIST ||
                    type->kind == TYPE_PAIR ||
                    type->kind == TYPE_TUPLE);
}

const TypeNode *compound_number_result(const TypeNode *left,
                                       const TypeNode *right) {
    if (left->kind == TYPE_NUMBER || right->kind == TYPE_NUMBER)
        return type_builtin(TYPE_NUMBER);
    if (left->kind == TYPE_FLOAT || right->kind == TYPE_FLOAT)
        return type_builtin(TYPE_FLOAT);
    if (left->kind == TYPE_BYTE)
        return type_builtin(TYPE_BYTE);
    return type_builtin(TYPE_INT);
}

const TypeNode *compound_sequence_element(const TypeNode *type) {
    if (type->kind == TYPE_LIST)
        return type->args.empty() ? type_any() : type->args[0];
    if (type->args.empty())
        return type_any();
    const TypeNode *joined = type->args[0];
    for (std::size_t i = 1; i < type->args.size(); ++i)
        joined = join_types(joined, type->args[i]);
    return joined;
}

const TypeNode *compound_sequence_result(const TypeNode *left,
                                         const TypeNode *right) {
    if (left->kind == TYPE_LIST || right->kind == TYPE_LIST) {
        return type_container(
            TYPE_LIST,
            {join_types(compound_sequence_element(left),
                        compound_sequence_element(right))});
    }
    if (left->args.empty() || right->args.empty())
        return type_any();
    std::vector<const TypeNode *> args = left->args;
    args.insert(args.end(), right->args.begin(), right->args.end());
    return type_container(TYPE_TUPLE, args);
}

/*
 * Compute the static result type of `target op value` for a compound
 * assignment.  Unknown types (any, generics, unions) stay permissive; a
 * definite mismatch is reported with the same wording the runtime uses for
 * the corresponding binary operator.
 */
const TypeNode *compound_result_type(int op, const TypeNode *left,
                                     const TypeNode *right, bool &invalid,
                                     std::string &message) {
    invalid = false;
    if (!compound_type_known(left) || !compound_type_known(right))
        return type_any();
    const std::string left_name = type_display(left);
    const std::string right_name = type_display(right);

    if (op == '&' || op == '|' || op == '^' || op == 's' || op == 'r' ||
        op == 'z') {
        const bool left_intlike =
            left->kind == TYPE_INT || left->kind == TYPE_BYTE;
        const bool right_intlike =
            right->kind == TYPE_INT || right->kind == TYPE_BYTE;
        if (left_intlike && right_intlike) {
            return type_builtin(left->kind == TYPE_BYTE ? TYPE_BYTE
                                                        : TYPE_INT);
        }
        /* `number` may hold an int at runtime; leave that to the VM. */
        if (left->kind == TYPE_NUMBER || right->kind == TYPE_NUMBER)
            return type_any();
        invalid = true;
        message = (op == 's' || op == 'r' || op == 'z')
                      ? "shift operator expects ints, got "
                      : "bitwise operator expects ints, got ";
        message += left_name;
        message += " and ";
        message += right_name;
        return nullptr;
    }

    if (op == '+') {
        if (compound_number(left) && compound_number(right))
            return compound_number_result(left, right);
        if (compound_chars(left) && compound_chars(right))
            return type_builtin(TYPE_STRING);
        if (compound_sequence(left) && compound_sequence(right))
            return compound_sequence_result(left, right);
        invalid = true;
        message = "cannot add ";
        message += left_name;
        message += " and ";
        message += right_name;
        return nullptr;
    }

    if (op == 'P') {
        if (compound_number(left) && compound_number(right))
            return compound_number_result(left, right);
        invalid = true;
        message = "** expects numbers, got ";
        message += left_name;
        message += " and ";
        message += right_name;
        return nullptr;
    }

    if (op == '-' || op == '*' || op == '/' || op == '%') {
        if (compound_number(left) && compound_number(right))
            return compound_number_result(left, right);
        invalid = true;
        if (op == '/') {
            message = "cannot divide ";
            message += left_name;
            message += " by ";
            message += right_name;
        } else if (op == '%') {
            message = "cannot take ";
            message += left_name;
            message += " modulo ";
            message += right_name;
        } else {
            message = "cannot use ";
            message.push_back(static_cast<char>(op));
            message += " on ";
            message += left_name;
            message += " and ";
            message += right_name;
        }
        return nullptr;
    }

    return type_any();
}

} // namespace typecheck
} // namespace ski
