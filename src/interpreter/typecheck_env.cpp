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
