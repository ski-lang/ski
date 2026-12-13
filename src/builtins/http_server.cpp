#include "http_server_internal.h"
#include "builtins_support.h"

#include "builtins_internal.h"
#include "fs_api.h"
#include "net_internal.h"
#include "path.h"
#include "path_option.h"
#include "platform.h"
#include "process_spawn.h"
#include "runtime_context.h"
#include "thread_channel.h"
#include "runtime_state.h"
#include "worker_pool.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

using ski::builtins_internal::free_args;

#if SKI_HAS_REUSE_PORT
static std::string make_reuse_port_bootstrap(
    const std::string &host, long long port,
    const std::string &script, const std::string &entry,
    long long max_requests, long long max_per_connection,
    long long idle_timeout_ms, long long max_connections,
    std::size_t max_header_bytes, std::size_t max_headers,
    std::size_t max_body_bytes, long long h2_max_concurrent_streams,
    const std::string &protocol, bool stream_request_body,
    const std::string &shared_path,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    bool unsupported_501, const std::string &unsupported_message);
#endif


using ski::builtins_internal::dict_get;

/* Public server options use std.server enums; internals keep the lower-case
 * names used by the scheduling logic and generated worker sources. */
static bool read_server_model(value_t *value, std::string &out,
                              const char *who) {
    out = "fiber";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "Model", variant)) {
        yyerror("%s model must be std.server.Model", who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Fiber") {
        out = "fiber";
        return true;
    }
    if (name == "Threads") {
        out = "threads";
        return true;
    }
    if (name == "Processes") {
        out = "processes";
        return true;
    }
    yyerror("%s model must be std.server.Model", who);
    return false;
}

static bool read_server_strategy(value_t *value, std::string &out,
                                 const char *who) {
    out = "auto";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "Strategy", variant)) {
        yyerror("%s strategy must be std.server.Strategy", who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Auto") {
        out = "auto";
        return true;
    }
    if (name == "Dispatch") {
        out = "dispatch";
        return true;
    }
    if (name == "ReusePort") {
        out = "reuse_port";
        return true;
    }
    yyerror("%s strategy must be std.server.Strategy", who);
    return false;
}

static bool read_server_unsupported_policy(value_t *value, std::string &out,
                                           const char *who) {
    out = "error";
    if (!value || value->type == T_null)
        return true;
    int variant = -1;
    if (!builtin_enum_arg(value, "std.server", "UnsupportedPolicy",
                          variant)) {
        yyerror("%s on_unsupported must be std.server.UnsupportedPolicy",
                who);
        return false;
    }
    const std::string name = builtin_enum_variant_name(value);
    if (name == "Error") {
        out = "error";
        return true;
    }
    if (name == "Warn") {
        out = "warn";
        return true;
    }
    if (name == "Status501") {
        out = "501";
        return true;
    }
    yyerror("%s on_unsupported must be std.server.UnsupportedPolicy", who);
    return false;
}

static value_t *server_model_enum(const std::string &model) {
    const char *variant = "Fiber";
    if (model == "threads")
        variant = "Threads";
    else if (model == "processes")
        variant = "Processes";
    return builtin_enum_value("std.server", "Model", variant);
}

static value_t *server_strategy_enum(const std::string &strategy) {
    const char *variant = "Auto";
    if (strategy == "dispatch")
        variant = "Dispatch";
    else if (strategy == "reuse_port")
        variant = "ReusePort";
    return builtin_enum_value("std.server", "Strategy", variant);
}

static value_t *http_protocol_enum(const std::string &protocol) {
    const char *variant = "Auto";
    if (protocol == "http1")
        variant = "Http1";
    else if (protocol == "http2")
        variant = "Http2";
    return builtin_enum_value("std.http", "Protocol", variant);
}

using ski::builtins_internal::dict_set;

void process_server_signal_children(process_server_state *server,
                                    int signal) {
    for (value_t *process : server->children) {
        std::vector<value_t *> args;
        args.push_back(process);
        args.push_back(newintval(signal));
        value_t *result =
            call_process_spawn_builtin(B_process_kill, args);
        freeval(args[1]);
        freeval(result);
    }
}

void process_server_notify_drain(process_server_state *server) {
    if (!server)
        return;
    if (server->shared)
        server->shared->stopping.store(true);
    /* Workers are separate processes, so they do not receive the parent's
     * SIGTERM.  Forward it so each worker starts its own drain deadline. */
    process_server_signal_children(server, SIGTERM);
}

bool process_server_stop_children(process_server_state *server, bool wait,
                                  long long timeout_ms = 0) {
    if (server->children.empty())
        return true;

    if (!wait) {
        std::vector<value_t *> children;
        children.swap(server->children);
        for (value_t *process : children) {
            value_t *signal_arg = newintval(http_server_force_kill_signal());
            value_t *killed = call_process_spawn_builtin(
                B_process_kill, {process, signal_arg});
            freeval(signal_arg);
            if (killed)
                freeval(killed);
            value_t *closed = call_process_spawn_builtin(
                B_process_close, {process});
            if (closed)
                freeval(closed);
            freeval(process);
        }
        return true;
    }

    bool drain_signaled = false;
    auto poll_children = [server]() -> bool {
        for (value_t *process : server->children) {
            long long status = 0;
            if (!process_try_wait(process, status))
                return false;
        }
        return true;
    };
    auto force_kill_and_reap = [&]() {
        process_server_signal_children(server, http_server_force_kill_signal());
        const auto grace_deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(1000);
        while (!poll_children() &&
               std::chrono::steady_clock::now() < grace_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };

    long long wait_ms = timeout_ms;
    if (drain_requested() && wait_ms == 0) {
        const long long remaining = drain_remaining_ms();
        wait_ms = remaining < 0 ? 0 : remaining;
    }

    if (wait_ms > 0) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(wait_ms);
        for (;;) {
            if (poll_children())
                break;
            if (drain_requested() && !drain_signaled) {
                drain_signaled = true;
                process_server_notify_drain(server);
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                if (drain_requested()) {
                    /* Production shutdown: never leave workers behind. */
                    force_kill_and_reap();
                    break;
                }
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } else {
        /* No deadline yet.  Keep polling so a SIGTERM that arrives while
         * join() is blocked can still trigger the drain. */
        for (;;) {
            if (poll_children())
                break;
            if (drain_requested()) {
                if (!drain_signaled) {
                    drain_signaled = true;
                    process_server_notify_drain(server);
                }
                if (drain_remaining_ms() == 0) {
                    force_kill_and_reap();
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    std::vector<value_t *> children;
    children.swap(server->children);
    for (value_t *process : children) {
        value_t *timeout_arg = newintval(1000);
        value_t *status = call_process_spawn_builtin(
            B_process_wait, {process, timeout_arg});
        freeval(timeout_arg);
        if (status)
            freeval(status);
        value_t *closed = call_process_spawn_builtin(
            B_process_close, {process});
        if (closed)
            freeval(closed);
        freeval(process);
    }
    return true;
}

void process_server_close_pool(process_server_state *server) {
    if (!server->pool || server->pool_shutdown)
        return;
    server->pool_shutdown = true;
    value_t *result = call_worker_builtin(
        B_worker_shutdown, {server->pool});
    if (result)
        freeval(result);
    freeval(server->pool);
    server->pool = nullptr;
}

void process_server_force(process_server_state *server) {
    if (server->http && server->http->force_stop)
        server->http->force_stop->store(true);
    if (server->strategy == "reuse_port") {
        process_server_stop_children(server, false);
        return;
    }
    http_server_close_tracked_connections(server->http);
    if (server->pool && !server->pool_shutdown)
        worker_pool_force_shutdown(server->pool);
}

bool process_server_shutdown(process_server_state *server,
                             long long timeout_ms, long long &served) {
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        if (server->joined) {
            served = server->shared ? server->shared->served.load() : 0;
            return true;
        }
    }
    timeout_ms = drain_effective_timeout(timeout_ms);
    if (server->shared)
        server->shared->stopping.store(true);
    if (drain_requested() && !server->children.empty())
        process_server_notify_drain(server);
    if (server->server_task) {
        bool stopped = http_server_await_timeout(server->server_task, timeout_ms);
        if (!stopped) {
            process_server_force(server);
            stopped = http_server_await_timeout(server->server_task,
                                         http_server_shutdown_force_grace_ms());
        }
        if (!stopped)
            return false;
        server->server_task = nullptr;
    } else {
        bool stopped = process_server_stop_children(server, true,
                                                    timeout_ms);
        if (!stopped)
            process_server_stop_children(server, false);
    }
    process_server_close_pool(server);
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        server->joined = true;
    }
    served = server->shared ? server->shared->served.load() : 0;
    return true;
}

process_server_state::~process_server_state() {
    if (shared)
        shared->stopping.store(true);
    process_server_stop_children(this, false);
    process_server_close_pool(this);
}

bool process_server_join(process_server_state *server, long long timeout_ms,
                         long long &served) {
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        if (server->joined) {
            served = server->shared ? server->shared->served.load() : 0;
            return true;
        }
    }
    if (drain_requested())
        return process_server_shutdown(server, timeout_ms, served);
    if (server->server_task) {
        if (!http_server_await_timeout(server->server_task, timeout_ms))
            return false;
        server->server_task = nullptr;
    }
    if (!process_server_stop_children(server, true, timeout_ms))
        return false;
    process_server_close_pool(server);
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        server->joined = true;
    }
    served = server->shared ? server->shared->served.load() : 0;
    return true;
}

value_t *process_server_build_stats(process_server_state *server) {
    value_t *stats = nullptr;
    long long workers = server->workers;
    bool joined = false;
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        joined = server->joined;
    }
    if (server->pool) {
        stats = call_worker_builtin(B_worker_stats, {server->pool});
        if (!stats)
            return nullptr;
        long long available = 0;
        value_t *available_value = dict_get(stats, "available");
        if (available_value && available_value->type == T_int)
            available = ((int_value_t *)available_value)->value;
        dict_set(stats, "size", newintval(workers));
        dict_set(stats, "workers", newintval(workers));
        dict_set(stats, "ready", newintval(available));
        dict_set(stats, "alive", newintval(available));
        dict_set(stats, "dead",
                 newintval(workers > available ? workers - available : 0));
        dict_set(stats, "restart_limit", newintval(0));
        dict_set(stats, "submitted", newintval(0));
        dict_set(stats, "completed",
                 newintval(server->shared ? server->shared->served.load()
                                          : 0));
        dict_set(stats, "failed", newintval(0));
        dict_set(stats, "active", newintval(0));
        dict_set(stats, "queued", newintval(0));
    } else {
        stats = (value_t *)newdictval();
        long long alive = joined ? 0 : workers;
        dict_set(stats, "size", newintval(workers));
        dict_set(stats, "workers", newintval(workers));
        dict_set(stats, "ready", newintval(workers));
        dict_set(stats, "alive", newintval(alive));
        dict_set(stats, "dead", newintval(joined ? workers : 0));
        dict_set(stats, "restarts", newintval(0));
        dict_set(stats, "restart_limit", newintval(0));
        dict_set(stats, "submitted",
                 newintval(server->shared ? server->shared->claimed.load()
                                          : 0));
        dict_set(stats, "completed",
                 newintval(server->shared ? server->shared->served.load()
                                          : 0));
        dict_set(stats, "failed", newintval(0));
        dict_set(stats, "active", newintval(0));
        dict_set(stats, "queued", newintval(0));
    }
    dict_set(stats, "served",
             newintval(server->shared ? server->shared->served.load() : 0));
    dict_set(stats, "stopping",
             newboolval(server->shared ? server->shared->stopping.load()
                                       : false));
    dict_set(stats, "connections",
             newintval(server->shared
                           ? server->shared->active_connections.load()
                           : 0));
    dict_set(stats, "strategy",
             server_strategy_enum(server->strategy));
    dict_set(stats, "max_requests", newintval(server->max_requests));
    return stats;
}

std::string process_server_describe(const void *) {
    return "<process_server>";
}

value_t *process_server_get_field(value_t *self, void *data,
                                  const char *name) {
    process_server_state *raw = static_cast<process_server_state *>(data);
    if (!raw || !name) {
        yyerror("std.http.ProcessServer has no such field");
        return nullptr;
    }
    std::shared_ptr<process_server_state> server = raw->shared_from_this();
    auto method = [server, self](
        std::function<value_t *(const std::vector<value_t *> &)> call) {
        value_t *fn = newnativeval(std::move(call), server);
        native_add_child(fn, self);
        return fn;
    };

    if (std::strcmp(name, "stop") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("ProcessServer.stop expects no arguments");
                    return (value_t *)nullptr;
                }
                if (server->shared)
                    server->shared->stopping.store(true);
                return newnull();
            });
    }
    if (std::strcmp(name, "join") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("ProcessServer.join expects 0 or 1 argument");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("ProcessServer.join timeout must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                long long served = 0;
                if (!process_server_join(server.get(), timeout_ms,
                                         served)) {
                    yyerror("std.http.ProcessServer.join timed out");
                    return (value_t *)nullptr;
                }
                return newintval(served);
            });
    }
    if (std::strcmp(name, "shutdown") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("ProcessServer.shutdown expects 0 or 1 "
                            "argument");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("ProcessServer.shutdown timeout must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                long long served = 0;
                if (!process_server_shutdown(server.get(), timeout_ms,
                                             served)) {
                    yyerror("std.http.ProcessServer.shutdown timed out");
                    return (value_t *)nullptr;
                }
                return newintval(served);
            });
    }
    if (std::strcmp(name, "stats") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("ProcessServer.stats expects no arguments");
                    return (value_t *)nullptr;
                }
                return process_server_build_stats(server.get());
            });
    }
    if (std::strcmp(name, "strategy") == 0)
        return server_strategy_enum(server->strategy);
    if (std::strcmp(name, "served") == 0)
        return newintval(server->shared ? server->shared->served.load() : 0);
    if (std::strcmp(name, "capabilities") == 0) {
        bool http2 = false;
#ifdef SKI_ENABLE_HTTP2
        http2 = server->strategy == "reuse_port";
#endif
        bool stream_body = server->strategy == "reuse_port";
        return http_server_capabilities_value(http_server_make_capabilities(
            server->strategy, server->tls, http2, stream_body));
    }
    yyerror("std.http.ProcessServer has no field %s", name);
    return nullptr;
}

