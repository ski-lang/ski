#include "http2_internal.h"

namespace ski {
namespace http2_internal {

using ski::builtins_internal::free_args;
using ski::builtins_internal::call_net;
using ski::builtins_internal::call_io;
#ifdef SKI_ENABLE_TLS
using ski::builtins_internal::call_tls;
#endif
using ski::builtins_internal::close_socket;
using ski::builtins_internal::dict_set;
using ski::builtins_internal::dict_get;
using ski::builtins_internal::lower_ascii;

struct h2_pull_body : request_body {
    std::shared_ptr<h2_connection::server_request> request;

    explicit h2_pull_body(
        std::shared_ptr<h2_connection::server_request> request_)
        : request(std::move(request_)) {}

    bool next(value_t *&value, bool &done) override {
        done = false;
        while (request->body_chunks.empty()) {
            if (request->body_failed) {
                yyerror("std.http.serve: %s",
                        request->body_error.c_str());
                return false;
            }
            if (request->complete) {
                done = true;
                value = newnull();
                return true;
            }
            task_ptr waiter = task_create();
            request->body_waiter = waiter;
            value_t *woken = fiber_await_task(waiter);
            if (request->body_waiter == waiter)
                request->body_waiter.reset();
            if (!woken)
                return false;
            freeval(woken);
        }
        value = newbytesval(std::move(request->body_chunks.front()));
        request->body_chunks.pop_front();
        return true;
    }
};

value_t *make_request(
    const std::shared_ptr<h2_connection::server_request> &request,
    value_t *stream, long long connection_id, bool stream_request_body) {
    value_t *object = (value_t *)newdictval();
    dict_set(object, "method", newstrval(request->method.c_str()));
    dict_set(object, "scheme", newstrval(request->scheme.c_str()));
    dict_set(object, "authority", newstrval(request->authority.c_str()));
    dict_set(object, "headers", headers_dict(request->headers));
    dict_set(object, "body", newbytesval(request->body));
    dict_set(object, "http_major", newintval(2));
    dict_set(object, "http_minor", newintval(0));
    dict_set(object, "socket", dupval(stream));
    dict_set(object, "connection_id", newintval(connection_id));

    value_t *header_values = new_header_values_dict();
    for (const header_pair &header : request->headers)
        header_values_add(header_values, header.name, header.value);
    value_t *peer = call_net(B_net_tcp_peer_addr, {dupval(stream)});
    if (peer && peer->type == T_dict) {
        value_t *address = dict_get(peer, "address");
        value_t *port = dict_get(peer, "port");
        if (address)
            dict_set(object, "remote_addr", dupval(address));
        if (port)
            dict_set(object, "remote_port", dupval(port));
    }
    freeval(peer);
    add_request_context(object, request->path, header_values);
    value_t *request_id = dict_get(object, "request_id");
    if (request_id && request_id->type == T_string)
        request->request_id = ((string_value_t *)request_id)->value;
    value_t *trace_id = dict_get(object, "trace_id");
    if (trace_id && trace_id->type == T_string)
        request->trace_id = ((string_value_t *)trace_id)->value;
    freeval(header_values);

    if (stream_request_body) {
        dict_set(object, "body_reader",
                 new_request_body_value(
                     std::make_shared<h2_pull_body>(request)));
    }
    return object;
}

bool feed_chunk(h2_connection &connection, value_t *chunk) {
    if (!chunk || chunk->type != T_bytes) {
        freeval(chunk);
        yyerror("std.http: read returned non-bytes");
        return false;
    }
    const std::string &data = ((bytes_value_t *)chunk)->value;
    ssize_t consumed = nghttp2_session_mem_recv(
        connection.session, (const uint8_t *)data.data(), data.size());
    freeval(chunk);
    if (consumed < 0) {
        yyerror("std.http: nghttp2 receive failed");
        return false;
    }
    return true;
}

bool submit_server_response(h2_connection &connection, int32_t stream_id,
                            value_t *response) {
    if (response->type != T_dict) {
        yyerror("std.http.serve handler must return a response dict");
        return false;
    }
    value_t *status_value = dict_get(response, "status");
    if (!status_value || status_value->type != T_int) {
        yyerror("std.http.serve response status must be an integer");
        return false;
    }
    long long status = ((int_value_t *)status_value)->value;
    if (status < 100 || status > 999) {
        yyerror("std.http.serve response status is invalid");
        return false;
    }
    value_t *headers = dict_get(response, "headers");
    if (headers && headers->type != T_dict && headers->type != T_null) {
        yyerror("std.http.serve response headers must be a dict");
        return false;
    }
    std::string body;
    generator_ptr body_generator;
    value_t *body_stream_value = dict_get(response, "body_stream");
    if (body_stream_value && body_stream_value->type != T_null) {
        if (!fiber_is_generator(body_stream_value) ||
            !get_generator_value(body_stream_value, body_generator))
            return false;
        if (!body_value(dict_get(response, "body"), body,
                        "std.http.serve"))
            return false;
        if (!body.empty()) {
            yyerror("std.http.serve: body and body_stream cannot both be "
                    "set");
            return false;
        }
    } else if (!body_value(dict_get(response, "body"), body,
                           "std.http.serve")) {
        return false;
    }

    std::shared_ptr<h2_connection::server_request> request_meta =
        server_request_at(&connection, stream_id);
    std::vector<header_pair> response_headers;
    header_pair status_header = {":status", std::to_string(status)};
    response_headers.push_back(status_header);
    bool has_request_id_header = false;
    bool has_trace_id_header = false;
    auto add_response_header = [&](const std::string &name,
                                   const std::string &value) {
        if (name.empty() || name[0] == ':') {
            yyerror("std.http.serve header names must not be pseudo "
                    "headers");
            return false;
        }
        std::string lower = lower_ascii(name);
        if (lower == "x-request-id")
            has_request_id_header = true;
        if (lower == "x-trace-id")
            has_trace_id_header = true;
        if (header_is_connection_specific(name))
            return true;
        header_pair pair;
        pair.name = lower;
        pair.value = value;
        response_headers.push_back(pair);
        return true;
    };
    if (headers && headers->type == T_dict) {
        dict_value_t *dict = (dict_value_t *)headers;
        for (size_t i = 0; i < dict->payload->items.size(); ++i) {
            value_t *key = dict->payload->items[i].first;
            value_t *value = dict->payload->items[i].second;
            if (key->type != T_string) {
                yyerror("std.http.serve header names must be strings");
                return false;
            }
            std::string name = ((string_value_t *)key)->value;
            if (value->type == T_string) {
                if (!add_response_header(
                        name, ((string_value_t *)value)->value))
                    return false;
                continue;
            }
            if (value->type == T_list) {
                list_value_t *list = (list_value_t *)value;
                for (value_t *item : list->payload->items) {
                    if (!item || item->type != T_string) {
                        yyerror("std.http.serve header list values must be "
                                "strings");
                        return false;
                    }
                    if (!add_response_header(
                            name, ((string_value_t *)item)->value))
                        return false;
                }
                continue;
            }
            yyerror("std.http.serve header names and values must be "
                    "strings or string lists");
            return false;
        }
    }
    if (!has_request_id_header && request_meta &&
        !request_meta->request_id.empty()) {
        header_pair pair;
        pair.name = "x-request-id";
        pair.value = request_meta->request_id;
        response_headers.push_back(pair);
    }
    if (!has_trace_id_header && request_meta &&
        !request_meta->trace_id.empty()) {
        header_pair pair;
        pair.name = "x-trace-id";
        pair.value = request_meta->trace_id;
        response_headers.push_back(pair);
    }

    std::vector<nghttp2_nv> nva;
    build_nv(response_headers, nva);

    nghttp2_data_provider provider;
    nghttp2_data_provider *provider_ptr = NULL;
    if (body_generator) {
        generator_state &state = connection.response_streams[stream_id];
        state.generator = body_generator;
        state.chunk.clear();
        state.offset = 0;
        provider.source.ptr = &state;
        provider.read_callback = generator_state_read_callback;
        provider_ptr = &provider;
    } else if (!body.empty()) {
        out_body &body_slot = connection.response_bodies[stream_id];
        body_slot.data = body;
        body_slot.offset = 0;
        provider.source.ptr = &body_slot;
        provider.read_callback = body_read_callback;
        provider_ptr = &provider;
    }
    int rv = nghttp2_submit_response(connection.session, stream_id,
                                     nva.data(), nva.size(), provider_ptr);
    if (rv != 0) {
        yyerror("std.http.serve: cannot submit response");
        return false;
    }
    std::shared_ptr<h2_connection::server_request> request =
        server_request_at(&connection, stream_id);
    if (request) {
        request->responded = true;
        if (!request->complete) {
            request->discard_body = true;
            request->body_chunks.clear();
        }
    }
    return true;
}


bool start_h2_handler_tasks(h2_connection &connection,
                            h2_server_state &state, value_t *handler,
                            value_t *stream, long long connection_id,
                            long long connection_requests,
                            bool &draining,
                            std::map<int32_t, task_ptr> &handler_tasks) {
    while (!draining && !connection.ready.empty()) {
        if (!state.shared && state.max_requests != 0 &&
            state.served_now() +
                    (long long)handler_tasks.size() >=
                state.max_requests) {
            draining = true;
            break;
        }
        if (state.max_per_connection != 0 &&
            connection_requests +
                    (long long)handler_tasks.size() >=
                state.max_per_connection) {
            draining = true;
            break;
        }
        int32_t stream_id = connection.ready.front();
        connection.ready.erase(connection.ready.begin());
        std::map<int32_t,
                 std::shared_ptr<h2_connection::server_request>>::
            iterator it = connection.requests.find(stream_id);
        if (it == connection.requests.end() || !it->second ||
            it->second->responded)
            continue;

        if (state.shared) {
            long long ticket =
                state.shared->claimed.fetch_add(1) + 1;
            if (state.max_requests != 0 &&
                ticket > state.max_requests) {
                state.request_stop();
                draining = true;
                value_t *response = (value_t *)newdictval();
                dict_set(response, "status", newintval(503));
                dict_set(response, "headers",
                         (value_t *)newdictval());
                dict_set(response, "body",
                         newbytesval("server is shutting down"));
                submit_server_response(connection, stream_id,
                                       response);
                freeval(response);
                continue;
            }
        }

        value_t *request = make_request(
            it->second, stream, connection_id,
            state.stream_request_body);
        if (!request) {
            connection.failure =
                "cannot create request handle";
            return false;
        }
        task_ptr handler_task = fiber_start_async(
            [handler, request]() {
            value_t *result =
                ski_call_function(handler,
                                std::vector<value_t *>{request});
            if (result && is_task_value(result))
                result = await_task_value(result);
            return result;
        });
        if (!handler_task) {
            freeval(request);
            connection.failure = "cannot start handler";
            return false;
        }
        it->second->handler_started =
            std::chrono::steady_clock::now();
        handler_tasks[stream_id] = handler_task;
    }
    return true;
}

bool poll_h2_handler_tasks(h2_connection &connection,
                           h2_server_state &state,
                           long long &connection_requests,
                           std::map<int32_t, task_ptr> &handler_tasks,
                           int32_t &last_served_stream_id,
                           bool &draining) {
    for (std::map<int32_t, task_ptr>::iterator it =
             handler_tasks.begin();
         it != handler_tasks.end();) {
        task_state_code handler_state =
            task_get_state(it->second);
        if (handler_state == TASK_STATE_PENDING) {
            int32_t pending_stream = it->first;
            std::shared_ptr<h2_connection::server_request> pending =
                server_request_at(&connection, pending_stream);
            if (state.handler_timeout_ms > 0 && pending &&
                std::chrono::steady_clock::now() -
                        pending->handler_started >=
                    std::chrono::milliseconds(
                        state.handler_timeout_ms)) {
                std::vector<value_t *> cancel_args;
                cancel_args.push_back(new_task_value(it->second));
                call_task_builtin(B_task_cancel, cancel_args);
                value_t *error_response = http_json_error_response(
                    504, "timeout", "handler timed out",
                    pending->request_id);
                bool ok = error_response &&
                          submit_server_response(
                              connection, pending_stream,
                              error_response);
                freeval(error_response);
                it = handler_tasks.erase(it);
                if (!ok) {
                    return false;
                }
                state.note_served();
                ++connection_requests;
                continue;
            }
            ++it;
            continue;
        }
        int32_t stream_id = it->first;
        if (handler_state != TASK_STATE_DONE) {
            std::shared_ptr<h2_connection::server_request> meta =
                server_request_at(&connection, stream_id);
            const std::string request_id =
                meta ? meta->request_id : std::string();
            value_t *error_response = http_json_error_response(
                500, "internal_error", "handler failed", request_id);
            bool ok = error_response &&
                      submit_server_response(connection, stream_id,
                                             error_response);
            freeval(error_response);
            it = handler_tasks.erase(it);
            if (!ok) {
                return false;
            }
            state.note_served();
            ++connection_requests;
            continue;
        }
        value_t *response = task_copy_result(it->second);
        bool ok = submit_server_response(connection, stream_id,
                                         response);
        freeval(response);
        it = handler_tasks.erase(it);
        if (!ok) {
            return false;
        }
        state.note_served();
        ++connection_requests;
        if (stream_id > last_served_stream_id)
            last_served_stream_id = stream_id;
        if (state.max_requests != 0 &&
            state.served_now() >= state.max_requests) {
            state.request_stop();
            draining = true;
        }
        if (state.max_per_connection != 0 &&
            connection_requests >=
                state.max_per_connection) {
            return false;
        }
    }
    return true;
}

void submit_h2_goaway(h2_connection &connection,
                      std::map<int32_t, task_ptr> &handler_tasks,
                      int32_t last_served_stream_id, bool &goaway_sent) {
    int32_t last_stream_id = last_served_stream_id;
    for (std::map<int32_t, task_ptr>::iterator it = handler_tasks.begin();
         it != handler_tasks.end(); ++it)
        if (it->first > last_stream_id)
            last_stream_id = it->first;
    nghttp2_submit_goaway(connection.session, NGHTTP2_FLAG_NONE,
                          last_stream_id, NGHTTP2_NO_ERROR, NULL, 0);
    goaway_sent = true;
}

void finish_h2_server_connection(
    h2_connection &connection, value_t *stream,
    std::map<int32_t, task_ptr> &handler_tasks, bool goaway_sent,
    int32_t last_served_stream_id) {
    for (std::map<int32_t, std::shared_ptr<h2_connection::server_request>>::
             iterator it = connection.requests.begin();
         it != connection.requests.end(); ++it) {
        if (it->second && !it->second->complete) {
            it->second->body_failed = true;
            it->second->body_error = "connection closed";
            wake_server_body(it->second);
        }
    }

    for (std::map<int32_t, task_ptr>::iterator it =
             handler_tasks.begin();
         it != handler_tasks.end(); ++it) {
        if (task_get_state(it->second) == TASK_STATE_PENDING) {
            std::vector<value_t *> cancel_args;
            cancel_args.push_back(new_task_value(it->second));
            value_t *cancelled =
                call_task_builtin(B_task_cancel, cancel_args);
            freeval(cancelled);
        }
    }
    handler_tasks.clear();

    if (!goaway_sent) {
        int32_t last_stream_id = last_served_stream_id;
        if (last_stream_id == 0)
            last_stream_id =
                nghttp2_session_get_last_proc_stream_id(
                    connection.session);
        nghttp2_submit_goaway(connection.session, NGHTTP2_FLAG_NONE,
                              last_stream_id, NGHTTP2_NO_ERROR, NULL,
                              0);
    }
    nghttp2_session_send(connection.session);
    nghttp2_session_del(connection.session);
    close_socket(stream);
    freeval(stream);
}

void handle_h2_server_connection(value_t *stream, long long connection_id,
                                 value_t *handler,
                                 h2_server_state *state) {
        gc_root_scope roots(active_scope_context());
        roots.add(stream);
        roots.add(handler);
        if (state)
            roots.add(state->on_request_body);
        h2_connection connection;
        connection.stream = stream;
        connection.async = true;
        connection.timeout_ms = 0;
        connection.max_body_bytes = state->max_body_bytes;
        connection.on_request_body = state->on_request_body;
        connection.stream_request_body = state->stream_request_body;

        nghttp2_session_callbacks *callbacks = NULL;
        if (nghttp2_session_callbacks_new(&callbacks) != 0) {
            close_socket(stream);
            freeval(stream);
            return;
        }
        setup_callbacks(callbacks, false);
        int rv = nghttp2_session_server_new(&connection.session, callbacks,
                                            &connection);
        nghttp2_session_callbacks_del(callbacks);
        if (rv != 0) {
            close_socket(stream);
            freeval(stream);
            return;
        }
        nghttp2_submit_settings(
            connection.session, NGHTTP2_FLAG_NONE,
            state->settings.empty() ? NULL : state->settings.data(),
            state->settings.size());

        bool connection_open = true;
        bool draining = false;
        bool goaway_sent = false;
        int32_t last_served_stream_id = 0;
        long long connection_requests = 0;
        std::map<int32_t, task_ptr> handler_tasks;
        std::chrono::steady_clock::time_point last_activity =
            std::chrono::steady_clock::now();
        while (connection_open) {
            if (!g_package_loading)
                gc_safepoint(active_scope_context());
            if (!draining &&
                (state->stopping_now() || drain_requested() ||
                 (state->max_requests != 0 &&
                  state->served_now() >= state->max_requests)))
                draining = true;

            rv = nghttp2_session_send(connection.session);
            if (rv != 0) {
                connection.failure = "nghttp2 send failed";
                connection_open = false;
                break;
            }

            if (!start_h2_handler_tasks(
                    connection, *state, handler, stream, connection_id,
                    connection_requests, draining, handler_tasks)) {
                connection_open = false;
                break;
            }

            if (!connection_open)
                break;

            if (draining && !goaway_sent)
                submit_h2_goaway(connection, handler_tasks,
                                 last_served_stream_id, goaway_sent);

            if (!poll_h2_handler_tasks(connection, *state,
                                       connection_requests, handler_tasks,
                                       last_served_stream_id, draining)) {
                connection_open = false;
                break;
            }

            if (!connection_open)
                break;

            rv = nghttp2_session_send(connection.session);
            if (rv != 0)
                break;

            if (draining && handler_tasks.empty() &&
                connection.requests.empty() &&
                connection.response_bodies.empty() &&
                connection.response_streams.empty())
                break;

            /* A SIGTERM drain deadline closes lingering HTTP/2 connections
             * (streams, SSE, WebSocket) instead of waiting forever. */
            if (draining && drain_requested() && drain_expired())
                break;

            long long read_timeout = 100;
            if (!handler_tasks.empty() || draining)
                read_timeout = 20;
            if (state->idle_timeout_ms != 0)
                read_timeout = std::min<long long>(
                    read_timeout, state->idle_timeout_ms);
            connection.timeout_ms = read_timeout;

            bool timed_out = false;
            value_t *chunk = NULL;
            {
                eval_capture_snapshot snapshot;
                eval_capture_begin(snapshot);
                chunk = h2_read(&connection);
                eval_capture_result captured = eval_capture_end(snapshot);
                if (captured.failed) {
                    std::string message;
                    if (captured.error && captured.error->type == T_error)
                        message =
                            ((error_value_t *)captured.error)->message;
                    freeval(captured.error);
                    if (message.find("timed out") != std::string::npos)
                        timed_out = true;
                    else if (!message.empty())
                        yyerror("std.http.serve: %s", message.c_str());
                }
            }
            if (timed_out) {
                if (state->stopping_now() || drain_requested())
                    draining = true;
                if (draining && handler_tasks.empty())
                    break;
                if (handler_tasks.empty() &&
                    state->idle_timeout_ms != 0 &&
                    std::chrono::steady_clock::now() - last_activity >=
                        std::chrono::milliseconds(
                            state->idle_timeout_ms))
                    break;
                continue;
            }
            if (!chunk)
                break;
            if (chunk->type == T_null) {
                freeval(chunk);
                break;
            }
            if (!feed_chunk(connection, chunk))
                break;
            last_activity = std::chrono::steady_clock::now();
        }

        roots.reset();
        finish_h2_server_connection(connection, stream, handler_tasks,
                                    goaway_sent,
                                    last_served_stream_id);
}

[[maybe_unused]] value_t *
http2_serve(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 5 || args[0]->type != T_dict ||
        (args[1]->type != T_func && args[1]->type != T_builtin &&
         args[1]->type != T_method)) {
        yyerror("std.http.serve expects server, handler, optional "
                "max_requests, max_per_connection, idle_timeout_ms");
        return NULL;
    }
    value_t *socket = dict_get(args[0], "socket");
    if (!socket) {
        yyerror("std.http.serve expects a std.http server");
        return NULL;
    }

    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    for (size_t i = 2; i < args.size(); ++i) {
        if (args[i]->type != T_int ||
            ((int_value_t *)args[i])->value < 0) {
            yyerror("std.http.serve limits must be non-negative integers");
            return NULL;
        }
        long long value = ((int_value_t *)args[i])->value;
        if (i == 2)
            max_requests = value;
        else if (i == 3)
            max_per_connection = value;
        else
            idle_timeout_ms = value;
    }

    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    if (!ski_path::option_server_tls_paths(args[0], "std.http.serve",
                                             cert_file, key_file,
                                             client_ca_file))
        return NULL;
    value_t *client_auth_value = dict_get(args[0], "client_auth");
    if (client_auth_value) {
        if (client_auth_value->type != T_string) {
            yyerror("std.http.serve: invalid client_auth");
            return NULL;
        }
        client_auth = ((string_value_t *)client_auth_value)->value;
    }
    std::vector<h2_tls_sni_cert> sni_certs;
    if (!parse_h2_tls_certs(args[0], "std.http.serve", sni_certs))
        return NULL;

