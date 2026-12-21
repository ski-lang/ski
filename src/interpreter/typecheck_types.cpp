#include "typecheck_types.h"

#include "ast.h"
#include "diagnostics.h"
#include "refvalue.h"
#include "static_type.h"
#include "structtype.h"
#include "typecheck_state.h"
#include "typecheck_generic.h"
#include "valuetype.h"

#include <climits>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace ski {
namespace typecheck {
namespace detail {

const TypeNode *value_static_type(const struct value_t *value) {
    if (!value)
        return type_any();
    switch (value->type) {
        case T_int: return type_builtin(TYPE_INT);
        case T_float: return type_builtin(TYPE_FLOAT);
        case T_bool: return type_builtin(TYPE_BOOL);
        case T_string: return type_builtin(TYPE_STRING);
        case T_char: return type_builtin(TYPE_CHAR);
        case T_byte: return type_builtin(TYPE_BYTE);
        case T_bytes: return type_builtin(TYPE_BYTES);
        case T_tensor: return type_builtin(TYPE_TENSOR);
        case T_null: return type_builtin(TYPE_NULL);
        case T_list: return type_container(TYPE_LIST, {type_any()});
        case T_dict: {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            if (dict->payload && dict->payload->is_namespace)
                return type_any();
            return type_container(TYPE_DICT,
                                  {type_any(), type_any()});
        }
        case T_struct: {
            const struct struct_value_t *structure =
                (const struct struct_value_t *)value;
            if (structure->def)
                return type_named(structure->def->source.c_str(),
                                  structure->def->name.c_str());
            return type_any();
        }
        case T_enum: {
            const struct enum_value_t *enumeration =
                (const struct enum_value_t *)value;
            if (enumeration->def)
                return type_named(enumeration->def->source.c_str(),
                                  enumeration->def->name.c_str());
            return type_any();
        }
        case T_set: return type_container(TYPE_SET, {type_any()});
        case T_deque: return type_container(TYPE_DEQUE, {type_any()});
        case T_heap: return type_container(TYPE_HEAP, {type_any()});
        case T_result:
            return type_container(TYPE_RESULT,
                                  {type_any(), type_any()});
        case T_error: return type_builtin(TYPE_ERROR);
        case T_func: return type_builtin(TYPE_FUNCTION);
        case T_builtin: return type_builtin(TYPE_BUILTIN);
        case T_method:
        case T_native: return type_builtin(TYPE_CALLABLE);
        case T_userdata: {
            if (is_ref_value(value) || is_weak_value(value)) {
                struct_def *def = ref_value_def(value);
                const TypeNode *inner =
                    def ? type_named(def->source.c_str(), def->name.c_str())
                        : type_any();
                return type_container(
                    is_ref_value(value) ? TYPE_REF : TYPE_WEAK, {inner});
            }
            const struct userdata_value_t *userdata =
                (const struct userdata_value_t *)value;
            const char *name =
                userdata->meta ? userdata->meta->name : NULL;
            if (name && std::strcmp(name, "task") == 0)
                return type_container(TYPE_TASK, {type_any()});
            if (name && std::strcmp(name, "generator") == 0)
                return type_container(TYPE_GENERATOR,
                                      {type_any(), type_any()});
            if (name && std::strcmp(name, "tcp_socket") == 0)
                return type_builtin(TYPE_TCP_SOCKET);
            if (name && std::strcmp(name, "tcp_listener") == 0)
                return type_builtin(TYPE_TCP_LISTENER);
            if (name && std::strcmp(name, "udp_socket") == 0)
                return type_builtin(TYPE_UDP_SOCKET);
            if (name && std::strcmp(name, "websocket") == 0)
                return type_builtin(TYPE_WEBSOCKET);
            if (name && std::strcmp(name, "worker_pool") == 0)
                return type_builtin(TYPE_WORKER_POOL);
            if (name && std::strcmp(name, "worker_job") == 0)
                return type_builtin(TYPE_WORKER_JOB);
            if (name && std::strcmp(name, "thread") == 0)
                return type_builtin(TYPE_THREAD);
            if (name && std::strcmp(name, "thread_message") == 0)
                return type_builtin(TYPE_THREAD_MESSAGE);
            if (name && std::strcmp(name, "thread_endpoint") == 0)
                return type_builtin(TYPE_THREAD_ENDPOINT);
            if (name && std::strcmp(name, "thread_pool") == 0)
                return type_builtin(TYPE_THREAD_POOL);
            if (name && std::strcmp(name, "thread_future") == 0)
                return type_builtin(TYPE_THREAD_FUTURE);
            if (name && std::strcmp(name, "process") == 0)
                return type_builtin(TYPE_PROCESS);
            if (name && std::strcmp(name, "process_io") == 0)
                return type_builtin(TYPE_PROCESS_IO);
            if (name && std::strcmp(name, "process_pipe") == 0)
                return type_builtin(TYPE_PROCESS_PIPE);
            if (name && std::strcmp(name, "file") == 0)
                return type_builtin(TYPE_FILE);
            if (name && std::strcmp(name, "watcher") == 0)
                return type_builtin(TYPE_FS_WATCHER);
            if (userdata->meta && userdata->meta->stream)
                return type_builtin(TYPE_STREAM);
            return type_builtin(TYPE_USERDATA);
        }
        default: return type_any();
    }
}

namespace {

const TypeNode *strip_null_members(const TypeNode *type) {
    if (!type || type->kind != TYPE_UNION)
        return type;
    std::vector<const TypeNode *> members;
    for (const TypeNode *member : type->args) {
        if (member && member->kind == TYPE_NULL)
            continue;
        members.push_back(member);
    }
    if (members.size() == type->args.size())
        return type;
    if (members.empty())
        return type_builtin(TYPE_NULL);
    if (members.size() == 1)
        return members[0];
    return type_container(TYPE_UNION, members);
}

bool has_concrete_container_arg(const TypeNode *type) {
    if (!type)
        return false;
    int arity = type_container_arity(type->kind);
    if (arity <= 0)
        return false;
    for (const TypeNode *arg : type->args) {
        if (!arg || arg->kind == TYPE_ANY)
            continue;
        if (type_container_arity(arg->kind) > 0) {
            if (has_concrete_container_arg(arg))
                return true;
            continue;
        }
        return true;
    }
    return false;
}



} // namespace

ByteLiteralKind byte_literal_kind(const struct ast *expr, long long &value) {
    if (!expr)
        return ByteLiteralKind::NotLiteral;
    long long number = 0;
    if (expr->nodetype == 'V') {
        const struct value_t *literal = ((const struct val *)expr)->val;
        if (!literal || literal->type != T_int)
            return ByteLiteralKind::NotLiteral;
        number = ((const struct int_value_t *)literal)->value;
    } else if (expr->nodetype == 'M' && expr->l &&
               expr->l->nodetype == 'V') {
        const struct value_t *literal = ((const struct val *)expr->l)->val;
        if (!literal || literal->type != T_int)
            return ByteLiteralKind::NotLiteral;
        long long inner = ((const struct int_value_t *)literal)->value;
        if (inner == LLONG_MIN)
            return ByteLiteralKind::OutOfRange;
        number = -inner;
    } else {
        return ByteLiteralKind::NotLiteral;
    }
    value = number;
    return number >= 0 && number <= 255 ? ByteLiteralKind::InRange
                                        : ByteLiteralKind::OutOfRange;
}

static const TypeNode *single_non_null_type(const TypeNode *type) {
    if (!type)
        return nullptr;
    if (type->kind != TYPE_UNION)
        return type;
    const TypeNode *only = nullptr;
    for (const TypeNode *member : type->args) {
        if (!member || member->kind == TYPE_NULL)
            continue;
        if (only)
            return nullptr;
        only = member;
    }
    return only;
}

namespace {

/* One hard-coded relation between two runtime type kinds.  `Same` is
 * containment (match_type), `Convert` is an implicit scalar conversion,
 * `Narrow` is a runtime narrowing of an open numeric supertype. */
struct kind_relation_entry {
    enum type_constraint_kind actual;
    enum type_constraint_kind expected;
    StoreRelation relation;
};

constexpr kind_relation_entry kKindRelations[] = {
    /* Capability and handle families. */
    {TYPE_TCP_SOCKET, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_TCP_LISTENER, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_UDP_SOCKET, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_LISTENER, TYPE_SOCKET, StoreRelation::Same},
    {TYPE_TCP_LISTENER, TYPE_LISTENER, StoreRelation::Same},
    {TYPE_TCP_SOCKET, TYPE_STREAM, StoreRelation::Same},
    {TYPE_FILE, TYPE_STREAM, StoreRelation::Same},
    {TYPE_PROCESS_PIPE, TYPE_STREAM, StoreRelation::Same},
    {TYPE_THREAD_ENDPOINT, TYPE_ENDPOINT, StoreRelation::Same},
    {TYPE_THREAD_FUTURE, TYPE_JOB, StoreRelation::Same},
    {TYPE_WORKER_JOB, TYPE_JOB, StoreRelation::Same},
    {TYPE_PROCESS, TYPE_PROCESS_HANDLE, StoreRelation::Same},

    /* `number` is the numeric supertype. */
    {TYPE_INT, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_FLOAT, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_NUMBER, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_BYTE, TYPE_NUMBER, StoreRelation::Same},
    {TYPE_NUMBER, TYPE_INT, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_FLOAT, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_BYTE, StoreRelation::Narrow},
    {TYPE_NUMBER, TYPE_CHAR, StoreRelation::Narrow},

    /* Implicit scalar conversions. */
    {TYPE_BYTE, TYPE_INT, StoreRelation::Convert},
    {TYPE_CHAR, TYPE_INT, StoreRelation::Convert},
    {TYPE_INT, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_BYTE, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_CHAR, TYPE_FLOAT, StoreRelation::Convert},
    {TYPE_BYTE, TYPE_CHAR, StoreRelation::Convert},
};

/* One named-type conversion.  A null source name matches `actual_kind`
 * instead of a named type; a null target name matches `target_kind`. */
struct named_conversion_entry {
    const char *source;
    const char *name;
    enum type_constraint_kind actual_kind;
    const char *target_source;
    const char *target_name;
    enum type_constraint_kind target_kind;
};

constexpr named_conversion_entry kNamedConversions[] = {
    /* Numeric scalars build a Complex value. */
    {nullptr, nullptr, TYPE_INT, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_FLOAT, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_NUMBER, "std.complex", "Complex", TYPE_INVALID},
    {nullptr, nullptr, TYPE_BYTE, "std.complex", "Complex", TYPE_INVALID},

    /* Linear-algebra views. */
    {"std.linalg", "MatrixLine", TYPE_INVALID, nullptr, nullptr,
     TYPE_NUMBER},
    {"std.linalg", "MatrixLine", TYPE_INVALID, nullptr, nullptr,
     TYPE_FLOAT},
    {"std.linalg", "MatrixLine", TYPE_INVALID, "std.linalg", "Matrix",
     TYPE_INVALID},
    {"std.linalg", "MatrixLine", TYPE_INVALID, "std.linalg", "Vector",
     TYPE_INVALID},
    {"std.linalg", "Matrix", TYPE_INVALID, "std.linalg", "Vector",
     TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.linalg",
     "ComplexMatrix", TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.linalg",
     "ComplexVector", TYPE_INVALID},
    {"std.linalg", "ComplexMatrixLine", TYPE_INVALID, "std.complex",
     "Complex", TYPE_INVALID},
    {"std.linalg", "ComplexMatrix", TYPE_INVALID, "std.linalg",
     "ComplexVector", TYPE_INVALID},
};

bool named_type_is(const TypeNode *type, const char *source,
                   const char *name) {
    if (!type || type->kind != TYPE_NAMED || !name)
        return false;
    structtype_lookup_result lookup;
    if (!lookup_named_type(type, lookup))
        return false;
    const type_def *def =
        lookup.structure
            ? static_cast<const type_def *>(lookup.structure)
            : static_cast<const type_def *>(lookup.enumeration);
    if (!def)
        return false;
    return def->package == source && def->name == name;
}

} // namespace

bool lookup_kind_relation(enum type_constraint_kind actual,
                          enum type_constraint_kind expected,
                          StoreRelation &relation) {
    for (const kind_relation_entry &entry : kKindRelations) {
        if (entry.actual != actual || entry.expected != expected)
            continue;
        relation = entry.relation;
        return true;
    }
    return false;
}

bool lookup_named_conversion(const TypeNode *actual,
                             const TypeNode *expected) {
    if (!actual || !expected)
        return false;
    for (const named_conversion_entry &entry : kNamedConversions) {
        const bool actual_matches =
            entry.name ? named_type_is(actual, entry.source, entry.name)
                       : actual->kind == entry.actual_kind;
        if (!actual_matches)
            continue;
        const bool target_matches =
            entry.target_name
                ? named_type_is(expected, entry.target_source,
                                entry.target_name)
                : expected->kind == entry.target_kind;
        if (target_matches)
            return true;
    }
    return false;
}

bool scalar_implicit_conversion(const TypeNode *actual,
                                const TypeNode *expected) {
    const TypeNode *source = single_non_null_type(actual);
    const TypeNode *target = single_non_null_type(expected);
    if (!source || !target)
        return false;
    StoreRelation relation;
    if (lookup_kind_relation(source->kind, target->kind, relation) &&
        relation == StoreRelation::Convert)
        return true;
    return lookup_named_conversion(source, target);
}

bool needs_static_check(const TypeNode *type) {
    if (!type || type->kind == TYPE_ANY)
        return false;
    if (type->kind == TYPE_BYTE)
        return true;
    if (type->kind == TYPE_UNION) {
        for (const TypeNode *member : type->args) {
            if (!member || member->kind == TYPE_ANY)
                return false;
        }
        return true;
    }
    if (type->kind == TYPE_INTERSECTION)
        return true;
    if (type->kind == TYPE_TCP_SOCKET || type->kind == TYPE_TCP_LISTENER ||
        type->kind == TYPE_UDP_SOCKET || type->kind == TYPE_WEBSOCKET ||
        type->kind == TYPE_SOCKET || type->kind == TYPE_LISTENER ||
        type->kind == TYPE_STREAM || type->kind == TYPE_WORKER_POOL ||
        type->kind == TYPE_WORKER_JOB || type->kind == TYPE_THREAD ||
        type->kind == TYPE_THREAD_MESSAGE ||
        type->kind == TYPE_THREAD_ENDPOINT || type->kind == TYPE_THREAD_POOL ||
        type->kind == TYPE_THREAD_FUTURE || type->kind == TYPE_ENDPOINT ||
        type->kind == TYPE_JOB || type->kind == TYPE_PROCESS ||
        type->kind == TYPE_PROCESS_IO || type->kind == TYPE_PROCESS_PIPE ||
        type->kind == TYPE_PROCESS_HANDLE || type->kind == TYPE_FILE)
        return true;
    if (type->kind == TYPE_NAMED) {
        if (!type->args.empty())
            return true;
        structtype_lookup_result lookup;
        if (lookup_named_type(type, lookup) && lookup.protocol &&
            lookup.protocol->builtin_kind != PROTOCOL_BUILTIN_NONE)
            return true;
        if (lookup_named_type(type, lookup) && lookup.enumeration)
            return true;
    }
    if (has_concrete_container_arg(type))
        return true;
    if (type_is_function_signature(type)) {
        for (const TypeNode *arg : type->args) {
            if (arg && arg->kind != TYPE_ANY)
                return true;
        }
    }
    return false;
}

bool ref_unwrap_matches(const TypeNode *actual, const TypeNode *expected) {
    if (!actual || actual->kind != TYPE_REF || actual->nullable || !expected)
        return false;
    const TypeNode *inner = type_element(actual, 0);
    if (!inner)
        return false;
    if (expected->kind == TYPE_UNION) {
        /* As-is priority: a concrete member that accepts the handle, or a
         * protocol member exactly matching the inner type (ref P).  A
         * protocol merely satisfied by the target does not win. */
        for (const TypeNode *member : expected->args) {
            if (!member)
                continue;
            structtype_lookup_result lookup;
            if (lookup_named_type(member, lookup) && lookup.protocol) {
                if (type_equal(inner, member))
                    return false;
                continue;
            }
            if (match_type(actual, member) == MatchResult::Ok)
                return false;
        }
        /* Count concrete members; prefer the most specific match. */
        std::vector<const TypeNode *> matches;
        for (const TypeNode *member : expected->args) {
            if (!member)
                continue;
            structtype_lookup_result lookup;
            if (lookup_named_type(member, lookup) && lookup.protocol)
                continue;
            if (match_type(inner, member) == MatchResult::Ok)
                matches.push_back(member);
        }
        if (matches.size() == 1)
            return true;
        if (matches.size() < 2)
            return false;
        int best_count = 0;
        for (const TypeNode *candidate : matches) {
            bool accepts_all = true;
            for (const TypeNode *other : matches) {
                if (other == candidate)
                    continue;
                if (match_type(candidate, other) != MatchResult::Ok) {
                    accepts_all = false;
                    break;
                }
            }
            if (accepts_all)
                ++best_count;
        }
        return best_count == 1;
    }
    /* A member that already accepts the handle wins: keep the ref. */
    if (match_type(actual, expected) == MatchResult::Ok)
        return false;
    /* Protocols never trigger an implicit unwrap.  Other targets (scalars,
     * containers, named types) unwrap to a snapshot when the inner value
     * stores into them. */
    structtype_lookup_result lookup;
    if (lookup_named_type(expected, lookup) && lookup.protocol)
        return false;
    return inner->kind == TYPE_ANY ||
           match_type(inner, expected) == MatchResult::Ok ||
           scalar_implicit_conversion(inner, expected);
}

StoreRelation type_store_relation(const TypeNode *actual,
                                  const TypeNode *expected,
                                  bool allow_unwrap) {
    if (!expected || expected->kind == TYPE_ANY)
        return StoreRelation::Same;
    if (!actual)
        return StoreRelation::Unknown;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_VAR ||
        type_contains_vars(actual))
        return StoreRelation::Unknown;
    /* A null-typed slot is effectively dynamic (extras rely on
     * `let cache = null;` then assigning a real value): the runtime
     * decides what it accepts. */
    if (expected->kind == TYPE_NULL)
        return StoreRelation::Unknown;
    const MatchResult matched = match_type(actual, expected);
    if (matched == MatchResult::Ok)
        return StoreRelation::Same;
    if (scalar_implicit_conversion(actual, expected))
        return StoreRelation::Convert;
    if (allow_unwrap && ref_unwrap_matches(actual, expected))
        return StoreRelation::Unwrap;
    if (matched == MatchResult::Unknown)
        return StoreRelation::Unknown;
    /* `number` is an open numeric supertype: the runtime narrows it. */
    StoreRelation kind_relation;
    if (lookup_kind_relation(actual->kind, expected->kind, kind_relation) &&
        kind_relation == StoreRelation::Narrow)
        return StoreRelation::Narrow;
    /* A widened union may still hold an acceptable value. */
    if (actual->kind == TYPE_UNION) {
        bool narrowed = false;
        for (const TypeNode *member : actual->args) {
            if (!member)
                continue;
            const StoreRelation member_relation =
                type_store_relation(member, expected, allow_unwrap);
            if (member_relation == StoreRelation::Mismatch)
                continue;
            if (member_relation == StoreRelation::Unknown)
                return StoreRelation::Unknown;
            narrowed = true;
        }
        if (narrowed)
            return StoreRelation::Narrow;
    }
    /* A named struct with a constructor can be built from the value at the
     * store boundary; the runtime checks the constructor signature. */
    if (expected->kind == TYPE_NAMED) {
        structtype_lookup_result lookup;
        if (lookup_named_type(expected, lookup) && lookup.structure &&
            structtype_constructor(lookup.structure))
            return StoreRelation::Unknown;
    }
    return StoreRelation::Mismatch;
}

namespace {

/* Replace open `any`/type-variable holes in `actual` with the corresponding
 * slots of the store constraint.  Returns nullptr when the shapes do not
 * line up (so callers can keep the original type or fall back to the
 * constraint). */
const TypeNode *refine_store_holes(const TypeNode *actual,
                                   const TypeNode *expected) {
    if (!actual || !expected)
        return nullptr;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_VAR ||
        actual->kind == TYPE_INVALID || type_contains_vars(actual))
        return expected;
    if (actual->kind != expected->kind)
        return nullptr;
    bool shaped = false;
    if (actual->kind == TYPE_NAMED) {
        if (actual->name != expected->name ||
            actual->source != expected->source)
            return nullptr;
        shaped = true;
    } else if (type_container_arity(actual->kind) > 0) {
        shaped = true;
    }
    if (!shaped)
        return nullptr;
    if (actual->args.empty() && !expected->args.empty())
        return expected;
    if (actual->args.size() != expected->args.size())
        return nullptr;
    if (actual->args.empty())
        return nullptr;
    std::vector<const TypeNode *> args;
    args.reserve(actual->args.size());
    bool changed = false;
    for (std::size_t i = 0; i < actual->args.size(); ++i) {
        const TypeNode *arg = actual->args[i];
        const TypeNode *wanted = expected->args[i];
        if (!wanted) {
            args.push_back(arg);
            continue;
        }
        const TypeNode *refined = refine_store_holes(arg, wanted);
        if (!refined && arg && arg->kind == TYPE_UNION) {
            std::vector<const TypeNode *> members;
            bool member_changed = false;
            for (const TypeNode *member : arg->args) {
                const TypeNode *next =
                    refine_store_holes(member, wanted);
                if (next && next != member) {
                    members.push_back(next);
                    member_changed = true;
                } else {
                    members.push_back(member);
                }
            }
            if (member_changed)
                refined = minimize_union(
                    type_container(TYPE_UNION, members));
        }
        if (refined && refined != arg) {
            args.push_back(refined);
            changed = true;
        } else {
            args.push_back(arg);
        }
    }
    if (!changed)
        return nullptr;
    return type_rebuild(actual, args, actual->rest);
}

const TypeNode *weak_store_target(const TypeNode *actual,
                                 const TypeNode *expected) {
    if (!actual || actual->kind != TYPE_REF || !expected)
        return nullptr;
    if (match_type(actual, expected) == MatchResult::Mismatch)
        return nullptr;
    const TypeNode *weak = nullptr;
    if (expected->kind == TYPE_WEAK) {
        weak = expected;
    } else if (expected->kind == TYPE_UNION) {
        std::size_t non_null = 0;
        for (const TypeNode *member : expected->args) {
            if (!member || member->kind == TYPE_NULL)
                continue;
            ++non_null;
            if (member->kind != TYPE_WEAK)
                return nullptr;
            weak = member;
        }
        if (non_null != 1)
            return nullptr;
    }
    if (!weak)
        return nullptr;
    const TypeNode *inner = type_element(actual, 0);
    if (inner && inner->kind != TYPE_ANY)
        return type_container(TYPE_WEAK, {inner});
    return weak;
}

} // namespace

