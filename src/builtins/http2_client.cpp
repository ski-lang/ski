#include "http2_internal.h"
#include "control_runtime.h"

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

int client_on_data(nghttp2_session *, uint8_t, int32_t stream_id,
                   const uint8_t *data, size_t len, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (connection->multi_mode) {
        std::map<int32_t, h2_connection::multi_response>::iterator it =
            connection->multi_streams.find(stream_id);
        if (it == connection->multi_streams.end())
            return 0;
        if (it->second.received_bytes + len >
            it->second.max_body_bytes) {
            it->second.failure = "response body exceeds limit";
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        it->second.received_bytes += len;
        if (it->second.on_body) {
            value_t *chunk =
                newbytesval(std::string((const char *)data, len));
            value_t *result = ski_call_function(
                it->second.on_body, std::vector<value_t *>{chunk});
            if (!result) {
                it->second.failure = "on_body callback failed";
                return NGHTTP2_ERR_CALLBACK_FAILURE;
            }
            freeval(result);
            return 0;
        }
        it->second.body.append((const char *)data, len);
        return 0;
    }
    if (stream_id != connection->stream_id)
        return 0;
    if (connection->received_body_bytes + len >
        connection->max_body_bytes) {
        connection->failure = "response body exceeds limit";
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    connection->received_body_bytes += len;
    if (connection->on_body) {
        value_t *chunk = newbytesval(std::string((const char *)data, len));
        value_t *result = ski_call_function(
            connection->on_body, std::vector<value_t *>{chunk});
        if (!result) {
            connection->failure = "on_body callback failed";
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        freeval(result);
        return 0;
    }
    connection->response_body.append((const char *)data, len);
    return 0;
}

int client_on_stream_close(nghttp2_session *, int32_t stream_id,
                           uint32_t error_code, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (connection->multi_mode) {
        std::map<int32_t, h2_connection::multi_response>::iterator it =
            connection->multi_streams.find(stream_id);
        if (it == connection->multi_streams.end())
            return 0;
        it->second.done = true;
        if (error_code != NGHTTP2_NO_ERROR && it->second.failure.empty())
            it->second.failure = "HTTP/2 stream closed with error " +
                                 std::to_string(error_code);
        if (connection->shared) {
            std::map<int32_t, task_ptr>::iterator task_it =
                connection->shared_tasks.find(stream_id);
            if (task_it != connection->shared_tasks.end()) {
                task_ptr pending = task_it->second;
                connection->shared_tasks.erase(task_it);
                if (task_get_state(pending) == TASK_STATE_PENDING) {
                    if (!it->second.failure.empty())
                        task_fail(pending, it->second.failure);
                    else
                        task_complete(pending,
                                      make_multi_response(it->second));
                }
            }
            connection->shared_body_owners.erase(stream_id);
            connection->shared_generator_owners.erase(stream_id);
            if (connection->active_streams > 0)
                --connection->active_streams;
            connection->last_used = std::chrono::steady_clock::now();
        }
        return 0;
    }
    if (stream_id != connection->stream_id)
        return 0;
    connection->done = true;
    if (error_code != NGHTTP2_NO_ERROR && connection->failure.empty())
        connection->failure = "HTTP/2 stream closed with error " +
                              std::to_string(error_code);
    return 0;
}

int client_on_frame_recv(nghttp2_session *, const nghttp2_frame *frame,
                         void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (frame->hd.type == NGHTTP2_GOAWAY) {
        connection->goaway = true;
        connection->goaway_last_stream_id = frame->goaway.last_stream_id;
    }
    if (frame->hd.type == NGHTTP2_SETTINGS &&
        !(frame->hd.flags & NGHTTP2_FLAG_ACK))
        connection->peer_settings_received = true;
    return 0;
}

int client_on_header2(nghttp2_session *, const nghttp2_frame *frame,
                      const uint8_t *name, size_t namelen,
                      const uint8_t *value, size_t valuelen, uint8_t,
                      void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (frame->hd.type != NGHTTP2_HEADERS)
        return 0;
    std::string key((const char *)name, namelen);
    std::string text((const char *)value, valuelen);
    if (connection->multi_mode) {
        std::map<int32_t, h2_connection::multi_response>::iterator it =
            connection->multi_streams.find(frame->hd.stream_id);
        if (it == connection->multi_streams.end())
            return 0;
        if (key == ":status") {
            it->second.status = std::atoi(text.c_str());
            return 0;
        }
        if (!key.empty() && key[0] == ':')
            return 0;
        header_pair pair;
        pair.name = lower_ascii(key);
        pair.value = text;
        it->second.headers.push_back(pair);
        return 0;
    }
    if (frame->hd.stream_id != connection->stream_id)
        return 0;
    if (key == ":status") {
        connection->status = std::atoi(text.c_str());
        return 0;
    }
    if (!key.empty() && key[0] == ':')
        return 0;
    header_pair pair;
    pair.name = lower_ascii(key);
    pair.value = text;
    connection->response_headers.push_back(pair);
    return 0;
}
std::string h2_connection_key(const url_parts &url, bool verify,
                              const std::string &ca_file,
                              const std::string &cert_file,
                              const std::string &key_file) {
    std::string key = url.tls ? "h2s://" : "h2://";
    key += url.host;
    key += ":";
    key += std::to_string(url.port);
    if (url.tls) {
        key += verify ? "|verify" : "|noverify";
        if (!ca_file.empty()) {
            key += "|";
            key += ca_file;
        }
        if (!cert_file.empty()) {
            key += "|";
            key += cert_file;
            key += "|";
            key += key_file;
        }
    }
    return key;
}

bool open_client_connection(
    h2_connection *connection, const url_parts &url, bool async,
    bool tls_verify, const std::string &tls_ca_file,
    const std::string &tls_cert_file, const std::string &tls_key_file,
    long long timeout_ms,
    const std::vector<nghttp2_settings_entry> &settings) {
    connection->async = async;
    connection->timeout_ms = timeout_ms;
    connection->goaway = false;

    int connect_type =
        async ? B_net_tcp_connect_async : B_net_tcp_connect;
    std::vector<value_t *> connect_args;
    connect_args.push_back(newstrval(url.host.c_str()));
    connect_args.push_back(newintval(url.port));
    connect_args.push_back(newintval(timeout_ms));
    value_t *client = call_net(connect_type, connect_args);
    if (!client)
        return false;
    if (async) {
        client = await_task_value(client);
        if (!client)
            return false;
    }

    value_t *stream = client;
    if (url.tls) {
#ifdef SKI_ENABLE_TLS
        value_t *tls_options = (value_t *)newdictval();
        dict_set(tls_options, "verify", newboolval(tls_verify));
        if (!tls_ca_file.empty())
            dict_set(tls_options, "ca_path", newstrval(tls_ca_file.c_str()));
        if (!tls_cert_file.empty())
            dict_set(tls_options, "cert_path",
                     newstrval(tls_cert_file.c_str()));
        if (!tls_key_file.empty())
            dict_set(tls_options, "key_path", newstrval(tls_key_file.c_str()));
        value_t *alpn = (value_t *)newlistval();
        ((list_value_t *)alpn)->payload->items.push_back(newstrval("h2"));
        dict_set(tls_options, "alpn", alpn);
        std::vector<value_t *> tls_args;
        tls_args.push_back(dupval(client));
        tls_args.push_back(newstrval(url.host.c_str()));
        tls_args.push_back(tls_options);
        stream = call_tls(B_tls_client, tls_args);
        if (!stream) {
            close_socket(client);
            freeval(client);
            return false;
        }
        freeval(client);

        std::vector<value_t *> alpn_args;
        alpn_args.push_back(dupval(stream));
        value_t *selected = call_tls(B_tls_alpn, alpn_args);
        if (!selected) {
            close_socket(stream);
            freeval(stream);
            return false;
        }
        std::string protocol;
        if (selected->type == T_string)
            protocol = ((string_value_t *)selected)->value;
        freeval(selected);
        if (protocol != "h2") {
            yyerror("std.http: server did not negotiate h2 (got '%s')",
                    protocol.c_str());
            close_socket(stream);
            freeval(stream);
            return false;
        }
#else
        yyerror("std.http: https is not supported (TLS disabled)");
        close_socket(client);
        freeval(client);
        return false;
#endif
    }

    nghttp2_session_callbacks *callbacks = NULL;
    if (nghttp2_session_callbacks_new(&callbacks) != 0) {
        yyerror("std.http: cannot create nghttp2 callbacks");
        close_socket(stream);
        freeval(stream);
        return false;
    }
    setup_callbacks(callbacks, true);
    int rv = nghttp2_session_client_new(&connection->session, callbacks,
                                        connection);
    nghttp2_session_callbacks_del(callbacks);
    if (rv != 0) {
        yyerror("std.http: cannot create nghttp2 session");
        close_socket(stream);
        freeval(stream);
        return false;
    }
    nghttp2_submit_settings(
        connection->session, NGHTTP2_FLAG_NONE,
        settings.empty() ? NULL : settings.data(), settings.size());
    connection->stream = stream;
    return true;
}

value_t *exchange_once(h2_connection *connection,
                       const std::string &method, const url_parts &url,
                       value_t *headers, const std::string &body,
                       std::size_t max_body_bytes, value_t *on_body,
                       const generator_ptr &body_generator) {
    connection->stream_id = -1;
    connection->done = false;
    connection->status = 0;
    connection->failure.clear();
    connection->response_headers.clear();
    connection->response_body.clear();
    connection->max_body_bytes = max_body_bytes;
    connection->received_body_bytes = 0;
    connection->on_body = on_body;
    connection->request_generator = body_generator;
    connection->generator_chunk.clear();
    connection->generator_offset = 0;
    connection->request_body.data = body;
    connection->request_body.offset = 0;

    std::vector<header_pair> request_headers;
    header_pair method_header = {":method", method};
    header_pair scheme_header = {":scheme", url.tls ? "https" : "http"};
    header_pair authority_header = {":authority", url.authority};
    header_pair path_header = {":path", url.path};
    request_headers.push_back(method_header);
    request_headers.push_back(scheme_header);
    request_headers.push_back(authority_header);
    request_headers.push_back(path_header);
    if (!collect_request_headers(headers, request_headers))
        return NULL;

    std::vector<nghttp2_nv> nva;
    build_nv(request_headers, nva);

    nghttp2_data_provider provider;
    nghttp2_data_provider *provider_ptr = NULL;
    if (body_generator) {
        provider.source.ptr = NULL;
        provider.read_callback = generator_read_callback;
        provider_ptr = &provider;
    } else if (!body.empty()) {
        provider.source.ptr = &connection->request_body;
        provider.read_callback = body_read_callback;
        provider_ptr = &provider;
    }

    connection->stream_id = nghttp2_submit_request(
        connection->session, NULL, nva.data(), nva.size(), provider_ptr,
        NULL);
    if (connection->stream_id < 0) {
        yyerror("std.http: cannot submit request");
        return NULL;
    }

    int rv = 0;
    while (!connection->done) {
        rv = nghttp2_session_send(connection->session);
        if (rv != 0) {
            connection->failure = "nghttp2 send failed";
            break;
        }
        if (connection->goaway && !connection->done &&
            connection->stream_id > connection->goaway_last_stream_id) {
            connection->failure = "server did not process stream";
            break;
        }
        value_t *chunk = h2_read(connection);
        if (!chunk)
            return NULL;
        if (chunk->type == T_null) {
            freeval(chunk);
            connection->failure = "connection closed before response";
            break;
        }
        if (chunk->type != T_bytes) {
            freeval(chunk);
            connection->failure = "read returned non-bytes";
            break;
        }
        const std::string &data = ((bytes_value_t *)chunk)->value;
        ssize_t consumed = nghttp2_session_mem_recv(
            connection->session, (const uint8_t *)data.data(), data.size());
        freeval(chunk);
        if (consumed < 0) {
            connection->failure = "nghttp2 receive failed";
            break;
        }
    }

    if (nghttp2_session_send(connection->session) != 0 &&
        connection->failure.empty())
        connection->failure = "nghttp2 send failed";

    connection->on_body = NULL;
    connection->request_generator.reset();
    if (!connection->failure.empty()) {
        yyerror("std.http: %s", connection->failure.c_str());
        return NULL;
    }
    return make_response(*connection);
}

struct shared_user_guard {
    h2_connection *connection;
    explicit shared_user_guard(h2_connection *value)
        : connection(value) {
        if (connection)
            ++connection->users;
    }
    ~shared_user_guard() {
        if (connection && --connection->users == 0)
            h2_pool_expire();
    }
};

value_t *exchange_shared(const std::string &method, const url_parts &url,
                         value_t *headers, const std::string &body,
                         std::size_t max_body_bytes, value_t *on_body,
                         const generator_ptr &body_generator,
                         bool tls_verify,
                         const std::string &tls_ca_file,
                         const std::string &tls_cert_file,
                         const std::string &tls_key_file,
                         long long timeout_ms,
                         const std::vector<nghttp2_settings_entry> &settings,
                         bool *used_existing) {
    std::vector<header_pair> request_headers;
    header_pair method_header = {":method", method};
    header_pair scheme_header = {":scheme", url.tls ? "https" : "http"};
    header_pair authority_header = {":authority", url.authority};
    header_pair path_header = {":path", url.path};
    request_headers.push_back(method_header);
    request_headers.push_back(scheme_header);
    request_headers.push_back(authority_header);
    request_headers.push_back(path_header);
    if (!collect_request_headers(headers, request_headers))
        return NULL;

    std::string key = h2_connection_key(url, tls_verify, tls_ca_file,
                                        tls_cert_file, tls_key_file);
    key += h2_settings_tag(settings);
    bool reused = false;
    h2_connection *connection = h2_pool_acquire_shared(key);
    if (connection)
        reused = true;
    if (!connection) {
        std::map<std::string, task_ptr>::iterator gate_it =
            h2_connecting().find(key);
        if (gate_it != h2_connecting().end()) {
            value_t *gate_result = fiber_await_task(gate_it->second);
            freeval(gate_result);
            connection = h2_pool_acquire_shared(key);
            if (connection)
                reused = true;
        }
    }
    if (!connection) {
        task_ptr gate = task_create();
        h2_connecting()[key] = gate;
        connection = new h2_connection();
        bool opened = open_client_connection(connection, url, true,
                                             tls_verify, tls_ca_file,
                                             tls_cert_file, tls_key_file,
                                             timeout_ms, settings);
        if (opened) {
            connection->shared = true;
            h2_pool_add_shared(key, connection);
        }
        h2_connecting().erase(key);
        task_complete(gate, newboolval(opened));
        if (!opened) {
            h2_release_connection(connection);
            delete connection;
            return NULL;
        }
    }

    if (used_existing)
        *used_existing = reused;
    shared_user_guard user_guard(connection);
    connection->async = true;
    connection->multi_mode = true;
    connection->max_body_bytes = max_body_bytes;
    connection->timeout_ms = 0;
    connection->last_used = std::chrono::steady_clock::now();

    std::vector<nghttp2_nv> nva;
    build_nv(request_headers, nva);

    std::shared_ptr<out_body> body_owner;
    std::shared_ptr<generator_state> generator_owner;
    nghttp2_data_provider provider;
    nghttp2_data_provider *provider_ptr = NULL;
    if (body_generator) {
        generator_owner = std::make_shared<generator_state>();
        generator_owner->generator = body_generator;
        provider.source.ptr = generator_owner.get();
        provider.read_callback = generator_state_read_callback;
        provider_ptr = &provider;
    } else if (!body.empty()) {
        body_owner = std::make_shared<out_body>();
        body_owner->data = body;
        provider.source.ptr = body_owner.get();
        provider.read_callback = body_read_callback;
        provider_ptr = &provider;
    }

    if (!h2_session_lock(connection))
        return NULL;

    int32_t stream_id = nghttp2_submit_request(
        connection->session, NULL, nva.data(), nva.size(), provider_ptr,
        NULL);
    if (stream_id < 0) {
        h2_session_unlock(connection);
        yyerror("std.http: cannot submit request");
        return NULL;
    }

    task_ptr stream_task = task_create();
    h2_connection::multi_response &stream_state =
        connection->multi_streams[stream_id];
    stream_state.on_body = on_body;
    stream_state.max_body_bytes = max_body_bytes;
    connection->shared_tasks[stream_id] = stream_task;
    if (body_owner)
        connection->shared_body_owners[stream_id] = body_owner;
    if (generator_owner)
        connection->shared_generator_owners[stream_id] = generator_owner;
    ++connection->active_streams;

    if (!connection->reader_running && !connection->closed) {
        connection->reader_running = true;
        connection->reader_task = fiber_start_async([connection]() {
            h2_shared_reader(connection);
            return (value_t *)NULL;
        });
        if (!connection->reader_task) {
            connection->reader_running = false;
            task_fail(stream_task, "cannot start HTTP/2 reader");
        }
    }

    int rv = nghttp2_session_send(connection->session);
    h2_session_unlock(connection);

    if (rv != 0) {
        connection->shared_tasks.erase(stream_id);
        connection->multi_streams.erase(stream_id);
        connection->shared_body_owners.erase(stream_id);
        connection->shared_generator_owners.erase(stream_id);
        if (connection->active_streams > 0)
            --connection->active_streams;
        h2_pool_discard(connection);
        yyerror("std.http: nghttp2 send failed");
        return NULL;
    }

    value_t *response = fiber_await_task(stream_task);

    connection->shared_tasks.erase(stream_id);
    connection->multi_streams.erase(stream_id);
    connection->shared_body_owners.erase(stream_id);
    connection->shared_generator_owners.erase(stream_id);
    if (connection->closed || connection->goaway)
        h2_pool_discard(connection);
    return response;
}

value_t *exchange(const std::string &method, const std::string &url_text,
                  value_t *options, value_t *body_override, bool async) {
    url_parts url;
    std::string error;
    if (!parse_url(url_text, url, error)) {
        yyerror("std.http: %s", error.c_str());
        return NULL;
    }

    value_t *headers = dict_get(options, "headers");
    value_t *cookie_jar = dict_get(options, "cookie_jar");
    if (cookie_jar && cookie_jar->type != T_dict) {
        yyerror("std.http: cookie_jar must be a dict");
        return NULL;
    }
    bool decompress = option_bool(options, "decompress", false);
    value_t *decompress_value = dict_get(options, "decompress");
    if (decompress_value && decompress_value->type != T_bool) {
        yyerror("std.http: decompress must be a bool");
        return NULL;
    }

    std::string body;
    value_t *body_option =
        body_override ? body_override : dict_get(options, "body");
    if (!body_value(body_option, body, "std.http"))
        return NULL;

    value_t *body_stream_value = dict_get(options, "body_stream");
    generator_ptr body_generator;
    if (body_stream_value && body_stream_value->type != T_null) {
        if (!fiber_is_generator(body_stream_value)) {
            yyerror("std.http: body_stream must be a generator");
            return NULL;
        }
        if (!get_generator_value(body_stream_value, body_generator))
            return NULL;
        if (!body.empty()) {
            yyerror("std.http: body and body_stream cannot both be set");
            return NULL;
        }
    }

    long long timeout_ms = 0;
    value_t *timeout_value = dict_get(options, "timeout_ms");
    if (timeout_value) {
        if (timeout_value->type != T_int ||
            ((int_value_t *)timeout_value)->value < 0) {
            yyerror("std.http: timeout_ms must be a non-negative integer");
            return NULL;
        }
        timeout_ms = ((int_value_t *)timeout_value)->value;
    }

    bool tls_verify = true;
    std::string tls_ca_file;
    std::string tls_cert_file;
    std::string tls_key_file;
    if (url.tls) {
        value_t *tls_options = dict_get(options, "tls");
        if (tls_options && tls_options->type != T_dict) {
            yyerror("std.http: tls options must be a dict");
            return NULL;
        }
        if (tls_options) {
            tls_verify = option_bool(tls_options, "verify", true);
            if (!ski_path::option_file(tls_options, "ca_path", "std.http",
                                         tls_ca_file) ||
                !ski_path::option_file(tls_options, "cert_path", "std.http",
                                         tls_cert_file) ||
                !ski_path::option_file(tls_options, "key_path", "std.http",
                                         tls_key_file))
                return NULL;
        }
    }

    value_t *on_body = dict_get(options, "on_body");
    if (on_body && on_body->type == T_null)
        on_body = NULL;
    if (on_body && !callable_value(on_body)) {
        yyerror("std.http: on_body must be a function");
        return NULL;
    }
    if (decompress && on_body) {
        yyerror("std.http: decompress cannot be combined with on_body");
        return NULL;
    }

    std::size_t max_body_bytes = DEFAULT_MAX_BODY_BYTES;
    value_t *max_body = dict_get(options, "max_body_bytes");
    if (max_body) {
        if (max_body->type != T_int ||
            ((int_value_t *)max_body)->value <= 0) {
            yyerror("std.http: max_body_bytes must be a positive integer");
            return NULL;
        }
        max_body_bytes =
            (std::size_t)((int_value_t *)max_body)->value;
    }

    std::vector<nghttp2_settings_entry> settings;
    if (!build_h2_settings(dict_get(options, "settings"), false, settings))
        return NULL;

    value_t *request_headers = headers;
    value_t *owned_headers = NULL;
    if (cookie_jar && !dict_has_header(headers, "Cookie")) {
        std::string cookie = cookie_header_value(cookie_jar, url.host,
                                                 url.path, url.tls);
        if (!cookie.empty()) {
            owned_headers = copy_header_dict(headers);
            dict_set(owned_headers, "Cookie",
                     newstrval(cookie.c_str()));
            request_headers = owned_headers;
        }
    }
    if (decompress &&
        !dict_has_header(request_headers, "Accept-Encoding")) {
        std::string encodings = compression_accept_encoding();
        if (encodings.empty()) {
            yyerror("std.http: compression support is disabled");
            return NULL;
        }
        if (!owned_headers) {
            owned_headers = copy_header_dict(request_headers);
            request_headers = owned_headers;
        }
        dict_set(owned_headers, "Accept-Encoding",
                 newstrval(encodings.c_str()));
    }
    std::shared_ptr<value_t> headers_holder(owned_headers, freeval);

    std::string key = h2_connection_key(url, tls_verify, tls_ca_file,
                                        tls_cert_file, tls_key_file);
    key += h2_settings_tag(settings);
    bool idempotent = method == "GET" || method == "HEAD" ||
                      method == "OPTIONS" || method == "TRACE";
    bool retryable = idempotent && !on_body && !body_generator;

    auto finish = [&](value_t *response) -> value_t * {
        if (!response)
            return NULL;
        cookie_jar_update(cookie_jar, response, url.host, url.path,
                          url.tls);
        if (decompress && !apply_http2_decompression(response)) {
            freeval(response);
            return NULL;
        }
        return response;
    };

    if (async) {
        if (!idempotent || on_body || body_generator)
            return finish(exchange_shared(
                method, url, request_headers, body, max_body_bytes, on_body,
                body_generator, tls_verify, tls_ca_file, tls_cert_file,
                tls_key_file, timeout_ms, settings, NULL));
        bool reused = false;
        eval_capture_snapshot snapshot;
        eval_capture_begin(snapshot);
        value_t *response = exchange_shared(
            method, url, request_headers, body, max_body_bytes, on_body,
            body_generator, tls_verify, tls_ca_file, tls_cert_file,
            tls_key_file, timeout_ms, settings, &reused);
        eval_capture_result captured = eval_capture_end(snapshot);
        if (response) {
            freeval(captured.error);
            return finish(response);
        }
        if (!reused) {
            if (captured.failed)
                eval_raise(captured.error);
            else
                yyerror("std.http: request failed");
            return NULL;
        }
        freeval(captured.error);
        return finish(exchange_shared(
            method, url, request_headers, body, max_body_bytes, on_body,
            body_generator, tls_verify, tls_ca_file, tls_cert_file,
            tls_key_file, timeout_ms, settings, NULL));
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        h2_connection *connection =
            attempt == 0 ? h2_pool_acquire(key) : NULL;
        bool reused = connection != NULL;
        if (!connection) {
            connection = new h2_connection();
            if (!open_client_connection(connection, url, async, tls_verify,
                                        tls_ca_file, tls_cert_file,
                                        tls_key_file, timeout_ms, settings)) {
                h2_release_connection(connection);
                delete connection;
                return NULL;
            }
            h2_pool_add(key, connection);
        } else {
            connection->async = async;
            connection->timeout_ms = timeout_ms;
        }

        bool capture_errors = attempt == 0 && reused;
        eval_capture_snapshot snapshot;
        if (capture_errors)
            eval_capture_begin(snapshot);

        value_t *response =
            exchange_once(connection, method, url, request_headers, body,
                          max_body_bytes, on_body, body_generator);

        eval_capture_result captured;
        if (capture_errors)
            captured = eval_capture_end(snapshot);

        if (!response) {
            freeval(captured.error);
            h2_pool_discard(connection);
            if (capture_errors && retryable && !runtime_interrupted())
                continue;
            return NULL;
        }

        freeval(captured.error);
        if (connection->goaway)
            h2_pool_discard(connection);
        else
            h2_pool_release(connection);
        return finish(response);
    }
    return NULL;
}

value_t *make_multi_response(h2_connection::multi_response &state) {
    value_t *response = (value_t *)newdictval();
    dict_set(response, "status", newintval(state.status));
    dict_set(response, "status_text",
             newstrval(reason_phrase(state.status)));
    dict_set(response, "headers", headers_dict(state.headers));
    dict_set(response, "body", newbytesval(state.body));
    dict_set(response, "http_major", newintval(2));
    dict_set(response, "http_minor", newintval(0));
    dict_set(response, "protocol", newstrval("h2"));
    dict_set(response, "set_cookie", set_cookie_list(state.headers));
    return response;
}

value_t *exchange_many(value_t *requests, value_t *options, bool async) {
    if (!requests || requests->type != T_list) {
        yyerror("std.http.request_many expects a list of requests");
        return NULL;
    }
    list_value_t *request_list = (list_value_t *)requests;
    if (request_list->payload->items.empty())
        return (value_t *)newlistval();

    long long timeout_ms = 0;
    value_t *timeout_value = dict_get(options, "timeout_ms");
    if (timeout_value) {
        if (timeout_value->type != T_int ||
            ((int_value_t *)timeout_value)->value < 0) {
            yyerror("std.http: timeout_ms must be a non-negative integer");
            return NULL;
        }
        timeout_ms = ((int_value_t *)timeout_value)->value;
    }

    bool tls_verify = true;
    std::string tls_ca_file;
    std::string tls_cert_file;
    std::string tls_key_file;
    value_t *tls_options = dict_get(options, "tls");
    if (tls_options) {
        if (tls_options->type != T_dict) {
            yyerror("std.http: tls options must be a dict");
            return NULL;
        }
        tls_verify = option_bool(tls_options, "verify", true);
        if (!ski_path::option_file(tls_options, "ca_path", "std.http",
                                     tls_ca_file) ||
            !ski_path::option_file(tls_options, "cert_path", "std.http",
                                     tls_cert_file) ||
            !ski_path::option_file(tls_options, "key_path", "std.http",
                                     tls_key_file))
            return NULL;
    }

    std::size_t max_body_bytes = DEFAULT_MAX_BODY_BYTES;
    value_t *max_body = dict_get(options, "max_body_bytes");
    if (max_body) {
        if (max_body->type != T_int ||
            ((int_value_t *)max_body)->value <= 0) {
            yyerror("std.http: max_body_bytes must be a positive integer");
            return NULL;
        }
        max_body_bytes =
            (std::size_t)((int_value_t *)max_body)->value;
    }

    value_t *cookie_jar = dict_get(options, "cookie_jar");
    if (cookie_jar && cookie_jar->type != T_dict) {
        yyerror("std.http: cookie_jar must be a dict");
        return NULL;
    }
    bool decompress = option_bool(options, "decompress", false);
    value_t *decompress_value = dict_get(options, "decompress");
    if (decompress_value && decompress_value->type != T_bool) {
        yyerror("std.http: decompress must be a bool");
        return NULL;
    }

    std::vector<nghttp2_settings_entry> settings;
    if (!build_h2_settings(dict_get(options, "settings"), false, settings))
        return NULL;

    std::vector<std::string> methods;
    std::vector<url_parts> urls;
    std::vector<value_t *> headers;
    std::vector<std::string> bodies;
    std::vector<value_t *> on_bodies;
    std::vector<generator_ptr> body_generators;
    std::vector<std::shared_ptr<value_t>> owned_header_holders;
    std::string key;
    for (size_t i = 0; i < request_list->payload->items.size(); ++i) {
        value_t *item = request_list->payload->items[i];
        if (!item || item->type != T_dict) {
            yyerror("std.http.request_many items must be dicts");
            return NULL;
        }
        value_t *url_value = dict_get(item, "url");
        if (!url_value || url_value->type != T_string) {
            yyerror("std.http.request_many item is missing a URL");
            return NULL;
        }
        url_parts url;
        std::string error;
        if (!parse_url(((string_value_t *)url_value)->value, url, error)) {
            yyerror("std.http: %s", error.c_str());
            return NULL;
        }
        std::string item_key =
            h2_connection_key(url, tls_verify, tls_ca_file, tls_cert_file,
                              tls_key_file);
        if (i == 0)
            key = item_key;
        else if (item_key != key) {
            yyerror("std.http.request_many requires all requests to "
                    "share one origin");
            return NULL;
        }

        std::string method = "GET";
        value_t *method_value = dict_get(item, "method");
        if (method_value) {
            if (method_value->type != T_string) {
                yyerror("std.http.request_many method must be a string");
                return NULL;
            }
            method = ((string_value_t *)method_value)->value;
        }
        value_t *item_headers = dict_get(item, "headers");
        if (item_headers && item_headers->type != T_dict &&
            item_headers->type != T_null) {
            yyerror("std.http.request_many headers must be a dict");
            return NULL;
        }
        std::string body;
        if (!body_value(dict_get(item, "body"), body,
                        "std.http.request_many"))
            return NULL;

        value_t *item_on_body = dict_get(item, "on_body");
        if (item_on_body && item_on_body->type == T_null)
            item_on_body = NULL;
        if (item_on_body && !callable_value(item_on_body)) {
            yyerror("std.http.request_many on_body must be a function");
            return NULL;
        }
        generator_ptr item_generator;
        value_t *item_stream = dict_get(item, "body_stream");
        if (item_stream && item_stream->type != T_null) {
            if (!fiber_is_generator(item_stream) ||
                !get_generator_value(item_stream, item_generator))
                return NULL;
            if (!body.empty()) {
                yyerror("std.http.request_many: body and body_stream "
                        "cannot both be set");
                return NULL;
            }
        }

        if (decompress && item_on_body) {
            yyerror("std.http.request_many: decompress cannot be combined "
                    "with on_body");
            return NULL;
        }
        value_t *effective_headers = item_headers;
        bool owned_headers = false;
        if (cookie_jar && !dict_has_header(effective_headers, "Cookie")) {
            std::string cookie = cookie_header_value(
                cookie_jar, url.host, url.path, url.tls);
            if (!cookie.empty()) {
                effective_headers = copy_header_dict(effective_headers);
                dict_set(effective_headers, "Cookie",
                         newstrval(cookie.c_str()));
                owned_headers = true;
            }
        }
        if (decompress &&
            !dict_has_header(effective_headers, "Accept-Encoding")) {
            std::string encodings = compression_accept_encoding();
            if (encodings.empty()) {
                yyerror("std.http: compression support is disabled");
                return NULL;
            }
            if (!owned_headers) {
                effective_headers = copy_header_dict(effective_headers);
                owned_headers = true;
            }
            dict_set(effective_headers, "Accept-Encoding",
                     newstrval(encodings.c_str()));
        }
        if (owned_headers) {
            owned_header_holders.push_back(
                std::shared_ptr<value_t>(effective_headers, freeval));
        }

        methods.push_back(method);
        urls.push_back(url);
        headers.push_back(effective_headers);
        bodies.push_back(body);
        on_bodies.push_back(item_on_body);
        body_generators.push_back(item_generator);
    }

    key += h2_settings_tag(settings);
    h2_connection *connection = h2_pool_acquire(key);
    if (!connection) {
        connection = new h2_connection();
        if (!open_client_connection(connection, urls[0], async, tls_verify,
                                    tls_ca_file, tls_cert_file, tls_key_file,
                                    timeout_ms, settings)) {
            h2_release_connection(connection);
            delete connection;
            return NULL;
        }
        h2_pool_add(key, connection);
    } else {
        connection->async = async;
        connection->timeout_ms = timeout_ms;
    }

    if (!connection->peer_settings_received) {
        bool ok = nghttp2_session_send(connection->session) == 0;
        while (ok && !connection->peer_settings_received) {
            value_t *chunk = h2_read(connection);
            if (!chunk) {
                ok = false;
                break;
            }
            if (chunk->type == T_null) {
                freeval(chunk);
                ok = false;
                break;
            }
            if (chunk->type != T_bytes) {
                freeval(chunk);
                ok = false;
                break;
            }
            std::string data = ((bytes_value_t *)chunk)->value;
            freeval(chunk);
            ssize_t consumed = nghttp2_session_mem_recv(
                connection->session, (const uint8_t *)data.data(),
                data.size());
            if (consumed < 0) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            h2_pool_discard(connection);
            yyerror("std.http: failed to receive peer settings");
            return NULL;
        }
    }

    connection->multi_mode = true;
    connection->multi_streams.clear();
    connection->multi_request_bodies.clear();
    connection->max_body_bytes = max_body_bytes;
    connection->goaway = false;

    std::vector<int32_t> stream_order;
    bool failed = false;
    for (size_t i = 0; i < methods.size(); ++i) {
        std::vector<header_pair> request_headers;
        header_pair method_header = {":method", methods[i]};
        header_pair scheme_header = {":scheme",
                                     urls[i].tls ? "https" : "http"};
        header_pair authority_header = {":authority", urls[i].authority};
        header_pair path_header = {":path", urls[i].path};
        request_headers.push_back(method_header);
        request_headers.push_back(scheme_header);
        request_headers.push_back(authority_header);
        request_headers.push_back(path_header);
        if (!collect_request_headers(headers[i], request_headers)) {
            failed = true;
            break;
        }
        std::vector<nghttp2_nv> nva;
        build_nv(request_headers, nva);

        std::shared_ptr<out_body> body_owner;
        std::shared_ptr<generator_state> generator_owner;
        nghttp2_data_provider provider;
        nghttp2_data_provider *provider_ptr = NULL;
        if (body_generators[i]) {
            generator_owner = std::make_shared<generator_state>();
            generator_owner->generator = body_generators[i];
            provider.source.ptr = generator_owner.get();
            provider.read_callback = generator_state_read_callback;
            provider_ptr = &provider;
        } else if (!bodies[i].empty()) {
            body_owner = std::make_shared<out_body>();
            body_owner->data = bodies[i];
            body_owner->offset = 0;
            connection->multi_request_bodies.push_back(body_owner);
            provider.source.ptr = body_owner.get();
            provider.read_callback = body_read_callback;
            provider_ptr = &provider;
        }
        int32_t stream_id = nghttp2_submit_request(
            connection->session, NULL, nva.data(), nva.size(),
            provider_ptr, NULL);
        if (stream_id < 0) {
            yyerror("std.http.request_many: cannot submit request");
            failed = true;
            break;
        }
        h2_connection::multi_response &stream_state =
            connection->multi_streams[stream_id];
        stream_state.on_body = on_bodies[i];
        stream_state.max_body_bytes = max_body_bytes;
        if (generator_owner)
            connection->multi_generators[stream_id] = generator_owner;
        stream_order.push_back(stream_id);
    }

    while (!failed) {
        int rv = nghttp2_session_send(connection->session);
        if (rv != 0) {
            connection->failure = "nghttp2 send failed";
            failed = true;
            break;
        }
        bool all_done = true;
        for (size_t i = 0; i < stream_order.size(); ++i) {
            if (!connection->multi_streams[stream_order[i]].done) {
                all_done = false;
                break;
            }
        }
        if (all_done)
            break;
        if (connection->goaway) {
            for (size_t i = 0; i < stream_order.size(); ++i) {
                int32_t id = stream_order[i];
                if (id <= connection->goaway_last_stream_id)
                    continue;
                h2_connection::multi_response &entry =
                    connection->multi_streams[id];
                if (!entry.done) {
                    entry.failure = "server did not process stream";
                    entry.done = true;
                }
            }
        }
        value_t *chunk = h2_read(connection);
        if (!chunk) {
            failed = true;
            break;
        }
        if (chunk->type == T_null) {
            freeval(chunk);
            connection->failure = "connection closed before response";
            failed = true;
            break;
        }
        if (chunk->type != T_bytes) {
            freeval(chunk);
            connection->failure = "read returned non-bytes";
            failed = true;
            break;
        }
        const std::string &data = ((bytes_value_t *)chunk)->value;
        ssize_t consumed = nghttp2_session_mem_recv(
            connection->session, (const uint8_t *)data.data(), data.size());
        freeval(chunk);
        if (consumed < 0) {
            connection->failure = "nghttp2 receive failed";
            failed = true;
            break;
        }
    }
    if (!failed)
        nghttp2_session_send(connection->session);

    if (!failed) {
        for (size_t i = 0; i < stream_order.size(); ++i) {
            h2_connection::multi_response &state =
                connection->multi_streams[stream_order[i]];
            if (!state.failure.empty()) {
                connection->failure = state.failure;
                failed = true;
                break;
            }
        }
    }

    bool goaway = connection->goaway;
    connection->multi_mode = false;
    connection->multi_request_bodies.clear();
    connection->multi_generators.clear();

    std::string failure = connection->failure;
    if (failed || !failure.empty()) {
        connection->multi_streams.clear();
        h2_pool_discard(connection);
        yyerror("std.http: %s",
                failure.empty() ? "request failed" : failure.c_str());
        return NULL;
    }

    value_t *results = (value_t *)newlistval();
    list_value_t *result_list = (list_value_t *)results;
    for (size_t i = 0; i < stream_order.size(); ++i) {
        result_list->payload->items.push_back(
            make_multi_response(connection->multi_streams[stream_order[i]]));
    }
    connection->multi_streams.clear();
    if (goaway)
        h2_pool_discard(connection);
    else
        h2_pool_release(connection);

    list_value_t *final_list = (list_value_t *)results;
    for (size_t i = 0; i < final_list->payload->items.size(); ++i) {
        value_t *item = final_list->payload->items[i];
        cookie_jar_update(cookie_jar, item, urls[i].host, urls[i].path,
                          urls[i].tls);
        if (decompress && !apply_http2_decompression(item)) {
            freeval(results);
            return NULL;
        }
    }
    return results;
}

} // namespace http2_internal
} // namespace ski