void process_server_for_each_child(
    const void *data,
    const std::function<void(const struct value_t *child)> &visit) {
    const process_server_state *server =
        static_cast<const process_server_state *>(data);
    if (!server)
        return;
    if (server->pool)
        visit(server->pool);
    for (value_t *process : server->children) {
        if (process)
            visit(process);
    }
}

/* Compatibility entry point for callers that only hold the payload. */
value_t *process_server_get_field_plain(void *data, const char *name) {
    return process_server_get_field(nullptr, data, name);
}

const native_type kProcessServerType = {
    "process_server",
    process_server_describe,
    nullptr,
    process_server_get_field_plain,
    nullptr,
    process_server_for_each_child,
    process_server_get_field,
};

value_t *new_process_server_value(
    const std::shared_ptr<process_server_state> &server) {
    return newuserdataval(&kProcessServerType, server);
}

std::string thread_server_describe(const void *) {
    return "<thread_server>";
}

bool thread_server_wait(thread_server_state *server, long long timeout_ms) {
#if SKI_HAS_REUSE_PORT
    if (server->reuse)
        return server->reuse->wait_server(timeout_ms);
#endif
    if (!server->server_task)
        return true;
    return http_server_await_timeout(server->server_task, timeout_ms);
}

void thread_server_finish(thread_server_state *server) {
#if SKI_HAS_REUSE_PORT
    if (server->reuse) {
        server->reuse->join_server();
        return;
    }
#endif
    server->server_task = nullptr;
    thread_pool_link_join(server->pool);
}

void thread_server_force(thread_server_state *server) {
    if (server->http && server->http->force_stop)
        server->http->force_stop->store(true);
#if SKI_HAS_REUSE_PORT
    if (server->reuse)
        return;
#endif
    http_server_close_tracked_connections(server->http);
}

bool thread_server_shutdown(thread_server_state *server, long long timeout_ms,
                            long long &served) {
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        if (server->joined) {
            served = server->http && server->http->shared
                         ? server->http->shared->served.load()
                         : 0;
            return true;
        }
    }
    if (server->http && server->http->shared)
        server->http->shared->stopping.store(true);
    timeout_ms = drain_effective_timeout(timeout_ms);
    if (!thread_server_wait(server, timeout_ms)) {
        thread_server_force(server);
        if (!thread_server_wait(server, http_server_shutdown_force_grace_ms()))
            return false;
    }
    {
        std::lock_guard<std::mutex> lock(server->mutex);
        server->joined = true;
    }
    thread_server_finish(server);
    served = server->http && server->http->shared
                 ? server->http->shared->served.load()
                 : 0;
    return true;
}

value_t *thread_server_get_field(value_t *self, void *data,
                                 const char *name) {
    thread_server_state *raw = static_cast<thread_server_state *>(data);
    if (!raw || !name) {
        yyerror("std.http.ThreadServer has no such field");
        return nullptr;
    }
    std::shared_ptr<thread_server_state> server = raw->shared_from_this();
    auto method = [server, self](
        std::function<value_t *(const std::vector<value_t *> &)> call) {
        value_t *fn = newnativeval(std::move(call), server);
        native_add_child(fn, self);
        return fn;
    };

    if (std::strcmp(name, "stop") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("ThreadServer.stop expects no arguments");
                    return (value_t *)nullptr;
                }
                std::lock_guard<std::mutex> lock(server->mutex);
                if (server->http && server->http->shared)
                    server->http->shared->stopping.store(true);
                return newnull();
            });
    }
    if (std::strcmp(name, "join") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("ThreadServer.join expects 0 or 1 argument");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("ThreadServer.join timeout must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                bool should_join = false;
                {
                    std::lock_guard<std::mutex> lock(server->mutex);
                    should_join = !server->joined;
                }
                if (should_join) {
                    if (!thread_server_wait(server.get(), timeout_ms)) {
                        yyerror("std.http.ThreadServer.join timed out");
                        return (value_t *)nullptr;
                    }
                    {
                        std::lock_guard<std::mutex> lock(server->mutex);
                        server->joined = true;
                    }
                    thread_server_finish(server.get());
                }
                long long served =
                    server->http && server->http->shared
                        ? server->http->shared->served.load()
                        : 0;
                return newintval(served);
            });
    }
    if (std::strcmp(name, "shutdown") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("ThreadServer.shutdown expects 0 or 1 argument");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("ThreadServer.shutdown timeout must be a "
                                "non-negative integer");
                        return (value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                long long served = 0;
                if (!thread_server_shutdown(server.get(), timeout_ms,
                                            served)) {
                    yyerror("std.http.ThreadServer.shutdown timed out");
                    return (value_t *)nullptr;
                }
                return newintval(served);
            });
    }
    if (std::strcmp(name, "stats") == 0) {
        return method(
            [server](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("ThreadServer.stats expects no arguments");
                    return (value_t *)nullptr;
                }
                value_t *stats = nullptr;
#if SKI_HAS_REUSE_PORT
                if (server->reuse) {
                    std::shared_ptr<http_shared_state> shared =
                        server->reuse->shared_state();
                    long long workers =
                        (long long)server->reuse->workers();
                    long long alive = server->reuse->alive_workers();
                    stats = (value_t *)newdictval();
                    dict_set(stats, "size", newintval(workers));
                    dict_set(stats, "workers", newintval(workers));
                    dict_set(stats, "ready", newintval(alive));
                    dict_set(stats, "alive", newintval(alive));
                    dict_set(stats, "dead",
                             newintval(workers > alive ? workers - alive : 0));
                    dict_set(stats, "restarts", newintval(0));
                    dict_set(stats, "restart_limit", newintval(0));
                    dict_set(stats, "submitted",
                             newintval(shared
                                           ? shared->claimed.load()
                                           : 0));
                    dict_set(stats, "completed",
                             newintval(
                                 server->reuse->completed_requests()));
                    dict_set(stats, "failed",
                             newintval(server->reuse->failed_requests()));
                    dict_set(stats, "active",
                             newintval(server->reuse->active_requests()));
                    dict_set(stats, "queued", newintval(0));
                    dict_set(stats, "served",
                             newintval(shared
                                           ? shared->served.load()
                                           : 0));
                    dict_set(stats, "stopping",
                             newboolval(shared
                                            ? shared->stopping.load()
                                            : false));
                    dict_set(stats, "connections",
                             newintval(shared
                                           ? shared->active_connections.load()
                                           : 0));
                    dict_set(stats, "strategy",
                             server_strategy_enum(server->strategy));
                    dict_set(stats, "max_requests",
                             newintval(
                                 (long long)server->reuse->max_requests()));
                    return stats;
                }
#endif
                stats = thread_pool_link_stats(server->pool);
                if (!stats)
                    return (value_t *)nullptr;
                dict_set(stats, "served",
                         newintval(server->http && server->http->shared
                                       ? server->http->shared->served.load()
                                       : 0));
                dict_set(stats, "stopping",
                         newboolval(server->http && server->http->shared
                                        ? server->http->shared->stopping.load()
                                        : false));
                dict_set(stats, "connections",
                         newintval(server->http && server->http->shared
                                       ? server->http->shared
                                             ->active_connections.load()
                                       : 0));
                dict_set(stats, "strategy",
                         server_strategy_enum(server->strategy));
                dict_set(stats, "max_requests",
                         newintval(server->http
                                       ? server->http->max_requests
                                       : 0));
                return stats;
            });
    }
    if (std::strcmp(name, "strategy") == 0)
        return server_strategy_enum(server->strategy);
    if (std::strcmp(name, "served") == 0)
        return newintval(server->http && server->http->shared
                             ? server->http->shared->served.load()
                             : 0);
    if (std::strcmp(name, "capabilities") == 0) {
        bool http2 =
            server->http && server->http->http2_enabled;
        bool stream_body =
            server->strategy == "reuse_port" && server->http &&
            server->http->stream_request_body;
        return http_server_capabilities_value(http_server_make_capabilities(
            server->strategy, server->tls, http2, stream_body));
    }

    yyerror("std.http.ThreadServer has no field %s", name);
    return nullptr;
}

void thread_server_for_each_child(
    const void *data,
    const std::function<void(const struct value_t *child)> &visit) {
    const thread_server_state *server =
        static_cast<const thread_server_state *>(data);
    if (server && server->on_request_body)
        visit(server->on_request_body);
}

/* Compatibility entry point for callers that only hold the payload. */
value_t *thread_server_get_field_plain(void *data, const char *name) {
    return thread_server_get_field(nullptr, data, name);
}

const native_type kThreadServerType = {
    "thread_server",
    thread_server_describe,
    nullptr,
    thread_server_get_field_plain,
    nullptr,
    thread_server_for_each_child,
    thread_server_get_field,
};

value_t *new_thread_server_value(
    const std::shared_ptr<thread_server_state> &server) {
    return newuserdataval(&kThreadServerType, server);
}

std::shared_ptr<http_shared_state> map_shared_state_file(
    const std::string &path, bool create, std::string &error) {
#if defined(_WIN32)
    (void)path;
    (void)create;
    error = "shared state is not supported on this platform";
    return nullptr;
#else
    int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        error = "cannot open shared state: " +
                std::string(std::strerror(errno));
        return nullptr;
    }
    if (::ftruncate(fd, (off_t)sizeof(http_shared_state)) != 0) {
        int saved = errno;
        ::close(fd);
        error = "cannot size shared state: " +
                std::string(std::strerror(saved));
        return nullptr;
    }
    void *memory = ::mmap(nullptr, sizeof(http_shared_state),
                          PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int saved = errno;
    ::close(fd);
    if (memory == MAP_FAILED) {
        error = "cannot map shared state: " +
                std::string(std::strerror(saved));
        return nullptr;
    }
    auto *state = reinterpret_cast<http_shared_state *>(memory);
    if (create)
        new (state) http_shared_state();
    return std::shared_ptr<http_shared_state>(
        state, [](http_shared_state *value) {
            ::munmap(value, sizeof(http_shared_state));
        });
#endif
}

value_t *thread_dispatch(
    const std::shared_ptr<thread_server_state> &server,
    const std::vector<value_t *> &args) {
    if (args.size() != 1 || !args[0] || args[0]->type != T_dict)
        return http_server_thread_response(400, "invalid HTTP request");
    if (server->unsupported_501)
        return http_server_thread_response(501,
                                      server->unsupported_message);
    value_t *request = args[0];
    std::string unsupported;
    if (http_server_request_unsupported_feature(request, unsupported, false))
        return http_server_thread_response(501, unsupported);
    if (dict_get(request, "body_reader"))
        return http_server_thread_response(
            501, "stream_request_body is not supported");

    value_t *socket = dict_get(request, "socket");
    value_t *payload = (value_t *)newdictval();
    const char *fields[] = {
        "method", "path", "target", "query", "cookies", "header_values",
        "request_id", "client_ip", "forwarded_for", "forwarded_proto",
        "trace_id", "span_id", "parent_span_id", "trace_flags",
        "traceparent", "headers", "body", "http_major", "http_minor",
        "keep_alive"};
    for (const char *field : fields) {
        value_t *field_value = dict_get(request, field);
        if (field_value)
            dict_set(payload, field, dupval(field_value));
    }
    if (socket) {
        value_t *peer = http_server_net_call(B_net_tcp_peer_addr, {dupval(socket)});
        if (peer && peer->type == T_dict) {
            value_t *address = dict_get(peer, "address");
            value_t *port = dict_get(peer, "port");
            if (address)
                dict_set(payload, "remote_addr", dupval(address));
            if (port)
                dict_set(payload, "remote_port", dupval(port));
        }
        freeval(peer);
    }

    std::shared_ptr<thread_future_link> future;
    std::string error;
    if (!thread_pool_link_submit(server->pool, payload,
                                 server->worker_timeout_ms, future,
                                 error)) {
        freeval(payload);
        int status = 502;
        if (error.find("thread.pool_failed") != std::string::npos)
            status = 503;
        else if (error.find("thread.timeout") != std::string::npos)
            status = 504;
        return http_server_thread_response(status, error);
    }
    freeval(payload);

    value_t *envelope = nullptr;
    thread_future_status wait_status = thread_future_link_wait(
        future, server->worker_timeout_ms, envelope, error);
    if (wait_status == thread_future_status::pending) {
        thread_future_link_cancel(future);
        freeval(envelope);
        return http_server_thread_response(504, "worker timed out");
    }
    if (wait_status == thread_future_status::canceled ||
        wait_status == thread_future_status::closed) {
        freeval(envelope);
        return http_server_thread_response(
            503, error.empty() ? "worker unavailable" : error);
    }

    bool ok = false;
    value_t *ok_value = envelope ? dict_get(envelope, "ok") : nullptr;
    if (ok_value && ok_value->type == T_bool)
        ok = ((bool_value_t *)ok_value)->value;
    if (!ok) {
        std::string kind;
        std::string message = "worker failed";
        value_t *err = envelope ? dict_get(envelope, "error") : nullptr;
        if (err) {
            kind = error_kind_of(err);
            message = error_message_of(err);
        }
        freeval(envelope);
        int status = 502;
        if (kind.find("pool_failed") != std::string::npos)
            status = 503;
        else if (kind.find("timeout") != std::string::npos)
            status = 504;
        else if (message.find("does not support generator") !=
                 std::string::npos)
            status = 501;
        return http_server_thread_response(status, message);
    }

    value_t *value = dict_get(envelope, "value");
    if (!value || value->type != T_dict) {
        freeval(envelope);
        return http_server_thread_response(
            502, "worker returned an invalid response");
    }
    long long status_code = 200;
    value_t *status_value = dict_get(value, "status");
    if (status_value && status_value->type == T_int)
        status_code = ((int_value_t *)status_value)->value;
    if (status_code < 100 || status_code > 999)
        status_code = 502;
    value_t *headers = dict_get(value, "headers");
    value_t *body = dict_get(value, "body");
    value_t *response = (value_t *)newdictval();
    dict_set(response, "status", newintval(status_code));
    dict_set(response, "headers",
             headers && headers->type == T_dict
                 ? dupval(headers)
                 : (value_t *)newdictval());
    dict_set(response, "body",
             body ? dupval(body) : newbytesval(""));
    freeval(envelope);
    return response;
}