    value_t *on_request_body = dict_get(args[0], "on_request_body");
    if (on_request_body && on_request_body->type == T_null)
        on_request_body = NULL;
    if (on_request_body && !callable_value(on_request_body)) {
        yyerror("std.http.serve on_request_body must be a function");
        return NULL;
    }
    bool stream_request_body = false;
    value_t *stream_body_value =
        dict_get(args[0], "stream_request_body");
    if (stream_body_value && stream_body_value->type != T_null) {
        if (stream_body_value->type != T_bool) {
            yyerror("std.http.serve stream_request_body must be a bool");
            return NULL;
        }
        stream_request_body =
            ((bool_value_t *)stream_body_value)->value;
    }
    if (stream_request_body && on_request_body) {
        yyerror("std.http.serve cannot combine stream_request_body with "
                "on_request_body");
        return NULL;
    }

    std::vector<nghttp2_settings_entry> settings;
    if (!build_h2_settings(dict_get(args[0], "settings"), true, settings))
        return NULL;
    long long max_connections = 0;
    value_t *max_connections_value = dict_get(args[0], "max_connections");
    if (max_connections_value) {
        if (max_connections_value->type != T_int ||
            ((int_value_t *)max_connections_value)->value < 0) {
            yyerror("std.http.serve max_connections must be a "
                    "non-negative integer");
            return NULL;
        }
        max_connections = ((int_value_t *)max_connections_value)->value;
    }
    std::size_t max_body_bytes = DEFAULT_MAX_BODY_BYTES;
    value_t *max_body_value = dict_get(args[0], "max_body_bytes");
    if (max_body_value) {
        if (max_body_value->type != T_int ||
            ((int_value_t *)max_body_value)->value <= 0) {
            yyerror("std.http.serve max_body_bytes must be a positive "
                    "integer");
            return NULL;
        }
        max_body_bytes =
            (std::size_t)((int_value_t *)max_body_value)->value;
    }
    long long handler_timeout_ms = 0;
    value_t *handler_timeout_value =
        dict_get(args[0], "handler_timeout_ms");
    if (handler_timeout_value &&
        handler_timeout_value->type != T_null) {
        if (handler_timeout_value->type != T_int ||
            ((int_value_t *)handler_timeout_value)->value < 0) {
            yyerror("std.http.serve handler_timeout_ms must be a "
                    "non-negative integer");
            return NULL;
        }
        handler_timeout_ms =
            ((int_value_t *)handler_timeout_value)->value;
    }

