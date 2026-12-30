#include "typecheck.h"

#include "ast.h"
#include "diagnostics.h"
#include "typecheck_builtins.h"
#include "typecheck_state.h"
#include "typecheck_generic.h"
#include "typecheck_mode.h"
#include "typecheck_narrow.h"
#include "typecheck_facts.h"
#include "typecheck_compound.h"
#include "typecheck_fields.h"
#include "typecheck_suspend.h"
#include "typecheck_types.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "diag_collect.h"
#include "diagnostics.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "static_type.h"
#include "structeval.h"
#include "structtype.h"
#include "valuetype.h"

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "typecheck_checker.h"

namespace ski {
namespace typecheck {

using namespace detail;

bool check_statement(struct ast *statement) {
    if (suppressed() || mode() == Mode::Off || !statement)
        return true;
    Checker checker(diag_current_source_name(),
                    diag_current_package_name());
    /* Interactive, keep-going, diagnostics-collecting (lint/LSP) and
     * package-loading parses continue after a failed statement and need the
     * previous persistent bindings intact.  A normal script parse stops on
     * the first type error, so its bindings can be moved through the Env
     * without an O(N) map copy per top-level statement. */
    const bool preserve_on_failure =
        g_interactive || g_keep_going || diag_collect_active() ||
        g_package_loading != 0;
    Env env;
    if (preserve_on_failure) {
        auto saved = g_persistent_bindings.find(checker.source);
        if (saved != g_persistent_bindings.end())
            env.vars = saved->second;
    } else {
        auto saved = g_persistent_bindings.find(checker.source);
        if (saved != g_persistent_bindings.end())
            env.vars = std::move(saved->second);
    }
    bool ok = checker.check_stmt(statement, env);
    if (ok && !checker.error_) {
        g_persistent_bindings[checker.source] = std::move(env.vars);
    } else if (!preserve_on_failure) {
        /* The script stops after this error; keep the map well-formed. */
        g_persistent_bindings[checker.source] = std::move(env.vars);
    }
    return ok && !checker.error_;
}

void forget_source(const std::string &source_name) {
    g_import_aliases.erase(source_name);
    g_selective_imports.erase(source_name);
    g_selective_import_names.erase(source_name);
    g_persistent_bindings.erase(source_name);
    g_exported_types.erase(source_name);
}

namespace {

struct deferred_statement {
    struct ast *node = nullptr;
    std::string source;
    std::string package;
};

SKI_THREAD_LOCAL std::string g_deferred_source;
SKI_THREAD_LOCAL std::vector<deferred_statement> g_deferred_statements;

struct diag_source_guard {
    std::string source = diag_current_source_name();
    std::string package = diag_current_package_name();
    ~diag_source_guard() {
        diag_set_source_name(source);
        diag_set_package_name(package);
    }
};

bool ast_mentions_any_name(const struct ast *root,
                           const std::unordered_set<std::string> &names) {
    if (!root || names.empty())
        return false;
    bool found = false;
    ski::ast_analysis::walk_ast(
        root, [&](const struct ast *node) {
            if (found)
                return ski::ast_analysis::AstWalkAction::Stop;
            if (node && node->nodetype == 'N') {
                const char *name = ((const struct symref *)node)->name;
                if (name && names.count(name)) {
                    found = true;
                    return ski::ast_analysis::AstWalkAction::Stop;
                }
            }
            return ski::ast_analysis::AstWalkAction::Continue;
        });
    return found;
}

/* `Checker::infer` only reads variable bindings for these expression forms;
 * mutating forms (assignments, blocks, lambdas, control-flow regions, casts
 * and yields) are excluded.  Top-level let pre-passes can therefore reuse one
 * shared Env instead of copying every persistent binding per statement. */
bool inference_reads_env_only(const struct ast *expr) {
    if (!expr)
        return true;
    bool readonly = true;
    ski::ast_analysis::walk_ast(
        expr, [&](const struct ast *node) {
            if (!node)
                return ski::ast_analysis::AstWalkAction::Continue;
            switch (node->nodetype) {
                case 'V':
                case 'N':
                case 'k':
                case 'l':
                case 'd':
                case 'x':
                case '?':
                case 'y':
                case 'C':
                case 'G':
                case NODE_GENERIC_APPLY:
                case 'j':
                case 'A':
                case 'Q':
                case '!':
                case 'M':
                case '~':
                case '1':
                case '2':
                case '3':
                case '4':
                case '5':
                case '6':
                case '+':
                case '-':
                case '*':
                case '/':
                case '%':
                case '&':
                case '|':
                case '^':
                case 's':
                case 'r':
                case NODE_TUPLE:
                case NODE_BINARY_USHR:
                case NODE_OPTIONAL_CHAIN:
                case NODE_REF_TARGET:
                    return ski::ast_analysis::AstWalkAction::Continue;
                default:
                    readonly = false;
                    return ski::ast_analysis::AstWalkAction::Stop;
            }
        });
    return readonly;
}

bool check_ordered_statement(struct ast *statement) {
    if (suppressed() || mode() == Mode::Off || !statement)
        return true;
    if (statement->nodetype != 'D' ||
        !inference_reads_env_only(
            ((const struct symdef *)statement)->v))
        return check_statement(statement);
    Checker checker(diag_current_source_name(),
                    diag_current_package_name());
    Env base;
    Env child;
    child.parent = &base;
    auto saved = g_persistent_bindings.find(checker.source);
    if (saved != g_persistent_bindings.end())
        base.vars = std::move(saved->second);
    bool ok = checker.check_stmt(statement, child);
    if (ok && !checker.error_) {
        for (auto &entry : child.vars)
            base.vars[entry.first] = std::move(entry.second);
        if (saved != g_persistent_bindings.end())
            saved->second = std::move(base.vars);
        else
            g_persistent_bindings.emplace(checker.source,
                                          std::move(base.vars));
    } else if (saved != g_persistent_bindings.end()) {
        saved->second = std::move(base.vars);
    }
    return ok && !checker.error_;
}

std::shared_ptr<const struct type_constraint> inferred_constraint_for(
    const TypeNode *type) {
    if (!type)
        return nullptr;
    struct type_constraint *constraint = type_constraint_from_node(type);
    if (!constraint)
        return nullptr;
    std::shared_ptr<const struct type_constraint> result =
        std::make_shared<const struct type_constraint>(*constraint);
    free_type_constraint(constraint);
    return result;
}

const TypeNode *infer_unannotated_function_summary(
    struct funcdef *def, const std::unordered_set<std::string> &cycle_names,
    const std::string &source, const std::string &package,
    const std::unordered_map<std::string, VarInfo> &outer_vars,
    const TypeNode *self_type = nullptr) {
    if (!def || !def->ast)
        return nullptr;
    Checker checker(source, package);
    checker.error_ = true;
    if (std::shared_ptr<function_code> code = get_function_code(def))
        checker.active_function_code = code.get();
    Env preview;
    preview.flow_boundary = true;
    preview.vars = outer_vars;
    for (struct symlist *item = def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        const TypeNode *type = type_from_constraint(item->type);
        if (!item->type && self_type && name &&
            std::strcmp(name, "self") == 0)
            type = self_type;
        if (item->variadic)
            type = type_container(TYPE_LIST, {type});
        preview.define(name, type);
    }
    const TypeNode *seed = nullptr;
    if (def->is_generator) {
        checker.precompute_ = true;
        const TypeNode *element = nullptr;
        ski::ast_analysis::walk_ast(
            def->ast, [&](const struct ast *node) {
                if (!node)
                    return ski::ast_analysis::AstWalkAction::Continue;
                if (node->nodetype == 'Z')
                    return ski::ast_analysis::AstWalkAction::SkipChildren;
                if (node->nodetype == 'w' && node->l &&
                    !ast_mentions_any_name(node->l, cycle_names)) {
                    const TypeNode *type =
                        checker.infer(node->l, preview);
                    /* Locals outside the preview environment stay open;
                     * do not let one unrelated yield erase a concrete seed. */
                    if (type && type->kind != TYPE_ANY &&
                        type->kind != TYPE_INVALID)
                        element =
                            element ? join_types(element, type) : type;
                }
                return ski::ast_analysis::AstWalkAction::Continue;
            });
        if (!element || element->kind == TYPE_ANY)
            return nullptr;
        return type_container(TYPE_GENERATOR, {element, type_any()});
    }
    ski::ast_analysis::walk_ast(
        def->ast, [&](const struct ast *node) {
            if (!node)
                return ski::ast_analysis::AstWalkAction::Continue;
            if (node->nodetype == 'Z')
                return ski::ast_analysis::AstWalkAction::SkipChildren;
            if (node->nodetype == 'R') {
                const struct fnret *ret = (const struct fnret *)node;
                if (ret->v &&
                    !ast_mentions_any_name(ret->v, cycle_names)) {
                    const TypeNode *type =
                        checker.infer(ret->v, preview);
                    if (type)
                        seed = seed ? join_types(seed, type) : type;
                }
            }
            return ski::ast_analysis::AstWalkAction::Continue;
        });
    return seed && seed->kind != TYPE_ANY ? seed : nullptr;
}

const TypeNode *compute_unannotated_function_summary(
    struct funcdef *def, const std::string &source,
    const std::string &package,
    const std::unordered_map<std::string, VarInfo> &outer_vars,
    const TypeNode *self_type = nullptr) {
    if (!def)
        return type_any();
    std::shared_ptr<function_code> code = get_function_code(def);
    Checker checker(source, package);
    checker.error_ = true;
    checker.precompute_ = true;
    Env env;
    env.vars = outer_vars;
    checker.check_funcdef(def, env, self_type);
    if (code && code->inferred_ret_type)
        return type_from_constraint(code->inferred_ret_type.get());
    return type_any();
}

struct pending_callable {
    const deferred_statement *item = nullptr;
    struct funcdef *def = nullptr;
    std::string name;
    std::string self_source;
    std::string self_name;
    bool is_method = false;
};

void collect_method_callables(
    const deferred_statement &item, struct struct_member *methods,
    const char *self_source, const char *self_name,
    std::vector<pending_callable> &out,
    std::unordered_set<const struct funcdef *> &seen) {
    for (struct struct_member *method = methods; method;
         method = method->next) {
        if (method->nodetype != 'm' || !method->func ||
            method->func->nodetype != 'Z')
            continue;
        struct funcdef *wrapper = (struct funcdef *)method->func;
        struct funcdef *source = wrapper->decorated_generator_source;
        if (source && !seen.contains(source)) {
            seen.insert(source);
            pending_callable hidden;
            hidden.item = &item;
            hidden.def = source;
            hidden.self_source = self_source ? self_source : "";
            hidden.self_name = self_name ? self_name : "";
            hidden.is_method = true;
            out.push_back(std::move(hidden));
        }
        if (wrapper->ret_type || seen.contains(wrapper))
            continue;
        seen.insert(wrapper);
        pending_callable callable;
        callable.item = &item;
        callable.def = wrapper;
        callable.name = method->name ? method->name : "";
        callable.self_source = self_source ? self_source : "";
        callable.self_name = self_name ? self_name : "";
        callable.is_method = true;
        out.push_back(std::move(callable));
    }
}

void collect_pending_callables(
    const deferred_statement &item, struct ast *node,
    std::vector<pending_callable> &out,
    std::unordered_set<const struct funcdef *> &seen) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        collect_pending_callables(item, node->l, out, seen);
        collect_pending_callables(item, node->r, out, seen);
        return;
    }
    if (node->nodetype == 'Z') {
        struct funcdef *def = (struct funcdef *)node;
        if (!def->name || !*def->name || def->ret_type ||
            !seen.insert(def).second)
            return;
        pending_callable callable;
        callable.item = &item;
        callable.def = def;
        callable.name = def->name;
        out.push_back(std::move(callable));
        return;
    }
    if (node->nodetype == 'H') {
        struct impl_node *impl = (struct impl_node *)node;
        collect_method_callables(item, impl->methods, impl->source,
                                 impl->type_name, out, seen);
        return;
    }
    if (node->nodetype == 'Y') {
        struct struct_node *structure = (struct struct_node *)node;
        collect_method_callables(item, structure->members,
                                 structure->source, structure->name, out,
                                 seen);
    }
}

void collect_callable_references(const struct ast *root,
                                 std::unordered_set<std::string> &names) {
    if (!root)
        return;
    ski::ast_analysis::walk_ast(
        root, [&](const struct ast *node) {
            if (!node)
                return ski::ast_analysis::AstWalkAction::Continue;
            switch (node->nodetype) {
                case 'N': {
                    const char *name = ((const struct symref *)node)->name;
                    if (name && *name)
                        names.insert(name);
                    break;
                }
                case 'j':
                    if (node->r && node->r->nodetype == 'V') {
                        const struct val *right =
                            (const struct val *)node->r;
                        const struct value_t *value = right->val;
                        if (value && value->type == T_string) {
                            const char *name =
                                ((const struct string_value_t *)value)
                                    ->value;
                            if (name && *name)
                                names.insert(name);
                        }
                    }
                    break;
                case 'Z': {
                    const struct funcdef *def =
                        (const struct funcdef *)node;
                    for (struct symlist *sl = def->sl; sl; sl = sl->next) {
                        collect_callable_references(
                            symlist_default_ast(sl), names);
                        collect_callable_references(
                            symlist_pattern_ast(sl), names);
                    }
                    break;
                }
                case 'J':
                case 'Y':
                case 'H':
                case 't':
                case '<':
                case '>':
                case 'K':
                    return ski::ast_analysis::AstWalkAction::SkipChildren;
                default:
                    break;
            }
            return ski::ast_analysis::AstWalkAction::Continue;
        });
}

bool decorated_function_lowering_target(
    const struct ast *node, std::string &name) {
    if (!node)
        return false;
    if (node->nodetype == 'L')
        return decorated_function_lowering_target(node->l, name) ||
               decorated_function_lowering_target(node->r, name);
    if (node->nodetype != '=' || !node->l || node->l->nodetype != 'N' ||
        !node->r || node->r->nodetype != 'N')
        return false;
    const char *target = ((const struct symref *)node->l)->name;
    const char *rhs = ((const struct symref *)node->r)->name;
    static const char hidden_prefix[] = "$dec$func$";
    if (!target || !*target || !rhs ||
        std::strncmp(rhs, hidden_prefix, sizeof(hidden_prefix) - 1) != 0)
        return false;
    name = target;
    return true;
}

SKI_THREAD_LOCAL statement_recheck_hook g_statement_recheck_hook = nullptr;

} // namespace