const TypeNode *store_result_type(const TypeNode *actual,
                                  const TypeNode *expected) {
    if (!expected || expected->kind == TYPE_ANY)
        return actual ? actual : type_any();
    if (!actual)
        return expected;
    /* A bare `callable` annotation constrains the store but should not erase
     * an inferred function signature (including still-open implicit generic
     * parameters).  Keeping the signature lets later calls and decorator
     * wrappers use the precise parameter/result types. */
    if (expected->kind == TYPE_CALLABLE && expected->args.empty() &&
        type_is_function_signature(actual))
        return actual;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_VAR ||
        actual->kind == TYPE_INVALID || type_contains_vars(actual))
        return expected;
    if (actual->kind == TYPE_UNION) {
        std::vector<const TypeNode *> members;
        for (const TypeNode *member : actual->args) {
            if (!member)
                continue;
            if (type_store_relation(member, expected) ==
                StoreRelation::Mismatch)
                continue;
            const TypeNode *stored =
                store_result_type(member, expected);
            if (stored)
                members.push_back(stored);
        }
        if (members.empty())
            return expected;
        if (members.size() == 1)
            return members.front();
        return minimize_union(type_container(TYPE_UNION, members));
    }
    if (const TypeNode *weak = weak_store_target(actual, expected))
        return weak;
    const StoreRelation relation =
        type_store_relation(actual, expected, true);
    switch (relation) {
        case StoreRelation::Same: {
            if (const TypeNode *refined =
                    refine_store_holes(actual, expected))
                return refined;
            return actual;
        }
        case StoreRelation::Convert: {
            const TypeNode *target = single_non_null_type(expected);
            return target ? strip_nullable(target) : expected;
        }
        case StoreRelation::Unwrap: {
            const TypeNode *inner = type_element(actual, 0);
            if (inner)
                return store_result_type(inner, expected);
            return expected;
        }
        case StoreRelation::Narrow: {
            const TypeNode *target = single_non_null_type(expected);
            return target ? strip_nullable(target) : expected;
        }
        case StoreRelation::Unknown: {
            if (const TypeNode *refined =
                    refine_store_holes(actual, expected))
                return refined;
            return expected;
        }
        case StoreRelation::Mismatch:
        default:
            return expected;
    }
}