    h2_server_state state;
    state.max_requests = max_requests;
    state.max_per_connection = max_per_connection;
    state.idle_timeout_ms = idle_timeout_ms;
    state.handler_timeout_ms = handler_timeout_ms;
    state.max_connections = max_connections;
    state.stream_request_body = stream_request_body;
    state.on_request_body = on_request_body;
    state.max_body_bytes = max_body_bytes;
    state.settings = settings;

    value_t *handler = args[1];
    task_ptr server_task = fiber_start_async(
        [socket, handler, &state, cert_file, key_file, client_ca_file,
         client_auth, sni_certs]() {
        /* Keep the server handler reachable for the task lifetime. */
        gc_root_scope roots(active_scope_context());
        roots.add(handler);
        roots.add(state.on_request_body);
        long long next_connection_id = 1;
        std::vector<task_ptr> connections;
        bool listener_closed = false;
        auto close_listener = [&]() {
            state.request_stop();
            if (listener_closed)
                return;
            listener_closed = true;
            close_socket(socket);
        };
        auto pending_connections = [&connections]() -> std::size_t {
            std::size_t pending = 0;
            for (const task_ptr &task : connections)
                if (task_get_state(task) == TASK_STATE_PENDING)
                    ++pending;
            return pending;
        };
        for (;;) {
            if (state.stopping_now() || drain_requested()) {
                close_listener();
                break;
            }
            if (state.max_requests != 0 &&
                state.served_now() >= state.max_requests) {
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
            if (state.max_connections > 0 &&
                (long long)connections.size() >=
                    state.max_connections) {
                value_t *sleep_task = call_task_builtin(
                    B_task_sleep, {newintval(20)});
                value_t *slept = await_task_value(sleep_task);
                freeval(slept);
                continue;
            }

            std::vector<value_t *> accept_args;
            accept_args.push_back(dupval(socket));
            accept_args.push_back(newintval(50));
            value_t *accept_async =
                call_net(B_net_tcp_accept_async, accept_args);
            if (!accept_async)
                break;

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
                                      state.stopping_now();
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

            if (drain_requested() || state.stopping_now()) {
                close_socket(client);
                freeval(client);
                close_listener();
                break;
            }

            value_t *stream = client;
            if (!cert_file.empty()) {
#ifdef SKI_ENABLE_TLS
                value_t *tls_options = (value_t *)newdictval();
                value_t *alpn = (value_t *)newlistval();
                ((list_value_t *)alpn)->payload->items.push_back(
                    newstrval("h2"));
                dict_set(tls_options, "alpn", alpn);
                if (!client_ca_file.empty())
                    dict_set(tls_options, "client_ca_path",
                             newstrval(client_ca_file.c_str()));
                if (!client_auth.empty())
                    dict_set(tls_options, "client_auth",
                             newstrval(client_auth.c_str()));
                if (!sni_certs.empty())
                    dict_set(tls_options, "certs",
                             h2_tls_certs_value(sni_certs));
                std::vector<value_t *> tls_args;
                tls_args.push_back(dupval(client));
                tls_args.push_back(newstrval(cert_file.c_str()));
                tls_args.push_back(newstrval(key_file.c_str()));
                tls_args.push_back(tls_options);
                stream = call_tls(B_tls_server, tls_args);
                if (!stream) {
                    close_socket(client);
                    freeval(client);
                    continue;
                }
                freeval(client);
#else
                yyerror("std.http.serve: TLS is disabled");
                close_socket(client);
                freeval(client);
                continue;
#endif
            }

            long long connection_id = next_connection_id++;
            task_ptr connection_task = fiber_start_async(
                [stream, connection_id, handler, &state]() {
                handle_h2_server_connection(stream, connection_id, handler,
                                            &state);
                return (value_t *)NULL;
            });
            if (!connection_task) {
                close_socket(stream);
                freeval(stream);
                break;
            }
            connections.push_back(connection_task);
        }

        close_listener();
        while (pending_connections() != 0) {
            const long long remaining =
                drain_requested() ? drain_remaining_ms() : -1;
            if (drain_requested() && remaining == 0)
                break;
            bool waited = false;
            for (const task_ptr &task : connections) {
                if (task_get_state(task) != TASK_STATE_PENDING)
                    continue;
                waited = await_task_with_timeout(task, remaining);
                break;
            }
            if (!waited)
                break;
        }
        if (pending_connections() != 0) {
            for (const task_ptr &task : connections) {
                if (task_get_state(task) != TASK_STATE_PENDING)
                    continue;
                std::vector<value_t *> cancel_args;
                cancel_args.push_back(new_task_value(task));
                value_t *cancelled =
                    call_task_builtin(B_task_cancel, cancel_args);
                freeval(cancel_args[0]);
                freeval(cancelled);
                await_task_with_timeout(task, 1000);
            }
        }
        connections.clear();
        return newintval(state.served_now());
    });
    if (!server_task)
        return NULL;
    return await_task_value(new_task_value(std::move(server_task)));
}

} // namespace http2_internal
} // namespace ski
