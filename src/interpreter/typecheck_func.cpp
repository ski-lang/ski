#include "typecheck_checker.h"

#include "ast_analysis.h"
#include "compiler_analysis.h"
#include "typecheck_param_infer.h"

#include <cstdio>
#include <cstring>

namespace ski {
namespace typecheck {
namespace detail {

namespace {

bool is_protocol_constraint(const TypeNode *type) {
    if (!type)
        return false;
    if (type->kind == TYPE_UNION) {
        /* A union stays useful when at least one member is a protocol;
         * the other members remain as alternative accepted types. */
        for (const TypeNode *member : type->args) {
            if (is_protocol_constraint(member))
                return true;
        }
        return false;
    }
    if (type->kind == TYPE_INTERSECTION) {
        if (type->args.empty())
            return false;
        for (const TypeNode *member : type->args) {
            if (!is_protocol_constraint(member))
                return false;
        }
        return true;
    }
    if (type->kind != TYPE_NAMED)
        return false;
    structtype_lookup_result lookup;
    return lookup_named_type(type, lookup) && lookup.protocol;
}

/* Replace open `any` slots in a scanned protocol constraint with fresh
 * generic variables (for example Indexable[K, V]). */
const TypeNode *generalize_open_vars(const TypeNode *type,
                                     const std::string &prefix,
                                     unsigned &slot) {
    if (!type)
        return type_any();
    if (type->kind == TYPE_ANY) {
        std::string name = prefix;
        name += std::to_string(slot++);
        return type_variable(name.c_str());
    }
    if (type->args.empty() && !type->rest)
        return type;
    std::vector<const TypeNode *> args;
    args.reserve(type->args.size());
    bool changed = false;
    for (const TypeNode *arg : type->args) {
        const TypeNode *next = generalize_open_vars(arg, prefix, slot);
        args.push_back(next);
        if (next != arg)
            changed = true;
    }
    const TypeNode *rest =
        type->rest ? generalize_open_vars(type->rest, prefix, slot)
                   : nullptr;
    if (rest != type->rest)
        changed = true;
    if (!changed)
        return type;
    return type_rebuild(type, args, rest);
}

/* Remember which source parameter owns each auxiliary variable so a
 * conflict discovered while checking the body can name it. */
void record_constraint_owner(const TypeNode *type,
                             const std::string &parameter) {
    if (!type)
        return;
    if (type->kind == TYPE_VAR) {
        if (!type->name.empty())
            g_implicit_constraint_owners[type->name] = parameter;
        return;
    }
    for (const TypeNode *arg : type->args)
        record_constraint_owner(arg, parameter);
    if (type->rest)
        record_constraint_owner(type->rest, parameter);
}

} // namespace

namespace {

/* Scopes the generic constraints visible while checking a function body.
 * Type variables resolve member access through the innermost scope. */
/* Names bound exactly once from a yield result and never written.  Extra
 * declarations (shadowing lets, loop bindings, nested parameters, pattern
 * bindings) disqualify a name, keeping the send-type refinement sound. */
void collect_stable_yield_vars(const struct ast *root,
                               std::unordered_set<std::string> &out) {
    std::unordered_map<std::string, int> declarations;
    std::unordered_map<std::string, int> writes;
    std::unordered_set<std::string> from_yield;
    ski::ast_analysis::walk_ast(
        root, [&](const struct ast *node) {
            if (!node)
                return ski::ast_analysis::AstWalkAction::Continue;
            switch (node->nodetype) {
                case 'D': {
                    const struct symdef *def = (const struct symdef *)node;
                    const char *name = def->name;
                    if (name && *name) {
                        ++declarations[name];
                        if (def->v && def->v->nodetype == 'w')
                            from_yield.insert(name);
                    }
                    break;
                }
                case 'F': {
                    const struct forinloop *loop =
                        (const struct forinloop *)node;
                    if (loop->name && *loop->name)
                        ++declarations[loop->name];
                    if (loop->value_name && *loop->value_name)
                        ++declarations[loop->value_name];
                    break;
                }
                case 'Z': {
                    const struct funcdef *fn = (const struct funcdef *)node;
                    for (struct symlist *item = fn->sl; item;
                         item = item->next) {
                        if (item->sym && item->sym->name)
                            ++declarations[item->sym->name];
                    }
                    break;
                }
                case NODE_PATTERN_BINDING:
                case NODE_PATTERN_REST: {
                    const struct pattern_node *pattern =
                        (const struct pattern_node *)node;
                    if (pattern->name && *pattern->name)
                        ++declarations[pattern->name];
                    break;
                }
                case '=': {
                    const struct ast *target =
                        ((const struct symasgn *)node)->target;
                    if (target && target->nodetype == 'N') {
                        const char *name =
                            ((const struct symref *)target)->name;
                        if (name && *name)
                            ++writes[name];
                    }
                    break;
                }
                case 'a': {
                    const struct ast *target =
                        ((const struct compound_asgn *)node)->target;
                    if (target && target->nodetype == 'N') {
                        const char *name =
                            ((const struct symref *)target)->name;
                        if (name && *name)
                            ++writes[name];
                    }
                    break;
                }
                case 'U': {
                    const struct ast *target =
                        ((const struct incdec_node *)node)->target;
                    if (target && target->nodetype == 'N') {
                        const char *name =
                            ((const struct symref *)target)->name;
                        if (name && *name)
                            ++writes[name];
                    }
                    break;
                }
                default:
                    break;
            }
            return ski::ast_analysis::AstWalkAction::Continue;
        });
    for (const std::string &name : from_yield) {
        if (declarations[name] == 1 && writes[name] == 0)
            out.insert(name);
    }
}

struct GenericVarScopeGuard {
    std::vector<std::unordered_map<std::string, GenericConstraintMeta>>
        &scopes;
    bool pushed = false;
    GenericVarScopeGuard(
        std::vector<std::unordered_map<std::string, GenericConstraintMeta>>
            &target,
        std::unordered_map<std::string, GenericConstraintMeta> vars)
        : scopes(target) {
        if (!vars.empty()) {
            scopes.push_back(std::move(vars));
            pushed = true;
        }
    }
    ~GenericVarScopeGuard() {
        if (pushed)
            scopes.pop_back();
    }
};

} // namespace


bool Checker::check_funcdef(struct funcdef *def, Env &env, const TypeNode *self_type, const TypeNode *expected){
    if (!def)
        return true;
    if (def->name && *def->name)
        g_function_defs[def->name] = def;
    /* Strict mode nudges exported API boundaries toward annotated
     * signatures.  Local helpers, imported packages and anonymous functions
     * are exempt so strict stays usable. */
    if (mode() == Mode::Strict && def->name && def->exported &&
        def->source && source == def->source) {
        for (struct symlist *item = def->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (std::strcmp(name, "self") == 0 || item->type)
                continue;
            char message[256];
            std::snprintf(message, sizeof(message),
                          "parameter %s of %s has no type annotation",
                          name, def->name);
            report_warning(def->line, def->column, message);
        }
        if (!def->ret_type && std::strcmp(def->name, "new") != 0) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "function %s has no return type annotation",
                          def->name);
            report_warning(def->line, def->column, message);
        }
    }
    annotate_decorated_generator(def);
    std::shared_ptr<function_code> code = get_function_code(def);
    const bool expected_signature =
        expected && type_is_function_signature(expected);
    /* Context is authoritative when present; otherwise run the constraint
     * scan before the body check.  Unannotated parameters without defaults
     * become implicit generic type variables, either unconstrained or under
     * the protocol constraint discovered from their uses. */
    std::unordered_map<std::string, const TypeNode *> scanned_constraints;
    ski::typecheck::param_infer::protocol_oracle oracle;
    oracle.find = [](const char *source, const char *name) {
        const TypeNode *type = type_named_generic(
            source, name, {type_any(), type_any()});
        structtype_lookup_result lookup;
        return lookup_named_type(type, lookup) ? lookup.protocol
                                              : nullptr;
    };
    oracle.find_by_method = [](const char *method) {
        return structtype_find_protocol_by_method(method);
    };
    bool reused_param_scan = false;
    if (!expected_signature && code && code->inferred_param_cache_valid &&
        code->inferred_param_cache_epoch == structtype_registry_epoch()) {
        std::size_t index = 0;
        for (struct symlist *item = def->sl; item;
             item = item->next, ++index) {
            if (item->variadic)
                continue;
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (!name || !*name || index >= code->inferred_param_types.size() ||
                !code->inferred_param_types[index])
                continue;
            scanned_constraints.emplace(
                name, static_cast<const TypeNode *>(
                          code->inferred_param_types[index]));
        }
        reused_param_scan = true;
    }
    if (!expected_signature && !reused_param_scan) {
        auto inferred =
            ski::typecheck::param_infer::infer_parameters(def, oracle);
        for (const auto &entry : inferred)
            scanned_constraints.emplace(entry.first, entry.second.type);
        unsigned implicit_slot = 0;
        std::string implicit_prefix;
        auto implicit_name = [&]() {
            if (implicit_prefix.empty()) {
                implicit_prefix = "__implicit_";
                implicit_prefix +=
                    std::to_string(implicit_function_id(code.get()));
                implicit_prefix += '_';
            }
            std::string name = implicit_prefix;
            name += std::to_string(implicit_slot++);
            return name;
        };
        for (struct symlist *item = def->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (!name || !*name || item->type || item->variadic ||
                std::strcmp(name, "self") == 0 ||
                symlist_default_ast(item) || symlist_pattern_ast(item))
                continue;
            auto scanned = scanned_constraints.find(name);
            if (scanned != scanned_constraints.end()) {
                if (!is_protocol_constraint(scanned->second))
                    continue;
                const std::string outer_name = implicit_name();
                const TypeNode *outer =
                    type_variable(outer_name.c_str());
                GenericConstraintMeta meta;
                meta.kind = GENERIC_CONSTRAINT_SINGLE;
                meta.type =
                    generalize_open_vars(scanned->second, implicit_prefix,
                                         implicit_slot);
                record_constraint_owner(meta.type, name);
                auto mark_implicit = [](auto &self,
                                        GenericConstraintMeta &item) -> void {
                    item.implicit = true;
                    for (GenericConstraintMeta &child : item.children)
                        self(self, child);
                };
                mark_implicit(mark_implicit, meta);
                g_implicit_generic_constraints[outer->name] = meta;
                scanned_constraints[name] = outer;
            } else {
                const std::string outer_name = implicit_name();
                const TypeNode *outer =
                    type_variable(outer_name.c_str());
                scanned_constraints[name] = outer;
            }
        }
    }
    FunctionSig sig;
    if (def->sl)
        sig = signature_from_symlist(def->sl);
    {
        const char *nm = (def->name && *def->name) ? def->name : "<lambda>";
        std::size_t pi = 0;
        for (struct symlist *sl = def->sl; sl; sl = sl->next) {
            if (sl->variadic) continue;
            if (pi < sig.params.size() && !sl->type && sig.params[pi]->kind == TYPE_ANY) {
                std::string v = std::string("__implicit_") + nm + "_" + std::to_string(pi);
                sig.params[pi] = ski::typecheck::type_variable(v.c_str());
            }
            ++pi;
        }
    }
    if (!scanned_constraints.empty()) {
        std::size_t param_index = 0;
        for (struct symlist *item = def->sl; item; item = item->next) {
            if (item->variadic)
                continue;
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (!item->type) {
                auto planned = scanned_constraints.find(name ? name : "");
                if (planned != scanned_constraints.end() &&
                    param_index < sig.params.size())
                    sig.params[param_index] = planned->second;
            }
            ++param_index;
        }
    }
    sig.result = def->ret_type ? type_from_constraint(def->ret_type)
                               : type_any();
    sig.is_generator = def->is_generator;
    /* Ensure a decorated generator forwarder created its code before the
     * forwarder annotation was inferred gets that annotation on the shared
     * code object used by method lookup. */
    if (code && def->ret_type && !code->ret_type)
        code->ret_type =
            std::make_shared<const struct type_constraint>(*def->ret_type);
    /* Reuse a precomputed inferred return summary (function-level dependency
     * ordering / mutual-recursion iteration in deferred mode).  Also makes a
     * seeded self-recursive function see its own return type in its body. */
    if (!def->ret_type && !def->is_generator && def->name && *def->name) {
        if (code && code->inferred_ret_type)
            sig.result =
                type_from_constraint(code->inferred_ret_type.get());
    }
    if (!def->ret_type && def->is_generator && def->name && *def->name &&
        code && code->inferred_ret_type) {
        const TypeNode *full =
            type_from_constraint(code->inferred_ret_type.get());
        if (full && full->kind == TYPE_GENERATOR) {
            const TypeNode *element = type_element(full, 0);
            const TypeNode *send = type_element(full, 1);
            if (element)
                sig.result = element;
            if (send)
                sig.generator_send = send;
        }
    }
    if (def->name) {
        functions[def->name] = sig;
        function_codes[def->name] = code.get();
        if (def->generic_params) {
            GenericFunctionMeta meta;
            meta.name = def->name;
            if (!collect_generic_param_meta(
                    def->generic_params, meta.params,
                    meta.constraints, meta.defaults, def->line,
                    def->column))
                return false;
            if (!meta.params.empty()) {
                generic_functions[def->name] = meta;
                g_generic_function_params[def->name] = meta;
            }
        }
    }