value_t *http_serve_threads(const std::vector<value_t *> &args) {
    if (args.size() < 3 || args.size() > 4 ||
        args[0]->type != T_dict || args[1]->type != T_int ||
        ((int_value_t *)args[1])->value <= 0 ||
        args[2]->type != T_string) {
        yyerror("std.server expects server, workers, script "
                "and optional options");
        return NULL;
    }
    value_t *socket = dict_get(args[0], "socket");
    long long workers = ((int_value_t *)args[1])->value;
    std::string script = ((string_value_t *)args[2])->value;

    value_t *options = nullptr;
    if (args.size() == 4) {
        if (args[3]->type != T_dict) {
            yyerror("std.server options must be a dict");
            return NULL;
        }
        options = args[3];
    }
    auto option = [&options, &args](const char *key) -> value_t * {
        value_t *value = options ? dict_get(options, key) : nullptr;
        if (!value)
            value = dict_get(args[0], key);
        return value;
    };
    auto read_non_negative = [&option](const char *key,
                                       long long &out) -> bool {
        value_t *value = option(key);
        if (!value)
            return true;
        if (value->type != T_int ||
            ((int_value_t *)value)->value < 0) {
            yyerror("std.server %s must be a non-negative "
                    "integer", key);
            return false;
        }
        out = ((int_value_t *)value)->value;
        return true;
    };

    std::string entry = "handle";
    value_t *entry_value = options ? dict_get(options, "entry") : nullptr;
    if (entry_value) {
        if (entry_value->type != T_string) {
            yyerror("std.server entry must be a string");
            return NULL;
        }
        entry = ((string_value_t *)entry_value)->value;
    }
    long long queue_capacity = 1024;
    value_t *queue = options ? dict_get(options, "queue") : nullptr;
    if (queue) {
        if (queue->type == T_int && ((int_value_t *)queue)->value > 0)
            queue_capacity = ((int_value_t *)queue)->value;
        else if (queue->type == T_string &&
                 std::strcmp(((string_value_t *)queue)->value,
                             "unbounded") == 0)
            queue_capacity = -1;
        else {
            yyerror("std.server queue must be positive or "
                    "\"unbounded\"");
            return NULL;
        }
    }
    long long restart_limit = 0;
    if (!read_non_negative("restart_limit", restart_limit))
        return NULL;
    bool worker_vm = false;
    value_t *worker_vm_value =
        options ? dict_get(options, "worker_vm") : nullptr;
    if (worker_vm_value) {
        if (worker_vm_value->type != T_bool) {
            yyerror("std.server worker_vm must be a bool");
            return NULL;
        }
        worker_vm = ((bool_value_t *)worker_vm_value)->value;
    }

    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    long long max_connections = 0;
    long long worker_timeout_ms = 30000;
    long long h2_max_concurrent_streams = 16;
    if (!read_non_negative("max_requests", max_requests) ||
        !read_non_negative("max_per_connection", max_per_connection) ||
        !read_non_negative("idle_timeout_ms", idle_timeout_ms) ||
        !read_non_negative("max_connections", max_connections) ||
        !read_non_negative("worker_timeout_ms", worker_timeout_ms) ||
        !read_non_negative("h2_max_concurrent_streams",
                           h2_max_concurrent_streams))
        return NULL;

    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    if (!http_server_positive_size_option(args[0], "max_header_bytes",
                              max_header_bytes) ||
        !http_server_positive_size_option(args[0], "max_headers", max_headers) ||
        !http_server_positive_size_option(args[0], "max_body_bytes", max_body_bytes))
        return NULL;
    if (options &&
        (!http_server_positive_size_option(options, "max_header_bytes",
                               max_header_bytes) ||
         !http_server_positive_size_option(options, "max_headers", max_headers) ||
         !http_server_positive_size_option(options, "max_body_bytes",
                               max_body_bytes)))
        return NULL;

    bool stream_request_body = false;
    value_t *stream_body_value = option("stream_request_body");
    if (stream_body_value && stream_body_value->type != T_null) {
        if (stream_body_value->type != T_bool) {
            yyerror("std.server stream_request_body must be "
                    "a bool");
            return NULL;
        }
        stream_request_body =
            ((bool_value_t *)stream_body_value)->value;
    }

    value_t *on_request_body = dict_get(args[0], "on_request_body");
    if (on_request_body && on_request_body->type == T_null)
        on_request_body = nullptr;
    if (on_request_body && !http_server_callable_value(on_request_body)) {
        yyerror("std.server on_request_body must be a "
                "function");
        return NULL;
    }

    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    if (!ski_path::option_server_tls_paths(args[0],
                                             "std.server",
                                             cert_file, key_file,
                                             client_ca_file))
        return NULL;
    std::string client_auth_error;
    if (!ski_tls_server_options::option_client_auth(
            args[0], client_auth, client_auth_error, "std.server")) {
        yyerror("%s", client_auth_error.c_str());
        return NULL;
    }
    std::vector<ski_tls_server_options::sni_cert> sni_certs;
    if (!http_server_parse_tls_certs(args[0], "std.server", sni_certs))
        return NULL;

    std::string strategy = "auto";
    value_t *strategy_value = option("strategy");
    if (!read_server_strategy(strategy_value, strategy, "std.server"))
        return NULL;
    if (strategy == "auto") {
#if SKI_HAS_REUSE_PORT
        strategy = "reuse_port";
#else
        strategy = "dispatch";
#endif
    }
    if (strategy != "dispatch" && strategy != "reuse_port") {
        yyerror("std.server strategy must be "
                "\"auto\", \"dispatch\" or \"reuse_port\"");
        return NULL;
    }
#if !SKI_HAS_REUSE_PORT
    if (strategy == "reuse_port") {
        yyerror("std.server: reuse_port is not supported "
                "on this platform");
        return NULL;
    }
#endif
    if (strategy == "reuse_port" && on_request_body) {
        yyerror("std.server: on_request_body is not "
                "supported by reuse_port");
        return NULL;
    }
    if (stream_request_body && strategy != "reuse_port") {
        yyerror("std.server: stream_request_body requires "
                "reuse_port");
        return NULL;
    }

    std::string on_unsupported = "error";
    value_t *on_unsupported_value = option("on_unsupported");
    if (!read_server_unsupported_policy(on_unsupported_value,
                                        on_unsupported, "std.server"))
        return NULL;

    std::vector<std::string> required;
    value_t *require_value = option("require");
    if (require_value && require_value->type != T_null) {
        if (require_value->type == T_string) {
            required.push_back(
                ((string_value_t *)require_value)->value);
        } else if (require_value->type == T_list) {
            for (value_t *item :
                 ((list_value_t *)require_value)->payload->items) {
                if (!item || item->type != T_string) {
                    yyerror("std.server require entries "
                            "must be strings");
                    return NULL;
                }
                required.push_back(
                    ((string_value_t *)item)->value);
            }
        } else {
            yyerror("std.server require must be a string "
                    "or list of strings");
            return NULL;
        }
    }

    std::string protocol = http_server_read_protocol_option(options, args[0], "auto");
    if (protocol.empty())
        return NULL;
    if (protocol == "http2" && strategy != "reuse_port") {
        yyerror("std.server: protocol http2 requires strategy "
                "reuse_port");
        return NULL;
    }
    bool http2_capable = false;
#ifdef SKI_ENABLE_HTTP2
    http2_capable = strategy == "reuse_port" && protocol != "http1";
#else
    if (protocol == "http2") {
        yyerror("std.server: HTTP/2 is not available in this build");
        return NULL;
    }
#endif
    http_capabilities caps = http_server_make_capabilities(
        strategy, !cert_file.empty(), http2_capable,
        strategy == "reuse_port" ? stream_request_body : false);
    std::string missing;
    for (const std::string &name : required) {
        if (http_server_capability_enabled(caps, name))
            continue;
        if (!missing.empty())
            missing += ", ";
        missing += name;
    }
    bool unsupported_501 = false;
    std::string unsupported_message;
    if (!missing.empty()) {
        if (on_unsupported == "error") {
            const std::string message =
                "std.server: missing capabilities: " + missing;
            eval_raise(newerrorval("http.unsupported", message.c_str()));
            return NULL;
        }
        if (on_unsupported == "warn") {
            std::fprintf(stderr,
                         "std.server: missing capabilities: "
                         "%s\n", missing.c_str());
            std::fflush(stderr);
        } else {
            unsupported_501 = true;
            unsupported_message =
                "unsupported capabilities: " + missing;
        }
    }

    std::shared_ptr<http_server_state> state =
        std::make_shared<http_server_state>();
    state->max_requests = max_requests;
    state->max_per_connection = max_per_connection;
    state->idle_timeout_ms = idle_timeout_ms;
    state->max_connections = max_connections;
    state->stream_request_body =
        strategy == "reuse_port" ? stream_request_body : false;
    state->max_header_bytes = max_header_bytes;
    state->max_headers = max_headers;
    state->max_body_bytes = max_body_bytes;
    state->h2_max_concurrent_streams = h2_max_concurrent_streams;
    state->unsupported_501 = unsupported_501;
    state->unsupported_message = unsupported_message;
    state->protocol = protocol;
    state->http2_enabled = http2_capable;
    value_t *shared_path_value =
        options ? dict_get(options, "shared_state_path") : nullptr;
    if (shared_path_value) {
        std::string shared_path;
        if (!ski_path::option_output_path(options, "shared_state_path",
                                            "std.server",
                                            shared_path))
            return NULL;
        std::string shared_error;
        state->shared = http_server_map_shared_state_file(shared_path, false,
                                              shared_error);
        if (!state->shared) {
            yyerror("std.server: %s", shared_error.c_str());
            return NULL;
        }
    } else {
        state->shared = std::make_shared<http_shared_state>();
    }
    if (options) {
        value_t *unsupported = dict_get(options, "unsupported_501");
        if (unsupported) {
            if (unsupported->type != T_bool) {
                yyerror("std.server unsupported_501 must be "
                        "a bool");
                return NULL;
            }
            state->unsupported_501 =
                ((bool_value_t *)unsupported)->value;
        }
        value_t *unsupported_text =
            dict_get(options, "unsupported_message");
        if (unsupported_text) {
            if (unsupported_text->type != T_string) {
                yyerror("std.server unsupported_message "
                        "must be a string");
                return NULL;
            }
            state->unsupported_message =
                ((string_value_t *)unsupported_text)->value;
        }
    }

    std::shared_ptr<thread_server_state> server =
        std::make_shared<thread_server_state>();
    server->http = state;
    server->script = script;
    server->strategy = strategy;
    server->worker_timeout_ms = worker_timeout_ms;
    server->tls = !cert_file.empty();
    server->unsupported_501 = state->unsupported_501;
    server->unsupported_message = state->unsupported_message;
    if (args[0]->type == T_dict) {
        dict_set(args[0], "platform",
                 newstrval(http_server_platform_name().c_str()));
        dict_set(args[0], "capabilities", http_server_capabilities_value(caps));
    }

    std::string error;
#if SKI_HAS_REUSE_PORT
    if (strategy == "reuse_port") {
        value_t *host_value = dict_get(args[0], "host");
        value_t *port_value = dict_get(args[0], "port");
        if (!host_value || host_value->type != T_string ||
            !port_value || port_value->type != T_int) {
            yyerror("std.server: reuse_port requires an "
                    "explicit host and port");
            return NULL;
        }
        std::string host = ((string_value_t *)host_value)->value;
        long long port = ((int_value_t *)port_value)->value;
        if (socket)
            http_server_net_call(B_net_close, {dupval(socket)});
        server->reuse = http_server_create_reuse_port_server(
            host, (int)port, script, entry, (std::size_t)workers,
            worker_vm, cert_file, key_file, client_ca_file, client_auth,
            sni_certs, state, error);
        if (!server->reuse) {
            yyerror("std.server: %s", error.c_str());
            return NULL;
        }
        return new_thread_server_value(server);
    }
#endif

    if (!socket) {
        yyerror("std.server expects a std.http server for "
                "dispatch");
        return NULL;
    }
    std::shared_ptr<thread_pool_link> pool = thread_pool_link_create(
        (std::size_t)workers, script, entry, queue_capacity, restart_limit,
        worker_vm, error);
    if (!pool) {
        yyerror("std.server: %s", error.c_str());
        return NULL;
    }
    server->pool = pool;
    if (on_request_body)
        server->on_request_body = dupval(on_request_body);
    state->on_request_body = server->on_request_body;

    value_t *handler = newnativeval(
        [server](const std::vector<value_t *> &call_args) {
            return thread_dispatch(server, call_args);
        },
        server);

    task_ptr task =
        http_server_start_http_server(socket, handler, state, cert_file, key_file,
                          client_ca_file, client_auth, {}, sni_certs);
    freeval(handler);
    if (!task) {
        thread_pool_link_close(pool);
        thread_pool_link_join(pool);
        yyerror("std.server could not start the server");
        return NULL;
    }
    server->server_task = task;
    return new_thread_server_value(server);
}

