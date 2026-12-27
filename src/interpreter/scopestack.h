#ifndef _SCOPESTACK_H_
#define _SCOPESTACK_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "valuetype.h"
#include "gc_roots.h"

struct symbol;

/*
 * Scopes are usually tiny, so a linear vector beats a hash table for the
 * common case.  Once a scope grows past the threshold we build an index and
 * switch to hash lookups.
 */
struct symbol_table {
    static constexpr std::size_t linear_limit = 8;

    std::vector<struct symbol *> small;
    std::unordered_map<std::string_view, struct symbol *> index;
    bool indexed = false;

    struct symbol *find(std::string_view name) const;
    void insert(struct symbol *sym);
    void clear();
};

struct scope_t {
    std::shared_ptr<scope_t> parent;
    bool is_function = false;
    bool is_global = false;
    value_t *ret = nullptr;
    /* True when the executed AST return expression was statically proven to
     * match a closed exact return type. */
    bool ret_exact = false;
    symbol_table syms;
    scope_t *function_scope = nullptr;

    scope_t();
    ~scope_t();
};

struct scope_context {
    std::shared_ptr<scope_t> current;
    std::shared_ptr<scope_t> global_scope;
    /* Raw mirror for generated-code global-symbol cache validation. */
    scope_t *global_scope_raw = nullptr;
    std::vector<std::shared_ptr<scope_t>> restore_stack;
    std::vector<std::weak_ptr<scope_t>> all_scopes;
    /* Size at which all_scopes is scanned for expired entries next. */
    std::size_t prune_threshold = 4096;
    /* Stable index table for global symbols, used by LOAD_GLOBAL et al. */
    std::vector<struct symbol *> global_slots;
    int statements_since_collect = 0;
    size_t scopes_at_last_collect = 0;
    uint64_t global_generation = 0;
    /* Explicit VM/JIT frame roots, in push order. */
    std::vector<gc_root_frame> gc_roots;
    /* Native AOT frames that need marking, registered through one lazy
     * visitor per context so recursive native calls avoid per-frame root
     * registration traffic. */
    std::vector<void *> native_root_frames;
    std::size_t native_root_visitor_mark = 0;
    bool native_root_visitor_registered = false;
    /* Tokens published by a callee Return or a decorated wrapper's
     * _inout.finish, awaiting StoreBack.  Owned by this fiber. */
    std::vector<std::shared_ptr<struct inout_token>> inout_results;
    /* Consumed StoreBack tokens kept for reuse by this fiber's calls. */
    std::vector<std::shared_ptr<struct inout_token>> free_inout_tokens;
    /* Direct receiver handoff for tiny mutating &self methods that do not
     * need a token/decorator protocol; consumed by the next StoreBack. */
    struct value_t *pending_tiny_self = nullptr;
};


#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define SKI_SCOPE_TLS_DECL __attribute__((tls_model("global-dynamic")))
#else
#define SKI_SCOPE_TLS_DECL
#endif
extern SKI_THREAD_LOCAL scope_context *active_scope_context_ptr
    SKI_SCOPE_TLS_DECL;
scope_context &active_scope_context_fallback();
inline scope_context &active_scope_context() {
    scope_context *context = active_scope_context_ptr;
    return context ? *context : active_scope_context_fallback();
}
void set_active_scope_context(scope_context *context);

/* Inline fast paths for the hot frame-entry/exit root registration. */
inline size_t gc_roots_push_visitor_inline(
    scope_context &context, void *ctx, gc_root_visit_fn visit) {
    const size_t mark = context.gc_roots.size();
    gc_root_frame frame;
    frame.kind = gc_root_frame::Kind::Visitor;
    frame.ctx = ctx;
    frame.visit = visit;
    context.gc_roots.push_back(frame);
    return mark;
}

inline void gc_roots_pop_inline(scope_context &context, size_t mark) {
    if (mark < context.gc_roots.size())
        context.gc_roots.resize(mark);
    else if (mark > context.gc_roots.size())
        context.gc_roots.clear();
}
uint64_t scope_global_generation();

struct scope_t *topscope();
std::shared_ptr<scope_t> current_scope();
void pushscope();
void pushscope_isolated();
void pushscope_closure(const std::shared_ptr<struct scope_t> &);
void initscope();
void initscope(scope_context &context);
void popscope();
void donescope();
void donescope(scope_context &context);
void adopt_scopes(scope_context &from, scope_context &to);
bool scope_teardown_active();
void clear_scope(struct scope_t *s);
void prune_scopes(scope_context &context);
void gather_scopes(scope_context &context,
                   std::vector<std::shared_ptr<scope_t>> &out);
void save_global_symbol(const char *name, value_t *v);
value_t *lookup_global_symbol(const char *name);
void save_root_symbol(const char *name, value_t *v);
value_t *lookup_root_symbol(const char *name);
/* Stable global slot for `name`, or -1 if it is not a current global. */
int global_symbol_slot(const char *name);
struct symbol *lookupsym(const char *);
bool isrepeated(const char *);
void savesym(struct symbol *);
bool retval(struct value_t *);

#endif
