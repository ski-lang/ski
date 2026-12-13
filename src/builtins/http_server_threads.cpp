#include "http_server_internal.h"
#include "builtins_support.h"

#include "builtins_internal.h"
#include "fs_api.h"
#include "net_internal.h"
#include "path.h"
#include "path_option.h"
#include "platform.h"
#include "runtime_context.h"
#include "thread_channel.h"
#include "runtime_state.h"
#include "worker_pool.h"

#include <atomic>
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

