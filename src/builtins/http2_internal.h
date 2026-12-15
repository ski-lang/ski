#ifndef SKI_HTTP2_INTERNAL_H
#define SKI_HTTP2_INTERNAL_H

#include "http2.h"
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

namespace ski {
namespace http2_internal {

/* Max response/request body bytes kept in memory per stream. */
constexpr std::size_t DEFAULT_MAX_BODY_BYTES = 16 * 1024 * 1024;

struct h2_tls_sni_cert {
    std::string server_name;
    std::string cert_file;
    std::string key_file;
};

struct url_parts {
    std::string host;
    std::string authority;
    int port = 80;
    std::string path = "/";
    bool tls = false;
};

struct header_pair {
    std::string name;
    std::string value;
};

struct out_body {
    std::string data;
    size_t offset = 0;
};

struct generator_state {
    generator_ptr generator;
    std::string chunk;
    size_t offset = 0;
};

struct h2_connection {
    value_t *stream = NULL;
    nghttp2_session *session = NULL;
    bool async = false;
    long long timeout_ms = 0;

    /* client response state */
    int32_t stream_id = -1;
    bool done = false;
    int status = 0;
    std::vector<header_pair> response_headers;
    std::string response_body;
    std::string failure;
    bool goaway = false;
    int32_t goaway_last_stream_id = 0;
    bool peer_settings_received = false;
    std::size_t max_body_bytes = DEFAULT_MAX_BODY_BYTES;
    std::size_t received_body_bytes = 0;
    value_t *on_body = NULL;
    out_body request_body;
    generator_ptr request_generator;
    std::string generator_chunk;
    std::size_t generator_offset = 0;

    /* client multiplexed request state */
    bool multi_mode = false;
    struct multi_response {
        bool done = false;
        int status = 0;
        std::vector<header_pair> headers;
        std::string body;
        std::string failure;
        value_t *on_body = NULL;
        std::size_t received_bytes = 0;
        std::size_t max_body_bytes = DEFAULT_MAX_BODY_BYTES;
    };
    std::map<int32_t, multi_response> multi_streams;
    std::vector<std::shared_ptr<out_body>> multi_request_bodies;
    std::map<int32_t, std::shared_ptr<generator_state>>
        multi_generators;

    /* client pool state */
    std::string key;
    bool in_use = false;
    std::chrono::steady_clock::time_point last_used;

    /* shared async connection state */
    bool shared = false;
    bool reader_running = false;
    bool closed = false;
    bool stream_closed = false;
    int active_streams = 0;
    task_ptr reader_task;
    bool session_busy = false;
    int users = 0;
    std::vector<task_ptr> session_waiters;
    std::map<int32_t, task_ptr> shared_tasks;
    std::map<int32_t, std::shared_ptr<out_body>> shared_body_owners;
    std::map<int32_t, std::shared_ptr<generator_state>>
        shared_generator_owners;

