#include "http2.h"
#include "http2_internal.h"
#include "builtins_support.h"
#include "io_options.h"

#include "net_internal.h"
#include "text_internal.h"
#include "runtime_context.h"
#include "ast.h"
#include "compression.h"
#include "cookie.h"
#include "eval.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc.h"
#include "gc_roots.h"
#include "http.h"
#include "builtins_io.h"
#include "net.h"
#include "path_option.h"
#include "repl.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "task.h"
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif
#include "valuetype.h"

#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>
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

bool await_task_with_timeout(const task_ptr &task, long long timeout_ms) {
    if (!task)
        return true;
    if (task_get_state(task) != TASK_STATE_PENDING) {
        value_t *result = fiber_await_task(task);
        freeval(result);
        return true;
    }
    if (timeout_ms <= 0) {
        value_t *result = fiber_await_task(task);
        freeval(result);
        return true;
    }
    if (fiber_in_fiber()) {
        auto ready = [task]() {
            return task_get_state(task) != TASK_STATE_PENDING;
        };
        if (!fiber_wait_for(ready, timeout_ms))
            return false;
        if (task_get_state(task) == TASK_STATE_PENDING)
            return false;
    } else {
        if (!event_loop_init())
            return false;
        event_timeout timeout = make_event_timeout(timeout_ms);
        while (task_get_state(task) == TASK_STATE_PENDING) {
            if (runtime_interrupted() || (drain_requested() && drain_expired()))
                return false;
            if (event_timeout_expired(timeout))
                return false;
            uv_run(event_loop_handle(), UV_RUN_ONCE);
            fiber_pump();
        }
    }
    value_t *result = fiber_await_task(task);
    freeval(result);
    return true;
}

using ski::builtins_internal::dict_set;
using ski::builtins_internal::dict_get;
using ski::builtins_internal::lower_ascii;










bool callable_value(value_t *value) {
    return value && (value->type == T_func || value->type == T_builtin ||
                     value->type == T_method);
}







const char *reason_phrase(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        default: return "";
    }
}








void h2_release_connection(h2_connection *connection) {
    if (!connection)
        return;
    if (connection->session) {
        nghttp2_session_del(connection->session);
        connection->session = NULL;
    }
    if (connection->stream) {
        if (!connection->stream_closed)
            close_socket(connection->stream);
        freeval(connection->stream);
        connection->stream = NULL;
    }
}

std::vector<h2_connection_ptr> &h2_pool() {
    static SKI_THREAD_LOCAL std::vector<h2_connection_ptr> pool;
    return pool;
}

std::map<std::string, task_ptr> &h2_connecting() {
    static SKI_THREAD_LOCAL std::map<std::string, task_ptr> connecting;
    return connecting;
}

void h2_pool_discard(h2_connection *connection) {
    if (!connection)
        return;
    if (connection->shared &&
        (connection->reader_running || connection->users > 0)) {
        connection->closed = true;
        if (connection->stream && !connection->stream_closed) {
            close_socket(connection->stream);
            connection->stream_closed = true;
        }
        return;
    }
    std::vector<h2_connection_ptr> &pool = h2_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        if (pool[i].get() != connection)
            continue;
        pool.erase(pool.begin() + (std::ptrdiff_t)i);
        return;
    }
}

void h2_pool_expire() {
    std::chrono::steady_clock::time_point now =
        std::chrono::steady_clock::now();
    std::vector<h2_connection_ptr> &pool = h2_pool();
    for (size_t i = 0; i < pool.size();) {
        if (pool[i]->shared) {
            bool idle = pool[i]->active_streams == 0 &&
                        !pool[i]->reader_running && pool[i]->users == 0;
            bool stale = pool[i]->closed || pool[i]->goaway ||
                         now - pool[i]->last_used >
                             std::chrono::seconds(30);
            if (idle && stale) {
                pool.erase(pool.begin() + (std::ptrdiff_t)i);
                continue;
            }
            ++i;
            continue;
        }
        if (!pool[i]->in_use && !pool[i]->goaway &&
            now - pool[i]->last_used > std::chrono::seconds(30)) {
            pool.erase(pool.begin() + (std::ptrdiff_t)i);
            continue;
        }
        ++i;
    }
}

