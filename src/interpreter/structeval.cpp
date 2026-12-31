#include "structeval.h"

#include "ast.h"
#include "compiler.h"
#include "diagnostics.h"
#include "eval.h"
#include "pattern.h"
#include "refvalue.h"
#include "scopestack.h"
#include "source_compile.h"
#include "structtype.h"
#include "type_text_parser.h"
#include "typecheck_types.h"
#include "valuetype.h"

#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using ski::typecheck::TypeNode;
using ski::typecheck::type_from_constraint;
using ski::typecheck::TypeBindings;
using ski::typecheck::detail::instantiate_type;
using ski::typecheck::detail::lookup_named_type;

/*
 * Include fragments are spliced into their including package, but their
 * declarations carry the fragment's source name.  Resolve a type declared in
 * a fragment by falling back to the logical package when the exact source
 * lookup misses, so `impl Foo` next to `include "inc.ski"` finds `Foo`.
 */
static type_def *find_declared_type(const char *source, const char *package,
                                    const char *name) {
    if (!name)
        return NULL;
    if (type_def *exact = structtype_find_type(source, name))
        return exact;
    if (!package || !*package)
        return NULL;
    bool ambiguous = false;
    if (struct_def *structure =
            structtype_find_struct_by_name(package, name, &ambiguous))
        return structure;
    if (ambiguous)
        return NULL;
    if (enum_def *enumeration =
            structtype_find_enum_by_name(package, name, &ambiguous))
        return enumeration;
    return NULL;
}

struct last_resolved_type {
    uint64_t generation = 0;
    std::string source;
    std::string name;
    struct_def *structure = nullptr;
    enum_def *enumeration = nullptr;
};

SKI_THREAD_LOCAL last_resolved_type last_struct_resolution;
SKI_THREAD_LOCAL last_resolved_type last_enum_resolution;

static struct_def *resolve_struct_for_value(const char *source,
                                            const char *name) {
    if (!name)
        return NULL;
    const char *source_text = source ? source : "";
    const uint64_t generation = structtype_registry_generation();
    if (last_struct_resolution.generation == generation &&
        last_struct_resolution.source == source_text &&
        last_struct_resolution.name == name)
        return last_struct_resolution.structure;
    structtype_lookup_result result;
    std::string error;
    const char *importers[] = {source, diag_current_source_name().c_str(),
                               diag_current_package_name().c_str()};
    const char *package = diag_current_package_name().c_str();
    for (const char *importer : importers) {
        if (!importer || !*importer)
            continue;
        if (structtype_lookup_type(importer, package, name, result, error) ==
                STRUCTTYPE_LOOKUP_FOUND &&
            result.kind == STRUCTTYPE_LOOKUP_STRUCT) {
            last_struct_resolution.generation = generation;
            last_struct_resolution.source = source_text;
            last_struct_resolution.name = name;
            last_struct_resolution.structure = result.structure;
            return result.structure;
        }
    }
    return NULL;
}

static enum_def *resolve_enum_for_value(const char *source, const char *name) {
    if (!name)
        return NULL;
    const char *source_text = source ? source : "";
    const uint64_t generation = structtype_registry_generation();
    if (last_enum_resolution.generation == generation &&
        last_enum_resolution.source == source_text &&
        last_enum_resolution.name == name)
        return last_enum_resolution.enumeration;
    structtype_lookup_result result;
    std::string error;
    const char *importers[] = {source, diag_current_source_name().c_str(),
                               diag_current_package_name().c_str()};
    const char *package = diag_current_package_name().c_str();
    for (const char *importer : importers) {
        if (!importer || !*importer)
            continue;
        if (structtype_lookup_type(importer, package, name, result, error) ==
                STRUCTTYPE_LOOKUP_FOUND &&
            result.kind == STRUCTTYPE_LOOKUP_ENUM) {
            last_enum_resolution.generation = generation;
            last_enum_resolution.source = source_text;
            last_enum_resolution.name = name;
            last_enum_resolution.enumeration = result.enumeration;
            return result.enumeration;
        }
    }
    return NULL;
}

bool resolve_qualified_literal_type(const char *source, const char *path,
                                    qualified_literal_type &out) {
    out = qualified_literal_type();
    if (!path || !*path)
        return false;

    out.structure = resolve_struct_for_value(source, path);
    if (out.structure)
        return true;

    std::string text(path);
    const std::size_t dot = text.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= text.size())
        return false;
    out.enum_path = text.substr(0, dot);
    out.variant_name = text.substr(dot + 1);
    out.enumeration =
        resolve_enum_for_value(source, out.enum_path.c_str());
    if (!out.enumeration)
        return false;
    out.variant_index =
        structtype_variant_index(out.enumeration, out.variant_name);
    return out.variant_index >= 0;
}

struct type_constraint any_type_constraint() {
    struct type_constraint type;
    type.kind = TYPE_ANY;
    type.name = NULL;
    type.source = NULL;
    type.nullable = false;
    type.arity = 0;
    type.display = NULL;
    type.detail = NULL;
    return type;
}

struct type_constraint copy_type_constraint(
    const struct type_constraint *type) {
    if (!type) return any_type_constraint();
    return *type;
}

static void collect_ast_generic_meta(
    struct generic_param *params, std::vector<std::string> &names,
    std::vector<std::string> &defaults,
    std::vector<std::string> &constraints) {
    for (struct generic_param *param = params; param;
         param = param->next) {
        if (!param->name || !*param->name)
            continue;
        names.push_back(param->name);
        defaults.push_back(
            param->default_type
                ? type_constraint_name(param->default_type)
                : std::string());
        constraints.push_back(
            generic_constraint_text(param->constraint));
    }
}

static ski::intrusive_ptr<function_def> field_default_from_code(
    const std::shared_ptr<function_code> &code,
    const std::shared_ptr<scope_t> &closure) {
    if (!code)
        return NULL;
    ski::intrusive_ptr<function_def> definition =
        ski::make_intrusive<function_def>();
    definition->code = code;
    definition->closure = closure;
    if (definition->closure && definition->closure->is_global)
        definition->closure.reset();
    return definition;
}

static ski::intrusive_ptr<function_def> make_field_default(
    struct ast *expr, const char *owner, const char *field,
    const std::shared_ptr<scope_t> &closure) {
    if (!expr)
        return NULL;

    std::shared_ptr<function_code> code(
        new function_code(), free_function_code);
    code->sl = NULL;
    code->nparams = 0;
    code->required_params = 0;
    code->name = std::string("<default ") +
                 (owner ? owner : "?") + "." +
                 (field ? field : "?") + ">";
    code->is_method = false;
    code->variadic = false;
    code->is_generator = false;
    code->def_line = expr->line;
    code->def_column = expr->column;
    code->package = diag_current_package_name();
    code->source = diag_current_source_name();
    set_function_body_ast(code.get(), newret(expr));
    return field_default_from_code(code, closure);
}

static bool check_field_default_names(
    struct ast *expr, const char *owner, const char *field,
    const std::vector<std::string> &forbidden) {
    if (!expr || forbidden.empty())
        return true;

    struct function_code code;
    code.sl = NULL;
    code.nparams = 0;
    code.required_params = 0;
    code.name = std::string("<default ") +
                (owner ? owner : "?") + "." +
                (field ? field : "?") + ">";
    code.package = diag_current_package_name();

    std::string error;
    const ski::source_compile::hooks &source_hooks =
        ski::source_compile::current();
    if (source_hooks.check_default_references &&
        !source_hooks.check_default_references(
            &code, expr, forbidden, code.package, error)) {
        yyerror("field %s default: %s",
                field ? field : "?", error.c_str());
        return false;
    }
    return true;
}

static struct value_t *eval_field_default(
    const field_def &field, const char *owner, const char *field_name) {    if (!field.default_value || !field.default_value->code) {
        yyerror("field %s of %s has no default value",
                field_name ? field_name : "?",
                owner ? owner : "?");
        return NULL;
    }

    struct func_value_t callee;
    callee.type = T_func;
    callee.def = field.default_value;
    struct value_t *value =
        call_value_args((struct value_t *)&callee, {});
    if (!value)
        return NULL;
    if (value->type == T_return || value->type == T_break ||
        value->type == T_continue) {
        yyerror("default value for field %s of %s cannot return control flow",
                field_name ? field_name : "?",
                owner ? owner : "?");
        freeval(value);
        return NULL;
    }
    return value;
}

/* Whether a type can be produced without an explicit initializer.  Explicit
 * field default expressions always count; implicit defaults recurse through
 * the field type.  Unresolved type variables stay permissive here; the
 * concrete instantiation is checked when a value is actually constructed. */
