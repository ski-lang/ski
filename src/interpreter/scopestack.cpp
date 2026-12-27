#include "scopestack.h"
#include "builtin_ids.h"
#include "gc.h"
#include "structtype.h"
#include "symbol.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

static SKI_THREAD_LOCAL scope_context fallback_context;
constinit SKI_THREAD_LOCAL scope_context *active_scope_context_ptr
    SKI_SCOPE_TLS_DECL = nullptr;
static SKI_THREAD_LOCAL bool tearing_down = false;

bool scope_teardown_active() {
    return tearing_down;
}

scope_context &active_scope_context_fallback() {
    return fallback_context;
}

void set_active_scope_context(scope_context *context) {
    active_scope_context_ptr = context;
}

uint64_t scope_global_generation() {
    return active_scope_context().global_generation;
}

struct symbol *symbol_table::find(std::string_view name) const {
    if (indexed) {
        auto it = index.find(name);
        return it == index.end() ? NULL : it->second;
    }
    for (struct symbol *sym : small) {
        if (sym->name_len == name.size() &&
            std::memcmp(sym->name, name.data(), name.size()) == 0)
            return sym;
    }
    return NULL;
}

void symbol_table::insert(struct symbol *sym) {
    std::string_view key(sym->name, sym->name_len);
    small.push_back(sym);

    if (indexed) {
        index.emplace(key, sym);
    } else if (small.size() > linear_limit) {
        index.reserve(small.size() * 2);
        for (struct symbol *s : small)
            index.emplace(std::string_view(s->name, s->name_len), s);
        indexed = true;
    }
}

void symbol_table::clear() {
    index.clear();
    small.clear();
}

void clear_scope(scope_t *s) {
    if (!s) return;
    s->syms.index.clear();
    for (struct symbol *sym : s->syms.small) {
        if (sym) {
            freeval(sym->val);
            std::free(sym);
        }
    }
    s->syms.small.clear();
}

scope_t::scope_t() {
    if (ski_value_stats_enabled)
        ski_value_stats_note_scope_construct();
}

scope_t::~scope_t() {
    if (ski_value_stats_enabled)
        ski_value_stats_note_scope_destroy();
    clear_scope(this);
    if (ret) {
        freeval(ret);
        ret = NULL;
    }
}

void prune_scopes(scope_context &context) {
    auto &all_scopes = context.all_scopes;
    std::size_t write = 0;
    for (std::size_t i = 0; i < all_scopes.size(); ++i) {
        if (all_scopes[i].expired())
            continue;
        if (write != i)
            all_scopes[write] = std::move(all_scopes[i]);
        ++write;
    }
    all_scopes.resize(write);
    /*
     * A scan is O(size).  Scopes can stay alive until the next statement when
     * a loop creates closures (scope <-> closure cycles are reclaimed
     * between statements), so a fixed trigger would rescan the whole list on
     * every push and turn closure creation inside a loop quadratic.  Scan
     * again only after the list has roughly doubled.
     */
    context.prune_threshold =
        std::max<std::size_t>(4096, all_scopes.size() * 2);
}

void gather_scopes(scope_context &context,
                   std::vector<std::shared_ptr<scope_t>> &out) {
    out.clear();
    auto &all_scopes = context.all_scopes;
    out.reserve(all_scopes.size());
    std::size_t write = 0;
    for (std::size_t i = 0; i < all_scopes.size(); ++i) {
        if (ski_value_stats_enabled)
            ski_value_stats_note_scope_weak_lock();
        std::shared_ptr<scope_t> scope = all_scopes[i].lock();
        if (!scope)
            continue;
        out.push_back(std::move(scope));
        if (write != i)
            all_scopes[write] = std::move(all_scopes[i]);
        ++write;
    }
    all_scopes.resize(write);
    context.prune_threshold =
        std::max<std::size_t>(4096, all_scopes.size() * 2);
}

static void register_scope(scope_context &context,
                           const std::shared_ptr<scope_t> &s) {
    if (context.all_scopes.size() > context.prune_threshold)
        prune_scopes(context);
    context.all_scopes.push_back(s);
}

struct scope_t *topscope() {
    return active_scope_context().current.get();
}

std::shared_ptr<scope_t> current_scope() {
    return active_scope_context().current;
}

