#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

struct value_t *Checker::namespace_field(struct value_t *value, const std::string &name){
    if (!value || value->type != T_dict)
        return NULL;
    struct dict_value_t *dict = (struct dict_value_t *)value;
    for (auto &entry : dict->payload->items) {
        if (entry.first && entry.first->type == T_string &&
            name == ((struct string_value_t *)entry.first)->value)
            return entry.second;
    }
    return NULL;
}

bool Checker::resolve_namespace_value(const std::string &path, struct value_t *&out){
    out = NULL;
    std::size_t dot = path.find('.');
    if (dot == std::string::npos)
        return false;
    std::string root = path.substr(0, dot);
    struct symbol *sym = lookupsym(root.c_str());
    if (!sym || !sym->val || sym->val->type != T_dict)
        return false;
    struct dict_value_t *dict = (struct dict_value_t *)sym->val;
    if (!dict->payload || !dict->payload->is_namespace)
        return false;

    struct value_t *current = sym->val;
    std::size_t start = dot + 1;
    while (start <= path.size()) {
        std::size_t next = path.find('.', start);
        std::string component =
            next == std::string::npos
                ? path.substr(start)
                : path.substr(start, next - start);
        if (component.empty())
            return false;
        struct value_t *found = namespace_field(current, component);
        if (!found)
            return false;
        if (next == std::string::npos) {
            out = found;
            return true;
        }
        if (found->type != T_dict)
            return false;
        struct dict_value_t *next_dict =
            (struct dict_value_t *)found;
        if (!next_dict->payload || !next_dict->payload->is_namespace)
            return false;
        current = found;
        start = next + 1;
    }
    return false;
}

bool Checker::resolve_namespace_type(const std::string &path, const TypeNode *&type, bool *fixed){
    type = NULL;
    if (fixed)
        *fixed = false;
    std::size_t dot = path.find('.');
    if (dot == std::string::npos)
        return false;
    std::string root = path.substr(0, dot);
    auto source_it = g_import_aliases.find(source);
    if (source_it == g_import_aliases.end())
        return false;
    auto alias_it = source_it->second.find(root);
    if (alias_it == source_it->second.end())
        return false;

    std::string package = alias_it->second;
    std::string rest = path.substr(dot + 1);
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= rest.size()) {
        std::size_t next = rest.find('.', start);
        parts.push_back(next == std::string::npos
                            ? rest.substr(start)
                            : rest.substr(start, next - start));
        if (next == std::string::npos)
            break;
        start = next + 1;
    }

    for (std::size_t split = 0; split < parts.size(); ++split) {
        std::string candidate_module = package;
        for (std::size_t i = 0; i < split; ++i) {
            candidate_module += '.';
            candidate_module += parts[i];
        }
        std::string name;
        for (std::size_t i = split; i < parts.size(); ++i) {
            if (!name.empty())
                name += '.';
            name += parts[i];
        }
        auto module_it = g_exported_types.find(candidate_module);
        if (module_it == g_exported_types.end())
            continue;
        auto name_it = module_it->second.find(name);
        if (name_it != module_it->second.end() &&
            name_it->second.type) {
            type = name_it->second.type;
            if (fixed)
                *fixed = name_it->second.fixed;
            return true;
        }
    }
    return false;
}


} // namespace detail
} // namespace typecheck
} // namespace ski