void set_statement_recheck_hook(statement_recheck_hook hook) {
    g_statement_recheck_hook = hook;
}

void enable_deferred_checks(const std::string &source_name) {
    g_deferred_source = source_name;
}

bool check_statement_deferred(struct ast *statement) {
    if (!statement || g_deferred_source.empty() ||
        g_deferred_source != diag_current_source_name())
        return false;
    g_deferred_statements.push_back({statement,
                                     diag_current_source_name(),
                                     diag_current_package_name()});
    return true;
}

void run_deferred_checks() {
    std::vector<deferred_statement> pending;
    pending.swap(g_deferred_statements);
    /* Annotated top-level bindings are registered before the ordered check,
     * so a statement that precedes the declaration can still see its type.
     * Unannotated bindings keep their initializer-dependent order. */
    for (const deferred_statement &item : pending) {
        if (!item.node || item.node->nodetype != 'D')
            continue;
        const struct symdef *def = (const struct symdef *)item.node;
        if (!def->name || !def->type)
            continue;
        const TypeNode *constraint = type_from_constraint(def->type);
        VarInfo info;
        info.type = constraint;
        info.constraint = constraint;
        info.fixed = true;
        g_persistent_bindings[item.source][def->name] = info;
    }
    /* Unannotated top-level bindings can still be pre-typed when their
     * initializer is inferable from declarations visible to the checker.  A
     * few passes let earlier statements see later literals and simple
     * expressions without changing the ordered diagnostic pass. */
    std::unordered_map<std::string, std::vector<const deferred_statement *>>
        pending_lets;
    for (const deferred_statement &item : pending) {
        if (!item.node || item.node->nodetype != 'D')
            continue;
        const struct symdef *def = (const struct symdef *)item.node;
        if (!def->name || def->type || !def->v)
            continue;
        pending_lets[item.source].push_back(&item);
    }
    for (auto &group : pending_lets) {
        auto &vars = g_persistent_bindings[group.first];
        Env shared;
        shared.vars = std::move(vars);
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            for (const deferred_statement *item : group.second) {
                const struct symdef *def =
                    (const struct symdef *)item->node;
                diag_source_guard guard;
                diag_set_source_name(item->source);
                diag_set_package_name(item->package);
                Checker checker(item->source, item->package);
                checker.error_ = true;
                Env isolated;
                Env *env = &shared;
                if (!inference_reads_env_only(def->v)) {
                    isolated.vars = shared.vars;
                    env = &isolated;
                }
                const TypeNode *type = checker.infer(def->v, *env);
                shared.narrowed_paths.clear();
                if (!type || type->kind == TYPE_ANY ||
                    type->kind == TYPE_INVALID)
                    continue;
                auto existing = shared.vars.find(def->name);
                if (existing != shared.vars.end() &&
                    existing->second.type == type)
                    continue;
                VarInfo info;
                info.type = type;
                info.fixed = false;
                info.implicit_any = false;
                shared.vars[def->name] = info;
                changed = true;
            }
            if (!changed)
                break;
        }
        vars = std::move(shared.vars);
    }
    /* Refine annotated top-level bindings from their initializer as well:
     * the annotation is a store constraint, while the visible type is the
     * inferred type of the value actually stored. */
    std::unordered_map<std::string, std::vector<const deferred_statement *>>
        pending_annotated_lets;
    for (const deferred_statement &item : pending) {
        if (!item.node || item.node->nodetype != 'D')
            continue;
        const struct symdef *def = (const struct symdef *)item.node;
        if (!def->name || !def->type || !def->v)
            continue;
        pending_annotated_lets[item.source].push_back(&item);
    }
    for (auto &group : pending_annotated_lets) {
        auto &vars = g_persistent_bindings[group.first];
        Env shared;
        shared.vars = std::move(vars);
        for (int pass = 0; pass < 4; ++pass) {
            bool changed = false;
            for (const deferred_statement *item : group.second) {
                const struct symdef *def =
                    (const struct symdef *)item->node;
                auto existing = shared.vars.find(def->name);
                if (existing == shared.vars.end() ||
                    !existing->second.constraint)
                    continue;
                const TypeNode *constraint =
                    existing->second.constraint;
                diag_source_guard guard;
                diag_set_source_name(item->source);
                diag_set_package_name(item->package);
                Checker checker(item->source, item->package);
                checker.error_ = true;
                Env isolated;
                Env *env = &shared;
                if (!inference_reads_env_only(def->v)) {
                    isolated.vars = shared.vars;
                    env = &isolated;
                }
                const TypeNode *rhs = checker.infer(def->v, *env);
                shared.narrowed_paths.clear();
                const TypeNode *stored =
                    constraint->kind == TYPE_ANY
                        ? type_any()
                        : store_result_type(rhs, constraint);
                if (!stored || stored->kind == TYPE_INVALID ||
                    stored == existing->second.type)
                    continue;
                existing->second.type = stored;
                changed = true;
            }
            if (!changed)
                break;
        }
        vars = std::move(shared.vars);
    }
    /* Precompute unannotated top-level function return summaries before the
     * ordered check: dependency-order DAG functions, and seed + iterate
     * mutually recursive components (bounded fixed point). */
    std::unordered_map<const deferred_statement *, std::size_t>
        pending_position;
    pending_position.reserve(pending.size());
    for (std::size_t i = 0; i < pending.size(); ++i)
        pending_position[&pending[i]] = i;
    std::unordered_map<std::string, std::vector<pending_callable>>
        pending_functions;
    std::unordered_set<std::string> pending_function_names;
    std::unordered_set<const struct funcdef *> seen_pending_callables;
    for (const deferred_statement &item : pending) {
        if (!item.node)
            continue;
        std::vector<pending_callable> callables;
        collect_pending_callables(item, item.node, callables,
                                  seen_pending_callables);
        for (pending_callable &callable : callables) {
            if (!callable.name.empty())
                pending_function_names.insert(callable.name);
            pending_functions[item.source].push_back(std::move(callable));
        }
    }
    /* Earliest statement that can observe each unannotated function name.
     * A function defined before every use can rely on its ordered check to
     * publish the return summary; only earlier uses need the eager pre-pass. */
    std::unordered_map<std::string, std::size_t> earliest_reference;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const deferred_statement &item = pending[i];
        if (!item.node)
            continue;
        std::unordered_set<std::string> referenced;
        collect_callable_references(item.node, referenced);
        for (const std::string &name : referenced) {
            if (pending_function_names.contains(name))
                earliest_reference.emplace(name, i);
        }
    }
    /* A decorated function only needs its lowered chain published before the
     * ordered pass when an earlier statement can observe the binding.  Only
     * those forward-referenced chains force their decorator helpers through
     * eager summary precomputation. */
    std::vector<const deferred_statement *> forward_decorated;
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const deferred_statement &item = pending[i];
        std::string decorated_name;
        if (!item.node ||
            !decorated_function_lowering_target(item.node, decorated_name))
            continue;
        auto reference = earliest_reference.find(decorated_name);
        if (reference == earliest_reference.end() || reference->second >= i)
            continue;
        forward_decorated.push_back(&item);
        std::unordered_set<std::string> referenced;
        collect_callable_references(item.node, referenced);
        for (const std::string &name : referenced) {
            if (pending_function_names.contains(name) &&
                name != decorated_name)
                earliest_reference[name] = 0;
        }
    }
    std::unordered_set<const deferred_statement *> forward_decorated_set(
        forward_decorated.begin(), forward_decorated.end());
    struct function_entry {
        const deferred_statement *item = nullptr;
        struct funcdef *def = nullptr;
        std::size_t position = 0;
        std::string name;
        std::string self_source;
        std::string self_name;
        bool is_method = false;
        const TypeNode *self_type = nullptr;
        bool force_precompute = false;
        std::vector<int> deps;
    };
    for (auto &group : pending_functions) {
        std::vector<function_entry> entries;
        std::unordered_map<std::string, std::vector<int>> indices_by_name;
        std::unordered_map<const struct funcdef *, int> index_by_def;
        for (const pending_callable &callable : group.second) {
            function_entry entry;
            entry.item = callable.item;
            entry.def = callable.def;
            entry.position = pending_position[callable.item];
            entry.name = callable.name;
            entry.self_source = callable.self_source;
            entry.self_name = callable.self_name;
            entry.is_method = callable.is_method;
            if (!callable.self_source.empty() &&
                !callable.self_name.empty())
                entry.self_type = type_named(callable.self_source.c_str(),
                                             callable.self_name.c_str());
            entry.force_precompute =
                callable.is_method || entry.def->exported ||
                entry.def->is_method ||
                entry.def->decorated_generator_source ||
                entry.def->method_self_type ||
                entry.def->suppress_inout_capture ||
                entry.def->generic_params != nullptr;
            const int entry_index = static_cast<int>(entries.size());
            if (!entry.name.empty())
                indices_by_name[entry.name].push_back(entry_index);
            index_by_def[entry.def] = entry_index;
            entries.push_back(std::move(entry));
            if (std::shared_ptr<function_code> code =
                    get_function_code(callable.def))
                code->inferred_ret_type.reset();
        }
        for (std::size_t i = 0; i < entries.size(); ++i) {
            std::unordered_set<std::string> referenced;
            collect_callable_references((const struct ast *)entries[i].def,
                                        referenced);
            auto add_dep = [&](int target) {
                if (target < 0 ||
                    std::find(entries[i].deps.begin(),
                              entries[i].deps.end(),
                              target) != entries[i].deps.end())
                    return;
                entries[i].deps.push_back(target);
            };
            for (const std::string &name : referenced) {
                auto found = indices_by_name.find(name);
                if (found == indices_by_name.end())
                    continue;
                for (int target : found->second)
                    add_dep(target);
            }
            if (entries[i].def->decorated_generator_source) {
                auto source = index_by_def.find(
                    entries[i].def->decorated_generator_source);
                if (source != index_by_def.end())
                    add_dep(source->second);
            }
        }
        const int count = static_cast<int>(entries.size());
        std::vector<int> index(count, -1), low(count, 0), stack;
        std::vector<char> on_stack(count, 0);
        std::vector<std::vector<int>> components;
        int next_index = 0;
        std::function<void(int)> visit = [&](int node) {
            index[node] = low[node] = next_index++;
            stack.push_back(node);
            on_stack[node] = 1;
            for (int to : entries[node].deps) {
                if (index[to] < 0) {
                    visit(to);
                    low[node] = std::min(low[node], low[to]);
                } else if (on_stack[to]) {
                    low[node] = std::min(low[node], index[to]);
                }
            }
            if (low[node] == index[node]) {
                std::vector<int> component;
                while (true) {
                    int top = stack.back();
                    stack.pop_back();
                    on_stack[top] = 0;
                    component.push_back(top);
                    if (top == node)
                        break;
                }
                components.push_back(std::move(component));
            }
        };
        for (int i = 0; i < count; ++i)
            if (index[i] < 0)
                visit(i);
        const auto &vars = g_persistent_bindings[group.first];
        auto compute = [&](int member) {
            const deferred_statement &item = *entries[member].item;
            diag_source_guard guard;
            diag_set_source_name(item.source);
            diag_set_package_name(item.package);
            const TypeNode *summary =
                compute_unannotated_function_summary(
                    entries[member].def, item.source, item.package, vars,
                    entries[member].self_type);
            if (entries[member].is_method &&
                !entries[member].name.empty() &&
                !entries[member].self_name.empty()) {
                if (std::shared_ptr<function_code> code =
                        get_function_code(entries[member].def))
                    register_deferred_method(
                        entries[member].self_source.c_str(),
                        item.package.c_str(),
                        entries[member].self_name.c_str(),
                        entries[member].name.c_str(), code);
            }
            return summary;
        };
        for (const std::vector<int> &component : components) {
            bool cyclic = component.size() > 1;
            if (!cyclic) {
                int only = component.front();
                cyclic = std::find(entries[only].deps.begin(),
                                   entries[only].deps.end(),
                                   only) != entries[only].deps.end();
            }
            bool needs_precompute = cyclic;
            if (!needs_precompute) {
                int only = component.front();
                if (entries[only].force_precompute) {
                    needs_precompute = true;
                } else {
                    auto ref = earliest_reference.find(entries[only].name);
                    needs_precompute =
                        ref != earliest_reference.end() &&
                        ref->second <= entries[only].position;
                }
            }
            if (!needs_precompute)
                continue;
            if (!cyclic) {
                compute(component.front());
                continue;
            }
            std::unordered_set<int> component_members(component.begin(),
                                                       component.end());
            std::vector<std::vector<int>> component_deps(count);
            for (int member : component) {
                for (int dep : entries[member].deps)
                    if (component_members.contains(dep))
                        component_deps[member].push_back(dep);
            }
            std::unordered_set<std::string> cycle_names;
            for (int member : component)
                cycle_names.insert(entries[member].name);
            for (int member : component) {
                const deferred_statement &item = *entries[member].item;
                diag_source_guard guard;
                diag_set_source_name(item.source);
                diag_set_package_name(item.package);
                const TypeNode *seed = infer_unannotated_function_summary(
                    entries[member].def, cycle_names, item.source,
                    item.package, vars, entries[member].self_type);
                if (std::shared_ptr<function_code> code =
                        get_function_code(entries[member].def))
                    code->inferred_ret_type = inferred_constraint_for(seed);
            }
            std::vector<char> computed(count, 0);
            std::vector<std::vector<const TypeNode *>> last_inputs(count);
            std::vector<std::shared_ptr<const struct type_constraint>>
                last_outputs(count);
            for (int pass = 0; pass < 6; ++pass) {
                std::unordered_map<
                    int, std::shared_ptr<const struct type_constraint>>
                    old_summaries;
                std::unordered_map<
                    int, std::shared_ptr<const struct type_constraint>>
                    new_summaries;
                for (int member : component) {
                    std::shared_ptr<function_code> code =
                        get_function_code(entries[member].def);
                    old_summaries[member] =
                        code ? code->inferred_ret_type : nullptr;
                }
                for (int member : component) {
                    std::vector<const TypeNode *> inputs;
                    inputs.reserve(component_deps[member].size());
                    for (int dep : component_deps[member]) {
                        const auto &summary = old_summaries[dep];
                        inputs.push_back(
                            summary ? type_from_constraint(summary.get())
                                    : nullptr);
                    }
                    if (computed[member] &&
                        inputs == last_inputs[member]) {
                        new_summaries[member] = last_outputs[member];
                        continue;
                    }
                    for (int other : component) {
                        if (std::shared_ptr<function_code> code =
                                get_function_code(entries[other].def))
                            code->inferred_ret_type = old_summaries[other];
                    }
                    compute(member);
                    std::shared_ptr<function_code> code =
                        get_function_code(entries[member].def);
                    new_summaries[member] =
                        code ? code->inferred_ret_type : nullptr;
                    last_inputs[member] = std::move(inputs);
                    last_outputs[member] = new_summaries[member];
                    computed[member] = 1;
                }
                bool changed = false;
                for (int member : component) {
                    const TypeNode *old_type =
                        old_summaries[member]
                            ? type_from_constraint(
                                  old_summaries[member].get())
                            : nullptr;
                    const TypeNode *new_type =
                        new_summaries[member]
                            ? type_from_constraint(
                                  new_summaries[member].get())
                            : nullptr;
                    if (old_type != new_type)
                        changed = true;
                }
                for (int member : component) {
                    if (std::shared_ptr<function_code> code =
                            get_function_code(entries[member].def))
                        code->inferred_ret_type = new_summaries[member];
                }
                if (!changed)
                    break;
            }
        }
    }
    /* Publish decorated top-level function bindings before the ordered pass
     * so callers that precede the declaration see the wrapper's inferred
     * signature.  The lowering stores the decorator result in a hidden
     * binding and assigns it back to the original function name. */
    for (const deferred_statement &item : pending) {
        if (!forward_decorated_set.contains(&item))
            continue;
        std::string decorated_name;
        if (!decorated_function_lowering_target(item.node, decorated_name))
            continue;
        auto &vars = g_persistent_bindings[item.source];
        Env env;
        env.vars = vars;
        diag_source_guard guard;
        diag_set_source_name(item.source);
        diag_set_package_name(item.package);
        Checker checker(item.source, item.package);
        checker.error_ = true;
        checker.precompute_ = true;
        checker.check_stmt(item.node, env);
        auto binding = env.vars.find(decorated_name);
        if (binding != env.vars.end() && binding->second.type &&
            binding->second.type->kind != TYPE_ANY)
            vars[decorated_name] = std::move(binding->second);
    }
    for (deferred_statement &item : pending) {
        diag_source_guard guard;
        diag_set_source_name(item.source);
        diag_set_package_name(item.package);
        check_ordered_statement(item.node);
        if (g_statement_recheck_hook && item.node)
            g_statement_recheck_hook(item.node);
    }
    {
        std::vector<detail::suspend_unit> units;
        units.reserve(pending.size());
        for (const deferred_statement &item : pending) {
            if (item.node)
                units.push_back({item.node, item.source, item.package});
        }
        detail::check_suspension_safety(units);
    }
    for (deferred_statement &item : pending)
        treefree(item.node);
    g_deferred_source.clear();
}

} // namespace typecheck
} // namespace ski
