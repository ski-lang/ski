#include "vm_executor.h"

namespace ski {
namespace vm_exec {

bool Executor::has_pattern_params(function_code *code){
    for (struct symlist *sl = code->sl; sl; sl = sl->next)
        if (sl->has_pattern)
            return true;
    return false;
}

value_t *Executor::fast_param_value(uint32_t index){
    if (direct_params_)
        return index < param_values_.size() ? param_values_[index] : NULL;
    if (index < param_symbols_.size() && param_symbols_[index])
        return param_symbols_[index]->val;
    return NULL;
}

/*
 * Fast path for plain list/dict destructuring parameters whose argument is a
 * uniquely owned temporary payload (the common literal call shape).  The
 * payload entries move directly into their binding slots instead of running
 * the general matcher, allocating a bindings vector and dupval'ing each
 * element.  Complex patterns, aliases, refs and duplicates fall back to the
 * general path unchanged.
 */
bool Executor::try_bind_simple_param_pattern(uint32_t root,
                                             value_t *subject) {
    if (!direct_slots_ || !subject || root >= proto().patterns.size())
        return false;
    const Proto &p = proto();
    const ski::bc::PatternDesc &pattern = p.patterns[root];
    const auto &slots = pattern.binding_slots;
    const auto find_slot = [&](const char *name) -> int {
        for (const auto &entry : slots) {
            if (entry.slot < slot_values_.size() &&
                entry.name == name)
                return static_cast<int>(entry.slot);
        }
        return -1;
    };

    if (pattern.kind == ski::bc::PatternDesc::Kind::List) {
        if (subject->type != T_list)
            return false;
        auto *list = (struct list_value_t *)subject;
        if (!list->payload || list->payload.use_count() != 1 ||
            list->payload->items.size() != pattern.items.size())
            return false;
        const size_t count = pattern.items.size();
        int slot_indices[8];
        std::vector<int> heap_slots;
        int *bound_slots = slot_indices;
        if (count > 8) {
            heap_slots.resize(count);
            bound_slots = heap_slots.data();
        }
        for (size_t i = 0; i < count; ++i) {
            uint32_t item_index = pattern.items[i];
            if (item_index >= p.patterns.size())
                return false;
            const ski::bc::PatternDesc &item = p.patterns[item_index];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            const char *name = item.name.c_str();
            if (!name || !*name || std::strcmp(name, "_") == 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                const ski::bc::PatternDesc &prev =
                    p.patterns[pattern.items[j]];
                if (std::strcmp(prev.name.c_str(), name) == 0)
                    return false;
            }
            int slot = find_slot(name);
            if (slot < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (bound_slots[j] == slot)
                    return false;
            }
            bound_slots[i] = slot;
        }
        for (size_t i = 0; i < count; ++i) {
            const int slot = bound_slots[i];
            value_t *bound = list->payload->items[i];
            list->payload->items[i] = nullptr;
            freeval(slot_values_[(size_t)slot]);
            slot_values_[(size_t)slot] = bound;
            if ((size_t)slot < slot_const_.size())
                slot_const_[(size_t)slot] = 0;
        }
        return true;
    }

    if (pattern.kind == ski::bc::PatternDesc::Kind::Container &&
        pattern.is_dict && pattern.variant.empty() &&
        pattern.type_name.empty() && !pattern.fields.empty()) {
        if (subject->type != T_dict)
            return false;
        auto *dict = (struct dict_value_t *)subject;
        if (!dict->payload || dict->payload.use_count() != 1)
            return false;
        const size_t count = pattern.fields.size();
        int found_inline[8];
        std::vector<int> found_heap;
        int *found = found_inline;
        if (count > 8) {
            found_heap.resize(count);
            found = found_heap.data();
        }
        int slot_inline[8];
        std::vector<int> slot_heap;
        int *bound_slots = slot_inline;
        if (count > 8) {
            slot_heap.resize(count);
            bound_slots = slot_heap.data();
        }
        for (size_t i = 0; i < count; ++i) {
            const ski::bc::PatternFieldDesc &field = pattern.fields[i];
            if (field.rest || field.key.empty() ||
                field.pattern >= p.patterns.size())
                return false;
            const ski::bc::PatternDesc &item = p.patterns[field.pattern];
            if (item.kind != ski::bc::PatternDesc::Kind::Binding)
                return false;
            const char *name = item.name.c_str();
            if (!name || !*name || std::strcmp(name, "_") == 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                const ski::bc::PatternDesc &prev =
                    p.patterns[pattern.fields[j].pattern];
                if (std::strcmp(prev.name.c_str(), name) == 0)
                    return false;
            }
            int index = pattern_dict_string_key_index(dict,
                                                      field.key.c_str());
            if (index < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (found[j] == index)
                    return false;
            }
            int slot = find_slot(name);
            if (slot < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (bound_slots[j] == slot)
                    return false;
            }
            found[i] = index;
            bound_slots[i] = slot;
        }
        for (size_t i = 0; i < count; ++i) {
            const int slot = bound_slots[i];
            auto &entry = dict->payload->items[(size_t)found[i]];
            value_t *bound = entry.second;
            entry.second = nullptr;
            freeval(slot_values_[(size_t)slot]);
            slot_values_[(size_t)slot] = bound;
            if ((size_t)slot < slot_const_.size())
                slot_const_[(size_t)slot] = 0;
        }
        return true;
    }
    return false;
}

bool Executor::bind_param_patterns(function_code *code){
    if (!proto().param_patterns_bound)
        return true;

    int index = 0;
    for (struct symlist *sl = code->sl; sl; sl = sl->next, ++index) {
        if (!sl->has_pattern)
            continue;
        if ((size_t)index >= proto().param_patterns.size())
            return false;
        uint32_t root = proto().param_patterns[(size_t)index];
        if (root == UINT32_MAX || root >= proto().patterns.size())
            return false;
        value_t *subject = fast_param_value((uint32_t)index);
        if (!subject) {
            yyerror("parameter %d is missing", index + 1);
            return false;
        }
        if (try_bind_simple_param_pattern(root, subject))
            continue;
        std::vector<pattern_binding> &bindings = pattern_bindings_scratch_;
        free_pattern_bindings(bindings);
        bool matched =
            match_pattern_proto(proto(), root, subject, bindings);
        if (context_.runtime_error_count != errors_before_ || !matched) {
            free_pattern_bindings(bindings);
            if (!matched)
                yyerror("function parameter does not match its pattern");
            return false;
        }
        for (pattern_binding &binding : bindings) {
            if (isrepeated(binding.name)) {
                yyerror("symbol repeated %s", binding.name);
                free_pattern_bindings(bindings);
                return false;
            }
        }
        for (pattern_binding &binding : bindings) {
            if (direct_slots_) {
                value_t *bound = binding.value;
                binding.value = NULL;
                if (!assign_pattern_slot_direct(root, binding.name, bound,
                                                false)) {
                    freeval(bound);
                    free_pattern_bindings(bindings);
                    return false;
                }
                continue;
            }
            struct symbol *sym = newsym(binding.name);
            sym->val = binding.value;
            binding.value = NULL;
            savesym(sym);
            assign_pattern_slot(root, binding.name, sym);
        }
        if (!direct_slots_) {
            for (const pattern_binding &binding : bindings)
                invalidate_name_cache(binding.name);
        }
        bindings.clear();
    }
    return true;
}

struct symbol *Executor::take_param_symbol(const char *name){
    return take_pooled_symbol(param_symbol_pool_, name);
}

struct symlist *Executor::param_meta(uint32_t index){
    if (!current_def_ || !current_def_->code)
        return NULL;
    int i = 0;
    for (struct symlist *sl = current_def_->code->sl; sl;
         sl = sl->next, ++i) {
        if ((uint32_t)i == index)
            return sl;
    }
    return NULL;
}

const char *Executor::param_name(uint32_t index){
    if (index < proto().param_names.size())
        return proto().param_names[index].c_str();
    struct symlist *sl = param_meta(index);
    return sl && sl->sym && sl->sym->name ? sl->sym->name : "parameter";
}

bool Executor::direct_param_is_const(uint32_t index) const{
    if (index != 0 || !current_def_ || !current_def_->code ||
        !current_def_->code->is_method)
        return false;
    return !(current_def_->code->sl &&
             current_def_->code->sl->inout_receiver);
}

value_t *Executor::assign_direct_param(uint32_t index, value_t *value,
                                       bool exact) {
    return ::assign_direct_param(make_slot_view(), index, value, exact);
}

value_t *Executor::compound_direct_param(uint32_t index, int op, value_t *value){
    return ::compound_direct_param(make_slot_view(), index, op, value);
}

value_t *Executor::incdec_direct_param(uint32_t index, int delta, bool prefix){
    return ::incdec_direct_param(make_slot_view(), index, delta, prefix);
}

struct symbol *Executor::direct_param_symbol(uint32_t index){
    if (index >= param_values_.size() ||
        index >= proto().param_names.size())
        return NULL;
    if (param_symbol_views_.size() <= index)
        param_symbol_views_.resize(index + 1);
    struct symbol &sym = param_symbol_views_[index];
    const std::string &name = proto().param_names[index];
    sym.name = const_cast<char *>(name.c_str());
    sym.name_len = name.size();
    sym.val = param_values_[index];
    type_constraint_set_any(&sym.type);
    sym.exported = false;
    sym.is_const = false;
    sym.is_uninitialized = false;
    sym.scope_owned = false;
    sym.global_slot = UINT32_MAX;
    return &sym;
}

void Executor::recycle_param_values(){
    for (value_t *value : param_values_)
        freeval(value);
    param_values_.clear();
}

void Executor::recycle_params(){
    if (direct_params_) {
        recycle_param_values();
        param_symbols_.clear();
    } else {
        recycle_param_symbols();
    }
}

void Executor::recycle_param_symbols(){
    if (!param_pool_safe_)
        return;
    for (struct symbol *sym : param_symbols_) {
        if (!sym)
            continue;
        freeval(sym->val);
        sym->val = NULL;
        sym->is_uninitialized = false;
        if (param_symbol_pool_.size() < 128)
            param_symbol_pool_.push_back(sym);
        else
            std::free(sym);
    }
    param_symbols_.clear();
}

bool Executor::bind_entry_param_patterns(){
    if (!proto().param_patterns_bound)
        return true;
    for (uint32_t root : proto().param_patterns) {
        if (root == UINT32_MAX || root >= proto().patterns.size())
            continue;
        for (const auto &binding :
             proto().patterns[root].binding_slots) {
            struct symbol *sym = lookupsym(binding.name.c_str());
            if (!sym || !sym->val) {
                yyerror("symbol not found %s", binding.name.c_str());
                return false;
            }
            if (direct_slots_) {
                if (binding.slot >= slot_values_.size()) {
                    yyerror("invalid bytecode slot");
                    return false;
                }
                freeval(slot_values_[binding.slot]);
                slot_values_[binding.slot] = dupval(sym->val);
                continue;
            }
            if (binding.slot >= slot_symbols_.size()) {
                yyerror("invalid bytecode slot");
                return false;
            }
            struct symbol *target = newsym(binding.name.c_str());
            target->val = dupval(sym->val);
            savesym(target);
            slot_symbols_[binding.slot] = target;
        }
    }
    return true;
}


} // namespace vm_exec
} // namespace ski
