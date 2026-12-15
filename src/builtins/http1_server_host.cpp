#include "http1_server_host.h"
#include "builtins_support.h"

#include "builtin_ids.h"
#include "builtins_io.h"
#include "event_loop.h"
#include "fiber.h"
#include "http.h"
#include "http1_client_util.h"
#include "http1_message.h"
#include "http_body.h"
#include "http1_client_async.h"
#include "http_response.h"
#include "http1_server_io.h"
#include "http_async.h"
#include "http_header.h"
#include "http_enum.h"
#include "http_message.h"
#include "io_options.h"
#include "net.h"
#include "net_internal.h"
#include "runtime_state.h"
#include "gc.h"
#include "scopestack.h"
#include "symbol.h"
#include "task.h"
#include "text_internal.h"
#include "tls_server_options.h"
#include "valuetype.h"
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif
#ifdef SKI_ENABLE_HTTP2
#include "http2.h"
#endif

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ski {
namespace http_internal {

using tls_sni_cert = ski_tls_server_options::sni_cert;

namespace {

using ski::builtins_internal::close_socket;
using ski::builtins_internal::free_args;

using ski::builtins_internal::call_net;

#ifdef SKI_ENABLE_TLS
using ski::builtins_internal::call_tls;
#endif

using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;
} // namespace

bool http_force_stopping(const http_server_state *state) {
    return state && state->force_stop && state->force_stop->load();
}

void http_close_tracked_connections(
    const std::shared_ptr<http_server_state> &state) {
    if (!state || !state->tracked_connections)
        return;
    std::vector<value_t *> streams;
    {
        std::lock_guard<std::mutex> lock(
            state->tracked_connections->mutex);
        streams = state->tracked_connections->streams;
    }
    for (value_t *stream : streams)
        close_socket(stream);
}

void handle_http_server_connection(value_t *stream, value_t *handler,
                                   http_server_state *state) {
    gc_root_scope roots(active_scope_context());
    roots.add(stream);
    roots.add(handler);
    if (state)
        roots.add(state->on_request_body);
    bool connection_open = true;
    long long connection_requests = 0;
    std::chrono::steady_clock::time_point last_activity =
        std::chrono::steady_clock::now();
    while (connection_open && !state->shared->stopping.load() &&
           !http_force_stopping(state) &&
           (state->max_requests == 0 ||
            state->shared->served.load() < state->max_requests)) {
        if (!g_package_loading)
            gc_safepoint(active_scope_context());
        http1::message message;
        std::shared_ptr<http1_pull_body> pull_body;
        bool clean_eof = false;
        bool timed_out = false;
        bool ok = false;
        long long read_timeout = 100;
        if (state->idle_timeout_ms != 0)
            read_timeout = std::min<long long>(
                read_timeout, state->idle_timeout_ms);
        {
            eval_capture_snapshot snapshot;
            eval_capture_begin(snapshot);
            if (state->stream_request_body) {
                http1::parser_options options;
                options.max_body_bytes = state->max_body_bytes;
                options.max_header_bytes = state->max_header_bytes;
                options.max_headers = state->max_headers;
                ok = read_request_headers_async(
                    stream, read_timeout, message, pull_body, &clean_eof,
                    options);
            } else {
                ok = read_message_async(
                    stream, true, read_timeout, message,
                    state->on_request_body, state->max_body_bytes,
                    &clean_eof, state->max_header_bytes,
                    state->max_headers);
            }
            eval_capture_result captured = eval_capture_end(snapshot);
            if (!ok) {
                std::string text;
                if (captured.error && captured.error->type == T_error)
                    text = ((error_value_t *)captured.error)->message;
                freeval(captured.error);
                if (text.find("timed out") != std::string::npos)
                    timed_out = true;
                else if (!text.empty())
                    yyerror("std.server: %s", text.c_str());
            }
        }
        if (timed_out) {
            if (state->shared->stopping.load() ||
                http_force_stopping(state))
                break;
            if (state->idle_timeout_ms != 0 &&
                std::chrono::steady_clock::now() - last_activity >=
                    std::chrono::milliseconds(state->idle_timeout_ms))
                break;
            continue;
        }
        if (clean_eof || !ok)
            break;

        long long ticket = state->shared->claimed.fetch_add(1) + 1;
        if (state->max_requests != 0 && ticket > state->max_requests) {
            state->shared->stopping.store(true);
            std::string error;
            value_t *headers = (value_t *)newdictval();
            std::string text = build_response(
                503, headers, "server is shutting down", false, error, false);
            freeval(headers);
            if (!text.empty())
                write_stream_data(stream, text, 0, true);
            connection_open = false;
            break;
        }

        last_activity = std::chrono::steady_clock::now();
        state->shared->served.fetch_add(1);
        ++connection_requests;
        if (state->max_requests != 0 &&
            state->shared->served.load() >= state->max_requests)
            state->shared->stopping.store(true);

        value_t *request = state->stream_request_body
                               ? make_pull_request(stream, message, pull_body)
                               : make_request(stream, message);
        if (!request) {
            connection_open = false;
            break;
        }
        std::string request_id;
        value_t *request_id_value = dict_get(request, "request_id");
        if (request_id_value && request_id_value->type == T_string)
            request_id = ((string_value_t *)request_id_value)->value;
        std::string trace_id;
        value_t *trace_id_value = dict_get(request, "trace_id");
        if (trace_id_value && trace_id_value->type == T_string)
            trace_id = ((string_value_t *)trace_id_value)->value;
        value_t *response =
            ski_call_function(handler, std::vector<value_t *>{request});
        if (response && is_task_value(response)) {
            bool handler_timed_out = false;
            response = await_task_value_timeout(
                response, state->handler_timeout_ms, handler_timed_out);
            if (handler_timed_out)
                response = json_error_response(
                    504, "timeout", "handler timed out", request_id);
        }
        if (!response) {
            response = json_error_response(
                500, "internal_error", "handler failed", request_id);
            if (!response) {
                connection_open = false;
                break;
            }
        }
        if (response->type != T_dict) {
            freeval(response);
            response = json_error_response(
                500, "internal_error",
                "handler must return a response dict", request_id);
            if (!response) {
                connection_open = false;
                break;
            }
        }

        value_t *status_value = dict_get(response, "status");
        if (!status_value || status_value->type != T_int) {
            yyerror("std.server response status must be an integer");
            freeval(response);
            connection_open = false;
            break;
        }
        long long status = ((int_value_t *)status_value)->value;
        if (status < 100 || status > 999) {
            yyerror("std.server response status is invalid");
            freeval(response);
            connection_open = false;
            break;
        }
        if (status == 101) {
            /* The handler already wrote the switching-protocols response. */
            freeval(response);
            connection_open = false;
            break;
        }
        value_t *headers = dict_get(response, "headers");
        if (headers && headers->type != T_dict &&
            headers->type != T_null) {
            yyerror("std.server response headers must be a dict");
            freeval(response);
            connection_open = false;
            break;
        }
        if (!headers || headers->type == T_null) {
            headers = (value_t *)newdictval();
            dict_set(response, "headers", headers);
        }
        if (!request_id.empty() &&
            !header_exists(headers, "X-Request-Id"))
            dict_set(headers, "X-Request-Id",
                     newstrval(request_id.c_str()));
        if (!trace_id.empty() &&
            !header_exists(headers, "X-Trace-Id")) {
            dict_set(headers, "X-Trace-Id",
                     newstrval(trace_id.c_str()));
        }
        std::string body;
        generator_ptr body_generator;
        bool chunked = false;
        std::string body_file_path;
        std::size_t body_file_offset = 0;
        std::size_t body_file_length = 0;
        bool has_body_file = false;
        value_t *body_file_value = dict_get(response, "body_file");
        if (body_file_value && body_file_value->type != T_null) {
            value_t *path_value =
                body_file_value->type == T_dict
                    ? dict_get(body_file_value, "path")
                    : NULL;
            value_t *length_value =
                body_file_value->type == T_dict
                    ? dict_get(body_file_value, "length")
                    : NULL;
            value_t *offset_value =
                body_file_value->type == T_dict
                    ? dict_get(body_file_value, "offset")
                    : NULL;
            if (!path_value || path_value->type != T_string ||
                !length_value || length_value->type != T_int ||
                ((int_value_t *)length_value)->value < 0 ||
                (offset_value &&
                 (offset_value->type != T_int ||
                  ((int_value_t *)offset_value)->value < 0))) {
                yyerror("std.server: body_file expects "
                        "{path, length[, offset]}");
                freeval(response);
                connection_open = false;
                break;
            }
            body_file_path = ((string_value_t *)path_value)->value;
            body_file_length =
                (std::size_t)((int_value_t *)length_value)->value;
            if (offset_value)
                body_file_offset =
                    (std::size_t)((int_value_t *)offset_value)->value;
            has_body_file = true;
        }
        value_t *body_stream_value = dict_get(response, "body_stream");
        if (has_body_file) {
            if (body_stream_value && body_stream_value->type != T_null) {
                yyerror("std.server: body_file and body_stream cannot both "
                        "be set");
                freeval(response);
                connection_open = false;
                break;
            }
            if (!body_value(dict_get(response, "body"), body,
                            "std.server")) {
                freeval(response);
                connection_open = false;
                break;
            }
            if (!body.empty()) {
                yyerror("std.server: body and body_file cannot both "
                        "be set");
                freeval(response);
                connection_open = false;
                break;
            }
            if (header_exists(headers, "Transfer-Encoding")) {
                yyerror("std.server: body_file cannot use "
                        "Transfer-Encoding");
                freeval(response);
                connection_open = false;
                break;
            }
            if (!header_exists(headers, "Content-Length"))
                dict_set(headers, "Content-Length",
                         newstrval(std::to_string(body_file_length).c_str()));
        } else if (body_stream_value && body_stream_value->type != T_null) {
            if (!fiber_is_generator(body_stream_value) ||
                !get_generator_value(body_stream_value, body_generator)) {
                freeval(response);
                connection_open = false;
                break;
            }
            if (!body_value(dict_get(response, "body"), body,
                            "std.server")) {
                freeval(response);
                connection_open = false;
                break;
            }
            if (!body.empty()) {
                yyerror("std.server: body and body_stream cannot both "
                        "be set");
                freeval(response);
                connection_open = false;
                break;
            }
            chunked = true;
        } else if (!body_value(dict_get(response, "body"), body,
                               "std.server")) {
            freeval(response);
            connection_open = false;
            break;
        }

        bool keep_alive =
            message.keep_alive && !headers_request_close(headers);
        if (state->stream_request_body &&
            (!pull_body || !pull_body->complete))
            keep_alive = false;
        if (state->max_requests != 0 &&
            state->shared->served.load() >= state->max_requests)
            keep_alive = false;
        if (state->max_per_connection != 0 &&
            connection_requests >= state->max_per_connection)
            keep_alive = false;

        std::string error;
        std::string response_text = build_response(
            (int)status, headers, body, keep_alive, error, chunked);
        if (response_text.empty()) {
            yyerror("std.server: %s", error.c_str());
            freeval(response);
            connection_open = false;
            break;
        }
        freeval(response);

        if (!write_stream_data(stream, response_text, 0, true)) {
            connection_open = false;
            break;
        }
        if (has_body_file && message.method != "HEAD" &&
            !send_file_body(stream, body_file_path, body_file_offset,
                            body_file_length, 30000)) {
            connection_open = false;
            break;
        }
        if (chunked &&
            !write_chunked_body(stream, body_generator, 0, true)) {
            connection_open = false;
            break;
        }
        if (state->stream_request_body && !keep_alive && pull_body)
            drain_http1_pull_body(pull_body);
        if (!keep_alive)
            connection_open = false;
    }
    close_socket(stream);
    roots.reset();
    freeval(stream);
}

using http_connection_fn = std::function<void(
    value_t *, value_t *, http_server_state *)>;

/* Protocol is selected below the server model: every model funnels its
 * connections through the same accept loop and this selector. */
static bool protocol_uses_http2(const http_server_state *state) {
#ifdef SKI_ENABLE_HTTP2
    return state && state->http2_enabled && state->protocol != "http1";
#else
    (void)state;
    return false;
#endif
}

static void serve_http2_connection(value_t *stream, value_t *handler,
                                   http_server_state *state) {
#ifdef SKI_ENABLE_HTTP2
    h2_connection_config config;
    config.max_requests = state->max_requests;
    config.max_per_connection = state->max_per_connection;
    config.idle_timeout_ms = state->idle_timeout_ms;
    config.max_body_bytes = state->max_body_bytes;
    config.handler_timeout_ms = state->handler_timeout_ms;
    config.stream_request_body = state->stream_request_body;
    config.on_request_body = state->on_request_body;
    config.max_concurrent_streams = state->h2_max_concurrent_streams;
    http2_serve_connection(stream, handler, config, state->shared);
#else
    (void)stream;
    (void)handler;
    (void)state;
#endif
}

http_protocol_config make_http_protocol_config(
    http_server_state *state, bool tls) {
    http_protocol_config result;
    const bool h2 = protocol_uses_http2(state);
    const bool force_h2 = h2 && state->protocol == "http2";
    if (!tls) {
#ifdef SKI_ENABLE_HTTP2
        if (h2) {
            result.connection = [force_h2](value_t *stream, value_t *handler,
                                           http_server_state *st) {
                bool use_h2 = false;
                {
                    static const std::string preface =
                        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
                    std::string peeked;
                    for (int attempt = 0; attempt < 50; ++attempt) {
                        std::string chunk;
                        if (!net_peek(stream, chunk, preface.size(), 50))
                            break;
                        if (chunk.size() > preface.size())
                            chunk.resize(preface.size());
                        peeked = std::move(chunk);
                        if (!preface.starts_with(peeked))
                            break;
                        if (peeked.size() == preface.size()) {
                            use_h2 = true;
                            break;
                        }
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(1));
                    }
                }
                if (use_h2 || force_h2)
                    serve_http2_connection(stream, handler, st);
                else
                    handle_http_server_connection(stream, handler, st);
            };
        }
#endif
        return result;
    }

    result.alpn.push_back("http/1.1");
    if (h2) {
        if (force_h2)
            result.alpn.assign(1, "h2");
        else
            result.alpn.insert(result.alpn.begin(), "h2");
#ifdef SKI_ENABLE_HTTP2
        result.connection = [force_h2](value_t *stream, value_t *handler,
                                       http_server_state *st) {
            std::string negotiated;
#ifdef SKI_ENABLE_TLS
            value_t *selected = call_tls(B_tls_alpn, {dupval(stream)});
            if (selected && selected->type == T_string)
                negotiated = ((string_value_t *)selected)->value;
            freeval(selected);
#endif
            if (negotiated == "h2") {
                serve_http2_connection(stream, handler, st);
                return;
            }
            if (force_h2) {
                close_socket(stream);
                freeval(stream);
                return;
            }
            handle_http_server_connection(stream, handler, st);
        };
#endif
    }
    return result;
}

std::string read_protocol_option(value_t *options, value_t *server,
                                        const std::string &fallback) {
    value_t *value = options ? dict_get(options, "protocol") : nullptr;
    if (!value)
        value = server ? dict_get(server, "protocol") : nullptr;
    if (!value)
        return fallback;
    std::string protocol;
    if (!http_protocol_name_from_enum(value, protocol)) {
        yyerror("protocol must be std.http.Protocol");
        return {};
    }
    return protocol;
}

using server_connection_fn =
    std::function<void(value_t *, http_server_state *)>;

struct server_host_config {
    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    std::vector<std::string> alpn;
    std::vector<tls_sni_cert> sni_certs;
    std::vector<value_t *> adapter_roots;
    server_connection_fn connection;
};

task_ptr start_server_host(value_t *socket,
                           std::shared_ptr<http_server_state> state,
                           server_host_config config) {
    value_t *socket_copy = dupval(socket);
    task_ptr server_task = fiber_start_async(
        [socket_copy, state, config]() mutable {
        /*
         * The server task owns the handler outside any interpreter frame.
         * Root it (and the body callback) for the task lifetime so a cycle
         * collection between requests cannot clear their captured scopes.
         */
        gc_root_scope roots(active_scope_context());
        for (value_t *root : config.adapter_roots)
            roots.add(root);
        roots.add(state->on_request_body);
        std::vector<task_ptr> connections;
        bool listener_closed = false;
        auto close_listener = [&listener_closed, socket_copy, state]() {
            state->shared->stopping.store(true);
            if (listener_closed)
                return;
            listener_closed = true;
            /* Stop accepting immediately so the kernel does not queue new
             * connections while in-flight requests drain. */
            close_socket(socket_copy);
        };
        auto pending_connections = [&connections]() -> std::size_t {
            std::size_t pending = 0;
            for (const task_ptr &task : connections)
                if (task_get_state(task) == TASK_STATE_PENDING)
                    ++pending;
            return pending;
        };
        auto wait_one_connection = [&connections](long long timeout_ms) -> bool {
            for (const task_ptr &task : connections) {
                if (task_get_state(task) != TASK_STATE_PENDING)
                    continue;
                return await_task_timeout(task, timeout_ms);
            }
            return true;
        };
        auto reserve_connection = [state]() -> bool {
            if (state->max_connections <= 0)
                return true;
            long long active =
                state->shared->active_connections.load();
            while (active < state->max_connections) {
                if (state->shared->active_connections
                        .compare_exchange_weak(active, active + 1))
                    return true;
            }
            return false;
        };
        auto release_connection = [state]() {
            if (state->max_connections > 0)
                state->shared->active_connections.fetch_sub(1);
        };
        for (;;) {
            if (state->shared->stopping.load() || drain_requested()) {
                close_listener();
                break;
            }
            if (state->max_requests != 0 &&
                state->shared->served.load() >= state->max_requests) {
                close_listener();
                break;
            }
            for (size_t i = 0; i < connections.size();) {
                if (task_get_state(connections[i]) != TASK_STATE_PENDING)
                    connections.erase(connections.begin()
                                      + (std::ptrdiff_t)i);
                else
                    ++i;
            }

            std::vector<value_t *> accept_args;
            accept_args.push_back(dupval(socket_copy));
            accept_args.push_back(newintval(50));
            value_t *accept_async =
                call_net(B_net_tcp_accept_async, accept_args);
            if (!accept_async) {
                break;
            }

            eval_capture_snapshot snapshot;
            eval_capture_begin(snapshot);
            value_t *client = await_task_value(accept_async);
            eval_capture_result captured = eval_capture_end(snapshot);
            if (!client) {
                bool timed_out = false;
                if (captured.failed && captured.error &&
                    captured.error->type == T_error) {
                    std::string message =
                        ((error_value_t *)captured.error)->message;
                    timed_out =
                        message.find("timed out") != std::string::npos;
                }
                const bool stopping = listener_closed ||
                                      drain_requested() ||
                                      state->shared->stopping.load();
                if (timed_out) {
                    freeval(captured.error);
                    if (stopping) {
                        close_listener();
                        break;
                    }
                    continue;
                }
                if (captured.failed && captured.error && !stopping)
                    eval_raise(captured.error);
                else
                    freeval(captured.error);
                break;
            }
            freeval(captured.error);

            if (drain_requested() ||
                state->shared->stopping.load()) {
                close_socket(client);
                freeval(client);
                close_listener();
                break;
            }

            value_t *stream = client;
            if (!config.cert_file.empty()) {
#ifdef SKI_ENABLE_TLS
                std::vector<value_t *> tls_args;
                tls_args.push_back(dupval(client));
                tls_args.push_back(newstrval(config.cert_file.c_str()));
                tls_args.push_back(newstrval(config.key_file.c_str()));
                if (!config.alpn.empty() || !config.client_ca_file.empty() ||
                    !config.client_auth.empty() || !config.sni_certs.empty()) {
                    value_t *options = (value_t *)newdictval();
                    if (!config.alpn.empty()) {
                        value_t *protocols = (value_t *)newlistval();
                        for (const std::string &protocol : config.alpn)
                            ((list_value_t *)protocols)
                                ->payload->items.push_back(
                                    newstrval(protocol.c_str()));
                        dict_set(options, "alpn", protocols);
                    }
                    if (!config.client_ca_file.empty())
                        dict_set(options, "client_ca_path",
                                 newstrval(config.client_ca_file.c_str()));
                    if (!config.client_auth.empty()) {
                        value_t *mode =
                            ski_tls_server_options::client_auth_value(
                                config.client_auth);
                        if (mode)
                            dict_set(options, "client_auth", mode);
                    }
                    if (!config.sni_certs.empty())
                        dict_set(options, "certs",
                                 tls_certs_value(config.sni_certs));
                    tls_args.push_back(options);
                }
                stream = call_tls(B_tls_server, tls_args);
                if (!stream) {
                    close_socket(client);
                    freeval(client);
                    continue;
                }
                freeval(client);
#else
                yyerror("std.server: TLS is disabled");
                close_socket(client);
                freeval(client);
                continue;
#endif
            }

            bool reserved = false;
            if (state->max_connections > 0) {
                while (!reserved) {
                    if (state->shared->stopping.load() ||
                        drain_requested())
                        break;
                    reserved = reserve_connection();
                    if (!reserved) {
                        value_t *sleep_task = call_task_builtin(
                            B_task_sleep, {newintval(20)});
                        value_t *slept = await_task_value(sleep_task);
                        freeval(slept);
                    }
                }
            } else {
                reserved = true;
            }
            if (!reserved) {
                close_socket(stream);
                freeval(stream);
                continue;
            }

            task_ptr connection_task = fiber_start_async(
                [stream, state, connection = config.connection]() {
                struct connection_guard {
                    std::shared_ptr<http_server_state> state;
                    ~connection_guard() {
                        if (state && state->max_connections > 0)
                            state->shared->active_connections.fetch_sub(1);
                    }
                } guard{state};
                struct tracking_guard {
                    std::shared_ptr<http_connection_registry> registry;
                    value_t *tracked = nullptr;
                    ~tracking_guard() {
                        if (!registry || !tracked)
                            return;
                        {
                            std::lock_guard<std::mutex> lock(
                                registry->mutex);
                            auto &streams = registry->streams;
                            auto it = std::find(streams.begin(),
                                                streams.end(), tracked);
                            if (it != streams.end())
                                streams.erase(it);
                        }
                        freeval(tracked);
                    }
                } tracking{state->tracked_connections, nullptr};
                if (tracking.registry) {
                    tracking.tracked = dupval(stream);
                    std::lock_guard<std::mutex> lock(
                        tracking.registry->mutex);
                    tracking.registry->streams.push_back(tracking.tracked);
                }
                if (connection)
                    connection(stream, state.get());
                else {
                    close_socket(stream);
                    freeval(stream);
                }
                return (value_t *)NULL;
            });
            if (!connection_task) {
                close_socket(stream);
                freeval(stream);
                release_connection();
                break;
            }
            connections.push_back(connection_task);
        }

        close_listener();

        /* Drain accepted connections, bounded by the SIGTERM deadline when
         * one is configured. */
        while (pending_connections() != 0) {
            long long remaining = drain_requested() ? drain_remaining_ms() : -1;
            if (drain_requested() && remaining == 0)
                break;
            if (!wait_one_connection(remaining))
                break;
        }

        if (pending_connections() != 0) {
            /* Deadline (or interrupt) hit: close live sockets, cancel the
             * connection tasks and give them a short grace period. */
            state->force_stop->store(true);
            http_close_tracked_connections(state);
            for (const task_ptr &task : connections) {
                if (task_get_state(task) != TASK_STATE_PENDING)
                    continue;
                std::vector<value_t *> cancel_args;
                cancel_args.push_back(new_task_value(task));
                value_t *cancelled =
                    call_task_builtin(B_task_cancel, cancel_args);
                freeval(cancel_args[0]);
                freeval(cancelled);
            }
            for (const task_ptr &task : connections) {
                if (task_get_state(task) != TASK_STATE_PENDING)
                    continue;
                await_task_timeout(task, 100);
            }
        }
        connections.clear();
        roots.reset();
        freeval(socket_copy);
        for (value_t *root : config.adapter_roots)
            freeval(root);
        return newintval(state->shared->served.load());
    });
    if (!server_task) {
        freeval(socket_copy);
        for (value_t *root : config.adapter_roots)
            freeval(root);
    }
    return server_task;
}

task_ptr start_http_server(value_t *socket, value_t *handler,
                           std::shared_ptr<http_server_state> state,
                           const std::string &cert_file,
                           const std::string &key_file,
                           const std::string &client_ca_file,
                           const std::string &client_auth,
                           const std::vector<std::string> &alpn,
                           const std::vector<tls_sni_cert> &sni_certs,
                           const http_connection_fn &connection_fn) {
    value_t *handler_copy = dupval(handler);
    server_host_config config;
    config.cert_file = cert_file;
    config.key_file = key_file;
    config.client_ca_file = client_ca_file;
    config.client_auth = client_auth;
    config.alpn = alpn;
    config.sni_certs = sni_certs;
    config.adapter_roots.push_back(handler_copy);
    http_connection_fn protocol_connection = connection_fn;
    config.connection =
        [handler_copy, protocol_connection](value_t *stream,
                                            http_server_state *host_state) {
            if (protocol_connection)
                protocol_connection(stream, handler_copy, host_state);
            else
                handle_http_server_connection(stream, handler_copy,
                                              host_state);
        };
    return start_server_host(socket, std::move(state), std::move(config));
}


} // namespace http_internal
} // namespace ski