h2_connection *h2_pool_acquire(const std::string &key) {
    h2_pool_expire();
    std::vector<h2_connection_ptr> &pool = h2_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        if (!pool[i]->shared && !pool[i]->in_use && !pool[i]->goaway &&
            pool[i]->key == key) {
            pool[i]->in_use = true;
            return pool[i].get();
        }
    }
    return NULL;
}

h2_connection *h2_pool_acquire_shared(const std::string &key) {
    h2_pool_expire();
    std::vector<h2_connection_ptr> &pool = h2_pool();
    for (size_t i = 0; i < pool.size(); ++i) {
        if (pool[i]->shared && pool[i]->key == key &&
            !pool[i]->closed && !pool[i]->goaway &&
            pool[i]->active_streams < 100)
            return pool[i].get();
    }
    return NULL;
}

h2_connection *h2_pool_add(const std::string &key,
                           h2_connection *connection) {
    connection->key = key;
    connection->in_use = true;
    connection->last_used = std::chrono::steady_clock::now();
    h2_pool().push_back(h2_connection_ptr(connection));
    return connection;
}

h2_connection *h2_pool_add_shared(const std::string &key,
                                  h2_connection *connection) {
    connection->key = key;
    connection->shared = true;
    connection->in_use = false;
    connection->last_used = std::chrono::steady_clock::now();
    h2_pool().push_back(h2_connection_ptr(connection));
    return connection;
}

void h2_pool_release(h2_connection *connection) {
    if (!connection)
        return;
    connection->in_use = false;
    connection->last_used = std::chrono::steady_clock::now();
}

void h2_pool_shutdown() {
    h2_pool().clear();
}

value_t *await_task_value(value_t *task_value) {
    if (!task_value)
        return NULL;
    task_ptr task;
    if (!get_task_value(task_value, task)) {
        freeval(task_value);
        return NULL;
    }
    freeval(task_value);
    return fiber_await_task(task);
}

bool h2_write(h2_connection *connection, const std::string &data) {
    if (data.empty())
        return true;
    if (!connection->async) {
        std::vector<value_t *> args;
        args.push_back(dupval(connection->stream));
        args.push_back(newbytesval(data));
        args.push_back(io_timeout_options(connection->timeout_ms));
        value_t *written = call_io(B_io_write_all, args);
        if (!written)
            return false;
        freeval(written);
        return true;
    }
    std::vector<value_t *> args;
    args.push_back(dupval(connection->stream));
    args.push_back(newbytesval(data));
    args.push_back(io_timeout_options(connection->timeout_ms));
    value_t *task = call_io(B_io_write_async, args);
    value_t *written = await_task_value(task);
    if (!written)
        return false;
    freeval(written);
    return true;
}

value_t *h2_read(h2_connection *connection) {
    std::vector<value_t *> args;
    args.push_back(dupval(connection->stream));
    args.push_back(newintval(8192));
    args.push_back(io_timeout_options(connection->timeout_ms));
    if (!connection->async)
        return call_io(B_io_read, args);
    return await_task_value(call_io(B_io_read_async, args));
}

bool h2_session_lock(h2_connection *connection);
void h2_session_unlock(h2_connection *connection);

bool h2_session_lock(h2_connection *connection) {
    if (!connection->session_busy) {
        connection->session_busy = true;
        if (connection->closed) {
            h2_session_unlock(connection);
            return false;
        }
        return true;
    }
    task_ptr waiter = task_create();
    connection->session_waiters.push_back(waiter);
    value_t *result = fiber_await_task(waiter);
    if (!result) {
        if (task_get_state(waiter) == TASK_STATE_DONE)
            h2_session_unlock(connection);
        return false;
    }
    freeval(result);
    if (connection->closed) {
        h2_session_unlock(connection);
        return false;
    }
    return true;
}