static void push_scope_impl(bool is_function,
                            const std::shared_ptr<scope_t> &parent) {
    scope_context &context = active_scope_context();
    std::shared_ptr<scope_t> s = std::make_shared<scope_t>();
    s->parent = parent;
    s->is_function = is_function;
    s->is_global = false;
    s->ret = NULL;
    s->ret_exact = false;
    s->function_scope =
        is_function ? s.get() : (parent ? parent->function_scope : NULL);
    register_scope(context, s);
    gc_note_scope_created();
    context.restore_stack.push_back(context.current);
    context.current = s;
}

void pushscope() {
    push_scope_impl(false, active_scope_context().current);
}

void pushscope_isolated() {
    scope_context &context = active_scope_context();
    /* Isolated scopes hide the caller's globals but still see the small set of
     * root-level default bindings. */
    std::shared_ptr<scope_t> root =
        context.global_scope ? context.global_scope->parent
                             : std::shared_ptr<scope_t>();
    push_scope_impl(false, root);
}

void pushscope_closure(const std::shared_ptr<scope_t> &parent) {
    scope_context &context = active_scope_context();
    push_scope_impl(true, parent ? parent : context.global_scope);
}

void initscope() {
    initscope(active_scope_context());
}

/* A small set of unavoidable convenience values lives in the root scope, so
 * local declarations, explicit imports, and package scopes can shadow it. */
static void install_default_value_bindings(const std::shared_ptr<scope_t> &root) {
    static const struct {
        const char *name;
        int id;
    } bindings[] = {
        {"list", B_list},
        {"dict", B_dict},
        {"tuple", B_tuple},
        {"pair", B_pair},
        {"input", B_input},
        {"print", B_print},
        {"println", B_println},
    };
    for (const auto &entry : bindings) {
        struct symbol *sym = newsym(entry.name);
        sym->val = newbuiltinval(entry.id);
        sym->is_const = true;
        sym->scope_owned = true;
        root->syms.insert(sym);
    }
}

void save_root_symbol(const char *name, value_t *v) {
    scope_context &context = active_scope_context();
    if (!name || !context.global_scope)
        return;
    std::shared_ptr<scope_t> root = context.global_scope->parent;
    if (!root)
        return;
    std::string_view key(name);
    if (struct symbol *existing = root->syms.find(key)) {
        freeval(existing->val);
        existing->val = v;
        return;
    }
    struct symbol *sym = newsym(name);
    sym->val = v;
    sym->is_const = true;
    sym->scope_owned = true;
    root->syms.insert(sym);
}

value_t *lookup_root_symbol(const char *name) {
    scope_context &context = active_scope_context();
    if (!name || !context.global_scope)
        return NULL;
    std::shared_ptr<scope_t> root = context.global_scope->parent;
    if (!root)
        return NULL;
    struct symbol *sym = root->syms.find(std::string_view(name));
    return sym ? sym->val : NULL;
}

void initscope(scope_context &context) {
    if (context.current) return;
    structtype_install_builtin_protocols();
    structtype_install_builtin_enums();
    std::shared_ptr<scope_t> root = std::make_shared<scope_t>();
    root->parent.reset();
    root->is_function = false;
    root->is_global = false;
    root->ret = NULL;
    root->ret_exact = false;
    root->function_scope = NULL;
    install_default_value_bindings(root);

    std::shared_ptr<scope_t> s = std::make_shared<scope_t>();
    s->parent = root;
    s->is_function = false;
    s->is_global = true;
    s->ret = NULL;
    s->ret_exact = false;
    s->function_scope = NULL;
    register_scope(context, s);
    context.global_scope = s;
    context.global_scope_raw = s.get();
    context.current = s;
    context.restore_stack.clear();
    context.global_slots.clear();
    ++context.global_generation;
}

void popscope() {
    scope_context &context = active_scope_context();
    if (!context.current || context.restore_stack.empty()) return;
    context.current = context.restore_stack.back();
    context.restore_stack.pop_back();
}

void donescope() {
    donescope(active_scope_context());
}

void adopt_scopes(scope_context &from, scope_context &to) {
    if (tearing_down)
        return;
    for (auto &scope : from.all_scopes)
        to.all_scopes.push_back(scope);
    from.all_scopes.clear();
    from.restore_stack.clear();
    from.global_slots.clear();
    from.gc_roots.clear();
    from.native_root_frames.clear();
    from.native_root_visitor_registered = false;
    from.native_root_visitor_mark = 0;
    for (auto &token : from.inout_results)
        to.inout_results.push_back(std::move(token));
    from.inout_results.clear();
    from.free_inout_tokens.clear();
    if (from.pending_tiny_self) {
        freeval(from.pending_tiny_self);
        from.pending_tiny_self = nullptr;
    }
    from.current.reset();
    from.global_scope.reset();
    from.global_scope_raw = nullptr;
}

