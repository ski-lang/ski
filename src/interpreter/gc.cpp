#include "gc.h"

#include "cycle.h"
#include "gc_roots.h"
#include "refvalue.h"
#include "scopestack.h"
#include "structtype.h"
#include "symbol.h"
#include "valuetype.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

SKI_THREAD_LOCAL uint64_t gc_cell_epoch = 0;
SKI_THREAD_LOCAL std::size_t gc_pending_scopes = 0;

constexpr std::size_t kDefaultScopeBudget = 8192;
constexpr std::size_t kCellBudget = 8192;
constexpr std::size_t kRefBudget = 256;

std::size_t budget_from_env(const char *name, std::size_t fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return fallback;
    char *end = nullptr;
    unsigned long long parsed = std::strtoull(value, &end, 10);
    if (end == value || *end != '\0' || parsed == 0)
        return fallback;
    constexpr unsigned long long kMaxBudget = 1u << 20;
    if (parsed > kMaxBudget)
        parsed = kMaxBudget;
    return static_cast<std::size_t>(parsed);
}

SKI_THREAD_LOCAL std::size_t gc_scope_base =
    budget_from_env("SKI_GC_SCOPE_BUDGET", kDefaultScopeBudget);
SKI_THREAD_LOCAL std::size_t gc_cell_base =
    budget_from_env("SKI_GC_CELL_BUDGET", kCellBudget);
SKI_THREAD_LOCAL std::size_t gc_scope_budget = gc_scope_base;
SKI_THREAD_LOCAL std::size_t gc_cell_budget = gc_cell_base;
SKI_THREAD_LOCAL uint64_t gc_collection_count = 0;
SKI_THREAD_LOCAL uint64_t gc_cleared_scopes_total = 0;
SKI_THREAD_LOCAL uint64_t gc_swept_cells_total = 0;
SKI_THREAD_LOCAL uint64_t gc_swept_refs_total = 0;
SKI_THREAD_LOCAL unsigned gc_stress_safepoint_ticks = 0;
int gc_stress_mode = -1;

bool gc_stats_enabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("SKI_GC_STATS");
        return value && *value &&
               std::strcmp(value, "0") != 0 &&
               std::strcmp(value, "false") != 0 &&
               std::strcmp(value, "off") != 0;
    }();
    return enabled;
}

/* Test-only consistency check: re-mark the roots after a collection and
 * ensure no scope that was cleared is still reachable. */
bool gc_verify_roots_enabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("SKI_GC_VERIFY_ROOTS");
        return value && *value &&
               std::strcmp(value, "0") != 0 &&
               std::strcmp(value, "false") != 0 &&
               std::strcmp(value, "off") != 0;
    }();
    return enabled;
}

struct global_root_visitor {
    gc_global_root_visit_fn visit;
    void *ctx;
};

std::mutex &global_root_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<global_root_visitor> &global_root_visitors() {
    static std::vector<global_root_visitor> visitors;
    return visitors;
}

/*
 * Open-addressed pointer set for the collector's mark passes.  The previous
 * per-collection std::unordered_set allocated one node per reachable value
 * and scope; this keeps flat arrays and reuses the thread-local scratch
 * capacity across collections.  Clearing is a single contiguous fill.
 */
class flat_ptr_set {
  public:
    void clear() {
        std::fill(keys_.begin(), keys_.end(), nullptr);
        count_ = 0;
    }

    std::size_t size() const { return count_; }

    /* Drop a large retained capacity after a one-off big graph shrinks. */
    void shrink_if_wasteful() {
        if (keys_.empty())
            return;
        std::size_t needed = 16;
        const std::size_t wanted = (count_ + 1) * 2;
        while (needed < wanted)
            needed <<= 1;
        if (keys_.size() > 4096 && keys_.size() > needed * 4)
            rehash(needed);
    }

