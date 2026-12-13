#include "http.h"
#include "builtins_support.h"

#include "builtins_io.h"
#include "http1_message.h"
#include "http1_server_host.h"
#include "http1_server_io.h"
#include "http_async.h"
#include "http_capabilities.h"
#include "http_enum.h"
#include "http_header.h"
#include "http_response.h"
#include "http_server_internal.h"
#include "net.h"
#include "net_internal.h"
#include "os_info_builtin.h"
#include "tls_server_options.h"
#include "valuetype.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace ski {
namespace http_internal {

value_t *http_serve(const std::vector<value_t *> &args,
                    std::shared_ptr<http_server_state> *out_state,
                    task_ptr *out_task);
#if SKI_HAS_REUSE_PORT
std::shared_ptr<reuse_port_server_state> create_reuse_port_server(
    const std::string &host, int port, const std::string &script,
    const std::string &entry, std::size_t workers, bool worker_vm,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    std::shared_ptr<http_server_state> config, std::string &error);
#endif

} // namespace http_internal
} // namespace ski

namespace {

constexpr long long kHttpShutdownForceGraceMs = 5000;
#if defined(_WIN32)
constexpr int kForceKillSignal = 9;
#else
constexpr int kForceKillSignal = SIGKILL;
#endif

using ski::builtins_internal::free_args;

using ski::builtins_internal::dict_get;
using ski::builtins_internal::call_net;
using ski::builtins_internal::call_io;
using ski::builtins_internal::positive_size_option;

bool callable_value(value_t *value) {
    return value && (value->type == T_func || value->type == T_builtin ||
                     value->type == T_method);
}

} // namespace

using ski::http_internal::await_task_timeout;
using ski::http_internal::await_task_value;
using ski::http_internal::body_value;
using ski::http_internal::build_server_tls_options;
using ski::http_internal::capabilities_value;
using ski::http_internal::capability_enabled;
using ski::http_internal::compute_request_id;
#if SKI_HAS_REUSE_PORT
using ski::http_internal::create_reuse_port_server;
#endif
using ski::http_internal::fill_request_context;
using ski::http_internal::http_close_tracked_connections;
using ski::http_internal::http_listen;
using ski::http_internal::http_listen_tls;
using ski::http_internal::http_platform_name;
using ski::http_internal::http_protocol_name_from_enum;
using ski::http_internal::http_serve;
using ski::http_internal::json_error_response;
using ski::http_internal::make_capabilities;
using ski::http_internal::make_header_values_dict;
using ski::http_internal::add_header_value;
using ski::http_internal::parse_tls_certs;
using ski::http_internal::read_protocol_option;
using ski::http_internal::request_unsupported_feature;
using ski::http_internal::start_http_server;
using ski::http_internal::thread_server_response;

bool http_protocol_name_from_value(value_t *value, std::string &out) {
    return http_protocol_name_from_enum(value, out);
}

value_t *new_header_values_dict() {
    return make_header_values_dict();
}

void header_values_add(value_t *values, const std::string &name,
                       const std::string &value) {
    add_header_value(values, name, value);
}

std::string http_request_id(value_t *header_values) {
    return compute_request_id(header_values);
}

void add_request_context(value_t *request, const std::string &target,
                         value_t *header_values) {
    fill_request_context(request, target, header_values);
}

value_t *http_json_error_response(long long status, const std::string &code,
                                  const std::string &message,
                                  const std::string &request_id) {
    return json_error_response(status, code, message, request_id);
}

/* Unified server model -------------------------------------------------- *
 * The public server API is model-first.  A server is configured with a
 * model (fiber / threads / processes), a strategy (dispatch / reuse_port)
 * and a protocol (auto / http1 / http2).  The protocol is a layer below the
 * model and is selected per connection by make_http_protocol_config().
 */
value_t *http_server_capabilities_value(const http_capabilities &caps) {
    return capabilities_value(caps);
}