    if (def->ret_type &&
        !check_type_contracts(type_from_constraint(def->ret_type),
                              def->line, def->column))
        return false;

    /* An unannotated parameter can take its type from its default value. */
    std::unordered_map<std::string, const TypeNode *> default_param_types;
    for (struct symlist *item = def->sl; item; item = item->next) {
        if (item->type &&
            !check_type_contracts(type_from_constraint(item->type),
                                  def->line, def->column))
            return false;
        struct ast *default_value = symlist_default_ast(item);
        if (!default_value)
            continue;
        const TypeNode *expected =
            type_from_constraint(item->type);
        if (item->variadic)
            expected = type_container(TYPE_LIST, {expected});
        if (!item->type) {
            const TypeNode *inferred = infer(default_value, env);
            /* null / any defaults are the usual "optional" idiom and say
             * nothing about the parameter; keep those dynamic. */
            if (inferred && inferred->kind != TYPE_ANY &&
                inferred->kind != TYPE_NULL &&
                inferred->kind != TYPE_VOID &&
                inferred->kind != TYPE_INVALID) {
                const char *name = item->sym && item->sym->name
                                       ? item->sym->name
                                       : "";
                default_param_types[name] = inferred;
            }
            continue;
        }
        if (!check_expr(default_value, expected, env, false,
                        needs_static_check(expected)))
            return false;
    }

