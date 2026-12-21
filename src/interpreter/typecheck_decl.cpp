#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

bool Checker::check_struct_decl(struct struct_node *decl, Env &env){
    const TypeNode *self_type =
        type_named(decl->source, decl->name);
    StaticTypeInfo &info = static_types[
        static_type_key(decl->source, decl->name)];
    info.is_enum = false;
    info.generic_params.clear();
    info.generic_defaults.clear();
    info.fields_with_explicit_default.clear();
    std::vector<GenericConstraintMeta> struct_constraints;
    std::vector<const TypeNode *> struct_defaults;
    if (!collect_generic_param_meta(
            decl->generic_params, info.generic_params,
            struct_constraints, struct_defaults, decl->line,
            decl->column))
        return false;
    register_generic_defaults(decl->source, decl->name,
                              info.generic_params, struct_defaults);
    for (struct struct_member *member = decl->members; member;
         member = member->next) {
        if (member->name && !member->func) {
            const TypeNode *field_type =
                member->type ? type_from_constraint(member->type)
                             : type_any();
            if (!check_type_contracts(field_type, member->line,
                                      member->column))
                return false;
            info.fields[member->name] = field_type;
            if (member->default_value)
                info.fields_with_explicit_default.insert(member->name);
        }
        if (member->name && member->func &&
            member->func->nodetype == 'Z')
            info.methods[member->name] =
                (struct funcdef *)member->func;
    }
    GenericTypeMeta &meta =
        g_generic_type_meta[static_type_key(decl->source, decl->name)];
    info.generic_defaults = struct_defaults;
    meta.is_enum = false;
    meta.params = info.generic_params;
    meta.constraints = struct_constraints;
    meta.defaults = std::move(struct_defaults);
    meta.fields = info.fields;
    meta.fields_with_explicit_default =
        info.fields_with_explicit_default;
    meta.variants.clear();
    meta.variant_fields_with_explicit_default.clear();
    for (struct struct_member *member = decl->members; member;
         member = member->next) {
        if (member->func && member->func->nodetype == 'Z') {
            if (!check_funcdef((struct funcdef *)member->func, env,
                               self_type))
                return false;
            continue;
        }
        if (member->default_value) {
            const TypeNode *expected =
                member->type ? type_from_constraint(member->type)
                             : type_any();
            if (!check_expr(member->default_value, expected, env, false,
                            needs_static_check(expected)))
                return false;
        }
    }
    return true;
}

bool Checker::check_enum_decl(struct enum_node *decl, Env &env){
    StaticTypeInfo &info = static_types[
        static_type_key(decl->source, decl->name)];
    info.is_enum = true;
    info.generic_params.clear();
    info.generic_defaults.clear();
    info.variant_fields_with_explicit_default.clear();
    std::vector<GenericConstraintMeta> enum_constraints;
    std::vector<const TypeNode *> enum_defaults;
    if (!collect_generic_param_meta(
            decl->generic_params, info.generic_params,
            enum_constraints, enum_defaults, decl->line,
            decl->column))
        return false;
    register_generic_defaults(decl->source, decl->name,
                              info.generic_params, enum_defaults);
    for (struct enum_variant *variant = decl->variants; variant;
         variant = variant->next) {
        auto &fields = info.variants[variant->name
                                         ? variant->name
                                         : ""];
        for (struct struct_member *field = variant->fields; field;
             field = field->next) {
            if (field->name) {
                const TypeNode *field_type =
                    field->type ? type_from_constraint(field->type)
                                : type_any();
                if (!check_type_contracts(field_type, field->line,
                                          field->column))
                    return false;
                fields[field->name] = field_type;
                if (field->default_value)
                    info.variant_fields_with_explicit_default
                        [variant->name ? variant->name : ""]
                            .insert(field->name);
            }
        }
    }
    GenericTypeMeta &meta =
        g_generic_type_meta[static_type_key(decl->source, decl->name)];
    info.generic_defaults = enum_defaults;
    meta.is_enum = true;
    meta.params = info.generic_params;
    meta.constraints = enum_constraints;
    meta.defaults = std::move(enum_defaults);
    meta.variants = info.variants;
    meta.variant_fields_with_explicit_default =
        info.variant_fields_with_explicit_default;
    meta.fields.clear();
    meta.fields_with_explicit_default.clear();
    for (struct enum_variant *variant = decl->variants; variant;
         variant = variant->next) {
        for (struct struct_member *field = variant->fields; field;
             field = field->next) {
            if (!field->default_value)
                continue;
            const TypeNode *expected =
                field->type ? type_from_constraint(field->type)
                            : type_any();
            if (!check_expr(field->default_value, expected, env, false,
                            needs_static_check(expected)))
                return false;
        }
    }
    return true;
}

bool Checker::check_impl_decl(struct impl_node *impl, Env &env){
    const TypeNode *self_type =
        type_named(impl->source, impl->type_name);
    StaticTypeInfo &info = static_types[
        static_type_key(impl->source, impl->type_name)];
    for (struct struct_member *member = impl->methods; member;
         member = member->next) {
        if (member->func && member->func->nodetype == 'Z') {
            if (member->name)
                info.methods[member->name] =
                    (struct funcdef *)member->func;
            if (!check_funcdef((struct funcdef *)member->func, env,
                               self_type))
                return false;
        }
    }
    return true;
}


} // namespace detail
} // namespace typecheck
} // namespace ski