namespace {

/* Runtime side of the union unwrap rule.  Mirrors ref_unwrap_matches:
 * as-is priority (concrete member accepting the handle, or a protocol member
 * exactly matching the inner type), then the most specific concrete match.
 * Protocols never trigger an implicit unwrap. */
bool static_detail_unique_match(const void *detail,
                                const struct value_t *target) {
    if (!detail || !target)
        return false;
    const TypeNode *type = static_cast<const TypeNode *>(detail);
    if (type->kind != TYPE_UNION)
        return false;
    const TypeNode *inner = value_static_type(target);
    if (!inner)
        return false;
    const TypeNode *handle = type_container(TYPE_REF, {inner});
    for (const TypeNode *member : type->args) {
        if (!member)
            continue;
        structtype_lookup_result lookup;
        if (lookup_named_type(member, lookup) && lookup.protocol) {
            if (type_equal(inner, member))
                return false;
            continue;
        }
        if (match_type(handle, member) == MatchResult::Ok)
            return false;
    }
    std::vector<const TypeNode *> matches;
    for (const TypeNode *member : type->args) {
        if (!member)
            continue;
        structtype_lookup_result lookup;
        if (lookup_named_type(member, lookup) && lookup.protocol)
            continue;
        if (match_type(inner, member) == MatchResult::Ok)
            matches.push_back(member);
    }
    if (matches.size() == 1)
        return true;
    if (matches.size() < 2)
        return false;
    int best_count = 0;
    for (const TypeNode *candidate : matches) {
        bool accepts_all = true;
        for (const TypeNode *other : matches) {
            if (other == candidate)
                continue;
            if (match_type(candidate, other) != MatchResult::Ok) {
                accepts_all = false;
                break;
            }
        }
        if (accepts_all)
            ++best_count;
    }
    return best_count == 1;
}

struct unique_matcher_installer {
    unique_matcher_installer() {
        set_type_detail_unique_matcher(&static_detail_unique_match);
    }
};
unique_matcher_installer g_unique_matcher_installer;

} // namespace

