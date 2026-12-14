#ifndef SKI_TYPECHECK_CHECKER_H
#define SKI_TYPECHECK_CHECKER_H

#include "typecheck.h"

#include "typecheck_builtins.h"
#include "typecheck_state.h"
#include "typecheck_generic.h"
#include "typecheck_mode.h"
#include "typecheck_narrow.h"
#include "typecheck_facts.h"
#include "typecheck_compound.h"
#include "typecheck_fields.h"
#include "typecheck_types.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "diagnostics.h"
#include "scopestack.h"
#include "static_type.h"
#include "structeval.h"
#include "structtype.h"
#include "valuetype.h"

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

struct Checker : public BuiltinContext {
    std::string source;
    std::string package;
    std::unordered_map<std::string, FunctionSig> functions;
    std::unordered_map<std::string, GenericFunctionMeta> generic_functions;
    std::unordered_map<std::string, StaticTypeInfo> static_types;
    std::unordered_map<const struct ast *, std::vector<const TypeNode *>>
        generic_literal_args;
    std::vector<const TypeNode *> return_types;
    std::vector<std::vector<const TypeNode *>> yield_types;
    std::vector<const TypeNode *> generator_send_types;
    std::vector<const TypeNode *> generator_yield_expected;
    std::unordered_map<const struct funcdef *, const TypeNode *>
        generator_elements;
    std::unordered_map<const struct funcdef *, const TypeNode *>
        generator_sends;
    std::unordered_set<std::string> warnings;
    bool error_ = false;

    void report_error(int line, int column, const char *message) {
        if (error_)
            return;
        diag_report(line, column, "type error", message);
        error_ = true;
    }

    void report_warning(int line, int column, const char *message) {
        if (error_)
            return;
        std::string key = std::to_string(line);
        key += ':';
        key += std::to_string(column);
        key += ':';
        key += message ? message : "";
        if (!warnings.insert(key).second)
            return;
        diag_report_warning(line, column, "type warning", message);
    }

    void warn_launch_on_error(const struct ast *node) {
        if (!node || node->nodetype != 'o')
            return;
        const struct on_error_node *handler =
            (const struct on_error_node *)node;
        const struct ast *call = handler->call;
        if (!call || call->nodetype != 'C')
            return;
        const struct ufncall *uf = (const struct ufncall *)call;
        if (!uf->launch || uf->wait_sugar)
            return;
        std::string key = "launch-on-error:";
        key += std::to_string(handler->line);
        key += ':';
        key += std::to_string(handler->column);
        if (!warnings.insert(key).second)
            return;
        diag_report_warning(
            handler->line, handler->column, "launch",
            "on error does not catch failures from the launched function; "
            "attach it to wait instead: wait t on error(e) { ... } or "
            "wait launch f() on error(e) { ... }");
    }

    explicit Checker(const std::string &source_name,
                     const std::string &module_name)
        : source(source_name), package(module_name) {}

    VarInfo lookup_var(const std::string &name, Env &env) {
        if (const VarInfo *info = env.lookup(name))
            return *info;
        struct symbol *sym = lookupsym(name.c_str());
        VarInfo info;
        if (!sym) {
            info.type = type_any();
            return info;
        }
        info.type = type_from_constraint(&sym->type);
        info.fixed = sym->type.kind != TYPE_ANY;
        return info;
    }

    const TypeNode *lookup_name(const std::string &name, Env &env) {
        return lookup_var(name, env).type;
    }

    bool callee_is_builtin(const std::string &name, int functype,
                           Env &env) {
        if (env.lookup(name) || functions.contains(name))
            return false;
        struct symbol *sym = lookupsym(name.c_str());
        if (!sym || !sym->val || sym->val->type != T_builtin)
            return false;
        struct builtin_value_t *builtin =
            (struct builtin_value_t *)sym->val;
        return builtin->functype == functype;
    }

    bool check_condition(struct ast *cond, Env &env,
                         NarrowFacts &positive, NarrowFacts &negative) {
        if (!cond)
            return true;
        if (cond->nodetype == 'k') {
            const struct is_node *node = (const struct is_node *)cond;
            std::string path;
            if (narrow_path(node->value, path) && node->type) {
                bool simple = path.find('.') == std::string::npos;
                const TypeNode *original = NULL;
                if (simple) {
                    const VarInfo *info = env.lookup(path);
                    if (info && info->fixed)
                        original = info->type;
                } else {
                    original = infer(node->value, env);
                }
                const TypeNode *pattern =
                    type_from_constraint(node->type);
                if (original && pattern->kind != TYPE_INVALID) {
                    positive.positive[path].push_back(pattern);
                    negative.negative[path].push_back(pattern);
                    positive.originals[path] = original;
                    negative.originals[path] = original;
                }
            }
            return check_expr(cond, type_any(), env, false, false);
        }
        if (cond->nodetype == '!') {
            return check_condition(cond->l, env, negative, positive);
        }
        if (cond->nodetype == 'A') {
            NarrowFacts left_positive;
            NarrowFacts left_negative;
            if (!check_condition(cond->l, env, left_positive,
                                 left_negative))
                return false;
            Env right_env;
            right_env.parent = &env;
            apply_narrow_facts(right_env, env, left_positive);
            NarrowFacts right_positive;
            NarrowFacts right_negative;
            if (!check_condition(cond->r, right_env, right_positive,
                                 right_negative))
                return false;
            merge_facts(positive, left_positive);
            merge_facts(positive, right_positive);
            /* A false && may come from either side, so narrow nothing. */
            return true;
        }
        if (cond->nodetype == 'Q') {
            NarrowFacts left_positive;
            NarrowFacts left_negative;
            if (!check_condition(cond->l, env, left_positive,
                                 left_negative))
                return false;
            Env right_env;
            right_env.parent = &env;
            apply_narrow_facts(right_env, env, left_negative);
            NarrowFacts right_positive;
            NarrowFacts right_negative;
            if (!check_condition(cond->r, right_env, right_positive,
                                 right_negative))
                return false;
            merge_facts(negative, left_negative);
            merge_facts(negative, right_negative);
            /* A true || may come from either side, so narrow nothing. */
            return true;
        }
        return check_expr(cond, type_any(), env, false, false);
    }

    bool warn_or_error(const TypeNode *actual, const TypeNode *expected,
                       int line, int column, bool explicit_cast,
                       bool force_element) {
        if (!force_element && !needs_static_check(expected))
            return true;
        if (!expected || expected->kind == TYPE_ANY)
            return true;

        MatchResult result = match_type(actual, expected);
        if (result == MatchResult::Ok)
            return true;

        std::string actual_text = type_display(actual);
        std::string expected_text = type_display(expected);
        if (type_contains_vars(actual) && expected &&
            !type_contains_vars(expected)) {
            TypeBindings bindings;
            bind_type(expected, actual, bindings);
            const TypeNode *instantiated =
                instantiate_type(actual, bindings);
            if (instantiated != actual)
                actual_text = type_display(instantiated);
        }
        char message[512];
        if (result == MatchResult::Mismatch) {
            std::snprintf(message, sizeof(message),
                          "expected %s, got %s", expected_text.c_str(),
                          actual_text.c_str());
            report_error(line, column, message);
            return false;
        }

        if (explicit_cast || mode() == Mode::Off || mode() == Mode::Loose)
            return true;

        std::snprintf(message, sizeof(message),
                      "implicit %s assigned to %s; use 'as %s' if intentional",
                      actual_text.c_str(), expected_text.c_str(),
                      expected_text.c_str());
        if (mode() == Mode::Strict) {
            report_error(line, column, message);
            return false;
        }
        report_warning(line, column, message);
        return true;
    }

    bool check_return_expr(struct ast *expr, const TypeNode *expected,
                           Env &env, int line, int column) {
        if (!expected || expected->kind == TYPE_ANY) {
            if (expr)
                infer(expr, env);
            return true;
        }
        if (needs_static_check(expected))
            return check_expr(expr, expected, env, false, true);

        const TypeNode *actual =
            expr ? infer(expr, env) : type_builtin(TYPE_NULL);
        MatchResult result = match_type(actual, expected);
        if (result != MatchResult::Mismatch)
            return true;

        char message[512];
        std::snprintf(message, sizeof(message), "expected %s, got %s",
                      type_display(expected), type_display(actual));
        report_error(line, column, message);
        return false;
    }

    bool is_selective_type_name(const char *name) {
        if (!name || !*name)
            return false;
        auto it = g_selective_imports.find(source);
        return it != g_selective_imports.end() &&
               it->second.contains(name);
    }

    /*
     * Implicit struct-to-ref conversion is limited to fresh values: a struct
     * literal or a Type.new(...) constructor call.  A variable that already
     * holds a struct is a value object and must use ref(expr) explicitly.
     */
    bool fresh_struct_expr(const struct ast *expr, Env &env) {
        if (!expr)
            return false;
        if (expr->nodetype == 'y')
            return !((const struct struct_lit_node *)expr)->is_ref;
        if (expr->nodetype != 'C')
            return false;
        const struct ufncall *call = (const struct ufncall *)expr;
        const struct ast *callee = call->callee;
        if (!callee || callee->nodetype != 'j')
            return false;
        const struct ast *base = callee->l;
        const struct ast *field = callee->r;
        if (!base || base->nodetype != 'N' || !field ||
            field->nodetype != 'V')
            return false;
        const struct value_t *name = ((const struct val *)field)->val;
        if (!name || name->type != T_string ||
            std::strcmp(((const struct string_value_t *)name)->value,
                        "new") != 0)
            return false;
        const char *base_name = ((const struct symref *)base)->name;
        return base_name && (env.owner_of(base_name) == nullptr ||
                             is_selective_type_name(base_name));
    }