    const TypeNode *effective_self = self_type;
    if (!effective_self && def->method_self_type)
        effective_self =
            type_from_constraint(def->method_self_type);
    Env local;
    local.parent = &env;
    local.flow_boundary = true;
    std::size_t param_index = 0;
    for (struct symlist *item = def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        const TypeNode *type = type_from_constraint(item->type);
        if (item->variadic)
            type = type_container(TYPE_LIST, {type});
        const bool annotated = item->type != NULL;
        bool fixed = annotated;
        if (effective_self && std::string(name) == "self") {
            type = annotated && item->type->kind == TYPE_REF
                       ? type_container(TYPE_REF, {effective_self})
                       : effective_self;
            fixed = true;
        }
        struct ast *pattern = symlist_pattern_ast(item);
        if (pattern && !annotated) {
            if (const TypeNode *implied =
                    tuple_pattern_param_type(item))
                type = implied;
        } else if (!annotated && !item->variadic &&
                   expected_signature &&
                   param_index <
                       static_cast<std::size_t>(
                           type_function_param_count(expected))) {
            /* Context propagation: an unannotated parameter takes the
             * expected signature's parameter type. */
            const TypeNode *hint = type_function_param(expected,
                                                       param_index);
            if (hint && hint->kind != TYPE_ANY) {
                type = hint;
                fixed = true;
            }
        } else if (!annotated && !item->variadic) {
            auto scanned = scanned_constraints.find(name);
            if (scanned != scanned_constraints.end()) {
                type = scanned->second;
                /* An implicit generic parameter stays assignable: a later
                 * store replaces its local type with the stored value's
                 * declared type, as for any other mutable binding. */
            } else {
                auto from_default = default_param_types.find(name);
                if (from_default != default_param_types.end())
                    type = from_default->second;
            }
        }
        if (!item->variadic)
            ++param_index;
        invalidate_root_facts(local, name);
        local.define(name, type, fixed);
        if (annotated) {
            local.vars[name].implicit_any = false;
            if (!pattern && type && type_is_exact_closed(type))
                local.vars[name].exact_declared_type = type;
        }
        if (item == def->sl && std::string(name) == "self") {
            bool enum_self = false;
            if (self_type) {
                structtype_lookup_result lookup;
                if (lookup_named_type(self_type, lookup) &&
                    lookup.enumeration)
                    enum_self = true;
            }
            if (VarInfo *info = local.lookup("self"))
                info->readonly = !item->inout_receiver && !enum_self;
        }
        if (pattern)
            bind_pattern_types(pattern, type, local, fixed,
                               !annotated);
    }