const TypeNode *join_types(const TypeNode *a, const TypeNode *b) {    if (!a)
        return b ? normalize_nullable(b) : type_any();
    if (!b)
        return normalize_nullable(a);
    a = normalize_nullable(a);
    b = normalize_nullable(b);
    if (a == b)
        return a;
    if (a->kind == TYPE_ANY || b->kind == TYPE_ANY)
        return type_any();
    if (a->kind == TYPE_INVALID || b->kind == TYPE_INVALID)
        return type_any();
    if ((a->kind == TYPE_INT || a->kind == TYPE_FLOAT ||
         a->kind == TYPE_NUMBER) &&
        (b->kind == TYPE_INT || b->kind == TYPE_FLOAT ||
         b->kind == TYPE_NUMBER))
        return type_builtin(TYPE_NUMBER);
    if (a->kind == TYPE_NAMED && b->kind == TYPE_NAMED &&
        a->name == b->name && a->source == b->source)
        return a;

    if (a->kind == TYPE_UNION || b->kind == TYPE_UNION) {
        auto contains = [](const TypeNode *type, const TypeNode *item) {
            for (const TypeNode *arg : type->args) {
                if (arg == item)
                    return true;
            }
            return false;
        };
        if (a->kind == TYPE_UNION && contains(a, b))
            return a;
        if (b->kind == TYPE_UNION && contains(b, a))
            return b;
        std::vector<const TypeNode *> args;
        auto add_unique = [&](const TypeNode *type) {
            if (type->kind == TYPE_UNION) {
                for (const TypeNode *arg : type->args) {
                    bool found = false;
                    for (const TypeNode *existing : args) {
                        if (existing == arg) {
                            found = true;
                            break;
                        }
                    }
                    if (!found)
                        args.push_back(arg);
                }
                return;
            }
            for (const TypeNode *existing : args) {
                if (existing == type)
                    return;
            }
            args.push_back(type);
        };
        add_unique(a);
        add_unique(b);
        return minimize_union(type_container(TYPE_UNION, args));
    }

    if (a->kind == b->kind && type_container_arity(a->kind) > 0 &&
        a->args.size() == b->args.size()) {
        std::vector<const TypeNode *> args;
        args.reserve(a->args.size());
        for (std::size_t i = 0; i < a->args.size(); ++i)
            args.push_back(join_types(a->args[i], b->args[i]));
        return type_container(a->kind, args, a->nullable || b->nullable);
    }
    return type_container(TYPE_UNION, {a, b});
}

const TypeNode *type_union(const TypeNode *a, const TypeNode *b) {
    return join_types(a, b);
}