void h2_session_unlock(h2_connection *connection) {
    while (!connection->session_waiters.empty()) {
        task_ptr waiter = connection->session_waiters.front();
        connection->session_waiters.erase(
            connection->session_waiters.begin());
        if (task_get_state(waiter) == TASK_STATE_PENDING) {
            task_complete(waiter, newboolval(true));
            return;
        }
    }
    connection->session_busy = false;
}

void h2_fail_shared_streams(h2_connection *connection,
                            const std::string &message) {
    for (std::map<int32_t, task_ptr>::iterator it =
             connection->shared_tasks.begin();
         it != connection->shared_tasks.end(); ++it) {
        if (task_get_state(it->second) == TASK_STATE_PENDING)
            task_fail(it->second, message);
    }
    connection->shared_tasks.clear();
    connection->multi_streams.clear();
    connection->shared_body_owners.clear();
    connection->shared_generator_owners.clear();
    connection->active_streams = 0;
}

void h2_shared_reader(h2_connection *connection) {
    for (;;) {
        if (!h2_session_lock(connection))
            break;
        bool stop = connection->closed ||
                    connection->active_streams == 0;
        if (stop)
            connection->reader_running = false;
        h2_session_unlock(connection);
        if (stop)
            break;
        value_t *chunk = h2_read(connection);
        if (!chunk) {
            h2_fail_shared_streams(connection,
                                   "HTTP/2 connection read failed");
            connection->closed = true;
            break;
        }
        if (chunk->type == T_null) {
            freeval(chunk);
            h2_fail_shared_streams(connection,
                                   "HTTP/2 connection closed");
            connection->closed = true;
            break;
        }
        if (chunk->type != T_bytes) {
            freeval(chunk);
            h2_fail_shared_streams(connection,
                                   "HTTP/2 read returned non-bytes");
            connection->closed = true;
            break;
        }
        std::string data = ((bytes_value_t *)chunk)->value;
        freeval(chunk);

        if (!h2_session_lock(connection))
            break;
        ssize_t consumed = nghttp2_session_mem_recv(
            connection->session, (const uint8_t *)data.data(),
            data.size());
        int rv = consumed >= 0 ? nghttp2_session_send(connection->session)
                               : -1;
        h2_session_unlock(connection);
        if (consumed < 0) {
            h2_fail_shared_streams(connection,
                                   "HTTP/2 receive failed");
            connection->closed = true;
            break;
        }
        if (rv != 0) {
            h2_fail_shared_streams(connection, "HTTP/2 send failed");
            connection->closed = true;
            break;
        }
    }
    if (connection->closed)
        h2_fail_shared_streams(connection, "HTTP/2 connection closed");
    connection->reader_running = false;
    connection->reader_task.reset();
    h2_pool_expire();
}

ssize_t send_callback(nghttp2_session *, const uint8_t *data, size_t length,
                      int, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (!h2_write(connection, std::string((const char *)data, length)))
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    return (ssize_t)length;
}

ssize_t body_read_callback(nghttp2_session *, int32_t, uint8_t *buf,
                           size_t length, uint32_t *data_flags,
                           nghttp2_data_source *source, void *) {
    out_body *body = (out_body *)source->ptr;
    size_t remaining = body->data.size() - body->offset;
    size_t take = std::min(remaining, length);
    if (take > 0) {
        memcpy(buf, body->data.data() + body->offset, take);
        body->offset += take;
    }
    if (body->offset >= body->data.size())
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    return (ssize_t)take;
}