struct worker_bootstrap_file {
    std::string path;
    ~worker_bootstrap_file() {
        if (!path.empty()) {
            std::error_code ignored;
            std::filesystem::remove(ski::path_from_utf8(path), ignored);
        }
    }
};

struct process_serve_config {
    long long workers = 0;
    std::string user_script;
    std::string strategy;
    std::string entry;
    std::string protocol;
    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    long long worker_timeout_ms = 30000;
    long long max_connections = 0;
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    long long h2_max_concurrent_streams = 16;
    bool stream_request_body = false;
    bool unsupported_501 = false;
    std::string unsupported_message;
    bool reuse_mode = false;
    bool process_tls = false;
    bool http2_capable = false;
};

static value_t *serve_processes_reuse_port(
    const std::vector<value_t *> &args,
    const process_serve_config &cfg) {
    const long long workers = cfg.workers;
    const std::string &user_script = cfg.user_script;
    const std::string &strategy = cfg.strategy;
    const std::string &entry = cfg.entry;
    const std::string &protocol = cfg.protocol;
    const long long max_requests = cfg.max_requests;
    const long long max_per_connection = cfg.max_per_connection;
    const long long idle_timeout_ms = cfg.idle_timeout_ms;
    const long long worker_timeout_ms = cfg.worker_timeout_ms;
    (void)worker_timeout_ms;
    const long long max_connections = cfg.max_connections;
    const std::size_t max_header_bytes = cfg.max_header_bytes;
    const std::size_t max_headers = cfg.max_headers;
    const std::size_t max_body_bytes = cfg.max_body_bytes;
    const long long h2_max_concurrent_streams =
        cfg.h2_max_concurrent_streams;
    const bool stream_request_body = cfg.stream_request_body;
    const bool unsupported_501 = cfg.unsupported_501;
    const std::string &unsupported_message = cfg.unsupported_message;
    value_t *host_value = dict_get(args[0], "host");
    value_t *port_value = dict_get(args[0], "port");
    std::string host = "127.0.0.1";
    if (host_value && host_value->type == T_string)
        host = ((string_value_t *)host_value)->value;
    long long port = 0;
    if (port_value && port_value->type == T_int)
        port = ((int_value_t *)port_value)->value;
    value_t *listener = dict_get(args[0], "socket");
    if (port <= 0 && listener) {
        value_t *addr =
            http_server_net_call(B_net_local_addr, {dupval(listener)});
        if (addr && addr->type == T_dict) {
            value_t *p = dict_get(addr, "port");
            if (p && p->type == T_int)
                port = ((int_value_t *)p)->value;
        }
        freeval(addr);
    }
    if (port <= 0) {
        std::vector<value_t *> listen_args{
            newstrval(host.c_str()), newintval(0), newintval(0)};
        value_t *temp = http_server_net_call(B_net_tcp_listen, listen_args);
        if (temp) {
            value_t *addr =
                http_server_net_call(B_net_local_addr, {dupval(temp)});
            if (addr && addr->type == T_dict) {
                value_t *p = dict_get(addr, "port");
                if (p && p->type == T_int)
                    port = ((int_value_t *)p)->value;
            }
            freeval(addr);
            http_server_net_call(B_net_close, {dupval(temp)});
            freeval(temp);
        }
    }
    if (port <= 0) {
        yyerror("std.server: cannot determine "
                "reuse_port port");
        return NULL;
    }
    if (listener)
        http_server_net_call(B_net_close, {dupval(listener)});

    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    if (!ski_path::option_server_tls_paths(
            args[0], "std.server", cert_file, key_file,
            client_ca_file)) {
        http_server_net_call(B_net_close, {dupval(listener)});
        return NULL;
    }
    value_t *client_auth_value = dict_get(args[0], "client_auth");
    if (client_auth_value &&
        !ski_tls_server_options::client_auth_string(client_auth_value,
                                                      client_auth)) {
        http_server_net_call(B_net_close, {dupval(listener)});
        yyerror("std.server: invalid client_auth");
        return NULL;
    }
    if (!client_auth_value)
        client_auth.clear();
    std::vector<ski_tls_server_options::sni_cert> sni_certs;
    if (!http_server_parse_tls_certs(args[0], "std.server",
                         sni_certs))
        return NULL;

    std::string temp_dir;
    if (!platform_get_env("TMPDIR", temp_dir) &&
        !platform_get_env("TEMP", temp_dir))
        temp_dir = ".";
    static std::atomic<unsigned long long> sequence{0};
    unsigned long long stamp =
        (unsigned long long)std::chrono::steady_clock::now()
            .time_since_epoch()
            .count();
    unsigned long long serial = sequence.fetch_add(1);
    std::string base = "ski-http-proc-" +
                       std::to_string(stamp) + "-" +
                       std::to_string(serial);
    std::string shared_path = temp_dir + "/" + base + ".shm";
    std::string bootstrap_path = temp_dir + "/" + base + ".ski";
    std::string shared_error;
    std::shared_ptr<http_shared_state> shared =
        http_server_map_shared_state_file(shared_path, true, shared_error);
    if (!shared) {
        yyerror("std.server: %s", shared_error.c_str());
        return NULL;
    }
    struct file_cleanup {
        std::string shared;
        std::string bootstrap;
        ~file_cleanup() {
            std::error_code ignored;
            if (!shared.empty())
                std::filesystem::remove(ski::path_from_utf8(shared),
                                        ignored);
            if (!bootstrap.empty())
                std::filesystem::remove(ski::path_from_utf8(bootstrap),
                                        ignored);
        }
    } cleanup_files{shared_path, bootstrap_path};

    std::string source = make_reuse_port_bootstrap(
        host, port, user_script, entry, max_requests,
        max_per_connection, idle_timeout_ms, max_connections,
        max_header_bytes, max_headers, max_body_bytes,
        h2_max_concurrent_streams, protocol, stream_request_body,
        shared_path, cert_file, key_file, client_ca_file, client_auth,
        sni_certs,
        unsupported_501, unsupported_message);
    std::string write_error;
    if (!platform_write_file(bootstrap_path, source, false,
                             write_error)) {
        yyerror("std.server: cannot write reuse_port "
                "bootstrap: %s", write_error.c_str());
        return NULL;
    }

    std::string executable = platform_executable_path();
    if (executable.empty()) {
        yyerror("std.server: cannot locate interpreter");
        return NULL;
    }
    std::vector<value_t *> children;
    auto stop_children = [&children]() {
        std::vector<value_t *> doomed;
        doomed.swap(children);
        for (value_t *process : doomed) {
            value_t *killed =
                call_process_spawn_builtin(B_process_kill, {process});
            if (killed)
                freeval(killed);
            value_t *closed =
                call_process_spawn_builtin(B_process_close, {process});
            if (closed)
                freeval(closed);
            freeval(process);
        }
    };
    for (long long i = 0; i < workers; ++i) {
        value_t *file = newstrval(executable.c_str());
        value_t *spawn_options = (value_t *)newdictval();
        value_t *args_list = (value_t *)newlistval();
        ((list_value_t *)args_list)->payload->items.push_back(
            newstrval(bootstrap_path.c_str()));
        dict_set(spawn_options, "args", args_list);
        std::vector<value_t *> spawn_args{file, spawn_options};
        value_t *process = call_process_spawn_builtin(
            B_process_spawn_command, spawn_args);
        freeval(file);
        freeval(spawn_options);
        if (!process) {
            stop_children();
            yyerror("std.server: cannot start worker "
                    "process");
            return NULL;
        }
        children.push_back(process);
        value_t *stdout_stream = dict_get(process, "stdout");
        value_t *line =
            http_server_io_call(B_io_read_line,
                                {dupval(stdout_stream)});
        if (!line) {
            stop_children();
            yyerror("std.server: worker did not report "
                    "ready");
            return NULL;
        }
        std::string text;
        if (line->type == T_bytes)
            text = ((bytes_value_t *)line)->value;
        else if (line->type == T_string)
            text = ((string_value_t *)line)->value;
        freeval(line);
        if (text.find("ready") == std::string::npos) {
            stop_children();
            yyerror("std.server: worker failed: %s",
                    text.c_str());
            return NULL;
        }
    }
    std::shared_ptr<process_server_state> server =
        std::make_shared<process_server_state>();
    server->strategy = strategy;
    server->tls = !cert_file.empty();
    server->unsupported_501 = unsupported_501;
    server->unsupported_message = unsupported_message;
    server->shared = shared;
    server->workers = workers;
    server->max_requests = max_requests;
    server->script = user_script;
    server->entry = entry;
    server->children = std::move(children);
    children.clear();
    return new_process_server_value(server);
}