static bool type_node_has_default(
    const TypeNode *type, std::unordered_set<const type_def *> &active,
    int depth = 0) {
    if (!type || type->kind == TYPE_ANY || type->kind == TYPE_NULL ||
        type->kind == TYPE_VOID || type->kind == TYPE_VAR)
        return true;
    if (type->nullable || depth > 256)
        return type->nullable && depth <= 256;
    switch (type->kind) {
        case TYPE_ANY:
        case TYPE_NULL:
        case TYPE_VOID:
        case TYPE_VAR:
            return true;
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_NUMBER:
        case TYPE_BOOL:
        case TYPE_STRING:
        case TYPE_CHAR:
        case TYPE_BYTE:
        case TYPE_BYTES:
        case TYPE_LIST:
        case TYPE_DICT:
        case TYPE_DEQUE:
        case TYPE_HEAP:
        case TYPE_SET:
            return true;
        case TYPE_TENSOR:
        case TYPE_FUNCTION:
        case TYPE_BUILTIN:
        case TYPE_CALLABLE:
        case TYPE_REF:
        case TYPE_WEAK:
        case TYPE_TASK:
        case TYPE_GENERATOR:
        case TYPE_USERDATA:
        case TYPE_RESULT:
        case TYPE_ERROR:
        case TYPE_SOCKET:
        case TYPE_LISTENER:
        case TYPE_UDP_SOCKET:
        case TYPE_WEBSOCKET:
        case TYPE_STREAM:
        case TYPE_FILE:
        case TYPE_TCP_SOCKET:
        case TYPE_TCP_LISTENER:
        case TYPE_WORKER_POOL:
        case TYPE_WORKER_JOB:
        case TYPE_THREAD:
        case TYPE_THREAD_MESSAGE:
        case TYPE_THREAD_ENDPOINT:
        case TYPE_THREAD_POOL:
        case TYPE_THREAD_FUTURE:
        case TYPE_ENDPOINT:
        case TYPE_JOB:
        case TYPE_PROCESS:
        case TYPE_PROCESS_IO:
        case TYPE_PROCESS_PIPE:
        case TYPE_PROCESS_HANDLE:
        case TYPE_FS_WATCHER:
        case TYPE_SHARED:
        case TYPE_LOCKED:
        case TYPE_LOCKED_GUARD:
        case TYPE_INTERSECTION:
        case TYPE_INVALID:
            return false;
        case TYPE_PAIR:
        case TYPE_TUPLE:
            for (const TypeNode *arg : type->args) {
                if (!type_node_has_default(arg, active, depth + 1))
                    return false;
            }
            return true;
        case TYPE_UNION: {
            for (const TypeNode *member : type->args) {
                if (!member || member->kind == TYPE_NULL)
                    return true;
            }
            for (const TypeNode *member : type->args) {
                if (type_node_has_default(member, active, depth + 1))
                    return true;
            }
            return false;
        }
        case TYPE_NAMED: {
            structtype_lookup_result lookup;
            if (!lookup_named_type(type, lookup) || lookup.protocol)
                return false;
            const type_def *def =
                lookup.structure
                    ? static_cast<const type_def *>(lookup.structure)
                    : static_cast<const type_def *>(lookup.enumeration);
            if (!def || !active.insert(def).second)
                return false;
            TypeBindings bindings;
            for (std::size_t i = 0; i < def->generic_params.size() &&
                                    i < type->args.size();
                 ++i) {
                if (type->args[i])
                    bindings[def->generic_params[i]] = type->args[i];
            }
            auto field_defaults = [&](const std::vector<field_def> &fields) {
                for (const field_def &field : fields) {
                    if (field.default_value)
                        continue;
                    if (!field.implicit_default) {
                        active.erase(def);
                        return false;
                    }
                    const TypeNode *field_type =
                        type_from_constraint(&field.type);
                    if (!bindings.empty())
                        field_type = instantiate_type(field_type, bindings);
                    if (!type_node_has_default(field_type, active,
                                               depth + 1)) {
                        active.erase(def);
                        return false;
                    }
                }
                return true;
            };
            bool ok = true;
            if (lookup.structure) {
                ok = field_defaults(lookup.structure->fields);
            } else if (lookup.enumeration &&
                       !lookup.enumeration->variants.empty()) {
                ok = field_defaults(lookup.enumeration->variants[0].fields);
            } else {
                ok = false;
            }
            active.erase(def);
            return ok;
        }
    }
    return false;
}

static bool method_has_self(const struct symlist *sl) {
    return sl && sl->sym && sl->sym->name &&
           std::strcmp(sl->sym->name, "self") == 0;
}

static bool method_self_ok(struct symlist *sl, const char *owner,
                           const char *owner_source,
                           const char *method_name, std::string &error) {
    if (!method_has_self(sl)) {
        /* `impl Type { func new(...) }` is the type-level constructor. */
        if (method_name && std::strcmp(method_name, "new") == 0)
            return true;
        if (sl && sl->sym)
            error = "method first parameter must be self";
        else
            error = "method requires self";
        return false;
    }
    if (std::strcmp(sl->sym->name, "self") != 0 || sl->variadic) {
        error = "method first parameter must be self";
        return false;
    }
    if (sl->has_default) {
        error = "method self cannot have a default value";
        return false;
    }
    if (sl->inout_receiver && sl->type) {
        error = "&self cannot declare a type";
        return false;
    }
    if (sl->inout_receiver && owner) {
        struct type_constraint *named =
            new_named_type_constraint(owner, owner_source);
        sl->receiver_type_name = named->name;
        sl->receiver_type_source = named->source;
        free_type_constraint(named);
    }
    if (sl->type && sl->type->kind != TYPE_ANY) {
        if (sl->type->kind != TYPE_NAMED || !owner ||
            !sl->type->name || std::strcmp(sl->type->name, owner) != 0) {
            error = "method self has an invalid type";
            return false;
        }
    }
    return true;
}

static bool evaluate_method(struct struct_member *member, type_def *owner,
                            ski::intrusive_ptr<function_def> &out,
                            std::string &error) {
    out.reset();
#ifdef SKI_NO_SOURCE_FALLBACK
    yyerror("source method evaluation is not available in this runtime");
    struct value_t *value = nullptr;
#else
    struct value_t *value = eval(member->func);
#endif
    if (!value)
        return false;
    if (value->type != T_func) {
        error = "invalid method function";
        freeval(value);
        return false;
    }
    struct func_value_t *fv = (struct func_value_t *)value;
    out = fv->def;
    freeval(value);
    if (!out || !out->code) {
        error = "invalid method function";
        out.reset();
        return false;
    }
    const bool is_constructor = !method_has_self(out->code->sl);
    if (!method_self_ok(out->code->sl, owner ? owner->name.c_str() : NULL,
                        owner ? owner->source.c_str() : NULL,
                        member->name, error)) {
        out.reset();
        return false;
    }
    if (is_constructor && owner && owner->kind != TYPE_OWNER_STRUCT) {
        error = "constructor requires a struct type";
        out.reset();
        return false;
    }
    if (out->code->sl && out->code->sl->inout_receiver &&
        out->code->is_generator) {
        error = "&self methods cannot be generators";
        out.reset();
        return false;
    }
    if (out->code->sl && out->code->sl->inout_receiver && owner &&
        owner->kind != TYPE_OWNER_STRUCT) {
        error = "&self requires a struct type";
        out.reset();
        return false;
    }
    if (is_constructor && out->code->ret_type) {
        error = "constructor return type is implicit";
        out.reset();
        return false;
    }
    if (is_constructor && owner) {
        auto result = std::make_shared<type_constraint>();
        result->kind = TYPE_NAMED;
        result->name = owner->name.c_str();
        result->source = owner->source.c_str();
        out->code->ret_type = result;
    }
    out->code->is_method = !is_constructor;
    out->code->name = member->name;
    if (!is_constructor && owner) {
        out->code->method_owner_source = owner->source;
        out->code->method_owner_package = owner->package;
        out->code->method_owner_name = owner->name;
    }
    return true;
}

