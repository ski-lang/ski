#include "vm_executor.h"

namespace ski {
namespace vm_exec {

Executor::OpResult Executor::run_return_op(Op op, const Instr &ins, value_t *&control_out) {
        switch (op) {
            case Op::TailCall: {
                uint32_t argc = ins.b;
                std::array<value_t *, 8> inline_args;
                std::vector<value_t *> heap_args;
                value_t **args = inline_args.data();
                if (argc > inline_args.size()) {
                    heap_args.resize(argc);
                    args = heap_args.data();
                }
                for (uint32_t i = argc; i > 0; --i) {
                    value_t *arg = pop_checked();
                    if (!arg) {
                        free_args(args, argc);
                        return OpResult::Abort;
                    }
                    args[i - 1] = arg;
                }
                value_t *callee = pop_checked();
                if (!callee) {
                    free_args(args, argc);
                    return OpResult::Abort;
                }
                if (try_tail_call(callee, args, argc)) {
                    if (vm_stats_enabled)
                        ++vm_stats.tail_calls;
                    freeval(callee);
                    return OpResult::Continue;
                }
                if (vm_stats_enabled)
                    ++vm_stats.fallback_calls;
                std::vector<value_t *> fallback(args, args + argc);
                value_t *result =
                    ski_vm_call_value_args(callee, std::move(fallback));
                freeval(callee);
                if (runtime_interrupted()) {
                    freeval(result);
                    return OpResult::Abort;
                }
                if (context_.control != EVAL_CONTROL_NONE) {
                    freeval(result);
                    return OpResult::Abort;
                }
                if (context_.runtime_error_count != errors_before_) {
                    freeval(result);
                    return OpResult::Abort;
                }
                if (result && is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                if (!saved_states_.empty()) {
                    bool completed = false;
                    value_t *abort = fast_frame_return(result, completed);
                    if (!completed) {
                        control_out = abort;
                        return OpResult::Control;
                    }
                    return OpResult::Continue;
                }
                if (!retval(result)) {
                    yyerror("return outside function");
                    freeval(result);
                    return OpResult::Abort;
                }
                control_out = abort_control(newreturn());
                return OpResult::Control;
            }

            case Op::Return: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                if (proto().inout_receiver &&
                    !proto().suppress_inout_capture &&
                    !is_control(value)) {
                    value_t *self_value = fast_param_value(0);
                    /* A ref receiver already shares its target; only value
                     * receivers need the write-back value. */
                    if (!is_ref_value(self_value)) {
                        if (current_def_ && current_def_->out_token)
                            inout_token_store(current_def_->out_token,
                                              self_value);
                    }
                }
                if (!saved_states_.empty()) {
                    bool completed = false;
                    value_t *abort = fast_frame_return(value, completed);
                    if (!completed) {
                        control_out = abort;
                        return OpResult::Control;
                    }
                    return OpResult::Continue;
                }
                if (is_control(value)) {
                    control_out = abort_control(value);
                    return OpResult::Control;
                }
                if (!retval(value)) {
                    yyerror("return outside function");
                    freeval(value);
                    return OpResult::Abort;
                }
                control_out = abort_control(newreturn());
                return OpResult::Control;
            }

            default:
                return OpResult::Continue;
        }
    }

Executor::OpResult Executor::run_symbol_op(Op op, const Instr &ins, value_t *&control_out) {
        switch (op) {
            case Op::LoadName:
            case Op::LoadGlobal: {
                const char *name = name_at(proto(), ins.b);
                struct symbol *sym = op == Op::LoadName
                                         ? cached_symbol(ins.b)
                                         : global_symbol(ins.a, ins.b);
                if (!sym) {
                    if (!report_type_name_as_value(
                            diag_current_package_name().c_str(), name))
                        yyerror("symbol not found %s", name);
                    return OpResult::Abort;
                }
                if (sym->is_uninitialized) {
                    yyerror("parameter %s is used before it is initialized",
                            name);
                    return OpResult::Abort;
                }
                push(dupval(sym->val));
                return OpResult::Continue;
            }

            case Op::StoreName:
            case Op::StoreGlobal: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                struct symbol *sym = op == Op::StoreName
                                         ? cached_symbol(ins.b)
                                         : global_symbol(ins.a, ins.b);
                if (!sym) {
                    const char *name = name_at(proto(), ins.b);
                    if (!report_type_name_as_value(
                            diag_current_package_name().c_str(), name))
                        yyerror("symbol not found %s", name);
                    freeval(value);
                    return OpResult::Abort;
                }
                value_t *result =
                    (ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                        ? assign_symbol_direct_exact(sym, value)
                        : ski_vm_assign_symbol_direct(sym, value);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::CompoundName:
            case Op::CompoundGlobal: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                struct symbol *sym = op == Op::CompoundName
                                         ? cached_symbol(ins.b)
                                         : global_symbol(ins.a, ins.b);
                if (!sym) {
                    const char *name = name_at(proto(), ins.b);
                    if (!report_type_name_as_value(
                            diag_current_package_name().c_str(), name))
                        yyerror("symbol not found %s", name);
                    freeval(value);
                    return OpResult::Abort;
                }
                value_t *result = ski_vm_compound_symbol_direct(
                    sym, (int)ins.flags, value);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::IncDecName:
            case Op::IncDecGlobal: {
                const int direction =
                    op == Op::IncDecName ? (ins.a ? 1 : -1)
                                         : ((ins.flags & 2) ? 1 : -1);
                struct symbol *sym = op == Op::IncDecName
                                         ? cached_symbol(ins.b)
                                         : global_symbol(ins.a, ins.b);
                if (!sym) {
                    const char *name = name_at(proto(), ins.b);
                    if (!report_type_name_as_value(
                            diag_current_package_name().c_str(), name))
                        yyerror("symbol not found %s", name);
                    return OpResult::Abort;
                }
                value_t *result = ski_vm_increment_symbol_direct(
                    sym, direction, (ins.flags & 1) != 0);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            default:
                return OpResult::Continue;
        }
    }

Executor::OpResult Executor::run_slot_op(Op op, const Instr &ins, value_t *&control_out) {
        switch (op) {
            case Op::DefineSlot: {
                if (ins.b >= proto().slots.size() ||
                    (!direct_slots_ && ins.b >= slot_symbols_.size())) {
                    yyerror("invalid bytecode slot");
                    return OpResult::Abort;
                }
                const ski::bc::SlotDesc &slot = proto().slots[ins.b];
                value_t *value = NULL;
                if (ins.flags & 1) {
                    value = pop_checked();
                    if (!value)
                        return OpResult::Abort;
                } else {
                    value = ski_vm_default_value_for_type(&slot.type);
                    if (!value) {
                        yyerror("variable %s of type %s requires an "
                                "initializer", slot.name.c_str(),
                                type_constraint_name(&slot.type));
                        return OpResult::Abort;
                    }
                }
                if (is_control(value)) {
                    control_out = abort_control(value);
                    return OpResult::Control;
                }
                if (isrepeated(slot.name.c_str())) {
                    yyerror("symbol repeated %s", slot.name.c_str());
                    freeval(value);
                    return OpResult::Abort;
                }
                if ((ins.flags & ski::bc::kInstrFlagStoreExact) != 0) {
                    value = coerce_store_exact(value);
                    if (!value)
                        return OpResult::Abort;
                } else if (slot.type.kind == TYPE_ANY) {
                    value = coerce_store_unconstrained(value, NULL);
                    if (!value)
                        return OpResult::Abort;
                } else {
                    if (!validate_type_constraint(&slot.type)) {
                        freeval(value);
                        return OpResult::Abort;
                    }
                    value = coerce_store_value(&slot.type, NULL, value);
                    if (!value)
                        return OpResult::Abort;
                    if (!type_constraint_matches(&slot.type, value)) {
                        yyerror("variable %s expects %s, got %s",
                                slot.name.c_str(),
                                type_constraint_name(&slot.type),
                                typename_of(value));
                        freeval(value);
                        return OpResult::Abort;
                    }
                }
                if (slot.is_const)
                    value_mark_readonly(value);
                if (direct_slots_) {
                    if (ins.b >= slot_values_.size()) {
                        yyerror("invalid bytecode slot");
                        freeval(value);
                        return OpResult::Abort;
                    }
                    freeval(slot_values_[ins.b]);
                    slot_values_[ins.b] = value;
                    if (ins.b < slot_const_.size())
                        slot_const_[ins.b] = slot.is_const ? 1 : 0;
                    push(newnull());
                    return OpResult::Continue;
                }
                struct symbol *sym = NULL;
                if (slot_pool_safe_)
                    sym = take_pooled_symbol(slot_symbol_pool_,
                                             slot.name.c_str());
                if (sym) {
                    reset_slot_symbol(sym, slot, value);
                } else {
                    sym = newsym(slot.name.c_str());
                    sym->val = value;
                    type_constraint_assign(&sym->type, &slot.type);
                    sym->is_const = slot.is_const;
                }
                if (slot.type.kind == TYPE_ANY)
                    type_constraint_set_from_ref(&sym->type, value);
                if (!slot_pool_safe_)
                    savesym(sym);
                slot_symbols_[ins.b] = sym;
                invalidate_name_cache(slot.name.c_str());
                push(newnull());
                return OpResult::Continue;
            }

            case Op::LoadSlot: {
                if (ins.b >= proto().slots.size() ||
                    (!direct_slots_ && ins.b >= slot_symbols_.size())) {
                    yyerror("invalid bytecode slot");
                    return OpResult::Abort;
                }
                const ski::bc::SlotDesc &slot = proto().slots[ins.b];
                if (direct_slots_) {
                    if (ins.b >= slot_values_.size() ||
                        !slot_values_[ins.b]) {
                        yyerror("symbol not found %s", slot.name.c_str());
                        return OpResult::Abort;
                    }
                    push(dupval(slot_values_[ins.b]));
                    return OpResult::Continue;
                }
                struct symbol *sym = slot_symbols_[ins.b];
                if (!sym)
                    sym = lookupsym(slot.name.c_str());
                if (!sym) {
                    yyerror("symbol not found %s", slot.name.c_str());
                    return OpResult::Abort;
                }
                if (sym->is_uninitialized) {
                    yyerror("parameter %s is used before it is "
                            "initialized", sym->name);
                    return OpResult::Abort;
                }
                push(dupval(sym->val));
                return OpResult::Continue;
            }

            case Op::StoreSlot: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                if (ins.b >= proto().slots.size() ||
                    (!direct_slots_ && ins.b >= slot_symbols_.size())) {
                    yyerror("invalid bytecode slot");
                    freeval(value);
                    return OpResult::Abort;
                }
                const ski::bc::SlotDesc &slot = proto().slots[ins.b];
                const bool exact =
                    (ins.flags & ski::bc::kInstrFlagStoreExact) != 0;
                if (!exact) {
                    value_t *current =
                        direct_slots_
                            ? (ins.b < slot_values_.size()
                                   ? slot_values_[ins.b]
                                   : NULL)
                            : (slot_symbols_[ins.b]
                                   ? slot_symbols_[ins.b]->val
                                   : NULL);
                    if (slot.type.kind == TYPE_ANY) {
                        if (!direct_slots_)
                            value = coerce_store_unconstrained(value, current);
                        if (!value)
                            return OpResult::Abort;
                    } else {
                        value = coerce_store_value(&slot.type, current, value);
                        if (!value)
                            return OpResult::Abort;
                    }
                }
                if (direct_slots_) {
                    value_t *result =
                        assign_direct_slot(ins.b, value, exact);
                    if (!result)
                        return OpResult::Abort;
                    if (is_control(result)) {
                        control_out = abort_control(result);
                        return OpResult::Control;
                    }
                    push(result);
                    return OpResult::Continue;
                }
                value_t *result = NULL;
                if (exact) {
                    result = slot_symbols_[ins.b]
                                 ? assign_symbol_direct_exact(
                                       slot_symbols_[ins.b], value)
                                 : assign_symbol_value_exact(
                                       slot.name.c_str(), value);
                } else if (slot_symbols_[ins.b]) {
                    result = ski_vm_assign_symbol_direct(
                        slot_symbols_[ins.b], value);
                } else {
                    result = ski_vm_assign_symbol_value(
                        slot.name.c_str(), value);
                }
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::CompoundSlot: {
                value_t *value = pop_checked();
                if (!value)
                    return OpResult::Abort;
                if (ins.b >= proto().slots.size() ||
                    (!direct_slots_ && ins.b >= slot_symbols_.size())) {
                    yyerror("invalid bytecode slot");
                    freeval(value);
                    return OpResult::Abort;
                }
                const ski::bc::SlotDesc &slot = proto().slots[ins.b];
                if (direct_slots_) {
                    value_t *result =
                        compound_direct_slot(ins.b, (int)ins.flags, value);
                    if (!result)
                        return OpResult::Abort;
                    if (is_control(result)) {
                        control_out = abort_control(result);
                        return OpResult::Control;
                    }
                    push(result);
                    return OpResult::Continue;
                }
                value_t *result = NULL;
                if (slot_symbols_[ins.b])
                    result = ski_vm_compound_symbol_direct(
                        slot_symbols_[ins.b], (int)ins.flags, value);
                else
                    result = ski_vm_compound_symbol_value(
                        slot.name.c_str(), (int)ins.flags, value);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::IncDecSlot: {
                if (ins.b >= proto().slots.size() ||
                    (!direct_slots_ && ins.b >= slot_symbols_.size())) {
                    yyerror("invalid bytecode slot");
                    return OpResult::Abort;
                }
                const ski::bc::SlotDesc &slot = proto().slots[ins.b];
                if (direct_slots_) {
                    value_t *result = incdec_direct_slot(
                        ins.b, ins.a ? 1 : -1, (ins.flags & 1) != 0);
                    if (!result)
                        return OpResult::Abort;
                    if (is_control(result)) {
                        control_out = abort_control(result);
                        return OpResult::Control;
                    }
                    push(result);
                    return OpResult::Continue;
                }
                value_t *result = NULL;
                if (slot_symbols_[ins.b])
                    result = ski_vm_increment_symbol_direct(
                        slot_symbols_[ins.b], ins.a ? 1 : -1,
                        (ins.flags & 1) != 0);
                else
                    result = ski_vm_increment_symbol_value(
                        slot.name.c_str(), ins.a ? 1 : -1,
                        (ins.flags & 1) != 0);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::BinarySlots:
            case Op::BinarySlotConst: {
                value_t *result =
                    binary_slot_fused(ins, op == Op::BinarySlotConst);
                if (!result)
                    return OpResult::Abort;
                if (is_control(result)) {
                    control_out = abort_control(result);
                    return OpResult::Control;
                }
                push(result);
                return OpResult::Continue;
            }

            case Op::ClearSlot: {
                if (direct_slots_) {
                    if (ins.b < slot_values_.size()) {
                        close_upvalue_at(&slot_values_[ins.b]);
                        freeval(slot_values_[ins.b]);
                        slot_values_[ins.b] = NULL;
                        if (ins.b < slot_const_.size())
                            slot_const_[ins.b] = 0;
                    }
                    return OpResult::Continue;
                }
                if (ins.b < slot_symbols_.size()) {
                    struct symbol *sym = slot_symbols_[ins.b];
                    if (sym) {
                        close_upvalue_at(&sym->val);
                    }
                    if (sym && slot_pool_safe_ && !sym->scope_owned) {
                        freeval(sym->val);
                        sym->val = NULL;
                        sym->is_uninitialized = false;
                        if (slot_symbol_pool_.size() < 256)
                            slot_symbol_pool_.push_back(sym);
                        else
                            std::free(sym);
                    }
                    slot_symbols_[ins.b] = NULL;
                }
                return OpResult::Continue;
            }

            default:
                return OpResult::Continue;
        }
    }


ski::bc::MemberCacheEntry *Executor::member_cache(uint32_t index){
    if (proto().member_ic.size() < proto().consts.size())
        proto().member_ic.resize(proto().consts.size());
    if (index >= proto().member_ic.size())
        return NULL;
    return &proto().member_ic[index];
}

struct symbol *Executor::lookup_lexical_global(const char *name){
    if (!name || !*name)
        return NULL;
    scope_t *scope = current_def_ ? current_def_->closure.get() : NULL;
    if (!scope)
        scope = active_scope_context().global_scope.get();
    for (; scope; scope = scope->parent.get()) {
        if (struct symbol *sym = scope->syms.find(name))
            return sym;
    }
    return NULL;
}

struct symbol *Executor::global_symbol(uint16_t slot, uint32_t name_index){
    scope_context &scope = active_scope_context();
    const char *name = name_at(proto(), name_index);
    if (slot < scope.global_slots.size()) {
        struct symbol *sym = scope.global_slots[slot];
        if (sym && sym->name && std::strcmp(sym->name, name) == 0)
            return sym;
    }
    if (name_index < name_cache_.size()) {
        const NameCacheSlot &entry = name_cache_[name_index];
        if (entry.sym && entry.generation == name_scope_generation_)
            return entry.sym;
    }
    struct symbol *sym = lookup_lexical_global(name);
    if (!sym)
        sym = cached_symbol(name_index);
    if (sym) {
        /* Size the cache lazily: frames without name ops start empty and
         * only pay for it when a global/namespace name is resolved. */
        if (name_cache_.size() <= name_index)
            name_cache_.assign(proto().consts.size(), NameCacheSlot{});
        name_cache_[name_index] =
            NameCacheSlot{sym, name_scope_generation_};
    }
    return sym;
}

struct symbol *Executor::global_symbol(uint16_t slot, const char *name){
    scope_context &scope = active_scope_context();
    if (slot < scope.global_slots.size()) {
        struct symbol *sym = scope.global_slots[slot];
        if (sym && sym->name && name &&
            std::strcmp(sym->name, name) == 0)
            return sym;
    }
    return lookupsym(name);
}

struct symbol *Executor::index_base_symbol(const ski::bc::IndexDesc &desc){
    using ski::bc::IndexBaseKind;
    switch (desc.base_kind) {
        case IndexBaseKind::Slot:
            if (direct_slots_)
                return direct_slot_symbol(desc.base_index);
            if (desc.base_index < slot_symbols_.size())
                return slot_symbols_[desc.base_index];
            break;
        case IndexBaseKind::Param:
            if (direct_params_)
                return direct_param_symbol(desc.base_index);
            if (desc.base_index < param_symbols_.size())
                return param_symbols_[desc.base_index];
            break;
        case IndexBaseKind::Upvalue:
            return upvalue_symbol_view(desc.base_index);
        case IndexBaseKind::Global:
            if (desc.base_index <= UINT16_MAX)
                return global_symbol(
                    static_cast<uint16_t>(desc.base_index),
                    desc.base_name.c_str());
            break;
        case IndexBaseKind::Name:
        default:
            return lookupsym(desc.base_name.c_str());
    }
    return NULL;
}

struct symbol *Executor::cached_symbol(uint32_t index){
    if (index < name_cache_.size() && name_cache_[index].sym &&
        name_cache_[index].generation == name_scope_generation_)
        return name_cache_[index].sym;

    scope_context &scope_context = active_scope_context();
    const char *name = name_at(proto(), index);
    const uint64_t generation = scope_global_generation();
    const void *owner = scope_context.global_scope.get();

    if (index < proto().name_ic.size()) {
        const NameCacheEntry &entry = proto().name_ic[index];
        if (entry.sym && entry.global_owner == owner &&
            entry.generation == generation) {
            if (vm_stats_enabled)
                ++vm_stats.name_ic_hits;
            if (index < name_cache_.size())
                name_cache_[index] =
                    NameCacheSlot{entry.sym, name_scope_generation_};
            return entry.sym;
        }
    }

    if (vm_stats_enabled)
        ++vm_stats.name_ic_misses;
    struct symbol *sym = lookupsym(name);
    if (sym && index < name_cache_.size())
        name_cache_[index] =
            NameCacheSlot{sym, name_scope_generation_};
    if (sym && scope_context.global_scope &&
        scope_context.global_scope->syms.find(name) == sym) {
        if (proto().name_ic.size() < proto().consts.size())
            proto().name_ic.resize(proto().consts.size());
        if (index < proto().name_ic.size())
            proto().name_ic[index] =
                NameCacheEntry{sym, owner, generation};
    }
    return sym;
}


} // namespace vm_exec
} // namespace ski
