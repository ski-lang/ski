#ifndef SKI_STATIC_TYPE_H
#define SKI_STATIC_TYPE_H

#include "symbol.h"

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace ski {
namespace typecheck {

/*
 * Immutable, interned static type node.  Generic container arguments live
 * here, not in the runtime value representation.  Nodes are allocated once
 * per canonical type and live until process exit; pointer equality is type
 * equality.
 */
struct TypeNode {
    enum type_constraint_kind kind;
    std::string name;
    std::string source;
    bool nullable;
    std::vector<const TypeNode *> args;
    /* Function types only: trailing parameters that may be omitted, a
     * variadic call shape, and the accepted type of extra arguments.  They
     * are static-only and never affect runtime. */
    int optional_params = 0;
    bool variadic = false;
    const TypeNode *rest = nullptr;
    std::string display;
};

const TypeNode *type_any();
const TypeNode *type_from_constraint(const struct type_constraint *type);
const TypeNode *type_builtin(enum type_constraint_kind kind,
                             bool nullable = false);
const TypeNode *type_named(const char *source, const char *name,
                           bool nullable = false);
const TypeNode *type_named_generic(
    const char *source, const char *name,
    const std::vector<const TypeNode *> &args, bool nullable = false);
const TypeNode *type_variable(const char *name);
const TypeNode *type_container(enum type_constraint_kind kind,
                               const std::vector<const TypeNode *> &args,
                               bool nullable = false);

/* Static-only type variable bindings used by generic instantiation. */
using TypeBindings = std::unordered_map<std::string, const TypeNode *>;
const TypeNode *make_function_type(
    enum type_constraint_kind kind,
    const std::vector<const TypeNode *> &args, int optional_params = 0,
    bool variadic = false, bool nullable = false,
    const TypeNode *rest = nullptr);
const TypeNode *type_nullable(const TypeNode *type);
/* Rebuild an interned node with substituted generic arguments.  Used when a
 * user macro expands a captured type fragment containing placeholders. */
const TypeNode *type_rebuild(const TypeNode *node,
                             const std::vector<const TypeNode *> &args,
                             const TypeNode *rest = nullptr);
/* Intern an exact node: used by the type codec to restore a serialized graph
 * (including every node's source) without reparsing display text. */
/* Replace implicit inference variables (untyped lambda parameters) by
 * `any`: they are instantiated at the call site from the function code. */
const TypeNode *type_erase_implicit_vars(const TypeNode *type);

const TypeNode *type_intern(enum type_constraint_kind kind,
                            const std::string &name,
                            const std::string &source, bool nullable,
                            const std::vector<const TypeNode *> &args,
                            int optional_params = 0, bool variadic = false,
                            const TypeNode *rest = nullptr);
/* Own a flat constraint whose detail graph is an existing interned node. */
struct type_constraint *type_constraint_from_node(const TypeNode *node);

bool type_is_any(const TypeNode *type);
bool type_is_container(const TypeNode *type);
bool type_is_function_signature(const TypeNode *type);
int type_function_param_count(const TypeNode *type);
int type_function_optional_params(const TypeNode *type);
bool type_function_is_variadic(const TypeNode *type);
const TypeNode *type_function_rest(const TypeNode *type);
const TypeNode *type_function_param(const TypeNode *type,
                                     std::size_t index);
const TypeNode *type_function_result(const TypeNode *type);
bool type_constraint_has_arguments(const struct type_constraint *type);
bool type_constraint_is_function_type(const struct type_constraint *type);
int type_container_arity(enum type_constraint_kind kind);
const TypeNode *type_element(const TypeNode *type, std::size_t index);
const char *type_display(const TypeNode *type);
bool type_equal(const TypeNode *a, const TypeNode *b);

/*
 * Attach generic/nullable metadata to a flat type_constraint produced by the
 * parser.  The argument constraints are consumed and freed.
 */
struct type_constraint *type_apply_generic(struct type_constraint *base,
                                           struct type_constraint *arg1,
                                           struct type_constraint *arg2);
struct type_constraint *type_apply_generic_list(
    struct type_constraint *base,
    const std::vector<struct type_constraint *> &args);
/* Apply type arguments to a named user type.  Unlike the builtin container
 * path this has no known arity; the generic type model validates it later. */
struct type_constraint *type_apply_named_generic(
    struct type_constraint *base,
    const std::vector<struct type_constraint *> &args);
struct type_constraint *type_apply_prefix(
    enum type_constraint_kind kind, struct type_constraint *inner);
struct type_constraint *type_apply_function(
    const std::vector<struct type_constraint *> &params,
    struct type_constraint *result);
struct type_constraint *type_apply_nullable(struct type_constraint *base);
/* Lower source-level `A | B` to the canonical union type.  Both arguments
 * are consumed, matching the other type_apply_* helpers. */
struct type_constraint *type_make_union(struct type_constraint *left,
                                        struct type_constraint *right);
/* Lower source-level `A & B` to the canonical intersection type.  Both
 * arguments are consumed. */
struct type_constraint *type_make_intersection(
    struct type_constraint *left, struct type_constraint *right);

} // namespace typecheck
} // namespace ski

#endif