    bool check_expr(struct ast *expr, const TypeNode *expected, Env &env,
                    bool explicit_cast = false, bool force_element = false,
                    bool no_implicit_ref = false) {
        if (!expr)
            return true;
        if (!no_implicit_ref && expected && expected->kind == TYPE_REF &&
            !expected->args.empty() && expected->args[0] &&
            expected->args[0]->kind == TYPE_NAMED &&
            fresh_struct_expr(expr, env)) {
            return check_expr(expr, expected->args[0], env, explicit_cast,
                              true, no_implicit_ref);
        }
        if (expr->nodetype == 'o')
            warn_launch_on_error(expr);
        if (expr->nodetype == 'w' && expected &&
            expected->kind != TYPE_ANY &&
            !generator_send_types.empty()) {
            const TypeNode *send = generator_send_types.back();
            if (type_is_any(send)) {
                generator_send_types.back() = expected;
            } else if (match_type(send, expected) ==
                       MatchResult::Mismatch) {
                return warn_or_error(send, expected, expr->line,
                                     expr->column, false, true);
            }
        }
        if (!force_element && !needs_static_check(expected)) {
            infer(expr, env);
            return true;
        }

        if (expr->nodetype == NODE_CAST) {
            struct cast_node *cast = (struct cast_node *)expr;
            const TypeNode *target = type_from_constraint(cast->type);
            if (!check_expr(cast->value, target, env, true,
                            needs_static_check(target), no_implicit_ref))
                return false;
            return warn_or_error(target, expected, expr->line, expr->column,
                                 needs_static_check(target), force_element);
        }

        if (expected && type_is_function_signature(expected) &&
            expr->nodetype == 'Z') {
            struct funcdef *def = (struct funcdef *)expr;
            check_funcdef(def, env);
            const TypeNode *actual =
                function_type_from_def(def, env, expected);
            return warn_or_error(actual, expected, expr->line,
                                 expr->column, explicit_cast,
                                 force_element);
        }

        if (expected &&
            (expected->kind == TYPE_PAIR ||
             expected->kind == TYPE_TUPLE)) {
            if (expr->nodetype == 'l') {
                report_error(
                    expr->line, expr->column,
                    expected->kind == TYPE_PAIR
                        ? "pair expects a tuple literal; use (a, b)"
                        : "tuple expects a tuple literal; use (a, b)");
                return false;
            }
            if (expr->nodetype == NODE_TUPLE) {
                std::size_t index = 0;
                for (struct list_node *item = (struct list_node *)expr;
                     item; item = (struct list_node *)item->next, ++index) {
                    const TypeNode *element =
                        index < expected->args.size()
                            ? expected->args[index]
                            : type_any();
                    if (!check_expr(item->value, element, env,
                                    explicit_cast, true, true))
                        return false;
                }
                if (index != expected->args.size()) {
                    char message[128];
                    std::snprintf(message, sizeof(message),
                                  "%s expects %zu element(s), got %zu",
                                  expected->kind == TYPE_PAIR ? "pair"
                                                              : "tuple",
                                  expected->args.size(), index);
                    report_error(expr->line, expr->column, message);
                    return false;
                }
                return true;
            }
        }

        if (expected && expected->kind == TYPE_LIST &&
            expr->nodetype == 'l') {
            const TypeNode *element =
                expected->args.empty() ? type_any() : expected->args[0];
            for (struct list_node *item = (struct list_node *)expr; item;
                 item = (struct list_node *)item->next) {
                if (!check_expr(item->value, element, env, explicit_cast,
                                true, true))
                    return false;
            }
            return true;
        }

        if (expected && expected->kind == TYPE_DICT &&
            expr->nodetype == 'd') {
            const TypeNode *key_type =
                expected->args.empty() ? type_any() : expected->args[0];
            const TypeNode *value_type =
                expected->args.size() < 2 ? type_any() : expected->args[1];
            for (struct dict_node *entry = (struct dict_node *)expr; entry;
                 entry = (struct dict_node *)entry->next) {
                if (!check_expr(entry->key, key_type, env, explicit_cast,
                                true, true) ||
                    !check_expr(entry->value, value_type, env, explicit_cast,
                                true, true))
                    return false;
            }
            return true;
        }

        if (expected && expected->kind == TYPE_LIST &&
            expr->nodetype == '+') {
            if (!check_expr(expr->l, expected, env, explicit_cast))
                return false;
            return check_expr(expr->r, expected, env, explicit_cast);
        }

        if (expr->nodetype == 'C') {
            const TypeNode *result = type_any();
            if (!check_call(expr, expected, env, result) || error_)
                return false;
            struct ufncall *call = (struct ufncall *)expr;
            if (call->raw_async) {
                if (result && result->kind != TYPE_TASK)
                    result = type_container(TYPE_TASK, {result});
            } else if (call->launch && result) {
                if (result->kind == TYPE_TASK) {
                    char message[512];
                    std::snprintf(
                        message, sizeof(message),
                        "launch cannot start a call that already returns %s; "
                        "call it directly and use .wait()",
                        type_display(result));
                    report_error(expr->line, expr->column, message);
                    return false;
                }
                result = type_container(TYPE_TASK, {result});
            }
            invalidate_method_receiver(
                ((struct ufncall *)expr)->callee, env);
            return warn_or_error(result, expected, expr->line,
                                 expr->column, explicit_cast,
                                 force_element);
        }

        const TypeNode *actual = infer(expr, env);
        return warn_or_error(actual, expected, expr->line, expr->column,
                             explicit_cast, force_element);
    }

    bool check_compound_op(struct ast *target, struct ast *value,
                           const TypeNode *target_type, int op,
                           bool enforce_target, Env &env,
                           const TypeNode *&result_out) {
        result_out = type_any();
        if (!value)
            return true;
        const TypeNode *rhs = infer(value, env);
        bool invalid = false;
        std::string message;
        const TypeNode *result =
            compound_result_type(op, target_type, rhs, invalid, message);
        if (invalid) {
            report_error(target->line, target->column, message.c_str());
            return false;
        }
        /* An inferred int target can become float when the exponent is
         * negative at runtime, so keep the static type loose there. */
        if (op == 'P' && !enforce_target && result &&
            result->kind == TYPE_INT)
            result = type_builtin(TYPE_NUMBER);
        result_out = result;
        if (!enforce_target || !target_type ||
            target_type->kind == TYPE_ANY)
            return true;
        if (match_type(result, target_type) == MatchResult::Mismatch) {
            char diagnostic[512];
            std::snprintf(diagnostic, sizeof(diagnostic),
                          "expected %s, got %s",
                          type_display(target_type), type_display(result));
            report_error(target->line, target->column, diagnostic);
            return false;
        }
        return true;
    }

    bool check_lvalue(struct ast *target, struct ast *value, Env &env,
                      bool compound, int op = 0) {
        if (!target)
            return true;
        const TypeNode *target_type = type_any();
        if (!resolve_lvalue(target, env, target_type))
            return false;
        if (!value)
            return true;
        if (compound) {
            const TypeNode *result = type_any();
            return check_compound_op(target, value, target_type, op, true,
                                     env, result);
        }
        bool force_element =
            target->nodetype == 'G' || needs_static_check(target_type);
        return check_expr(value, target_type, env, false, force_element);
    }

    bool resolve_lvalue(struct ast *node, Env &env,
                        const TypeNode *&out_type) {
        if (!node) {
            out_type = type_any();
            return true;
        }
        if (node->nodetype == 'N') {
            out_type = lookup_name(((struct symref *)node)->name, env);
            return true;
        }
        if (node->nodetype == NODE_CAST) {
            report_error(node->line, node->column,
                         "cannot assign through 'as'");
            out_type = type_any();
            return false;
        }
        if (node->nodetype == NODE_REF_TARGET) {
            const TypeNode *base = infer(node->l, env);
            out_type = base && base->kind == TYPE_REF && !base->args.empty()
                           ? base->args[0]
                           : type_any();
            return true;
        }
        if (node->nodetype == 'j') {
            const TypeNode *base_type = type_any();
            if (!resolve_lvalue(node->l, env, base_type))
                return false;
            out_type = field_type(base_type, node, env);
            return true;
        }
        if (node->nodetype == 'G') {
            const TypeNode *base_type = type_any();
            if (!resolve_lvalue(node->l, env, base_type))
                return false;
            if (base_type->kind == TYPE_DICT) {
                const TypeNode *key_type =
                    base_type->args.empty() ? type_any()
                                            : base_type->args[0];
                if (!check_expr(node->r, key_type, env, false, true))
                    return false;
                out_type = base_type->args.size() < 2
                               ? type_any()
                               : base_type->args[1];
                return true;
            }
            if (base_type->kind == TYPE_LIST ||
                base_type->kind == TYPE_DEQUE) {
                if (!check_expr(node->r, type_builtin(TYPE_INT), env, false,
                                false))
                    return false;
                out_type = base_type->args.empty() ? type_any()
                                                   : base_type->args[0];
                return true;
            }
            infer(node->l, env);
            infer(node->r, env);
            out_type = type_any();
            return true;
        }
        infer(node, env);
        out_type = type_any();
        return true;
    }

    bool lookup_type_node(const TypeNode *type,
                          structtype_lookup_result &out) {
        return lookup_named_type(type, out);
    }

    static std::string static_type_key(const char *source,
                                       const char *name) {
        return detail::generic_defaults_key(source, name);
    }

    StaticTypeInfo *find_static_info(const TypeNode *type) {
        return ::ski::typecheck::find_static_info(static_types, type);
    }

    const TypeNode *static_field_type(const TypeNode *type,
                                      const char *field) {
        return ::ski::typecheck::static_field_type(static_types, type, field);
    }

