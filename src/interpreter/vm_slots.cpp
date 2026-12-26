#include "vm_slots.h"

#include "refvalue.h"
#include "symbol.h"
#include "string_grow.h"
#include "value_ops.h"
#include "value_runtime.h"

#include <cstddef>

namespace {

struct symlist *param_meta(const function_def *def, uint32_t index) {
    if (!def || !def->code)
        return NULL;
    int i = 0;
    for (struct symlist *sl = def->code->sl; sl; sl = sl->next, ++i) {
        if (static_cast<uint32_t>(i) == index)
            return sl;
    }
    return NULL;
}

const char *param_name(const ski::bc::BytecodeIr &proto,
                       const function_def *def, uint32_t index) {
    if (index < proto.param_names.size())
        return proto.param_names[index].c_str();
    struct symlist *sl = param_meta(def, index);
    return sl && sl->sym && sl->sym->name ? sl->sym->name : "parameter";
}

bool check_direct_param(const VmSlotView &view, uint32_t index,
                        value_t *&value, bool exact = false) {
    struct symlist *sl = param_meta(view.current_def, index);
    if (!sl || !sl->type)
        return true;
    if (exact) {
        value = coerce_store_exact(value);
        return value != NULL;
    }
    if (sl->type->kind == TYPE_ANY) {
        value = coerce_store_unconstrained(
            value,
            index < view.param_values->size() ? (*view.param_values)[index]
                                              : NULL);
        return value != NULL;
    }
    value = coerce_store_value(
        sl->type,
        index < view.param_values->size() ? (*view.param_values)[index]
                                          : NULL,
        value);
    if (!value)
        return false;
    if (type_constraint_matches(sl->type, value))
        return true;
    yyerror("variable %s expects %s, got %s",
            param_name(*view.proto, view.current_def, index),
            type_constraint_name(sl->type), typename_of(value));
    return false;
}

bool check_direct_slot(const VmSlotView &view, uint32_t index,
                       value_t *&value, bool check_const,
                       bool exact = false) {
    if (index >= view.proto->slots.size())
        return false;
    const ski::bc::SlotDesc &slot = view.proto->slots[index];
    if (check_const &&
        (slot.is_const ||
         (index < view.slot_const->size() && (*view.slot_const)[index]))) {
        yyerror("cannot assign to constant %s", slot.name.c_str());
        return false;
    }
    if (exact) {
        value = coerce_store_exact(value);
        return value != NULL;
    }
    if (slot.type.kind == TYPE_ANY) {
        value = coerce_store_unconstrained(
            value,
            index < view.slot_values->size() ? (*view.slot_values)[index]
                                             : NULL);
        return value != NULL;
    }
    if (!validate_type_constraint(&slot.type))
        return false;
    value = coerce_store_value(
        &slot.type,
        index < view.slot_values->size() ? (*view.slot_values)[index] : NULL,
        value);
    if (!value)
        return false;
    if (!type_constraint_matches(&slot.type, value)) {
        yyerror("variable %s expects %s, got %s", slot.name.c_str(),
                type_constraint_name(&slot.type), typename_of(value));
        return false;
    }
    return true;
}

int slot_binary_char(uint8_t opcode) {
    switch (static_cast<ski::bc::Op>(opcode)) {
        case ski::bc::Op::Add: return '+';
        case ski::bc::Op::Sub: return '-';
        case ski::bc::Op::Mul: return '*';
        case ski::bc::Op::Div: return '/';
        case ski::bc::Op::Mod: return '%';
        case ski::bc::Op::BitAnd: return '&';
        case ski::bc::Op::BitOr: return '|';
        case ski::bc::Op::BitXor: return '^';
        case ski::bc::Op::Shl: return 's';
        case ski::bc::Op::Shr: return 'r';
        case ski::bc::Op::Ushr: return 'z';
        default: return 0;
    }
}

const ski::bc::Constant *constant_at(const ski::bc::BytecodeIr &proto,
                                       uint32_t index) {
    if (index >= proto.consts.size())
        return NULL;
    return &proto.consts[index];
}

} // namespace

value_t *assign_direct_param(const VmSlotView &view, uint32_t index,
                             value_t *value, bool exact) {
    if (!value || index >= view.param_values->size())
        return value;
    if (value->type == T_return || value->type == T_break ||
        value->type == T_continue)
        return value;
    value_thaw_for_store(value);
    string_refresh_cache((*view.param_values)[index], value);
    if (!check_direct_param(view, index, value, exact)) {
        freeval(value);
        return NULL;
    }
    freeval((*view.param_values)[index]);
    (*view.param_values)[index] = value;
    return dupval(value);
}

value_t *compound_direct_param(const VmSlotView &view, uint32_t index,
                               int op, value_t *value) {
    if (!value || index >= view.param_values->size() ||
        !(*view.param_values)[index]) {
        freeval(value);
        yyerror("invalid bytecode parameter slot");
        return NULL;
    }
    if (op == 'P') {
        struct symlist *sl = param_meta(view.current_def, index);
        if (sl && sl->type) {
            const char *name = sl->sym && sl->sym->name ? sl->sym->name
                                                        : "parameter";
            if (power_rejects_negative_target(sl->type, name, value)) {
                freeval(value);
                return NULL;
            }
        }
    }
    value_t *result = apply_compound_value(op, (*view.param_values)[index],
                                           value);
    freeval(value);
    if (!result)
        return NULL;
    if (!check_direct_param(view, index, result)) {
        freeval(result);
        return NULL;
    }
    freeval((*view.param_values)[index]);
    (*view.param_values)[index] = result;
    return dupval(result);
}