    if (code && !reused_param_scan) {
        std::size_t count = 0;
        for (struct symlist *item = def->sl; item; item = item->next)
            ++count;
        code->inferred_param_types.assign(count, nullptr);
        std::size_t index = 0;
        for (struct symlist *item = def->sl; item;
             item = item->next, ++index) {
            if (item->variadic)
                continue;
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            auto planned = scanned_constraints.find(name ? name : "");
            if (planned == scanned_constraints.end() || !planned->second)
                continue;
            code->inferred_param_types[index] = planned->second;
        }
        code->inferred_param_cache_valid = !expected_signature;
        code->inferred_param_cache_epoch = structtype_registry_epoch();
    }

    /*
     * A decorated generator method forwarder returns whatever the
     * decorator chain produced.  Its signature is the original
     * generator[T, S], but the forwarding call itself is dynamically
     * typed, so do not type-check the return expression against it.
     */
    const TypeNode *return_expected =
        (!def->decorated_generator_source && def->ret_type)
            ? type_from_constraint(def->ret_type)
            : NULL;
    bool is_generator = def->is_generator != 0;
    /* Context propagation for the result: an unannotated lambda returning
     * into a known function type is checked against that result type.  The
     * actual signature is still computed separately for the final compare. */
    if (!return_expected && !is_generator && expected_signature) {
        const TypeNode *hint = type_function_result(expected);
        if (hint && hint->kind != TYPE_ANY)
            return_expected = hint;
    }
    const TypeNode *declared_generator = NULL;
    if (is_generator && return_expected &&
        return_expected->kind == TYPE_GENERATOR) {
        declared_generator = return_expected;
        return_expected = NULL;
    }
    const TypeNode *declared_yield =
        declared_generator ? type_element(declared_generator, 0)
                           : NULL;
    const TypeNode *declared_send =
        declared_generator ? type_element(declared_generator, 1)
                           : NULL;
    return_types.push_back(return_expected);
    return_type_declared.push_back(return_expected && def->ret_type);
    FunctionSig *sig_entry = NULL;
    if (def->name) {
        auto it = functions.find(def->name);
        if (it != functions.end())
            sig_entry = &it->second;
    }
    std::unordered_set<std::string> stable_yield_vars;
    if (is_generator) {
        yield_types.emplace_back();
        generator_send_types.push_back(declared_send
                                           ? declared_send
                                           : type_any());
        generator_yield_expected.push_back(declared_yield
                                               ? declared_yield
                                               : NULL);
        collect_stable_yield_vars(def->ast, stable_yield_vars);
        generator_yield_vars.push_back(stable_yield_vars);
    }
    std::unordered_map<std::string, GenericConstraintMeta> generic_vars;
    if (def->generic_params && def->name) {
        auto local_meta = generic_functions.find(def->name);
        if (local_meta != generic_functions.end()) {
            for (std::size_t i = 0; i < local_meta->second.params.size();
                 ++i) {
                if (i < local_meta->second.constraints.size())
                    generic_vars[local_meta->second.params[i]] =
                        local_meta->second.constraints[i];
            }
        }
    }
    if (self_type && self_type->kind == TYPE_NAMED) {
        const std::string key = static_type_key(
            self_type->source.c_str(), self_type->name.c_str());
        auto meta = g_generic_type_meta.find(key);
        if (meta != g_generic_type_meta.end()) {
            for (std::size_t i = 0; i < meta->second.params.size(); ++i) {
                if (i < meta->second.constraints.size())
                    generic_vars[meta->second.params[i]] =
                        meta->second.constraints[i];
            }
        }
    }
    /* `ref T` / `weak T` requires T itself to be a value type: a constraint
     * that admits handles would make the parameter a nested handle. */
    for (struct symlist *item = def->sl; item; item = item->next) {
        if (!item->type || !item->sym || !item->sym->name)
            continue;
        if (item->type->kind != TYPE_REF && item->type->kind != TYPE_WEAK)
            continue;
        const TypeNode *element =
            type_element(type_from_constraint(item->type), 0);
        if (!element || element->kind != TYPE_VAR)
            continue;
        auto found = generic_vars.find(element->name);
        if (found == generic_vars.end())
            continue;
        if (!generic_constraint_admits_ref(found->second))
            continue;
        char message[512];
        std::snprintf(message, sizeof(message),
                      "%s %s requires %s to be a value type, but its "
                      "constraint admits ref types",
                      item->type->kind == TYPE_REF ? "ref" : "weak",
                      element->name.c_str(), element->name.c_str());
        report_error(def->line, def->column, message);
    }
    GenericVarScopeGuard generic_scope(generic_var_scopes,
                                       std::move(generic_vars));
    const bool infer_return = !def->ret_type && !is_generator;
    if (infer_return)
        inferred_return_types.emplace_back();
    implicit_constraint_bindings.emplace_back();
    function_def_locations.emplace_back(def->line, def->column);
    const function_code *saved_active_function_code = active_function_code;
    active_function_code = code ? code.get() : nullptr;
    bool ok = check_stmt(def->ast, local);
    active_function_code = saved_active_function_code;
    /* Fold the constraints discovered in the body back into the registered
     * implicit generic constraint, so a call whose argument contradicts the
     * inferred requirement is rejected at the call site. */
    if (!implicit_constraint_bindings.empty() &&
        !implicit_constraint_bindings.back().bindings.empty()) {
        auto refine = [&](auto &self, GenericConstraintMeta &meta) -> void {
            meta.type =
                substitute_implicit_constraints(meta.type, true);
            for (GenericConstraintMeta &child : meta.children)
                self(self, child);
        };
        for (const auto &entry : scanned_constraints) {
            const TypeNode *outer = entry.second;
            if (!outer || outer->kind != TYPE_VAR)
                continue;
            auto found =
                g_implicit_generic_constraints.find(outer->name);
            if (found == g_implicit_generic_constraints.end())
                continue;
            refine(refine, found->second);
        }
    }
    function_def_locations.pop_back();
    implicit_constraint_bindings.pop_back();
    if (infer_return) {
        std::vector<const TypeNode *> branch_types =
            std::move(inferred_return_types.back());
        inferred_return_types.pop_back();
        const TypeNode *inferred = NULL;
        for (const TypeNode *type : branch_types)
            inferred = join_types(inferred, type);
        if (inferred && inferred->kind != TYPE_VOID) {
            if (sig_entry)
                sig_entry->result = inferred;
            /* Persist the inferred type on the function code for later
             * statements and function values.  The runtime keeps using the
             * explicit ret_type for return coercion. */
            if (code) {
                struct type_constraint *constraint =
                    type_constraint_from_node(inferred);
                if (constraint) {
                    code->inferred_ret_type =
                        std::make_shared<const type_constraint>(*constraint);
                    free_type_constraint(constraint);
                }
            }
        } else if (code) {
            code->inferred_ret_type.reset();
        }
        if (code) {
            code->inferred_return_types.clear();
            if (!return_expected) {
                code->inferred_return_types.reserve(branch_types.size());
                for (const TypeNode *type : branch_types)
                    code->inferred_return_types.push_back(
                        static_cast<const void *>(type));
            }
        }
    }
    if (is_generator) {
        const TypeNode *element = declared_yield;
        if (!element) {
            element = type_any();
            bool first = true;
            for (const TypeNode *type : yield_types.back()) {
                element = first ? type : join_types(element, type);
                first = false;
            }
        }
        const TypeNode *send = generator_send_types.back();
        if (!declared_send && type_is_any(send) &&
            !stable_yield_vars.empty() && ok &&
            (precompute_ || !error_)) {
            auto inferred = ski::typecheck::param_infer::infer_variables(
                def->ast, stable_yield_vars, oracle);
            const TypeNode *scanned = nullptr;
            for (const auto &entry : inferred) {
                if (type_is_any(entry.second.type))
                    continue;
                scanned = ski::typecheck::param_infer::combine_constraints(
                    scanned, entry.second.type);
            }
            if (scanned && !type_is_any(scanned))
                send = scanned;
        }
        if (code && !def->ret_type && (precompute_ || (ok && !error_))) {
            const TypeNode *full = type_container(
                TYPE_GENERATOR,
                {element ? element : type_any(),
                 send ? send : type_any()});
            struct type_constraint *constraint =
                type_constraint_from_node(full);
            if (constraint) {
                code->inferred_ret_type =
                    std::make_shared<const struct type_constraint>(
                        *constraint);
                free_type_constraint(constraint);
            }
        }
        yield_types.pop_back();
        generator_send_types.pop_back();
        generator_yield_expected.pop_back();
        generator_yield_vars.pop_back();
        generator_elements[def] = element;
        generator_sends[def] = send;
        std::string key = generator_identity(def);
        std::string location = generator_location_identity(def);
        g_generator_element_types[key] = element;
        g_generator_send_type_map[key] = send;
        g_generator_element_types[location] = element;
        g_generator_send_type_map[location] = send;
        if (code && (precompute_ || (ok && !error_))) {
            std::string code_key = generator_identity(code.get());
            std::string code_location =
                generator_location_identity(code.get());
            g_generator_element_types[code_key] = element;
            g_generator_send_type_map[code_key] = send;
            g_generator_element_types[code_location] = element;
            g_generator_send_type_map[code_location] = send;
        }
        if (sig_entry) {
            sig_entry->result = element;
            sig_entry->generator_send = send;
        }
    }
    return_types.pop_back();
    return_type_declared.pop_back();
    return ok;
}

void Checker::adjust_generator_result(FunctionSig &sig, const struct funcdef *def, const struct function_code *code){
    if (!sig.is_generator)
        return;
    const TypeNode *element = NULL;
    const TypeNode *send = NULL;
    /* An unannotated generator stores its full inferred generator return
     * type on the code object; this is the authoritative summary across
     * deferred checkers and recursive iterations. */
    if (code && !code->ret_type && code->inferred_ret_type) {
        const TypeNode *full =
            type_from_constraint(code->inferred_ret_type.get());
        if (full && full->kind == TYPE_GENERATOR) {
            element = type_element(full, 0);
            send = type_element(full, 1);
        }
    }
    if (!element && def) {
        auto it = generator_elements.find(def);
        if (it != generator_elements.end())
            element = it->second;
        auto send_it = generator_sends.find(def);
        if (send_it != generator_sends.end())
            send = send_it->second;
    }
    if (code) {
        std::string key = generator_identity(code);
        std::string location = generator_location_identity(code);
        if (!element) {
            auto it = g_generator_element_types.find(key);
            if (it == g_generator_element_types.end())
                it = g_generator_element_types.find(location);
            if (it != g_generator_element_types.end())
                element = it->second;
        }
        if (!send) {
            auto it = g_generator_send_type_map.find(key);
            if (it == g_generator_send_type_map.end())
                it = g_generator_send_type_map.find(location);
            if (it != g_generator_send_type_map.end())
                send = it->second;
        }
    }
    if (element)
        sig.result = element;
    if (send)
        sig.generator_send = send;
}

const TypeNode *Checker::inferred_generator_type(const struct funcdef *def, bool send){
    if (!def)
        return NULL;
    if (send) {
        auto it = generator_sends.find(def);
        if (it != generator_sends.end())
            return it->second;
    } else {
        auto it = generator_elements.find(def);
        if (it != generator_elements.end())
            return it->second;
    }
    std::string key = generator_identity(def);
    std::string location = generator_location_identity(def);
    if (send) {
        auto it = g_generator_send_type_map.find(key);
        if (it == g_generator_send_type_map.end())
            it = g_generator_send_type_map.find(location);
        return it == g_generator_send_type_map.end() ? NULL
                                                     : it->second;
    }
    auto it = g_generator_element_types.find(key);
    if (it == g_generator_element_types.end())
        it = g_generator_element_types.find(location);
    return it == g_generator_element_types.end() ? NULL : it->second;
}

const TypeNode *Checker::function_type_from_code(const struct function_code *code){
    if (!code)
        return type_builtin(TYPE_FUNCTION);
    FunctionSig sig = signature_from_symlist(code->sl);
    /* Unannotated params are implicit generics (named/anon/lambda). */
    if (true) {
        std::size_t pi = 0;
        for (struct symlist *sl = code->sl; sl; sl = sl->next) {
            if (sl->variadic) continue;
            if (pi < sig.params.size() && !sl->type && sig.params[pi]->kind == TYPE_ANY) {
                std::string v = "__implicit_" + code->name + "_" + std::to_string(pi);
                sig.params[pi] = ski::typecheck::type_variable(v.c_str());
            }
            ++pi;
        }
    }
    apply_inferred_param_types(code, sig);
    const struct type_constraint *ret =
        code->ret_type ? code->ret_type.get()
                       : code->inferred_ret_type.get();
    sig.result = ret ? type_from_constraint(ret) : type_any();
    sig.is_generator = code->is_generator;
    adjust_generator_result(sig, NULL, code);
    return function_type_from_sig(sig);
}

const TypeNode *Checker::function_type_from_def(
    struct funcdef *def, Env &env, const TypeNode *expected) {
    const TypeNode *type =
        function_type_from_def_impl(def, env, expected);
    if (!def || (def->name && *def->name))
        return type;
    /* Anonymous lambdas: implicit parameter variables are instantiated
     * at the call site from the function code, not from this value. */
    return type_erase_implicit_vars(type);
}

const TypeNode *Checker::function_type_from_def_impl(
    struct funcdef *def, Env &env, const TypeNode *expected){
    if (!def)
        return type_builtin(TYPE_FUNCTION);
    std::shared_ptr<function_code> code = get_function_code(def);
    FunctionSig sig = signature_from_symlist(def->sl);
    {
        const char *nm = (def->name && *def->name) ? def->name : "<lambda>";
        std::size_t pi = 0;
        for (struct symlist *sl = def->sl; sl; sl = sl->next) {
            if (sl->variadic) continue;
            if (pi < sig.params.size() && !sl->type && sig.params[pi]->kind == TYPE_ANY) {
                std::string v = std::string("__implicit_") + nm + "_" + std::to_string(pi);
                sig.params[pi] = ski::typecheck::type_variable(v.c_str());
            }
            ++pi;
        }
    }
    sig.is_generator = def->is_generator;
    if (def->is_generator) {
        const TypeNode *element = nullptr;
        const TypeNode *send = nullptr;
        if (def->ret_type) {
            const TypeNode *declared =
                type_from_constraint(def->ret_type);
            if (declared && declared->kind == TYPE_GENERATOR) {
                element = type_element(declared, 0);
                send = type_element(declared, 1);
            }
        }
        if (!element) {
            auto it = generator_elements.find(def);
            if (it != generator_elements.end())
                element = it->second;
        }
        if (!send) {
            auto send_it = generator_sends.find(def);
            if (send_it != generator_sends.end())
                send = send_it->second;
        }
        if (code && !code->ret_type && code->inferred_ret_type) {
            const TypeNode *full =
                type_from_constraint(code->inferred_ret_type.get());
            if (full && full->kind == TYPE_GENERATOR) {
                if (!element)
                    element = type_element(full, 0);
                if (!send)
                    send = type_element(full, 1);
            }
        }
        if (!element)
            element = inferred_generator_type(def, false);
        if (!send)
            send = inferred_generator_type(def, true);
        sig.result = element ? element : type_any();
        sig.generator_send = send ? send : type_any();
        return function_type_from_sig(sig);
    }

