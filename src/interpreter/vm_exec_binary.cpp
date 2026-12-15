#include "vm_executor.h"

namespace ski {
namespace vm_exec {

value_t *Executor::binary_slot_fused(const Instr &ins, bool constant_rhs){
    if (direct_slots_)
        return binary_slot_fused_direct(ins, constant_rhs);
    const uint16_t left_index = ins.a;
    const uint16_t right_index =
        constant_rhs ? 0 : static_cast<uint16_t>(ins.b & 0xffffu);
    const uint16_t dest_index =
        constant_rhs ? ins.a : static_cast<uint16_t>(ins.b >> 16);
    if (left_index >= slot_symbols_.size() ||
        dest_index >= slot_symbols_.size() ||
        (!constant_rhs && right_index >= slot_symbols_.size())) {
        yyerror("invalid bytecode slot");
        return NULL;
    }
    auto resolve = [&](uint16_t index) -> struct symbol * {
        struct symbol *sym = slot_symbols_[index];
        if (!sym)
            sym = lookupsym(proto().slots[index].name.c_str());
        return sym;
    };
    struct symbol *left = resolve(left_index);
    struct symbol *right = constant_rhs ? NULL : resolve(right_index);
    struct symbol *dest = resolve(dest_index);
    if (!left || (!constant_rhs && !right) || !dest) {
        yyerror("symbol not found %s",
                !left ? proto().slots[left_index].name.c_str()
                      : (!constant_rhs && !right)
                            ? proto().slots[right_index].name.c_str()
                            : proto().slots[dest_index].name.c_str());
        return NULL;
    }
    if (left->is_uninitialized || (!constant_rhs && right->is_uninitialized)) {
        struct symbol *bad = left->is_uninitialized ? left : right;
        yyerror("parameter %s is used before it is initialized",
                bad->name);
        return NULL;
    }

    value_t *right_value = NULL;
    if (constant_rhs) {
        const Constant *constant = constant_at(proto(), ins.b);
        if (!constant || constant->kind != ConstantKind::Value) {
            yyerror("invalid bytecode constant");
            return NULL;
        }
        right_value = constant->value ? dupval(constant->value.get())
                                      : newnull();
    } else {
        right_value = dupval(right->val);
    }
    push(dupval(left->val));
    push(right_value);
    if (!binary_op(ins.flags))
        return NULL;
    value_t *result = pop_checked();
    if (!result)
        return NULL;
    if (slot_symbols_[dest_index])
        return ski_vm_assign_symbol_direct(dest, result);
    return ski_vm_assign_symbol_value(dest->name, result);
}

bool Executor::binary_op(uint8_t opcode){
    value_t *right = pop_checked();
    value_t *left = pop_checked();
    if (!left || !right) {
        freeval(left);
        freeval(right);
        return false;
    }

    const Op op = static_cast<Op>(opcode);
    if (left->type == T_int && right->type == T_int) {
        const long long x = ((struct int_value_t *)left)->value;
        const long long y = ((struct int_value_t *)right)->value;
        value_t *result = NULL;
        bool handled = true;
        switch (op) {
            case Op::Add:
                result = new_int_checked((__int128)x + y);
                break;
            case Op::Sub:
                result = new_int_checked((__int128)x - y);
                break;
            case Op::Mul:
                result = new_int_checked((__int128)x * y);
                break;
            case Op::Div:
                if (y == 0) {
                    yyerror("division by zero");
                } else if (x == std::numeric_limits<long long>::min() &&
                           y == -1) {
                    result = new_int_checked((__int128)x / y);
                } else {
                    result = newintval(x / y);
                }
                break;
            case Op::Mod:
                if (y == 0) {
                    yyerror("modulo by zero");
                } else if (y == -1) {
                    result = newintval(0);
                } else {
                    result = newintval(x % y);
                }
                break;
            case Op::BitAnd:
                result = newintval(x & y);
                break;
            case Op::BitOr:
                result = newintval(x | y);
                break;
            case Op::BitXor:
                result = newintval(x ^ y);
                break;
            case Op::Shl:
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                } else {
                    result = newintval(
                        (long long)((unsigned long long)x << y));
                }
                break;
            case Op::Shr:
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                } else {
                    result = newintval(x >> y);
                }
                break;
            case Op::Ushr:
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                } else {
                    result = newintval(
                        (long long)((unsigned long long)x >> y));
                }
                break;
            default:
                handled = false;
                break;
        }
        if (handled) {
            freeval(left);
            freeval(right);
            if (!result)
                return false;
            push(result);
            return true;
        }
    }

    if ((left->type == T_int || left->type == T_float) &&
        (right->type == T_int || right->type == T_float)) {
        const double x = as_double(left);
        const double y = as_double(right);
        value_t *result = NULL;
        bool handled = true;
        switch (op) {
            case Op::Add: result = newfloatval(x + y); break;
            case Op::Sub: result = newfloatval(x - y); break;
            case Op::Mul: result = newfloatval(x * y); break;
            case Op::Div:
                if (y == 0.0)
                    yyerror("division by zero");
                else
                    result = newfloatval(x / y);
                break;
            case Op::Mod:
                if (y == 0.0)
                    yyerror("modulo by zero");
                else
                    result = newfloatval(std::fmod(x, y));
                break;
            default:
                handled = false;
                break;
        }
        if (handled) {
            freeval(left);
            freeval(right);
            if (!result)
                return false;
            push(result);
            return true;
        }
    }

    char symbol = '+';
    switch (op) {
        case Op::Add: symbol = '+'; break;
        case Op::Sub: symbol = '-'; break;
        case Op::Mul: symbol = '*'; break;
        case Op::Div: symbol = '/'; break;
        case Op::Mod: symbol = '%'; break;
        case Op::BitAnd: symbol = '&'; break;
        case Op::BitOr: symbol = '|'; break;
        case Op::BitXor: symbol = '^'; break;
        case Op::Shl: symbol = 's'; break;
        case Op::Shr: symbol = 'r'; break;
        case Op::Ushr: symbol = 'z'; break;
        default: break;
    }
    value_t *result = ski_vm_apply_binary_value(symbol, left, right);
    freeval(left);
    freeval(right);
    if (!result)
        return false;
    push(result);
    return true;
}

bool Executor::compare_op(uint8_t opcode){
    value_t *right = pop_checked();
    value_t *left = pop_checked();
    if (!left || !right) {
        freeval(left);
        freeval(right);
        return false;
    }
    int op = 4;
    switch (static_cast<Op>(opcode)) {
        case Op::CmpGt: op = 1; break;
        case Op::CmpLt: op = 2; break;
        case Op::CmpNe: op = 3; break;
        case Op::CmpEq: op = 4; break;
        case Op::CmpGe: op = 5; break;
        case Op::CmpLe: op = 6; break;
        default: break;
    }

    bool value = false;
    const bool ok = compare_values(op, left, right, value);
    freeval(left);
    freeval(right);
    if (!ok)
        return false;
    push(newboolval(value));
    return true;
}


} // namespace vm_exec
} // namespace ski
