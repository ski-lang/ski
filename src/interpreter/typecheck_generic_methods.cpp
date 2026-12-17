#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

GenericConstraintMeta Checker::generic_constraint_meta(const struct generic_constraint *constraint){
    GenericConstraintMeta meta;
    if (!constraint)
        return meta;
    meta.kind = constraint->kind;
    meta.category = constraint->category;
    for (struct generic_constraint_item *item = constraint->items;
         item; item = item->next) {
        if (item->type)
            meta.items.push_back(type_from_constraint(item->type));
    }
    return meta;
}

bool Checker::type_satisfies_generic_constraint(const TypeNode *arg, const GenericConstraintMeta &constraint, const TypeBindings *type_bindings){
    if (!arg || arg->kind == TYPE_ANY || type_contains_vars(arg))
        return true;

    GenericConstraintMeta resolved = constraint;
    if (type_bindings && !type_bindings->empty()) {
        resolved.items.clear();
        resolved.items.reserve(constraint.items.size());
        for (const TypeNode *item : constraint.items)
            resolved.items.push_back(
                item ? instantiate_type(item, *type_bindings) : nullptr);
    }
    if (resolved.items.empty())
        return true;

    if (arg->kind == TYPE_UNION) {
        for (const TypeNode *member : arg->args) {
            if (!type_satisfies_generic_constraint(member, resolved,
                                                   type_bindings))
                return false;
        }
        return true;
    }

    auto protocol_lookup = [&](const TypeNode *item,
                               structtype_lookup_result &out) {
        return lookup_named_type(item, out) && out.protocol;
    };
    auto protocol_matches = [&](const TypeNode *item,
                                const structtype_lookup_result &lookup) {
        std::unordered_map<std::string, struct type_constraint> bindings;
        if (match_protocol(arg, lookup.protocol, &bindings) !=
            ProtocolMatch::Yes)
            return false;
        if (item->args.empty())
            return true;
        if (item->args.size() !=
            lookup.protocol->generic_params.size())
            return false;
        for (std::size_t i = 0; i < item->args.size(); ++i) {
            auto binding =
                bindings.find(lookup.protocol->generic_params[i]);
            if (binding == bindings.end())
                return false;
            const TypeNode *bound =
                type_from_constraint(&binding->second);
            /* `any` in a protocol implementation is a dynamic return/param
             * slot and can satisfy any concrete protocol type argument. */
            if (bound->kind == TYPE_ANY)
                continue;
            if (match_type(bound, item->args[i]) != MatchResult::Ok ||
                match_type(item->args[i], bound) != MatchResult::Ok)
                return false;
        }
        return true;
    };

    if (resolved.kind == GENERIC_CONSTRAINT_OR) {
        if (resolved.category == GENERIC_CONSTRAINT_PROTOCOL)
            return false;
        for (const TypeNode *item : resolved.items) {
            if (!item)
                continue;
            if (item->kind == TYPE_ANY)
                return true;
            structtype_lookup_result protocol;
            if (protocol_lookup(item, protocol))
                return false;
            if (type_equal(arg, item))
                return true;
        }
        return false;
    }

    for (const TypeNode *item : resolved.items) {
        if (!item)
            continue;
        if (item->kind == TYPE_ANY)
            continue;
        structtype_lookup_result protocol;
        if (protocol_lookup(item, protocol)) {
            if (!protocol_matches(item, protocol))
                return false;
            continue;
        }
        if (resolved.category == GENERIC_CONSTRAINT_PROTOCOL)
            return false;
        if (!type_equal(arg, item))
            return false;
    }
    return true;
}

bool Checker::validate_generic_constraint(const GenericConstraintMeta &meta, const char *param, int line, int column){
    if (meta.category == GENERIC_CONSTRAINT_UNSPECIFIED &&
        !meta.items.empty()) {
        const bool any_only =
            meta.kind == GENERIC_CONSTRAINT_SINGLE &&
            meta.items.size() == 1 && meta.items[0] &&
            meta.items[0]->kind == TYPE_ANY;
        if (!any_only) {
            std::string message =
                std::string("generic constraint for ") +
                (param ? param : "type parameter") +
                " must use 'any', 'type', or 'proto'";
            report_error(line, column, message.c_str());
            return false;
        }
    }
    if (meta.kind == GENERIC_CONSTRAINT_AND) {
        for (const TypeNode *item : meta.items) {
            if (!item)
                continue;
            if (item->kind == TYPE_ANY) {
                report_error(line, column,
                             "'any' cannot be used with '&'");
                return false;
            }
            structtype_lookup_result lookup;
            if (lookup_named_type(item, lookup) && lookup.protocol)
                continue;
            std::string message =
                std::string("concrete type ") + type_display(item) +
                " cannot be used with '&' in the constraint for " +
                (param ? param : "type parameter");
            report_error(line, column, message.c_str());
            return false;
        }
    } else if (meta.kind == GENERIC_CONSTRAINT_OR) {
        for (const TypeNode *item : meta.items) {
            if (!item)
                continue;
            if (item->kind == TYPE_ANY) {
                report_error(line, column,
                             "'any' cannot be used with '|'");
                return false;
            }
            structtype_lookup_result lookup;
            if (lookup_named_type(item, lookup) && lookup.protocol) {
                std::string message =
                    std::string("proto ") + type_display(item) +
                    " cannot be used with '|'";
                report_error(line, column, message.c_str());
                return false;
            }
        }
    }
    return true;
}