const TypeNode *type_intersect(const TypeNode *a, const TypeNode *b) {
    if (!a || !b)
        return nullptr;
    a = normalize_nullable(a);
    b = normalize_nullable(b);
    if (a == b)
        return a;
    /* `any` is the top type: it adds no information to an intersection. */
    if (a->kind == TYPE_ANY)
        return b;
    if (b->kind == TYPE_ANY)
        return a;
    if (a->kind == TYPE_INVALID || b->kind == TYPE_INVALID)
        return nullptr;
    if (a->kind == TYPE_UNION) {
        std::vector<const TypeNode *> members;
        for (const TypeNode *member : a->args) {
            if (const TypeNode *item = type_intersect(member, b))
                members.push_back(item);
        }
        if (members.empty())
            return nullptr;
        return minimize_union(type_container(TYPE_UNION, members));
    }
    if (b->kind == TYPE_UNION)
        return type_intersect(b, a);
    if (a->kind == TYPE_INTERSECTION) {
        for (const TypeNode *member : a->args) {
            if (match_type(member, b) == MatchResult::Ok)
                return a;
        }
        std::vector<const TypeNode *> members(a->args.begin(),
                                             a->args.end());
        members.push_back(b);
        return type_container(TYPE_INTERSECTION, members);
    }
    if (b->kind == TYPE_INTERSECTION)
        return type_intersect(b, a);
    const MatchResult forward = match_type(a, b);
    if (forward == MatchResult::Ok)
        return a;
    const MatchResult reverse = match_type(b, a);
    if (reverse == MatchResult::Ok)
        return b;
    /* Protocol constraints are open: a type may still satisfy both even
     * when neither side can be decided yet. */
    structtype_lookup_result lookup;
    const bool protocol =
        (a->kind == TYPE_NAMED && lookup_named_type(a, lookup) &&
         lookup.protocol) ||
        (b->kind == TYPE_NAMED && lookup_named_type(b, lookup) &&
         lookup.protocol);
    if (protocol &&
        (forward == MatchResult::Unknown ||
         reverse == MatchResult::Unknown))
        return type_container(TYPE_INTERSECTION, {a, b});
    return nullptr;
}

namespace {

/* True when `general` accepts every value of `specific` and therefore makes
 * it redundant as a union member.  Protocol members never swallow concrete
 * ones: keeping the concrete member is more useful for hover and calls. */
bool union_member_accepts(const TypeNode *general, const TypeNode *specific) {
    if (!general || !specific || general == specific)
        return false;
    if (general->kind == TYPE_ANY)
        return true;
    if (general->kind == TYPE_VAR || general->kind == TYPE_INVALID)
        return false;
    if (general->kind == TYPE_NAMED && specific->kind != TYPE_NAMED)
        return false;
    if (general->kind == TYPE_NAMED && specific->kind == TYPE_NAMED &&
        (general->source != specific->source ||
         general->name != specific->name))
        return false;
    if (match_type(specific, general) != MatchResult::Ok)
        return false;
    return match_type(general, specific) != MatchResult::Ok ||
           general->args.size() > specific->args.size();
}

} // namespace

const TypeNode *minimize_union(const TypeNode *type) {
    if (!type)
        return type_any();
    if (type->kind != TYPE_UNION)
        return normalize_nullable(type);
    std::vector<const TypeNode *> members;
    std::vector<const TypeNode *> pending(type->args.rbegin(),
                                          type->args.rend());
    while (!pending.empty()) {
        const TypeNode *member = pending.back();
        pending.pop_back();
        if (!member)
            member = type_any();
        if (member->kind == TYPE_UNION) {
            for (auto it = member->args.rbegin(); it != member->args.rend();
                 ++it)
                pending.push_back(*it);
            continue;
        }
        if (member->kind == TYPE_ANY)
            return type_any();
        bool seen = false;
        for (const TypeNode *existing : members) {
            if (existing == member) {
                seen = true;
                break;
            }
        }
        if (!seen)
            members.push_back(member);
    }
    std::vector<const TypeNode *> kept;
    kept.reserve(members.size());
    for (std::size_t i = 0; i < members.size(); ++i) {
        bool redundant = false;
        for (std::size_t j = 0; j < members.size() && !redundant; ++j) {
            if (i != j && union_member_accepts(members[j], members[i]))
                redundant = true;
        }
        if (!redundant)
            kept.push_back(members[i]);
    }
    if (kept.empty())
        return type_any();
    if (kept.size() == 1)
        return kept[0];
    /* `number` is exactly the union of the numeric scalar types, so a
     * union of int/float members is the same type as `number`. */
    bool numeric_union = true;
    for (const TypeNode *member : kept) {
        if (!member || (member->kind != TYPE_INT &&
                        member->kind != TYPE_FLOAT &&
                        member->kind != TYPE_NUMBER)) {
            numeric_union = false;
            break;
        }
    }
    if (numeric_union)
        return type_builtin(TYPE_NUMBER, type->nullable);
    return type_container(TYPE_UNION, kept, type->nullable);
}

bool flatten_path(const struct ast *node, std::string &out) {
    if (!node)
        return false;
    if (node->nodetype == 'N') {
        out = ((const struct symref *)node)->name
                  ? ((const struct symref *)node)->name
                  : "";
        return true;
    }
    if (node->nodetype == 'j') {
        const struct ast *right = node->r;
        if (!right || right->nodetype != 'V')
            return false;
        const struct value_t *value = ((const struct val *)right)->val;
        if (!value || value->type != T_string)
            return false;
        std::string base;
        if (!flatten_path(node->l, base))
            return false;
        out = base;
        out += '.';
        out += ((const struct string_value_t *)value)->value;
        return true;
    }
    return false;
}

void collect_call_args(struct ast *args, std::vector<struct ast *> &out) {
    if (!args)
        return;
    if (args->nodetype == 'L') {
        collect_call_args(args->l, out);
        collect_call_args(args->r, out);
        return;
    }
    out.push_back(args);
}

std::string last_path_component(const std::string &path) {
    std::size_t dot = path.rfind('.');
    if (dot == std::string::npos)
        return path;
    return path.substr(dot + 1);
}

std::string canonical_builtin_path(const std::string &path,
                                   const std::string &source) {
    if (path.empty())
        return path;
    std::size_t dot = path.find('.');
    std::string first =
        dot == std::string::npos ? path : path.substr(0, dot);
    std::string rest =
        dot == std::string::npos ? std::string() : path.substr(dot);

    if (first == "std")
        return path;

    auto source_it = g_import_aliases.find(source);
    if (source_it != g_import_aliases.end()) {
        auto alias_it = source_it->second.find(first);
        if (alias_it != source_it->second.end())
            return alias_it->second + rest;
    }

    if (first == "list" || first == "dict" || first == "set" ||
        first == "deque" || first == "heap")
        return "std." + path;
    return path;
}

const TypeNode *tuple_pattern_param_type(struct symlist *item) {
    if (!item || item->type || item->variadic)
        return nullptr;
    const struct pattern_node *pattern =
        (const struct pattern_node *)symlist_pattern_ast(item);
    if (!pattern || pattern->nodetype != NODE_PATTERN_TUPLE)
        return nullptr;
    std::size_t count = 0;
    for (const struct pattern_node *node =
             (const struct pattern_node *)pattern->items;
         node; node = (const struct pattern_node *)node->next)
        ++count;
    if (count < 2)
        return nullptr;
    std::vector<const TypeNode *> args(count, type_any());
    return type_container(count == 2 ? TYPE_PAIR : TYPE_TUPLE, args);
}