void eval_struct_decl(struct struct_node *s) {
    for (struct struct_member *m = s->members; m; m = m->next) {
        if (m->nodetype == 'm') {
            yyerror("methods must be declared in impl");
            return;
        }
    }

    std::string error;
    struct_def *def = NULL;
    if (!structtype_prepare_struct(
            s->source, diag_current_package_name().c_str(), s->module,
            s->name,
            s->exported != 0, def, error)) {
        yyerror("%s", error.c_str());
        return;
    }
    {
        std::vector<std::string> generic_params;
        std::vector<std::string> generic_defaults;
        std::vector<std::string> generic_constraints;
        collect_ast_generic_meta(s->generic_params, generic_params,
                                 generic_defaults, generic_constraints);
        structtype_set_generic_params(def, generic_params,
                                      generic_defaults,
                                      generic_constraints);
    }

    std::vector<std::string> forbidden;
    forbidden.push_back("self");
    for (struct struct_member *m = s->members; m; m = m->next) {
        if (m->nodetype == 'f' && m->name)
            forbidden.push_back(m->name);
    }

    std::vector<field_def> fields;
    std::unordered_set<const type_def *> default_active;
    default_active.insert(def);
    for (struct struct_member *m = s->members; m; m = m->next) {
        if (m->nodetype != 'f')
            continue;
        if (!validate_field_type_constraint(m->type)) {
            structtype_rollback_struct(def);
            return;
        }
        field_def field;
        field.name = m->name;
        field.type = copy_type_constraint(m->type);
        field.type_omitted = m->type_omitted;
        field.implicit_default = m->implicit_default;
        if (m->default_value) {
            if (!check_field_default_names(m->default_value, s->name,
                                           m->name, forbidden)) {
                structtype_rollback_struct(def);
                return;
            }
            field.has_default = true;
            field.default_value = make_field_default(
                m->default_value, s->name, m->name, current_scope());
            m->default_value = NULL;
        } else if (field.implicit_default) {
            field.has_default = type_node_has_default(
                type_from_constraint(m->type), default_active);
        }
        fields.push_back(field);
    }

    if (!structtype_finalize_struct(def, std::move(fields), error)) {
        yyerror("%s", error.c_str());
        structtype_rollback_struct(def);
        return;
    }
    if (!structtype_refresh_protocol_defaults(def, error)) {
        yyerror("%s", error.c_str());
    }
}

bool register_deferred_method(
    const char *source, const char *package, const char *type_name,
    const char *method_name,
    const std::shared_ptr<struct function_code> &code) {
    if (!type_name || !*type_name || !method_name || !*method_name || !code)
        return false;
    type_def *owner =
        find_declared_type(source, package, type_name);
    if (!owner || structtype_method(owner, method_name))
        return true;
    if (!method_has_self(code->sl))
        return false;
    code->is_method = true;
    code->name = method_name;
    if (owner) {
        code->method_owner_source = owner->source;
        code->method_owner_package = owner->package;
        code->method_owner_name = owner->name;
    }
    ski::intrusive_ptr<function_def> definition =
        ski::make_intrusive<function_def>();
    definition->code = code;
    std::string error;
    return structtype_add_method(owner, method_name, std::move(definition),
                                 error);
}

