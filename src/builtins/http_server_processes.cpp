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
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;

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


process_server_state::~process_server_state() {
    if (shared)
        shared->stopping.store(true);
    process_server_stop_children(this, false);
    process_server_close_pool(this);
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



#if SKI_HAS_REUSE_PORT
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
#endif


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