static value_t *serve_processes_dispatch(
    const std::vector<value_t *> &args,
    const process_serve_config &cfg) {
    const long long workers = cfg.workers;
    const std::string &user_script = cfg.user_script;
    const std::string &strategy = cfg.strategy;
    const std::string &entry = cfg.entry;
    const std::string &protocol = cfg.protocol;
    const long long max_requests = cfg.max_requests;
    const long long max_per_connection = cfg.max_per_connection;
    const long long idle_timeout_ms = cfg.idle_timeout_ms;
    const long long worker_timeout_ms = cfg.worker_timeout_ms;
    const long long max_connections = cfg.max_connections;
    const std::size_t max_header_bytes = cfg.max_header_bytes;
    const std::size_t max_headers = cfg.max_headers;
    const std::size_t max_body_bytes = cfg.max_body_bytes;
    (void)cfg.h2_max_concurrent_streams;
    (void)cfg.stream_request_body;
    const bool unsupported_501 = cfg.unsupported_501;
    const std::string &unsupported_message = cfg.unsupported_message;
    std::string bootstrap_source =
        http_server_make_worker_bootstrap(user_script, entry);
    worker_bootstrap_file bootstrap;
    std::string bootstrap_error;
    if (!http_server_write_worker_bootstrap(bootstrap_source, bootstrap.path,
                                bootstrap_error)) {
        yyerror("std.server: cannot write worker bootstrap: "
                "%s", bootstrap_error.c_str());
        return NULL;
    }

    value_t *worker_count = dupval(args[1]);
    value_t *script = newstrval(bootstrap.path.c_str());
    value_t *pool_options = (value_t *)newdictval();
    value_t *pool_protocol =
        builtin_enum_value("std.ipc", "Protocol", "Hybrid");
    if (!pool_protocol) {
        yyerror("std.ipc.Protocol is not registered");
        return NULL;
    }
    dict_set(pool_options, "protocol", pool_protocol);
    std::vector<value_t *> pool_args{worker_count, script, pool_options};
    value_t *pool = call_worker_builtin(B_worker_pool, pool_args);
    freeval(worker_count);
    freeval(script);
    freeval(pool_options);
    if (!pool)
        return NULL;

    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    if (!ski_path::option_server_tls_paths(
            args[0], "std.server", cert_file, key_file,
            client_ca_file)) {
        freeval(pool);
        return NULL;
    }
    value_t *client_auth_value = dict_get(args[0], "client_auth");
    if (!ski_tls_server_options::client_auth_string(client_auth_value,
                                                      client_auth)) {
        freeval(pool);
        yyerror("std.server: invalid client_auth");
        return NULL;
    }
    std::vector<ski_tls_server_options::sni_cert> sni_certs;
    if (!http_server_parse_tls_certs(args[0], "std.server", sni_certs)) {
        freeval(pool);
        return NULL;
    }

    std::shared_ptr<process_server_state> server =
        std::make_shared<process_server_state>();
    server->strategy = strategy;
    server->tls = !cert_file.empty();
    server->unsupported_501 = unsupported_501;
    server->unsupported_message = unsupported_message;
    server->shared = std::make_shared<http_shared_state>();
    server->workers = workers;
    server->max_requests = max_requests;
    server->script = user_script;
    server->entry = entry;
    server->pool = dupval(pool);
    freeval(pool);

    value_t *handler = newnativeval(
        [server, worker_timeout_ms, unsupported_501,
         unsupported_message](
            const std::vector<value_t *> &call_args) -> value_t * {
            auto error_response = [](int status, const std::string &message) {
                value_t *response = (value_t *)newdictval();
                dict_set(response, "status", newintval(status));
                dict_set(response, "headers", (value_t *)newdictval());
                dict_set(response, "body", newbytesval(message));
                return response;
            };
            if (call_args.size() != 1 || !call_args[0] ||
                call_args[0]->type != T_dict)
                return error_response(400, "invalid HTTP request");
            value_t *request = call_args[0];
            if (unsupported_501)
                return error_response(501, unsupported_message);
            std::string feature;
            if (http_server_request_unsupported_feature(request, feature, false))
                return error_response(501, feature);
            if (dict_get(request, "body_reader"))
                return error_response(
                    501, "serve_processes does not support stream_request_body");

            std::string body;
            if (!http_server_body_value(dict_get(request, "body"), body,
                            "std.server"))
                return NULL;

            value_t *params = (value_t *)newlistval();
            list_value_t *items = (list_value_t *)params;
            items->payload->items.push_back(dupval(dict_get(request, "method")));
            items->payload->items.push_back(dupval(dict_get(request, "path")));
            items->payload->items.push_back(dupval(dict_get(request, "headers")));
            value_t *major = dict_get(request, "http_major");
            items->payload->items.push_back(
                major ? dupval(major) : newintval(0));
            value_t *minor = dict_get(request, "http_minor");
            items->payload->items.push_back(
                minor ? dupval(minor) : newintval(0));
            value_t *keep_alive = dict_get(request, "keep_alive");
            items->payload->items.push_back(
                keep_alive ? dupval(keep_alive) : newboolval(false));
            value_t *remote_addr = dict_get(request, "remote_addr");
            items->payload->items.push_back(
                remote_addr ? dupval(remote_addr) : newnull());
            value_t *remote_port = dict_get(request, "remote_port");
            items->payload->items.push_back(
                remote_port ? dupval(remote_port) : newintval(0));
            value_t *context = (value_t *)newdictval();
            const char *context_fields[] = {
                "target", "query", "cookies", "header_values",
                "request_id", "client_ip", "forwarded_for",
                "forwarded_proto", "trace_id", "span_id",
                "parent_span_id", "trace_flags", "traceparent"};
            for (const char *field : context_fields) {
                value_t *field_value = dict_get(request, field);
                if (field_value)
                    dict_set(context, field, dupval(field_value));
            }
            items->payload->items.push_back(context);
            value_t *method = newstrval("handle");
            value_t *body_arg = newbytesval(body);
            std::vector<value_t *> call{server->pool, method, params,
                                        body_arg};
            value_t *timeout_value = nullptr;
            if (worker_timeout_ms > 0) {
                timeout_value = newintval(worker_timeout_ms);
                call.push_back(timeout_value);
            }
            value_t *worker_result =
                call_worker_builtin(B_worker_call_bytes, call);
            freeval(method);
            freeval(params);
            freeval(body_arg);
            if (timeout_value)
                freeval(timeout_value);
            if (!worker_result)
                return error_response(502, "worker call failed");
            if (worker_result->type != T_result) {
                freeval(worker_result);
                return error_response(502, "invalid worker result");
            }
            result_value_t *result = (result_value_t *)worker_result;
            if (!result->ok) {
                std::string message = "worker error";
                if (result->error &&
                    result->error->type == T_error)
                    message = ((error_value_t *)result->error)->message;
                freeval(worker_result);
                int status = 502;
                if (message.find("does not support generator") !=
                        std::string::npos ||
                    message.find("stream_response") !=
                        std::string::npos)
                    status = 501;
                else if (message.find("timeout") != std::string::npos)
                    status = 504;
                else if (message.find("pool_failed") != std::string::npos ||
                         message.find("closed") != std::string::npos)
                    status = 503;
                return error_response(status, message);
            }
            value_t *payload = result->value;
            value_t *meta = dict_get(payload, "value");
            value_t *reply_body = dict_get(payload, "body");
            if (!meta || meta->type != T_dict) {
                freeval(worker_result);
                return error_response(502, "worker must return metadata dict");
            }
            value_t *status = dict_get(meta, "status");
            long long status_code = 200;
            if (status && status->type == T_int)
                status_code = ((int_value_t *)status)->value;
            if (status_code < 100 || status_code > 999)
                status_code = 502;
            value_t *headers = dict_get(meta, "headers");
            value_t *response = (value_t *)newdictval();
            dict_set(response, "status", newintval(status_code));
            dict_set(response, "headers",
                     headers && headers->type == T_dict
                         ? dupval(headers)
                         : (value_t *)newdictval());
            dict_set(response, "body",
                     reply_body && reply_body->type == T_bytes
                         ? dupval(reply_body)
                         : newbytesval(""));
            freeval(worker_result);
            return response;
        },
        server);

    std::shared_ptr<http_server_state> state =
        std::make_shared<http_server_state>();
    state->max_requests = max_requests;
    state->max_per_connection = max_per_connection;
    state->idle_timeout_ms = idle_timeout_ms;
    state->max_connections = max_connections;
    state->stream_request_body = false;
    state->max_header_bytes = max_header_bytes;
    state->max_headers = max_headers;
    state->max_body_bytes = max_body_bytes;
    state->shared = server->shared;
    state->unsupported_501 = unsupported_501;
    state->unsupported_message = unsupported_message;
    state->protocol = protocol;

    value_t *socket = dict_get(args[0], "socket");
    if (!socket) {
        process_server_close_pool(server.get());
        yyerror("std.server expects a std.http server for "
                "dispatch");
        return NULL;
    }

    task_ptr task = http_server_start_http_server(socket, handler, state, cert_file,
                                      key_file, client_ca_file, client_auth,
                                      {}, sni_certs);
    freeval(handler);
    if (!task) {
        process_server_close_pool(server.get());
        yyerror("std.server could not start the server");
        return NULL;
    }
    server->http = state;
    server->server_task = task;
    return new_process_server_value(server);
}

value_t *http_server_serve_processes(const std::vector<value_t *> &args) {
    if (args.size() < 3 || args.size() > 6 || args[0]->type != T_dict ||
        args[1]->type != T_int ||
        ((int_value_t *)args[1])->value <= 0 ||
        args[2]->type != T_string) {
        yyerror("std.server expects server, worker count, "
                "script and optional options or serve limits");
        return NULL;
    }

    value_t *options = nullptr;
    if (args.size() > 3 && args[3]->type == T_dict) {
        if (args.size() > 4) {
            yyerror("std.server options cannot be combined "
                    "with positional serve limits");
            return NULL;
        }
        options = args[3];
    }

    long long workers = ((int_value_t *)args[1])->value;

    std::string strategy = "auto";
    if (options) {
        value_t *value = dict_get(options, "strategy");
        if (!read_server_strategy(value, strategy, "std.server"))
            return NULL;
    }
    if (strategy == "auto") {
#if SKI_HAS_REUSE_PORT
        strategy = "reuse_port";
#else
        strategy = "dispatch";
#endif
    }
#if !SKI_HAS_REUSE_PORT
    if (strategy == "reuse_port") {
        yyerror("std.server: reuse_port is not supported "
                "on this platform");
        return NULL;
    }
#endif
    if (strategy != "dispatch" && strategy != "reuse_port") {
        yyerror("std.server strategy must be "
                "\"auto\", \"dispatch\" or \"reuse_port\"");
        return NULL;
    }

    std::string on_unsupported = "error";
    std::vector<std::string> required;
    if (options) {
        if (!read_server_unsupported_policy(
                dict_get(options, "on_unsupported"), on_unsupported,
                "std.server"))
            return NULL;
        value_t *require_value = dict_get(options, "require");
        if (require_value && require_value->type != T_null) {
            if (require_value->type == T_string) {
                required.push_back(
                    ((string_value_t *)require_value)->value);
            } else if (require_value->type == T_list) {
                for (value_t *item :
                     ((list_value_t *)require_value)->payload->items) {
                    if (!item || item->type != T_string) {
                        yyerror("std.server require entries "
                                "must be strings");
                        return NULL;
                    }
                    required.push_back(
                        ((string_value_t *)item)->value);
                }
            } else {
                yyerror("std.server require must be a "
                        "string or list of strings");
                return NULL;
            }
        }
    }
    if (on_unsupported != "error" && on_unsupported != "501" &&
        on_unsupported != "warn") {
        yyerror("std.server on_unsupported must be "
                "\"error\", \"501\" or \"warn\"");
        return NULL;
    }

    std::string entry = "handle";
    if (options) {
        value_t *value = dict_get(options, "entry");
        if (value) {
            if (value->type != T_string) {
                yyerror("std.server entry must be a string");
                return NULL;
            }
            entry = ((string_value_t *)value)->value;
        }
    }

    auto read_option = [&options](const char *key, long long &out) -> bool {
        if (!options)
            return true;
        value_t *value = dict_get(options, key);
        if (!value)
            return true;
        if (value->type != T_int ||
            ((int_value_t *)value)->value < 0) {
            yyerror("std.server %s must be a non-negative "
                    "integer", key);
            return false;
        }
        out = ((int_value_t *)value)->value;
        return true;
    };

    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    if (options) {
        if (!read_option("max_requests", max_requests) ||
            !read_option("max_per_connection", max_per_connection) ||
            !read_option("idle_timeout_ms", idle_timeout_ms))
            return NULL;
    } else {
        for (size_t i = 3; i < args.size(); ++i) {
            if (args[i]->type != T_int ||
                ((int_value_t *)args[i])->value < 0) {
                yyerror("std.server limits must be "
                        "non-negative integers");
                return NULL;
            }
            long long value = ((int_value_t *)args[i])->value;
            if (i == 3)
                max_requests = value;
            else if (i == 4)
                max_per_connection = value;
            else
                idle_timeout_ms = value;
        }
    }

    long long worker_timeout_ms = 30000;
    {
        value_t *value = options ? dict_get(options, "worker_timeout_ms")
                                 : nullptr;
        if (!value)
            value = dict_get(args[0], "worker_timeout_ms");
        if (value) {
            if (value->type != T_int ||
                ((int_value_t *)value)->value < 0) {
                yyerror("std.server worker_timeout_ms must "
                        "be a non-negative integer");
                return NULL;
            }
            worker_timeout_ms = ((int_value_t *)value)->value;
        }
    }

    bool process_tls = false;
    {
        value_t *cert = dict_get(args[0], "cert_path");
        value_t *key = dict_get(args[0], "key_path");
        process_tls = cert && key;
    }
    bool reuse_mode = strategy == "reuse_port";
    std::string protocol = http_server_read_protocol_option(options, args[0], "auto");
    if (protocol.empty())
        return NULL;
    if (protocol == "http2" && !reuse_mode) {
        yyerror("std.server: protocol http2 requires strategy "
                "reuse_port");
        return NULL;
    }
    bool http2_capable = false;
#ifdef SKI_ENABLE_HTTP2
    http2_capable = reuse_mode && protocol != "http1";
#else
    if (protocol == "http2") {
        yyerror("std.server: HTTP/2 is not available in this "
                "build");
        return NULL;
    }
#endif
    auto process_capability = [&](const std::string &name) {
        if (name == "http1" || name == "keep_alive")
            return true;
        if (name == "dispatch")
            return !reuse_mode;
        if (name == "tls")
            return process_tls;
        if (name == "reuse_port")
            return reuse_mode;
        if (name == "http2")
            return http2_capable;
        if (name == "websocket")
            return reuse_mode;
        if (name == "stream_request_body" || name == "stream_response")
            return reuse_mode;
        return false;
    };
    std::string missing;
    for (const std::string &name : required) {
        if (process_capability(name))
            continue;
        if (!missing.empty())
            missing += ", ";
        missing += name;
    }
    bool unsupported_501 = false;
    std::string unsupported_message;
    if (!missing.empty()) {
        if (on_unsupported == "error") {
            const std::string message =
                "std.server: missing capabilities: " + missing;
            eval_raise(newerrorval("http.unsupported", message.c_str()));
            return NULL;
        }
        if (on_unsupported == "warn") {
            std::fprintf(stderr,
                         "std.server: missing capabilities: "
                         "%s\n", missing.c_str());
            std::fflush(stderr);
        } else {
            unsupported_501 = true;
            unsupported_message =
                "unsupported capabilities: " + missing;
        }
    }

    long long max_connections = 0;
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    bool stream_request_body = false;
    long long h2_max_concurrent_streams = 16;
    if (options) {
        if (!read_option("max_connections", max_connections))
            return NULL;
        if (!http_server_positive_size_option(options, "max_header_bytes",
                                  max_header_bytes) ||
            !http_server_positive_size_option(options, "max_headers", max_headers) ||
            !http_server_positive_size_option(options, "max_body_bytes",
                                  max_body_bytes))
            return NULL;
        value_t *stream_value = dict_get(options, "stream_request_body");
        if (stream_value) {
            if (stream_value->type != T_bool) {
                yyerror("std.server stream_request_body "
                        "must be a bool");
                return NULL;
            }
            stream_request_body =
                ((bool_value_t *)stream_value)->value;
        }
        if (stream_request_body && strategy != "reuse_port") {
            yyerror("std.server: stream_request_body requires "
                    "reuse_port");
            return NULL;
        }
        if (!read_option("h2_max_concurrent_streams",
                         h2_max_concurrent_streams))
            return NULL;
        dict_set(args[0], "max_connections", newintval(max_connections));
        dict_set(args[0], "max_header_bytes",
                 newintval((long long)max_header_bytes));
        dict_set(args[0], "max_headers",
                 newintval((long long)max_headers));
        dict_set(args[0], "max_body_bytes",
                 newintval((long long)max_body_bytes));
        dict_set(args[0], "worker_timeout_ms",
                 newintval(worker_timeout_ms));
    } else {
        value_t *max_connections_value =
            dict_get(args[0], "max_connections");
        if (max_connections_value) {
            if (max_connections_value->type != T_int ||
                ((int_value_t *)max_connections_value)->value < 0) {
                yyerror("std.server max_connections must be "
                        "a non-negative integer");
                return NULL;
            }
            max_connections =
                ((int_value_t *)max_connections_value)->value;
        }
        if (!http_server_positive_size_option(args[0], "max_header_bytes",
                                  max_header_bytes) ||
            !http_server_positive_size_option(args[0], "max_headers", max_headers) ||
            !http_server_positive_size_option(args[0], "max_body_bytes",
                                  max_body_bytes))
            return NULL;
    }

    value_t *caps = (value_t *)newdictval();
    dict_set(caps, "schema", newintval(1));
    dict_set(caps, "platform",
             newstrval(http_server_platform_name().c_str()));
    dict_set(caps, "strategy", server_strategy_enum(strategy));
    value_t *strategies = (value_t *)newlistval();
    ((list_value_t *)strategies)
        ->payload->items.push_back(server_strategy_enum("dispatch"));
#if SKI_HAS_REUSE_PORT
    ((list_value_t *)strategies)
        ->payload->items.push_back(server_strategy_enum("reuse_port"));
#endif
    dict_set(caps, "strategies", strategies);
    dict_set(caps, "http1", newboolval(true));
    dict_set(caps, "http2", newboolval(http2_capable));
    dict_set(caps, "tls", newboolval(process_tls));
    dict_set(caps, "keep_alive", newboolval(true));
    dict_set(caps, "stream_request_body",
             newboolval(reuse_mode));
    dict_set(caps, "stream_response", newboolval(reuse_mode));
    dict_set(caps, "websocket", newboolval(reuse_mode));
    dict_set(caps, "sse", newboolval(false));
    dict_set(caps, "raw_socket", newboolval(false));
    dict_set(caps, "reuse_port", newboolval(reuse_mode));
    dict_set(caps, "dispatch", newboolval(!reuse_mode));
    dict_set(args[0], "platform",
             newstrval(http_server_platform_name().c_str()));
    dict_set(args[0], "capabilities", caps);

    std::string user_script = ((string_value_t *)args[2])->value;

    process_serve_config cfg;
    cfg.workers = workers;
    cfg.user_script = user_script;
    cfg.strategy = strategy;
    cfg.entry = entry;
    cfg.protocol = protocol;
    cfg.max_requests = max_requests;
    cfg.max_per_connection = max_per_connection;
    cfg.idle_timeout_ms = idle_timeout_ms;
    cfg.worker_timeout_ms = worker_timeout_ms;
    cfg.max_connections = max_connections;
    cfg.max_header_bytes = max_header_bytes;
    cfg.max_headers = max_headers;
    cfg.max_body_bytes = max_body_bytes;
    cfg.h2_max_concurrent_streams = h2_max_concurrent_streams;
    cfg.stream_request_body = stream_request_body;
    cfg.unsupported_501 = unsupported_501;
    cfg.unsupported_message = unsupported_message;
    cfg.reuse_mode = reuse_mode;
    cfg.process_tls = process_tls;
    cfg.http2_capable = http2_capable;

#if SKI_HAS_REUSE_PORT
    if (cfg.reuse_mode)
        return serve_processes_reuse_port(args, cfg);
#endif
    return serve_processes_dispatch(args, cfg);
}

