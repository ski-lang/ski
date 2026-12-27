#include "typecheck_generic.h"

#include "ast.h"
#include "diagnostics.h"
#include "valuetype.h"

#include <atomic>
#include <memory>

namespace ski {
namespace typecheck {

SKI_THREAD_LOCAL std::unordered_map<std::string, GenericFunctionMeta>
    g_generic_function_params;
SKI_THREAD_LOCAL std::unordered_map<std::string, GenericTypeMeta>
    g_generic_type_meta;
SKI_THREAD_LOCAL std::unordered_map<std::string, GenericConstraintMeta>
    g_implicit_generic_constraints;
SKI_THREAD_LOCAL std::unordered_map<std::string, std::string>
    g_implicit_constraint_owners;

std::uint64_t implicit_function_id(struct function_code *code) {
    if (!code)
        return 0;
    if (code->typecheck_identity == 0) {
        static std::atomic<std::uint64_t> next_identity{0};
        code->typecheck_identity = ++next_identity;
    }
    return code->typecheck_identity;
}

const GenericConstraintMeta *implicit_constraint_for(const TypeNode *type) {
    if (!type)
        return nullptr;
    if (type->kind == TYPE_REF || type->kind == TYPE_WEAK) {
        const TypeNode *inner = type_element(type, 0);
        return inner && inner != type ? implicit_constraint_for(inner)
                                      : nullptr;
    }
    if (type->kind != TYPE_VAR)
        return nullptr;
    auto found = g_implicit_generic_constraints.find(type->name);
    return found == g_implicit_generic_constraints.end()
               ? nullptr
               : &found->second;
}

std::vector<struct type_constraint *> generic_type_arg_constraints(
    const struct generic_type_arg *args) {
    std::vector<struct type_constraint *> constraints;
    for (const struct generic_type_arg *arg = args; arg; arg = arg->next)
        constraints.push_back(arg->type);
    return constraints;
}

std::string generator_identity(const struct funcdef *def) {
    std::string key = diag_current_package_name();
    key += '|';
    if (def && def->name && *def->name) {
        key += def->name;
    } else {
        key += std::to_string(def && def->ast ? def->ast->line : 0);
        key += ':';
        key += std::to_string(def && def->ast ? def->ast->column : 0);
    }
    return key;
}

std::string generator_identity(const struct function_code *code) {
    std::string key = code ? code->package : "";
    key += '|';
    if (code && !code->name.empty()) {
        key += code->name;
    } else {
        key += std::to_string(code ? code->def_line : 0);
        key += ':';
        key += std::to_string(code ? code->def_column : 0);
    }
    return key;
}

std::string generator_location_identity(const struct funcdef *def) {
    std::string key = diag_current_package_name();
    key += '|';
    key += std::to_string(def && def->ast ? def->ast->line : 0);
    key += ':';
    key += std::to_string(def && def->ast ? def->ast->column : 0);
    return key;
}

std::string generator_location_identity(const struct function_code *code) {
    std::string key = code ? code->package : "";
    key += '|';
    key += std::to_string(code ? code->def_line : 0);
    key += ':';
    key += std::to_string(code ? code->def_column : 0);
    return key;
}

} // namespace typecheck
} // namespace ski
