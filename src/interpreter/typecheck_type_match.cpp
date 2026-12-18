#include "typecheck_types.h"

#include "static_type.h"
#include "structtype.h"

namespace ski {
namespace typecheck {
namespace detail {

namespace {

MatchResult combine_result(MatchResult a, MatchResult b) {
    if (a == MatchResult::Mismatch || b == MatchResult::Mismatch)
        return MatchResult::Mismatch;
    if (a == MatchResult::Unknown || b == MatchResult::Unknown)
        return MatchResult::Unknown;
    return MatchResult::Ok;
}
MatchResult match_function_signature(const TypeNode *actual,
                                     const TypeNode *expected) {
    std::size_t actual_params = actual->args.size() - 1;
    std::size_t expected_params = expected->args.size() - 1;
    if (actual_params > expected_params) {
        /*
         * Optional trailing parameters are static-only metadata: a template
         * can be assigned to a shorter function type when the extra
         * parameters may be omitted.  Required parameter counts must still
         * agree.
         */
        std::size_t optional =
            static_cast<std::size_t>(type_function_optional_params(actual));
        if (actual_params - expected_params > optional)
            return MatchResult::Mismatch;
    }

    MatchResult result = MatchResult::Ok;
    std::size_t common =
        actual_params < expected_params ? actual_params : expected_params;
    for (std::size_t i = 0; i < common; ++i) {
        /* Parameters are contravariant: every expected input must be
         * accepted by the actual function. */
        result = combine_result(
            result, match_type(expected->args[i], actual->args[i]));
        if (result == MatchResult::Mismatch)
            return result;
    }
    if (expected_params > actual_params) {
        if (!actual->variadic)
            return MatchResult::Mismatch;
        const TypeNode *rest = type_function_rest(actual);
        for (std::size_t i = actual_params; i < expected_params; ++i) {
            result = combine_result(
                result, match_type(expected->args[i], rest));
            if (result == MatchResult::Mismatch)
                return result;
        }
    }
    result = combine_result(
        result, match_type(actual->args.back(), expected->args.back()));
    return result;
}

} // namespace

MatchResult match_type(const TypeNode *actual, const TypeNode *expected) {
    TypeMatchDepthGuard depth_guard;
    if (g_type_match_depth > 512)
        return MatchResult::Unknown;
    if (!expected)
        expected = type_any();
    if (!actual)
        actual = type_any();
    expected = normalize_nullable(expected);
    actual = normalize_nullable(actual);
    if (expected->kind == TYPE_ANY)
        return MatchResult::Ok;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_INVALID)
        return MatchResult::Unknown;

    if (type_contains_vars(expected) || type_contains_vars(actual)) {
        if (type_contains_vars(expected) && type_contains_vars(actual))
            return MatchResult::Unknown;
        TypeBindings bindings;
        if (type_contains_vars(expected)) {
            if (!bind_type(actual, expected, bindings))
                return MatchResult::Mismatch;
            const TypeNode *instantiated =
                instantiate_type(expected, bindings);
            if (instantiated != expected)
                return match_type(actual, instantiated);
            return MatchResult::Ok;
        }
        if (!bind_type(expected, actual, bindings))
            return MatchResult::Mismatch;
        const TypeNode *instantiated = instantiate_type(actual, bindings);
        if (instantiated != actual)
            return match_type(instantiated, expected);
        return MatchResult::Unknown;
    }