    /* server request state */
    struct server_request {
        std::string method;
        std::string path;
        std::string scheme;
        std::string authority;
        std::vector<header_pair> headers;
        std::string request_id;
        std::string trace_id;
        std::string body;
        std::deque<std::string> body_chunks;
        task_ptr body_waiter;
        bool body_failed = false;
        std::string body_error;
        std::size_t received_bytes = 0;
        bool complete = false;
        bool responded = false;
        bool ready_enqueued = false;
        bool discard_body = false;
        std::chrono::steady_clock::time_point handler_started;
    };
    std::map<int32_t, std::shared_ptr<server_request>> requests;
    std::vector<int32_t> ready;
    bool stream_request_body = false;
    value_t *on_request_body = NULL;
    std::map<int32_t, out_body> response_bodies;
    std::map<int32_t, generator_state> response_streams;
};

void h2_release_connection(h2_connection *connection);

struct h2_connection_deleter {
    void operator()(h2_connection *connection) const {
        h2_release_connection(connection);
        delete connection;
    }
};

typedef std::unique_ptr<h2_connection, h2_connection_deleter>
    h2_connection_ptr;

std::vector<h2_connection_ptr> &h2_pool();

bool dict_has_header(value_t *headers, const char *name);
std::string dict_header_value(value_t *headers, const char *name);
value_t *copy_header_dict(value_t *headers);
void dict_delete(value_t *dict, const char *key);
bool apply_http2_decompression(value_t *response);
bool build_h2_settings(value_t *settings, bool server,
                       std::vector<nghttp2_settings_entry> &entries);
std::string h2_settings_tag(
    const std::vector<nghttp2_settings_entry> &settings);
bool option_bool(value_t *options, const char *key, bool fallback);
std::string option_string(value_t *options, const char *key);
bool parse_h2_tls_certs(value_t *dict, const char *who,
                        std::vector<h2_tls_sni_cert> &out);
value_t *h2_tls_certs_value(const std::vector<h2_tls_sni_cert> &certs);
bool body_value(value_t *value, std::string &out, const char *who);
bool parse_url(const std::string &url, url_parts &parts, std::string &error);
bool header_is_connection_specific(const std::string &name);

/* Client pool and exchange engine. */
int client_on_data(nghttp2_session *, uint8_t, int32_t stream_id,
                   const uint8_t *data, size_t len, void *user_data);
int client_on_stream_close(nghttp2_session *, int32_t stream_id,
                           uint32_t error_code, void *user_data);
int client_on_frame_recv(nghttp2_session *, const nghttp2_frame *frame,
                         void *user_data);
int client_on_header2(nghttp2_session *, const nghttp2_frame *frame,
                      const uint8_t *name, size_t namelen,
                      const uint8_t *value, size_t valuelen, uint8_t,
                      void *user_data);
ssize_t generator_read_callback(nghttp2_session *, int32_t, uint8_t *buf,
                                size_t length, uint32_t *data_flags,
                                nghttp2_data_source *, void *user_data);
h2_connection *h2_pool_add(const std::string &key,
                           h2_connection *connection);
h2_connection *h2_pool_add_shared(const std::string &key,
                                  h2_connection *connection);
const char *reason_phrase(int status);
std::map<std::string, task_ptr> &h2_connecting();
void h2_pool_discard(h2_connection *connection);
void h2_pool_expire();
void h2_pool_release(h2_connection *connection);
h2_connection *h2_pool_acquire(const std::string &key);
h2_connection *h2_pool_acquire_shared(const std::string &key);
bool h2_session_lock(h2_connection *connection);
void h2_session_unlock(h2_connection *connection);
void h2_fail_shared_streams(h2_connection *connection,
                            const std::string &message);
void h2_shared_reader(h2_connection *connection);
bool h2_write(h2_connection *connection, const std::string &data);
value_t *make_response(const h2_connection &connection);
value_t *set_cookie_list(const std::vector<header_pair> &headers);
bool collect_request_headers(value_t *headers,
                             std::vector<header_pair> &out);
bool open_client_connection(
    h2_connection *connection, const url_parts &url, bool async,
    bool tls_verify, const std::string &tls_ca_file,
    const std::string &tls_cert_file, const std::string &tls_key_file,
    long long timeout_ms,
    const std::vector<nghttp2_settings_entry> &settings);
value_t *exchange_once(h2_connection *connection,
                       const std::string &method, const url_parts &url,
                       value_t *headers, const std::string &body,
                       std::size_t max_body_bytes, value_t *on_body,
                       const generator_ptr &body_generator);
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
                         bool *used_existing);

/* Client exchange engine (http2.cpp). */
value_t *exchange(const std::string &method, const std::string &url_text,
                  value_t *options, value_t *body_override, bool async);
value_t *exchange_many(value_t *requests, value_t *options, bool async);
value_t *make_multi_response(h2_connection::multi_response &state);

/* Server runtime state shared with the connection entry point. */
struct h2_server_state {
    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    long long handler_timeout_ms = 0;
    long long max_connections = 0;
    long long served = 0;
    bool stopping = false;
    bool stream_request_body = false;
    value_t *on_request_body = NULL;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    std::vector<nghttp2_settings_entry> settings;
    std::shared_ptr<http_shared_state> shared;

    bool stopping_now() const {
        return shared ? shared->stopping.load() : stopping;
    }
    void request_stop() {
        if (shared)
            shared->stopping.store(true);
        else
            stopping = true;
    }
    long long served_now() const {
        return shared ? shared->served.load() : served;
    }
    void note_served() {
        if (shared)
            shared->served.fetch_add(1);
        else
            ++served;
    }
};

void handle_h2_server_connection(value_t *stream, long long connection_id,
                                 value_t *handler, h2_server_state *state);

/* Shared runtime helpers used across the HTTP/2 units. */
bool await_task_with_timeout(const task_ptr &task, long long timeout_ms);
bool callable_value(value_t *value);
value_t *await_task_value(value_t *task_value);
value_t *h2_read(h2_connection *connection);
ssize_t body_read_callback(nghttp2_session *, int32_t, uint8_t *buf,
                           size_t length, uint32_t *data_flags,
                           nghttp2_data_source *source, void *);
ssize_t generator_state_read_callback(nghttp2_session *, int32_t,
                                      uint8_t *buf, size_t length,
                                      uint32_t *data_flags,
                                      nghttp2_data_source *source, void *);
std::shared_ptr<h2_connection::server_request> server_request_at(
    h2_connection *connection, int32_t stream_id);
void wake_server_body(
    const std::shared_ptr<h2_connection::server_request> &request);
void setup_callbacks(nghttp2_session_callbacks *callbacks, bool client);
value_t *headers_dict(const std::vector<header_pair> &headers);
bool build_nv(const std::vector<header_pair> &headers,
              std::vector<nghttp2_nv> &out);

/* Public API wrappers (http2_api.cpp). */
value_t *http2_request(const std::vector<value_t *> &args);
value_t *http2_get(const std::vector<value_t *> &args);
value_t *http2_post(const std::vector<value_t *> &args);
value_t *http2_request_async(const std::vector<value_t *> &args);
value_t *http2_get_async(const std::vector<value_t *> &args);
value_t *http2_post_async(const std::vector<value_t *> &args);
value_t *http2_request_many(const std::vector<value_t *> &args);
value_t *http2_request_many_async(const std::vector<value_t *> &args);
value_t *http2_listen(const std::vector<value_t *> &args);

} // namespace http2_internal
} // namespace ski

#endif