    bool insert(const void *key) {
        if (!key)
            return false;
        if (keys_.empty())
            rehash(16);
        const std::size_t mask = keys_.size() - 1;
        std::size_t index = hash_ptr(key) & mask;
        while (keys_[index] != nullptr) {
            if (keys_[index] == key)
                return false;
            index = (index + 1) & mask;
        }
        keys_[index] = key;
        ++count_;
        if (count_ * 10 > keys_.size() * 7)
            rehash(keys_.size() * 2);
        return true;
    }

    bool contains(const void *key) const {
        if (!key || keys_.empty())
            return false;
        const std::size_t mask = keys_.size() - 1;
        std::size_t index = hash_ptr(key) & mask;
        while (keys_[index] != nullptr) {
            if (keys_[index] == key)
                return true;
            index = (index + 1) & mask;
        }
        return false;
    }

    template <typename Fn> void for_each(Fn &&fn) const {
        for (const void *key : keys_) {
            if (key)
                fn(key);
        }
    }

  private:
    static std::size_t hash_ptr(const void *key) {
        std::uint64_t value = static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(key));
        value ^= value >> 33;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33;
        return static_cast<std::size_t>(value);
    }

    void rehash(std::size_t capacity) {
        std::vector<const void *> old_keys = std::move(keys_);
        keys_.assign(capacity, nullptr);
        count_ = 0;
        const std::size_t mask = capacity - 1;
        for (const void *key : old_keys) {
            if (!key)
                continue;
            std::size_t index = hash_ptr(key) & mask;
            while (keys_[index] != nullptr)
                index = (index + 1) & mask;
            keys_[index] = key;
            ++count_;
        }
    }

    std::vector<const void *> keys_;
    std::size_t count_ = 0;
};

struct gc_mark_scratch {
    flat_ptr_set live_scopes;
    flat_ptr_set seen_values;
    std::vector<std::shared_ptr<scope_t>> scopes;
    std::vector<scope_t *> scope_work;
    std::vector<value_t *> value_work;
};

SKI_THREAD_LOCAL gc_mark_scratch gc_thread_mark_scratch;
SKI_THREAD_LOCAL bool gc_thread_mark_scratch_busy = false;

/*
 * Cycle collection works at scope granularity.  Every cycle that can occur in
 * the current object model passes through a function closure, and therefore
 * through a scope.  Clearing symbol tables of scopes that are not reachable
 * from the active roots breaks those cycles.
 */
struct cycle_collector {
    flat_ptr_set &live_scopes;
    flat_ptr_set &seen_values;
    std::vector<scope_t *> &scope_work;
    std::vector<value_t *> &value_work;
    /* Native owners kept alive until the mark pass finishes. */
    std::vector<std::shared_ptr<void>> pins;
    std::size_t root_scope_marks = 0;
    std::size_t root_value_marks = 0;
    std::size_t parent_scope_marks = 0;
    std::size_t closure_scope_marks = 0;
    std::size_t value_mark_calls = 0;

    cycle_collector(flat_ptr_set &live, flat_ptr_set &seen,
                    std::vector<scope_t *> &scopes,
                    std::vector<value_t *> &values)
        : live_scopes(live), seen_values(seen), scope_work(scopes),
          value_work(values) {}

    void mark_scope(scope_t *s) {
        if (s)
            scope_work.push_back(s);
    }

    void mark_value(value_t *v) {
        if (v) {
            ++value_mark_calls;
            value_work.push_back(v);
        }
    }

    void mark_cell(const ski::intrusive_ptr<struct upvalue_cell> &cell) {
        if (!cell)
            return;
        cell->gc_epoch = gc_cell_epoch;
        if (cell->slot)
            mark_value(*cell->slot);
        else
            mark_value(cell->value);
    }

    void mark_function(const ski::intrusive_ptr<function_def> &def) {
        if (!def)
            return;
        if (def->closure) {
            ++closure_scope_marks;
            mark_scope(def->closure.get());
        }
        for (const auto &cell : def->upvalues)
            mark_cell(cell);
    }