    if (actual->kind == TYPE_UNION) {
        MatchResult result = MatchResult::Ok;
        for (const TypeNode *member : actual->args) {
            result = combine_result(result,
                                    match_type(member, expected));
            if (result == MatchResult::Mismatch)
                return MatchResult::Mismatch;
        }
        return result;
    }
    if (expected->kind == TYPE_UNION) {
        bool unknown = false;
        for (const TypeNode *member : expected->args) {
            MatchResult result = match_type(actual, member);
            if (result == MatchResult::Ok)
                return MatchResult::Ok;
            if (result == MatchResult::Unknown)
                unknown = true;
        }
        return unknown ? MatchResult::Unknown : MatchResult::Mismatch;
    }
    if (expected->kind == TYPE_INTERSECTION) {
        MatchResult result = MatchResult::Ok;
        for (const TypeNode *member : expected->args) {
            result = combine_result(result, match_type(actual, member));
            if (result == MatchResult::Mismatch)
                return MatchResult::Mismatch;
        }
        return result;
    }
    if (actual->kind == TYPE_INTERSECTION) {
        bool unknown = false;
        for (const TypeNode *member : actual->args) {
            MatchResult result = match_type(member, expected);
            if (result == MatchResult::Ok)
                return MatchResult::Ok;
            if (result == MatchResult::Unknown)
                unknown = true;
        }
        return unknown ? MatchResult::Unknown : MatchResult::Mismatch;
    }

    if (expected->nullable) {
        if (actual->kind == TYPE_NULL)
            return MatchResult::Ok;
        const TypeNode *a = actual->nullable ? strip_nullable(actual)
                                             : actual;
        const TypeNode *e = strip_nullable(expected);
        return match_type(a, e);
    }
    if (actual->nullable)
        return MatchResult::Mismatch;
    if (actual->kind == TYPE_NULL || actual->kind == TYPE_VOID) {
        return expected->kind == TYPE_NULL || expected->kind == TYPE_VOID
                   ? MatchResult::Ok
                   : MatchResult::Mismatch;
    }
    if (expected->kind == TYPE_VOID)
        return MatchResult::Mismatch;

