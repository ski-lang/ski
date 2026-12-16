#include "typecheck_builtins_context.h"

#include "builtin_registry.h"

#include <cstdio>
#include <string>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

bool check_tensor_builtins(BuiltinCheck &ctx) {
    const ski::builtins::builtin_spec *spec =
        ski::builtins::find_builtin_spec_path(ctx.path.c_str());
    const TypeNode *signature =
        spec ? builtin_function_type(spec->id) : nullptr;
    if (!signature || !type_is_function_signature(signature))
        return false;
    const int maximum = type_function_param_count(signature);
    const int optional = type_function_optional_params(signature);
    const int required = maximum - optional;
    if ((int)ctx.args.size() < required || (int)ctx.args.size() > maximum) {
        ctx.check_arity((std::size_t)required, (std::size_t)maximum);
        ctx.result = type_any();
        return true;
    }
    TypeBindings bindings;
    for (std::size_t i = 0; i < ctx.args.size(); ++i) {
        const TypeNode *param = type_function_param(signature, i);
        const TypeNode *actual = ctx.arg_type(i);
        if (bind_type(actual, param, bindings))
            continue;
        char message[256];
        std::snprintf(message, sizeof(message), "expected %s, got %s",
                      type_display(param), type_display(actual));
        ctx.context.report_error(ctx.args[i]->line, ctx.args[i]->column,
                                 message);
        ctx.result = type_any();
        return true;
    }
    ctx.result = instantiate_type(type_function_result(signature), bindings);
    return true;
}

bool check_misc_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    BuiltinContext &context = ctx.context;
    const std::vector<struct ast *> &args = ctx.args;
    Env &env = ctx.env;
    const TypeNode *&result = ctx.result;
    auto require_kind = [&](std::size_t i,
                            enum type_constraint_kind kind) {
        return ctx.require_kind(i, kind);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    const TypeNode *dict_any = ctx.dict_any;
    if (path == "std.sys.capabilities") {
        if (!check_arity(0, 0))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.entry.encode") {
        if (!check_arity(1, 1))
            return true;
        result = type_builtin(TYPE_BYTES);
        return true;
    }

    if (path == "std.io.write_all") {
        /* Only reject handles whose static type is known not to be a
         * stream; gradual `any` values stay compatible with existing code. */
        const TypeNode *stream = type_builtin(TYPE_STREAM);
        const TypeNode *actual =
            args.empty() ? type_any() : context.infer(args[0], env);
        if (!type_is_any(actual) &&
            match_type(actual, stream) == MatchResult::Mismatch) {
            char message[256];
            std::snprintf(message, sizeof(message), "expected %s, got %s",
                          type_display(stream), type_display(actual));
            context.report_error(args[0]->line, args[0]->column, message);
        }
        result = type_builtin(TYPE_INT);
        return true;
    }

    if (path == "std.generator.next" ||
        path == "std.generator.done" ||
        path == "std.generator.close") {
        const TypeNode *actual =
            args.empty() ? type_any() : context.infer(args[0], env);
        if (actual->kind == TYPE_GENERATOR) {
            const TypeNode *element = type_element(actual, 0);
            if (path == "std.generator.next") {
                if (args.size() > 1) {
                    const TypeNode *send = type_element(actual, 1);
                    if (!type_is_any(send) &&
                        !context.check_expr(args[1], send, env, false,
                                            true))
                        return true;
                }
                result = type_container(
                    TYPE_DICT, {type_builtin(TYPE_STRING), element});
            } else {
                result = type_builtin(TYPE_BOOL);
            }
        } else if (!type_is_any(actual) && actual->kind != TYPE_NULL) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "expected generator, got %s",
                          type_display(actual));
            context.report_error(args.empty() ? 0 : args[0]->line,
                                 args.empty() ? 0 : args[0]->column, message);
            result = type_any();
        } else {
            /* Keep unknown generator values gradual. */
            result = type_any();
        }
        return true;
    }

    if (path == "std.bytes.extend_in_place" || path == "std.bytes.extend") {
        if (!check_arity(2, 2))
            return true;
        if (!require_kind(0, TYPE_BYTES))
            return true;
        context.infer(args[1], env);
        result = type_builtin(TYPE_BYTES);
        return true;
    }

    if (path == "std.string.length" || path == "std.bytes.length") {
        if (!require_kind(
                0, path == "std.string.length" ? TYPE_STRING : TYPE_BYTES))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }

    return false;
}

} // namespace detail
} // namespace typecheck
} // namespace ski