    void drain() {
        for (;;) {
            while (!scope_work.empty()) {
                scope_t *s = scope_work.back();
                scope_work.pop_back();
                if (!live_scopes.insert(s))
                    continue;

                if (s->parent) {
                    ++parent_scope_marks;
                    mark_scope(s->parent.get());
                }
                for (struct symbol *sym : s->syms.small) {
                    if (sym)
                        mark_value(sym->val);
                }
                mark_value(s->ret);
            }

            if (value_work.empty())
                break;

            while (!value_work.empty()) {
                value_t *v = value_work.back();
                value_work.pop_back();
                if (!seen_values.insert(v))
                    continue;

                switch (v->type) {
                    case T_func: {
                        struct func_value_t *fv = (struct func_value_t *)v;
                        mark_function(fv->def);
                        break;
                    }
                    case T_method: {
                        struct method_value_t *method =
                            (struct method_value_t *)v;
                        mark_function(method->method);
                        break;
                    }
                    case T_userdata:
                        gc_mark_ref_value(
                            v, gc_cell_epoch,
                            [this](struct value_t *child) {
                                mark_value(child);
                            });
                        break;
                    default:
                        break;
                }

                for_each_value_child_raw(
                    v,
                    [](void *ctx, const struct value_t *child) {
                        static_cast<cycle_collector *>(ctx)->mark_value(
                            const_cast<value_t *>(child));
                    },
                    this);
            }
        }
    }
};

void mark_root_value(void *ctx, value_t *value) {
    cycle_collector *collector = static_cast<cycle_collector *>(ctx);
    if (value)
        ++collector->root_value_marks;
    collector->mark_value(value);
}

void mark_scope_root(void *ctx, struct scope_t *scope) {
    cycle_collector *collector = static_cast<cycle_collector *>(ctx);
    ++collector->root_scope_marks;
    collector->mark_scope(scope);
}

void pin_root_owner(void *ctx, std::shared_ptr<void> owner) {
    if (owner)
        static_cast<cycle_collector *>(ctx)->pins.push_back(std::move(owner));
}

SKI_THREAD_LOCAL gc_thread_roots_fn thread_roots_visitor = nullptr;

/* Every place the collector accepts a root.  The main mark pass and the
 * post-collection verification pass share this so they cannot drift apart. */
void mark_all_roots(cycle_collector &collector, scope_context &context) {
    collector.mark_scope(context.global_scope.get());
    collector.mark_scope(context.current.get());
    for (auto &s : context.restore_stack)
        collector.mark_scope(s.get());
    gc_roots_visit(context, mark_root_value, &collector);
    std::vector<global_root_visitor> visitors;
    {
        std::lock_guard<std::mutex> lock(global_root_mutex());
        visitors = global_root_visitors();
    }
    for (const global_root_visitor &entry : visitors) {
        entry.visit(entry.ctx, mark_root_value, &collector, &pin_root_owner,
                    &collector);
    }
    if (thread_roots_visitor)
        thread_roots_visitor(&collector, &mark_scope_root, &mark_root_value);
    structtype_visit_functions(
        [&collector](const ski::intrusive_ptr<function_def> &def) {
            collector.mark_function(def);
        });
}

/*
 * Closed upvalue cells own their value.  A closure cycle such as
 * `func f() { return f; }` is held through a cell rather than a scope, so
 * clearing scopes alone cannot free it.  Break every cell that was not
 * reached by the current mark pass (or every closed cell at teardown):
 * detach the values first so freeing one cycle cannot recursively touch a
 * cell that is still being swept, then free them.
 */
std::size_t sweep_cells(bool all, struct scope_context *only_context = nullptr) {
    std::vector<value_t *> doomed;
    std::size_t swept = 0;
    for (struct upvalue_cell *cell = gc_cell_registry_head(); cell;
         cell = cell->gc_next) {
        if (only_context && cell->owner != only_context)
            continue;
        if (!all && cell->gc_epoch == gc_cell_epoch)
            continue;
        if (cell->slot || !cell->value)
            continue;
        doomed.push_back(cell->value);
        cell->value = nullptr;
        ++swept;
    }
    for (value_t *value : doomed)
        freeval(value);
    return swept;
}

} // namespace