    if (expected->kind == TYPE_NUMBER) {
        if (actual->kind == TYPE_INT || actual->kind == TYPE_FLOAT ||
            actual->kind == TYPE_NUMBER || actual->kind == TYPE_BYTE)
            return MatchResult::Ok;
        return MatchResult::Mismatch;
    }
    if (expected->kind == TYPE_CALLABLE) {
        if (expected->args.empty()) {
            if (actual->kind == TYPE_FUNCTION ||
                actual->kind == TYPE_BUILTIN ||
                actual->kind == TYPE_CALLABLE)
                return MatchResult::Ok;
            return MatchResult::Mismatch;
        }
        if (type_is_function_signature(actual))
            return match_function_signature(actual, expected);
        if (actual->kind == TYPE_FUNCTION ||
            actual->kind == TYPE_BUILTIN ||
            actual->kind == TYPE_CALLABLE)
            return MatchResult::Unknown;
        return MatchResult::Mismatch;
    }
    if (expected->kind == TYPE_FUNCTION) {
        if (actual->kind == TYPE_FUNCTION ||
            actual->kind == TYPE_CALLABLE)
            return MatchResult::Ok;
        return MatchResult::Mismatch;
    }
    if (expected->kind == TYPE_BUILTIN) {
        if (actual->kind == TYPE_BUILTIN)
            return MatchResult::Ok;
        if (actual->kind == TYPE_CALLABLE)
            return MatchResult::Unknown;
        return MatchResult::Mismatch;
    }
    /* Concrete handles satisfy capability types; the reverse is not true. */
    if (expected->kind == TYPE_SOCKET &&
        (actual->kind == TYPE_TCP_SOCKET || actual->kind == TYPE_TCP_LISTENER ||
         actual->kind == TYPE_UDP_SOCKET || actual->kind == TYPE_LISTENER))
        return MatchResult::Ok;
    if (expected->kind == TYPE_LISTENER &&
        actual->kind == TYPE_TCP_LISTENER)
        return MatchResult::Ok;
    if (expected->kind == TYPE_STREAM && actual->kind == TYPE_TCP_SOCKET)
        return MatchResult::Ok;
    if (expected->kind == TYPE_STREAM && actual->kind == TYPE_FILE)
        return MatchResult::Ok;
    if (expected->kind == TYPE_ENDPOINT &&
        actual->kind == TYPE_THREAD_ENDPOINT)
        return MatchResult::Ok;
    if (expected->kind == TYPE_JOB &&
        (actual->kind == TYPE_THREAD_FUTURE ||
         actual->kind == TYPE_WORKER_JOB))
        return MatchResult::Ok;
    if (expected->kind == TYPE_PROCESS_HANDLE &&
        actual->kind == TYPE_PROCESS)
        return MatchResult::Ok;
    if (expected->kind == TYPE_STREAM &&
        actual->kind == TYPE_PROCESS_PIPE)
        return MatchResult::Ok;
    if (expected->kind == TYPE_SOCKET && actual->kind == TYPE_LISTENER)
        return MatchResult::Ok;
    if ((expected->kind == TYPE_PAIR &&
         actual->kind == TYPE_TUPLE) ||
        (expected->kind == TYPE_TUPLE &&
         actual->kind == TYPE_PAIR)) {
        if (actual->args.size() != expected->args.size())
            return MatchResult::Mismatch;
        MatchResult result = MatchResult::Ok;
        for (std::size_t i = 0; i < expected->args.size(); ++i) {
            result = combine_result(
                result, match_type(actual->args[i], expected->args[i]));
            if (result == MatchResult::Mismatch)
                return result;
        }
        return result;
    }
    if (actual->kind == TYPE_REF && expected->kind == TYPE_WEAK) {
        /* A weak target may be initialized from a strong ref; runtime
         * converts the handle while keeping the target type. */
        const TypeNode *actual_inner = type_element(actual, 0);
        if ((!actual_inner || actual_inner->kind == TYPE_ANY) &&
            !actual->name.empty())
            actual_inner =
                type_named(actual->source.c_str(), actual->name.c_str());
        const TypeNode *expected_inner = type_element(expected, 0);
        if (actual_inner && expected_inner)
            return match_type(actual_inner, expected_inner);
        return MatchResult::Ok;
    }
    if (actual->kind == TYPE_REF && expected->kind == TYPE_REF &&
        !actual->args.empty() && !expected->args.empty()) {
        const TypeNode *actual_inner = type_element(actual, 0);
        const TypeNode *expected_inner = type_element(expected, 0);
        if (expected_inner && expected_inner->kind == TYPE_NAMED &&
            actual_inner && actual_inner->kind == TYPE_NAMED) {
            structtype_lookup_result expected_lookup;
            if (lookup_named_type(expected_inner, expected_lookup) &&
                expected_lookup.protocol) {
                structtype_lookup_result actual_lookup;
                if (!lookup_named_type(actual_inner, actual_lookup))
                    return MatchResult::Unknown;
                const type_def *actual_type =
                    actual_lookup.structure
                        ? static_cast<const type_def *>(actual_lookup.structure)
                        : static_cast<const type_def *>(
                              actual_lookup.enumeration);
                if (!actual_type)
                    return MatchResult::Unknown;
                return structtype_satisfies_protocol(actual_type,
                                                     expected_lookup.protocol)
                           ? MatchResult::Ok
                           : MatchResult::Mismatch;
            }
        }
    }
    if (expected->kind == TYPE_NAMED) {
        structtype_lookup_result expected_lookup;
        if (lookup_named_type(expected, expected_lookup) &&
            expected_lookup.protocol) {
            if (actual->kind == TYPE_NAMED &&
                structtype_named_types_equal(
                    actual->source.c_str(), actual->name.c_str(),
                    expected->source.c_str(), expected->name.c_str()))
                return MatchResult::Ok;
            std::unordered_map<std::string, struct type_constraint> bindings;
            ProtocolMatch matched = match_protocol(
                actual, expected_lookup.protocol,
                expected_lookup.protocol->builtin_kind !=
                        PROTOCOL_BUILTIN_NONE
                    ? &bindings
                    : nullptr);
            if (matched == ProtocolMatch::No)
                return MatchResult::Mismatch;
            if (matched == ProtocolMatch::Unknown)
                return MatchResult::Unknown;
            if (expected_lookup.protocol->builtin_kind !=
                    PROTOCOL_BUILTIN_NONE &&
                !expected->args.empty()) {
                if (expected->args.size() !=
                    expected_lookup.protocol->generic_params.size())
                    return MatchResult::Mismatch;
                MatchResult result = MatchResult::Ok;
                for (std::size_t i = 0; i < expected->args.size(); ++i) {
                    auto binding = bindings.find(
                        expected_lookup.protocol->generic_params[i]);
                    if (binding == bindings.end())
                        return MatchResult::Unknown;
                    const TypeNode *bound =
                        type_from_constraint(&binding->second);
                    result = combine_result(
                        result, match_type(bound, expected->args[i]));
                    if (result == MatchResult::Mismatch)
                        return result;
                }
                return result;
            }
            return MatchResult::Ok;
        }
    }
    if (actual->kind != expected->kind)
        return MatchResult::Mismatch;