    bool use_expected =
        expected && type_is_function_signature(expected) &&
        (std::size_t)type_function_param_count(expected) ==
            sig.params.size();
    /* Anonymous lambdas are plain values here: their implicit
     * parameter variables stay on the function code and are only
     * instantiated at the call site.  Named functions keep them so
     * decorators and wrappers forward the argument type. */
    const bool anonymous = !def->name || !*def->name;
    std::vector<const TypeNode *> params;
    std::size_t index = 0;
    std::size_t sym_index = 0;
    for (struct symlist *item = def->sl; item;
         item = item->next, ++sym_index) {
        const TypeNode *type = type_from_constraint(item->type);
        if (item->variadic) {
            if (type->kind == TYPE_ANY && use_expected &&
                type_function_is_variadic(expected)) {
                type = type_function_rest(expected);
            } else if (type->kind == TYPE_ANY && code &&
                       sym_index < code->inferred_param_types.size() &&
                       code->inferred_param_types[sym_index]) {
                type = static_cast<const TypeNode *>(
                    code->inferred_param_types[sym_index]);
            }
            sig.rest = type;
            continue;
        }
        if (type->kind == TYPE_ANY && use_expected) {
            type = type_function_param(expected, index);
        } else if (type->kind == TYPE_ANY && code && !anonymous &&
                   sym_index < code->inferred_param_types.size() &&
                   code->inferred_param_types[sym_index]) {
            type = static_cast<const TypeNode *>(
                code->inferred_param_types[sym_index]);
        }
        params.push_back(type);
        ++index;
    }
    sig.params = params;

    if (def->ret_type) {
        sig.result = type_from_constraint(def->ret_type);
        return function_type_from_sig(sig);
    }
    if (code && code->inferred_ret_type) {
        sig.result = type_from_constraint(code->inferred_ret_type.get());
        return function_type_from_sig(sig);
    }

    int return_count = 0;
    struct ast *return_expr =
        find_single_return(def->ast, return_count);
    if (!return_expr || return_count != 1) {
        sig.result = type_any();
        return function_type_from_sig(sig);
    }

    Env local;
    local.parent = &env;
    local.flow_boundary = true;
    index = 0;
    for (struct symlist *item = def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        if (item->variadic) {
            local.define(name, type_container(
                                   TYPE_LIST,
                                   {sig.rest ? sig.rest : type_any()}));
        } else {
            local.define(name, params[index++]);
        }
    }
    sig.result = infer(return_expr, local);
    return function_type_from_sig(sig);
}


} // namespace detail
} // namespace typecheck
} // namespace ski