void gc_mark_upvalue_cell(struct upvalue_cell *cell) {
    if (cell)
        cell->gc_epoch = gc_cell_epoch;
}

void gc_set_thread_root_visitor(gc_thread_roots_fn visit) {
    thread_roots_visitor = visit;
}

void gc_add_global_root_visitor(gc_global_root_visit_fn visit, void *ctx) {
    if (!visit)
        return;
    std::lock_guard<std::mutex> lock(global_root_mutex());
    for (const global_root_visitor &entry : global_root_visitors()) {
        if (entry.visit == visit && entry.ctx == ctx)
            return;
    }
    global_root_visitors().push_back({visit, ctx});
}

void gc_mark_pinned_value(gc_pin_fn pin, void *pin_ctx, gc_mark_fn mark,
                          void *mark_ctx, struct value_t *value) {
    if (!pin || !mark || !value)
        return;
    struct value_t *held = dupval(value);
    if (!held)
        return;
    pin(pin_ctx, std::shared_ptr<void>(
                     held, [](void *p) { freeval((struct value_t *)p); }));
    mark(mark_ctx, held);
}

void gc_sweep_all_cells(scope_context &context) {
    sweep_cells(true, &context);
}

void collect_cycles(scope_context &context) {
    gc_mark_scratch local_scratch;
    const bool use_thread_scratch = !gc_thread_mark_scratch_busy;
    if (use_thread_scratch)
        gc_thread_mark_scratch_busy = true;
    struct scratch_guard {
        bool active;
        ~scratch_guard() {
            if (active)
                gc_thread_mark_scratch_busy = false;
        }
    } scratch_guard{use_thread_scratch};
    gc_mark_scratch &scratch =
        use_thread_scratch ? gc_thread_mark_scratch : local_scratch;
    const auto gc_start = std::chrono::steady_clock::now();

    std::vector<std::shared_ptr<scope_t>> &scopes = scratch.scopes;
    gather_scopes(context, scopes);
    ++gc_cell_epoch;
    scratch.live_scopes.clear();
    scratch.seen_values.clear();
    scratch.scope_work.clear();
    scratch.value_work.clear();
    if (scratch.scope_work.capacity() < scopes.size())
        scratch.scope_work.reserve(scopes.size());
    if (scratch.value_work.capacity() < scopes.size() / 2 + 16)
        scratch.value_work.reserve(scopes.size() / 2 + 16);

    cycle_collector collector(scratch.live_scopes, scratch.seen_values,
                              scratch.scope_work, scratch.value_work);
    collector.root_scope_marks = 2 + context.restore_stack.size();
    mark_all_roots(collector, context);
    collector.drain();

    const std::size_t live_scopes = collector.live_scopes.size();
    const std::size_t scope_count = scopes.size();
    std::size_t total_symbols = 0;
    std::size_t max_symbols = 0;
    if (gc_stats_enabled()) {
        for (auto &s : scopes) {
            total_symbols += s->syms.small.size();
            if (s->syms.small.size() > max_symbols)
                max_symbols = s->syms.small.size();
        }
    }
    const bool verify_roots = gc_verify_roots_enabled();
    std::size_t cleared_scopes = 0;
    std::unordered_set<scope_t *> cleared;
    if (verify_roots)
        cleared.reserve(scopes.size());
    for (auto &s : scopes) {
        if (collector.live_scopes.contains(s.get()))
            continue;
        ++cleared_scopes;
        if (verify_roots)
            cleared.insert(s.get());
        clear_scope(s.get());
        if (s->ret) {
            freeval(s->ret);
            s->ret = NULL;
        }
    }

    if (verify_roots) {
        auto require_live = [&cleared](scope_t *s, const char *what) {
            if (s && cleared.count(s)) {
                std::fprintf(stderr,
                             "[gc] root verification failed: %s %p was "
                             "cleared\n",
                             what, (void *)s);
                std::abort();
            }
        };
        require_live(context.current.get(), "current scope");
        require_live(context.global_scope.get(), "global scope");
        for (auto &s : context.restore_stack)
            require_live(s.get(), "restore-stack scope");
        gc_mark_scratch verify_scratch;
        cycle_collector verify(verify_scratch.live_scopes,
                               verify_scratch.seen_values,
                               verify_scratch.scope_work,
                               verify_scratch.value_work);
        mark_all_roots(verify, context);
        verify.drain();
        verify.live_scopes.for_each([&cleared](const void *raw) {
            scope_t *s = static_cast<scope_t *>(const_cast<void *>(raw));
            if (cleared.count(s)) {
                std::fprintf(stderr,
                             "[gc] root verification failed: reachable "
                             "scope %p was cleared\n",
                             (void *)s);
                std::abort();
            }
        });
        verify.pins.clear();
    }

    const std::size_t swept_refs = gc_sweep_unmarked_refs(gc_cell_epoch);
    const std::size_t swept_cells = sweep_cells(false, &context);
    scopes.clear();
    /* Pinned queue entries are only needed while this collector is tracing.
     * Release them before returning to the runtime. */
    collector.pins.clear();
    if (cleared_scopes > 0)
        prune_scopes(context);
    const std::size_t cell_allocations = value_cell_allocations();
    gc_pending_scopes = 0;
    value_reset_cell_allocations();
    gc_reset_ref_allocation_counter();

    ++gc_collection_count;
    gc_cleared_scopes_total += cleared_scopes;
    gc_swept_cells_total += swept_cells;
    gc_swept_refs_total += swept_refs;

    /* If almost nothing was reclaimed but the live set is large, scanning it
     * every base budget is wasted work.  A large root graph can live behind a
     * handful of scopes (for example a big dictionary held by the global
     * scope), so count value-marking work as well.  Grow the next budget;
     * shrink back when collection is actually productive. */
    if ((live_scopes > 4096 || collector.value_mark_calls > 4096) &&
        cleared_scopes * 2 < live_scopes) {
        const std::size_t cap = std::min(
            gc_scope_base * 128, (std::size_t)1 << 20);
        std::size_t next = gc_scope_budget * 2;
        if (cleared_scopes == 0 && collector.value_mark_calls > 4096)
            next = gc_scope_budget * 4;
        gc_scope_budget = std::min(
            std::max(next, live_scopes / 4), std::max(gc_scope_base, cap));
    } else if (cleared_scopes > live_scopes) {
        gc_scope_budget = std::max(gc_scope_base, gc_scope_budget / 2);
    }
    if (swept_cells * 2 < cell_allocations &&
        gc_cell_budget < gc_cell_base * 8) {
        gc_cell_budget *= 2;
    }

    if (gc_stats_enabled()) {
        std::size_t live_cells = 0;
        for (struct upvalue_cell *cell = gc_cell_registry_head(); cell;
             cell = cell->gc_next)
            ++live_cells;
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - gc_start)
                .count();
        std::fprintf(
            stderr,
            "[gc] n=%llu scopes=%zu live=%zu cleared=%zu cells=%zu "
            "live_cells=%zu live_funcs=%zu syms=%zu maxsyms=%zu refs=%zu "
            "live_refs=%zu budget=%zu cell_budget=%zu roots=%zu rvalues=%zu "
            "parents=%zu closures=%zu ms=%.3f\n",
            (unsigned long long)gc_collection_count, scope_count,
            live_scopes, cleared_scopes, swept_cells, live_cells,
            value_live_functions(), total_symbols, max_symbols, swept_refs,
            gc_live_ref_count(), gc_scope_budget, gc_cell_budget,
            collector.root_scope_marks, collector.root_value_marks,
            collector.parent_scope_marks, collector.closure_scope_marks,
            elapsed_ms);
    }

    scratch.live_scopes.shrink_if_wasteful();
    scratch.seen_values.shrink_if_wasteful();
    if (scopes.capacity() > 4096 && scopes.capacity() > scope_count * 4) {
        std::vector<std::shared_ptr<scope_t>>().swap(scopes);
    }
}