    if (actual->kind == TYPE_NAMED) {
        /* Named types built from annotations may carry the importing file as
         * their source (selective imports).  Resolve both sides to their
         * declared definitions before comparing identities. */
        structtype_lookup_result actual_lookup;
        structtype_lookup_result expected_lookup_named;
        if (lookup_named_type(actual, actual_lookup) &&
            lookup_named_type(expected, expected_lookup_named) &&
            actual_lookup.structure && expected_lookup_named.structure) {
            if (actual_lookup.structure != expected_lookup_named.structure)
                return MatchResult::Mismatch;
            /* A bare generic name is an erased wildcard, matching how
             * `list` / `dict` without arguments match any element type. */
            if (expected->args.empty())
                return MatchResult::Ok;
            if (actual->args.size() != expected->args.size())
                return MatchResult::Mismatch;
            MatchResult args_result = MatchResult::Ok;
            for (std::size_t i = 0; i < actual->args.size(); ++i) {
                args_result = combine_result(
                    args_result,
                    match_type(actual->args[i], expected->args[i]));
                if (args_result == MatchResult::Mismatch)
                    return args_result;
            }
            return args_result;
        }
        if (structtype_named_types_equal(actual->source.c_str(),
                                         actual->name.c_str(),
                                         expected->source.c_str(),
                                         expected->name.c_str())) {
            if (expected->args.empty())
                return MatchResult::Ok;
            if (actual->args.size() != expected->args.size())
                return MatchResult::Mismatch;
            MatchResult args_result = MatchResult::Ok;
            for (std::size_t i = 0; i < actual->args.size(); ++i) {
                args_result = combine_result(
                    args_result,
                    match_type(actual->args[i], expected->args[i]));
                if (args_result == MatchResult::Mismatch)
                    return args_result;
            }
            return args_result;
        }
        structtype_lookup_result expected_lookup;
        if (lookup_named_type(expected, expected_lookup) &&
            expected_lookup.protocol) {
            structtype_lookup_result actual_lookup;
            if (!lookup_named_type(actual, actual_lookup))
                return MatchResult::Unknown;
            const type_def *actual_type =
                actual_lookup.structure
                    ? static_cast<const type_def *>(actual_lookup.structure)
                    : static_cast<const type_def *>(actual_lookup.enumeration);
            if (!actual_type)
                return MatchResult::Unknown;
            if (structtype_satisfies_protocol(actual_type,
                                              expected_lookup.protocol))
                return MatchResult::Ok;
            return MatchResult::Mismatch;
        }
        return MatchResult::Mismatch;
    }

    int arity = type_container_arity(expected->kind);
    if (arity > 0) {
        if (expected->args.empty())
            return MatchResult::Ok;
        if (actual->args.empty()) {
            MatchResult result = MatchResult::Ok;
            for (const TypeNode *arg : expected->args) {
                if (arg && arg->kind != TYPE_ANY)
                    result = combine_result(result, MatchResult::Unknown);
            }
            return result;
        }
        if (actual->args.size() != expected->args.size())
            return MatchResult::Mismatch;
        MatchResult result = MatchResult::Ok;
        for (std::size_t i = 0; i < expected->args.size(); ++i) {
            result = combine_result(
                result, match_type(actual->args[i], expected->args[i]));
            if (result == MatchResult::Mismatch)
                return result;
        }
        return result;
    }

    return MatchResult::Ok;
}

} // namespace detail
} // namespace typecheck
} // namespace ski
