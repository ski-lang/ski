#ifndef SKI_TYPECHECK_STATE_H
#define SKI_TYPECHECK_STATE_H

#include "static_type.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct funcdef;
struct function_code;

namespace ski {
namespace typecheck {
namespace detail {

struct VarInfo {
    const TypeNode *type = nullptr;
    /* Original pre-narrowing type when this binding is a narrowing overlay. */
    const TypeNode *declared = nullptr;
    /* Declared annotation governing stores into this binding.  `type` stays
     * the inferred type of the value actually stored. */
    const TypeNode *constraint = nullptr;
    /* Closed exact type from an explicit declaration (let/const or annotated
     * parameter), used by the exact-store runtime fast path. */
    const TypeNode *exact_declared_type = nullptr;
    /* Closed exact type enforced by the compiler's runtime slot constraint
     * for an unannotated declaration initializer.  This is a runtime
     * invariant of the slot, not a promise about the variable's static flow
     * type, which may still change through later assignments. */
    const TypeNode *enforced_exact_type = nullptr;
    bool fixed = false;
    bool exported = false;
    bool readonly = false;
    /* `const` binding, and read-only ref view metadata used for warnings
     * when a const ref view is assigned to a mutable variable. */
    bool is_const = false;
    bool const_ref_view = false;
    /* True when the type is `any` only because inference could not do
     * better; an explicit `any` annotation clears it. */
    bool implicit_any = false;
    /* Function code bound directly to this variable, when known, so calls
     * can apply their return-site context.  Keep ownership here: the AST
     * backend may otherwise release the code after a statement is freed. */
    std::shared_ptr<struct function_code> function;
    /* Non-owning body metadata for named function values; the owning
     * runtime function value or AST backing this binding keeps it alive. */
    const struct function_code *function_code = nullptr;
    /* Function definition backing `function`, when known. */
    struct funcdef *function_def = nullptr;
    /* Inferred types for unannotated (any) struct fields on this specific
     * variable instance, keyed by field name.  Preserves generic function
     * signatures through field stores/loads when the field declaration is
     * unconstrained. */
    std::unordered_map<std::string, const TypeNode *> field_overrides;
    /* Function defs for generic function values stored into unannotated
     * struct fields, keyed by field name (used for call-site instantiation). */
    std::unordered_map<std::string, struct funcdef *> field_function_defs;
    /* Non-owning function bodies for named/lambda function values stored
     * into unannotated struct fields. */
    std::unordered_map<std::string, const struct function_code *>
        field_function_codes;
};

using ConstTypeMap = std::unordered_map<std::string, const TypeNode *>;

inline std::string generic_defaults_key(const char *source,
                                        const char *name) {
    std::string key = source ? source : "";
    key += '\x1f';
    key += name ? name : "";
    return key;
}

/* Default type arguments for generic structs/enums, keyed by source + name.
 * Populated by the type checker and consulted when a bare generic type name
 * is converted to a static TypeNode. */
extern std::unordered_map<std::string, std::vector<const TypeNode *>>
    g_generic_default_types;
extern std::unordered_map<std::string, struct funcdef *> g_function_defs;


struct StaticTypeInfo {
    bool is_enum = false;
    std::vector<std::string> generic_params;
    std::vector<const TypeNode *> generic_defaults;
    ConstTypeMap fields;
    std::unordered_set<std::string> fields_with_explicit_default;
    std::unordered_map<
        std::string,
        std::unordered_map<std::string, const TypeNode *>>
        variants;
    std::unordered_map<std::string, std::unordered_set<std::string>>
        variant_fields_with_explicit_default;
    std::unordered_map<std::string, struct funcdef *> methods;
};

struct Env {
    Env *parent = nullptr;
    std::unordered_map<std::string, VarInfo> vars;
    /* Type facts for stable field paths such as "p.x". */
    std::unordered_map<std::string, VarInfo> narrowed_paths;
    /* Branch/loop body state: assignments inside may replace outer inferred
     * variable types instead of joining immediately with the pre-branch type;
     * the construct merges its branch states explicitly when it finishes.
     * Function-like boundaries stop that change from leaking into closures. */
    bool flow_region = false;
    bool flow_boundary = false;

    VarInfo *lookup(const std::string &name) {
        for (Env *env = this; env; env = env->parent) {
            auto it = env->vars.find(name);
            if (it != env->vars.end())
                return &it->second;
        }
        return nullptr;
    }

    const VarInfo *lookup(const std::string &name) const {
        for (const Env *env = this; env; env = env->parent) {
            auto it = env->vars.find(name);
            if (it != env->vars.end())
                return &it->second;
        }
        return nullptr;
    }

    const VarInfo *lookup_path(const std::string &path) const {
        for (const Env *env = this; env; env = env->parent) {
            auto it = env->narrowed_paths.find(path);
            if (it != env->narrowed_paths.end())
                return &it->second;
        }
        return nullptr;
    }

    Env *owner_of(const std::string &name) {
        for (Env *env = this; env; env = env->parent) {
            if (env->vars.contains(name))
                return env;
        }
        return nullptr;
    }

    void define(const std::string &name, const TypeNode *type,
                bool fixed = false,
                const TypeNode *constraint = nullptr) {
        VarInfo info;
        info.type = type ? type : type_any();
        info.fixed = fixed;
        info.constraint = constraint;
        info.implicit_any = info.type->kind == TYPE_ANY;
        vars[name] = info;
    }
};

inline bool flow_replaces_writes(const Env &env) {
    for (const Env *scope = &env; scope; scope = scope->parent) {
        if (scope->flow_region)
            return true;
        if (scope->flow_boundary)
            return false;
    }
    return false;
}

struct EnvStateLayer {
    Env *scope = nullptr;
    std::unordered_map<std::string, VarInfo> vars;
    std::unordered_map<std::string, VarInfo> narrowed_paths;
};

using EnvState = std::vector<EnvStateLayer>;

/* Imported namespace aliases, keyed by source name. */
extern std::unordered_map<
    std::string, std::unordered_map<std::string, std::string>>
    g_import_aliases;

/* Type-conversion builtins used in callee position, so a bare use can be
 * rejected without breaking `int(x)` / `list(x)` calls. */
extern std::unordered_set<const void *> g_type_callee_nodes;
/* Name nodes used as the base of a member access (Point.new). */
extern std::unordered_set<const void *> g_type_member_base_nodes;

/* Selective import bindings, keyed by source name and local alias. */
extern std::unordered_map<
    std::string, std::unordered_map<std::string, std::string>>
    g_selective_imports;

/* Exported name behind each selective import alias. */
extern std::unordered_map<
    std::string, std::unordered_map<std::string, std::string>>
    g_selective_import_names;

/* Top-level inferred bindings, keyed by source name. */
extern std::unordered_map<
    std::string, std::unordered_map<std::string, VarInfo>>
    g_persistent_bindings;

/* Exported variable types, keyed by logical package name. */
extern std::unordered_map<
    std::string, std::unordered_map<std::string, VarInfo>>
    g_exported_types;

/* Inferred generator element and send types, keyed by function identity. */
extern std::unordered_map<std::string, const TypeNode *>
    g_generator_element_types;
extern std::unordered_map<std::string, const TypeNode *>
    g_generator_send_type_map;

} // namespace detail
} // namespace typecheck
} // namespace ski

#endif
