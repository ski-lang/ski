#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

bool Checker::check_assignment(struct ast *target, struct ast *value, Env &env, bool compound, int op){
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
        VarInfo info = owner
                           ? owner->vars[name ? name : ""]
                           : lookup_var(name ? name : "", env);
        if (info.fixed) {
            const TypeNode *declared_target =
                info.declared ? info.declared : info.type;
            bool ok;
            if (compound) {
                const TypeNode *result = type_any();
                ok = check_compound_op(target, value, declared_target,
                                       op, true, env, result);
            } else {
                ok = check_expr(value, declared_target, env, false,
                                needs_static_check(declared_target));
            }
            if (info.declared && owner)
                owner->vars[name ? name : ""].type =
                    info.declared;
            return ok;
        }
        if (compound) {
            const TypeNode *result = type_any();
            if (!check_compound_op(target, value, info.type, op, false,
                                   env, result))
                return false;
            if (owner) {
                VarInfo &assigned = owner->vars[name ? name : ""];
                assigned.type = owner == &env ? result : type_any();
                assigned.declared = nullptr;
                assigned.fixed = false;
                if (assigned.exported && !package.empty())
                    g_exported_types[package][name ? name : ""] =
                        assigned;
            }
            return true;
        }
        const TypeNode *rhs =
            value ? infer(value, env) : type_any();
        if (owner) {
            VarInfo &assigned = owner->vars[name ? name : ""];
            assigned.type = owner == &env ? rhs : type_any();
            assigned.declared = nullptr;
            assigned.fixed = false;
            if (assigned.exported && !package.empty())
                g_exported_types[package][name ? name : ""] = assigned;
        }
        return true;
    }

    bool fixed = expr_fixed(lvalue_root(target), env);
    if (fixed)
        return check_lvalue(target, value, env, compound, op);

    if (value)
        infer(value, env);
    degrade_inferred_lvalue(target, env);
    return true;
}


} // namespace detail
} // namespace typecheck
} // namespace ski
