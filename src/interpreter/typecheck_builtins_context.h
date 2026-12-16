#ifndef SKI_TYPECHECK_BUILTINS_CONTEXT_H
#define SKI_TYPECHECK_BUILTINS_CONTEXT_H

#include "typecheck_builtins.h"

#include "ast.h"
#include "typecheck_types.h"

#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

struct BuiltinCheck {
    BuiltinContext &context;
    const std::string &path;
    const std::vector<struct ast *> &args;
    const TypeNode *expected;
    Env &env;
    const TypeNode *&result;

    const TypeNode *endpoint_type = type_builtin(TYPE_ENDPOINT);
    const TypeNode *thread_type = type_builtin(TYPE_THREAD);
    const TypeNode *thread_message_type = type_builtin(TYPE_THREAD_MESSAGE);
    const TypeNode *thread_pool_type = type_builtin(TYPE_THREAD_POOL);
    const TypeNode *worker_pool_type = type_builtin(TYPE_WORKER_POOL);
    const TypeNode *worker_job_type = type_builtin(TYPE_WORKER_JOB);
    const TypeNode *process_type = type_builtin(TYPE_PROCESS);
    const TypeNode *process_io_type = type_builtin(TYPE_PROCESS_IO);
    const TypeNode *process_handle_type = type_builtin(TYPE_PROCESS_HANDLE);
    const TypeNode *dict_any = type_container(
        TYPE_DICT, {type_builtin(TYPE_STRING), type_any()});
    const TypeNode *any_list = type_container(TYPE_LIST, {type_any()});
    const TypeNode *int_list = type_container(
        TYPE_LIST, {type_builtin(TYPE_INT)});
    const TypeNode *process_target = type_container(
        TYPE_UNION, {process_handle_type, dict_any});
    const TypeNode *process_query_target = type_container(
        TYPE_UNION, {process_target, type_builtin(TYPE_INT)});
    const TypeNode *endpoint_pair = type_container(
        TYPE_PAIR, {endpoint_type, endpoint_type});
    const TypeNode *endpoint_list = type_container(
        TYPE_LIST, {endpoint_type});

    BuiltinCheck(BuiltinContext &ctx, const std::string &check_path,
                 const std::vector<struct ast *> &call_args,
                 const TypeNode *expected_type, Env &environment,
                 const TypeNode *&out)
        : context(ctx), path(check_path), args(call_args),
          expected(expected_type),
          env(environment), result(out) {}

    const TypeNode *arg_type(std::size_t i) const {
        return i < args.size() ? context.infer(args[i], env) : type_any();
    }
    bool check_arg(std::size_t i, const TypeNode *type, bool force) const {
        return i >= args.size() ||
               context.check_expr(args[i], type, env, false, force);
    }
    bool check_gradual_arg(std::size_t i, const TypeNode *type) const {
        if (i >= args.size())
            return true;
        if (type_is_any(arg_type(i)))
            return true;
        return context.check_expr(args[i], type, env, false, false);
    }
    static const TypeNode *function_type(
        std::initializer_list<const TypeNode *> params,
        const TypeNode *return_type) {
        std::vector<const TypeNode *> types(params);
        types.push_back(return_type);
        return type_container(TYPE_CALLABLE, types);
    }
    bool require_kind(std::size_t i,
                      enum type_constraint_kind kind) const {
        if (i >= args.size())
            return true;
        const TypeNode *actual = context.infer(args[i], env);
        if (actual->kind == TYPE_ANY || actual->kind == kind)
            return true;
        const TypeNode *wanted = type_builtin(kind);
        char message[256];
        std::snprintf(message, sizeof(message), "expected %s, got %s",
                      type_display(wanted), type_display(actual));
        context.report_error(args[i]->line, args[i]->column, message);
        return false;
    }
    bool require_key_contract(const TypeNode *type, std::size_t arg,
                              const char *what) const {
        if (key_contract(type) != KeyContract::No)
            return true;
        std::string message = std::string(what) + " type " +
                              type_display(type) +
                              " is not hashable; remove mutable fields or "
                              "implement std.dict_key.DictHashable";
        struct ast *where = arg < args.size()
                                ? args[arg]
                                : (args.empty() ? nullptr : args.back());
        context.report_error(where ? where->line : 0,
                             where ? where->column : 0, message.c_str());
        return false;
    }
    static bool pair_parts(const TypeNode *element, const TypeNode *&key,
                           const TypeNode *&value) {
        if (!element || element->args.empty())
            return false;
        if (element->kind != TYPE_PAIR && element->kind != TYPE_LIST &&
            element->kind != TYPE_TUPLE)
            return false;
        key = element->args[0];
        value = element->args.size() > 1 ? element->args[1] : key;
        return true;
    }
    bool check_arity(std::size_t min_args, std::size_t max_args) const {
        if (args.size() >= min_args && args.size() <= max_args)
            return true;
        char message[160];
        if (min_args == max_args) {
            std::snprintf(message, sizeof(message),
                          "expected %zu argument(s), got %zu", min_args,
                          args.size());
        } else {
            std::snprintf(message, sizeof(message),
                          "expected %zu to %zu argument(s), got %zu",
                          min_args, max_args, args.size());
        }
        struct ast *where = args.empty() ? nullptr : args.back();
        context.report_error(where ? where->line : 0,
                             where ? where->column : 0, message);
        return false;
    }
};

inline const TypeNode *container_type(const TypeNode *type,
                               enum type_constraint_kind kind,
                               std::size_t arity) {
    if (type && type->kind == kind)
        return type;
    std::vector<const TypeNode *> args(arity, type_any());
    return type_container(kind, args);
}

inline const TypeNode *expected_element(const TypeNode *expected,
                                 enum type_constraint_kind kind,
                                 std::size_t index) {
    if (expected && expected->kind == kind &&
        index < expected->args.size())
        return expected->args[index];
    return type_any();
}

bool check_thread_builtins(BuiltinCheck &ctx);
bool check_process_builtins(BuiltinCheck &ctx);
bool check_worker_builtins(BuiltinCheck &ctx);
bool check_iter_builtins(BuiltinCheck &ctx);
bool check_container_builtins(BuiltinCheck &ctx);
bool check_tensor_builtins(BuiltinCheck &ctx);
bool check_misc_builtins(BuiltinCheck &ctx);

} // namespace detail
} // namespace typecheck
} // namespace ski

#endif