value_t *http_server_thread_response(int status, const std::string &message) {
    return thread_server_response(status, message);
}

bool http_server_request_unsupported_feature(value_t *request,
                                             std::string &message,
                                             bool allow_sse,
                                             bool allow_websocket) {
    return request_unsupported_feature(request, message, allow_sse,
                                       allow_websocket);
}

bool http_server_body_value(value_t *value, std::string &out,
                            const char *who) {
    return body_value(value, out, who);
}

value_t *http_server_net_call(int functype, std::vector<value_t *> args) {
    return call_net(functype, std::move(args));
}

value_t *http_server_io_call(int functype, std::vector<value_t *> args) {
    return call_io(functype, std::move(args));
}

bool http_server_parse_tls_certs(
    value_t *dict, const char *who,
    std::vector<ski_tls_server_options::sni_cert> &out) {
    return parse_tls_certs(dict, who, out);
}

task_ptr http_server_start_http_server(
    value_t *socket, value_t *handler,
    std::shared_ptr<http_server_state> state, const std::string &cert_file,
    const std::string &key_file, const std::string &client_ca_file,
    const std::string &client_auth, const std::vector<std::string> &alpn,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    const http_connection_fn &connection_fn) {
    return start_http_server(socket, handler, std::move(state), cert_file,
                             key_file, client_ca_file, client_auth, alpn,
                             sni_certs, connection_fn);
}

std::string http_server_read_protocol_option(
    value_t *options, value_t *server, const std::string &fallback) {
    return read_protocol_option(options, server, fallback);
}

std::string http_server_platform_name() { return http_platform_name(); }

#if SKI_HAS_REUSE_PORT

std::shared_ptr<reuse_port_server_state> http_server_create_reuse_port_server(
    const std::string &host, int port, const std::string &script,
    const std::string &entry, std::size_t workers, bool worker_vm,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    std::shared_ptr<http_server_state> config, std::string &error) {
    return create_reuse_port_server(host, port, script, entry, workers,
                                    worker_vm, cert_file, key_file,
                                    client_ca_file, client_auth, sni_certs,
                                    std::move(config), error);
}
#endif

value_t *http_server_await_task(value_t *task_value) {
    return await_task_value(task_value);
}

value_t *http_server_serve_fiber(
    const std::vector<value_t *> &args,
    std::shared_ptr<http_server_state> *out_state, task_ptr *out_task) {
    return http_serve(args, out_state, out_task);
}

value_t *http_server_serve_threads(const std::vector<value_t *> &args) {
    return http_serve_threads(args);
}

value_t *http_server_unsupported_handler(const std::string &message) {
    return thread_server_response(501, message);
}

bool http_server_await_timeout(const task_ptr &task, long long timeout_ms) {
    return await_task_timeout(task, timeout_ms);
}

int http_server_force_kill_signal() { return kForceKillSignal; }

long long http_server_shutdown_force_grace_ms() {
    return kHttpShutdownForceGraceMs;
}

void http_server_close_tracked_connections(
    const std::shared_ptr<http_server_state> &state) {
    http_close_tracked_connections(state);
}

bool http_server_positive_size_option(value_t *options, const char *key,
                                      std::size_t &out) {
    return positive_size_option(options, key, out);
}

bool http_server_callable_value(value_t *value) {
    return callable_value(value);
}

value_t *http_server_listen(const std::vector<value_t *> &args) {
    return http_listen(args);
}

value_t *http_server_listen_tls(const std::vector<value_t *> &args) {
    return http_listen_tls(args);
}

http_capabilities http_server_make_capabilities(
    const std::string &strategy, bool tls, bool http2, bool stream_body) {
    return make_capabilities(strategy, tls, http2, stream_body);
}

bool http_server_capability_enabled(const http_capabilities &caps,
                                    const std::string &name) {
    return capability_enabled(caps, name);
}