bool Checker::collect_generic_param_meta(struct generic_param *params, std::vector<std::string> &names, std::vector<GenericConstraintMeta> &constraints, std::vector<const TypeNode *> &defaults, int line, int column){
    std::unordered_set<std::string> seen;
    bool saw_default = false;
    for (struct generic_param *param = params; param;
         param = param->next) {
        if (!param->name || !*param->name)
            continue;
        if (!seen.insert(param->name).second) {
            std::string message =
                std::string("generic type parameter repeated ") +
                param->name;
            report_error(line, column, message.c_str());
            return false;
        }
        const TypeNode *default_type =
            param->default_type
                ? type_from_constraint(param->default_type)
                : nullptr;
        if (default_type)
            saw_default = true;
        else if (saw_default) {
            report_error(line, column,
                         "default type parameters must be trailing");
            return false;
        }
        GenericConstraintMeta meta =
            generic_constraint_meta(param->constraint);
        if (!validate_generic_constraint(meta, param->name, line,
                                         column))
            return false;
        names.push_back(param->name);
        constraints.push_back(std::move(meta));
        defaults.push_back(default_type);
    }

    TypeBindings default_bindings;
    for (std::size_t i = 0; i < defaults.size(); ++i) {
        if (defaults[i] && i < names.size())
            default_bindings[names[i]] = defaults[i];
    }
    for (std::size_t i = 0; i < defaults.size(); ++i) {
        if (!defaults[i] || i >= constraints.size())
            continue;
        if (type_satisfies_generic_constraint(defaults[i], constraints[i],
                                              &default_bindings))
            continue;
        std::string message =
            std::string("default type ") + type_display(defaults[i]) +
            " does not satisfy the constraint for " +
            (i < names.size() ? names[i] : "type parameter");
        report_error(line, column, message.c_str());
        return false;
    }
    return true;
}

void Checker::register_generic_defaults(const char *source, const char *name, const std::vector<std::string> &params, const std::vector<const TypeNode *> &defaults){
    std::string key = static_type_key(source, name);
    if (params.empty() || defaults.size() != params.size()) {
        g_generic_default_types.erase(key);
        return;
    }
    for (const TypeNode *default_type : defaults) {
        if (!default_type) {
            g_generic_default_types.erase(key);
            return;
        }
    }
    g_generic_default_types[key] = defaults;
}

const std::vector<GenericConstraintMeta> *Checker::generic_constraints_for(const char *source, const char *name){
    std::string key = static_type_key(source, name);
    auto it = static_types.find(key);
    if (it != static_types.end() && !it->second.generic_params.empty()) {
        /* GenericTypeMeta carries the normalized constraints. */
    }
    auto meta = g_generic_type_meta.find(key);
    if (meta == g_generic_type_meta.end() ||
        meta->second.constraints.empty())
        return NULL;
    return &meta->second.constraints;
}

bool Checker::check_generic_type_arguments(const TypeNode *type, const std::vector<const TypeNode *> &args, int line, int column){
    if (!type || type->kind != TYPE_NAMED)
        return true;
    for (const TypeNode *arg : args) {
        if (!check_type_argument_is_type(arg, line, column))
            return false;
    }
    const std::string key =
        static_type_key(type->source.c_str(), type->name.c_str());
    const std::vector<GenericConstraintMeta> *constraints = NULL;
    std::vector<std::string> params;
    auto meta = g_generic_type_meta.find(key);
    if (meta != g_generic_type_meta.end()) {
        constraints = &meta->second.constraints;
        params = meta->second.params;
    } else {
        constraints =
            generic_constraints_for(type->source.c_str(), type->name.c_str());
        auto info = static_types.find(key);
        if (info != static_types.end())
            params = info->second.generic_params;
    }
    if (!constraints)
        return true;

    TypeBindings bindings;
    if (params.size() == args.size()) {
        for (std::size_t i = 0; i < params.size(); ++i)
            bindings[params[i]] = args[i];
    }
    for (std::size_t i = 0;
         i < args.size() && i < constraints->size(); ++i) {
        if (type_satisfies_generic_constraint(args[i], (*constraints)[i],
                                              &bindings))
            continue;
        std::string message =
            std::string("type argument ") + type_display(args[i]) +
            " does not satisfy generic constraint for " + type->name;
        report_error(line, column, message.c_str());
        return false;
    }
    return true;
}

bool Checker::generic_bindings_for(const TypeNode *type, TypeBindings &bindings){
    if (!type || type->kind != TYPE_NAMED || type->args.empty())
        return false;
    const std::vector<std::string> *params = NULL;
    StaticTypeInfo *info = find_static_info(type);
    if (info && !info->generic_params.empty())
        params = &info->generic_params;
    else {
        auto meta = g_generic_type_meta.find(
            static_type_key(type->source.c_str(), type->name.c_str()));
        if (meta != g_generic_type_meta.end() &&
            !meta->second.params.empty())
            params = &meta->second.params;
    }
    if (!params || params->size() != type->args.size())
        return false;
    for (std::size_t i = 0; i < params->size(); ++i)
        bindings[(*params)[i]] = type->args[i];
    return true;
}


} // namespace detail
} // namespace typecheck
} // namespace ski