ssize_t generator_read_callback(nghttp2_session *, int32_t, uint8_t *buf,
                                size_t length, uint32_t *data_flags,
                                nghttp2_data_source *, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (!connection->request_generator) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    for (;;) {
        if (connection->generator_offset <
            connection->generator_chunk.size()) {
            size_t remaining = connection->generator_chunk.size() -
                               connection->generator_offset;
            size_t take = std::min(remaining, length);
            memcpy(buf, connection->generator_chunk.data() +
                            connection->generator_offset, take);
            connection->generator_offset += take;
            return (ssize_t)take;
        }
        value_t *value = NULL;
        bool done = false;
        if (!generator_next_value(connection->request_generator, NULL, value,
                                  done))
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        if (done) {
            freeval(value);
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        connection->generator_chunk.clear();
        connection->generator_offset = 0;
        if (value) {
            if (value->type == T_string)
                connection->generator_chunk =
                    ((string_value_t *)value)->value;
            else if (value->type == T_bytes)
                connection->generator_chunk =
                    ((bytes_value_t *)value)->value;
            else {
                freeval(value);
                yyerror("std.http: body_stream must yield string or bytes");
                return NGHTTP2_ERR_CALLBACK_FAILURE;
            }
            freeval(value);
        }
    }
}

ssize_t generator_state_read_callback(nghttp2_session *, int32_t,
                                       uint8_t *buf, size_t length,
                                       uint32_t *data_flags,
                                       nghttp2_data_source *source, void *) {
    generator_state *state = (generator_state *)source->ptr;
    if (!state || !state->generator) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        return 0;
    }
    for (;;) {
        if (state->offset < state->chunk.size()) {
            size_t remaining = state->chunk.size() - state->offset;
            size_t take = std::min(remaining, length);
            memcpy(buf, state->chunk.data() + state->offset, take);
            state->offset += take;
            return (ssize_t)take;
        }
        value_t *value = NULL;
        bool done = false;
        if (!generator_next_value(state->generator, NULL, value, done))
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        if (done) {
            freeval(value);
            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
            return 0;
        }
        state->chunk.clear();
        state->offset = 0;
        if (value) {
            if (value->type == T_string)
                state->chunk = ((string_value_t *)value)->value;
            else if (value->type == T_bytes)
                state->chunk = ((bytes_value_t *)value)->value;
            else {
                freeval(value);
                yyerror("std.http: body_stream must yield string or bytes");
                return NGHTTP2_ERR_CALLBACK_FAILURE;
            }
            freeval(value);
        }
    }
}

value_t *make_multi_response(h2_connection::multi_response &state);


std::shared_ptr<h2_connection::server_request> server_request_at(
    h2_connection *connection, int32_t stream_id) {
    std::map<int32_t, std::shared_ptr<h2_connection::server_request>>::
        iterator it = connection->requests.find(stream_id);
    if (it == connection->requests.end())
        return std::shared_ptr<h2_connection::server_request>();
    return it->second;
}

void wake_server_body(
    const std::shared_ptr<h2_connection::server_request> &request) {
    if (!request)
        return;
    task_ptr waiter = std::move(request->body_waiter);
    request->body_waiter.reset();
    if (waiter && task_get_state(waiter) == TASK_STATE_PENDING)
        task_complete(waiter, NULL);
}

int server_on_begin_headers(nghttp2_session *, const nghttp2_frame *frame,
                            void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (frame->hd.type != NGHTTP2_HEADERS ||
        frame->headers.cat != NGHTTP2_HCAT_REQUEST)
        return 0;
    if (!server_request_at(connection, frame->hd.stream_id))
        connection->requests[frame->hd.stream_id] =
            std::make_shared<h2_connection::server_request>();
    return 0;
}