void donescope(scope_context &context) {
    std::shared_ptr<scope_t> root_scope =
        context.global_scope ? context.global_scope->parent
                             : std::shared_ptr<scope_t>();
    bool previous_tearing_down = tearing_down;
    tearing_down = true;
    context.restore_stack.clear();

    /*
     * Closures can create reference cycles between a scope and the function
     * values stored in it.  Clearing all symbol tables first breaks those
     * cycles, so the remaining shared_ptr references can be released.
     */
    for (auto &w : context.all_scopes) {
        if (ski_value_stats_enabled)
            ski_value_stats_note_scope_weak_lock();
        if (std::shared_ptr<scope_t> s = w.lock())
            clear_scope(s.get());
    }
    /*
     * The root scope is the global scope's parent and is intentionally not
     * registered in all_scopes.  Clear it explicitly as well: a closure can
     * still hold a reference to it after the context is reset, and leaving
     * its symbols alive would keep the whole std namespace graph reachable.
     */
    if (root_scope)
        clear_scope(root_scope.get());

    context.current.reset();
    context.global_scope.reset();
    context.global_scope_raw = nullptr;
    context.all_scopes.clear();
    context.prune_threshold = 4096;
    context.global_slots.clear();
    context.gc_roots.clear();
    context.native_root_frames.clear();
    context.native_root_visitor_registered = false;
    context.native_root_visitor_mark = 0;
    /* Token destructors release any value still awaiting StoreBack. */
    context.inout_results.clear();
    context.free_inout_tokens.clear();
    if (context.pending_tiny_self) {
        freeval(context.pending_tiny_self);
        context.pending_tiny_self = nullptr;
    }
    gc_sweep_all_cells(context);
    context.statements_since_collect = 0;
    context.scopes_at_last_collect = 0;
    ++context.global_generation;
    tearing_down = previous_tearing_down;
}

void save_global_symbol(const char *name, value_t *v) {
    scope_context &context = active_scope_context();
    if (!context.global_scope || !name)
        return;
    std::string_view key(name);
    struct symbol *existing = context.global_scope->syms.find(key);
    if (existing) {
        freeval(existing->val);
        existing->val = v;
        return;
    }
    struct symbol *sym = newsym(name);
    sym->val = v;
    sym->scope_owned = true;
    context.global_scope->syms.insert(sym);
    if (sym->global_slot == UINT32_MAX) {
        sym->global_slot = static_cast<uint32_t>(context.global_slots.size());
        context.global_slots.push_back(sym);
    }
    ++context.global_generation;
}

int global_symbol_slot(const char *name) {
    scope_context &context = active_scope_context();
    if (!context.global_scope || !name)
        return -1;
    struct symbol *sym =
        context.global_scope->syms.find(std::string_view(name));
    if (!sym || sym->global_slot == UINT32_MAX)
        return -1;
    return static_cast<int>(sym->global_slot);
}

value_t *lookup_global_symbol(const char *name) {
    scope_context &context = active_scope_context();
    if (!context.global_scope || !name)
        return NULL;
    struct symbol *sym =
        context.global_scope->syms.find(std::string_view(name));
    return sym ? sym->val : NULL;
}

struct symbol *lookupsym(const char *sym) {
    if (!sym) return NULL;
    scope_context &context = active_scope_context();
    std::string_view key(sym);
    for (scope_t *s = context.current.get(); s; s = s->parent.get()) {
        if (struct symbol *found = s->syms.find(key))
            return found;
    }
    return NULL;
}

bool isrepeated(const char *sym) {
    scope_context &context = active_scope_context();
    if (!context.current || !sym) return false;
    return context.current->syms.find(std::string_view(sym)) != NULL;
}

void savesym(struct symbol *sp) {
    scope_context &context = active_scope_context();
    if (!context.current) return;
    context.current->syms.insert(sp);
    if (sp)
        sp->scope_owned = true;
    if (context.current->is_global) {
        if (sp && sp->global_slot == UINT32_MAX) {
            sp->global_slot =
                static_cast<uint32_t>(context.global_slots.size());
            context.global_slots.push_back(sp);
        }
        ++context.global_generation;
    }
}

bool retval(struct value_t *r) {
    scope_context &context = active_scope_context();
    if (context.current && context.current->function_scope) {
        context.current->function_scope->ret = r;
        return true;
    }
    return false;
}