void maybe_collect_cycles() {
    scope_context &context = active_scope_context();
    static constexpr int COLLECT_INTERVAL = 64;
    static constexpr std::size_t SCOPE_GROWTH_THRESHOLD = 1024;
    static constexpr std::size_t REF_ALLOCATION_THRESHOLD = kRefBudget;

    ++context.statements_since_collect;

    bool due = context.statements_since_collect >= COLLECT_INTERVAL;
    if (!due && context.all_scopes.size() >
                    context.scopes_at_last_collect + SCOPE_GROWTH_THRESHOLD)
        due = true;
    if (!due && gc_ref_allocation_due(REF_ALLOCATION_THRESHOLD))
        due = true;
    if (!due && value_cell_allocations() >= gc_cell_budget)
        due = true;
    if (!due)
        return;

    context.statements_since_collect = 0;
    gc_pending_scopes = 0;
    value_reset_cell_allocations();
    gc_reset_ref_allocation_counter();
    collect_cycles(context);
    context.scopes_at_last_collect = context.all_scopes.size();
}

void gc_note_scope_created() { ++gc_pending_scopes; }

void gc_safepoint(struct scope_context &context, bool allow_stress) {
    static SKI_THREAD_LOCAL bool in_safepoint = false;
    if (in_safepoint)
        return;

    bool stress_due = false;
    if (allow_stress && gc_stress_enabled())
        stress_due = ((++gc_stress_safepoint_ticks) & 4095u) == 0;
    const bool due = stress_due || gc_pending_scopes >= gc_scope_budget ||
                     value_cell_allocations() >= gc_cell_budget ||
                     gc_ref_allocation_due(kRefBudget);
    if (!due)
        return;

    in_safepoint = true;
    gc_pending_scopes = 0;
    value_reset_cell_allocations();
    gc_reset_ref_allocation_counter();
    collect_cycles(context);
    context.scopes_at_last_collect = context.all_scopes.size();
    in_safepoint = false;
}

