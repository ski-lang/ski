#include "typecheck_builtins_context.h"

#include <cstdio>
#include <string>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {

bool check_thread_builtins(BuiltinCheck &ctx) {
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
    if (path == "std.thread.Shared" || path == "std.thread.Locked") {
        if (!check_arity(1, 1))
            return true;
        const TypeNode *inner = ctx.arg_type(0);
        const bool shared = path == "std.thread.Shared";
        result = type_container(shared ? TYPE_SHARED : TYPE_LOCKED,
                                {inner ? inner : type_any()});
        return true;
    }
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
        const bool script_first =
            !ctx.args.empty() &&
            ctx.arg_type(0)->kind == TYPE_STRING;
        if (script_first) {
            if (!check_arity(1, 2) ||
                !check_arg(0, type_builtin(TYPE_STRING), false) ||
                !check_arg(1, dict_any, false))
                return true;
        } else if (!check_arity(2, 3) ||
                   !check_arg(0, type_builtin(TYPE_INT), false) ||
                   !check_arg(1, type_builtin(TYPE_STRING), false) ||
                   !check_arg(2, dict_any, false)) {
            return true;
        }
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
    if (path == "std.gc.stats") {
        if (!check_arity(0, 0))
            return true;
        result = dict_any;
        return true;
    }
    if (path == "std.thread.debug_counts") {
        if (!check_arity(0, 0))
            return true;
        result = dict_any;
        return true;
    }
    return false;
}


bool check_process_builtins(BuiltinCheck &ctx) {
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
    if (path == "std.process.spawn_worker") {
        if (!check_arity(1, 2) ||
            !check_arg(0, type_builtin(TYPE_BYTES), false) ||
            !check_arg(1, dict_any, false))
            return true;
        result = process_type;
        return true;
    }
    if (path == "std.process.worker_call") {
        if (!check_arity(3, 4) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_BYTES), false) ||
            !check_gradual_arg(2, thread_message_type) ||
            !check_arg(3, type_builtin(TYPE_INT), false))
            return true;
        result = type_any();
        return true;
    }
    if (path == "std.process.worker_submit") {
        if (!check_arity(3, 3) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_BYTES), false) ||
            !check_gradual_arg(2, thread_message_type))
            return true;
        result = type_builtin(TYPE_INT);
        return true;
    }
    if (path == "std.process.worker_result") {
        if (!check_arity(2, 3) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false) ||
            !check_arg(2, type_builtin(TYPE_INT), false))
            return true;
        result = type_any();
        return true;
    }
    if (path == "std.process.worker_cancel") {
        if (!check_arity(2, 2) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = type_builtin(TYPE_BOOL);
        return true;
    }
    if (path == "std.process.worker_drain" ||
        path == "std.process.worker_ping" ||
        path == "std.process.worker_shutdown") {
        if (!check_arity(1, 2) ||
            !check_gradual_arg(0, process_target) ||
            !check_arg(1, type_builtin(TYPE_INT), false))
            return true;
        result = type_builtin(TYPE_BOOL);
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


bool check_worker_builtins(BuiltinCheck &ctx) {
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


bool check_iter_builtins(BuiltinCheck &ctx) {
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

} // namespace detail
} // namespace typecheck
} // namespace ski