static std::string unified_server_describe(const void *data) {
    const unified_server_state *server =
        static_cast<const unified_server_state *>(data);
    if (!server)
        return "http.server";
    return "http.server(model=" + server->model + ", strategy=" +
           server->strategy + ", protocol=" + server->protocol + ")";
}

static void unified_server_for_each_child(
    const void *data, const std::function<void(const struct value_t *)> &fn) {
    const unified_server_state *server =
        static_cast<const unified_server_state *>(data);
    if (!server)
        return;
    if (server->config)
        fn(server->config);
    if (server->listener)
        fn(server->listener);
    if (server->handler)
        fn(server->handler);
    if (server->inner)
        fn(server->inner);
    for (value_t *value : server->start_args)
        fn(value);
}

static value_t *call_native_server_method(value_t *inner, const char *name,
                                          const std::vector<value_t *> &args) {
    if (!inner || inner->type != T_userdata) {
        yyerror("std.server: pool server is not available");
        return nullptr;
    }
    userdata_value_t *userdata = (userdata_value_t *)inner;
    const native_type *meta = userdata->meta;
    if (!meta)
        return nullptr;
    value_t *fn = nullptr;
    if (meta->get_field_with_self)
        fn = meta->get_field_with_self(inner, userdata->data.get(), name);
    else if (meta->get_field)
        fn = meta->get_field(userdata->data.get(), name);
    if (!fn)
        return nullptr;
    value_t *result = ski_call_function(fn, args);
    freeval(fn);
    return result;
}

/* Fiber servers and reuse_port pools own the full request/response pipeline.
 * Dispatch pools parse requests on the event loop and cannot stream bodies,
 * respond with streams, upgrade to WebSocket or serve SSE. */
static bool unified_server_rich_io(const unified_server_state &server) {
    return server.model == "fiber" || server.strategy == "reuse_port";
}

static bool unified_server_http2(const unified_server_state &server) {
#ifdef SKI_ENABLE_HTTP2
    return server.protocol != "http1" && unified_server_rich_io(server);
#else
    (void)server;
    return false;
#endif
}

static value_t *unified_handler_value(
    const std::shared_ptr<unified_server_state> &server) {
    if (!server->unsupported_501)
        return dupval(server->handler);
    const std::string message = server->unsupported_message;
    return newnativeval(
        [message](const std::vector<value_t *> &) -> value_t * {
            return http_server_unsupported_handler(message);
        },
        std::shared_ptr<void>());
}

static http_capabilities make_unified_capabilities(
    const unified_server_state &server) {
    const bool rich = unified_server_rich_io(server);
    http_capabilities caps = http_server_make_capabilities(
        server.strategy, server.tls, unified_server_http2(server),
        rich && server.stream_request_body);
    caps.stream_response = rich;
    caps.websocket = rich;
    caps.sse = rich;
    return caps;
}

static bool start_unified_server(
    const std::shared_ptr<unified_server_state> &server) {
    std::lock_guard<std::mutex> lock(server->mutex);
    if (server->started)
        return true;
    if (server->start_args.empty()) {
        yyerror("std.server: server configuration is incomplete");
        return false;
    }
    if (server->model == "fiber") {
        std::vector<value_t *> args = server->start_args;
        args[1] = unified_handler_value(server);
        value_t *started =
            http_server_serve_fiber(args, &server->fiber_state, &server->fiber_task);
        freeval(args[1]);
        if (!started) {
            yyerror("std.server could not start the server");
            return false;
        }
        freeval(started);
    } else {
        value_t *inner = server->model == "threads"
                             ? http_server_serve_threads(server->start_args)
                             : http_server_serve_processes(server->start_args);
        if (!inner)
            return false;
        server->inner = inner;
    }
    server->started = true;
    return true;
}

static bool unified_server_read_timeout(
    const std::vector<value_t *> &args, const char *method,
    long long &timeout_ms) {
    if (args.size() > 1) {
        yyerror("%s expects 0 or 1 argument", method);
        return false;
    }
    if (args.size() == 1) {
        if (args[0]->type != T_int ||
            ((int_value_t *)args[0])->value < 0) {
            yyerror("%s timeout must be a non-negative integer", method);
            return false;
        }
        timeout_ms = ((int_value_t *)args[0])->value;
    }
    return true;
}

static value_t *unified_server_get_field(value_t *self, void *data,
                                         const char *name) {
    std::shared_ptr<unified_server_state> server =
        static_cast<unified_server_state *>(data)->shared_from_this();
    auto method = [server, self](
        std::function<value_t *(const std::vector<value_t *> &)> call) {
        value_t *fn = newnativeval(std::move(call), server);
        native_add_child(fn, self);
        return fn;
    };

    if (std::strcmp(name, "model") == 0)
        return server_model_enum(server->model);
    if (std::strcmp(name, "strategy") == 0)
        return server_strategy_enum(server->strategy);
    if (std::strcmp(name, "protocol") == 0)
        return newstrval(server->protocol.c_str());
    if (std::strcmp(name, "served") == 0)
        return newintval(server->served);
    if (std::strcmp(name, "started") == 0)
        return newboolval(server->started);
    if (std::strcmp(name, "listener") == 0)
        return server->listener ? dupval(server->listener) : newnull();
    if (std::strcmp(name, "config") == 0)
        return dupval(server->config);

    if (std::strcmp(name, "start") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("HttpServer.start expects no arguments");
                return (value_t *)nullptr;
            }
            if (!start_unified_server(server))
                return (value_t *)nullptr;
            return (value_t *)newnull();
        });
    }

    if (std::strcmp(name, "join") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            long long timeout_ms = 0;
            if (!unified_server_read_timeout(args, "HttpServer.join",
                                             timeout_ms))
                return (value_t *)nullptr;
            timeout_ms =
                drain_effective_timeout(timeout_ms);
            if (!start_unified_server(server))
                return (value_t *)nullptr;
            if (server->joined)
                return (value_t *)newintval(server->served);
            if (server->model == "fiber") {
                if (server->fiber_task) {
                    if (!http_server_await_timeout(server->fiber_task,
                                                   timeout_ms)) {
                        yyerror("HttpServer.join timed out");
                        return (value_t *)nullptr;
                    }
                    value_t *result = http_server_await_task(
                        new_task_value(server->fiber_task));
                    if (result && result->type == T_int)
                        server->served = ((int_value_t *)result)->value;
                    server->joined = true;
                    if (result)
                        return result;
                }
                server->joined = true;
                return (value_t *)newintval(server->served);
            }
            std::vector<value_t *> inner_args{newintval(timeout_ms)};
            value_t *result = call_native_server_method(server->inner, "join",
                                                       inner_args);
            if (result && result->type == T_int)
                server->served = ((int_value_t *)result)->value;
            free_args(inner_args);
            return result;
        });
    }

    if (std::strcmp(name, "serve") == 0) {
        return method([server, self](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("HttpServer.serve expects no arguments");
                return (value_t *)nullptr;
            }
            value_t *start = unified_server_get_field(self, server.get(),
                                                      "start");
            if (!start)
                return (value_t *)nullptr;
            value_t *started = ski_call_function(start, {});
            freeval(start);
            if (!started)
                return (value_t *)nullptr;
            freeval(started);
            value_t *join =
                unified_server_get_field(self, server.get(), "join");
            if (!join)
                return (value_t *)nullptr;
            value_t *joined = ski_call_function(join, {});
            freeval(join);
            return joined;
        });
    }

    if (std::strcmp(name, "stop") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("HttpServer.stop expects no arguments");
                return (value_t *)nullptr;
            }
            if (!server->started)
                return (value_t *)newnull();
            if (server->model == "fiber") {
                std::lock_guard<std::mutex> lock(server->mutex);
                if (server->fiber_state && server->fiber_state->shared)
                    server->fiber_state->shared->stopping.store(true);
                return (value_t *)newnull();
            }
            return call_native_server_method(server->inner, "stop", {});
        });
    }

    if (std::strcmp(name, "shutdown") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            long long timeout_ms = 0;
            if (!unified_server_read_timeout(args, "HttpServer.shutdown",
                                             timeout_ms))
                return (value_t *)nullptr;
            if (!server->started)
                return (value_t *)newintval(server->served);
            if (server->joined)
                return (value_t *)newintval(server->served);
            if (server->model == "fiber") {
                timeout_ms =
                    drain_effective_timeout(timeout_ms);
                if (server->fiber_state && server->fiber_state->shared)
                    server->fiber_state->shared->stopping.store(true);
                if (server->fiber_task) {
                    bool stopped = http_server_await_timeout(
                        server->fiber_task, timeout_ms);
                    if (!stopped) {
                        if (server->fiber_state) {
                            server->fiber_state->force_stop->store(true);
                            http_server_close_tracked_connections(
                                server->fiber_state);
                        }
                        stopped = http_server_await_timeout(
                            server->fiber_task,
                            http_server_shutdown_force_grace_ms());
                    }
                    if (!stopped) {
                        yyerror("HttpServer.shutdown timed out");
                        return (value_t *)nullptr;
                    }
                    value_t *result = http_server_await_task(
                        new_task_value(server->fiber_task));
                    if (result && result->type == T_int)
                        server->served = ((int_value_t *)result)->value;
                    freeval(result);
                }
                server->joined = true;
                return (value_t *)newintval(server->served);
            }
            std::vector<value_t *> inner_args;
            for (value_t *arg : args)
                inner_args.push_back(dupval(arg));
            value_t *result = call_native_server_method(server->inner,
                                                       "shutdown",
                                                       inner_args);
            free_args(inner_args);
            if (result && result->type == T_int)
                server->served = ((int_value_t *)result)->value;
            return result ? result : (value_t *)newintval(server->served);
        });
    }

    if (std::strcmp(name, "stats") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("HttpServer.stats expects no arguments");
                return (value_t *)nullptr;
            }
            value_t *stats = (value_t *)newdictval();
            dict_set(stats, "model", server_model_enum(server->model));
            dict_set(stats, "strategy",
                     server_strategy_enum(server->strategy));
            dict_set(stats, "protocol", newstrval(server->protocol.c_str()));
            dict_set(stats, "started", newboolval(server->started));
            dict_set(stats, "served", newintval(server->served));
            dict_set(stats, "stopping",
                     newboolval(server->fiber_state &&
                                server->fiber_state->shared &&
                                server->fiber_state->shared->stopping.load()));
            if (server->inner && server->started) {
                value_t *inner =
                    call_native_server_method(server->inner, "stats", {});
                if (inner && inner->type == T_dict) {
                    for (const auto &item :
                         ((dict_value_t *)inner)->payload->items) {
                        if (!item.first || item.first->type != T_string)
                            continue;
                        dict_set(stats,
                                 ((string_value_t *)item.first)->value,
                                 dupval(item.second));
                    }
                }
                freeval(inner);
            }
            return stats;
        });
    }

    if (std::strcmp(name, "capabilities") == 0) {
        return method([server](const std::vector<value_t *> &args) {
            if (!args.empty()) {
                yyerror("HttpServer.capabilities expects no arguments");
                return (value_t *)nullptr;
            }
            return http_server_capabilities_value(make_unified_capabilities(*server));
        });
    }

    yyerror("std.http.HttpServer has no field %s", name);
    return nullptr;
}

static value_t *unified_server_get_field_plain(void *data, const char *name) {
    return unified_server_get_field(nullptr, data, name);
}

