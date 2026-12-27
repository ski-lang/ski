#ifndef SKI_TYPECHECK_GENERIC_H
#define SKI_TYPECHECK_GENERIC_H

#include "typecheck_types.h"
#include "typecheck_state.h"
#include "ast.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct funcdef;
struct function_code;
struct type_constraint;

namespace ski {
namespace typecheck {

struct GenericConstraintMeta {
    enum generic_constraint_kind kind = GENERIC_CONSTRAINT_SINGLE;
    const TypeNode *type = nullptr;
    std::vector<GenericConstraintMeta> children;
    /* Inferred for an unannotated parameter: store boundaries may unwrap a
     * ref/weak argument instead of requiring the constraint to admit it. */
    bool implicit = false;
};

struct GenericFunctionMeta {
    std::string name;
    std::vector<std::string> params;
    std::vector<GenericConstraintMeta> constraints;
    std::vector<const TypeNode *> defaults;
};

struct GenericTypeMeta {
    bool is_enum = false;
    std::vector<std::string> params;
    std::vector<GenericConstraintMeta> constraints;
    std::vector<const TypeNode *> defaults;
    detail::ConstTypeMap fields;
    std::unordered_set<std::string> fields_with_explicit_default;
    std::unordered_map<std::string, detail::ConstTypeMap> variants;
    std::unordered_map<std::string, std::unordered_set<std::string>>
        variant_fields_with_explicit_default;
};

extern SKI_THREAD_LOCAL std::unordered_map<std::string, GenericFunctionMeta>
    g_generic_function_params;
extern SKI_THREAD_LOCAL std::unordered_map<std::string, GenericTypeMeta>
    g_generic_type_meta;
/* Constraints for implicit type variables inferred from unannotated
 * parameters.  Names are unique per function definition and kept here so
 * calls can validate constraints even through lambdas and function values. */
extern SKI_THREAD_LOCAL std::unordered_map<std::string, GenericConstraintMeta>
    g_implicit_generic_constraints;
/* Source parameter that owns each auxiliary variable of an implicit
 * constraint, used for diagnostics at the function definition. */
extern SKI_THREAD_LOCAL std::unordered_map<std::string, std::string>
    g_implicit_constraint_owners;

/* Stable per-definition id used to name implicit generic variables. */
std::uint64_t implicit_function_id(struct function_code *code);

/* Constraint attached to an implicit generic type variable, looking through
 * ref/weak wrappers.  Returns null when the type carries none. */
const GenericConstraintMeta *implicit_constraint_for(const TypeNode *type);

std::vector<struct type_constraint *> generic_type_arg_constraints(
    const struct generic_type_arg *args);

namespace detail {
bool generic_constraint_admits_ref(const GenericConstraintMeta &constraint);
}

std::string generator_identity(const struct funcdef *def);
std::string generator_identity(const struct function_code *code);
std::string generator_location_identity(const struct funcdef *def);
std::string generator_location_identity(const struct function_code *code);

} // namespace typecheck
} // namespace ski

#endif
