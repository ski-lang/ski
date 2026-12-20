#include "vm_executor.h"

namespace ski {
namespace vm_exec {

VmSlotView Executor::make_slot_view(){
    VmSlotView view;
    view.proto = &proto();
    view.current_def = current_def_.get();
    view.param_values = &param_values_;
    view.slot_values = &slot_values_;
    view.slot_const = &slot_const_;
    return view;
}

struct symbol *Executor::direct_slot_symbol(uint32_t index){
    if (index >= slot_values_.size() || index >= proto().slots.size())
        return NULL;
    if (slot_symbol_views_.size() <= index)
        slot_symbol_views_.resize(index + 1);
    struct symbol &sym = slot_symbol_views_[index];
    const std::string &name = proto().slots[index].name;
    sym.name = const_cast<char *>(name.c_str());
    sym.name_len = name.size();
    sym.val = slot_values_[index];
    type_constraint_set_any(&sym.type);
    sym.exported = false;
    sym.is_const = proto().slots[index].is_const ||
                   (index < slot_const_.size() && slot_const_[index]);
    sym.is_uninitialized = false;
    sym.scope_owned = false;
    sym.global_slot = UINT32_MAX;
    return &sym;
}

value_t *Executor::assign_direct_slot(uint32_t index, value_t *value,
                                      bool exact) {
    return ::assign_direct_slot(make_slot_view(), index, value, exact);
}

value_t *Executor::compound_direct_slot(uint32_t index, int op, value_t *value){
    return ::compound_direct_slot(make_slot_view(), index, op, value);
}

value_t *Executor::incdec_direct_slot(uint32_t index, int delta, bool prefix){
    return ::incdec_direct_slot(make_slot_view(), index, delta, prefix);
}

void Executor::recycle_slot_values(){
    for (value_t *value : slot_values_)
        freeval(value);
    slot_values_.clear();
}

void Executor::recycle_slots(){
    if (direct_slots_) {
        recycle_slot_values();
        slot_symbols_.clear();
    } else {
        recycle_slot_symbols();
    }
}

void Executor::recycle_slot_symbols(){
    if (!slot_pool_safe_) {
        slot_symbols_.clear();
        return;
    }
    for (struct symbol *&sym : slot_symbols_) {
        if (!sym)
            continue;
        if (sym->scope_owned) {
            sym = NULL;
            continue;
        }
        freeval(sym->val);
        sym->val = NULL;
        sym->is_uninitialized = false;
        if (slot_symbol_pool_.size() < 256)
            slot_symbol_pool_.push_back(sym);
        else
            std::free(sym);
        sym = NULL;
    }
    slot_symbols_.clear();
}

void Executor::push(value_t *value){
    stack_.push_back(value);
    if (vm_stats_enabled && stack_.size() > vm_stats.max_stack)
        vm_stats.max_stack = stack_.size();
}

value_t *Executor::pop_checked(){
    if (stack_.size() <= frame_stack_base_) {
        yyerror("internal bytecode stack underflow");
        return NULL;
    }
    value_t *value = stack_.back();
    stack_.pop_back();
    return value;
}

value_t *Executor::cell_value(const struct upvalue_cell *cell){
    if (!cell)
        return NULL;
    return cell->slot ? *cell->slot : cell->value;
}

void Executor::close_upvalue(struct upvalue_cell &cell){
    close_upvalue_cell(cell);
}

void Executor::close_upvalue_at(value_t **storage){
    for (auto it = open_upvalues_.begin(); it != open_upvalues_.end();) {
        if ((*it)->slot == storage) {
            close_upvalue(**it);
            it = open_upvalues_.erase(it);
        } else {
            ++it;
        }
    }
}

void Executor::close_upvalues(){
    for (auto &cell : open_upvalues_)
        close_upvalue(*cell);
    open_upvalues_.clear();
}

void Executor::mark_gc_roots(gc_mark_fn mark, void *ctx){
    VmRootView view;
    view.stack = &stack_;
    view.param_symbols = &param_symbols_;
    view.param_values = &param_values_;
    view.slot_symbols = &slot_symbols_;
    view.slot_values = &slot_values_;
    view.open_upvalues = &open_upvalues_;
    view.current_def = &current_def_;
    view.iterators = &iterators_;
    view.defer_scopes = &defer_scopes_;
    view.saved_states = &saved_states_;
    mark_vm_roots(view, mark, ctx);
}

void Executor::close_scope_upvalues(scope_t *scope){
    if (!scope)
        return;
    for (struct symbol *sym : scope->syms.small) {
        if (!sym)
            continue;
        close_upvalue_at(&sym->val);
    }
}

bool Executor::frame_uses_symbol_cells() const{
    return !direct_slots_ || !direct_params_;
}

struct symbol *Executor::local_symbol_for_capture(const char *name){
    if (!name || !*name)
        return NULL;
    for (scope_t *s = active_scope_context().current.get(); s;
         s = s->parent.get()) {
        if (s->is_global)
            break;
        if (struct symbol *sym = s->syms.find(name))
            return sym;
        if (s->is_function)
            break;
    }
    return NULL;
}

struct upvalue_cell *Executor::upvalue_cell_at(uint32_t index){
    if (index >= proto().upvalues.size()) {
        yyerror("invalid bytecode upvalue");
        return NULL;
    }
    if (!current_def_ || index >= current_def_->upvalues.size())
        return NULL;
    return current_def_->upvalues[index].get();
}

struct symbol *Executor::upvalue_symbol_view(uint32_t index){
    if (index >= proto().upvalues.size()) {
        yyerror("invalid bytecode upvalue");
        return NULL;
    }
    struct upvalue_cell *cell = upvalue_cell_at(index);
    if (!cell) {
        const char *name = proto().upvalues[index].c_str();
        struct symbol *sym = name && *name ? lookupsym(name) : NULL;
        scope_context &scopes = active_scope_context();
        if (!sym) {
            yyerror("symbol not found %s", name ? name : "");
            return NULL;
        }
        if (!scopes.global_scope ||
            scopes.global_scope->syms.find(name) != sym) {
            if (frame_uses_symbol_cells())
                return sym;
            yyerror("upvalue %s is not captured by a frame slot", name);
            return NULL;
        }
        return sym;
    }
    if (upvalue_symbol_views_.size() <= index)
        upvalue_symbol_views_.resize(index + 1);
    struct symbol &sym = upvalue_symbol_views_[index];
    sym.name = const_cast<char *>(proto().upvalues[index].c_str());
    sym.name_len = proto().upvalues[index].size();
    sym.val = cell_value(cell);
    if (cell->type)
        type_constraint_assign(&sym.type, cell->type);
    else
        type_constraint_set_any(&sym.type);
    sym.exported = false;
    sym.is_const = cell->is_const;
    sym.is_uninitialized = false;
    sym.scope_owned = false;
    sym.global_slot = UINT32_MAX;
    return &sym;
}

struct symbol *Executor::upvalue_fallback_symbol(uint32_t index){
    if (index >= proto().upvalues.size()) {
        yyerror("invalid bytecode upvalue");
        return NULL;
    }
    const char *name = proto().upvalues[index].c_str();
    struct symbol *sym = name && *name ? lookupsym(name) : NULL;
    scope_context &scopes = active_scope_context();
    if (!sym) {
        yyerror("symbol not found %s", name ? name : "");
        return NULL;
    }
    if (!scopes.global_scope ||
        scopes.global_scope->syms.find(name) != sym) {
        if (frame_uses_symbol_cells())
            return sym;
        yyerror("upvalue %s is not captured by a frame slot", name);
        return NULL;
    }
    return sym;
}

void Executor::invalidate_name_cache(){
    /*
     * PopScope invalidates every symbol from the popped scope.  Bumping
     * the epoch makes those entries miss lazily instead of walking the
     * whole cache on every scope exit.
     */
    ++name_scope_generation_;
}

void Executor::invalidate_name_cache(const char *name){
    if (!name || !*name) {
        invalidate_name_cache();
        return;
    }
    for (size_t i = 0; i < name_cache_.size(); ++i) {
        if (!name_cache_[i].sym)
            continue;
        if (i < proto().consts.size() &&
            proto().consts[i].kind == ConstantKind::Name &&
            proto().consts[i].name == name)
            name_cache_[i].sym = nullptr;
    }
}

void Executor::free_items(std::vector<value_t *> &items, size_t start){
    for (size_t i = start; i < items.size(); ++i) {
        freeval(items[i]);
        items[i] = NULL;
    }
}

void Executor::free_args(std::vector<value_t *> &args){
    for (value_t *arg : args)
        freeval(arg);
    args.clear();
}

void Executor::free_args(value_t **args, size_t argc){
    for (size_t i = 0; i < argc; ++i)
        freeval(args[i]);
}

bool Executor::is_control(const value_t *value){
    return value && (value->type == T_return || value->type == T_break ||
                     value->type == T_continue);
}


} // namespace vm_exec
} // namespace ski
