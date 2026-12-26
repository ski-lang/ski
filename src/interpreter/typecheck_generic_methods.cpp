#include "typecheck_checker.h"

namespace ski {
namespace typecheck {
namespace detail {

GenericConstraintMeta Checker::generic_constraint_meta(const struct generic_constraint *constraint){
    GenericConstraintMeta meta;
    if (!constraint)
        return meta;
    meta.kind = constraint->kind;
    if (constraint->kind == GENERIC_CONSTRAINT_SINGLE) {
        meta.type = constraint->type
                        ? type_from_constraint(constraint->type)
                        : type_any();
        return meta;
    }
    if (constraint->left)
        meta.children.push_back(generic_constraint_meta(constraint->left));
    if (constraint->right)
        meta.children.push_back(generic_constraint_meta(constraint->right));
    return meta;
}

namespace {

/* Intersect two requirements on one auxiliary constraint variable.
 * Returns null only when the types are definitely incompatible. */
const TypeNode *merge_constraint_types(const TypeNode *a, const TypeNode *b) {
    if (!a)
        return b;
    if (!b)
        return a;
    if (type_equal(a, b))
        return a;
    /* `any` is the top acceptable set: it adds no requirement. */
    if (a->kind == TYPE_ANY)
        return b;
    if (b->kind == TYPE_ANY)
        return a;
    if (a->kind == TYPE_VAR || b->kind == TYPE_VAR)
        return a->kind == TYPE_VAR ? b : a;
    const MatchResult forward = match_type(a, b);
    if (forward == MatchResult::Ok)
        return b;
    const MatchResult reverse = match_type(b, a);
    if (reverse == MatchResult::Ok)
        return a;
    if (forward == MatchResult::Unknown || reverse == MatchResult::Unknown)
        return type_any();
    if (scalar_implicit_conversion(a, b) ||
        scalar_implicit_conversion(b, a))
        return join_types(a, b);
    /* string and char combine with each other; neither combines with a
     * non-text operand of a different family. */
    auto text_like = [](const TypeNode *type) {
        return type &&
               (type->kind == TYPE_STRING || type->kind == TYPE_CHAR);
    };
    if (text_like(a) && text_like(b))
        return type_builtin(TYPE_STRING);
    /* The slot must accept both requirements, so the merged requirement is
     * the union of the two.  Whether a concrete type can satisfy it is
     * decided at the call site, where operator overloads are visible. */
    return minimize_union(type_union(a, b));
}

/* Could a value described by `type` still be stored where `expected` is
 * declared?  Only a definite mismatch on both sides says no. */
bool constraint_type_may_match(const TypeNode *type,
                               const TypeNode *expected) {
    if (!type || !expected)
        return true;
    if (type->kind == TYPE_ANY || expected->kind == TYPE_ANY)
        return true;
    if (type->kind == TYPE_UNION) {
        for (const TypeNode *member : type->args) {
            if (constraint_type_may_match(member, expected))
                return true;
        }
        return false;
    }
    if (type->kind == TYPE_INTERSECTION) {
        for (const TypeNode *member : type->args) {
            if (!constraint_type_may_match(member, expected))
                return false;
        }
        return true;
    }
    if (type->kind == TYPE_VAR)
        return true;
    /* A strong ref is read as its target at a store boundary, and a value
     * can be wrapped into a ref slot; weak handles keep their own rules. */
    if (type->kind == TYPE_REF) {
        const TypeNode *inner = type_element(type, 0);
        if (inner && constraint_type_may_match(inner, expected))
            return true;
    }
    if (expected->kind == TYPE_REF) {
        const TypeNode *inner = type_element(expected, 0);
        if (inner && constraint_type_may_match(type, inner))
            return true;
    }
    if (scalar_implicit_conversion(type, expected) ||
        scalar_implicit_conversion(expected, type))
        return true;
    if (match_type(type, expected) != MatchResult::Mismatch)
        return true;
    if (match_type(expected, type) != MatchResult::Mismatch)
        return true;
    return false;
}

const TypeNode *substitute_bound_vars(const TypeNode *type,
                                      const TypeBindings &bindings,
                                      int depth = 0) {
    if (!type)
        return type_any();
    if (depth > 512)
        return type_any();
    if (type->kind == TYPE_VAR) {
        auto found = bindings.find(type->name);
        if (found == bindings.end() || !found->second)
            return type;
        const TypeNode *bound = found->second;
        if (bound == type)
            return type;
        const TypeNode *resolved =
            substitute_bound_vars(bound, bindings, depth + 1);
        if (type->nullable && !resolved->nullable)
            return type_nullable(resolved);
        return resolved;
    }
    if (type->args.empty() && !type->rest)
        return type;
    std::vector<const TypeNode *> args;
    args.reserve(type->args.size());
    bool changed = false;
    for (const TypeNode *arg : type->args) {
        const TypeNode *next =
            substitute_bound_vars(arg, bindings, depth + 1);
        args.push_back(next);
        if (next != arg)
            changed = true;
    }
    const TypeNode *rest =
        type->rest ? substitute_bound_vars(type->rest, bindings,
                                           depth + 1)
                   : nullptr;
    if (rest != type->rest)
        changed = true;
    if (!changed)
        return type;
    return type_rebuild(type, args, rest);
}

/* Whether a method slot declared as `bound` can accept the required type
 * `wanted`.  Implicit constraints must stay compatible with user operator
 * overloads, so a union requirement is satisfied when every member fits and
 * numeric/text pairs are allowed to combine. */
bool constraint_arg_accepts(const TypeNode *wanted, const TypeNode *bound) {
    if (!wanted || !bound)
        return true;
    if (wanted->kind == TYPE_ANY || bound->kind == TYPE_ANY)
        return true;
    if (wanted->kind == TYPE_VAR || bound->kind == TYPE_VAR)
        return true;
    if (wanted->kind == TYPE_UNION) {
        for (const TypeNode *member : wanted->args) {
            if (!constraint_arg_accepts(member, bound))
                return false;
        }
        return true;
    }
    if (bound->kind == TYPE_UNION) {
        for (const TypeNode *member : bound->args) {
            if (constraint_arg_accepts(wanted, member))
                return true;
        }
        return false;
    }
    if (wanted->kind == TYPE_REF) {
        const TypeNode *inner = type_element(wanted, 0);
        if (inner && constraint_arg_accepts(inner, bound))
            return true;
    }
    if (bound->kind == TYPE_REF) {
        const TypeNode *inner = type_element(bound, 0);
        if (inner && constraint_arg_accepts(wanted, inner))
            return true;
    }
    if (match_type(wanted, bound) == MatchResult::Ok)
        return true;
    auto numeric = [](const TypeNode *type) {
        return type && (type->kind == TYPE_INT || type->kind == TYPE_FLOAT ||
                        type->kind == TYPE_NUMBER || type->kind == TYPE_BYTE);
    };
    if (numeric(wanted) && numeric(bound))
        return true;
    auto text = [](const TypeNode *type) {
        return type && (type->kind == TYPE_STRING || type->kind == TYPE_CHAR);
    };
    if (text(wanted) && text(bound))
        return true;
    if (scalar_implicit_conversion(wanted, bound) ||
        scalar_implicit_conversion(bound, wanted))
        return true;
    return match_type(wanted, bound) == MatchResult::Unknown;
}

bool protocol_constraint_matches(const TypeNode *arg, const TypeNode *item,
                                 const structtype_lookup_result &lookup,
                                 TypeBindings *outer, bool implicit = false) {
    std::unordered_map<std::string, struct type_constraint> bindings;
    if (match_protocol(arg, lookup.protocol, &bindings) !=
        ProtocolMatch::Yes)
        return false;
    if (item->args.empty())
        return true;
    if (item->args.size() != lookup.protocol->generic_params.size())
        return false;
    for (std::size_t i = 0; i < item->args.size(); ++i) {
        auto binding = bindings.find(lookup.protocol->generic_params[i]);
        if (binding == bindings.end())
            return false;
        const TypeNode *bound = type_from_constraint(&binding->second);
        const TypeNode *wanted = item->args[i];
        if (!wanted || wanted->kind == TYPE_ANY)
            continue;
        if (wanted->kind == TYPE_VAR) {
            if (!outer)
                continue;
            auto existing = outer->find(wanted->name);
            if (existing == outer->end() || !existing->second ||
                type_is_any(existing->second)) {
                (*outer)[wanted->name] = bound;
                continue;
            }
            if (!bind_type(bound, existing->second, *outer))
                return false;
            continue;
        }
        if (type_contains_vars(wanted)) {
            if (!outer)
                return false;
            if (!bind_type(bound, wanted, *outer))
                return false;
            continue;
        }
        /* `any` on either side is a dynamic slot: an implementation may be
         * more precise than an `any` constraint, and an `any` implementation
         * satisfies any constraint. */
        if (bound->kind == TYPE_ANY)
            continue;
        if (implicit) {
            if (constraint_arg_accepts(wanted, bound))
                continue;
            return false;
        }
        if (match_type(bound, wanted) != MatchResult::Ok ||
            match_type(wanted, bound) != MatchResult::Ok)
            return false;
    }
    return true;
}

bool protocol_only_item(const TypeNode *item, const TypeNode *&offender) {
    if (!item)
        return true;
    if (item->kind == TYPE_INTERSECTION || item->kind == TYPE_UNION) {
        for (const TypeNode *arg : item->args) {
            if (!protocol_only_item(arg, offender))
                return false;
        }
        return true;
    }
    if (item->kind == TYPE_ANY) {
        offender = item;
        return false;
    }
    structtype_lookup_result lookup;
    if (lookup_named_type(item, lookup) && lookup.protocol)
        return true;
    offender = item;
    return false;
}

namespace {

/* True when the constraint directly mentions `ref <param>` or
 * `weak <param>`, which is a recursive constraint rather than a mode. */
bool constraint_self_ref(const TypeNode *type, const char *param,
                         int &kind) {
    if (!type || !param)
        return false;
    if (type->kind == TYPE_REF || type->kind == TYPE_WEAK) {
        const TypeNode *element = type_element(type, 0);
        if (element && element->kind == TYPE_VAR && element->name == param) {
            kind = type->kind;
            return true;
        }
    }
    for (const TypeNode *arg : type->args) {
        if (constraint_self_ref(arg, param, kind))
            return true;
    }
    return false;
}

} // namespace

bool constraint_admits_ref(const GenericConstraintMeta &constraint);

bool validate_constraint_node(const GenericConstraintMeta &meta,
                              bool inside_and, const char *param,
                              std::string &error) {
    if (meta.kind == GENERIC_CONSTRAINT_SINGLE) {
        const TypeNode *item = meta.type;
        if (!item)
            return true;
        int self_kind = 0;
        if (constraint_self_ref(item, param, self_kind)) {
            const char *op = self_kind == TYPE_WEAK ? "weak" : "ref";
            error = std::string("'") + op + " " + param +
                    "' is self-referential; use '" + op +
                    " any' for a handle or '" + param + " | " + op +
                    " any' for either";
            return false;
        }
        if (item->kind == TYPE_ANY) {
            if (inside_and) {
                error = "'any' cannot be used with '&'";
                return false;
            }
            return true;
        }
        if (inside_and) {
            if (item->kind == TYPE_INTERSECTION ||
                item->kind == TYPE_UNION) {
                const TypeNode *offender = nullptr;
                if (protocol_only_item(item, offender))
                    return true;
                if (offender && offender->kind == TYPE_ANY) {
                    error = "'any' cannot be used with '&'";
                    return false;
                }
                error = std::string("concrete type ") +
                        type_display(offender) +
                        " cannot be used with '&' in the constraint for " +
                        (param ? param : "type parameter");
                return false;
            }
            structtype_lookup_result lookup;
            if (lookup_named_type(item, lookup) && lookup.protocol)
                return true;
            error = std::string("concrete type ") + type_display(item) +
                    " cannot be used with '&' in the constraint for " +
                    (param ? param : "type parameter");
            return false;
        }
        return true;
    }
    if (meta.kind == GENERIC_CONSTRAINT_OR) {
        /* `any` is value-only, so `any | int` is redundant but
         * `any | ref any` means "value or ref". */
        bool has_any = false;
        bool has_ref = false;
        for (const GenericConstraintMeta &child : meta.children) {
            if (child.kind == GENERIC_CONSTRAINT_SINGLE && child.type &&
                child.type->kind == TYPE_ANY)
                has_any = true;
            if (constraint_admits_ref(child))
                has_ref = true;
        }
        if (has_any && !has_ref) {
            error = "'any' cannot be used with '|'";
            return false;
        }
    }
    const bool child_inside_and =
        inside_and || meta.kind == GENERIC_CONSTRAINT_AND;
    for (const GenericConstraintMeta &child : meta.children) {
        if (!validate_constraint_node(child, child_inside_and, param, error))
            return false;
    }
    return true;
}

bool type_admits_ref(const TypeNode *type) {
    if (!type)
        return false;
    /* `any` in a generic parameter list means value types only.  Ref and weak
     * arguments are expressed by the parameter type (`x: ref T`) or an
     * explicit union such as `[T T | ref T]`. */
    if (type->kind == TYPE_REF || type->kind == TYPE_WEAK)
        return true;
    for (const TypeNode *arg : type->args) {
        if (type_admits_ref(arg))
            return true;
    }
    return false;
}

bool constraint_admits_ref(const GenericConstraintMeta &constraint) {
    switch (constraint.kind) {
        case GENERIC_CONSTRAINT_SINGLE:
            return type_admits_ref(constraint.type);
        case GENERIC_CONSTRAINT_AND:
        case GENERIC_CONSTRAINT_OR:
            for (const GenericConstraintMeta &child : constraint.children) {
                if (constraint_admits_ref(child))
                    return true;
            }
            return false;
    }
    return false;
}

} // namespace

bool generic_constraint_admits_ref(const GenericConstraintMeta &constraint) {
    return constraint_admits_ref(constraint);
}

bool Checker::type_satisfies_generic_constraint(const TypeNode *arg, const GenericConstraintMeta &constraint, TypeBindings *type_bindings){
    if (!arg || arg->kind == TYPE_ANY || type_contains_vars(arg))
        return true;
    if (arg->kind == TYPE_UNION) {
        for (const TypeNode *member : arg->args) {
            if (!type_satisfies_generic_constraint(member, constraint,
                                                   type_bindings))
                return false;
        }
        return true;
    }
    switch (constraint.kind) {
        case GENERIC_CONSTRAINT_AND:
            for (const GenericConstraintMeta &child : constraint.children) {
                if (!type_satisfies_generic_constraint(arg, child,
                                                       type_bindings))
                    return false;
            }
            return true;
        case GENERIC_CONSTRAINT_OR:
            if (constraint.children.empty())
                return true;
            for (const GenericConstraintMeta &child : constraint.children) {
                if (type_satisfies_generic_constraint(arg, child,
                                                      type_bindings))
                    return true;
            }
            return false;
        case GENERIC_CONSTRAINT_SINGLE:
        default: {
            const TypeNode *item = constraint.type;
            if (item && type_bindings && !type_bindings->empty())
                item = substitute_bound_vars(item, *type_bindings);
            if (!item)
                return true;
            if (item->kind == TYPE_ANY) {
                /* In a generic parameter list `any` means value types; ref
                 * and weak arguments belong to a `ref T` / `weak T`
                 * parameter type or an explicit `T | ref T` constraint. */
                return arg->kind != TYPE_REF && arg->kind != TYPE_WEAK;
            }
            if (item->kind == TYPE_VAR) {
                if (!type_bindings)
                    return true;
                auto existing = type_bindings->find(item->name);
                if (existing == type_bindings->end() ||
                    !existing->second || type_is_any(existing->second)) {
                    (*type_bindings)[item->name] = arg;
                    return true;
                }
                return bind_type(arg, existing->second, *type_bindings);
            }
            /* T means a value type unless the branch (after bindings)
             * explicitly admits handles: any, ref T, weak T, or a
             * union/intersection containing them.  Implicit constraints
             * are checked at store boundaries, where a strong ref is read
             * as its target, so they allow the unwrap. */
            if ((arg->kind == TYPE_REF || arg->kind == TYPE_WEAK) &&
                !type_admits_ref(item) && !constraint.implicit)
                return false;
            if (item->kind == TYPE_INTERSECTION) {
                for (const TypeNode *member : item->args) {
                    GenericConstraintMeta single;
                    single.kind = GENERIC_CONSTRAINT_SINGLE;
                    single.type = member;
                    if (!type_satisfies_generic_constraint(
                            arg, single, type_bindings))
                        return false;
                }
                return true;
            }
            structtype_lookup_result lookup;
            if (lookup_named_type(item, lookup) && lookup.protocol)
                return protocol_constraint_matches(arg, item, lookup,
                                                   type_bindings,
                                                   constraint.implicit);
            /*
             * Unresolved std.ops operator protocol constraints: check
             * concrete operator support at the call site.
             */
            if (item->kind == TYPE_NAMED && item->source == "std.ops") {
                const std::string &op = item->name;
                auto method_for = [&]() -> const char * {
                    if (op == "Add") return "op_add";
                    if (op == "Sub") return "op_sub";
                    if (op == "Mul") return "op_mul";
                    if (op == "Div") return "op_div";
                    if (op == "Mod") return "op_mod";
                    if (op == "Neg") return "op_neg";
                    if (op == "Pow") return "op_pow";
                    if (op == "ReversePow") return "op_rpow";
                    if (op == "ReverseSub") return "op_rsub";
                    if (op == "ReverseDiv") return "op_rdiv";
                    if (op == "BitAnd") return "op_bitand";
                    if (op == "BitOr") return "op_bitor";
                    if (op == "BitXor") return "op_bitxor";
                    if (op == "Shl") return "op_shl";
                    if (op == "Shr") return "op_shr";
                    if (op == "Ushr") return "op_ushr";
                    if (op == "Incrementable") return "op_inc";
                    if (op == "Decrementable") return "op_dec";
                    if (op == "Equatable") return "op_eq";
                    if (op == "Comparable") return "op_cmp";
                    if (op == "Indexable") return "at";
                    if (op == "MutableIndexable") return "set_at";
                    if (op == "Sliceable") return "slice_range";
                    if (op == "MutableSliceable") return "set_slice_range";
                    return nullptr;
                };
                const char *method = method_for();
                if (method) {
                    auto is_number_like = [&](const TypeNode *t) {
                        return t && (t->kind == TYPE_INT ||
                                     t->kind == TYPE_FLOAT ||
                                     t->kind == TYPE_NUMBER ||
                                     t->kind == TYPE_BYTE);
                    };
                    if (!arg || arg->kind == TYPE_ANY || arg->kind == TYPE_VAR)
                        return true;
                    if (is_number_like(arg))
                        return true;
                    if (has_user_operator_method(arg, method) ||
                        protocol_with_method(arg, method))
                        return true;
                    /* Add/Mul/Equatable/Comparable have broad builtin overloads;
                     * be conservative when unresolved. */
                    if (op == "Add" || op == "Mul" ||
                        op == "Equatable" || op == "Comparable" ||
                        op == "Ordered")
                        return true;
                    return false;
                }
                /* Bundles (Arithmetic/Ordered) - conservative. */
                if (op == "Arithmetic" || op == "Ordered")
                    return true;
            }
            return match_type(arg, item) == MatchResult::Ok;
        }
    }
}

bool Checker::validate_generic_constraint(const GenericConstraintMeta &meta, const char *param, int line, int column){
    std::string error;
    if (!validate_constraint_node(meta, false, param, error)) {
        report_error(line, column, error.c_str());
        return false;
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

const GenericConstraintMeta *Checker::generic_var_constraint(
        const std::string &name){
    for (auto scope = generic_var_scopes.rbegin();
         scope != generic_var_scopes.rend(); ++scope) {
        auto found = scope->find(name);
        if (found != scope->end())
            return &found->second;
    }
    auto implicit = g_implicit_generic_constraints.find(name);
    if (implicit != g_implicit_generic_constraints.end())
        return &implicit->second;
    return NULL;
}

const TypeNode *Checker::implicit_constraint_binding(
        const std::string &name) const {
    for (auto scope = implicit_constraint_bindings.rbegin();
         scope != implicit_constraint_bindings.rend(); ++scope) {
        auto found = scope->bindings.find(name);
        if (found != scope->bindings.end())
            return found->second;
    }
    return nullptr;
}

const TypeNode *Checker::substitute_implicit_constraints(
        const TypeNode *type, bool skip_ambiguous, int depth) const {
    if (!type)
        return type;
    if (depth > 512)
        return type_any();
    if (type->kind == TYPE_VAR) {
        for (auto scope = implicit_constraint_bindings.rbegin();
             scope != implicit_constraint_bindings.rend(); ++scope) {
            auto found = scope->bindings.find(type->name);
            if (found == scope->bindings.end())
                continue;
            if (skip_ambiguous &&
                scope->ambiguous.contains(type->name))
                return type;
            const TypeNode *bound = found->second;
            if (bound == type)
                return type;
            const TypeNode *resolved =
                substitute_implicit_constraints(bound, skip_ambiguous,
                                                depth + 1);
            if (type->nullable && !resolved->nullable)
                return type_nullable(resolved);
            return resolved;
        }
        return type;
    }
    if (type->args.empty() && !type->rest)
        return type;
    std::vector<const TypeNode *> args;
    args.reserve(type->args.size());
    bool changed = false;
    for (const TypeNode *arg : type->args) {
        const TypeNode *next =
            substitute_implicit_constraints(arg, skip_ambiguous, depth + 1);
        args.push_back(next);
        if (next != arg)
            changed = true;
    }
    const TypeNode *rest = type->rest
                               ? substitute_implicit_constraints(
                                     type->rest, skip_ambiguous, depth + 1)
                               : nullptr;
    if (rest != type->rest)
        changed = true;
    if (!changed)
        return type;
    return type_rebuild(type, args, rest);
}

const TypeNode *Checker::bind_implicit_constraint(
        const TypeNode *slot, const TypeNode *actual, int line, int column,
        const char *operation) {
    if (!slot || slot->kind != TYPE_VAR || !actual)
        return slot;
    if (actual->kind == TYPE_ANY || actual->kind == TYPE_VAR ||
        actual->kind == TYPE_INVALID)
        return slot;
    const TypeNode *existing = implicit_constraint_binding(slot->name);
    if (!existing) {
        if (!implicit_constraint_bindings.empty())
            implicit_constraint_bindings.back().bindings[slot->name] =
                actual;
        return actual;
    }
    if (const TypeNode *merged = merge_constraint_types(existing, actual)) {
        if (!type_equal(merged, existing) &&
            !implicit_constraint_bindings.empty())
            implicit_constraint_bindings.back().bindings[slot->name] =
                merged;
        return merged;
    }
    auto owner = g_implicit_constraint_owners.find(slot->name);
    const std::string parameter =
        owner == g_implicit_constraint_owners.end() ? std::string()
                                                    : owner->second;
    if (!parameter.empty()) {
        int def_line = line;
        int def_column = column;
        if (!function_def_locations.empty()) {
            def_line = function_def_locations.back().first;
            def_column = function_def_locations.back().second;
        }
        char message[512];
        std::snprintf(message, sizeof(message),
                      "parameter %s is used with incompatible types %s and %s",
                      parameter.c_str(), type_display(existing),
                      type_display(actual));
        report_error(def_line, def_column, message);
    } else {
        char message[512];
        std::snprintf(message, sizeof(message),
                      "operator %s has incompatible operand types %s and %s",
                      operation && *operation ? operation : "?",
                      type_display(existing), type_display(actual));
        report_error(line, column, message);
    }
    /* Keep the constraint open after reporting so later uses do not
     * produce a cascade of diagnostics for the same parameter. */
    if (!implicit_constraint_bindings.empty()) {
        implicit_constraint_bindings.back().ambiguous.insert(slot->name);
        implicit_constraint_bindings.back().bindings[slot->name] =
            type_any();
    }
    return type_any();
}

Checker::ImplicitBindingSnapshot Checker::snapshot_implicit_bindings() const {
    return implicit_constraint_bindings.empty()
               ? ImplicitBindingSnapshot{}
               : implicit_constraint_bindings.back();
}

void Checker::install_implicit_bindings(
        const ImplicitBindingSnapshot &state) {
    if (!implicit_constraint_bindings.empty())
        implicit_constraint_bindings.back() = state;
}

void Checker::merge_implicit_bindings(
        const ImplicitBindingSnapshot &base,
        const std::vector<ImplicitBindingSnapshot> &states) {
    if (implicit_constraint_bindings.empty())
        return;
    ImplicitConstraintScope merged = base;
    for (const ImplicitBindingSnapshot &state : states) {
        for (const auto &entry : state.bindings) {
            auto found = merged.bindings.find(entry.first);
            if (found == merged.bindings.end())
                merged.bindings[entry.first] = entry.second;
            else
                found->second =
                    merge_constraint_types(found->second, entry.second);
        }
        merged.ambiguous.insert(state.ambiguous.begin(),
                                state.ambiguous.end());
    }
    implicit_constraint_bindings.back() = std::move(merged);
}

const TypeNode *Checker::refine_actual_from_expected(
        const TypeNode *actual, const TypeNode *expected, int line,
        int column) {
    if (!actual || !expected || expected->kind == TYPE_ANY)
        return actual;
    if (actual->kind == TYPE_VAR) {
        /* Auxiliary variables belong to a parameter constraint through the
         * owner table; explicit generic variables resolve by name. */
        if (!g_implicit_constraint_owners.contains(actual->name) &&
            !generic_var_constraint(actual->name))
            return actual;
        bind_implicit_constraint(actual, expected, line, column, "=");
        return substitute_implicit_constraints(actual);
    }
    if (actual->kind == TYPE_UNION) {
        std::vector<const TypeNode *> members;
        members.reserve(actual->args.size());
        bool changed = false;
        for (const TypeNode *member : actual->args) {
            const TypeNode *next =
                refine_actual_from_expected(member, expected, line, column);
            members.push_back(next);
            changed = changed || next != member;
        }
        if (!changed)
            return actual;
        return minimize_union(type_container(TYPE_UNION, members));
    }
    if (actual->kind == TYPE_INTERSECTION) {
        for (const TypeNode *member : actual->args) {
            const TypeNode *next =
                refine_actual_from_expected(member, expected, line, column);
            if (next != member)
                return next;
        }
        return actual;
    }
    if (actual->kind == TYPE_FUNCTION || actual->kind == TYPE_CALLABLE ||
        actual->kind == TYPE_BUILTIN)
        return actual;
    if (actual->kind == expected->kind && !actual->args.empty() &&
        actual->args.size() == expected->args.size()) {
        std::vector<const TypeNode *> args;
        args.reserve(actual->args.size());
        bool changed = false;
        for (std::size_t i = 0; i < actual->args.size(); ++i) {
            const TypeNode *next = refine_actual_from_expected(
                actual->args[i], expected->args[i], line, column);
            args.push_back(next);
            changed = changed || next != actual->args[i];
        }
        if (changed)
            return type_rebuild(actual, args, actual->rest);
    }
    return actual;
}

const TypeNode *Checker::protocol_from_constraint(
        const GenericConstraintMeta &constraint, const char *method){
    if (!method)
        return NULL;
    switch (constraint.kind) {
        case GENERIC_CONSTRAINT_AND:
            for (const GenericConstraintMeta &child : constraint.children) {
                if (const TypeNode *found =
                        protocol_from_constraint(child, method))
                    return found;
            }
            return NULL;
        case GENERIC_CONSTRAINT_OR: {
            const TypeNode *common = NULL;
            for (const GenericConstraintMeta &child : constraint.children) {
                const TypeNode *found =
                    protocol_from_constraint(child, method);
                if (!found)
                    return NULL;
                if (!common)
                    common = found;
                else if (!type_equal(common, found))
                    return NULL;
            }
            return common;
        }
        case GENERIC_CONSTRAINT_SINGLE:
        default: {
            const TypeNode *item = constraint.type;
            if (!item)
                return NULL;
            if (item->kind == TYPE_UNION) {
                const TypeNode *merged = NULL;
                for (const TypeNode *member : item->args) {
                    GenericConstraintMeta single;
                    single.kind = GENERIC_CONSTRAINT_SINGLE;
                    single.type = member;
                    const TypeNode *found =
                        protocol_from_constraint(single, method);
                    if (!found)
                        continue;
                    merged = merged ? type_union(merged, found) : found;
                }
                return merged;
            }
            if (item->kind == TYPE_INTERSECTION) {
                for (const TypeNode *member : item->args) {
                    GenericConstraintMeta single;
                    single.kind = GENERIC_CONSTRAINT_SINGLE;
                    single.type = member;
                    if (const TypeNode *found =
                            protocol_from_constraint(single, method))
                        return found;
                }
                return NULL;
            }
            if (item->kind != TYPE_NAMED)
                return NULL;
            structtype_lookup_result lookup;
            if (!lookup_named_type(item, lookup) || !lookup.protocol)
                return NULL;
            for (const method_sig &sig : lookup.protocol->methods) {
                if (sig.name == method)
                    return item;
            }
            return NULL;
        }
    }
}

bool Checker::constraint_may_match(
        const GenericConstraintMeta &constraint,
        const TypeNode *expected) const {
    switch (constraint.kind) {
        case GENERIC_CONSTRAINT_AND:
            for (const GenericConstraintMeta &child : constraint.children) {
                if (!constraint_may_match(child, expected))
                    return false;
            }
            return true;
        case GENERIC_CONSTRAINT_OR:
            for (const GenericConstraintMeta &child : constraint.children) {
                if (constraint_may_match(child, expected))
                    return true;
            }
            return constraint.children.empty();
        case GENERIC_CONSTRAINT_SINGLE:
        default:
            return constraint_type_may_match(
                substitute_implicit_constraints(constraint.type), expected);
    }
}

const TypeNode *Checker::method_from_generic_constraint(
        const GenericConstraintMeta &constraint, const char *name){
    if (!name)
        return NULL;
    switch (constraint.kind) {
        case GENERIC_CONSTRAINT_SINGLE:
        default: {
            const TypeNode *item = constraint.type;
            if (!item)
                return NULL;
            if (item->kind == TYPE_INTERSECTION) {
                for (const TypeNode *member : item->args) {
                    GenericConstraintMeta single;
                    single.kind = GENERIC_CONSTRAINT_SINGLE;
                    single.type = member;
                    if (const TypeNode *found =
                            method_from_generic_constraint(single, name))
                        return found;
                }
                return NULL;
            }
            if (item->kind == TYPE_ANY ||
                item->kind == TYPE_VAR)
                return NULL;
            auto &method_cache = generic_method_cache[item];
            auto cached = method_cache.find(name);
            if (cached != method_cache.end())
                return cached->second;
            structtype_lookup_result lookup;
            if (lookup_named_type(item, lookup) && lookup.protocol) {
                for (const method_sig &sig : lookup.protocol->methods) {
                    if (sig.name != name)
                        continue;
                    TypeBindings bindings;
                    const std::vector<std::string> &params =
                        lookup.protocol->generic_params;
                    for (std::size_t i = 0;
                         i < params.size() && i < item->args.size(); ++i)
                        bindings[params[i]] = item->args[i];
                    FunctionSig function_sig;
                    for (std::size_t i = 1; i < sig.params.size(); ++i) {
                        const TypeNode *param =
                            type_from_constraint(&sig.params[i]);
                        function_sig.params.push_back(
                            instantiate_type(param, bindings));
                    }
                    const TypeNode *result_type =
                        sig.return_type
                            ? type_from_constraint(
                                  sig.return_type.get())
                            : type_any();
                    if (result_type &&
                        result_type->kind == TYPE_GENERATOR &&
                        result_type->args.empty() &&
                        lookup.protocol->generic_params.size() == 1 &&
                        item->args.size() == 1) {
                        function_sig.result = type_container(
                            TYPE_GENERATOR,
                            {item->args[0], type_any()});
                    } else {
                        function_sig.result =
                            instantiate_type(result_type, bindings);
                    }
                    const TypeNode *result =
                        function_type_from_sig(function_sig);
                    method_cache[std::string(name)] = result;
                    return result;
                }
                method_cache[std::string(name)] = nullptr;
                return NULL;
            }
            const TypeNode *fallback = method_value_type(item, name);
            method_cache[std::string(name)] = fallback;
            return fallback;
        }
        case GENERIC_CONSTRAINT_AND: {
            for (const GenericConstraintMeta &child :
                 constraint.children) {
                if (const TypeNode *found =
                        method_from_generic_constraint(child, name))
                    return found;
            }
            return NULL;
        }
        case GENERIC_CONSTRAINT_OR: {
            const TypeNode *common = NULL;
            for (const GenericConstraintMeta &child :
                 constraint.children) {
                const TypeNode *found =
                    method_from_generic_constraint(child, name);
                if (!found)
                    return NULL;
                if (!common)
                    common = found;
                else if (!type_equal(common, found))
                    return type_any();
            }
            return common;
        }
    }
    return NULL;
}


} // namespace detail
} // namespace typecheck
} // namespace ski