static const native_type kUnifiedHttpServerType = {
    "http_server",
    unified_server_describe,
    nullptr,
    unified_server_get_field_plain,
    nullptr,
    unified_server_for_each_child,
    unified_server_get_field,
};

value_t *http_server_wrap_state(
    const std::shared_ptr<unified_server_state> &state) {
    return newuserdataval(&kUnifiedHttpServerType, state);
}

static bool unified_read_string(value_t *obj, const char *key,
                                std::string &out, bool required = false) {
    value_t *value = obj ? dict_get(obj, key) : nullptr;
    if (!value) {
        if (required)
            yyerror("std.server: %s is required", key);
        return !required;
    }
    if (value->type != T_string) {
        yyerror("std.server: %s must be a string", key);
        return false;
    }
    out = ((string_value_t *)value)->value;
    return true;
}

static bool unified_read_int(value_t *obj, const char *key, long long &out) {
    value_t *value = obj ? dict_get(obj, key) : nullptr;
    if (!value)
        return true;
    if (value->type != T_int ||
        ((int_value_t *)value)->value < 0) {
        yyerror("std.server: %s must be a non-negative integer", key);
        return false;
    }
    out = ((int_value_t *)value)->value;
    return true;
}

static bool unified_read_dict(value_t *obj, const char *key, value_t **out) {
    value_t *value = obj ? dict_get(obj, key) : nullptr;
    if (!value) {
        *out = nullptr;
        return true;
    }
    if (value->type != T_dict) {
        yyerror("std.server: %s must be a dict", key);
        return false;
    }
    *out = value;
    return true;
}

static bool unified_read_require(value_t *cfg, value_t *extra,
                                 std::vector<std::string> &out) {
    value_t *value = cfg ? dict_get(cfg, "require") : nullptr;
    if (!value && extra)
        value = dict_get(extra, "require");
    if (!value || value->type == T_null)
        return true;
    if (value->type == T_string) {
        out.push_back(((string_value_t *)value)->value);
        return true;
    }
    if (value->type != T_list) {
        yyerror("std.server: require must be a string or list of "
                "strings");
        return false;
    }
    for (value_t *item : ((list_value_t *)value)->payload->items) {
        if (!item || item->type != T_string) {
            yyerror("std.server: require entries must be strings");
            return false;
        }
        out.push_back(((string_value_t *)item)->value);
    }
    return true;
}

value_t *http_server_create(
    const std::vector<value_t *> &args) {
    if (args.size() != 1 || args[0]->type != T_dict) {
        yyerror("std.server expects a configuration dict");
        return NULL;
    }
    value_t *cfg = args[0];
    std::string model = "fiber";
    std::string strategy = "auto";
    std::string protocol = "auto";
    value_t *protocol_value = dict_get(cfg, "protocol");
    if (!read_server_model(dict_get(cfg, "model"), model, "std.server") ||
        !read_server_strategy(dict_get(cfg, "strategy"), strategy,
                              "std.server"))
        return NULL;
    if (protocol_value &&
        !http_protocol_name_from_value(protocol_value, protocol)) {
        yyerror("std.server: protocol must be std.http.Protocol");
        return NULL;
    }
    if (model != "fiber" && model != "threads" && model != "processes") {
        yyerror("std.server: unknown model %s", model.c_str());
        return NULL;
    }
    if (strategy != "auto" && strategy != "dispatch" &&
        strategy != "reuse_port") {
        yyerror("std.server: unknown strategy %s", strategy.c_str());
        return NULL;
    }
    if (protocol != "auto" && protocol != "http1" && protocol != "http2") {
        yyerror("std.server: unknown protocol %s", protocol.c_str());
        return NULL;
    }
    if (strategy == "auto") {
#if SKI_HAS_REUSE_PORT
        strategy = model == "fiber" ? "dispatch" : "reuse_port";
#else
        strategy = "dispatch";
#endif
    }
    if (model == "fiber" && strategy == "reuse_port") {
        yyerror("std.server: model fiber uses strategy dispatch; "
                "reuse_port applies to threads/processes");
        return NULL;
    }
#if !SKI_HAS_REUSE_PORT
    if (strategy == "reuse_port") {
        yyerror("std.server: reuse_port is not supported on this "
                "platform");
        return NULL;
    }
#endif
    if (protocol == "http2" && model != "fiber" &&
        strategy != "reuse_port") {
        yyerror("std.server: protocol http2 requires model fiber or "
                "strategy reuse_port");
        return NULL;
    }

    value_t *listen_cfg = nullptr;
    value_t *tls_cfg = nullptr;
    value_t *limits = nullptr;
    value_t *entry_cfg = nullptr;
    value_t *extra = nullptr;
    if (!unified_read_dict(cfg, "listen", &listen_cfg) ||
        !unified_read_dict(cfg, "tls", &tls_cfg) ||
        !unified_read_dict(cfg, "limits", &limits) ||
        !unified_read_dict(cfg, "entry", &entry_cfg) ||
        !unified_read_dict(cfg, "options", &extra))
        return NULL;

    bool defer_listen = false;
    value_t *defer_value = extra ? dict_get(extra, "defer_listen") : nullptr;
    if (defer_value) {
        if (defer_value->type != T_bool) {
            yyerror("std.server: defer_listen must be a bool");
            return NULL;
        }
        defer_listen = ((bool_value_t *)defer_value)->value;
    }

    value_t *listener = nullptr;
    value_t *existing = dict_get(cfg, "socket");
    if (!existing)
        existing = dict_get(cfg, "listener");
    if (!existing && listen_cfg)
        existing = dict_get(listen_cfg, "socket");
    if (existing) {
        if (existing->type != T_dict || !dict_get(existing, "socket")) {
            yyerror("std.server: socket must be a std.http listener");
            return NULL;
        }
        listener = dupval(existing);
    } else {
        std::string host = "127.0.0.1";
        long long port = 0;
        long long timeout_ms = 0;
        if (!(listen_cfg && dict_get(listen_cfg, "host")) &&
            !unified_read_string(cfg, "host", host))
            return NULL;
        if (!unified_read_string(listen_cfg, "host", host))
            return NULL;
        if (!(listen_cfg && dict_get(listen_cfg, "port")) &&
            !unified_read_int(cfg, "port", port))
            return NULL;
        if (!unified_read_int(listen_cfg, "port", port))
            return NULL;
        if (!(listen_cfg && dict_get(listen_cfg, "timeout_ms")) &&
            !unified_read_int(cfg, "timeout_ms", timeout_ms))
            return NULL;
        if (!unified_read_int(listen_cfg, "timeout_ms", timeout_ms))
            return NULL;
        if (port < 0 || port > 65535) {
            yyerror("std.server: port must be between 0 and 65535");
            return NULL;
        }
        std::string cert;
        std::string key;
        if (!(tls_cfg && dict_get(tls_cfg, "cert_path")) &&
            !unified_read_string(cfg, "cert_path", cert))
            return NULL;
        if (!(tls_cfg && dict_get(tls_cfg, "key_path")) &&
            !unified_read_string(cfg, "key_path", key))
            return NULL;
        if (!unified_read_string(tls_cfg, "cert_path", cert) ||
            !unified_read_string(tls_cfg, "key_path", key))
            return NULL;
        if ((!cert.empty() &&
             !ski_path::value_file(cert, "std.server", cert)) ||
            (!key.empty() &&
             !ski_path::value_file(key, "std.server", key)))
            return NULL;
        if (cert.empty() != key.empty()) {
            ski_fs::raise_error(
                "fs.invalid_path",
                "std.server: cert_path and key_path must be provided "
                "together");
            return NULL;
        }
        std::string client_ca;
        if (!ski_path::option_file(tls_cfg, "client_ca_path",
                                     "std.server", client_ca))
            return NULL;
        value_t *tls_options = nullptr;
        if (tls_cfg) {
            tls_options = (value_t *)newdictval();
            if (!client_ca.empty())
                dict_set(tls_options, "client_ca_path",
                         newstrval(client_ca.c_str()));
            for (const char *name : {"client_auth", "alpn", "certs"}) {
                value_t *value = dict_get(tls_cfg, name);
                if (value)
                    dict_set(tls_options, name, dupval(value));
            }
        }
        if (defer_listen) {
            /* Internal mode for reuse_port worker bootstraps: children must
             * not bind before the strategy creates its own listeners. */
            listener = (value_t *)newdictval();
            dict_set(listener, "host", newstrval(host.c_str()));
            dict_set(listener, "port", newintval(port));
            if (!cert.empty() || !key.empty()) {
                if (cert.empty() || key.empty()) {
                    yyerror("std.server: tls requires cert and key");
                    freeval(listener);
                    if (tls_options)
                        freeval(tls_options);
                    return NULL;
                }
                dict_set(listener, "cert_path", newstrval(cert.c_str()));
                dict_set(listener, "key_path", newstrval(key.c_str()));
                if (tls_options) {
                    for (const auto &item :
                         ((dict_value_t *)tls_options)->payload->items) {
                        if (item.first && item.first->type == T_string)
                            dict_set(listener,
                                     ((string_value_t *)item.first)->value,
                                     dupval(item.second));
                    }
                }
            }
            if (tls_options)
                freeval(tls_options);
        } else {
            std::vector<value_t *> listen_args;
            listen_args.push_back(newstrval(host.c_str()));
            listen_args.push_back(newintval(port));
            listen_args.push_back(newintval(timeout_ms));
            if (!cert.empty() || !key.empty()) {
                if (cert.empty() || key.empty()) {
                    yyerror("std.server: tls requires cert and key");
                    free_args(listen_args);
                    if (tls_options)
                        freeval(tls_options);
                    return NULL;
                }
                listen_args.push_back(newstrval(cert.c_str()));
                listen_args.push_back(newstrval(key.c_str()));
                if (tls_options)
                    listen_args.push_back(tls_options);
                listener = http_server_listen_tls(listen_args);
            } else {
                if (tls_options)
                    listen_args.push_back(tls_options);
                listener = http_server_listen(listen_args);
            }
            free_args(listen_args);
        }
        if (!listener)
            return NULL;
    }

    long long workers = 1;
    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    long long max_connections = 0;
    long long handler_timeout_ms = 0;
    long long worker_timeout_ms = 30000;
    long long h2_max_concurrent_streams = 16;
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    if (!unified_read_int(cfg, "workers", workers) ||
        !unified_read_int(limits, "max_requests", max_requests) ||
        !unified_read_int(limits, "max_per_connection",
                          max_per_connection) ||
        !unified_read_int(limits, "idle_timeout_ms", idle_timeout_ms) ||
        !unified_read_int(limits, "max_connections", max_connections) ||
        !unified_read_int(limits, "handler_timeout_ms",
                          handler_timeout_ms) ||
        !unified_read_int(limits, "worker_timeout_ms", worker_timeout_ms) ||
        !unified_read_int(limits, "h2_max_concurrent_streams",
                          h2_max_concurrent_streams) ||
        !http_server_positive_size_option(limits, "max_header_bytes",
                              max_header_bytes) ||
        !http_server_positive_size_option(limits, "max_headers", max_headers) ||
        !http_server_positive_size_option(limits, "max_body_bytes", max_body_bytes)) {
        freeval(listener);
        return NULL;
    }

    value_t *handler = dict_get(cfg, "handler");
    value_t *on_request_body = dict_get(cfg, "on_request_body");
    if (!on_request_body)
        on_request_body = dict_get(limits, "on_request_body");
    if (on_request_body && on_request_body->type == T_null)
        on_request_body = nullptr;
    if (on_request_body && !http_server_callable_value(on_request_body)) {
        yyerror("std.server: on_request_body must be a function");
        freeval(listener);
        return NULL;
    }
    bool stream_request_body = false;
    value_t *stream_value = dict_get(cfg, "stream_request_body");
    if (!stream_value && limits)
        stream_value = dict_get(limits, "stream_request_body");
    if (stream_value && stream_value->type != T_null) {
        if (stream_value->type != T_bool) {
            yyerror("std.server: stream_request_body must be a bool");
            freeval(listener);
            return NULL;
        }
        stream_request_body = ((bool_value_t *)stream_value)->value;
    }
    if (stream_request_body && on_request_body) {
        yyerror("std.server: cannot combine stream_request_body with "
                "on_request_body");
        freeval(listener);
        return NULL;
    }

    std::string on_unsupported = "error";
    value_t *policy_value = dict_get(cfg, "on_unsupported");
    if (!policy_value && extra)
        policy_value = dict_get(extra, "on_unsupported");
    if (!read_server_unsupported_policy(policy_value, on_unsupported,
                                        "std.server")) {
        freeval(listener);
        return NULL;
    }
    std::vector<std::string> required;
    bool unsupported_501 = false;
    std::string unsupported_message;
    if (!unified_read_require(cfg, extra, required)) {
        freeval(listener);
        return NULL;
    }
    if (model == "fiber" && !required.empty()) {
        unified_server_state probe;
        probe.model = model;
        probe.strategy = strategy;
        probe.protocol = protocol;
        probe.tls = dict_get(listener, "cert_path") != nullptr;
        probe.stream_request_body = stream_request_body;
        http_capabilities caps = make_unified_capabilities(probe);
        std::string missing;
        for (const std::string &name : required) {
            if (http_server_capability_enabled(caps, name))
                continue;
            if (!missing.empty())
                missing += ", ";
            missing += name;
        }
        if (!missing.empty()) {
            if (on_unsupported == "error") {
                eval_raise(newerrorval(
                    "http.unsupported",
                    ("std.server: missing capabilities: " + missing)
                        .c_str()));
                freeval(listener);
                return NULL;
            }
            if (on_unsupported == "warn") {
                std::fprintf(stderr,
                             "std.server: missing capabilities: %s\n",
                             missing.c_str());
                std::fflush(stderr);
            } else {
                unsupported_501 = true;
                unsupported_message = "unsupported capabilities: " + missing;
            }
        }
    }

    std::string script;
    std::string entry = "handle";
    if (!(entry_cfg && dict_get(entry_cfg, "script")) &&
        !unified_read_string(cfg, "script", script)) {
        freeval(listener);
        return NULL;
    }
    if (!(entry_cfg && dict_get(entry_cfg, "func")) &&
        !unified_read_string(cfg, "func", entry)) {
        freeval(listener);
        return NULL;
    }
    if (!unified_read_string(entry_cfg, "script", script) ||
        !unified_read_string(entry_cfg, "func", entry)) {
        freeval(listener);
        return NULL;
    }
    if (model == "fiber") {
        if (!handler || !http_server_callable_value(handler)) {
            yyerror("std.server: model fiber requires a handler");
            freeval(listener);
            return NULL;
        }
    } else if (script.empty()) {
        yyerror("std.server: model %s requires entry.script",
                model.c_str());
        freeval(listener);
        return NULL;
    } else if (workers <= 0) {
        yyerror("std.server: workers must be a positive integer");
        freeval(listener);
        return NULL;
    }

    dict_set(listener, "protocol", http_protocol_enum(protocol));
    dict_set(listener, "max_connections", newintval(max_connections));
    dict_set(listener, "max_header_bytes", newintval(max_header_bytes));
    dict_set(listener, "max_headers", newintval(max_headers));
    dict_set(listener, "max_body_bytes", newintval(max_body_bytes));
    dict_set(listener, "handler_timeout_ms",
             newintval(handler_timeout_ms));
    dict_set(listener, "worker_timeout_ms", newintval(worker_timeout_ms));
    dict_set(listener, "stream_request_body",
             newboolval(stream_request_body));
    if (on_request_body)
        dict_set(listener, "on_request_body", dupval(on_request_body));

    auto st = std::make_shared<unified_server_state>();
    st->model = model;
    st->strategy = strategy;
    st->protocol = protocol;
    st->tls = dict_get(listener, "cert_path") != nullptr;
    st->stream_request_body = stream_request_body;
    st->unsupported_501 = unsupported_501;
    st->unsupported_message = unsupported_message;
    st->config = dupval(cfg);
    st->listener = listener;
    if (handler)
        st->handler = dupval(handler);

    if (model == "fiber") {
        st->start_args.push_back(dupval(listener));
        st->start_args.push_back(dupval(st->handler));
        st->start_args.push_back(newintval(max_requests));
        st->start_args.push_back(newintval(max_per_connection));
        st->start_args.push_back(newintval(idle_timeout_ms));
    } else {
        value_t *options = (value_t *)newdictval();
        value_t *strategy_value = builtin_enum_value(
            "std.server", "Strategy",
            strategy == "reuse_port" ? "ReusePort" : "Dispatch");
        if (!strategy_value) {
            freeval(options);
            yyerror("std.server.Strategy is not registered");
            return NULL;
        }
        dict_set(options, "strategy", strategy_value);
        dict_set(options, "protocol", http_protocol_enum(protocol));
        dict_set(options, "entry", newstrval(entry.c_str()));
        dict_set(options, "queue", newintval(1024));
        dict_set(options, "worker_timeout_ms",
                 newintval(worker_timeout_ms));
        dict_set(options, "max_requests", newintval(max_requests));
        dict_set(options, "max_per_connection",
                 newintval(max_per_connection));
        dict_set(options, "idle_timeout_ms", newintval(idle_timeout_ms));
        dict_set(options, "max_connections", newintval(max_connections));
        dict_set(options, "max_header_bytes", newintval(max_header_bytes));
        dict_set(options, "max_headers", newintval(max_headers));
        dict_set(options, "max_body_bytes", newintval(max_body_bytes));
        dict_set(options, "h2_max_concurrent_streams",
                 newintval(h2_max_concurrent_streams));
        dict_set(options, "stream_request_body",
                 newboolval(stream_request_body));
        if (extra) {
            for (const auto &item :
                 ((dict_value_t *)extra)->payload->items) {
                value_t *key = item.first;
                if (key && key->type == T_string &&
                    std::strcmp(((string_value_t *)key)->value,
                                "protocol") != 0)
                    dict_set(options,
                             ((string_value_t *)key)->value,
                             dupval(item.second));
            }
        }
        for (const char *name : {"require", "on_unsupported"}) {
            value_t *value = dict_get(cfg, name);
            if (!value && extra)
                value = dict_get(extra, name);
            if (value)
                dict_set(options, name, dupval(value));
        }
        st->start_args.push_back(dupval(listener));
        st->start_args.push_back(newintval(workers));
        st->start_args.push_back(newstrval(script.c_str()));
        st->start_args.push_back(options);
    }
    return http_server_wrap_state(st);
}

