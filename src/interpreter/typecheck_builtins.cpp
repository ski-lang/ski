#include "typecheck_builtins.h"

#include "ast.h"
#include "builtin_ids.h"
#include "builtin_registry.h"
#include "typecheck_types.h"

#include <cstdio>
#include <initializer_list>

namespace ski {
namespace typecheck {
namespace detail {

namespace {

const TypeNode *container_type(const TypeNode *type,
                               enum type_constraint_kind kind,
                               std::size_t arity) {
    if (type && type->kind == kind)
        return type;
    std::vector<const TypeNode *> args(arity, type_any());
    return type_container(kind, args);
}

const TypeNode *expected_element(const TypeNode *expected,
                                 enum type_constraint_kind kind,
                                 std::size_t index) {
    if (expected && expected->kind == kind &&
        index < expected->args.size())
        return expected->args[index];
    return type_any();
}

} // namespace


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

static bool check_thread_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    const TypeNode *&result = ctx.result;
    auto check_arg = [&](std::size_t i, const TypeNode *type, bool force) {
        return ctx.check_arg(i, type, force);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    const TypeNode *thread_type = ctx.thread_type;
    const TypeNode *thread_message_type = ctx.thread_message_type;
    const TypeNode *thread_pool_type = ctx.thread_pool_type;
    const TypeNode *dict_any = ctx.dict_any;
    const TypeNode *endpoint_pair = ctx.endpoint_pair;
    const TypeNode *endpoint_list = ctx.endpoint_list;
    if (path == "std.thread.Message.from") {
        if (!check_arity(1, 2) || !check_arg(1, dict_any, false))
            return true;
        result = thread_message_type;
        return true;
    }
    if (path == "std.thread.Channel") {
        if (!check_arity(1, 1) ||
            !check_arg(0, type_builtin(TYPE_INT), false))
            return true;
        result = endpoint_pair;
        return true;
    }
    if (path == "std.thread.Channel.unbounded") {
        if (!check_arity(0, 0))
            return true;
        result = endpoint_pair;
        return true;
    }
    if (path == "std.thread.pool") {
        if (!check_arity(2, 3) ||
            !check_arg(0, type_builtin(TYPE_INT), false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, dict_any, false))
            return true;
        result = thread_pool_type;
        return true;
    }
    if (path == "std.thread.spawn_script" ||
        path == "std.thread.spawn_source") {
        if (!check_arity(2, 3) ||
            !check_arg(0, type_builtin(TYPE_STRING), false) ||
            !check_arg(1, thread_message_type, false) ||
            !check_arg(2, dict_any, false))
            return true;
        result = thread_type;
        return true;
    }
    if (path == "std.thread.spawn_function") {
        if (!check_arity(2, 2) ||
            !check_arg(1, thread_message_type, false))
            return true;
        result = thread_type;
        return true;
    }
    if (path == "std.thread.spawn_entry") {
        if (!check_arity(2, 2) ||
            !check_arg(0, type_builtin(TYPE_BYTES), false) ||
            !check_arg(1, thread_message_type, false))
            return true;
        result = thread_type;
        return true;
    }
    if (path == "std.thread.select") {
        if (!check_arity(1, 2) || !check_arg(0, endpoint_list, false) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.thread.try_broadcast" ||
        path == "std.thread.broadcast") {
        if (!check_arity(2, 2) || !check_arg(0, endpoint_list, false) ||
            !check_arg(1, thread_message_type, false))
            return true;
        result = path == "std.thread.try_broadcast"
                     ? dict_any
                     : type_builtin(TYPE_NULL);
        return true;
    }
    if (path == "std.thread.debug_counts") {
        if (!check_arity(0, 0))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.thread.collect") {
        if (!check_arity(0, 0))
            return true;
        result = type_builtin(TYPE_NULL);
        return true;
    }
    return false;
}

static bool check_process_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    const TypeNode *&result = ctx.result;
    auto check_arg = [&](std::size_t i, const TypeNode *type, bool force) {
        return ctx.check_arg(i, type, force);
    };
    auto check_gradual_arg = [&](std::size_t i, const TypeNode *type) {
        return ctx.check_gradual_arg(i, type);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    const TypeNode *thread_message_type = ctx.thread_message_type;
    const TypeNode *process_type = ctx.process_type;
    const TypeNode *process_io_type = ctx.process_io_type;
    const TypeNode *dict_any = ctx.dict_any;
    const TypeNode *int_list = ctx.int_list;
    const TypeNode *process_target = ctx.process_target;
    const TypeNode *process_query_target = ctx.process_query_target;
    if (path == "std.process.command") {
        if (!check_arity(1, 2) ||
            !check_arg(0, type_builtin(TYPE_STRING), false) ||
            !check_arg(1, dict_any, false))
            return true;
        result = type_builtin(TYPE_STRING);
        return true;
    }
    if (path == "std.process.command_status") {
        if (!check_arity(1, 2) ||
            !check_arg(0, type_builtin(TYPE_STRING), false) ||
            !check_arg(1, dict_any, false))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }
    if (path == "std.process.run_command") {
        if (!check_arity(1, 2) ||
            !check_arg(0, type_builtin(TYPE_STRING), false) ||
            !check_arg(1, dict_any, false))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.process.spawn_command" ||
        path == "std.process.spawn_pipe") {
        if (!check_arity(1, 2) ||
            !check_arg(0, type_builtin(TYPE_STRING), false) ||
            !check_arg(1, dict_any, false))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.process.io") {
        if (!check_arity(1, 1) || !check_arg(0, dict_any, false))
            return true;
        result = process_io_type;
        return true;
    }
    if (path == "std.process.spawn_entry" ||
        path == "std.process.run_entry") {
        if (!check_arity(2, 3) ||
            !check_arg(0, type_builtin(TYPE_BYTES), false) ||
            !check_gradual_arg(1, thread_message_type) ||
            !check_arg(2, dict_any, false))
            return true;
        result = path == "std.process.spawn_entry" ? process_type : type_any();
        return true;
    }
    if (path == "std.process.spawn_function" ||
        path == "std.process.run_function") {
        if (!check_arity(2, 3) || !check_arg(1, thread_message_type, false) ||
            !check_arg(2, dict_any, false))
            return true;
        result = path == "std.process.spawn_function" ? process_type
                                                      : type_any();
        return true;
    }
    if (path == "std.process.result") {
        if (!check_arity(1, 2) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = type_any();
        return true;
    }
    if (path == "std.process.wait") {
        if (!check_arity(1, 3) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false) ||
            !check_arg(2, dict_any, false))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }
    if (path == "std.process.kill") {
        if (!check_arity(1, 2) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = type_builtin(TYPE_NULL);
        return true;
    }
    if (path == "std.process.close") {
        if (!check_arity(1, 1) ||
            !check_gradual_arg(0, process_target))
            return true;
        result = type_builtin(TYPE_NULL);
        return true;
    }
    if (path == "std.process.pid") {
        if (!check_arity(1, 1) ||
            !check_gradual_arg(0, process_target))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }
    if (path == "std.process.rss" || path == "std.process.tree_rss") {
        if (!check_arity(1, 1) ||
            !check_gradual_arg(0, process_query_target))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }
    if (path == "std.process.children") {
        if (!check_arity(1, 1) ||
            !check_gradual_arg(0, process_query_target))
            return true;
        result = int_list;
        return true;
    }
    return false;
}

static bool check_worker_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    const TypeNode *&result = ctx.result;
    auto check_arg = [&](std::size_t i, const TypeNode *type, bool force) {
        return ctx.check_arg(i, type, force);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    const TypeNode *worker_pool_type = ctx.worker_pool_type;
    const TypeNode *worker_job_type = ctx.worker_job_type;
    const TypeNode *dict_any = ctx.dict_any;
    const TypeNode *any_list = ctx.any_list;
    if (path == "std.worker.pool") {
        if (!check_arity(2, 3) ||
            !check_arg(0, type_builtin(TYPE_INT), false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, dict_any, false))
            return true;
        result = worker_pool_type;
        return true;
    }
    if (path == "std.worker.submit") {
        if (!check_arity(3, 3) ||
            !check_arg(0, worker_pool_type, false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, any_list, false))
            return true;
        result = worker_job_type;
        return true;
    }
    if (path == "std.worker.submit_bytes") {
        if (!check_arity(4, 4) ||
            !check_arg(0, worker_pool_type, false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, any_list, false) ||
            !check_arg(3, type_builtin(TYPE_BYTES), false))
            return true;
        result = worker_job_type;
        return true;
    }
    if (path == "std.worker.call" || path == "std.worker.map") {
        if (!check_arity(3, 4) ||
            !check_arg(0, worker_pool_type, false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, any_list, false) ||
            !check_arg(3, type_builtin(TYPE_INT), false))
            return true;
        result = path == "std.worker.map" ? any_list : type_any();
        return true;
    }
    if (path == "std.worker.call_bytes") {
        if (!check_arity(4, 5) ||
            !check_arg(0, worker_pool_type, false) ||
            !check_arg(1, type_builtin(TYPE_STRING), false) ||
            !check_arg(2, any_list, false) ||
            !check_arg(3, type_builtin(TYPE_BYTES), false) ||
            !check_arg(4, type_builtin(TYPE_INT), false))
            return true;
        result = type_any();
        return true;
    }
    if (path == "std.worker.wait") {
        if (!check_arity(1, 2) ||
            !check_arg(0, worker_job_type, false) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = type_any();
        return true;
    }
    if (path == "std.worker.shutdown") {
        if (!check_arity(1, 1) || !check_arg(0, worker_pool_type, false))
            return true;
        result = type_builtin(TYPE_NULL);
        return true;
    }
    if (path == "std.worker.stats") {
        if (!check_arity(1, 1) || !check_arg(0, worker_pool_type, false))
            return true;
        result = dict_any;
        return true;
    }
    return false;
}

static bool check_iter_builtins(BuiltinCheck &ctx) {
    const std::string &path = ctx.path;
    BuiltinContext &context = ctx.context;
    const std::vector<struct ast *> &args = ctx.args;
    Env &env = ctx.env;
    const TypeNode *&result = ctx.result;
    auto check_arg = [&](std::size_t i, const TypeNode *type, bool force) {
        return ctx.check_arg(i, type, force);
    };
    auto function_type = [](std::initializer_list<const TypeNode *> params,
                            const TypeNode *return_type) {
        return BuiltinCheck::function_type(params, return_type);
    };
    auto require_kind = [&](std::size_t i,
                            enum type_constraint_kind kind) {
        return ctx.require_kind(i, kind);
    };
    auto check_arity = [&](std::size_t min_args, std::size_t max_args) {
        return ctx.check_arity(min_args, max_args);
    };
    if (path == "std.iter.take" || path == "std.iter.drop") {
        if (!check_arity(2, 2) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        const TypeNode *element = context.infer_iterable_element(
            args[0], false, env);
        result = type_container(TYPE_GENERATOR, {element, type_any()});
        return true;
    }

    if (path == "std.iter.enumerate") {
        if (!check_arity(1, 1))
            return true;
        const TypeNode *element = context.infer_iterable_element(
            args[0], false, env);
        result = type_container(
            TYPE_GENERATOR,
            {type_container(TYPE_PAIR,
                            {type_builtin(TYPE_INT), element}),
             type_any()});
        return true;
    }

    if (path == "std.iter.collect") {
        if (!check_arity(1, 1))
            return true;
        const TypeNode *element =
            context.infer_iterable_element(args[0], false, env);
        result = type_container(TYPE_LIST, {element});
        return true;
    }

    if (path == "std.iter.for_each") {
        if (!check_arity(2, 2))
            return true;
        const TypeNode *callback = context.infer(args[1], env);
        if (!type_is_any(callback) && callback->kind != TYPE_FUNCTION &&
            callback->kind != TYPE_BUILTIN &&
            callback->kind != TYPE_CALLABLE &&
            callback->kind != TYPE_NAMED) {
            char message[256];
            std::snprintf(message, sizeof(message),
                          "std.iter.for_each expects a callable, got %s",
                          type_display(callback));
            context.report_error(args[1]->line, args[1]->column, message);
            return true;
        }
        result = type_builtin(TYPE_NULL);
        return true;
    }

    if (path == "std.iter.elements") {
        const TypeNode *element = type_any();
        if (!args.empty())
            element = context.infer_iterable_element(args[0], false, env);
        result = type_container(TYPE_GENERATOR, {element, type_any()});
        return true;
    }

    if (path == "std.iter.keys" || path == "std.iter.values" ||
        path == "std.iter.items") {
        if (!require_kind(0, TYPE_DICT))
            return true;
        const TypeNode *iterable =
            args.empty() ? type_any() : context.infer(args[0], env);
        const TypeNode *key = type_any();
        const TypeNode *value = type_any();
        if (iterable && iterable->kind == TYPE_DICT) {
            if (iterable->args.size() > 0)
                key = iterable->args[0];
            if (iterable->args.size() > 1)
                value = iterable->args[1];
        }
        const TypeNode *element =
            path == "std.iter.keys"
                ? key
                : (path == "std.iter.values"
                       ? value
                       : type_container(TYPE_PAIR, {key, value}));
        result = type_container(TYPE_GENERATOR, {element, type_any()});
        return true;
    }

    if (path == "std.iter.map" || path == "std.iter.filter") {
        if (!check_arity(2, 2))
            return true;
        bool is_map = path == "std.iter.map";
        const TypeNode *element = type_any();
        if (!args.empty())
            element = context.infer_iterable_element(args[0], false, env);
        const TypeNode *mapped = element;
        if (args.size() > 1) {
            struct ast *mapper = args[1];
            const TypeNode *expected = function_type(
                {element}, is_map ? type_any() : type_builtin(TYPE_BOOL));
            if (!context.check_expr(mapper, expected, env, false, false))
                return true;
            if (is_map) {
                if (mapper->nodetype == 'Z') {
                    mapped = context.infer_lambda_result(mapper, element,
                                                         env);
                } else {
                    const TypeNode *mapper_type =
                        context.infer(mapper, env);
                    if (type_is_function_signature(mapper_type)) {
                        mapped = type_function_result(mapper_type);
                    } else if (mapper->nodetype == 'N') {
                        const char *mapper_name =
                            ((struct symref *)mapper)->name;
                        mapped = context.named_function_result(
                            mapper_name ? mapper_name : "");
                    }
                }
            }
        }
        result = type_container(TYPE_GENERATOR, {mapped, type_any()});
        return true;
    }

    return false;
}

static bool check_container_builtins(BuiltinCheck &ctx) {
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
        /* map/zip input element types are independent from result types. */
        if (name == "map" || name == "zip")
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

static bool check_misc_builtins(BuiltinCheck &ctx) {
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

    if (path == "std.string.length" || path == "std.bytes.length") {
        if (!require_kind(
                0, path == "std.string.length" ? TYPE_STRING : TYPE_BYTES))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }

    return false;
}

bool check_builtin(BuiltinContext &context, const std::string &path,
               const std::vector<struct ast *> &args,
               const TypeNode *expected, Env &env,
               const TypeNode *&result) {
    BuiltinCheck ctx{context, path, args, expected, env, result};
    if (path.rfind("std.thread.", 0) == 0)
        return check_thread_builtins(ctx);
    if (path.rfind("std.process.", 0) == 0)
        return check_process_builtins(ctx);

    if (path.rfind("std.worker.", 0) == 0)
        return check_worker_builtins(ctx);
    if (path.rfind("std.iter.", 0) == 0)
        return check_iter_builtins(ctx);
    if (path.rfind("std.list.", 0) == 0 ||
        path.rfind("std.dict.", 0) == 0 ||
        path.rfind("std.set.", 0) == 0 ||
        path.rfind("std.deque.", 0) == 0 ||
        path.rfind("std.heap.", 0) == 0)
        return check_container_builtins(ctx);
    return check_misc_builtins(ctx);
}

} // namespace detail
} // namespace typecheck
} // namespace ski
