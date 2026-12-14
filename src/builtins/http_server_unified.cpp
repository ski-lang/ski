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
using ski::builtins_internal::free_args;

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
    std::vector<value_t *> call_args;
    call_args.reserve(args.size());
    for (value_t *arg : args)
        call_args.push_back(dupval(arg));
    value_t *result = ski_call_function(fn, std::move(call_args));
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