FunctionSig signature_from_symlist(struct symlist *sl, bool skip_self) {
    FunctionSig sig;
    bool skipped = false;
    for (struct symlist *item = sl; item; item = item->next) {
        if (skip_self && !skipped) {
            skipped = true;
            continue;
        }
        const TypeNode *type = type_from_constraint(item->type);
        if (!item->type) {
            if (const TypeNode *implied = tuple_pattern_param_type(item))
                type = implied;
        }
        if (item->variadic) {
            sig.variadic = true;
            sig.rest = type;
        } else {
            sig.params.push_back(type);
            if (item->has_default)
                ++sig.optional_params;
        }
    }
    return sig;
}

void apply_inferred_param_types(const struct function_code *code,
                                FunctionSig &sig, bool skip_self) {
    if (!code || code->inferred_param_types.empty())
        return;
    std::size_t sym_index = 0;
    std::size_t param_index = 0;
    bool skipped_self = false;
    for (struct symlist *item = code->sl; item;
         item = item->next, ++sym_index) {
        if (skip_self && !skipped_self) {
            skipped_self = true;
            continue;
        }
        const bool has_type =
            sym_index < code->inferred_param_types.size() &&
            code->inferred_param_types[sym_index] != nullptr;
        const TypeNode *type =
            has_type ? static_cast<const TypeNode *>(
                           code->inferred_param_types[sym_index])
                     : nullptr;
        if (item->variadic) {
            if (type)
                sig.rest = type;
            continue;
        }
        if (type && param_index < sig.params.size())
            sig.params[param_index] = type;
        ++param_index;
    }
}

const TypeNode *signature_result_type(const FunctionSig &sig) {
    const TypeNode *result = sig.result ? sig.result : type_any();
    if (sig.is_generator) {
        if (result->kind == TYPE_GENERATOR)
            return result;
        return type_container(
            TYPE_GENERATOR,
            {result, sig.generator_send ? sig.generator_send : type_any()});
    }
    return result;
}

struct ast *find_single_return(struct ast *node, int &count) {
    if (!node)
        return NULL;
    if (node->nodetype == 'R') {
        ++count;
        return count == 1 ? ((struct fnret *)node)->v : NULL;
    }
    if (node->nodetype == 'L') {
        struct ast *left = find_single_return(node->l, count);
        struct ast *right = find_single_return(node->r, count);
        return count == 1 ? (left ? left : right) : NULL;
    }
    if (node->nodetype == 'X')
        return find_single_return(((struct nscope *)node)->ast, count);
    return NULL;
}

FunctionSig method_signature_from_code(const struct function_code *code) {
    FunctionSig sig;
    if (!code)
        return sig;
    sig = signature_from_symlist(code->sl, true);
    apply_inferred_param_types(code, sig, true);
    const struct type_constraint *ret =
        code->ret_type ? code->ret_type.get()
                       : code->inferred_ret_type.get();
    sig.result = ret ? type_from_constraint(ret) : type_any();
    sig.is_generator = code->is_generator;
    return sig;
}

FunctionSig method_signature_from_def(const struct funcdef *def) {
    FunctionSig sig;
    if (!def)
        return sig;
    sig = signature_from_symlist(def->sl, true);
    sig.result = def->ret_type ? type_from_constraint(def->ret_type)
                               : type_any();
    sig.is_generator = def->is_generator;
    return sig;
}

bool lookup_named_type(const TypeNode *type,
                       structtype_lookup_result &out) {
    if (!type || type->kind != TYPE_NAMED)
        return false;
    out = structtype_lookup_result();

    const char *logical_module = diag_current_package_name().c_str();
    const char *resolved_source = type->source.c_str();
    std::string selected_source;
    std::string selected_name = type->name;
    auto source_it = g_selective_imports.find(type->source);
    if (source_it != g_selective_imports.end()) {
        auto alias_it = source_it->second.find(type->name);
        if (alias_it != source_it->second.end()) {
            selected_source = alias_it->second;
            resolved_source = selected_source.c_str();
            auto name_it = g_selective_import_names.find(type->source);
            if (name_it != g_selective_import_names.end()) {
                auto original_it = name_it->second.find(type->name);
                if (original_it != name_it->second.end())
                    selected_name = original_it->second;
            }
        }
    }

    struct_def *structure =
        structtype_find_struct(resolved_source, selected_name.c_str());
    if (!structure)
        structure = structtype_find_struct_by_name(logical_module,
                                                   selected_name.c_str(), NULL);
    if (!structure && !selected_source.empty())
        structure = structtype_find_struct_by_name(NULL, selected_name.c_str(),
                                                   NULL);
    if (structure) {
        out.kind = STRUCTTYPE_LOOKUP_STRUCT;
        out.structure = structure;
        return true;
    }
    enum_def *enumeration =
        structtype_find_enum(resolved_source, selected_name.c_str());
    if (!enumeration)
        enumeration = structtype_find_enum_by_name(logical_module,
                                                   selected_name.c_str(), NULL);
    if (!enumeration && !selected_source.empty())
        enumeration = structtype_find_enum_by_name(NULL, selected_name.c_str(),
                                                   NULL);
    if (enumeration) {
        out.kind = STRUCTTYPE_LOOKUP_ENUM;
        out.enumeration = enumeration;
        return true;
    }
    protocol_def *protocol =
        structtype_find_protocol(resolved_source, selected_name.c_str());
    if (!protocol)
        protocol = structtype_find_protocol_by_name(logical_module,
                                                    selected_name.c_str(), NULL);
    if (!protocol && !selected_source.empty())
        protocol = structtype_find_protocol_by_name(NULL, selected_name.c_str(),
                                                    NULL);
    if (protocol) {
        out.kind = STRUCTTYPE_LOOKUP_PROTOCOL;
        out.protocol = protocol;
        return true;
    }

    std::string error;
    return structtype_lookup_type(resolved_source,
                                  diag_current_package_name().c_str(),
                                  selected_name.c_str(), out, error) ==
           STRUCTTYPE_LOOKUP_FOUND;
}



bool type_is_exact_closed(const TypeNode *type) {
    if (!type || type->nullable || !type->args.empty())
        return false;
    switch (type->kind) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_BOOL:
        case TYPE_STRING:
        case TYPE_CHAR:
        case TYPE_BYTE:
        case TYPE_BYTES:
        case TYPE_TENSOR:
        case TYPE_ERROR:
        case TYPE_NULL:
        case TYPE_LIST:
        case TYPE_DICT:
        case TYPE_DEQUE:
        case TYPE_HEAP:
        case TYPE_SET:
            return true;
        case TYPE_NAMED: {
            structtype_lookup_result lookup;
            if (!lookup_named_type(type, lookup) || lookup.protocol)
                return false;
            const type_def *def =
                lookup.structure
                    ? static_cast<const type_def *>(lookup.structure)
                    : (lookup.enumeration
                           ? static_cast<const type_def *>(lookup.enumeration)
                           : nullptr);
            return def && def->generic_params.empty();
        }
        default:
            return false;
    }
}

bool exact_closed_types_equal(const TypeNode *a, const TypeNode *b) {
    if (!a || !b || !type_is_exact_closed(a) || !type_is_exact_closed(b))
        return false;
    if (a == b)
        return true;
    if (a->kind != b->kind)
        return false;
    if (a->kind == TYPE_NAMED)
        return structtype_named_types_equal(
            a->source.c_str(), a->name.c_str(),
            b->source.c_str(), b->name.c_str());
    return true;
}

bool static_fastpath_enabled() {
    static const bool enabled = []() {
        const char *configured = std::getenv("SKI_STATIC_FASTPATH");
        if (!configured || !*configured)
            return true;
        return std::strcmp(configured, "0") != 0 &&
               std::strcmp(configured, "false") != 0 &&
               std::strcmp(configured, "off") != 0 &&
               std::strcmp(configured, "no") != 0;
    }();
    return enabled;
}