    GenericConstraintMeta generic_constraint_meta(
        const struct generic_constraint *constraint) {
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

    bool type_is_protocol_name(const TypeNode *type) {
        if (!type || type->kind != TYPE_NAMED)
            return false;
        structtype_lookup_result lookup;
        return lookup_named_type(type, lookup) && lookup.protocol;
    }

    bool check_type_argument_is_type(const TypeNode *arg, int line,
                                     int column) {
        if (!type_is_protocol_name(arg))
            return true;
        std::string message =
            std::string("proto ") + type_display(arg) +
            " cannot be used as a type argument";
        report_error(line, column, message.c_str());
        return false;
    }

    bool type_satisfies_generic_constraint(
        const TypeNode *arg, const GenericConstraintMeta &constraint,
        const TypeBindings *type_bindings = nullptr) {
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
                if (!type_equal(bound, item->args[i]))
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

    bool validate_generic_constraint(const GenericConstraintMeta &meta,
                                     const char *param, int line,
                                     int column) {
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

    bool collect_generic_param_meta(
        struct generic_param *params, std::vector<std::string> &names,
        std::vector<GenericConstraintMeta> &constraints,
        std::vector<const TypeNode *> &defaults, int line, int column) {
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

    void register_generic_defaults(
        const char *source, const char *name,
        const std::vector<std::string> &params,
        const std::vector<const TypeNode *> &defaults) {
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

    const std::vector<GenericConstraintMeta> *generic_constraints_for(
        const char *source, const char *name) {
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

    bool check_generic_type_arguments(
        const TypeNode *type, const std::vector<const TypeNode *> &args,
        int line, int column) {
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

    bool generic_bindings_for(const TypeNode *type,
                              TypeBindings &bindings) {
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

    struct funcdef *static_method(const TypeNode *type, const char *name) {
        StaticTypeInfo *info = find_static_info(type);
        if (!info)
            return NULL;
        auto it = info->methods.find(name ? name : "");
        if (it == info->methods.end())
            return NULL;
        struct funcdef *method = it->second;
        if (method && method->name && std::strcmp(method->name, "new") == 0)
            return NULL;
        return method;
    }

    const TypeNode *method_value_type(const TypeNode *base_type,
                                      const char *name) {
        if (!name)
            return NULL;
        if (const TypeNode *native = native_handle_field_type(base_type, name))
            return native;
        if (base_type && base_type->kind == TYPE_TASK) {
            const TypeNode *element = type_element(base_type, 0);
            const TypeNode *result_type = type_container(
                TYPE_RESULT, {element, type_builtin(TYPE_ERROR)});
            if (std::strcmp(name, "wait") == 0)
                return make_function_type(TYPE_CALLABLE,
                                          {type_builtin(TYPE_INT), element},
                                          1);
            if (std::strcmp(name, "try_wait") == 0)
                return make_function_type(
                    TYPE_CALLABLE, {type_builtin(TYPE_INT), result_type}, 1);
            if (std::strcmp(name, "detach") == 0)
                return make_function_type(TYPE_CALLABLE, {base_type});
            if (std::strcmp(name, "detached") == 0 ||
                std::strcmp(name, "done") == 0 ||
                std::strcmp(name, "cancel") == 0)
                return make_function_type(TYPE_CALLABLE,
                                          {type_builtin(TYPE_BOOL)});
            if (std::strcmp(name, "catch") == 0)
                return make_function_type(
                    TYPE_CALLABLE,
                    {type_container(TYPE_TASK, {result_type})});
            return NULL;
        }
        base_type = unwrap_ref_type(base_type);
        if (!base_type || base_type->kind != TYPE_NAMED)
            return NULL;

        structtype_lookup_result lookup;
        if (lookup_type_node(base_type, lookup)) {
            const type_def *def =
                lookup.structure
                    ? static_cast<const type_def *>(lookup.structure)
                    : static_cast<const type_def *>(lookup.enumeration);
            if (def) {
                std::shared_ptr<function_def> method =
                    structtype_method(def, name);
                if (method && method->code &&
                    !structtype_is_constructor(method.get())) {
                    FunctionSig sig =
                        method_signature_from_code(method->code.get());
                    adjust_generator_result(sig, NULL, method->code.get());
                    TypeBindings bindings;
                    if (generic_bindings_for(base_type, bindings)) {
                        for (const TypeNode *&param : sig.params)
                            param = instantiate_type(param, bindings);
                        if (sig.result)
                            sig.result =
                                instantiate_type(sig.result, bindings);
                        if (sig.generator_send)
                            sig.generator_send = instantiate_type(
                                sig.generator_send, bindings);
                        if (sig.rest)
                            sig.rest = instantiate_type(sig.rest, bindings);
                    }
                    return function_type_from_sig(sig);
                }
            }
            if (lookup.protocol) {
                for (const method_sig &sig : lookup.protocol->methods) {
                    if (sig.name != name)
                        continue;
                    FunctionSig function_sig;
                    for (size_t i = 1; i < sig.params.size(); ++i)
                        function_sig.params.push_back(
                            type_from_constraint(&sig.params[i]));
                    function_sig.result =
                        sig.return_type
                            ? type_from_constraint(sig.return_type.get())
                            : type_any();
                    return function_type_from_sig(function_sig);
                }
            }
        }

        struct funcdef *method = static_method(base_type, name);
        if (method) {
            FunctionSig sig = method_signature_from_def(method);
            adjust_generator_result(sig, method, NULL);
            return function_type_from_sig(sig);
        }
        return NULL;
    }

    const TypeNode *field_type(const TypeNode *base_type,
                               const struct ast *field_node, Env &env) {
        (void)env;
        base_type = unwrap_ref_type(base_type);
        const struct ast *right = field_node->r;
        if (!right || right->nodetype != 'V')
            return type_any();
        const struct value_t *value = ((const struct val *)right)->val;
        if (!value || value->type != T_string)
            return type_any();
        const char *field =
            ((const struct string_value_t *)value)->value;
        if (const TypeNode *native =
                native_handle_field_type(base_type, field))
            return native;
        if (!base_type || base_type->kind != TYPE_NAMED)
            return type_any();
        structtype_lookup_result lookup;
        if (!lookup_type_node(base_type, lookup) || !lookup.structure)
            return static_field_type(base_type, field);
        struct_def *def = lookup.structure;
        auto it = def->field_index.find(field);
        if (it == def->field_index.end())
            return static_field_type(base_type, field);
        return type_from_constraint(&def->fields[(size_t)it->second].type);
    }

    bool check_direct_argument(struct ast *expr, const TypeNode *expected,
                               Env &env, int line, int column) {
        if (!expected || expected->kind == TYPE_ANY) {
            infer(expr, env);
            return true;
        }
        if (needs_static_check(expected))
            return check_expr(expr, expected, env, false, true);

        const TypeNode *actual = infer(expr, env);
        if (match_type(actual, expected) != MatchResult::Mismatch)
            return true;
        char message[512];
        std::snprintf(message, sizeof(message), "expected %s, got %s",
                      type_display(expected), type_display(actual));
        report_error(line, column, message);
        return false;
    }

    bool check_call_args(const FunctionSig &sig,
                         const std::vector<struct ast *> &args,
                         Env &env, bool check_concrete = false) {
        bool has_spread = false;
        for (struct ast *arg : args) {
            if (arg && arg->nodetype == 'x') {
                has_spread = true;
                break;
            }
        }
        if (has_spread) {
            for (struct ast *arg : args)
                infer(arg, env);
            return true;
        }
        if (!sig.variadic && args.size() > sig.params.size()) {
            std::size_t extra = sig.params.size();
            char message[256];
            if (sig.optional_params > 0) {
                std::snprintf(
                    message, sizeof(message),
                    "function expects at most %zu argument(s), got %zu",
                    sig.params.size(), args.size());
            } else {
                std::snprintf(message, sizeof(message),
                              "function expects %zu argument(s), got %zu",
                              sig.params.size(), args.size());
            }
            report_error(args[extra] ? args[extra]->line : 0,
                         args[extra] ? args[extra]->column : 0, message);
            return false;
        }
        for (std::size_t i = 0; i < args.size(); ++i) {
            const TypeNode *param =
                i < sig.params.size()
                    ? sig.params[i]
                    : (sig.variadic ? sig.rest : type_any());
            if (check_concrete) {
                if (!check_direct_argument(args[i], param, env,
                                           args[i] ? args[i]->line : 0,
                                           args[i] ? args[i]->column : 0))
                    return false;
            } else if (!check_expr(args[i], param, env, false, false)) {
                return false;
            }
        }
        return true;
    }

    bool check_ref_receiver(struct ast *callee, Env &env) {
        if (!callee || callee->nodetype != 'j')
            return true;
        const struct ast *right = callee->r;
        if (!right || right->nodetype != 'V')
            return true;
        const struct value_t *field_value = ((const struct val *)right)->val;
        if (!field_value || field_value->type != T_string)
            return true;
        const char *method_name =
            ((const struct string_value_t *)field_value)->value;
        const TypeNode *receiver = infer(callee->l, env);
        if (!receiver || receiver->kind == TYPE_ANY ||
            receiver->kind == TYPE_VAR || receiver->kind == TYPE_UNION ||
            receiver->kind == TYPE_INVALID || receiver->kind == TYPE_REF)
            return true;
        structtype_lookup_result lookup;
        if (!lookup_type_node(unwrap_ref_type(receiver), lookup))
            return true;
        const type_def *def =
            lookup.structure
                ? static_cast<const type_def *>(lookup.structure)
                : static_cast<const type_def *>(lookup.enumeration);
        if (!def)
            return true;
        std::shared_ptr<function_def> method =
            structtype_method(def, method_name);
        if (!method || !method->code ||
            structtype_is_constructor(method.get()) ||
            !structtype_method_self_is_ref(method.get()))
            return true;
        char message[512];
        std::snprintf(message, sizeof(message),
                      "method %s requires a ref receiver", method_name);
        report_error(callee->line, callee->column, message);
        return false;
    }

    bool check_method_call(struct ast *callee,
                           const std::vector<struct ast *> &args,
                           Env &env, const TypeNode *&result,
                           bool wait_sugar) {
        if (!callee || callee->nodetype != 'j')
            return false;
        const struct ast *right = callee->r;
        if (!right || right->nodetype != 'V')
            return false;
        const struct value_t *field_value = ((const struct val *)right)->val;
        if (!field_value || field_value->type != T_string)
            return false;
        const char *method_name =
            ((const struct string_value_t *)field_value)->value;

        const TypeNode *receiver = infer(callee->l, env);
        std::string receiver_path;
        if (narrow_path(callee->l, receiver_path))
            invalidate_root_facts(env, path_root(receiver_path));

        if (wait_sugar && receiver && receiver->kind != TYPE_TASK &&
            receiver->kind != TYPE_ANY && receiver->kind != TYPE_VAR &&
            receiver->kind != TYPE_UNION &&
            receiver->kind != TYPE_INVALID) {
            char message[512];
            std::snprintf(message, sizeof(message),
                          "wait expects a task, got %s",
                          type_display(receiver));
            report_error(callee->line, callee->column, message);
            return false;
        }

        if (receiver && receiver->kind == TYPE_TASK) {
            const TypeNode *element = type_element(receiver, 0);
            const TypeNode *result_type = type_container(
                TYPE_RESULT, {element, type_builtin(TYPE_ERROR)});
            std::size_t max_args = 0;
            if (std::strcmp(method_name, "wait") == 0) {
                result = element;
                max_args = 1;
            } else if (std::strcmp(method_name, "try_wait") == 0) {
                result = result_type;
                max_args = 1;
            } else if (std::strcmp(method_name, "detach") == 0) {
                result = receiver;
            } else if (std::strcmp(method_name, "detached") == 0 ||
                       std::strcmp(method_name, "done") == 0 ||
                       std::strcmp(method_name, "cancel") == 0) {
                result = type_builtin(TYPE_BOOL);
            } else if (std::strcmp(method_name, "catch") == 0) {
                result = type_container(TYPE_TASK, {result_type});
            } else {
                return false;
            }
            if (args.size() > max_args) {
                char message[256];
                std::snprintf(message, sizeof(message),
                              "task.%s expects at most %zu argument(s)",
                              method_name, max_args);
                report_error(callee->line, callee->column, message);
                return false;
            }
            return true;
        }

        FunctionSig sig;
        bool found = false;
        const struct funcdef *method_def = NULL;
        const struct function_code *method_code = NULL;
        structtype_lookup_result lookup;
        if (lookup_type_node(receiver, lookup)) {
            const type_def *def =
                lookup.structure
                    ? static_cast<const type_def *>(lookup.structure)
                    : static_cast<const type_def *>(lookup.enumeration);
            if (def) {
                std::shared_ptr<function_def> method =
                    structtype_method(def, method_name);
                if (method && method->code &&
                    !structtype_is_constructor(method.get())) {
                    sig = method_signature_from_code(method->code.get());
                    method_code = method->code.get();
                    found = true;
                }
            }
            if (!found && lookup.protocol) {
                for (const method_sig &protocol_sig :
                     lookup.protocol->methods) {
                    if (protocol_sig.name != method_name)
                        continue;
                    for (size_t i = 1; i < protocol_sig.params.size(); ++i)
                        sig.params.push_back(
                            type_from_constraint(&protocol_sig.params[i]));
                    sig.result =
                        protocol_sig.return_type
                            ? type_from_constraint(
                                  protocol_sig.return_type.get())
                            : type_any();
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            struct funcdef *method = static_method(receiver, method_name);
            if (method) {
                sig = method_signature_from_def(method);
                method_def = method;
                found = true;
            }
        }
        if (!found)
            return false;

        adjust_generator_result(sig, method_def, method_code);
        if (!check_call_args(sig, args, env, true))
            return false;
        result = signature_result_type(sig);
        return true;
    }

    bool check_namespace_call(const std::string &path,
                              const std::vector<struct ast *> &args,
                              Env &env, const TypeNode *&result) {
        struct value_t *value = NULL;
        if (!resolve_namespace_value(path, value) || !value)
            return false;
        if (value->type != T_func)
            return false;
        struct func_value_t *function = (struct func_value_t *)value;
        if (!function->def || !function->def->code)
            return false;
        FunctionSig sig = signature_from_symlist(function->def->code->sl);
        sig.result = function->def->code->ret_type
                         ? type_from_constraint(
                               function->def->code->ret_type.get())
                         : type_any();
        sig.is_generator = function->def->code->is_generator;
        adjust_generator_result(sig, NULL, function->def->code.get());
        if (!check_call_args(sig, args, env, true))
            return false;
        result = signature_result_type(sig);
        return true;
    }

    bool check_polymorphic_call(const TypeNode *callee_type,
                                const std::vector<struct ast *> &args,
                                Env &env, const TypeNode *&result,
                                const GenericFunctionMeta *generic_meta = nullptr) {
        TypeBindings bindings;
        int count = type_function_param_count(callee_type);
        bool has_spread = false;
        for (struct ast *arg : args) {
            if (arg && arg->nodetype == 'x') {
                has_spread = true;
                break;
            }
        }
        if (has_spread) {
            for (struct ast *arg : args)
                infer(arg, env);
            result = instantiate_type(type_function_result(callee_type),
                                      bindings);
            return true;
        }
        const TypeNode *compose_type =
            builtin_polymorphic_type("std.fn.compose");
        const TypeNode *pipe_type =
            builtin_polymorphic_type("std.fn.pipe");
        const char *binary_name = callee_type == compose_type
                                      ? "std.fn.compose"
                                      : (callee_type == pipe_type
                                             ? "std.fn.pipe"
                                             : nullptr);
        if (binary_name && args.size() != 2) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "%s expects exactly 2 argument(s), got %zu",
                          binary_name, args.size());
            int line = args.size() > 2
                           ? args[2]->line
                           : (args.empty() ? 0 : args[0]->line);
            int column = args.size() > 2
                             ? args[2]->column
                             : (args.empty() ? 0 : args[0]->column);
            report_error(line, column, message);
            return false;
        }
        if (!type_function_is_variadic(callee_type) &&
            args.size() > static_cast<std::size_t>(count)) {
            std::size_t extra = static_cast<std::size_t>(count);
            char message[256];
            if (type_function_optional_params(callee_type) > 0) {
                std::snprintf(
                    message, sizeof(message),
                    "function expects at most %d argument(s), got %zu",
                    count, args.size());
            } else {
                std::snprintf(message, sizeof(message),
                              "function expects %d argument(s), got %zu",
                              count, args.size());
            }
            report_error(args[extra] ? args[extra]->line : 0,
                         args[extra] ? args[extra]->column : 0, message);
            return false;
        }

        std::vector<const TypeNode *> actual_types(args.size(), NULL);
        for (std::size_t i = 0; i < args.size(); ++i) {
            struct ast *arg = args[i];
            const TypeNode *pattern =
                i < static_cast<std::size_t>(count)
                    ? type_function_param(callee_type, i)
                    : NULL;
            if (arg->nodetype == 'Z' && pattern &&
                type_is_function_signature(pattern)) {
                const TypeNode *expected_pattern =
                    instantiate_type(pattern, bindings);
                struct funcdef *def = (struct funcdef *)arg;
                check_funcdef(def, env);
                actual_types[i] = function_type_from_def(
                    def, env, expected_pattern);
            } else {
                actual_types[i] = infer(arg, env);
            }
            if (pattern &&
                !bind_type(actual_types[i], pattern, bindings)) {
                const TypeNode *expected_pattern =
                    instantiate_type(pattern, bindings);
                char message[512];
                std::snprintf(message, sizeof(message),
                              "expected %s, got %s",
                              type_display(expected_pattern),
                              type_display(actual_types[i]));
                report_error(arg->line, arg->column, message);
                return false;
            }
        }

        if (generic_meta) {
            for (std::size_t i = 0; i < generic_meta->params.size(); ++i) {
                const std::string &param = generic_meta->params[i];
                if (bindings.contains(param))
                    continue;
                if (i < generic_meta->defaults.size() &&
                    generic_meta->defaults[i])
                    bindings[param] = generic_meta->defaults[i];
            }
            for (std::size_t i = 0; i < generic_meta->params.size(); ++i) {
                auto binding = bindings.find(generic_meta->params[i]);
                if (binding == bindings.end() ||
                    i >= generic_meta->constraints.size())
                    continue;
                if (type_satisfies_generic_constraint(
                        binding->second, generic_meta->constraints[i],
                        &bindings))
                    continue;
                int line = args.empty() ? 0 : args[0]->line;
                int column = args.empty() ? 0 : args[0]->column;
                std::string message =
                    std::string("type argument ") +
                    type_display(binding->second) +
                    " does not satisfy generic constraint for " +
                    generic_meta->name;
                report_error(line, column, message.c_str());
                return false;
            }
        }

        for (std::size_t i = 0; i < args.size(); ++i) {
            const TypeNode *pattern =
                i < static_cast<std::size_t>(count)
                    ? type_function_param(callee_type, i)
                    : NULL;
            const TypeNode *expected_pattern =
                pattern ? instantiate_type(pattern, bindings) : type_any();
            if (!check_expr(args[i], expected_pattern, env, false,
                            needs_static_check(expected_pattern)))
                return false;
        }
        result = instantiate_type(type_function_result(callee_type),
                                  bindings);
        return true;
    }

    bool direct_builtin_functype(const struct ast *callee, int &functype) {
        if (!callee || callee->nodetype != 'V')
            return false;
        const struct value_t *value = ((const struct val *)callee)->val;
        if (!value || value->type != T_builtin)
            return false;
        functype = ((const struct builtin_value_t *)value)->functype;
        return true;
    }

    struct BuiltinMethod {
        enum type_constraint_kind receiver;
        const char *name;
        const char *canonical;
        int functype;
    };

    static const BuiltinMethod *find_builtin_method(
        enum type_constraint_kind receiver, const std::string &name) {
        static const BuiltinMethod methods[] = {
            {TYPE_LIST, "length", "std.list.length", B_len},
            {TYPE_LIST, "iter", "std.list.iter", B_iter_elements},
            {TYPE_LIST, "slice", "std.list.slice", B_list_slice},
            {TYPE_LIST, "contains", "std.list.contains", B_list_contains},
            {TYPE_LIST, "index", "std.list.index", B_list_index},
            {TYPE_LIST, "reverse", "std.list.reverse", B_list_reverse},
            {TYPE_LIST, "sort", "std.list.sort", B_list_sort},
            {TYPE_LIST, "sort_by", "std.list.sort_by", B_list_sort_by},
            {TYPE_LIST, "sort_desc", "std.list.sort_desc", B_list_sort_desc},
            {TYPE_LIST, "is_sorted", "std.list.is_sorted",
             B_list_is_sorted},
            {TYPE_LIST, "append", "std.list.append", B_list_append},
            {TYPE_LIST, "map", "std.list.map", B_list_map},
            {TYPE_LIST, "filter", "std.list.filter", B_list_filter},
            {TYPE_LIST, "reduce", "std.list.reduce", B_list_reduce},
            {TYPE_LIST, "unique", "std.list.unique", B_list_unique},
            {TYPE_LIST, "unique_by", "std.list.unique_by",
             B_list_unique_by},
            {TYPE_LIST, "group_by", "std.list.group_by", B_list_group_by},
            {TYPE_LIST, "chunk", "std.list.chunk", B_list_chunk},
            {TYPE_LIST, "window", "std.list.window", B_list_window},
            {TYPE_LIST, "zip", "std.list.zip", B_list_zip},
            {TYPE_LIST, "top_k", "std.list.top_k", B_list_top_k},
            {TYPE_LIST, "binary_search", "std.list.binary_search",
             B_list_binary_search},

            {TYPE_DICT, "length", "std.dict.length", B_len},
            {TYPE_DICT, "get", "std.dict.get", B_dict_get},
            {TYPE_DICT, "has", "std.dict.has", B_dict_has},
            {TYPE_DICT, "keys", "std.dict.keys", B_dict_keys},
            {TYPE_DICT, "values", "std.dict.values", B_dict_values},
            {TYPE_DICT, "items", "std.dict.items", B_dict_items},
            {TYPE_DICT, "delete", "std.dict.delete", B_dict_delete},
            {TYPE_DICT, "merge", "std.dict.merge", B_dict_merge},
            {TYPE_DICT, "index_by", "std.dict.index_by",
             B_dict_index_by},
            {TYPE_DICT, "iter", "std.dict.iter", B_iter_items},
            {TYPE_DICT, "iter_keys", "std.dict.iter_keys", B_iter_keys},
            {TYPE_DICT, "iter_values", "std.dict.iter_values",
             B_iter_values},
            {TYPE_DICT, "iter_items", "std.dict.iter_items", B_iter_items},

            {TYPE_SET, "size", "std.set.size", B_set_size},
            {TYPE_SET, "length", "std.set.length", B_len},
            {TYPE_SET, "iter", "std.set.iter", B_iter_elements},
            {TYPE_SET, "add", "std.set.add", B_set_add},
            {TYPE_SET, "remove", "std.set.remove", B_set_remove},
            {TYPE_SET, "has", "std.set.has", B_set_has},
            {TYPE_SET, "values", "std.set.values", B_set_values},
            {TYPE_SET, "union", "std.set.union", B_set_union},
            {TYPE_SET, "intersect", "std.set.intersect", B_set_intersect},
            {TYPE_SET, "difference", "std.set.difference",
             B_set_difference},
            {TYPE_SET, "is_subset", "std.set.is_subset", B_set_is_subset},

            {TYPE_DEQUE, "size", "std.deque.size", B_deque_size},
            {TYPE_DEQUE, "length", "std.deque.length", B_len},
            {TYPE_DEQUE, "iter", "std.deque.iter", B_iter_elements},
            {TYPE_DEQUE, "push_front", "std.deque.push_front",
             B_deque_push_front},
            {TYPE_DEQUE, "push_back", "std.deque.push_back",
             B_deque_push_back},
            {TYPE_DEQUE, "peek_front", "std.deque.peek_front",
             B_deque_peek_front},
            {TYPE_DEQUE, "peek_back", "std.deque.peek_back",
             B_deque_peek_back},
            {TYPE_DEQUE, "pop_front", "std.deque.pop_front",
             B_deque_pop_front},
            {TYPE_DEQUE, "pop_back", "std.deque.pop_back",
             B_deque_pop_back},
            {TYPE_DEQUE, "to_list", "std.deque.to_list", B_deque_to_list},

            {TYPE_HEAP, "size", "std.heap.size", B_heap_size},
            {TYPE_HEAP, "length", "std.heap.length", B_len},
            {TYPE_HEAP, "iter", "std.heap.iter", B_iter_elements},
            {TYPE_HEAP, "push", "std.heap.push", B_heap_push},
            {TYPE_HEAP, "peek", "std.heap.peek", B_heap_peek},
            {TYPE_HEAP, "pop", "std.heap.pop", B_heap_pop},
            {TYPE_HEAP, "to_list", "std.heap.to_list", B_heap_to_list},

            {TYPE_STRING, "length", "std.string.length", B_len},
            {TYPE_BYTES, "length", "std.bytes.length", B_len},
            {TYPE_STRING, "iter", "std.iter.elements", B_iter_elements},
            {TYPE_BYTES, "iter", "std.iter.elements", B_iter_elements},
            {TYPE_GENERATOR, "iter", "std.iter.elements", B_iter_elements},
            {TYPE_PAIR, "length", "std.pair.length", B_len},
            {TYPE_TUPLE, "length", "std.tuple.length", B_len},
            {TYPE_PAIR, "iter", "std.iter.elements", B_iter_elements},
            {TYPE_TUPLE, "iter", "std.iter.elements", B_iter_elements},
        };
        for (const BuiltinMethod &method : methods) {
            if (method.receiver == receiver && name == method.name)
                return &method;
        }
        return NULL;
    }

    static bool builtin_method_name(const struct ast *callee,
                                    std::string &name) {
        if (!callee || callee->nodetype != 'j' || !callee->r ||
            callee->r->nodetype != 'V')
            return false;
        const struct value_t *value = ((const struct val *)callee->r)->val;
        if (!value || value->type != T_string)
            return false;
        name = ((const struct string_value_t *)value)->value;
        return true;
    }

    bool check_explicit_generic_call(
        struct ufncall *call, struct index_node *bracket,
        const std::vector<struct ast *> &args, Env &env,
        const TypeNode *&result) {
        std::string name;
        if (!flatten_path(bracket->l, name) ||
            name.find('.') != std::string::npos) {
            report_error(bracket->line, bracket->column,
                         "explicit generic instantiation requires a "
                         "function name");
            return false;
        }
        auto generic = g_generic_function_params.find(name);
        if (generic == g_generic_function_params.end()) {
            auto local = generic_functions.find(name);
            if (local != generic_functions.end())
                generic = g_generic_function_params.emplace(
                    name, local->second).first;
        }
        FunctionSig sig;
        bool have_signature = false;
        auto function = functions.find(name);
        if (function != functions.end()) {
            sig = function->second;
            have_signature = true;
        } else {
            struct symbol *sym = lookupsym(name.c_str());
            if (sym && sym->val && sym->val->type == T_func) {
                struct func_value_t *fn = (struct func_value_t *)sym->val;
                if (fn->def && fn->def->code) {
                    sig = signature_from_symlist(fn->def->code->sl);
                    sig.result = fn->def->code->ret_type
                                     ? type_from_constraint(
                                           fn->def->code->ret_type.get())
                                     : type_any();
                    sig.is_generator = fn->def->code->is_generator;
                    have_signature = true;
                }
            }
        }
        if (generic == g_generic_function_params.end() || !have_signature) {
            report_error(bracket->line, bracket->column,
                         "explicit type arguments require a generic function");
            return false;
        }

        if (bracket->type_args_error) {
            report_error(bracket->line, bracket->column,
                         bracket->type_args_error);
            return false;
        }
        std::vector<struct type_constraint *> constraints =
            generic_type_arg_constraints(bracket->type_args);
        if (constraints.size() != generic->second.params.size()) {
            std::string message =
                "function " + name + " expects " +
                std::to_string(generic->second.params.size()) +
                " type argument(s), got " +
                std::to_string(constraints.size());
            report_error(bracket->line, bracket->column, message.c_str());
            return false;
        }

        TypeBindings bindings;
        for (std::size_t i = 0; i < constraints.size(); ++i) {
            const TypeNode *arg = type_from_constraint(constraints[i]);
            bindings[generic->second.params[i]] = arg;
            if (!check_type_argument_is_type(arg, bracket->line,
                                             bracket->column))
                return false;
            if (i < generic->second.constraints.size() &&
                !type_satisfies_generic_constraint(
                    arg, generic->second.constraints[i])) {
                std::string message =
                    std::string("type argument ") + type_display(arg) +
                    " does not satisfy generic constraint for " + name;
                report_error(bracket->line, bracket->column,
                             message.c_str());
                return false;
            }
        }

        for (const TypeNode *&param : sig.params)
            param = instantiate_type(param, bindings);
        if (sig.result)
            sig.result = instantiate_type(sig.result, bindings);
        if (sig.rest)
            sig.rest = instantiate_type(sig.rest, bindings);
        if (!check_call_args(sig, args, env, true))
            return false;
        result = signature_result_type(sig);

        /* Type arguments are erased; the runtime call targets the function
         * directly once the semantic phase has validated them. */
        call->callee = bracket->l;
        bracket->l = NULL;
        return true;
    }

    bool check_call(struct ast *expr, const TypeNode *expected, Env &env,
                    const TypeNode *&result) {
        struct ufncall *call = (struct ufncall *)expr;
        result = type_any();
        std::vector<struct ast *> args;
        collect_call_args(call->args, args);
        std::string path;
        bool has_path = flatten_path(call->callee, path);
        std::string canonical =
            has_path ? canonical_builtin_path(path, source)
                     : std::string();
        if (has_path && path.find('.') == std::string::npos) {
            if (path == "list" && callee_is_builtin(path, B_list, env))
                canonical = "std.list.new";
            else if (path == "dict" && callee_is_builtin(path, B_dict, env))
                canonical = "std.dict.new";
        }
        bool spread = false;
        for (struct ast *arg : args) {
            if (arg && arg->nodetype == 'x') {
                spread = true;
                break;
            }
        }

        /*
         * Direct `await std.*_async(...)` / `launch std.*_async(...)` can use
         * the builtin's internal task-returning entry instead of creating an
         * outer fiber.  Keep this restricted to statically resolved builtins:
         * wrappers, first-class function values and postfix chains still need
         * a real fiber.  FFI is excluded because its implementation returns a
         * plain value rather than a task.
         */
        call->raw_async = 0;
        if (!spread && call->launch && !path.empty() &&
            path.size() >= 6 &&
            path.compare(path.size() - 6, 6, "_async") == 0 &&
            path != "std.ffi.call_async" &&
            canonical != "std.ffi.call_async") {
            std::string root = path_root(path);
            struct value_t *callee_value = NULL;
            if (!env.lookup(root) && !functions.contains(root) &&
                resolve_namespace_value(path, callee_value) && callee_value &&
                callee_value->type == T_builtin)
                call->raw_async = 1;
        }

        /*
         * Built-in container values expose their module functions as methods:
         * `xs.length()`, `d.iter_keys()`, `q.push_back(x)`, ...  Resolve from
         * the receiver's static container type and rewrite the call to the
         * corresponding builtin with the receiver as the first argument.
         */
        if (!spread && call->callee && call->callee->nodetype == 'j' &&
            call->callee->l) {
            std::string method;
            if (builtin_method_name(call->callee, method)) {
                const TypeNode *receiver =
                    infer(call->callee->l, env);
                if (receiver &&
                    (receiver->kind == TYPE_LIST ||
                     receiver->kind == TYPE_DICT ||
                     receiver->kind == TYPE_SET ||
                     receiver->kind == TYPE_DEQUE ||
                     receiver->kind == TYPE_HEAP ||
                     receiver->kind == TYPE_STRING ||
                     receiver->kind == TYPE_BYTES ||
                     receiver->kind == TYPE_GENERATOR ||
                     receiver->kind == TYPE_PAIR ||
                     receiver->kind == TYPE_TUPLE)) {
                    const BuiltinMethod *builtin =
                        find_builtin_method(receiver->kind, method);
                    if (builtin) {
                        std::vector<struct ast *> call_args;
                        call_args.push_back(call->callee->l);
                        call_args.insert(call_args.end(), args.begin(),
                                         args.end());
                        const TypeNode *builtin_result = type_any();
                        if (!check_builtin(*this, builtin->canonical,
                                           call_args, expected, env,
                                           builtin_result))
                            return false;
                        struct ast *receiver_expr = call->callee->l;
                        struct ast *field = call->callee->r;
                        call->callee->l = NULL;
                        call->callee->r = NULL;
                        treefree(field);
                        treefree(call->callee);
                        call->callee = newbuiltin(builtin->functype);
                        call->args =
                            newast('L', receiver_expr, call->args);
                        result = builtin_result;
                        return true;
                    }
                }
            }
        }

        if (!spread && call->callee &&
            call->callee->nodetype == 'G') {
            struct index_node *bracket =
                (struct index_node *)call->callee;
            if (bracket->generic_candidate)
                return check_explicit_generic_call(
                    call, bracket, args, env, result);
        }

        int direct_builtin = -1;
        if (!has_path &&
            direct_builtin_functype(call->callee, direct_builtin) &&
            direct_builtin == B_ref_wrap) {
            if (args.size() != 1) {
                char message[128];
                std::snprintf(message, sizeof(message),
                              "ref expects 1 argument, got %zu",
                              args.size());
                report_error(expr->line, expr->column, message);
                return false;
            }
            const TypeNode *argument = infer(args[0], env);
            if (argument->kind == TYPE_ANY) {
                result = type_any();
                return true;
            }
            if (argument->kind == TYPE_NAMED) {
                result = type_container(TYPE_REF, {argument});
                return true;
            }
            char message[256];
            std::snprintf(message, sizeof(message),
                          "ref expects a struct value, got %s",
                          type_display(argument));
            report_error(args[0]->line, args[0]->column, message);
            return false;
        }

        if (!spread &&
            (canonical == "std.fn.compose" ||
             canonical == "std.fn.pipe") &&
            args.size() != 2) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "%s expects exactly 2 argument(s), got %zu",
                          canonical.c_str(), args.size());
            int line = args.size() > 2 ? args[2]->line
                                       : (call->callee ? call->callee->line
                                                       : 0);
            int column = args.size() > 2
                             ? args[2]->column
                             : (call->callee ? call->callee->column : 0);
            report_error(line, column, message);
            return false;
        }

        /*
         * Enforce the maximum arity of known builtin templates even when the
         * call is otherwise deferred to the runtime builtin.  Optional
         * trailing parameters are included in the template, so this only
         * rejects genuinely extra arguments.
         */
        if (!canonical.empty()) {
            const TypeNode *polymorphic =
                builtin_polymorphic_type(canonical);
            int maximum = type_function_param_count(polymorphic);
            if (!spread && maximum >= 0 && !type_function_is_variadic(
                                              polymorphic) &&
                args.size() > static_cast<std::size_t>(maximum)) {
                std::size_t extra = static_cast<std::size_t>(maximum);
                char message[256];
                if (type_function_optional_params(polymorphic) > 0) {
                    std::snprintf(
                        message, sizeof(message),
                        "function expects at most %d argument(s), got %zu",
                        maximum, args.size());
                } else {
                    std::snprintf(
                        message, sizeof(message),
                        "function expects %d argument(s), got %zu",
                        maximum, args.size());
                }
                report_error(args[extra] ? args[extra]->line : 0,
                             args[extra] ? args[extra]->column : 0,
                             message);
                return false;
            }
        }

        /*
         * Container builtin wrappers in std.list/std.dict/... carry better
         * hand-written signatures than their generic adapter function
         * values, so try the builtin table before using a function value's
         * own signature.
         */
        bool allow_builtin_check =
            has_path &&
            (canonical.starts_with("std.iter.") ||
             canonical.starts_with("std.generator.") ||
             canonical == "std.set.from_list" ||
             canonical == "std.heap.new" ||
             canonical == "std.heap.from_list" ||
             canonical == "std.dict.index_by" ||
             canonical == "std.list.new" || canonical == "std.dict.new" ||
             canonical == "std.io.write_all" ||
             canonical.starts_with("std.thread.") ||
             canonical.starts_with("std.worker.") ||
             canonical.starts_with("std.process.") ||
             canonical.starts_with("std.sys.") ||
             canonical == "std.entry.encode" ||
             needs_static_check(expected) ||
             (!args.empty() &&
              expr_has_declared_container(args[0], env)));
        if (allow_builtin_check) {
            const TypeNode *builtin_result = type_any();
            if (check_builtin(*this, canonical, args, expected, env,
                              builtin_result)) {
                result = builtin_result;
                return true;
            }
        }

        if (canonical == "std.fn.compose" || canonical == "std.fn.pipe") {
            for (struct ast *arg : args) {
                const TypeNode *actual = infer(arg, env);
                if (actual->kind == TYPE_FUNCTION ||
                    actual->kind == TYPE_BUILTIN ||
                    actual->kind == TYPE_CALLABLE ||
                    actual->kind == TYPE_ANY)
                    continue;
                char message[512];
                std::snprintf(message, sizeof(message),
                              "%s expects callables, got %s",
                              canonical.c_str(), type_display(actual));
                report_error(arg->line, arg->column, message);
                return false;
            }
        }

        if (call->callee && call->callee->nodetype == 'j') {
            if (!check_ref_receiver(call->callee, env))
                return false;
        }
        if (call->callee) {
            const TypeNode *callee_type = infer(call->callee, env);
            if (type_is_function_signature(callee_type)) {
                if (type_contains_vars(callee_type)) {
                    /*
                     * For a direct std.list/std.dict/... call without enough
                     * annotation context, keep the historical behaviour:
                     * defer invalid base types to the runtime builtin.
                     */
                    bool container_builtin_path =
                        canonical.starts_with("std.list.") ||
                        canonical.starts_with("std.dict.") ||
                        canonical.starts_with("std.set.") ||
                        canonical.starts_with("std.deque.") ||
                        canonical.starts_with("std.heap.");
                    if (!container_builtin_path || allow_builtin_check) {
                        const GenericFunctionMeta *generic_meta = nullptr;
                        if (has_path &&
                            path.find('.') == std::string::npos) {
                            auto it = g_generic_function_params.find(path);
                            if (it == g_generic_function_params.end()) {
                                auto local = generic_functions.find(path);
                                if (local != generic_functions.end())
                                    it = g_generic_function_params
                                             .emplace(path, local->second)
                                             .first;
                            }
                            if (it != g_generic_function_params.end())
                                generic_meta = &it->second;
                        }
                        if (!check_polymorphic_call(callee_type, args, env,
                                                    result, generic_meta))
                            return false;
                        return true;
                    }
                } else {
                    FunctionSig sig;
                    int count = type_function_param_count(callee_type);
                    for (int i = 0; i < count; ++i)
                        sig.params.push_back(
                            type_function_param(callee_type,
                                                (std::size_t)i));
                    sig.result = type_function_result(callee_type);
                    sig.variadic = type_function_is_variadic(callee_type);
                    sig.optional_params =
                        type_function_optional_params(callee_type);
                    if (sig.variadic)
                        sig.rest = type_function_rest(callee_type);
                    if (!check_call_args(sig, args, env, true))
                        return false;
                    result = sig.result ? sig.result : type_any();
                    return true;
                }
            }
        }

        if (has_path && path.find('.') == std::string::npos) {
            FunctionSig sig;
            bool found = false;
            auto it = functions.find(path);
            if (it != functions.end()) {
                sig = it->second;
                found = true;
            } else {
                struct symbol *sym = lookupsym(path.c_str());
                if (sym && sym->val && sym->val->type == T_func) {
                    struct func_value_t *fn =
                        (struct func_value_t *)sym->val;
                    if (fn->def && fn->def->code) {
                        sig = signature_from_symlist(fn->def->code->sl);
                        sig.result =
                            fn->def->code->ret_type
                                ? type_from_constraint(
                                      fn->def->code->ret_type.get())
                                : type_any();
                        sig.is_generator =
                            fn->def->code->is_generator;
                        found = true;
                    }
                }
            }
            if (found) {
                if (!check_call_args(sig, args, env, true))
                    return false;
                result = signature_result_type(sig);
                return true;
            }
        }

        if (has_path && path.find('.') != std::string::npos) {
            if (check_namespace_call(path, args, env, result))
                return true;
        }

        if (call->callee && call->callee->nodetype == 'j') {
            if (check_method_call(call->callee, args, env, result,
                                  call->wait_sugar != 0))
                return true;
        }

        if (call->callee)
            infer(call->callee, env);
        for (struct ast *arg : args)
            infer(arg, env);
        result = type_any();
        return true;
    }

    static struct value_t *namespace_field(struct value_t *value,
                                           const std::string &name) {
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

    bool resolve_namespace_value(const std::string &path,
                                 struct value_t *&out) {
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

    bool ll_in_range(__int128 value);

    bool const_int_arg(struct ast *node, long long &out);

    bool range_callee_is_builtin(struct ast *callee, Env &env);

    void try_mark_range_fast(struct forinloop *f, Env &env);

    bool resolve_namespace_type(const std::string &path,
                                const TypeNode *&type,
                                bool *fixed = NULL) {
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

    bool expr_fixed(struct ast *expr, Env &env);

    bool expr_has_declared_container(struct ast *expr, Env &env);

    void degrade_inferred_lvalue(struct ast *target, Env &env);

    bool check_assignment(struct ast *target, struct ast *value, Env &env,
                          bool compound, int op = 0) {
        if (!target)
            return true;
        invalidate_lvalue_facts(target, env);
        if (target->nodetype == 'N') {
            const char *name = ((struct symref *)target)->name;
            Env *owner = env.owner_of(name ? name : "");
            VarInfo info = owner
                               ? owner->vars[name ? name : ""]
                               : lookup_var(name ? name : "", env);
            if (info.fixed) {
                const TypeNode *declared_target =
                    info.declared ? info.declared : info.type;
                bool ok;
                if (compound) {
                    const TypeNode *result = type_any();
                    ok = check_compound_op(target, value, declared_target,
                                           op, true, env, result);
                } else {
                    ok = check_expr(value, declared_target, env, false,
                                    needs_static_check(declared_target));
                }
                if (info.declared && owner)
                    owner->vars[name ? name : ""].type =
                        info.declared;
                return ok;
            }
            if (compound) {
                const TypeNode *result = type_any();
                if (!check_compound_op(target, value, info.type, op, false,
                                       env, result))
                    return false;
                if (owner) {
                    VarInfo &assigned = owner->vars[name ? name : ""];
                    assigned.type = owner == &env ? result : type_any();
                    assigned.declared = nullptr;
                    assigned.fixed = false;
                    if (assigned.exported && !package.empty())
                        g_exported_types[package][name ? name : ""] =
                            assigned;
                }
                return true;
            }
            const TypeNode *rhs =
                value ? infer(value, env) : type_any();
            if (owner) {
                VarInfo &assigned = owner->vars[name ? name : ""];
                assigned.type = owner == &env ? rhs : type_any();
                assigned.declared = nullptr;
                assigned.fixed = false;
                if (assigned.exported && !package.empty())
                    g_exported_types[package][name ? name : ""] = assigned;
            }
            return true;
        }

        bool fixed = expr_fixed(lvalue_root(target), env);
        if (fixed)
            return check_lvalue(target, value, env, compound, op);

        if (value)
            infer(value, env);
        degrade_inferred_lvalue(target, env);
        return true;
    }

    const TypeNode *function_type_from_sig(const FunctionSig &sig);

    const TypeNode *inferred_generator_type(const struct funcdef *def,
                                            bool send) {
        if (!def)
            return NULL;
        if (send) {
            auto it = generator_sends.find(def);
            if (it != generator_sends.end())
                return it->second;
        } else {
            auto it = generator_elements.find(def);
            if (it != generator_elements.end())
                return it->second;
        }
        std::string key = generator_identity(def);
        std::string location = generator_location_identity(def);
        if (send) {
            auto it = g_generator_send_type_map.find(key);
            if (it == g_generator_send_type_map.end())
                it = g_generator_send_type_map.find(location);
            return it == g_generator_send_type_map.end() ? NULL
                                                         : it->second;
        }
        auto it = g_generator_element_types.find(key);
        if (it == g_generator_element_types.end())
            it = g_generator_element_types.find(location);
        return it == g_generator_element_types.end() ? NULL : it->second;
    }

    /*
     * The forwarder for a decorated generator method is an ordinary function
     * returning a generator.  Recover the yield/send types from the hidden
     * method body and store them as the forwarder's static return annotation
     * so later statements in the same source see generator[T, S].
     */
    void annotate_decorated_generator(struct funcdef *def);

    void adjust_generator_result(FunctionSig &sig,
                                 const struct funcdef *def,
                                 const struct function_code *code) {
        if (!sig.is_generator)
            return;
        const TypeNode *element = NULL;
        const TypeNode *send = NULL;
        if (def) {
            auto it = generator_elements.find(def);
            if (it != generator_elements.end())
                element = it->second;
            auto send_it = generator_sends.find(def);
            if (send_it != generator_sends.end())
                send = send_it->second;
        }
        if (code) {
            std::string key = generator_identity(code);
            std::string location = generator_location_identity(code);
            if (!element) {
                auto it = g_generator_element_types.find(key);
                if (it == g_generator_element_types.end())
                    it = g_generator_element_types.find(location);
                if (it != g_generator_element_types.end())
                    element = it->second;
            }
            if (!send) {
                auto it = g_generator_send_type_map.find(key);
                if (it == g_generator_send_type_map.end())
                    it = g_generator_send_type_map.find(location);
                if (it != g_generator_send_type_map.end())
                    send = it->second;
            }
        }
        if (element)
            sig.result = element;
        if (send)
            sig.generator_send = send;
    }

    const TypeNode *function_type_from_code(
        const struct function_code *code) {
        if (!code)
            return type_builtin(TYPE_FUNCTION);
        FunctionSig sig = signature_from_symlist(code->sl);
        sig.result = code->ret_type ? type_from_constraint(code->ret_type.get())
                                    : type_any();
        sig.is_generator = code->is_generator;
        adjust_generator_result(sig, NULL, code);
        return function_type_from_sig(sig);
    }

    const TypeNode *function_type_from_def(
        struct funcdef *def, Env &env,
        const TypeNode *expected = nullptr) {
        if (!def)
            return type_builtin(TYPE_FUNCTION);
        FunctionSig sig = signature_from_symlist(def->sl);
        sig.is_generator = def->is_generator;
        if (def->is_generator) {
            auto it = generator_elements.find(def);
            sig.result = it == generator_elements.end()
                             ? type_any()
                             : it->second;
            auto send = generator_sends.find(def);
            sig.generator_send = send == generator_sends.end()
                                     ? type_any()
                                     : send->second;
            return function_type_from_sig(sig);
        }

        bool use_expected =
            expected && type_is_function_signature(expected) &&
            (std::size_t)type_function_param_count(expected) ==
                sig.params.size();
        std::vector<const TypeNode *> params;
        std::size_t index = 0;
        for (struct symlist *item = def->sl; item; item = item->next) {
            const TypeNode *type = type_from_constraint(item->type);
            if (item->variadic) {
                if (type->kind == TYPE_ANY && use_expected &&
                    type_function_is_variadic(expected))
                    type = type_function_rest(expected);
                sig.rest = type;
                continue;
            }
            if (type->kind == TYPE_ANY && use_expected)
                type = type_function_param(expected, index);
            params.push_back(type);
            ++index;
        }
        sig.params = params;

        if (def->ret_type) {
            sig.result = type_from_constraint(def->ret_type);
            return function_type_from_sig(sig);
        }

        int return_count = 0;
        struct ast *return_expr =
            find_single_return(def->ast, return_count);
        if (!return_expr || return_count != 1) {
            sig.result = type_any();
            return function_type_from_sig(sig);
        }

        Env local;
        local.parent = &env;
        index = 0;
        for (struct symlist *item = def->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            if (item->variadic) {
                local.define(name, type_container(
                                       TYPE_LIST,
                                       {sig.rest ? sig.rest : type_any()}));
            } else {
                local.define(name, params[index++]);
            }
        }
        sig.result = infer(return_expr, local);
        return function_type_from_sig(sig);
    }

    const TypeNode *infer_iterable_element(struct ast *iterable,
                                           bool value_part,
                                           Env &env) {
        return iterable_element(infer(iterable, env), value_part);
    }

    const TypeNode *named_function_result(const char *name);

    const TypeNode *infer_lambda_result(struct ast *function,
                                        const TypeNode *element,
                                        Env &env) {
        if (!function || function->nodetype != 'Z')
            return type_any();
        struct funcdef *def = (struct funcdef *)function;
        check_funcdef(def, env);
        if (def->is_generator)
            return type_any();
        if (def->ret_type)
            return type_from_constraint(def->ret_type);
        if (!def->ast)
            return type_any();
        int return_count = 0;
        struct ast *return_expr =
            find_single_return(def->ast, return_count);
        if (!return_expr || return_count != 1)
            return type_any();

        Env local;
        local.parent = &env;
        bool first = true;
        for (struct symlist *item = def->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            const TypeNode *type = type_from_constraint(item->type);
            if (type->kind == TYPE_ANY) {
                if (first && !item->variadic)
                    type = element ? element : type_any();
            }
            if (item->variadic)
                type = type_container(TYPE_LIST, {type});
            local.define(name, type);
            if (!item->variadic)
                first = false;
        }
        return infer(return_expr, local);
    }

    void bind_pattern_types(const struct ast *node,
                            const TypeNode *value, Env &env,
                            bool fixed = false,
                            bool allow_unproven_tuple = false) {
        if (!node)
            return;
        const struct pattern_node *pattern =
            (const struct pattern_node *)node;
        switch (pattern->nodetype) {
            case NODE_PATTERN_BINDING:
            case NODE_PATTERN_REST:
                if (pattern->name && *pattern->name &&
                    std::strcmp(pattern->name, "_") != 0)
                    env.define(pattern->name, value ? value : type_any(),
                               fixed);
                return;
            case NODE_PATTERN_AS: {
                if (pattern->items)
                    bind_pattern_types(pattern->items, value, env, fixed,
                                       allow_unproven_tuple);
                if (pattern->name && *pattern->name &&
                    std::strcmp(pattern->name, "_") != 0) {
                    const struct pattern_node *inner =
                        (const struct pattern_node *)pattern->items;
                    if (inner &&
                        inner->nodetype == NODE_PATTERN_TYPE) {
                        const TypeNode *type =
                            type_from_constraint(inner->type);
                        if (value &&
                            match_type(value, type) !=
                                MatchResult::Mismatch)
                            type = value;
                        env.define(pattern->name, type, true);
                    } else {
                        env.define(pattern->name,
                                   value ? value : type_any(), fixed);
                    }
                }
                return;
            }
            case NODE_PATTERN_TUPLE: {
                std::size_t arity = 0;
                for (const struct pattern_node *item =
                         (const struct pattern_node *)pattern->items;
                     item; item = (const struct pattern_node *)item->next)
                    ++arity;
                /*
                 * A nullable pair/tuple (union[T, null]) still has a unique
                 * tuple shape.  A union with another non-null member is not
                 * proven at this point and stays rejected.
                 */
                const TypeNode *tuple_value = value;
                if (tuple_value && tuple_value->kind == TYPE_UNION) {
                    const TypeNode *found = nullptr;
                    bool ambiguous = false;
                    for (const TypeNode *member : tuple_value->args) {
                        if (!member || member->kind == TYPE_NULL)
                            continue;
                        if (member->kind == TYPE_PAIR ||
                            member->kind == TYPE_TUPLE) {
                            if (found) {
                                ambiguous = true;
                                break;
                            }
                            found = member;
                        } else {
                            ambiguous = true;
                            break;
                        }
                    }
                    tuple_value = ambiguous ? nullptr : found;
                }
                const bool proven =
                    tuple_value && (tuple_value->kind == TYPE_PAIR ||
                                    tuple_value->kind == TYPE_TUPLE);
                if (!proven && !allow_unproven_tuple) {
                    char message[192];
                    std::snprintf(
                        message, sizeof(message),
                        "tuple pattern requires a pair or tuple, got %s",
                        value ? type_display(value) : "null");
                    report_error(node->line, node->column, message);
                }
                if (proven && tuple_value->args.size() != arity) {
                    char message[192];
                    std::snprintf(
                        message, sizeof(message),
                        "tuple pattern expects %zu element(s), got %zu",
                        arity, tuple_value->args.size());
                    report_error(node->line, node->column, message);
                }
                std::size_t index = 0;
                for (const struct pattern_node *item =
                         (const struct pattern_node *)pattern->items;
                     item;
                     item = (const struct pattern_node *)item->next,
                     ++index) {
                    const TypeNode *element =
                        proven && index < tuple_value->args.size()
                            ? tuple_value->args[index]
                            : type_any();
                    bind_pattern_types((const struct ast *)item, element,
                                       env, fixed, allow_unproven_tuple);
                }
                return;
            }
            case NODE_PATTERN_LIST: {
                if (value && (value->kind == TYPE_PAIR ||
                              value->kind == TYPE_TUPLE)) {
                    std::size_t index = 0;
                    const TypeNode *rest_element =
                        type_element(value, 0);
                    for (std::size_t i = 1; i < value->args.size(); ++i)
                        rest_element =
                            join_types(rest_element, value->args[i]);
                    const TypeNode *rest =
                        type_container(TYPE_LIST, {rest_element});
                    for (const struct pattern_node *item =
                             (const struct pattern_node *)pattern->items;
                         item;
                         item = (const struct pattern_node *)item->next) {
                        if (item->nodetype == NODE_PATTERN_REST) {
                            bind_pattern_types((const struct ast *)item,
                                               rest, env, fixed,
                                               allow_unproven_tuple);
                        } else {
                            const TypeNode *element =
                                index < value->args.size()
                                    ? value->args[index]
                                    : type_any();
                            bind_pattern_types((const struct ast *)item,
                                               element, env, fixed,
                                               allow_unproven_tuple);
                            ++index;
                        }
                    }
                    return;
                }
                const TypeNode *element = type_any();
                const TypeNode *rest = value ? value : type_any();
                if (value && value->kind == TYPE_LIST) {
                    element = value->args.empty() ? type_any()
                                                  : value->args[0];
                    rest = value;
                }
                for (const struct pattern_node *item =
                         (const struct pattern_node *)pattern->items;
                     item; item = (const struct pattern_node *)item->next) {
                    if (item->nodetype == NODE_PATTERN_REST)
                        bind_pattern_types((const struct ast *)item, rest,
                                           env, fixed,
                                           allow_unproven_tuple);
                    else
                        bind_pattern_types((const struct ast *)item, element,
                                           env, fixed,
                                           allow_unproven_tuple);
                }
                return;
            }
            case NODE_PATTERN_CONTAINER: {
                const char *pattern_name = pattern->name;
                const char *pattern_source = pattern->source;
                const char *pattern_variant = pattern->variant;
                qualified_literal_type qualified;
                std::string fallback_name;
                std::string fallback_variant;
                if (pattern->qualified) {
                    if (resolve_qualified_literal_type(
                            pattern->source, pattern->name, qualified)) {
                        if (qualified.structure) {
                            pattern_name = qualified.structure->name.c_str();
                            pattern_source =
                                qualified.structure->source.c_str();
                            pattern_variant = nullptr;
                        } else if (qualified.enumeration) {
                            pattern_name =
                                qualified.enumeration->name.c_str();
                            pattern_source =
                                qualified.enumeration->source.c_str();
                            pattern_variant =
                                qualified.variant_name.c_str();
                        }
                    } else {
                        std::string text =
                            pattern->name ? pattern->name : "";
                        const std::size_t dot = text.rfind('.');
                        if (dot != std::string::npos && dot > 0 &&
                            dot + 1 < text.size()) {
                            fallback_name = text.substr(0, dot);
                            fallback_variant = text.substr(dot + 1);
                            pattern_name = fallback_name.c_str();
                            pattern_variant = fallback_variant.c_str();
                        }
                    }
                }
                if (pattern_name) {
                    const TypeNode *pattern_type =
                        type_named(pattern_source, pattern_name);
                    structtype_lookup_result lookup;
                    ConstTypeMap *static_fields = NULL;
                    StaticTypeInfo *info =
                        find_static_info(pattern_type);
                    struct variant_def *variant = NULL;
                    struct_def *structure = NULL;

                    if (lookup_named_type(pattern_type, lookup)) {
                        if (lookup.enumeration && pattern_variant) {
                            auto vit =
                                lookup.enumeration->variant_index.find(
                                    pattern_variant);
                            if (vit !=
                                lookup.enumeration->variant_index.end())
                                variant = &lookup.enumeration->variants[
                                    (size_t)vit->second];
                            else if (info && info->is_enum)
                                static_fields = &info->variants[
                                    pattern_variant];
                        } else if (lookup.structure) {
                            structure = lookup.structure;
                        }
                    } else if (info) {
                        if (info->is_enum && pattern_variant) {
                            auto vit = info->variants.find(
                                pattern_variant);
                            if (vit != info->variants.end())
                                static_fields = &vit->second;
                        } else if (!info->is_enum) {
                            static_fields = &info->fields;
                        }
                    }

                    for (struct pattern_field *field = pattern->fields;
                         field; field = field->next) {
                        const TypeNode *field_type = type_any();
                        if (field->pattern && field->key) {
                            if (variant) {
                                auto fit = variant->field_index.find(
                                    field->key);
                                if (fit != variant->field_index.end())
                                    field_type = type_from_constraint(
                                        &variant->fields[
                                             (size_t)fit->second]
                                             .type);
                            } else if (structure) {
                                auto fit = structure->field_index.find(
                                    field->key);
                                if (fit != structure->field_index.end())
                                    field_type = type_from_constraint(
                                        &structure->fields[
                                             (size_t)fit->second]
                                             .type);
                            } else if (static_fields) {
                                auto fit = static_fields->find(field->key);
                                if (fit != static_fields->end())
                                    field_type = fit->second;
                            }
                            bind_pattern_types(field->pattern, field_type,
                                               env, fixed,
                                               allow_unproven_tuple);
                        } else if (field->rest_name) {
                            env.define(field->rest_name, type_any(), fixed);
                        }
                    }
                    break;
                }

                const TypeNode *field_type = type_any();
                const TypeNode *rest_type = value ? value : type_any();
                if (value && value->kind == TYPE_DICT) {
                    field_type = value->args.size() < 2
                                     ? type_any()
                                     : value->args[1];
                    rest_type = value;
                }
                for (struct pattern_field *field = pattern->fields; field;
                     field = field->next) {
                    if (field->pattern)
                        bind_pattern_types(field->pattern, field_type, env,
                                           fixed, allow_unproven_tuple);
                    else if (field->rest_name)
                        env.define(field->rest_name, rest_type, fixed);
                }
                return;
            }
            case NODE_PATTERN_OR:
                for (const struct pattern_node *item =
                         (const struct pattern_node *)pattern->items;
                     item; item = (const struct pattern_node *)item->next)
                    bind_pattern_types((const struct ast *)item, value, env,
                                       fixed, allow_unproven_tuple);
                return;
            case NODE_PATTERN_TYPE:
            case NODE_PATTERN_LITERAL:
            case NODE_PATTERN_RANGE:
            case NODE_PATTERN_NEVER:
            default:
                return;
        }
    }

    bool check_struct_literal(struct ast *expr, Env &env);

    bool check_type_contracts(const TypeNode *type, int line, int column);

    bool check_funcdef(struct funcdef *def, Env &env,
                       const TypeNode *self_type = nullptr) {
        if (!def)
            return true;
        annotate_decorated_generator(def);
        FunctionSig sig;
        if (def->sl)
            sig = signature_from_symlist(def->sl);
        sig.result = def->ret_type ? type_from_constraint(def->ret_type)
                                   : type_any();
        sig.is_generator = def->is_generator;
        if (def->name) {
            functions[def->name] = sig;
            if (def->generic_params) {
                GenericFunctionMeta meta;
                meta.name = def->name;
                if (!collect_generic_param_meta(
                        def->generic_params, meta.params,
                        meta.constraints, meta.defaults, def->line,
                        def->column))
                    return false;
                if (!meta.params.empty()) {
                    generic_functions[def->name] = meta;
                    g_generic_function_params[def->name] = meta;
                }
            }
        }

        if (def->ret_type &&
            !check_type_contracts(type_from_constraint(def->ret_type),
                                  def->line, def->column))
            return false;

        for (struct symlist *item = def->sl; item; item = item->next) {
            if (item->type &&
                !check_type_contracts(type_from_constraint(item->type),
                                      def->line, def->column))
                return false;
            struct ast *default_value = symlist_default_ast(item);
            if (!default_value)
                continue;
            const TypeNode *expected =
                type_from_constraint(item->type);
            if (item->variadic)
                expected = type_container(TYPE_LIST, {expected});
            if (!check_expr(default_value, expected, env, false,
                            needs_static_check(expected)))
                return false;
        }

        const TypeNode *effective_self = self_type;
        if (!effective_self && def->method_self_type)
            effective_self =
                type_from_constraint(def->method_self_type);
        Env local;
        local.parent = &env;
        for (struct symlist *item = def->sl; item; item = item->next) {
            const char *name =
                item->sym && item->sym->name ? item->sym->name : "";
            const TypeNode *type = type_from_constraint(item->type);
            if (item->variadic)
                type = type_container(TYPE_LIST, {type});
            const bool annotated = item->type != NULL;
            bool fixed = annotated;
            if (effective_self && std::string(name) == "self") {
                type = annotated && item->type->kind == TYPE_REF
                           ? type_container(TYPE_REF, {effective_self})
                           : effective_self;
                fixed = true;
            }
            struct ast *pattern = symlist_pattern_ast(item);
            if (pattern && !annotated) {
                if (const TypeNode *implied =
                        tuple_pattern_param_type(item))
                    type = implied;
            }
            invalidate_root_facts(local, name);
            local.define(name, type, fixed);
            if (pattern)
                bind_pattern_types(pattern, type, local, fixed,
                                   !annotated);
        }

        /*
         * A decorated generator method forwarder returns whatever the
         * decorator chain produced.  Its signature is the original
         * generator[T, S], but the forwarding call itself is dynamically
         * typed, so do not type-check the return expression against it.
         */
        const TypeNode *return_expected =
            (!def->decorated_generator_source && def->ret_type)
                ? type_from_constraint(def->ret_type)
                : NULL;
        bool is_generator = def->is_generator != 0;
        const TypeNode *declared_generator = NULL;
        if (is_generator && return_expected &&
            return_expected->kind == TYPE_GENERATOR) {
            declared_generator = return_expected;
            return_expected = NULL;
        }
        const TypeNode *declared_yield =
            declared_generator ? type_element(declared_generator, 0)
                               : NULL;
        const TypeNode *declared_send =
            declared_generator ? type_element(declared_generator, 1)
                               : NULL;
        return_types.push_back(return_expected);
        FunctionSig *sig_entry = NULL;
        if (def->name) {
            auto it = functions.find(def->name);
            if (it != functions.end())
                sig_entry = &it->second;
        }
        if (is_generator) {
            yield_types.emplace_back();
            generator_send_types.push_back(declared_send
                                               ? declared_send
                                               : type_any());
            generator_yield_expected.push_back(declared_yield
                                                   ? declared_yield
                                                   : NULL);
        }
        bool ok = check_stmt(def->ast, local);
        if (is_generator) {
            const TypeNode *element = declared_yield;
            if (!element) {
                element = type_any();
                bool first = true;
                for (const TypeNode *type : yield_types.back()) {
                    element = first ? type : join_types(element, type);
                    first = false;
                }
            }
            const TypeNode *send = generator_send_types.back();
            yield_types.pop_back();
            generator_send_types.pop_back();
            generator_yield_expected.pop_back();
            generator_elements[def] = element;
            generator_sends[def] = send;
            std::string key = generator_identity(def);
            std::string location = generator_location_identity(def);
            g_generator_element_types[key] = element;
            g_generator_send_type_map[key] = send;
            g_generator_element_types[location] = element;
            g_generator_send_type_map[location] = send;
            if (ok && !error_) {
                std::shared_ptr<function_code> code =
                    get_function_code(def);
                if (code) {
                    std::string code_key = generator_identity(code.get());
                    std::string code_location =
                        generator_location_identity(code.get());
                    g_generator_element_types[code_key] = element;
                    g_generator_send_type_map[code_key] = send;
                    g_generator_element_types[code_location] = element;
                    g_generator_send_type_map[code_location] = send;
                }
            }
            if (sig_entry) {
                sig_entry->result = element;
                sig_entry->generator_send = send;
            }
        }
        return_types.pop_back();
        return ok;
    }

    bool check_struct_decl(struct struct_node *decl, Env &env);

    bool check_enum_decl(struct enum_node *decl, Env &env);

    bool check_impl_decl(struct impl_node *impl, Env &env);

    const TypeNode *iterable_element(const TypeNode *iterable,
                                     bool value_part) {
        if (!iterable)
            return type_any();
        switch (iterable->kind) {
            case TYPE_LIST:
            case TYPE_SET:
            case TYPE_DEQUE:
            case TYPE_HEAP:
                return iterable->args.empty() ? type_any()
                                              : iterable->args[0];
            case TYPE_DICT:
                if (iterable->args.size() < 2)
                    return type_any();
                if (value_part)
                    return iterable->args[1];
                return type_container(
                    TYPE_PAIR, {iterable->args[0], iterable->args[1]});
            case TYPE_STRING:
                return type_builtin(TYPE_CHAR);
            case TYPE_BYTES:
                return type_builtin(TYPE_BYTE);
            case TYPE_GENERATOR:
                return iterable->args.empty() ? type_any()
                                              : iterable->args[0];
            case TYPE_PAIR:
            case TYPE_TUPLE: {
                if (iterable->args.empty())
                    return type_any();
                const TypeNode *joined = iterable->args[0];
                for (std::size_t i = 1; i < iterable->args.size(); ++i)
                    joined = join_types(joined, iterable->args[i]);
                return joined;
            }
            case TYPE_NAMED: {
                structtype_lookup_result lookup;
                if (!lookup_type_node(iterable, lookup))
                    return type_any();
                if (lookup.protocol &&
                    lookup.protocol->builtin_kind ==
                        PROTOCOL_BUILTIN_ITERABLE)
                    return iterable->args.empty() ? type_any()
                                                  : iterable->args[0];
                const type_def *def =
                    lookup.kind == STRUCTTYPE_LOOKUP_STRUCT
                        ? static_cast<const type_def *>(lookup.structure)
                        : (lookup.kind == STRUCTTYPE_LOOKUP_ENUM
                               ? static_cast<const type_def *>(
                                     lookup.enumeration)
                               : nullptr);
                if (!def)
                    return type_any();
                std::shared_ptr<function_def> method =
                    structtype_method(def, "iter");
                if (!method || !method->code || method->code->variadic ||
                    method->code->nparams != 1 || !method->code->ret_type)
                    return type_any();
                const TypeNode *result =
                    type_from_constraint(method->code->ret_type.get());
                if (!result)
                    return type_any();
                if (!iterable->args.empty() && !def->generic_params.empty() &&
                    iterable->args.size() == def->generic_params.size()) {
                    TypeBindings bindings;
                    for (std::size_t i = 0;
                         i < def->generic_params.size(); ++i)
                        bindings[def->generic_params[i]] = iterable->args[i];
                    result = instantiate_type(result, bindings);
                }
                return result->kind == TYPE_GENERATOR
                           ? iterable_element(result, false)
                           : type_any();
            }
            default:
                return type_any();
        }
    }

    static const char *arithmetic_method_name(int nodetype) {
        switch (nodetype) {
            case '+': return "op_add";
            case '-': return "op_sub";
            case '*': return "op_mul";
            case '/': return "op_div";
            case '%': return "op_mod";
            default: return NULL;
        }
    }

    static const char *comparison_method_name(int nodetype) {
        switch (nodetype) {
            case '1':
            case '2':
            case '5':
            case '6': return "op_cmp";
            case '3':
            case '4': return "op_eq";
            default: return NULL;
        }
    }

    bool has_user_operator_method(const TypeNode *type,
                                  const char *method_name) {
        type = unwrap_ref_type(type);
        structtype_lookup_result lookup;
        if (!lookup_type_node(type, lookup))
            return false;
        const type_def *def =
            lookup.structure
                ? static_cast<const type_def *>(lookup.structure)
                : (lookup.enumeration
                       ? static_cast<const type_def *>(lookup.enumeration)
                       : nullptr);
        if (!def)
            return false;
        std::shared_ptr<function_def> method =
            structtype_method(def, method_name);
        return method && method->code != NULL;
    }

    static bool operator_result_matches(const TypeNode *result,
                                        enum type_constraint_kind expected) {
        return result &&
               (result->kind == expected || result->kind == TYPE_ANY);
    }

    struct ast *make_operator_method_call(struct ast *lhs, struct ast *rhs,
                                          const char *method_name,
                                          int line, int column) {
        struct ast *member = newast('j', lhs, newstr(method_name));
        member->line = line;
        member->column = column;
        struct ast *args = newast('L', rhs, NULL);
        args->line = line;
        args->column = column;
        struct ast *call = newcall(member, args);
        call->line = line;
        call->column = column;
        return call;
    }

    /* Rewrite a binary operator expression into a method call in place.
     * Operator nodes are allocated with call-node storage, so the original
     * node identity (and every parent pointer) stays valid. */
    const TypeNode *rewrite_operator_call_in_place(struct ast *expr,
                                                   Env &env,
                                                   const char *method_name) {
        struct ast *member =
            newast('j', expr->l, newstr(method_name));
        member->line = expr->line;
        member->column = expr->column;
        struct ast *args = newast('L', expr->r, NULL);
        args->line = expr->line;
        args->column = expr->column;
        struct ufncall *call = (struct ufncall *)expr;
        call->callee = member;
        call->args = args;
        call->launch = 0;
        call->awaited = 0;
        call->wait_sugar = 0;
        call->raw_async = 0;
        call->nodetype = 'C';
        const TypeNode *result = type_any();
        if (!check_call(expr, type_any(), env, result))
            return type_any();
        return result;
    }

    const TypeNode *rewrite_unary_operator_call_in_place(
        struct ast *expr, Env &env, const char *method_name) {
        struct ast *member =
            newast('j', expr->l, newstr(method_name));
        member->line = expr->line;
        member->column = expr->column;
        struct ufncall *call = (struct ufncall *)expr;
        call->callee = member;
        call->args = NULL;
        call->launch = 0;
        call->awaited = 0;
        call->wait_sugar = 0;
        call->raw_async = 0;
        call->nodetype = 'C';
        const TypeNode *result = type_any();
        if (!check_call(expr, type_any(), env, result))
            return type_any();
        return result;
    }

    const TypeNode *rewrite_comparison_call(struct ast *expr, Env &env,
                                             const char *method_name) {
        const int op = expr->nodetype;
        if (op == '4') {
            const TypeNode *result =
                rewrite_operator_call_in_place(expr, env, method_name);
            if (!operator_result_matches(result, TYPE_BOOL)) {
                char message[256];
                std::snprintf(message, sizeof(message),
                              "%s must return bool, got %s", method_name,
                              type_display(result));
                report_error(expr->line, expr->column, message);
                return type_any();
            }
            return type_builtin(TYPE_BOOL);
        }

        const bool equality = op == '3';
        const enum type_constraint_kind expected =
            equality ? TYPE_BOOL : TYPE_INT;
        struct ast *call = make_operator_method_call(
            expr->l, expr->r, method_name, expr->line, expr->column);
        if (equality) {
            /* a != b becomes !(a.op_eq(b)). */
            expr->l = call;
            expr->r = NULL;
            expr->nodetype = '!';
        } else {
            /* a < b becomes a.op_cmp(b) < 0 (and likewise for <=, >, >=). */
            struct ast *zero = newint(0);
            zero->line = expr->line;
            zero->column = expr->column;
            expr->l = call;
            expr->r = zero;
        }
        const TypeNode *result = infer(call, env);
        if (!operator_result_matches(result, expected)) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "%s must return %s, got %s", method_name,
                          type_display(type_builtin(expected)),
                          type_display(result));
            report_error(expr->line, expr->column, message);
            return type_any();
        }
        return type_builtin(TYPE_BOOL);
    }

    void rewrite_iterable_call(struct forinloop *f) {
        struct ast *member = newast('j', f->iterable, newstr("iter"));
        member->line = f->line;
        member->column = f->column;
        struct ast *call = newcall(member, NULL);
        call->line = f->line;
        call->column = f->column;
        f->iterable = call;
    }

    bool user_iterable_element(const TypeNode *iterable,
                               const type_def *def,
                               const TypeNode **element,
                               bool *has_method) {
        *has_method = false;
        if (!def)
            return false;
        std::shared_ptr<function_def> method =
            structtype_method(def, "iter");
        if (!method || !method->code)
            return false;
        *has_method = true;
        const function_code *code = method->code.get();
        if (code->variadic || code->nparams != 1 || !code->ret_type)
            return false;
        const TypeNode *result =
            type_from_constraint(code->ret_type.get());
        if (!result)
            return false;
        if (iterable && iterable->kind == TYPE_NAMED &&
            !iterable->args.empty() && !def->generic_params.empty() &&
            iterable->args.size() == def->generic_params.size()) {
            TypeBindings bindings;
            for (std::size_t i = 0; i < def->generic_params.size(); ++i)
                bindings[def->generic_params[i]] = iterable->args[i];
            result = instantiate_type(result, bindings);
        }
        if (result->kind != TYPE_GENERATOR)
            return false;
        *element = iterable_element(result, false);
        return true;
    }

    static char *duplicate_text(const char *text) {
        const char *source = text ? text : "";
        std::size_t size = std::strlen(source) + 1;
        char *copy = (char *)std::malloc(size);
        if (!copy)
            return NULL;
        std::memcpy(copy, source, size);
        return copy;
    }

    void rewrite_pair_forin(struct forinloop *f) {
        static thread_local int pair_id = 0;
        char hidden[32];
        std::snprintf(hidden, sizeof(hidden), "#forpair%d", ++pair_id);

        struct ast *pattern = newpatterntuple(append_patternitem(
            newpatternname(duplicate_text(f->name)),
            newpatternname(duplicate_text(f->value_name))));
        struct ast *destructure = newdestructure(
            pattern, newref(duplicate_text(hidden)), false);
        destructure->line = f->line;
        destructure->column = f->column;
        f->body = newscope(newast('L', destructure, f->body));
        std::free(f->name);
        std::free(f->value_name);
        f->name = duplicate_text(hidden);
        f->value_name = NULL;
    }

    bool check_stmt(struct ast *stmt, Env &env);

    const TypeNode *infer(struct ast *expr, Env &env);
};

} // namespace detail
} // namespace typecheck
} // namespace ski

#endif