int server_on_header(nghttp2_session *, const nghttp2_frame *frame,
                     const uint8_t *name, size_t namelen,
                     const uint8_t *value, size_t valuelen, uint8_t,
                     void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (frame->hd.type != NGHTTP2_HEADERS)
        return 0;
    std::shared_ptr<h2_connection::server_request> request =
        server_request_at(connection, frame->hd.stream_id);
    if (!request) {
        request = std::make_shared<h2_connection::server_request>();
        connection->requests[frame->hd.stream_id] = request;
    }
    std::string key((const char *)name, namelen);
    std::string text((const char *)value, valuelen);
    if (key == ":method")
        request->method = text;
    else if (key == ":path")
        request->path = text;
    else if (key == ":scheme")
        request->scheme = text;
    else if (key == ":authority")
        request->authority = text;
    else if (!key.empty() && key[0] == ':')
        ; /* ignore unknown pseudo headers */
    else {
        header_pair pair;
        pair.name = lower_ascii(key);
        pair.value = text;
        request->headers.push_back(pair);
    }
    return 0;
}

int server_on_data(nghttp2_session *, uint8_t, int32_t stream_id,
                   const uint8_t *data, size_t len, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    std::shared_ptr<h2_connection::server_request> request =
        server_request_at(connection, stream_id);
    if (!request)
        return 0;
    if (request->discard_body)
        return 0;
    if (request->received_bytes + len > connection->max_body_bytes) {
        connection->failure = "request body exceeds limit";
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    request->received_bytes += len;
    if (connection->on_request_body) {
        value_t *chunk =
            newbytesval(std::string((const char *)data, len));
        value_t *result = ski_call_function(
            connection->on_request_body, std::vector<value_t *>{chunk});
        if (!result) {
            connection->failure = "on_request_body callback failed";
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        freeval(result);
        return 0;
    }
    if (connection->stream_request_body) {
        if (len != 0) {
            request->body_chunks.push_back(
                std::string((const char *)data, len));
            wake_server_body(request);
        }
        return 0;
    }
    request->body.append((const char *)data, len);
    return 0;
}

int server_on_frame_recv(nghttp2_session *, const nghttp2_frame *frame,
                         void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    if (frame->hd.type != NGHTTP2_HEADERS &&
        frame->hd.type != NGHTTP2_DATA)
        return 0;
    int32_t stream_id = frame->hd.stream_id;
    std::shared_ptr<h2_connection::server_request> request =
        server_request_at(connection, stream_id);
    if (!request)
        return 0;

    bool initial_headers =
        frame->hd.type == NGHTTP2_HEADERS &&
        frame->headers.cat == NGHTTP2_HCAT_REQUEST;
    if (initial_headers && connection->stream_request_body &&
        !request->ready_enqueued && !request->responded) {
        request->ready_enqueued = true;
        connection->ready.push_back(stream_id);
    }

    if (!(frame->hd.flags & NGHTTP2_FLAG_END_STREAM))
        return 0;
    if (request->complete || request->responded)
        return 0;
    request->complete = true;
    wake_server_body(request);
    if (!connection->stream_request_body) {
        request->ready_enqueued = true;
        connection->ready.push_back(stream_id);
    }
    return 0;
}

int server_on_stream_close(nghttp2_session *, int32_t stream_id,
                           uint32_t error_code, void *user_data) {
    h2_connection *connection = (h2_connection *)user_data;
    std::shared_ptr<h2_connection::server_request> request =
        server_request_at(connection, stream_id);
    if (request && !request->complete) {
        request->body_failed = true;
        request->body_error =
            error_code == NGHTTP2_NO_ERROR
                ? "request body stream closed"
                : "request body stream closed with error " +
                      std::to_string(error_code);
        wake_server_body(request);
    }
    connection->requests.erase(stream_id);
    connection->response_bodies.erase(stream_id);
    connection->response_streams.erase(stream_id);
    connection->multi_generators.erase(stream_id);
    return 0;
}

void setup_callbacks(nghttp2_session_callbacks *callbacks, bool client) {
    nghttp2_session_callbacks_set_send_callback(callbacks, send_callback);
    if (client) {
        nghttp2_session_callbacks_set_on_header_callback(
            callbacks, client_on_header2);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
            callbacks, client_on_data);
        nghttp2_session_callbacks_set_on_stream_close_callback(
            callbacks, client_on_stream_close);
        nghttp2_session_callbacks_set_on_frame_recv_callback(
            callbacks, client_on_frame_recv);
    } else {
        nghttp2_session_callbacks_set_on_begin_headers_callback(
            callbacks, server_on_begin_headers);
        nghttp2_session_callbacks_set_on_header_callback(
            callbacks, server_on_header);
        nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
            callbacks, server_on_data);
        nghttp2_session_callbacks_set_on_frame_recv_callback(
            callbacks, server_on_frame_recv);
        nghttp2_session_callbacks_set_on_stream_close_callback(
            callbacks, server_on_stream_close);
    }
}

