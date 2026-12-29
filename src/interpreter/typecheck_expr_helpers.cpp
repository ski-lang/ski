#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

bool Checker::resolve_function_value(struct ast *value, Env &env,
                                     struct funcdef *&def,
                                     const struct function_code *&code) {
    def = nullptr;
    code = nullptr;
    if (!value)
        return false;
    if (value->nodetype == 'Z') {
        def = reinterpret_cast<struct funcdef *>(value);
        code = get_function_code(def).get();
        return def != nullptr || code != nullptr;
    }
    if (value->nodetype != 'N')
        return false;
    const char *name = ((struct symref *)value)->name;
    if (!name || !*name)
        return false;
    if (const VarInfo *binding = env.lookup(name)) {
        if (binding->function)
            code = binding->function.get();
        if (!code)
            code = binding->function_code;
        if (code)
            return true;
    }
    auto known = g_function_defs.find(name);
    if (known != g_function_defs.end()) {
        def = known->second;
        if (def)
            code = get_function_code(def).get();
        return def != nullptr || code != nullptr;
    }
    struct symbol *sym = lookupsym(name);
    if (sym && sym->val && sym->val->type == T_func) {
        struct func_value_t *fn = (struct func_value_t *)sym->val;
        if (fn->def && fn->def->code) {
            code = fn->def->code.get();
            return true;
        }
    }
    return false;
}

bool Checker::expr_fixed(struct ast *expr, Env &env){
    if (!expr)
        return false;
    if (expr->nodetype == 'N') {
        const char *name = ((struct symref *)expr)->name;
        return lookup_var(name ? name : "", env).fixed;
    }
    if (expr->nodetype == 'j') {
        std::string path;
        const TypeNode *type = NULL;
        bool fixed = false;
        if (flatten_path(expr, path) &&
            resolve_namespace_type(path, type, &fixed))
            return fixed;
        return expr_fixed(expr->l, env);
    }
    if (expr->nodetype == 'G' || expr->nodetype == NODE_GENERIC_APPLY)
        return expr_fixed(expr->l, env);
    if (expr->nodetype == NODE_CAST) {
        struct cast_node *cast = (struct cast_node *)expr;
        return needs_static_check(type_from_constraint(cast->type));
    }
    return false;
}

bool Checker::expr_has_declared_container(struct ast *expr, Env &env){
    if (!expr || !expr_fixed(expr, env))
        return false;
    if (expr->nodetype == 'N') {
        const char *name = ((struct symref *)expr)->name;
        return needs_static_check(lookup_name(name ? name : "", env));
    }
    if (expr->nodetype == 'j') {
        const TypeNode *base = infer(expr->l, env);
        return needs_static_check(field_type(base, expr, env));
    }
    if (expr->nodetype == NODE_CAST)
        return true;
    return false;
}

void Checker::degrade_inferred_lvalue(struct ast *target, Env &env){
    struct ast *root = lvalue_root(target);
    if (!root || root->nodetype != 'N')
        return;
    const char *name = ((struct symref *)root)->name;
    Env *owner = env.owner_of(name ? name : "");
    if (!owner)
        return;
    auto it = owner->vars.find(name ? name : "");
    if (it == owner->vars.end() || it->second.fixed)
        return;
    const TypeNode *type = it->second.type;
    /* The inner type of a ref/weak handle is needed to resolve fields
     * after an assignment; degrading it to `any` loses that knowledge. */
    if (type && (type->kind == TYPE_REF || type->kind == TYPE_WEAK))
        return;
    int arity = type ? type_container_arity(type->kind) : -1;
    if (arity > 0) {
        std::vector<const TypeNode *> args((size_t)arity, type_any());
        type = type_container(type->kind, args, type->nullable);
        it->second.type = type;
        return;
    }
    /* Non-container roots (named structs, scalars, functions) keep their
     * inferred type; degrading them to any loses struct identity and breaks
     * member resolution. */
}

void Checker::degrade_inferred_value(struct ast *target, Env &env){
    degrade_inferred_lvalue(target, env);
}

const TypeNode *Checker::function_type_from_sig(const FunctionSig &sig){
    std::vector<const TypeNode *> args = sig.params;
    args.push_back(signature_result_type(sig));
    return make_function_type(TYPE_FUNCTION, args, sig.optional_params,
                              sig.variadic, false,
                              sig.variadic ? sig.rest : nullptr);
}

void Checker::annotate_decorated_generator(struct funcdef *def){
    if (!def || !def->decorated_generator_source || def->ret_type)
        return;
    const struct funcdef *source = def->decorated_generator_source;
    const TypeNode *element =
        inferred_generator_type(source, false);
    const TypeNode *send = inferred_generator_type(source, true);
    struct type_constraint *annotation =
        new_type_constraint(TYPE_GENERATOR);
    const TypeNode *node = type_container(
        TYPE_GENERATOR, {element ? element : type_any(),
                         send ? send : type_any()});
    annotation->display = node->display.c_str();
    annotation->arity = 0;
    annotation->detail = node;
    def->ret_type = annotation;
}

const TypeNode *Checker::named_function_result(const char *name){
    std::string key = name ? name : "";
    auto it = functions.find(key);
    if (it != functions.end())
        return signature_result_type(it->second);
    struct symbol *sym = lookupsym(key.c_str());
    if (sym && sym->val && sym->val->type == T_func) {
        struct func_value_t *fn = (struct func_value_t *)sym->val;
        if (fn->def && fn->def->code) {
            FunctionSig sig =
                signature_from_symlist(fn->def->code->sl);
            sig.result = fn->def->code->ret_type
                             ? type_from_constraint(
                                   fn->def->code->ret_type.get())
                             : (fn->def->code->inferred_ret_type
                                    ? type_from_constraint(
                                          fn->def->code->inferred_ret_type
                                              .get())
                                    : type_any());
            sig.is_generator = fn->def->code->is_generator;
            adjust_generator_result(sig, NULL, fn->def->code.get());
            return signature_result_type(sig);
        }
    }
    return type_any();
}


} // namespace detail
} // namespace typecheck
} // namespace ski
