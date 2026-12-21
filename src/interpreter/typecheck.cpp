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

thread_local std::string g_deferred_source;
thread_local std::vector<deferred_statement> g_deferred_statements;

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
    const std::unordered_map<std::string, VarInfo> &outer_vars) {
    if (!def || !def->ast)
        return nullptr;
    Checker checker(source, package);
    checker.error_ = true;
    Env preview;
    preview.flow_boundary = true;
    preview.vars = outer_vars;
    for (struct symlist *item = def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        const TypeNode *type = type_from_constraint(item->type);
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
    const std::unordered_map<std::string, VarInfo> &outer_vars) {
    if (!def)
        return type_any();
    std::shared_ptr<function_code> code = get_function_code(def);
    Checker checker(source, package);
    checker.error_ = true;
    checker.precompute_ = true;
    Env env;
    env.vars = outer_vars;
    checker.check_funcdef(def, env);
    if (code && code->inferred_ret_type)
        return type_from_constraint(code->inferred_ret_type.get());
    return type_any();
}

} // namespace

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
    std::unordered_map<std::string, std::vector<const deferred_statement *>>
        pending_functions;
    std::unordered_set<std::string> pending_function_names;
    for (const deferred_statement &item : pending) {
        if (!item.node || item.node->nodetype != 'Z')
            continue;
        const struct funcdef *def = (const struct funcdef *)item.node;
        if (!def->name || !*def->name || def->ret_type)
            continue;
        pending_functions[item.source].push_back(&item);
        pending_function_names.insert(def->name);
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
        ski::ast_analysis::collect_referenced_names(item.node, referenced);
        for (const std::string &name : referenced) {
            if (pending_function_names.contains(name))
                earliest_reference.emplace(name, i);
        }
    }
    struct function_entry {
        const deferred_statement *item = nullptr;
        struct funcdef *def = nullptr;
        std::size_t position = 0;
        std::string name;
        bool force_precompute = false;
        std::vector<int> deps;
    };
    for (auto &group : pending_functions) {
        std::vector<function_entry> entries;
        std::unordered_map<std::string, int> index_by_name;
        for (const deferred_statement *item : group.second) {
            function_entry entry;
            entry.item = item;
            entry.def = (struct funcdef *)item->node;
            entry.position = pending_position[item];
            entry.name = entry.def->name ? entry.def->name : "";
            entry.force_precompute =
                entry.def->exported || entry.def->is_method ||
                entry.def->decorated_generator_source ||
                entry.def->method_self_type ||
                entry.def->suppress_inout_capture ||
                entry.def->generic_params != nullptr;
            index_by_name[entry.name] = static_cast<int>(entries.size());
            entries.push_back(std::move(entry));
            if (std::shared_ptr<function_code> code =
                    get_function_code((struct funcdef *)item->node))
                code->inferred_ret_type.reset();
        }
        for (std::size_t i = 0; i < entries.size(); ++i) {
            std::unordered_set<std::string> referenced;
            ski::ast_analysis::collect_referenced_names(
                (const struct ast *)entries[i].def, referenced);
            for (const std::string &name : referenced) {
                auto found = index_by_name.find(name);
                if (found == index_by_name.end())
                    continue;
                if (std::find(entries[i].deps.begin(),
                              entries[i].deps.end(),
                              found->second) == entries[i].deps.end())
                    entries[i].deps.push_back(found->second);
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
            return compute_unannotated_function_summary(
                entries[member].def, item.source, item.package, vars);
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
                    item.package, vars);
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
    for (deferred_statement &item : pending) {
        diag_source_guard guard;
        diag_set_source_name(item.source);
        diag_set_package_name(item.package);
        check_ordered_statement(item.node);
        treefree(item.node);
    }
    g_deferred_source.clear();
}

} // namespace typecheck
} // namespace ski