struct default_check_state {
    std::unordered_set<const type_def *> runtime_types;
    std::unordered_set<std::string> meta_types;
    int depth = 0;
};

static bool type_has_default_value_impl(const TypeNode *type,
                                        default_check_state &state) {
    if (!type || type->kind == TYPE_ANY || type->kind == TYPE_NULL ||
        type->kind == TYPE_VOID || type->kind == TYPE_VAR)
        return true;
    if (type->nullable)
        return true;
    if (state.depth > 256)
        return false;
    switch (type->kind) {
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
        case TYPE_PAIR:
        case TYPE_TUPLE:
            for (const TypeNode *arg : type->args) {
                state.depth++;
                bool ok = type_has_default_value_impl(arg, state);
                state.depth--;
                if (!ok)
                    return false;
            }
            return true;
        case TYPE_UNION: {
            for (const TypeNode *member : type->args) {
                if (!member || member->kind == TYPE_NULL)
                    return true;
            }
            for (const TypeNode *member : type->args) {
                state.depth++;
                bool ok = type_has_default_value_impl(member, state);
                state.depth--;
                if (ok)
                    return true;
            }
            return false;
        }
        case TYPE_NAMED: {
            structtype_lookup_result lookup;
            if (lookup_named_type(type, lookup)) {
                if (lookup.protocol)
                    return false;
                const type_def *def =
                    lookup.structure
                        ? static_cast<const type_def *>(lookup.structure)
                        : static_cast<const type_def *>(lookup.enumeration);
                if (!def || !state.runtime_types.insert(def).second)
                    return false;
                TypeBindings bindings;
                for (std::size_t i = 0; i < def->generic_params.size() &&
                                        i < type->args.size();
                     ++i) {
                    if (type->args[i])
                        bindings[def->generic_params[i]] = type->args[i];
                }
                auto fields_ok =
                    [&](const std::vector<field_def> &fields) {
                        for (const field_def &field : fields) {
                            if (field.default_value)
                                continue;
                            if (!field.implicit_default) {
                                state.runtime_types.erase(def);
                                return false;
                            }
                            const TypeNode *field_type =
                                type_from_constraint(&field.type);
                            if (!bindings.empty())
                                field_type =
                                    instantiate_type(field_type, bindings);
                            state.depth++;
                            bool ok = type_has_default_value_impl(field_type,
                                                                  state);
                            state.depth--;
                            if (!ok) {
                                state.runtime_types.erase(def);
                                return false;
                            }
                        }
                        return true;
                    };
                bool ok = true;
                if (lookup.structure) {
                    ok = fields_ok(lookup.structure->fields);
                } else if (lookup.enumeration &&
                           !lookup.enumeration->variants.empty()) {
                    ok = fields_ok(lookup.enumeration->variants[0].fields);
                } else {
                    ok = false;
                }
                state.runtime_types.erase(def);
                return ok;
            }
            std::string key = generic_defaults_key(type->source.c_str(),
                                                   type->name.c_str());
            auto meta = g_generic_type_meta.find(key);
            if (meta == g_generic_type_meta.end() ||
                !state.meta_types.insert(key).second)
                return false;
            const GenericTypeMeta &info = meta->second;
            TypeBindings bindings;
            for (std::size_t i = 0; i < info.params.size() &&
                                    i < type->args.size();
                 ++i) {
                if (type->args[i])
                    bindings[info.params[i]] = type->args[i];
            }
            auto check_meta_fields =
                [&](const ConstTypeMap &fields,
                    const std::unordered_set<std::string> &explicit_defaults) {
                    for (const auto &entry : fields) {
                        if (explicit_defaults.count(entry.first))
                            continue;
                        const TypeNode *field_type = entry.second;
                        if (!bindings.empty())
                            field_type = instantiate_type(field_type, bindings);
                        state.depth++;
                        bool ok =
                            type_has_default_value_impl(field_type, state);
                        state.depth--;
                        if (!ok) {
                            state.meta_types.erase(key);
                            return false;
                        }
                    }
                    return true;
                };
            bool ok = false;
            if (info.is_enum) {
                if (info.variants.empty()) {
                    state.meta_types.erase(key);
                    return false;
                }
                auto variant = info.variants.begin();
                auto explicit_defaults =
                    info.variant_fields_with_explicit_default.find(
                        variant->first);
                static const std::unordered_set<std::string> empty;
                ok = check_meta_fields(
                    variant->second,
                    explicit_defaults ==
                            info.variant_fields_with_explicit_default.end()
                        ? empty
                        : explicit_defaults->second);
            } else {
                ok = check_meta_fields(
                    info.fields, info.fields_with_explicit_default);
            }
            state.meta_types.erase(key);
            return ok;
        }
        default:
            return false;
    }
}

bool type_has_default_value(const TypeNode *type) {
    default_check_state state;
    return type_has_default_value_impl(type, state);
}

bool type_contains_vars(const TypeNode *type) {
    if (!type)
        return false;
    if (type->kind == TYPE_VAR)
        return true;
    for (const TypeNode *arg : type->args) {
        if (type_contains_vars(arg))
            return true;
    }
    return false;
}

const TypeNode *instantiate_type(const TypeNode *type,
                                 const TypeBindings &bindings) {
    constexpr int kMaxSubstitutionDepth = 512;
    struct expander {
        const TypeBindings &bindings;
        const TypeNode *run(const TypeNode *type, int depth) {
            if (!type)
                return type_any();
            if (depth > kMaxSubstitutionDepth)
                return type_any();
            if (type->kind == TYPE_VAR) {
                auto it = bindings.find(type->name);
                if (it == bindings.end() || !it->second)
                    return type_any();
                const TypeNode *bound = it->second;
                /* Follow variable-to-variable chains only; a bound
                 * container is returned as-is, matching the original
                 * substituted value.  The hop limit breaks cycles. */
                int hops = 0;
                while (bound->kind == TYPE_VAR && hops < kMaxSubstitutionDepth) {
                    if (bound == type)
                        break;
                    auto next = bindings.find(bound->name);
                    if (next == bindings.end() || !next->second ||
                        next->second == bound)
                        break;
                    bound = next->second;
                    ++hops;
                }
                if (hops >= kMaxSubstitutionDepth)
                    return type_any();
                if (type->nullable && !bound->nullable)
                    return type_nullable(bound);
                return bound;
            }
            if (type->args.empty())
                return type;
            std::vector<const TypeNode *> args;
            args.reserve(type->args.size());
            bool changed = false;
            for (const TypeNode *arg : type->args) {
                const TypeNode *instantiated = run(arg, depth + 1);
                args.push_back(instantiated);
                if (instantiated != arg)
                    changed = true;
            }
            const TypeNode *rest = type->rest
                                       ? run(type->rest, depth + 1)
                                       : nullptr;
            if (rest != type->rest)
                changed = true;
            if (!changed)
                return type;
            if (type->kind == TYPE_NAMED) {
                return type_named_generic(type->source.c_str(),
                                          type->name.c_str(), args,
                                          type->nullable);
            }
            if (type->kind == TYPE_CALLABLE ||
                type->kind == TYPE_FUNCTION ||
                type->kind == TYPE_BUILTIN) {
                return make_function_type(
                    type->kind, args, type->optional_params,
                    type->variadic, type->nullable, rest);
            }
            if (type->kind == TYPE_UNION)
                return minimize_union(
                    type_container(TYPE_UNION, args, type->nullable));
            return type_container(type->kind, args, type->nullable);
        }
    };
    expander expand{bindings};
    return expand.run(type, 0);
}