value_t *incdec_direct_param(const VmSlotView &view, uint32_t index,
                             int delta, bool prefix) {
    if (index >= view.param_values->size() ||
        !(*view.param_values)[index]) {
        yyerror("invalid bytecode parameter slot");
        return NULL;
    }
    value_t *old = (*view.param_values)[index];
    value_t *result = apply_increment(old, delta);
    if (!result)
        return NULL;
    const struct symlist *meta = param_meta(view.current_def, index);
    const bool exact_scalar =
        meta && meta->type &&
        (meta->type->kind == TYPE_INT || meta->type->kind == TYPE_BYTE ||
         meta->type->kind == TYPE_FLOAT);
    if (!check_direct_param(view, index, result, exact_scalar)) {
        freeval(result);
        return NULL;
    }
    value_t *ret = prefix ? dupval(result) : dupval(old);
    freeval(old);
    (*view.param_values)[index] = result;
    return ret;
}

value_t *assign_direct_slot(const VmSlotView &view, uint32_t index,
                            value_t *value, bool exact) {
    if (!value || index >= view.slot_values->size())
        return value;
    if (value->type == T_return || value->type == T_break ||
        value->type == T_continue)
        return value;
    string_refresh_cache((*view.slot_values)[index], value);
    if (!check_direct_slot(view, index, value, true, exact)) {
        freeval(value);
        return NULL;
    }
    freeval((*view.slot_values)[index]);
    (*view.slot_values)[index] = value;
    return dupval(value);
}

value_t *compound_direct_slot(const VmSlotView &view, uint32_t index,
                              int op, value_t *value) {
    if (!value || index >= view.slot_values->size() ||
        !(*view.slot_values)[index]) {
        freeval(value);
        yyerror("invalid bytecode slot");
        return NULL;
    }
    const ski::bc::SlotDesc *slot =
        view.proto && index < view.proto->slots.size()
            ? &view.proto->slots[index]
            : nullptr;
    const bool binary_assign =
        (op & ski::bc::kInstrFlagBinaryAssign) != 0;
    const int op_char =
        op & ~static_cast<int>(ski::bc::kInstrFlagBinaryAssign);
    if (op_char == 'P' && slot &&
        power_rejects_negative_target(&slot->type, slot->name.c_str(), value)) {
        freeval(value);
        return NULL;
    }
    value_t *result =
        binary_assign
            ? apply_binary_value(op_char, (*view.slot_values)[index], value)
            : apply_compound_value(op_char, (*view.slot_values)[index], value);
    freeval(value);
    if (!result)
        return NULL;
    if (!check_direct_slot(view, index, result, true)) {
        freeval(result);
        return NULL;
    }
    freeval((*view.slot_values)[index]);
    (*view.slot_values)[index] = result;
    return dupval(result);
}

value_t *incdec_direct_slot(const VmSlotView &view, uint32_t index,
                            int delta, bool prefix) {
    if (index >= view.slot_values->size() ||
        !(*view.slot_values)[index]) {
        yyerror("invalid bytecode slot");
        return NULL;
    }
    value_t *old = (*view.slot_values)[index];
    value_t *result = apply_increment(old, delta);
    if (!result)
        return NULL;
    const ski::bc::SlotDesc *slot =
        view.proto && index < view.proto->slots.size()
            ? &view.proto->slots[index]
            : nullptr;
    const bool exact_scalar =
        slot && (slot->type.kind == TYPE_INT ||
                 slot->type.kind == TYPE_BYTE ||
                 slot->type.kind == TYPE_FLOAT);
    if (!check_direct_slot(view, index, result, true, exact_scalar)) {
        freeval(result);
        return NULL;
    }
    value_t *ret = prefix ? dupval(result) : dupval(old);
    freeval(old);
    (*view.slot_values)[index] = result;
    return ret;
}

value_t *binary_slot_fused_direct(const VmSlotView &view,
                                  const ski::bc::Instr &ins,
                                  bool constant_rhs) {
    const uint16_t left_index = ins.a;
    const uint16_t right_index =
        constant_rhs ? 0 : static_cast<uint16_t>(ins.b & 0xffffu);
    const uint16_t dest_index =
        constant_rhs ? ins.a : static_cast<uint16_t>(ins.b >> 16);
    if (left_index >= view.slot_values->size() ||
        dest_index >= view.slot_values->size() ||
        (!constant_rhs && right_index >= view.slot_values->size()) ||
        !(*view.slot_values)[left_index] ||
        (!constant_rhs && !(*view.slot_values)[right_index])) {
        yyerror("invalid bytecode slot");
        return NULL;
    }
    value_t *left = dupval((*view.slot_values)[left_index]);
    value_t *right = NULL;
    if (constant_rhs) {
        const ski::bc::Constant *constant = constant_at(*view.proto, ins.b);
        if (!constant ||
            constant->kind != ski::bc::ConstantKind::Value) {
            freeval(left);
            yyerror("invalid bytecode constant");
            return NULL;
        }
        right = constant->value ? dupval(constant->value.get())
                                : newnull();
    } else {
        right = dupval((*view.slot_values)[right_index]);
    }
    value_t *result =
        apply_binary_value(slot_binary_char(ins.flags), left, right);
    freeval(left);
    freeval(right);
    if (!result)
        return NULL;
    if (!check_direct_slot(view, dest_index, result, true)) {
        freeval(result);
        return NULL;
    }
    freeval((*view.slot_values)[dest_index]);
    (*view.slot_values)[dest_index] = result;
    return dupval(result);
}