std::shared_ptr<http_shared_state> http_server_map_shared_state_file(
    const std::string &path, bool create, std::string &error) {
    return map_shared_state_file(path, create, error);
}

std::string escape_ski_string(const std::string &text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out += c; break;
        }
    }
    return out;
}

#if SKI_HAS_REUSE_PORT
#ifdef SKI_ENABLE_TLS
static std::string tls_certs_source(
    const std::vector<ski_tls_server_options::sni_cert> &certs) {
    std::string out = "[";
    for (size_t i = 0; i < certs.size(); ++i) {
        if (i > 0)
            out += ", ";
        out += "{\"server_name\": \"" +
               escape_ski_string(certs[i].server_name) +
               "\", \"cert_path\": \"" +
               escape_ski_string(certs[i].cert_file) +
               "\", \"key_path\": \"" +
               escape_ski_string(certs[i].key_file) + "\"}";
    }
    out += "]";
    return out;
}
#endif

static std::string make_reuse_port_bootstrap(
    const std::string &host, long long port,
    const std::string &script, const std::string &entry,
    long long max_requests, long long max_per_connection,
    long long idle_timeout_ms, long long max_connections,
    std::size_t max_header_bytes, std::size_t max_headers,
    std::size_t max_body_bytes, long long h2_max_concurrent_streams,
    const std::string &protocol, bool stream_request_body,
    const std::string &shared_path,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    bool unsupported_501, const std::string &unsupported_message) {
    std::string source = "import std;\n";
    source += "let srv = std.server.new({\n";
    source += "  \"listen\": {\"host\": \"" + http_server_escape_ski_string(host) +
              "\", \"port\": " + std::to_string(port) + "},\n";
    if (!cert_file.empty()) {
        source += "  \"tls\": {\"cert_path\": \"" +
                  http_server_escape_ski_string(cert_file) + "\", \"key_path\": \"" +
                  http_server_escape_ski_string(key_file) + "\"";
        if (!client_ca_file.empty())
            source += ", \"client_ca_path\": \"" +
                      http_server_escape_ski_string(client_ca_file) + "\"";
        if (client_auth != "none")
            source += ", \"client_auth\": " +
                      std::string(ski_tls_server_options::client_auth_literal(
                          client_auth));
#ifdef SKI_ENABLE_TLS
        if (!sni_certs.empty())
            source += ", \"certs\": " + tls_certs_source(sni_certs);
#endif
        source += "},\n";
    }
    source += "  \"model\": std.server.Model.Threads,\n";
    source += "  \"strategy\": std.server.Strategy.ReusePort,\n";
    source += "  \"protocol\": \"" + http_server_escape_ski_string(protocol) +
              "\",\n";
    source += "  \"entry\": {\"script\": \"" +
              http_server_escape_ski_string(script) + "\", \"func\": \"" +
              http_server_escape_ski_string(entry) + "\"},\n";
    source += "  \"workers\": 1,\n";
    source += "  \"limits\": {\n";
    source += "    \"max_requests\": " + std::to_string(max_requests) +
              ",\n";
    source += "    \"max_per_connection\": " +
              std::to_string(max_per_connection) + ",\n";
    source += "    \"idle_timeout_ms\": " +
              std::to_string(idle_timeout_ms) + ",\n";
    source += "    \"max_connections\": " +
              std::to_string(max_connections) + ",\n";
    source += "    \"max_header_bytes\": " +
              std::to_string(max_header_bytes) + ",\n";
    source += "    \"max_headers\": " + std::to_string(max_headers) +
              ",\n";
    source += "    \"max_body_bytes\": " +
              std::to_string(max_body_bytes) + ",\n";
    source += "    \"h2_max_concurrent_streams\": " +
              std::to_string(h2_max_concurrent_streams) + "\n";
    source += "  },\n";
    source += "  \"stream_request_body\": ";
    source += stream_request_body ? "true" : "false";
    source += ",\n";
    source += "  \"options\": {\"defer_listen\": true, \"shared_state_path\": \"" +
              http_server_escape_ski_string(shared_path) + "\", \"unsupported_501\": ";
    source += unsupported_501 ? "true" : "false";
    source += ", \"unsupported_message\": \"" +
              http_server_escape_ski_string(unsupported_message) + "\"}\n";
    source += "});\n";
    source += "srv.start();\n";
    source += "std.console.write_line(\"ready\");\n";
    source += "std.io.flush(std.io.stdout);\n";
    source += "let served = srv.join();\n";
    source += "std.console.write_line(\"served=\" + str(served));\n";
    return source;
}
#endif

std::string make_worker_bootstrap(const std::string &script,
                                  const std::string &entry) {
    std::string source = R"(import std;

let pool = std.thread.pool(1, "@SCRIPT@", {"entry": "@ENTRY@"});
std.io.write_all(std.io.stdout, std.bytes.from_string(
    "{\"ready\":true,\"version\":1,\"protocol\":\"hybrid\"}\n"));
std.io.flush(std.io.stdout);

while (true) {
    let line: any = std.io.read_line(std.io.stdin);
    if (line == null) { break; }
    let request = std.json.parse(std.bytes.to_string(line));
    let body = std.bytes.from_string("");
    if (request["body_len"] > 0) {
        body = std.io.read_exact(std.io.stdin, request["body_len"]);
    }
    let req = {
        "method": request["params"][0],
        "path": request["params"][1],
        "headers": request["params"][2],
        "body": body,
        "http_major": 0,
        "http_minor": 0,
        "keep_alive": false,
        "remote_addr": null,
        "remote_port": 0
    };
    if ((request["params"]).length() > 3) {
        req["http_major"] = request["params"][3];
    }
    if ((request["params"]).length() > 4) {
        req["http_minor"] = request["params"][4];
    }
    if ((request["params"]).length() > 5) {
        req["keep_alive"] = request["params"][5];
    }
    if ((request["params"]).length() > 6) {
        req["remote_addr"] = request["params"][6];
    }
    if ((request["params"]).length() > 7) {
        req["remote_port"] = request["params"][7];
    }
    if ((request["params"]).length() > 8 &&
        std.type.kind_of(request["params"][8]) == "dict") {
        let context = request["params"][8];
        for (let key in std.dict.keys(context)) {
            req[key] = context[key];
        }
    }
    let future = pool.submit(req);
    let result = future.wait();
    if (result["ok"]) {
        let response = result["value"];
        let body_value = response["body"];
        let response_body = std.bytes.from_string("");
        if (std.type.name(body_value) == "bytes") {
            response_body = body_value;
        } else if (body_value != null) {
            response_body = std.bytes.from_string(str(body_value));
        }
        let reply = {"id": request["id"], "ok": true,
                     "result": {"status": response["status"],
                                "headers": response["headers"]},
                     "body_len": (response_body).length()};
        std.io.write_all(std.io.stdout,
            std.bytes.from_string(std.json.stringify(reply) + "\n"));
        std.io.write_all(std.io.stdout, response_body);
        std.io.flush(std.io.stdout);
    } else {
        let error_text = "worker handler failed";
        if (result["error"] != null) {
            error_text = str(result["error"]);
        }
        let reply = {"id": request["id"], "ok": false,
                     "error": error_text};
        std.io.write_all(std.io.stdout,
            std.bytes.from_string(std.json.stringify(reply) + "\n"));
        std.io.flush(std.io.stdout);
    }
}
)";
    const std::string script_marker = "@SCRIPT@";
    const std::string entry_marker = "@ENTRY@";
    auto replace_all = [&source](const std::string &marker,
                                 const std::string &value) {
        size_t pos = 0;
        while ((pos = source.find(marker, pos)) != std::string::npos) {
            source.replace(pos, marker.size(), value);
            pos += value.size();
        }
    };
    replace_all(script_marker, escape_ski_string(script));
    replace_all(entry_marker, escape_ski_string(entry));
    return source;
}

bool write_worker_bootstrap(const std::string &source, std::string &path,
                            std::string &error) {
    std::string directory;
    if (!platform_get_env("TEMP", directory) &&
        !platform_get_env("TMPDIR", directory))
        directory = ".";
    static std::atomic<unsigned long long> counter{0};
    unsigned long long serial = counter.fetch_add(1);
    unsigned long long stamp =
        (unsigned long long)std::chrono::steady_clock::now()
            .time_since_epoch()
            .count();
    path = directory + "/ski-http-worker-" + std::to_string(stamp) +
           "-" + std::to_string(serial) + ".ski";
    if (!platform_write_file(path, source, false, error))
        return false;
    return true;
}

std::string http_server_escape_ski_string(const std::string &text) {
    return escape_ski_string(text);
}

std::string http_server_make_worker_bootstrap(const std::string &script,
                                              const std::string &entry) {
    return make_worker_bootstrap(script, entry);
}

bool http_server_write_worker_bootstrap(const std::string &source,
                                        std::string &path,
                                        std::string &error) {
    return write_worker_bootstrap(source, path, error);
}