namespace {

/* True when `name` occurs in `type`, following bindings already recorded.
 * Used as the occurs-check before adding a new variable binding. */
bool type_occurs_in(const TypeNode *type, const std::string &name,
                    const TypeBindings &bindings, int depth) {
    if (!type)
        return false;
    if (depth > 512)
        return true;
    if (type->kind == TYPE_VAR) {
        if (type->name == name)
            return true;
        auto it = bindings.find(type->name);
        if (it == bindings.end() || !it->second || it->second == type)
            return false;
        return type_occurs_in(it->second, name, bindings, depth + 1);
    }
    for (const TypeNode *arg : type->args) {
        if (type_occurs_in(arg, name, bindings, depth + 1))
            return true;
    }
    return type_occurs_in(type->rest, name, bindings, depth + 1);
}

} // namespace

bool bind_type(const TypeNode *actual, const TypeNode *pattern,
               TypeBindings &bindings) {
    TypeMatchDepthGuard depth_guard;
    if (g_type_match_depth > 512)
        return false;
    if (!pattern)
        return true;
    if (!actual)
        actual = type_any();
    pattern = normalize_nullable(pattern);
    actual = normalize_nullable(actual);

    if (pattern->kind == TYPE_VAR) {
        if (pattern->name.empty())
            return true;
        /* Matching a variable against itself adds no binding. */
        if (actual->kind == TYPE_VAR && actual->name == pattern->name)
            return true;
        auto it = bindings.find(pattern->name);
        if (it == bindings.end()) {
            /* Reject cyclic constraints such as T = list[T]; callers turn
             * this into a type error instead of expanding forever. */
            if (type_occurs_in(actual, pattern->name, bindings, 0))
                return false;
            bindings[pattern->name] = actual;
            return true;
        }
        const TypeNode *bound = it->second;
        if (type_is_any(bound)) {
            if (!type_is_any(actual))
                bindings[pattern->name] = actual;
            return true;
        }
        if (type_is_any(actual))
            return true;
        return match_type(actual, bound) != MatchResult::Mismatch;
    }

    if (pattern->kind == TYPE_INTERSECTION) {
        for (const TypeNode *member : pattern->args) {
            if (!bind_type(actual, member, bindings))
                return false;
        }
        return true;
    }

    if (pattern->kind == TYPE_ANY || actual->kind == TYPE_ANY)
        return true;

    if (pattern->kind == TYPE_UNION) {
        bool pattern_has_null = false;
        for (const TypeNode *member : pattern->args) {
            if (member && member->kind == TYPE_NULL)
                pattern_has_null = true;
        }
        if (actual->kind == TYPE_NULL)
            return pattern_has_null;
        if (actual->kind == TYPE_UNION) {
            if (pattern_has_null) {
                const TypeNode *actual_base = strip_null_members(actual);
                const TypeNode *pattern_base = strip_null_members(pattern);
                if (actual_base != actual || pattern_base != pattern)
                    return bind_type(actual_base, pattern_base, bindings);
            }
        } else {
            for (const TypeNode *member : pattern->args) {
                if (!member || member->kind == TYPE_NULL ||
                    member->kind == TYPE_ANY)
                    continue;
                TypeBindings trial = bindings;
                if (bind_type(actual, member, trial)) {
                    bindings = trial;
                    return true;
                }
            }
            return false;
        }
    }

    if (pattern->nullable) {
        if (actual->kind == TYPE_NULL)
            return true;
        const TypeNode *a = actual->nullable ? strip_nullable(actual) : actual;
        a = strip_null_members(a);
        return bind_type(a, strip_nullable(pattern), bindings);
    }
    if (actual->nullable || actual->kind == TYPE_NULL)
        return false;

    if (pattern->kind == TYPE_NAMED && type_contains_vars(pattern)) {
        structtype_lookup_result lookup;
        if (lookup_named_type(pattern, lookup) && lookup.protocol &&
            !pattern->args.empty() &&
            pattern->args.size() == lookup.protocol->generic_params.size()) {
            std::unordered_map<std::string, struct type_constraint>
                protocol_bindings;
            ProtocolMatch matched =
                match_protocol(actual, lookup.protocol, &protocol_bindings);
            if (matched == ProtocolMatch::No)
                return false;
            if (matched == ProtocolMatch::Unknown)
                return false;
            for (std::size_t i = 0; i < pattern->args.size(); ++i) {
                auto binding =
                    protocol_bindings.find(lookup.protocol->generic_params[i]);
                if (binding == protocol_bindings.end())
                    return true;
                if (!bind_type(type_from_constraint(&binding->second),
                               pattern->args[i], bindings))
                    return false;
            }
            return true;
        }
    }

    if (pattern->kind == TYPE_NAMED && actual->kind == TYPE_NAMED) {
        bool same_named = structtype_named_types_equal(
            actual->source.c_str(), actual->name.c_str(),
            pattern->source.c_str(), pattern->name.c_str());
        if (!same_named)
            return type_contains_vars(pattern)
                       ? false
                       : match_type(actual, pattern) !=
                             MatchResult::Mismatch;
        if (pattern->args.empty() || actual->args.empty())
            return true;
        if (actual->args.size() != pattern->args.size())
            return false;
        for (std::size_t i = 0; i < pattern->args.size(); ++i) {
            if (!bind_type(actual->args[i], pattern->args[i], bindings))
                return false;
        }
        return true;
    }

    if (type_is_function_signature(pattern)) {
        if (!type_is_function_signature(actual)) {
            if (actual->kind == TYPE_FUNCTION ||
                actual->kind == TYPE_BUILTIN ||
                actual->kind == TYPE_CALLABLE)
                return true;
            return false;
        }
        std::size_t pattern_params = pattern->args.size() - 1;
        std::size_t actual_params = actual->args.size() - 1;
        if (pattern->variadic) {
            std::size_t common =
                actual_params < pattern_params ? actual_params
                                               : pattern_params;
            for (std::size_t i = 0; i < common; ++i) {
                if (!bind_type(actual->args[i], pattern->args[i],
                               bindings))
                    return false;
            }
        } else {
            if (actual_params > pattern_params) {
                std::size_t actual_optional =
                    static_cast<std::size_t>(actual->optional_params);
                if (actual_params - pattern_params > actual_optional)
                    return false;
            }
            std::size_t common =
                actual_params < pattern_params ? actual_params
                                               : pattern_params;
            for (std::size_t i = 0; i < common; ++i) {
                if (!bind_type(actual->args[i], pattern->args[i],
                               bindings))
                    return false;
            }
            if (actual_params < pattern_params) {
                std::size_t pattern_optional = static_cast<std::size_t>(
                    pattern->optional_params);
                if (actual->variadic) {
                    const TypeNode *rest = type_function_rest(actual);
                    for (std::size_t i = actual_params;
                         i < pattern_params; ++i) {
                        if (!bind_type(rest, pattern->args[i],
                                       bindings))
                            return false;
                    }
                } else if (pattern_params - actual_params >
                           pattern_optional) {
                    return false;
                }
            }
        }
        return bind_type(actual->args.back(), pattern->args.back(),
                         bindings);
    }

    int arity = type_container_arity(pattern->kind);
    if (arity > 0) {
        if (actual->kind != pattern->kind)
            return false;
        if (pattern->args.empty() || actual->args.empty())
            return true;
        if (actual->args.size() != pattern->args.size())
            return false;
        for (std::size_t i = 0; i < pattern->args.size(); ++i) {
            if (!bind_type(actual->args[i], pattern->args[i], bindings))
                return false;
        }
        return true;
    }

    return match_type(actual, pattern) != MatchResult::Mismatch;
}

} // namespace detail
} // namespace typecheck
} // namespace ski