bool eval_impl_decl(struct impl_node *impl) {
    type_def *owner = find_declared_type(
        impl->source, diag_current_package_name().c_str(), impl->type_name);
    if (!owner) {
        yyerror("unknown type %s", impl->type_name);
        return false;
    }

    bool ok = true;
    for (struct struct_member *m = impl->methods; m; m = m->next) {
        if (m->nodetype != 'm')
            continue;
        ski::intrusive_ptr<function_def> code;
        std::string error;
        if (!evaluate_method(m, owner, code, error)) {
            if (!error.empty())
                yyerror("%s", error.c_str());
            ok = false;
            continue;
        }
        if (!structtype_add_method(owner, m->name, code, error)) {
            yyerror("%s", error.c_str());
            ok = false;
        }
    }

    if (!ok)
        return false;

    std::string error;
    if (!structtype_refresh_protocol_defaults(owner, error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    return true;
}

void eval_protocol_decl(struct protocol_node *t) {
    std::vector<method_sig> methods;
    std::vector<std::pair<std::string, ski::intrusive_ptr<function_def>>>
        defaults;
    for (struct protocol_method *m = t->methods; m; m = m->next) {
        struct symlist *params =
            m->func ? ((struct funcdef *)m->func)->sl : m->params;
        if (!params || std::strcmp(params->sym->name, "self") != 0) {
            yyerror("proto method %s must start with self", m->name);
            return;
        }
        if (params->type && params->type->kind != TYPE_ANY) {
            yyerror("proto method %s self must be untyped", m->name);
            return;
        }
        method_sig sig;
        sig.name = m->name;
        sig.inout_receiver = params->inout_receiver;
        for (struct symlist *p = params; p; p = p->next) {
            if (p->variadic) {
                yyerror("proto methods cannot be variadic");
                return;
            }
            if (p->has_default) {
                yyerror("proto method %s cannot have default parameter values",
                        m->name);
                return;
            }
            if (!validate_type_constraint(p->type))
                return;
            sig.params.push_back(copy_type_constraint(p->type));
        }
        sig.required_params = (int)sig.params.size();
        struct funcdef *default_func =
            m->func ? (struct funcdef *)m->func : NULL;
        struct type_constraint *declared_return =
            default_func && default_func->ret_type
                ? default_func->ret_type
                : m->ret_type;
        if (declared_return) {
            if (!validate_type_constraint(declared_return))
                return;
            sig.return_type =
                std::make_shared<struct type_constraint>(*declared_return);
        }
        if (m->has_default) {
#ifdef SKI_NO_SOURCE_FALLBACK
            yyerror("source method evaluation is not available in this runtime");
            struct value_t *value = nullptr;
#else
            struct value_t *value = eval(m->func);
#endif
            if (!value || value->type != T_func) {
                freeval(value);
                yyerror("invalid proto default method %s", m->name);
                return;
            }
            ski::intrusive_ptr<function_def> definition =
                ((struct func_value_t *)value)->def;
            freeval(value);
            if (!definition || !definition->code) {
                yyerror("invalid proto default method %s", m->name);
                return;
            }
            defaults.emplace_back(m->name, std::move(definition));
        }
        methods.push_back(std::move(sig));
    }

    std::string error;
    protocol_def *def = NULL;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_constraints;
    for (struct generic_param *param = t->generic_params; param;
         param = param->next) {
        if (param->name && *param->name)
            generic_params.push_back(param->name);
        generic_constraints.push_back(
            generic_constraint_text(param->constraint));
    }
    if (!structtype_create_protocol(
            t->source, diag_current_package_name().c_str(), t->module,
            t->name,
            t->exported != 0, std::move(methods), def, error,
            std::move(generic_params), std::move(generic_constraints))) {
        yyerror("%s", error.c_str());
        return;
    }
    for (auto &entry : defaults) {
        if (!structtype_add_protocol_default(def, entry.first,
                                          std::move(entry.second), error)) {
            yyerror("%s", error.c_str());
            return;
        }
    }

    if (!structtype_refresh_all_protocol_defaults(error)) {
        yyerror("%s", error.c_str());
    }
}

bool declare_struct_meta(
    const char *source, const char *package, const char *module,
    const char *name, bool exported,
    const std::vector<std::string> &generic_params,
    const std::vector<std::string> &generic_defaults,
    const std::vector<std::string> &generic_constraints,
    const std::vector<field_meta> &fields,
    const std::shared_ptr<scope_t> &closure, std::string &error) {
    struct_def *def = NULL;
    if (!structtype_prepare_struct(source, package, module, name, exported, def,
                                   error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    structtype_set_generic_params(def, generic_params, generic_defaults,
                                  generic_constraints);

    std::vector<field_def> declared_fields;
    std::unordered_set<const type_def *> default_active;
    default_active.insert(def);
    for (const auto &field : fields) {
        if (!validate_field_type_constraint(&field.type)) {
            structtype_rollback_struct(def);
            return false;
        }
        field_def declared;
        declared.name = field.name;
        declared.type = copy_type_constraint(&field.type);
        declared.type_omitted = field.type_omitted;
        declared.implicit_default = field.implicit_default;
        if (field.default_code) {
            declared.has_default = true;
            declared.default_value =
                field_default_from_code(field.default_code, closure);
        } else if (declared.implicit_default) {
            declared.has_default = type_node_has_default(
                type_from_constraint(&declared.type), default_active);
        }
        declared_fields.push_back(std::move(declared));
    }

    if (!structtype_finalize_struct(def, std::move(declared_fields),
                                    error)) {
        yyerror("%s", error.c_str());
        structtype_rollback_struct(def);
        return false;
    }
    if (!structtype_refresh_protocol_defaults(def, error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    return true;
}

bool declare_enum_meta(
    const char *source, const char *package, const char *module,
    const char *name, bool exported,
    const std::vector<std::string> &generic_params,
    const std::vector<std::string> &generic_defaults,
    const std::vector<std::string> &generic_constraints,
    const std::vector<variant_meta> &variants,
    const std::shared_ptr<scope_t> &closure, std::string &error) {
    enum_def *def = NULL;
    if (!structtype_prepare_enum(source, package, module, name, exported, def,
                                 error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    structtype_set_generic_params(def, generic_params, generic_defaults,
                                  generic_constraints);

    std::vector<variant_def> declared_variants;
    std::unordered_set<const type_def *> default_active;
    default_active.insert(def);
    for (const auto &variant : variants) {
        variant_def declared;
        declared.name = variant.name;
        for (const auto &field : variant.fields) {
            if (!validate_field_type_constraint(&field.type)) {
                structtype_rollback_enum(def);
                return false;
            }
            field_def declared_field;
            declared_field.name = field.name;
            declared_field.type = copy_type_constraint(&field.type);
            declared_field.type_omitted = field.type_omitted;
            declared_field.implicit_default = field.implicit_default;
            if (field.default_code) {
                declared_field.has_default = true;
                declared_field.default_value =
                    field_default_from_code(field.default_code, closure);
            } else if (declared_field.implicit_default) {
                declared_field.has_default = type_node_has_default(
                    type_from_constraint(&declared_field.type),
                    default_active);
            }
            declared.fields.push_back(std::move(declared_field));
        }
        declared_variants.push_back(std::move(declared));
    }

    if (!structtype_finalize_enum(def, std::move(declared_variants),
                                  error)) {
        yyerror("%s", error.c_str());
        structtype_rollback_enum(def);
        return false;
    }
    if (!structtype_refresh_protocol_defaults(def, error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    return true;
}

bool declare_protocol_meta(
    const char *source, const char *package, const char *module,
    const char *name, bool exported, const std::vector<protocol_method_meta> &methods,
    const std::vector<std::string> &generic_params,
    const std::vector<std::string> &generic_constraints,
    const std::shared_ptr<scope_t> &closure, std::string &error,
    const std::function<ski::intrusive_ptr<struct upvalue_cell>(
        const std::string &)> &capture_upvalue) {
    std::vector<method_sig> signatures;
    std::vector<std::pair<std::string, ski::intrusive_ptr<function_def>>>
        defaults;
    for (const protocol_method_meta &method : methods) {
        if (method.params.empty() ||
            method.params.front().name != "self") {
            yyerror("proto method %s must start with self",
                    method.name.c_str());
            return false;
        }
        if (method.params.front().type.kind != TYPE_ANY) {
            yyerror("proto method %s self must be untyped",
                    method.name.c_str());
            return false;
        }
        method_sig signature;
        signature.name = method.name;
        signature.inout_receiver =
            method.params.front().inout_receiver;
        for (const protocol_param_meta &param : method.params) {
            if (param.variadic) {
                yyerror("proto methods cannot be variadic");
                return false;
            }
            if (param.has_default) {
                yyerror("proto method %s cannot have default parameter "
                        "values", method.name.c_str());
                return false;
            }
            if (!validate_type_constraint(&param.type))
                return false;
            signature.params.push_back(
                copy_type_constraint(&param.type));
        }
        signature.required_params = (int)signature.params.size();
        if (method.return_type) {
            if (!validate_type_constraint(method.return_type.get()))
                return false;
            signature.return_type = method.return_type;
        }
        if (method.code) {
            std::string signature_error;
            if (!structtype_method_signature_matches(
                    signature, method.code.get(), generic_params,
                    signature_error)) {
                yyerror("%s", signature_error.c_str());
                return false;
            }
            ski::intrusive_ptr<function_def> definition =
                ski::make_intrusive<function_def>();
            definition->code = method.code;
            definition->closure = closure;
            if (capture_upvalue) {
                definition->upvalues.reserve(
                    method.code->upvalues.size());
                for (const std::string &captured : method.code->upvalues)
                    definition->upvalues.push_back(
                        capture_upvalue(captured));
            }
            defaults.emplace_back(method.name, std::move(definition));
        }
        signatures.push_back(std::move(signature));
    }

    protocol_def *def = NULL;
    if (!structtype_create_protocol(source, package, module, name, exported,
                                 std::move(signatures), def, error,
                                 generic_params, generic_constraints)) {
        yyerror("%s", error.c_str());
        return false;
    }
    for (auto &entry : defaults) {
        if (!structtype_add_protocol_default(def, entry.first,
                                          std::move(entry.second), error)) {
            yyerror("%s", error.c_str());
            return false;
        }
    }
    if (!structtype_refresh_all_protocol_defaults(error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    return true;
}

bool declare_impl_meta(
    const char *source, const char *package, const char *type_name,
    const std::vector<
        std::pair<std::string, std::shared_ptr<function_code>>> &methods,
    const std::shared_ptr<scope_t> &closure, std::string &error,
    const std::function<ski::intrusive_ptr<struct upvalue_cell>(
        const std::string &)> &capture_upvalue) {
    type_def *owner = find_declared_type(source, package, type_name);
    if (!owner) {
        yyerror("unknown type %s", type_name ? type_name : "");
        return false;
    }

    bool ok = true;
    for (const auto &method : methods) {
        ski::intrusive_ptr<function_def> definition =
            ski::make_intrusive<function_def>();
        definition->code = method.second;
        definition->closure = closure;
        if (capture_upvalue && method.second) {
            definition->upvalues.reserve(method.second->upvalues.size());
            for (const std::string &name : method.second->upvalues)
                definition->upvalues.push_back(capture_upvalue(name));
        }
        std::string method_error;
        const bool is_constructor =
            !method.second || !method_has_self(method.second->sl);
        if (!method.second ||
            !method_self_ok(method.second->sl, owner->name.c_str(),
                            owner->source.c_str(),
                            method.first.c_str(), method_error)) {
            yyerror("%s", method_error.c_str());
            ok = false;
            continue;
        }
        if (is_constructor && owner->kind != TYPE_OWNER_STRUCT) {
            yyerror("constructor requires a struct type");
            ok = false;
            continue;
        }
        if (method.second->sl && method.second->sl->inout_receiver &&
            method.second->is_generator) {
            yyerror("&self methods cannot be generators");
            ok = false;
            continue;
        }
        if (method.second->sl && method.second->sl->inout_receiver &&
            owner->kind != TYPE_OWNER_STRUCT) {
            yyerror("&self requires a struct type");
            ok = false;
            continue;
        }
        if (is_constructor && method.second->ret_type) {
            yyerror("constructor return type is implicit");
            ok = false;
            continue;
        }
        if (is_constructor) {
            auto result = std::make_shared<type_constraint>();
            result->kind = TYPE_NAMED;
            result->name = owner->name.c_str();
            result->source = owner->source.c_str();
            method.second->ret_type = result;
        }
        method.second->is_method = !is_constructor;
        method.second->name = method.first;
        if (!is_constructor) {
            method.second->method_owner_source = owner->source;
            method.second->method_owner_package = owner->package;
            method.second->method_owner_name = owner->name;
        }
        if (!structtype_add_method(owner, method.first, definition,
                                   method_error)) {
            yyerror("%s", method_error.c_str());
            ok = false;
        }
    }

    if (!ok)
        return false;

    if (!structtype_refresh_protocol_defaults(owner, error)) {
        yyerror("%s", error.c_str());
        return false;
    }
    return true;
}

struct struct_init_entry {
    /* Non-owning pointer into the literal AST or call descriptor names. */
    const char *name;
    value_t *value;
    bool spread;
};

static void free_struct_init_entries(struct_init_entry *entries,
                                     size_t count) {
    if (!entries)
        return;
    for (size_t i = 0; i < count; ++i) {
        freeval(entries[i].value);
        entries[i].value = NULL;
    }
}

static void free_struct_init_entries(
    std::vector<struct_init_entry> &entries) {
    free_struct_init_entries(entries.data(), entries.size());
    entries.clear();
}

namespace {

/* Scopes the generic parameters of a struct/enum literal to its own type
 * arguments, so field types named T resolve against the literal's
 * instantiation instead of a caller's same-named parameter. */
struct type_args_frame {
    bool pushed = false;
    type_args_frame(
        const std::vector<std::string> &params,
        const std::vector<std::shared_ptr<const struct type_constraint>>
            &args) {
        if (!args.empty())
            pushed = type_env_push_type_args(params, args);
    }
    ~type_args_frame() {
        if (pushed)
            type_env_pop();
    }
    type_args_frame(const type_args_frame &) = delete;
    type_args_frame &operator=(const type_args_frame &) = delete;
};

} // namespace

static std::shared_ptr<const struct type_constraint>
type_constraint_from_type_node(const TypeNode *node) {
    struct type_constraint *built = nullptr;
    if (node)
        built = ski::typecheck::type_constraint_from_node(node);
    if (!built)
        return std::make_shared<const struct type_constraint>(
            any_type_constraint());
    return std::shared_ptr<const struct type_constraint>(
        built, [](const struct type_constraint *type) {
            free_type_constraint(const_cast<struct type_constraint *>(type));
        });
}

static std::vector<std::shared_ptr<const struct type_constraint>>
type_args_from_nodes(const std::vector<const TypeNode *> &nodes) {
    std::vector<std::shared_ptr<const struct type_constraint>> args;
    args.reserve(nodes.size());
    for (const TypeNode *node : nodes)
        args.push_back(type_constraint_from_type_node(node));
    return args;
}

/* Fill omitted trailing generic arguments from declared default type
 * parameters.  This runs at runtime as well as in the checker so generic
 * defaults remain valid with SKI_TYPECHECK=off or for erased values. */
static std::vector<std::shared_ptr<const struct type_constraint>>
fill_generic_type_defaults(
    const type_def *def,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &provided) {
    if (!def || def->generic_params.empty())
        return provided;
    const std::size_t count =
        std::min(def->generic_params.size(), def->generic_defaults.size());
    const std::size_t total = def->generic_params.size();
    std::vector<std::shared_ptr<const struct type_constraint>> out(total);
    TypeBindings bindings;
    for (std::size_t i = 0; i < total; ++i) {
        std::shared_ptr<const struct type_constraint> arg =
            i < provided.size() ? provided[i] : nullptr;
        if (!arg && i < count && !def->generic_defaults[i].empty()) {
            std::unordered_set<std::string> vars(
                def->generic_params.begin(), def->generic_params.end());
            std::vector<struct type_constraint *> parsed;
            std::string error;
            if (ski::typecheck::parse_type_list_text(
                    def->generic_defaults[i], def->source.c_str(), parsed,
                    error, true, &vars) &&
                parsed.size() == 1 && parsed[0]) {
                const TypeNode *node = type_from_constraint(parsed[0]);
                if (!bindings.empty())
                    node = instantiate_type(node, bindings);
                arg = type_constraint_from_type_node(node);
            }
            for (struct type_constraint *item : parsed)
                free_type_constraint(item);
        }
        if (!arg)
            arg = type_constraint_from_type_node(nullptr);
        out[i] = arg;
        if (arg)
            bindings[def->generic_params[i]] =
                type_from_constraint(arg.get());
    }
    return out;
}

static const TypeNode *resolved_type_node(
    const struct type_constraint *type) {
    struct type_constraint storage{};
    const struct type_constraint *resolved =
        runtime_resolve_constraint(type, storage);
    return type_from_constraint(resolved ? resolved : type);
}

namespace {

struct default_build_context {
    std::unordered_set<const type_def *> active;
    int depth = 0;
};

static value_t *build_default_value_node(
    const TypeNode *type, default_build_context &context);

static value_t *build_default_struct_value(
    struct_def *def, const std::vector<const TypeNode *> &arg_nodes,
    default_build_context &context) {
    if (!def || context.depth > 256 || !context.active.insert(def).second)
        return NULL;
    context.depth++;
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        fill_generic_type_defaults(def, type_args_from_nodes(arg_nodes));
    {
        type_args_frame frame(def->generic_params, type_args);
        std::shared_ptr<struct_payload> payload = make_struct_payload();
        payload->fields.resize(def->fields.size(), NULL);
        bool ok = true;
        for (std::size_t i = 0; i < def->fields.size(); ++i) {
            const field_def &field = def->fields[i];
            value_t *value = NULL;
            if (field.default_value) {
                value = eval_field_default(field, def->name.c_str(),
                                           field.name.c_str());
            } else if (field.implicit_default) {
                const TypeNode *field_type = resolved_type_node(&field.type);
                value = build_default_value_node(field_type, context);
            }
            if (!value) {
                ok = false;
                break;
            }
            value = coerce_store_value(&field.type, NULL, value);
            if (!value) {
                ok = false;
                break;
            }
            if (!type_constraint_matches(&field.type, value)) {
                yyerror("field %s of %s expects %s, got %s",
                        field.name.c_str(), def->name.c_str(),
                        type_constraint_name(&field.type),
                        typename_of(value));
                freeval(value);
                ok = false;
                break;
            }
            value_thaw_for_store(value);
            payload->fields[i] = value;
        }
        context.depth--;
        context.active.erase(def);
        if (!ok)
            return NULL;
        value_t *built = newstructval(def, std::move(payload));
        if (!type_args.empty()) {
            const struct type_instance *instance =
                structtype_intern_instance(def, type_args);
            if (built->type == T_struct)
                ((struct struct_value_t *)built)->instance = instance;
            else if (is_ref_like_value(built))
                ref_set_instance(built, instance);
        }
        return built;
    }
}

static value_t *build_default_enum_value(
    enum_def *def, const std::vector<const TypeNode *> &arg_nodes,
    default_build_context &context) {
    if (!def || context.depth > 256 || def->variants.empty() ||
        !context.active.insert(def).second)
        return NULL;
    context.depth++;
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        fill_generic_type_defaults(def, type_args_from_nodes(arg_nodes));
    {
        type_args_frame frame(def->generic_params, type_args);
        const variant_def &variant = def->variants[0];
        std::shared_ptr<struct_payload> payload = make_struct_payload();
        payload->fields.resize(variant.fields.size(), NULL);
        bool ok = true;
        for (std::size_t i = 0; i < variant.fields.size(); ++i) {
            const field_def &field = variant.fields[i];
            value_t *value = NULL;
            if (field.default_value) {
                value = eval_field_default(field, def->name.c_str(),
                                           field.name.c_str());
            } else if (field.implicit_default) {
                const TypeNode *field_type = resolved_type_node(&field.type);
                value = build_default_value_node(field_type, context);
            }
            if (!value) {
                ok = false;
                break;
            }
            value = coerce_store_value(&field.type, NULL, value);
            if (!value) {
                ok = false;
                break;
            }
            if (!type_constraint_matches(&field.type, value)) {
                yyerror("field %s of %s.%s expects %s, got %s",
                        field.name.c_str(), def->name.c_str(),
                        variant.name.c_str(),
                        type_constraint_name(&field.type),
                        typename_of(value));
                freeval(value);
                ok = false;
                break;
            }
            value_thaw_for_store(value);
            payload->fields[i] = value;
        }
        context.depth--;
        context.active.erase(def);
        if (!ok)
            return NULL;
        value_t *built = newenumval(def, 0, std::move(payload));
        if (!type_args.empty()) {
            const struct type_instance *instance =
                structtype_intern_instance(def, type_args);
            if (built->type == T_enum)
                ((struct enum_value_t *)built)->instance = instance;
        }
        return built;
    }
}

static value_t *build_default_value_node(
    const TypeNode *type, default_build_context &context) {
    if (!type)
        return newnull();
    if (type->nullable)
        return newnull();
    switch (type->kind) {
        case TYPE_INT:
        case TYPE_NUMBER:
            return newintval(0);
        case TYPE_FLOAT:
            return newfloatval(0.0);
        case TYPE_BOOL:
            return newboolval(false);
        case TYPE_STRING:
            return newstrval("");
        case TYPE_CHAR:
            return newcharval(0);
        case TYPE_BYTE:
            return newbyteval(0);
        case TYPE_BYTES:
            return newbytesval(std::string());
        case TYPE_LIST:
            return (struct value_t *)newlistval();
        case TYPE_DICT:
            return (struct value_t *)newdictval();
        case TYPE_DEQUE:
            return (struct value_t *)newdequeval();
        case TYPE_SET:
            return (struct value_t *)newsetval();
        case TYPE_HEAP:
            return (struct value_t *)newheapval(newnull());
        case TYPE_ANY:
        case TYPE_NULL:
        case TYPE_VOID:
        case TYPE_VAR:
            return newnull();
        case TYPE_UNION: {
            for (const TypeNode *member : type->args) {
                if (!member || member->kind == TYPE_NULL)
                    return newnull();
            }
            for (const TypeNode *member : type->args) {
                if (value_t *value =
                        build_default_value_node(member, context))
                    return value;
            }
            return NULL;
        }
        case TYPE_PAIR:
        case TYPE_TUPLE: {
            struct list_value_t *tuple = newtupleval();
            for (const TypeNode *arg : type->args) {
                value_t *item = build_default_value_node(arg, context);
                if (!item) {
                    freeval((struct value_t *)tuple);
                    return NULL;
                }
                tuple->payload->items.push_back(item);
            }
            return (struct value_t *)tuple;
        }
        case TYPE_NAMED: {
            structtype_lookup_result lookup;
            if (!lookup_named_type(type, lookup) || lookup.protocol)
                return NULL;
            if (lookup.structure)
                return build_default_struct_value(
                    lookup.structure, type->args, context);
            if (lookup.enumeration)
                return build_default_enum_value(
                    lookup.enumeration, type->args, context);
            return NULL;
        }
        default:
            /* tensor, functions, refs/weak, tasks/generators, handles,
             * result/error, intersections and invalid types have no natural
             * default instance. */
            return NULL;
    }
}

static value_t *build_default_value(const struct type_constraint *type) {
    if (!type)
        return newnull();
    struct type_constraint storage{};
    const struct type_constraint *resolved =
        runtime_resolve_constraint(type, storage);
    default_build_context context;
    return build_default_value_node(
        type_from_constraint(resolved ? resolved : type), context);
}

} // namespace

void install_default_value_builder() {
    set_default_value_builder(&build_default_value);
}

namespace {
struct default_value_builder_installer {
    default_value_builder_installer() { install_default_value_builder(); }
};
default_value_builder_installer g_default_value_builder_installer;
} // namespace

static value_t *build_struct_from_entries(
    struct_def *def, struct_init_entry *entries, size_t count,
    bool is_ref = false,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args = {}) {
    if (!def) {
        free_struct_init_entries(entries, count);
        return NULL;
    }
    std::vector<std::shared_ptr<const struct type_constraint>>
        resolved_type_args = fill_generic_type_defaults(def, type_args);
    type_args_frame type_frame(def->generic_params, resolved_type_args);
    default_build_context default_context;

    std::shared_ptr<struct_payload> payload =
        make_struct_payload();
    payload->fields.resize(def->fields.size(), NULL);
    SmallBoolSet filled(def->fields.size());
    SmallBoolSet explicit_seen(def->fields.size());
    struct value_t *spread_value = NULL;
    bool ok = true;

    for (size_t i = 0; i < count; ++i) {
        struct_init_entry &entry = entries[i];
        if (entry.spread) {
            if (i != 0) {
                yyerror("struct spread must come first");
                ok = false;
                continue;
            }
            if (spread_value) {
                yyerror("struct literal has multiple spread values");
                ok = false;
                continue;
            }
            struct value_t *value = entry.value;
            entry.value = NULL;
            if (!value) {
                ok = false;
                continue;
            }
            if (value->type != T_struct) {
                yyerror("struct spread expects a struct, got %s",
                        typename_of(value));
                freeval(value);
                ok = false;
                continue;
            }
            struct struct_value_t *source = (struct struct_value_t *)value;
            if (source->def != def) {
                yyerror("struct spread expects %s, got %s",
                        def->name.c_str(),
                        source->def ? source->def->name.c_str()
                                    : typename_of(value));
                freeval(value);
                ok = false;
                continue;
            }
            if (!source->payload ||
                source->payload->fields.size() != def->fields.size()) {
                yyerror("invalid struct spread value");
                freeval(value);
                ok = false;
                continue;
            }
            spread_value = value;
            for (size_t k = 0; k < def->fields.size(); ++k) {
                if (payload->fields[k])
                    freeval(payload->fields[k]);
                payload->fields[k] = dupval(source->payload->fields[k]);
                value_thaw_for_store(payload->fields[k]);
                filled.set(k);
            }
            continue;
        }

        int index = structtype_field_index(def, entry.name);
        if (index < 0) {
            yyerror("unknown field %s in %s", entry.name,
                    def->name.c_str());
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        if (explicit_seen.test((size_t)index)) {
            yyerror("field %s repeated in %s", entry.name,
                    def->name.c_str());
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        explicit_seen.set((size_t)index);
        if (entry.value)
            entry.value = coerce_store_value(
                &def->fields[(size_t)index].type, NULL, entry.value);
        if (!entry.value ||
            !type_constraint_matches(&def->fields[(size_t)index].type,
                                     entry.value)) {
            if (entry.value) {
                yyerror("field %s of %s expects %s, got %s",
                        entry.name, def->name.c_str(),
                        type_constraint_name(
                            &def->fields[(size_t)index].type),
                        typename_of(entry.value));
            }
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        if (payload->fields[(size_t)index])
            freeval(payload->fields[(size_t)index]);
        value_thaw_for_store(entry.value);
        payload->fields[(size_t)index] = entry.value;
        entry.value = NULL;
        filled.set((size_t)index);
    }

    if (spread_value)
        freeval(spread_value);

    if (ok) {
        for (size_t i = 0; i < filled.size(); ++i) {
            if (filled.test(i) || explicit_seen.test(i))
                continue;
            const field_def &field = def->fields[i];
            if (!field.has_default && !field.implicit_default) {
                yyerror("field %s of %s is required",
                        field.name.c_str(), def->name.c_str());
                ok = false;
                continue;
            }
            struct value_t *value = NULL;
            if (field.default_value) {
                value = eval_field_default(
                    field, def->name.c_str(), field.name.c_str());
            } else if (field.implicit_default) {
                const TypeNode *field_type = resolved_type_node(&field.type);
                value = build_default_value_node(field_type,
                                                 default_context);
                if (!value) {
                    yyerror("field %s of %s is required",
                            field.name.c_str(), def->name.c_str());
                }
            }
            if (!value) {
                ok = false;
                break;
            }
            value = coerce_store_value(&field.type, NULL, value);
            if (!value) {
                ok = false;
                break;
            }
            if (!type_constraint_matches(&field.type, value)) {
                yyerror("field %s of %s expects %s, got %s",
                        field.name.c_str(), def->name.c_str(),
                        type_constraint_name(&field.type),
                        typename_of(value));
                freeval(value);
                ok = false;
                break;
            }
            value_thaw_for_store(value);
            payload->fields[i] = value;
            filled.set(i);
        }
    }

    if (!ok) {
        free_struct_init_entries(entries, count);
        return NULL;
    }
    value_t *built = is_ref ? new_ref_value(def, payload)
                            : newstructval(def, payload);
    if (!resolved_type_args.empty())
        attach_type_instance(built, resolved_type_args);
    return built;
}

static std::vector<std::shared_ptr<const struct type_constraint>>
instance_args_from(struct generic_type_arg *args) {
    std::vector<std::shared_ptr<const struct type_constraint>> out;
    for (struct generic_type_arg *arg = args; arg; arg = arg->next) {
        if (arg->type)
            out.push_back(
                std::make_shared<const struct type_constraint>(*arg->type));
        else
            out.push_back(std::make_shared<const struct type_constraint>(
                any_type_constraint()));
    }
    return out;
}


bool type_constraint_has_default(const struct type_constraint *type) {
    std::unordered_set<const type_def *> active;
    return type_node_has_default(type_from_constraint(type), active);
}

struct value_t *eval_struct_lit(struct struct_lit_node *lit) {
    struct_def *def = nullptr;
    qualified_literal_type qualified;
    if (lit->qualified) {
        if (!resolve_qualified_literal_type(lit->source, lit->name,
                                            qualified)) {
            yyerror("unknown type or variant %s", lit->name);
            return NULL;
        }
        def = qualified.structure;
    } else {
        def = resolve_struct_for_value(lit->source, lit->name);
    }
    if (!def && !qualified.enumeration) {
        yyerror("unknown struct type %s", lit->name);
        return NULL;
    }

    std::vector<struct_init_entry> entries;
    for (struct struct_init *init = lit->fields; init; init = init->next) {
#ifdef SKI_NO_SOURCE_FALLBACK
        yyerror("source struct initialization is not available in this runtime");
        struct value_t *value = nullptr;
#else
        struct value_t *value = eval(init->value);
#endif
        if (!value) {
            free_struct_init_entries(entries);
            return NULL;
        }
        struct_init_entry entry;
        entry.name = init->name ? init->name : "";
        entry.value = value;
        entry.spread = init->name == NULL;
        entries.push_back(std::move(entry));
    }
    if (qualified.enumeration) {
        std::vector<std::pair<std::string, value_t *>> fields;
        std::vector<bool> spread;
        fields.reserve(entries.size());
        spread.reserve(entries.size());
        for (struct_init_entry &entry : entries) {
            fields.emplace_back(entry.name, entry.value);
            spread.push_back(entry.spread);
            entry.value = NULL;
        }
        std::vector<std::shared_ptr<const struct type_constraint>>
            generic_args;
        struct generic_type_arg *instance_args =
            lit->type_args ? lit->type_args : lit->inferred_type_args;
        if (instance_args)
            generic_args = instance_args_from(instance_args);
        generic_args =
            runtime_resolve_type_args(generic_args);
        value_t *built = build_enum_value(
            qualified.enumeration->source.c_str(),
            qualified.enumeration->name.c_str(),
            qualified.variant_name.c_str(), fields, spread, generic_args);
        if (built && !generic_args.empty() && built->type == T_enum)
            ((struct enum_value_t *)built)->instance =
                structtype_intern_instance(qualified.enumeration,
                                           std::move(generic_args));
        return built;
    }
    std::vector<std::shared_ptr<const struct type_constraint>> generic_args;
    struct generic_type_arg *instance_args =
        lit->type_args ? lit->type_args : lit->inferred_type_args;
    if (instance_args)
        generic_args = instance_args_from(instance_args);
    generic_args = runtime_resolve_type_args(generic_args);
    value_t *built = build_struct_from_entries(
        def, entries.data(), entries.size(), lit->is_ref, generic_args);
    if (built && !generic_args.empty()) {
        const struct type_instance *instance =
            structtype_intern_instance(def, std::move(generic_args));
        if (built->type == T_struct)
            ((struct struct_value_t *)built)->instance = instance;
        else if (is_ref_like_value(built))
            ref_set_instance(built, instance);
    }
    return built;
}

static void free_constructed_fields(
    std::vector<std::pair<std::string, value_t *>> &fields) {
    for (auto &field : fields)
        freeval(field.second);
    fields.clear();
}

value_t *build_struct_value(
    const char *source, const char *name,
    std::vector<std::pair<std::string, value_t *>> &fields,
    const std::vector<bool> &spread, bool is_ref,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args) {
    struct_def *def = resolve_struct_for_value(source, name);
    if (!def) {
        qualified_literal_type qualified;
        if (resolve_qualified_literal_type(source, name, qualified) &&
            qualified.enumeration) {
            return build_enum_value(
                qualified.enumeration->source.c_str(),
                qualified.enumeration->name.c_str(),
                qualified.variant_name.c_str(), fields, spread, type_args);
        }
        yyerror("unknown struct type %s", name ? name : "");
        free_constructed_fields(fields);
        return NULL;
    }

    std::vector<struct_init_entry> entries;
    entries.reserve(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
        struct_init_entry entry;
        entry.name = fields[i].first.c_str();
        entry.value = fields[i].second;
        entry.spread = i < spread.size() && spread[i];
        fields[i].second = NULL;
        entries.push_back(std::move(entry));
    }
    /* Keep vector storage (and field-name strings) alive while entries refer
     * to the names; values were transferred above. */
    value_t *result = build_struct_from_entries(
        def, entries.data(), entries.size(), is_ref, type_args);
    fields.clear();
    return result;
}

static value_t *build_enum_from_entries(
    enum_def *def, int variant_index,
    struct_init_entry *entries, size_t entry_count,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args = {}) {
    if (!def || variant_index < 0 ||
        (size_t)variant_index >= def->variants.size()) {
        free_struct_init_entries(entries, entry_count);
        return NULL;
    }
    std::vector<std::shared_ptr<const struct type_constraint>>
        resolved_type_args = fill_generic_type_defaults(def, type_args);
    type_args_frame type_frame(def->generic_params, resolved_type_args);
    default_build_context default_context;
    const variant_def &variant = def->variants[(size_t)variant_index];
    std::string owner = def->name + "::" + variant.name;

    std::shared_ptr<struct_payload> payload =
        make_struct_payload();
    payload->fields.resize(variant.fields.size(), NULL);
    SmallBoolSet filled(variant.fields.size());
    SmallBoolSet explicit_seen(variant.fields.size());
    bool ok = true;

    for (size_t entry_index = 0; entry_index < entry_count;
         ++entry_index) {
        struct_init_entry &entry = entries[entry_index];
        if (entry.spread) {
            yyerror("copy-with is only supported for structs");
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        int index =
            structtype_variant_field_index(&variant, entry.name);
        if (index < 0) {
            yyerror("unknown field %s in %s.%s", entry.name,
                    def->name.c_str(), variant.name.c_str());
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        if (explicit_seen.test((size_t)index)) {
            yyerror("field %s repeated in %s.%s", entry.name,
                    def->name.c_str(), variant.name.c_str());
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        explicit_seen.set((size_t)index);
        if (entry.value)
            entry.value = coerce_store_value(
                &variant.fields[(size_t)index].type, NULL, entry.value);
        if (!entry.value ||
            !type_constraint_matches(&variant.fields[(size_t)index].type,
                                     entry.value)) {
            if (entry.value) {
                yyerror("field %s of %s.%s expects %s, got %s",
                        entry.name, def->name.c_str(),
                        variant.name.c_str(),
                        type_constraint_name(
                            &variant.fields[(size_t)index].type),
                        typename_of(entry.value));
            }
            freeval(entry.value);
            entry.value = NULL;
            ok = false;
            continue;
        }
        value_thaw_for_store(entry.value);
        payload->fields[(size_t)index] = entry.value;
        entry.value = NULL;
        filled.set((size_t)index);
    }

    if (ok) {
        for (size_t i = 0; i < filled.size(); ++i) {
            if (filled.test(i) || explicit_seen.test(i))
                continue;
            const field_def &field = variant.fields[i];
            if (!field.has_default && !field.implicit_default) {
                yyerror("field %s of %s.%s is required",
                        field.name.c_str(), def->name.c_str(),
                        variant.name.c_str());
                ok = false;
                continue;
            }
            struct value_t *value = NULL;
            if (field.default_value) {
                value = eval_field_default(field, owner.c_str(),
                                           field.name.c_str());
            } else if (field.implicit_default) {
                const TypeNode *field_type = resolved_type_node(&field.type);
                value = build_default_value_node(field_type,
                                                 default_context);
                if (!value) {
                    yyerror("field %s of %s.%s is required",
                            field.name.c_str(), def->name.c_str(),
                            variant.name.c_str());
                }
            }
            if (!value) {
                ok = false;
                break;
            }
            value = coerce_store_value(&field.type, NULL, value);
            if (!value) {
                ok = false;
                break;
            }
            if (!type_constraint_matches(&field.type, value)) {
                yyerror("field %s of %s.%s expects %s, got %s",
                        field.name.c_str(), def->name.c_str(),
                        variant.name.c_str(),
                        type_constraint_name(&field.type),
                        typename_of(value));
                freeval(value);
                ok = false;
                break;
            }
            value_thaw_for_store(value);
            payload->fields[i] = value;
            filled.set(i);
        }
    }

    if (!ok) {
        free_struct_init_entries(entries, entry_count);
        return NULL;
    }
    value_t *built = newenumval(def, variant_index, payload);
    if (!resolved_type_args.empty())
        attach_type_instance(built, resolved_type_args);
    return built;
}

value_t *build_enum_value(
    const char *source, const char *name, const char *variant_name,
    std::vector<std::pair<std::string, value_t *>> &fields,
    const std::vector<bool> &spread,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args) {
    enum_def *def = resolve_enum_for_value(source, name);
    if (!def) {
        yyerror("unknown enum type %s", name ? name : "");
        free_constructed_fields(fields);
        return NULL;
    }

    int variant_index =
        structtype_variant_index(def, variant_name ? variant_name : "");
    if (variant_index < 0) {
        yyerror("unknown enum variant %s.%s", def->name.c_str(),
                variant_name ? variant_name : "");
        free_constructed_fields(fields);
        return NULL;
    }

    std::vector<struct_init_entry> entries;
    entries.reserve(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
        struct_init_entry entry;
        entry.name = fields[i].first.c_str();
        entry.value = fields[i].second;
        entry.spread = i < spread.size() && spread[i];
        fields[i].second = NULL;
        entries.push_back(std::move(entry));
    }
    /* Keep field-name strings alive until the constructor has consumed the
     * entries, which only borrow the names. */
    value_t *result = build_enum_from_entries(
        def, variant_index, entries.data(), entries.size(), type_args);
    fields.clear();
    return result;
}

static void free_constructed_values(value_t **values, size_t count) {
    if (!values)
        return;
    for (size_t i = 0; i < count; ++i) {
        freeval(values[i]);
        values[i] = nullptr;
    }
}

static bool struct_fast_field_matches(const struct type_constraint &type,
                                      const struct value_t *value) {
    if (!value || type.nullable)
        return false;
    switch (type.kind) {
        case TYPE_INT: return value->type == T_int;
        case TYPE_FLOAT: return value->type == T_float;
        case TYPE_BOOL: return value->type == T_bool;
        case TYPE_CHAR: return value->type == T_char;
        case TYPE_BYTE: return value->type == T_byte;
        case TYPE_STRING: return value->type == T_string;
        default: return false;
    }
}

value_t *build_struct_value_fields(
    const char *source, const char *name,
    const std::vector<std::string> &field_names, value_t **field_values,
    const std::vector<bool> &spread, bool is_ref,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args) {
    struct_def *def = resolve_struct_for_value(source, name);
    if (!def) {
        qualified_literal_type qualified;
        if (resolve_qualified_literal_type(source, name, qualified) &&
            qualified.enumeration) {
            return build_enum_value_fields(
                qualified.enumeration->source.c_str(),
                qualified.enumeration->name.c_str(),
                qualified.variant_name.c_str(), field_names, field_values,
                spread, type_args);
        }
        yyerror("unknown struct type %s", name ? name : "");
        free_constructed_values(field_values, field_names.size());
        return NULL;
    }
    const size_t count = field_names.size();
    /* Common AOT/VM literal shape: non-generic, non-ref, no spread, every
     * field supplied once in declaration order with already matching scalar
     * values.  Skip entry staging, field-name lookup, bool sets, coercion and
     * default resolution. */
    if (!is_ref && type_args.empty() && def->generic_params.empty() &&
        field_values && count == def->fields.size()) {
        bool fast = true;
        for (size_t i = 0; i < count; ++i) {
            if ((i < spread.size() && spread[i]) ||
                field_names[i] != def->fields[i].name ||
                !struct_fast_field_matches(def->fields[i].type,
                                           field_values[i])) {
                fast = false;
                break;
            }
        }
        if (fast) {
            std::shared_ptr<struct_payload> payload =
                make_struct_payload();
            payload->fields.resize(count);
            for (size_t i = 0; i < count; ++i) {
                payload->fields[i] = field_values[i];
                field_values[i] = nullptr;
            }
            return newstructval(def, payload);
        }
    }
    struct_init_entry inline_entries[8];
    std::vector<struct_init_entry> heap_entries;
    struct_init_entry *entries = inline_entries;
    if (count > 8) {
        heap_entries.resize(count);
        entries = heap_entries.data();
    }
    for (size_t i = 0; i < count; ++i) {
        entries[i].name = field_names[i].c_str();
        entries[i].value = field_values ? field_values[i] : NULL;
        entries[i].spread = i < spread.size() && spread[i];
        if (field_values)
            field_values[i] = NULL;
    }
    return build_struct_from_entries(def, entries, count, is_ref, type_args);
}

value_t *build_enum_value_fields(
    const char *source, const char *name, const char *variant_name,
    const std::vector<std::string> &field_names, value_t **field_values,
    const std::vector<bool> &spread,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &type_args) {
    enum_def *def = resolve_enum_for_value(source, name);
    if (!def) {
        yyerror("unknown enum type %s", name ? name : "");
        free_constructed_values(field_values, field_names.size());
        return NULL;
    }
    int variant_index =
        structtype_variant_index(def, variant_name ? variant_name : "");
    if (variant_index < 0) {
        yyerror("unknown enum variant %s.%s", def->name.c_str(),
                variant_name ? variant_name : "");
        free_constructed_values(field_values, field_names.size());
        return NULL;
    }
    const size_t count = field_names.size();
    struct_init_entry inline_entries[8];
    std::vector<struct_init_entry> heap_entries;
    struct_init_entry *entries = inline_entries;
    if (count > 8) {
        heap_entries.resize(count);
        entries = heap_entries.data();
    }
    for (size_t i = 0; i < count; ++i) {
        entries[i].name = field_names[i].c_str();
        entries[i].value = field_values ? field_values[i] : NULL;
        entries[i].spread = i < spread.size() && spread[i];
        if (field_values)
            field_values[i] = NULL;
    }
    return build_enum_from_entries(def, variant_index, entries, count,
                                   type_args);
}

void eval_enum_decl(struct enum_node *e) {
    std::string error;
    enum_def *def = NULL;
    if (!structtype_prepare_enum(
            e->source, diag_current_package_name().c_str(), e->module,
            e->name,
            e->exported != 0, def, error)) {
        yyerror("%s", error.c_str());
        return;
    }
    {
        std::vector<std::string> generic_params;
        std::vector<std::string> generic_defaults;
        std::vector<std::string> generic_constraints;
        collect_ast_generic_meta(e->generic_params, generic_params,
                                 generic_defaults, generic_constraints);
        structtype_set_generic_params(def, generic_params,
                                      generic_defaults,
                                      generic_constraints);
    }

    std::vector<std::string> forbidden;
    forbidden.push_back("self");
    for (struct enum_variant *v = e->variants; v; v = v->next) {
        for (struct struct_member *m = v->fields; m; m = m->next) {
            if (m->nodetype == 'f' && m->name)
                forbidden.push_back(m->name);
        }
    }

    std::vector<variant_def> variants;
    std::unordered_set<const type_def *> default_active;
    default_active.insert(def);
    for (struct enum_variant *v = e->variants; v; v = v->next) {
        variant_def variant;
        variant.name = v->name;
        for (struct struct_member *m = v->fields; m; m = m->next) {
            if (m->nodetype != 'f')
                continue;
            if (!validate_field_type_constraint(m->type)) {
                structtype_rollback_enum(def);
                return;
            }
            field_def field;
            field.name = m->name;
            field.type = copy_type_constraint(m->type);
            field.type_omitted = m->type_omitted;
            field.implicit_default = m->implicit_default;
            if (m->default_value) {
                if (!check_field_default_names(m->default_value, e->name,
                                               m->name, forbidden)) {
                    structtype_rollback_enum(def);
                    return;
                }
                field.has_default = true;
                field.default_value = make_field_default(
                    m->default_value, e->name, m->name, current_scope());
                m->default_value = NULL;
            } else if (field.implicit_default) {
                field.has_default = type_node_has_default(
                    type_from_constraint(m->type), default_active);
            }
            variant.fields.push_back(std::move(field));
        }
        variants.push_back(std::move(variant));
    }

    if (!structtype_finalize_enum(def, std::move(variants), error)) {
        yyerror("%s", error.c_str());
        structtype_rollback_enum(def);
        return;
    }
    if (!structtype_refresh_protocol_defaults(def, error)) {
        yyerror("%s", error.c_str());
    }
}

struct value_t *eval_enum_lit(struct enum_lit_node *lit) {
    for (struct struct_init *init = lit->fields; init; init = init->next) {
        if (init->name == NULL) {
            yyerror("copy-with is only supported for structs");
            return NULL;
        }
    }
    enum_def *def = resolve_enum_for_value(lit->source, lit->name);
    if (!def) {
        yyerror("unknown enum type %s", lit->name);
        return NULL;
    }

    int variant_index = structtype_variant_index(def, lit->variant);
    if (variant_index < 0) {
        yyerror("unknown enum variant %s.%s", def->name.c_str(),
                lit->variant);
        return NULL;
    }

    std::vector<struct_init_entry> entries;
    for (struct struct_init *init = lit->fields; init; init = init->next) {
#ifdef SKI_NO_SOURCE_FALLBACK
        yyerror("source struct initialization is not available in this runtime");
        struct value_t *value = nullptr;
#else
        struct value_t *value = eval(init->value);
#endif
        if (!value) {
            free_struct_init_entries(entries);
            return NULL;
        }
        struct_init_entry entry;
        entry.name = init->name;
        entry.value = value;
        entry.spread = false;
        entries.push_back(std::move(entry));
    }
    std::vector<std::shared_ptr<const struct type_constraint>> generic_args;
    struct generic_type_arg *instance_args =
        lit->type_args ? lit->type_args : lit->inferred_type_args;
    if (instance_args)
        generic_args = instance_args_from(instance_args);
    generic_args = runtime_resolve_type_args(generic_args);
    value_t *built = build_enum_from_entries(
        def, variant_index, entries.data(), entries.size(), generic_args);
    if (built && !generic_args.empty() && built->type == T_enum) {
        ((struct enum_value_t *)built)->instance =
            structtype_intern_instance(def, std::move(generic_args));
    }
    return built;
}
