#include "typecheck_builtins_context.h"

#include <cstdio>
#include <string>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

bool check_container_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    BuiltinContext &context = ctx.context;
    const std::vector<struct ast *> &args = ctx.args;
    const TypeNode *expected = ctx.expected;
    Env &env = ctx.env;
    const TypeNode *&result = ctx.result;
    auto arg_type = [&](std::size_t i) { return ctx.arg_type(i); };
    auto check_arg = [&](std::size_t i, const TypeNode *type, bool force) {
        return ctx.check_arg(i, type, force);
    };
    auto function_type = [](std::initializer_list<const TypeNode *> params,
                            const TypeNode *return_type) {
        return BuiltinCheck::function_type(params, return_type);
    };
    auto pair_parts = [](const TypeNode *element, const TypeNode *&key,
                         const TypeNode *&value) {
        return BuiltinCheck::pair_parts(element, key, value);
    };
    auto require_kind = [&](std::size_t i,
                            enum type_constraint_kind kind) {
        return ctx.require_kind(i, kind);
    };
    auto require_key_contract = [&](const TypeNode *type, std::size_t arg,
                                    const char *what) {
        return ctx.require_key_contract(type, arg, what);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    const TypeNode *dict_any = ctx.dict_any;
    if (path == "std.heap.new") {
        if (!check_arity(1, 1))
            return true;
        const TypeNode *less = function_type(
            {type_any(), type_any()}, type_builtin(TYPE_BOOL));
        if (!type_is_any(arg_type(0)) && !check_arg(0, less, false))
            return true;
        result = expected && expected->kind == TYPE_HEAP
                     ? expected
                     : type_container(TYPE_HEAP, {type_any()});
        return true;
    }

    if (path == "std.set.new" || path == "std.deque.new") {
        enum type_constraint_kind kind =
            path == "std.set.new" ? TYPE_SET : TYPE_DEQUE;
        if (expected && expected->kind == kind) {
            result = expected;
        } else {
            result = type_container(kind, {type_any()});
        }
        return true;
    }

    if (path == "std.list.new") {
        if (args.size() > 1) {
            context.report_error(args[1]->line, args[1]->column,
                                 "std.list.new expects 0 or 1 arguments");
            result = type_any();
            return true;
        }
        const TypeNode *wanted = expected_element(expected, TYPE_LIST, 0);
        const TypeNode *element = type_any();
        if (args.size() == 1) {
            const TypeNode *source = context.infer(args[0], env);
            element = source && source->kind == TYPE_DICT
                          ? expected_element(source, TYPE_DICT, 0)
                          : context.infer_iterable_element(args[0], false,
                                                           env);
            if (!element)
                element = type_any();
            if (wanted->kind != TYPE_ANY) {
                if (!check_arg(0, type_container(TYPE_LIST, {wanted}), false))
                    return true;
                element = wanted;
            }
        }
        result = type_container(TYPE_LIST, {element});
        return true;
    }

    if (path == "std.dict.new") {
        if (args.size() > 1) {
            context.report_error(args[1]->line, args[1]->column,
                                 "std.dict.new expects 0 or 1 arguments");
            result = type_any();
            return true;
        }
        const TypeNode *wanted_key = expected_element(expected, TYPE_DICT, 0);
        const TypeNode *wanted_value =
            expected_element(expected, TYPE_DICT, 1);
        const TypeNode *key = type_any();
        const TypeNode *value = type_any();
        if (args.size() == 1) {
            const TypeNode *source = context.infer(args[0], env);
            if (source && source->kind == TYPE_DICT) {
                key = expected_element(source, TYPE_DICT, 0);
                value = expected_element(source, TYPE_DICT, 1);
            } else if (!pair_parts(context.infer_iterable_element(
                                       args[0], false, env),
                                   key, value)) {
                const TypeNode *element =
                    context.infer_iterable_element(args[0], false, env);
                char message[256];
                std::snprintf(message, sizeof(message),
                              "std.dict.new expects an iterable of pairs, "
                              "got %s",
                              type_display(element));
                context.report_error(args[0]->line, args[0]->column, message);
                result = type_any();
                return true;
            }
            if (wanted_key->kind != TYPE_ANY || wanted_value->kind != TYPE_ANY) {
                if (!check_arg(0, type_container(TYPE_DICT,
                                                 {wanted_key, wanted_value}),
                               false))
                    return true;
                key = wanted_key;
                value = wanted_value;
            }
        }
        if (!require_key_contract(key, 0, "std.dict.new key"))
            return true;
        result = type_container(TYPE_DICT, {key, value});
        return true;
    }

    if (path.starts_with("std.list.")) {
        std::string name = path.substr(9);
        if (!require_kind(0, TYPE_LIST))
            return true;
        const TypeNode *list_type = container_type(arg_type(0),
                                                   TYPE_LIST, 1);
        const TypeNode *input_element =
            list_type->args.empty() ? type_any() : list_type->args[0];
        const TypeNode *element =
            expected_element(expected, TYPE_LIST, 0);
        if (element->kind == TYPE_ANY)
            element = input_element;
        /* map/zip/chunk/window input element types are independent from
         * result element types (chunk/window return nested lists). */
        if (name == "map" || name == "zip" || name == "chunk" ||
            name == "window")
            element = input_element;
        const TypeNode *target_list =
            type_container(TYPE_LIST, {element});
        if (!check_arg(0, target_list, false))
            return true;

        if (name == "length") {
            result = type_builtin(TYPE_INT);
            return true;
        }
        if (name == "iter") {
            result = type_container(TYPE_GENERATOR,
                                    {input_element, type_any()});
            return true;
        }
        if (name == "append") {
            if (!check_arg(1, element, true))
                return true;
            result = target_list;
            return true;
        }
        if (name == "slice") {
            if (!check_arg(1, type_builtin(TYPE_INT), false) ||
                !check_arg(2, type_builtin(TYPE_INT), false))
                return true;
            result = target_list;
            return true;
        }
        if (name == "contains" || name == "index") {
            if (!check_arg(1, element, true))
                return true;
            result = type_builtin(name == "contains" ? TYPE_BOOL
                                                      : TYPE_INT);
            return true;
        }
        if (name == "reverse" || name == "sort" ||
            name == "sort_desc" || name == "top_k") {
            if (name == "top_k" && !check_arg(1, type_builtin(TYPE_INT),
                                              false))
                return true;
            result = target_list;
            return true;
        }
        if (name == "filter") {
            if (args.size() > 1 &&
                !context.check_expr(
                    args[1], function_type({element}, type_builtin(TYPE_BOOL)),
                    env, false, false))
                return true;
            result = target_list;
            return true;
        }
        if (name == "sort_by" || name == "unique" ||
            name == "unique_by") {
            if (args.size() > 1 &&
                !context.check_expr(args[1],
                                    function_type({element}, type_any()),
                                    env, false, false))
                return true;
            result = target_list;
            return true;
        }
        if (name == "is_sorted") {
            result = type_builtin(TYPE_BOOL);
            return true;
        }
        if (name == "map") {
            const TypeNode *mapped = type_any();
            if (args.size() > 1) {
                struct ast *mapper = args[1];
                if (mapper->nodetype == 'Z') {
                    const TypeNode *expected =
                        function_type({element}, type_any());
                    if (!context.check_expr(mapper, expected, env, false,
                                            false))
                        return true;
                    mapped = context.infer_lambda_result(mapper, element, env);
                } else {
                    const TypeNode *mapper_type =
                        context.infer(mapper, env);
                    if (type_is_function_signature(mapper_type)) {
                        const TypeNode *expected =
                            function_type({element}, type_any());
                        if (match_type(mapper_type, expected) ==
                            MatchResult::Mismatch) {
                            char message[512];
                            std::snprintf(
                                message, sizeof(message),
                                "expected %s, got %s",
                                type_display(expected),
                                type_display(mapper_type));
                            context.report_error(mapper->line,
                                                 mapper->column,
                                                 message);
                            return true;
                        }
                        mapped = type_function_result(mapper_type);
                    } else if (mapper->nodetype == 'N') {
                        const char *mapper_name =
                            ((struct symref *)mapper)->name;
                        mapped = context.named_function_result(
                            mapper_name ? mapper_name : "");
                    }
                }
            }
            result = type_container(TYPE_LIST, {mapped});
            return true;
        }
        if (name == "reduce") {
            if (args.size() > 2) {
                const TypeNode *accumulator =
                    context.infer(args[2], env);
                const TypeNode *expected =
                    function_type({accumulator, element}, accumulator);
                if (!context.check_expr(args[1], expected, env, false,
                                        false))
                    return true;
                result = accumulator;
            }
            return true;
        }
        if (name == "group_by") {
            const TypeNode *key = type_any();
            if (args.size() > 1) {
                struct ast *mapper = args[1];
                if (mapper->nodetype == 'Z') {
                    key = context.infer_lambda_result(mapper, element, env);
                } else {
                    const TypeNode *mapper_type =
                        context.infer(mapper, env);
                    if (type_is_function_signature(mapper_type))
                        key = type_function_result(mapper_type);
                }
            }
            if (!require_key_contract(key, args.size() > 1 ? 1 : 0,
                                      "dict key"))
                return true;
            result = type_container(TYPE_DICT, {key, target_list});
            return true;
        }
        if (name == "chunk" || name == "window") {
            if (!check_arg(1, type_builtin(TYPE_INT), false))
                return true;
            result = type_container(
                TYPE_LIST,
                {type_container(TYPE_LIST, {element})});
            return true;
        }
        if (name == "zip") {
            if (!require_kind(1, TYPE_LIST))
                return true;
            const TypeNode *second_list =
                container_type(arg_type(1), TYPE_LIST, 1);
            const TypeNode *second_element =
                second_list->args.empty() ? type_any()
                                          : second_list->args[0];
            if (!check_arg(
                    1, type_container(TYPE_LIST, {second_element}),
                    false))
                return true;
            result = type_container(
                TYPE_LIST,
                {type_container(TYPE_PAIR, {element, second_element})});
            return true;
        }
        if (name == "binary_search") {
            if (!check_arg(1, element, true))
                return true;
            result = type_container(
                TYPE_DICT, {type_builtin(TYPE_STRING), type_any()});
            return true;
        }
        result = type_any();
        return true;
    }

    if (path == "std.dict.index_by") {
        if (!require_kind(0, TYPE_LIST))
            return true;
        const TypeNode *list_type =
            container_type(arg_type(0), TYPE_LIST, 1);
        const TypeNode *element = type_element(list_type, 0);
        if (args.size() > 1 &&
            !context.check_expr(args[1], function_type({element}, type_any()),
                                env, false, false))
            return true;
        const TypeNode *key = type_any();
        if (args.size() > 1) {
            struct ast *mapper = args[1];
            if (mapper->nodetype == 'Z') {
                key = context.infer_lambda_result(mapper, element, env);
            } else {
                const TypeNode *mapper_type = context.infer(mapper, env);
                if (type_is_function_signature(mapper_type))
                    key = type_function_result(mapper_type);
                else if (mapper->nodetype == 'N') {
                    const char *mapper_name = ((struct symref *)mapper)->name;
                    key = context.named_function_result(
                        mapper_name ? mapper_name : "");
                }
            }
        }
        if (!require_key_contract(key, args.size() > 1 ? 1 : 0, "dict key"))
            return true;
        result = type_container(TYPE_DICT, {key, element});
        return true;
    }

    if (path.starts_with("std.dict.")) {
        std::string name = path.substr(9);
        if (!require_kind(0, TYPE_DICT))
            return true;
        const TypeNode *dict_type = container_type(arg_type(0),
                                                   TYPE_DICT, 2);
        const TypeNode *key = expected_element(expected, TYPE_DICT, 0);
        const TypeNode *value = expected_element(expected, TYPE_DICT, 1);
        if (key->kind == TYPE_ANY && dict_type->args.size() > 0)
            key = dict_type->args[0];
        if (value->kind == TYPE_ANY && dict_type->args.size() > 1)
            value = dict_type->args[1];
        const TypeNode *target_dict =
            type_container(TYPE_DICT, {key, value});
        if (!require_key_contract(key, 0, "dict key"))
            return true;
        if (!check_arg(0, target_dict, false))
            return true;

        if (name == "length") {
            result = type_builtin(TYPE_INT);
            return true;
        }
        if (name == "keys") {
            result = type_container(TYPE_LIST, {key});
            return true;
        }
        if (name == "values") {
            result = type_container(TYPE_LIST, {value});
            return true;
        }
        if (name == "items") {
            result = type_container(
                TYPE_LIST,
                {type_container(TYPE_PAIR, {key, value})});
            return true;
        }
        if (name == "iter" || name == "iter_items") {
            result = type_container(
                TYPE_GENERATOR,
                {type_container(TYPE_PAIR, {key, value}), type_any()});
            return true;
        }
        if (name == "iter_keys") {
            result = type_container(TYPE_GENERATOR,
                                    {key, type_any()});
            return true;
        }
        if (name == "iter_values") {
            result = type_container(TYPE_GENERATOR,
                                    {value, type_any()});
            return true;
        }
        if (name == "get") {
            if (!check_arg(1, key, true))
                return true;
            if (args.size() > 2) {
                if (!check_arg(2, value, true))
                    return true;
                result = value;
            } else {
                result = type_nullable(value);
            }
            return true;
        }
        if (name == "has") {
            if (!check_arg(1, key, true))
                return true;
            result = type_builtin(TYPE_BOOL);
            return true;
        }
        if (name == "delete") {
            if (!check_arg(1, key, true))
                return true;
            result = target_dict;
            return true;
        }
        if (name == "merge") {
            if (!require_kind(1, TYPE_DICT) ||
                !check_arg(1, target_dict, false))
                return true;
            result = target_dict;
            return true;
        }
        result = type_any();
        return true;
    }

    if (path.starts_with("std.set.")) {
        std::string name = path.substr(8);
        if (name == "from_list") {
            if (!require_kind(0, TYPE_LIST))
                return true;
            const TypeNode *element =
                expected_element(expected, TYPE_SET, 0);
            const TypeNode *list_type = container_type(arg_type(0),
                                                       TYPE_LIST, 1);
            if (element->kind == TYPE_ANY && list_type->args.size() > 0)
                element = list_type->args[0];
            if (!require_key_contract(element, 0, "set element"))
                return true;
            if (!check_arg(0,
                           type_container(TYPE_LIST, {element}), false))
                return true;
            result = type_container(TYPE_SET, {element});
            return true;
        }
        if (!require_kind(0, TYPE_SET))
            return true;
        const TypeNode *set_type = container_type(arg_type(0), TYPE_SET,
                                                  1);
        const TypeNode *element =
            expected_element(expected, TYPE_SET, 0);
        if (element->kind == TYPE_ANY && set_type->args.size() > 0)
            element = set_type->args[0];
        const TypeNode *target_set =
            type_container(TYPE_SET, {element});
        if (!require_key_contract(element, 0, "set element"))
            return true;
        if (!check_arg(0, target_set, false))
            return true;
        if (name == "add" || name == "remove") {
            if (!check_arg(1, element, true))
                return true;
            result = target_set;
            return true;
        }
        if (name == "has") {
            if (!check_arg(1, element, true))
                return true;
            result = type_builtin(TYPE_BOOL);
            return true;
        }
        if (name == "values") {
            result = type_container(TYPE_LIST, {element});
            return true;
        }
        if (name == "iter") {
            result = type_container(TYPE_GENERATOR,
                                    {element, type_any()});
            return true;
        }
        if (name == "size" || name == "length") {
            result = type_builtin(TYPE_INT);
            return true;
        }
        if (name == "union" || name == "intersect" ||
            name == "difference") {
            if (!require_kind(1, TYPE_SET) ||
                !check_arg(1, target_set, false))
                return true;
            result = target_set;
            return true;
        }
        if (name == "is_subset") {
            if (!require_kind(1, TYPE_SET) ||
                !check_arg(1, target_set, false))
                return true;
            result = type_builtin(TYPE_BOOL);
            return true;
        }
        result = type_any();
        return true;
    }

    if (path.starts_with("std.deque.")) {
        std::string name = path.substr(10);
        if (name == "from_list") {
            if (!require_kind(0, TYPE_LIST))
                return true;
            const TypeNode *element =
                expected_element(expected, TYPE_DEQUE, 0);
            const TypeNode *list_type = container_type(arg_type(0),
                                                       TYPE_LIST, 1);
            if (element->kind == TYPE_ANY && list_type->args.size() > 0)
                element = list_type->args[0];
            if (!check_arg(0,
                           type_container(TYPE_LIST, {element}), false))
                return true;
            result = type_container(TYPE_DEQUE, {element});
            return true;
        }
        if (!require_kind(0, TYPE_DEQUE))
            return true;
        const TypeNode *deque_type =
            container_type(arg_type(0), TYPE_DEQUE, 1);
        const TypeNode *element =
            expected_element(expected, TYPE_DEQUE, 0);
        if (element->kind == TYPE_ANY && deque_type->args.size() > 0)
            element = deque_type->args[0];
        const TypeNode *target_deque =
            type_container(TYPE_DEQUE, {element});
        if (!check_arg(0, target_deque, false))
            return true;
        if (name == "push_front" || name == "push_back") {
            if (!check_arg(1, element, true))
                return true;
            result = target_deque;
            return true;
        }
        if (name == "to_list") {
            result = type_container(TYPE_LIST, {element});
            return true;
        }
        if (name == "iter") {
            result = type_container(TYPE_GENERATOR,
                                    {element, type_any()});
            return true;
        }
        if (name == "size" || name == "length") {
            result = type_builtin(TYPE_INT);
            return true;
        }
        if (name == "peek_front" || name == "peek_back") {
            result = type_nullable(element);
            return true;
        }
        if (name == "pop_front" || name == "pop_back") {
            result = dict_any;
            return true;
        }
        result = type_any();
        return true;
    }

    if (path.starts_with("std.heap.")) {
        std::string name = path.substr(9);
        if (name == "from_list") {
            if (!require_kind(0, TYPE_LIST))
                return true;
            const TypeNode *element =
                expected_element(expected, TYPE_HEAP, 0);
            const TypeNode *list_type = container_type(arg_type(0),
                                                       TYPE_LIST, 1);
            if (element->kind == TYPE_ANY && list_type->args.size() > 0)
                element = list_type->args[0];
            if (!check_arg(0,
                           type_container(TYPE_LIST, {element}), false))
                return true;
            const TypeNode *less = function_type(
                {element, element}, type_builtin(TYPE_BOOL));
            if (!type_is_any(arg_type(1)) && !check_arg(1, less, false))
                return true;
            result = type_container(TYPE_HEAP, {element});
            return true;
        }
        if (!require_kind(0, TYPE_HEAP))
            return true;
        const TypeNode *heap_type = container_type(arg_type(0),
                                                   TYPE_HEAP, 1);
        const TypeNode *element =
            expected_element(expected, TYPE_HEAP, 0);
        if (element->kind == TYPE_ANY && heap_type->args.size() > 0)
            element = heap_type->args[0];
        const TypeNode *target_heap =
            type_container(TYPE_HEAP, {element});
        if (!check_arg(0, target_heap, false))
            return true;
        if (name == "push") {
            if (!check_arg(1, element, true))
                return true;
            result = target_heap;
            return true;
        }
        if (name == "to_list") {
            result = type_container(TYPE_LIST, {element});
            return true;
        }
        if (name == "iter") {
            result = type_container(TYPE_GENERATOR,
                                    {element, type_any()});
            return true;
        }
        if (name == "size" || name == "length") {
            result = type_builtin(TYPE_INT);
            return true;
        }
        if (name == "peek") {
            result = type_nullable(element);
            return true;
        }
        if (name == "pop") {
            result = dict_any;
            return true;
        }
        result = type_any();
        return true;
    }

    return false;
}

} // namespace detail
} // namespace typecheck
} // namespace ski