bool gc_stress_enabled() {
    if (gc_stress_mode < 0) {
        const char *value = std::getenv("SKI_GC_STRESS");
        gc_stress_mode = 0;
        if (value && *value) {
            gc_stress_mode = !(std::strcmp(value, "0") == 0 ||
                               std::strcmp(value, "false") == 0 ||
                               std::strcmp(value, "off") == 0 ||
                               std::strcmp(value, "no") == 0);
        }
    }
    return gc_stress_mode != 0;
}

gc_safepoint_fast_addresses gc_safepoint_fast_addresses_get() {
    gc_safepoint_fast_addresses out{};
    out.pending_scopes = (void *)&gc_pending_scopes;
    out.scope_budget = (void *)&gc_scope_budget;
    out.cell_allocations = (void *)value_cell_allocations_address();
    out.cell_budget = (void *)&gc_cell_budget;
    out.ref_allocations = (void *)gc_ref_allocations_address();
    out.stress_mode = (void *)&gc_stress_mode;
    return out;
}

void gc_get_stats(struct gc_stats &out) {
    out.collections = gc_collection_count;
    out.cleared_scopes = gc_cleared_scopes_total;
    out.swept_cells = gc_swept_cells_total;
    out.swept_refs = gc_swept_refs_total;
    scope_context &context = active_scope_context();
    for (const auto &weak : context.all_scopes) {
        if (ski_value_stats_enabled)
            ski_value_stats_note_scope_weak_lock();
        if (std::shared_ptr<scope_t> scope = weak.lock())
            ++out.live_scopes;
    }
    for (struct upvalue_cell *cell = gc_cell_registry_head(); cell;
         cell = cell->gc_next)
        ++out.live_cells;
    out.live_function_values = value_live_functions();
    out.live_refs = gc_live_ref_count();
    out.scope_budget = gc_scope_budget;
    out.cell_budget = gc_cell_budget;
    out.pending_scopes = gc_pending_scopes;
    out.stress = gc_stress_enabled();
}
