#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

void Checker::report_error(int line, int column, const char *message){
    if (error_)
        return;
    diag_report(line, column, "type error", message);
    error_ = true;
}

void Checker::report_warning(int line, int column, const char *message){
    if (error_)
        return;
    std::string key = std::to_string(line);
    key += ':';
    key += std::to_string(column);
    key += ':';
    key += message ? message : "";
    if (!warnings.insert(key).second)
        return;
    diag_report_warning(line, column, "type warning", message);
}

namespace {

bool type_contains_null(const TypeNode *type) {
    if (!type)
        return false;
    if (type->nullable || type->kind == TYPE_NULL)
        return true;
    if (type->kind == TYPE_UNION) {
        for (const TypeNode *member : type->args)
            if (type_contains_null(member))
                return true;
    }
    return false;
}

} // namespace

void Checker::warn_possibly_null(const TypeNode *type, int line, int column,
                                 const char *use){
    if (!type || type->kind == TYPE_ANY || type->kind == TYPE_VAR ||
        type->kind == TYPE_INVALID)
        return;
    if (!type_contains_null(type))
        return;
    std::string message = "possibly null value used as ";
    message += use ? use : "a value";
    message += "; check for null or use ?.";
    report_warning(line, column, message.c_str());
}

void Checker::warn_launch_on_error(const struct ast *node){
    if (!node || node->nodetype != 'o')
        return;
    const struct on_error_node *handler =
        (const struct on_error_node *)node;
    const struct ast *call = handler->call;
    if (!call || call->nodetype != 'C')
        return;
    const struct ufncall *uf = (const struct ufncall *)call;
    if (!uf->launch || uf->wait_sugar)
        return;
    std::string key = "launch-on-error:";
    key += std::to_string(handler->line);
    key += ':';
    key += std::to_string(handler->column);
    if (!warnings.insert(key).second)
        return;
    diag_report_warning(
        handler->line, handler->column, "launch",
        "on error does not catch failures from the launched function; "
        "attach it to wait instead: wait t on error(e) { ... } or "
        "wait launch f() on error(e) { ... }");
}

bool Checker::type_is_ref_view(const TypeNode *type) const{
    if (!type)
        return false;
    if (type->kind == TYPE_REF || type->kind == TYPE_WEAK)
        return true;
    if (type->kind == TYPE_UNION || type->kind == TYPE_INTERSECTION) {
        for (const TypeNode *member : type->args)
            if (type_is_ref_view(member))
                return true;
    }
    return false;
}

bool Checker::var_is_const_ref_view(const VarInfo &info) const{
    return info.const_ref_view ||
           (info.is_const && type_is_ref_view(info.type));
}

const char *Checker::const_ref_origin_name(const struct ast *expr,
                                           Env &env) const{
    if (!expr)
        return nullptr;
    if (expr->nodetype == 'N') {
        const char *name = ((const struct symref *)expr)->name;
        if (!name)
            return nullptr;
        const VarInfo *info = env.lookup(name);
        if (info && var_is_const_ref_view(*info))
            return name;
        return nullptr;
    }
    if (expr->nodetype == 'C') {
        const struct ufncall *call = (const struct ufncall *)expr;
        if (!call->callee)
            return nullptr;
        bool propagates_view = false;
        std::string path;
        if (flatten_path(call->callee, path)) {
            propagates_view = path == "weak" || path == "std.ref.upgrade";
        } else if (call->callee->nodetype == 'V') {
            const struct value_t *callee_value =
                ((const struct val *)call->callee)->val;
            if (callee_value && callee_value->type == T_builtin) {
                const int functype =
                    ((const struct builtin_value_t *)callee_value)->functype;
                propagates_view = functype == B_weak_wrap ||
                                  functype == B_ref_upgrade;
            }
        }
        if (!propagates_view)
            return nullptr;
        const struct ast *arg = call->args;
        while (arg && arg->nodetype == 'L')
            arg = arg->l;
        return arg ? const_ref_origin_name(arg, env) : nullptr;
    }
    return nullptr;
}

Checker::ExactTrust Checker::exact_reference_trust(
    const struct ast *expr, const TypeNode *expected, const Env &env) const {
    if (!static_fastpath_enabled() || !expr || expr->nodetype != 'N' ||
        !expected)
        return ExactTrust::None;
    const char *name = ((const struct symref *)expr)->name;
    if (!name || !*name)
        return ExactTrust::None;
    const VarInfo *info = env.lookup(name);
    if (!info)
        return ExactTrust::None;
    auto matches = [&](const TypeNode *trusted) {
        if (!trusted)
            return false;
        if (trusted == expected)
            return true;
        if (!type_is_exact_closed(expected))
            return false;
        return exact_closed_types_equal(trusted, expected);
    };
    if (info->exact_declared_type)
        return matches(info->exact_declared_type) ? ExactTrust::Declared
                                                  : ExactTrust::None;
    if (info->enforced_exact_type)
        return matches(info->enforced_exact_type) ? ExactTrust::Enforced
                                                  : ExactTrust::None;
    return ExactTrust::None;
}

VarInfo Checker::lookup_var(const std::string &name, Env &env){
    if (const VarInfo *info = env.lookup(name))
        return *info;
    struct symbol *sym = lookupsym(name.c_str());
    VarInfo info;
    if (!sym) {
        info.type = type_any();
        return info;
    }
    info.type = type_from_constraint(&sym->type);
    info.fixed = sym->type.kind != TYPE_ANY;
    return info;
}

const TypeNode *Checker::lookup_name(const std::string &name, Env &env){
    return lookup_var(name, env).type;
}

bool Checker::is_selective_type_name(const char *name){
    if (!name || !*name)
        return false;
    auto it = g_selective_imports.find(source);
    return it != g_selective_imports.end() &&
           it->second.contains(name);
}

bool Checker::fresh_struct_expr(const struct ast *expr, Env &env){
    if (!expr)
        return false;
    if (expr->nodetype == 'y')
        return !((const struct struct_lit_node *)expr)->is_ref;
    if (expr->nodetype != 'C')
        return false;
    const struct ufncall *call = (const struct ufncall *)expr;
    const struct ast *callee = call->callee;
    if (!callee || callee->nodetype != 'j')
        return false;
    const struct ast *base = callee->l;
    const struct ast *field = callee->r;
    if (!base || base->nodetype != 'N' || !field ||
        field->nodetype != 'V')
        return false;
    const struct value_t *name = ((const struct val *)field)->val;
    if (!name || name->type != T_string ||
        std::strcmp(((const struct string_value_t *)name)->value,
                    "new") != 0)
        return false;
    const char *base_name = ((const struct symref *)base)->name;
    return base_name && (env.owner_of(base_name) == nullptr ||
                         is_selective_type_name(base_name));
}


} // namespace detail
} // namespace typecheck
} // namespace ski