bool build_nv(const std::vector<header_pair> &headers,
              std::vector<nghttp2_nv> &nva) {
    nva.clear();
    nva.reserve(headers.size());
    for (size_t i = 0; i < headers.size(); ++i) {
        nghttp2_nv nv;
        nv.name = (uint8_t *)headers[i].name.data();
        nv.value = (uint8_t *)headers[i].value.data();
        nv.namelen = headers[i].name.size();
        nv.valuelen = headers[i].value.size();
        nv.flags = NGHTTP2_NV_FLAG_NONE;
        nva.push_back(nv);
    }
    return true;
}

value_t *headers_dict(const std::vector<header_pair> &headers) {
    value_t *result = (value_t *)newdictval();
    for (size_t i = 0; i < headers.size(); ++i)
        dict_set(result, headers[i].name,
                 newstrval(headers[i].value.c_str()));
    return result;
}

value_t *set_cookie_list(const std::vector<header_pair> &headers) {
    value_t *list = (value_t *)newlistval();
    list_value_t *items = (list_value_t *)list;
    for (size_t i = 0; i < headers.size(); ++i) {
        if (headers[i].name != "set-cookie")
            continue;
        items->payload->items.push_back(
            newstrval(headers[i].value.c_str()));
    }
    return list;
}

value_t *make_response(const h2_connection &connection) {
    value_t *response = (value_t *)newdictval();
    dict_set(response, "status", newintval(connection.status));
    dict_set(response, "status_text",
             newstrval(reason_phrase(connection.status)));
    dict_set(response, "headers", headers_dict(connection.response_headers));
    dict_set(response, "body", newbytesval(connection.response_body));
    dict_set(response, "http_major", newintval(2));
    dict_set(response, "http_minor", newintval(0));
    dict_set(response, "protocol", newstrval("h2"));
    dict_set(response, "set_cookie",
             set_cookie_list(connection.response_headers));
    return response;
}

bool collect_request_headers(value_t *headers,
                             std::vector<header_pair> &out) {
    if (!headers || headers->type == T_null)
        return true;
    if (headers->type != T_dict) {
        yyerror("std.http: headers must be a dict");
        return false;
    }
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type != T_string || value->type != T_string) {
            yyerror("std.http: header names and values must be strings");
            return false;
        }
        std::string name = ((string_value_t *)key)->value;
        if (name.empty() || name[0] == ':') {
            yyerror("std.http: header names must not be pseudo headers");
            return false;
        }
        if (header_is_connection_specific(name))
            continue;
        header_pair pair;
        pair.name = lower_ascii(name);
        pair.value = ((string_value_t *)value)->value;
        out.push_back(pair);
    }
    return true;
}




} // namespace http2_internal
} // namespace ski

using namespace ski::http2_internal;

void http2_serve_connection(
    struct value_t *stream, struct value_t *handler,
    const h2_connection_config &config,
    const std::shared_ptr<http_shared_state> &shared) {
    h2_server_state state;
    state.max_requests = config.max_requests;
    state.max_per_connection = config.max_per_connection;
    state.idle_timeout_ms = config.idle_timeout_ms;
    state.stream_request_body = config.stream_request_body;
    state.on_request_body = config.on_request_body;
    state.max_body_bytes = config.max_body_bytes;
    state.handler_timeout_ms = config.handler_timeout_ms;
    state.shared = shared;
    if (config.max_concurrent_streams > 0) {
        nghttp2_settings_entry entry;
        entry.settings_id = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS;
        entry.value = (uint32_t)config.max_concurrent_streams;
        state.settings.push_back(entry);
    }
    handle_h2_server_connection(stream, 1, handler, &state);
}

