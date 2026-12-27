#include "typecheck_checker.h"
#include "typecheck_fields.h"

namespace ski {
namespace typecheck {
namespace detail {

bool Checker::check_assignment(struct ast *target, struct ast *&value, Env &env, bool compound, int op, struct symasgn *site){
    if (site) {
        site->static_exact = 0;
        site->static_enforced_exact = 0;
    }
    if (!target)
        return true;
    invalidate_lvalue_facts(target, env);
    if (target->nodetype == 'N') {
        const char *name = ((struct symref *)target)->name;
        if (name && std::strcmp(name, "self") == 0) {
            report_error(target->line, target->column,
                         "cannot assign to self; assign members or "
                         "return a new value");
            if (value)
                check_expr(value, type_any(), env, false, false);
            return false;
        }
        Env *owner = env.owner_of(name ? name : "");
        if (!owner && name && *name) {
            /* A decorated function lowering assigns the wrapper result back
             * over the original function name.  Create the binding on demand
             * instead of publishing every function declaration into the
             * persistent variable table. */
            bool function_binding = functions.contains(name);
            if (!function_binding) {
                struct symbol *sym = lookupsym(name);
                function_binding =
                    sym && sym->val && sym->val->type == T_func;
            }
            if (function_binding) {
                Env *root = &env;
                while (root->parent)
                    root = root->parent;
                root->define(name, type_any(), false);
                owner = root;
            }
        }
        VarInfo info = owner
                           ? owner->vars[name ? name : ""]
                           : lookup_var(name ? name : "", env);
        const char *const_ref_origin =
            !compound && value ? const_ref_origin_name(value, env) : nullptr;
        const bool rhs_const_ref = const_ref_origin != nullptr;
        if (!info.is_const && const_ref_origin) {
            std::string message =
                "const ref '" + std::string(const_ref_origin) +
                "' assigned to mutable variable '" +
                std::string(name ? name : "") + "'; the variable remains a "
                "read-only view";
            report_warning(target->line, target->column, message.c_str());
        }
        const bool assigned_is_const = info.is_const;
        if (info.constraint) {
            const TypeNode *constraint = info.constraint;
            const TypeNode *stored = type_any();
            if (compound) {
                const TypeNode *result = type_any();
                if (!check_compound_op(target, value, info.type, op, false,
                                       env, result))
                    return false;
                if (constraint->kind == TYPE_ANY) {
                    stored = type_any();
                } else if (can_construct_value(constraint, result)) {
                    stored = constraint;
                } else {
                    if (type_store_relation(result, constraint) ==
                        StoreRelation::Mismatch) {
                        char message[512];
                        std::snprintf(
                            message, sizeof(message),
                            "expected %s, got %s",
                            type_display(constraint),
                            type_display(result));
                        report_error(target->line, target->column,
                                     message);
                        return false;
                    }
                    stored = store_result_type(result, constraint);
                }
            } else {
                const TypeNode *rhs_stored = nullptr;
                if (site && value) {
                    const ExactTrust trust =
                        exact_reference_trust(value, constraint, env);
                    if (trust == ExactTrust::Declared)
                        site->static_exact = 1;
                    else if (trust == ExactTrust::Enforced)
                        site->static_enforced_exact = 1;
                }
                if (value &&
                    !check_store_expr(value, constraint, env,
                                      needs_static_check(constraint),
                                      &rhs_stored))
                    return false;
                if (constraint->kind == TYPE_ANY)
                    stored = type_any();
                else
                    stored = rhs_stored ? rhs_stored : constraint;
            }
            if (owner) {
                VarInfo &assigned = owner->vars[name ? name : ""];
                /* A nested assignment may not run (closure / legacy nested
                 * scope), so the owner keeps both possibilities; managed flow
                 * regions merge their branch states explicitly. */
                assigned.type = owner == &env || flow_replaces_writes(env)
                                    ? stored
                                    : join_types(assigned.type, stored);
                assigned.declared = nullptr;
                assigned.constraint = constraint;
                assigned.fixed = true;
                if (!assigned_is_const)
                    assigned.const_ref_view = rhs_const_ref;
                assigned.function =
                    value && value->nodetype == 'Z'
                        ? get_function_code(
                              reinterpret_cast<struct funcdef *>(value))
                        : std::shared_ptr<struct function_code>();
                if (assigned.exported && !package.empty())
                    g_exported_types[package][name ? name : ""] =
                        assigned;
            }
            return true;
        }
        if (info.fixed) {
            const TypeNode *declared_target =
                info.declared ? info.declared : info.type;
            bool ok;
            if (compound) {
                const TypeNode *result = type_any();
                ok = check_compound_op(target, value, declared_target,
                                       op, true, env, result);
            } else {
                if (site && value && info.exact_declared_type) {
                    const ExactTrust trust =
                        exact_reference_trust(value, declared_target, env);
                    if (trust == ExactTrust::Declared)
                        site->static_exact = 1;
                    else if (trust == ExactTrust::Enforced)
                        site->static_enforced_exact = 1;
                }
                ok = check_store_expr(value, declared_target, env,
                                      needs_static_check(declared_target));
            }
            if (info.declared && owner)
                owner->vars[name ? name : ""].type =
                    info.declared;
            if (owner && !assigned_is_const)
                owner->vars[name ? name : ""].const_ref_view =
                    rhs_const_ref;
            return ok;
        }
        if (compound) {
            const TypeNode *result = type_any();
            if (!check_compound_op(target, value, info.type, op, false,
                                   env, result))
                return false;
            if (owner) {
                VarInfo &assigned = owner->vars[name ? name : ""];
                /* A nested assignment may not run (closure / legacy nested
                 * scope), so the owner keeps both possibilities; managed flow
                 * regions merge their branch states explicitly. */
                assigned.type = owner == &env || flow_replaces_writes(env)
                                    ? result
                                    : join_types(assigned.type, result);
                assigned.declared = nullptr;
                assigned.fixed = false;
                if (!assigned_is_const)
                    assigned.const_ref_view = rhs_const_ref;
                assigned.function =
                    value && value->nodetype == 'Z'
                        ? get_function_code(
                              reinterpret_cast<struct funcdef *>(value))
                        : std::shared_ptr<struct function_code>();
                if (assigned.exported && !package.empty())
                    g_exported_types[package][name ? name : ""] =
                        assigned;
            }
            return true;
        }
        if (site && value && info.enforced_exact_type &&
            exact_reference_trust(value, info.enforced_exact_type, env) !=
                ExactTrust::None)
            site->static_enforced_exact = 1;
        const TypeNode *rhs =
            value ? infer(value, env) : type_any();
        if (owner) {
            VarInfo &assigned = owner->vars[name ? name : ""];
            assigned.type = owner == &env || flow_replaces_writes(env)
                                ? rhs
                                : join_types(assigned.type, rhs);
            assigned.declared = nullptr;
            assigned.fixed = false;
            if (!assigned_is_const)
                assigned.const_ref_view = rhs_const_ref;
            assigned.function =
                value && value->nodetype == 'Z'
                    ? get_function_code(
                          reinterpret_cast<struct funcdef *>(value))
                    : std::shared_ptr<struct function_code>();
            if (assigned.exported && !package.empty())
                g_exported_types[package][name ? name : ""] = assigned;
        }
        return true;
    }

    bool fixed = expr_fixed(lvalue_root(target), env);
    if (fixed) {
        bool ok = check_lvalue(target, value, env, compound, op, site);
        if (ok && !compound && value && target && target->nodetype == 'j') {
            struct ast *root = lvalue_root(target);
            if (root && root->nodetype == 'N') {
                const char *rname = ((struct symref *)root)->name;
                Env *owner = env.owner_of(rname ? rname : "");
                if (owner) {
                    auto it = owner->vars.find(rname ? rname : "");
                    if (it != owner->vars.end()) {
                        const struct ast *right = target->r;
                        if (right && right->nodetype == 'V') {
                            const struct value_t *val =
                                ((const struct val *)right)->val;
                            if (val && val->type == T_string) {
                                const char *fname =
                                    ((const struct string_value_t *)val)->value;
                                const TypeNode *base_type = it->second.type;
                                const TypeNode *declared =
                                    static_field_type(base_type,
                                                      fname ? fname : "");
                                if (!declared || declared->kind == TYPE_ANY) {
                                    const TypeNode *rhs_type = infer(value, env);
                                    if (rhs_type && rhs_type->kind != TYPE_ANY) {
                                        it->second.field_overrides[
                                            fname ? fname : ""] = rhs_type;
                                        std::shared_ptr<struct function_code> fn;
                                        struct funcdef *fd = nullptr;
                                        if (value->nodetype == 'Z') {
                                            fd = reinterpret_cast<struct funcdef *>(value);
                                            fn = get_function_code(fd);
                                        } else if (value->nodetype == 'N') {
                                            const char *vn = ((struct symref *)value)->name;
                                            if (vn) {
                                                auto itf = g_function_defs.find(vn);
                                                if (itf != g_function_defs.end()) fd = itf->second;
                                                if (!fd) {
                                                    struct symbol *sym = lookupsym(vn);
                                                    if (sym && sym->val && sym->val->type == T_func) {
                                                        struct func_value_t *fv = (struct func_value_t *)sym->val;
                                                        if (fv->def) fd = (struct funcdef *)fv->def.get();
                                                    }
                                                }
                                                if (fd) fn = get_function_code(fd);
                                            }
                                        }
                                        if (fn) it->second.field_function_codes[fname ? fname : ""] = fn;
                                        if (fd) it->second.field_function_defs[fname ? fname : ""] = fd;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        return ok;
    }

    const TypeNode *rhs_type = value ? infer(value, env) : type_any();
    if (target && target->nodetype == 'j' && !compound) {
        struct ast *root = lvalue_root(target);
        if (root && root->nodetype == 'N') {
            const char *rname = ((struct symref *)root)->name;
            Env *owner = env.owner_of(rname ? rname : "");
            if (owner) {
                auto it = owner->vars.find(rname ? rname : "");
                if (it != owner->vars.end() && !it->second.fixed) {
                    const struct ast *right = target->r;
                    if (right && right->nodetype == 'V') {
                        const struct value_t *val =
                            ((const struct val *)right)->val;
                        if (val && val->type == T_string) {
                            const char *fname =
                                ((const struct string_value_t *)val)->value;
                            const TypeNode *base_type = it->second.type;
                            const TypeNode *declared =
                                static_field_type(base_type,
                                                  fname ? fname : "");
                            if ((!declared ||
                                 declared->kind == TYPE_ANY) &&
                                rhs_type && rhs_type->kind != TYPE_ANY) {
                                it->second.field_overrides[
                                    fname ? fname : ""] = rhs_type;
                                std::shared_ptr<struct function_code> fn;
                                struct funcdef *fd = nullptr;
                                if (value->nodetype == 'Z') {
                                    fd = reinterpret_cast<struct funcdef *>(value);
                                    fn = get_function_code(fd);
                                } else if (value->nodetype == 'N') {
                                    const char *vn = ((struct symref *)value)->name;
                                    if (vn) {
                                        auto itf = g_function_defs.find(vn);
                                        if (itf != g_function_defs.end()) fd = itf->second;
                                        if (!fd) {
                                            struct symbol *sym = lookupsym(vn);
                                            if (sym && sym->val && sym->val->type == T_func) {
                                                struct func_value_t *fv = (struct func_value_t *)sym->val;
                                                if (fv->def) fd = (struct funcdef *)fv->def.get();
                                            }
                                        }
                                        if (fd) fn = get_function_code(fd);
                                    }
                                }
                                if (fn) it->second.field_function_codes[fname ? fname : ""] = fn;
                                if (fd) it->second.field_function_defs[fname ? fname : ""] = fd;
                            }
                        }
                    }
                }
            }
        }
    }
    degrade_inferred_lvalue(target, env);
    return true;
}

bool Checker::needs_constructor_static_check(const TypeNode *expected) {
    if (!expected || expected->kind != TYPE_NAMED)
        return false;
    structtype_lookup_result lookup;
    if (!lookup_named_type(expected, lookup) ||
        lookup.kind != STRUCTTYPE_LOOKUP_STRUCT || !lookup.structure)
        return false;
    ski::intrusive_ptr<function_def> ctor =
        structtype_constructor(lookup.structure);
    if (!ctor || !ctor->code || ctor->code->variadic)
        return false;
    FunctionSig sig = signature_from_symlist(ctor->code->sl, false);
    if (sig.params.empty())
        return false;
    const TypeNode *param = sig.params[0];
    return param && param->kind == TYPE_UNION;
}

bool Checker::can_construct_value(const TypeNode *expected,
                                  const TypeNode *actual) {
    if (!expected || expected->kind != TYPE_NAMED || !actual)
        return false;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_VAR ||
        actual->kind == TYPE_INVALID)
        return false;
    structtype_lookup_result lookup;
    if (!lookup_named_type(expected, lookup) ||
        lookup.kind != STRUCTTYPE_LOOKUP_STRUCT || !lookup.structure)
        return false;
    ski::intrusive_ptr<function_def> ctor =
        structtype_constructor(lookup.structure);
    if (!ctor || !ctor->code || ctor->code->variadic)
        return false;
    FunctionSig sig = signature_from_symlist(ctor->code->sl, false);
    if (sig.params.empty())
        return false;
    const int required =
        static_cast<int>(sig.params.size()) - sig.optional_params;
    if (required > 1)
        return false;
    const TypeNode *param = sig.params[0];
    if (!param || param->kind == TYPE_ANY)
        return true;
    if (scalar_implicit_conversion(actual, param))
        return true;
    return match_type(actual, param) != MatchResult::Mismatch;
}

} // namespace detail
} // namespace typecheck
} // namespace ski
