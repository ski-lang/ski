#include "typecheck_generic.h"

#include "ast.h"
#include "diagnostics.h"
#include "valuetype.h"

#include <atomic>
#include <memory>

namespace ski {
namespace typecheck {

thread_local std::unordered_map<std::string, GenericFunctionMeta>
    g_generic_function_params;
thread_local std::unordered_map<std::string, GenericTypeMeta>
    g_generic_type_meta;
thread_local std::unordered_map<std::string, GenericConstraintMeta>
    g_implicit_generic_constraints;

std::uint64_t implicit_function_id(const struct funcdef *def) {
    if (!def)
        return 0;
    std::shared_ptr<function_code> code =
        get_function_code(const_cast<struct funcdef *>(def));
    if (!code)
        return 0;
    if (code->typecheck_identity == 0) {
        static std::atomic<std::uint64_t> next_identity{0};
        code->typecheck_identity = ++next_identity;
    }
    return code->typecheck_identity;
}

std::string implicit_parameter_var(const struct funcdef *def,
                                   unsigned slot) {
    return "__implicit_" + std::to_string(implicit_function_id(def)) + "_" +
           std::to_string(slot);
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