value_t *http2_h2_session_builtin(
    const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || !args[0] ||
        args[0]->type == T_null || !callable_value(args[1])) {
        yyerror("std.http.h2_session expects stream, handler[, options]");
        return nullptr;
    }
    value_t *options = args.size() == 3 ? args[2] : nullptr;
    if (options && options->type != T_dict) {
        yyerror("std.http.h2_session options must be a dict");
        return nullptr;
    }
    h2_connection_config config;
    auto read_int = [&](const char *key, long long &out) -> bool {
        value_t *value = dict_get(options, key);
        if (!value)
            return true;
        if (value->type != T_int ||
            ((int_value_t *)value)->value < 0) {
            yyerror("std.http.h2_session %s must be a non-negative "
                    "integer", key);
            return false;
        }
        out = ((int_value_t *)value)->value;
        return true;
    };
    auto read_size = [&](const char *key, std::size_t &out) -> bool {
        value_t *value = dict_get(options, key);
        if (!value)
            return true;
        if (value->type != T_int ||
            ((int_value_t *)value)->value <= 0) {
            yyerror("std.http.h2_session %s must be a positive integer",
                    key);
            return false;
        }
        out = (std::size_t)((int_value_t *)value)->value;
        return true;
    };
    if (!read_int("max_requests", config.max_requests) ||
        !read_int("max_per_connection", config.max_per_connection) ||
        !read_int("idle_timeout_ms", config.idle_timeout_ms) ||
        !read_int("handler_timeout_ms", config.handler_timeout_ms) ||
        !read_int("max_concurrent_streams",
                  config.max_concurrent_streams) ||
        !read_size("max_body_bytes", config.max_body_bytes))
        return nullptr;

    bool stream_request_body = false;
    value_t *stream_body = dict_get(options, "stream_request_body");
    if (stream_body) {
        if (stream_body->type != T_bool) {
            yyerror("std.http.h2_session stream_request_body must be a "
                    "bool");
            return nullptr;
        }
        stream_request_body = ((bool_value_t *)stream_body)->value;
    }
    value_t *on_request_body = dict_get(options, "on_request_body");
    if (on_request_body && on_request_body->type == T_null)
        on_request_body = nullptr;
    if (on_request_body && !callable_value(on_request_body)) {
        yyerror("std.http.h2_session on_request_body must be a function");
        return nullptr;
    }
    if (stream_request_body && on_request_body) {
        yyerror("std.http.h2_session cannot combine stream_request_body "
                "with on_request_body");
        return nullptr;
    }
    config.stream_request_body = stream_request_body;
    config.on_request_body = on_request_body;

    auto shared = std::make_shared<http_shared_state>();
    value_t *stream = dupval(args[0]);
    http2_serve_connection(stream, args[1], config, shared);
    return newintval(shared->served.load());
}


value_t *call_http2_builtin(int functype,
                            const std::vector<value_t *> &args) {
    switch (functype) {
        case B_http2_request:
            return http2_request(args);
        case B_http2_get:
            return http2_get(args);
        case B_http2_post:
            return http2_post(args);
        case B_http2_request_async:
            return http2_request_async(args);
        case B_http2_get_async:
            return http2_get_async(args);
        case B_http2_post_async:
            return http2_post_async(args);
        case B_http2_request_many:
            return http2_request_many(args);
        case B_http2_request_many_async:
            return http2_request_many_async(args);
        case B_http2_h2_session:
            return http2_h2_session_builtin(args);
        default:
            yyerror("unknown std.http function");
            return NULL;
    }
}

void http2_shutdown() {
    h2_pool_shutdown();
}
