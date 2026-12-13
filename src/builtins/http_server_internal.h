#ifndef SKI_HTTP_SERVER_INTERNAL_H
#define SKI_HTTP_SERVER_INTERNAL_H

#include "http.h"
#include "task.h"
#include "valuetype.h"

#include "tls_server_options.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* Server runtime state shared by the HTTP protocol implementation and the
 * standalone server entry point in http_server.cpp. */
struct http_connection_registry {
    std::mutex mutex;
    std::vector<value_t *> streams;
};

struct http_server_state {
    long long max_requests = 0;
    long long max_per_connection = 100;
    long long idle_timeout_ms = 0;
    long long handler_timeout_ms = 0;
    long long max_connections = 0;
    bool stream_request_body = false;
    value_t *on_request_body = NULL;
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    bool http2_enabled = false;
    std::string protocol = "http1";
    long long h2_max_concurrent_streams = 16;
    bool unsupported_501 = false;
    std::string unsupported_message;
    std::shared_ptr<http_shared_state> shared;
    std::shared_ptr<std::atomic<bool>> force_stop =
        std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<http_connection_registry> tracked_connections =
        std::make_shared<http_connection_registry>();
};

struct thread_pool_link;

#if SKI_HAS_REUSE_PORT

struct reuse_port_server_state
    : std::enable_shared_from_this<reuse_port_server_state> {
    std::shared_ptr<http_shared_state> shared;
    std::shared_ptr<http_server_state> config;
    std::string host;
    int port = 0;
    std::string cert_file;
    std::string key_file;
    std::string client_ca_file;
    std::string client_auth;
    std::vector<ski_tls_server_options::sni_cert> certs;
    std::string script;
    std::string entry = "handle";
    bool worker_vm = false;
    bool http2_enabled = false;
    bool unsupported_501 = false;
    std::string unsupported_message;
    std::size_t worker_count = 0;
    std::vector<std::thread> threads;
    std::mutex mutex;
    std::condition_variable cv;
    std::size_t ready = 0;
    bool startup_failed = false;
    std::string startup_error;
    bool joined = false;
    std::atomic<long long> alive{0};
    std::atomic<long long> active{0};
    std::atomic<long long> completed{0};
    std::atomic<long long> failed{0};

    ~reuse_port_server_state() {
        stop_server();
        join_server();
    }

    void stop_server() {
        if (shared)
            shared->stopping.store(true);
    }

    bool wait_server(long long timeout_ms) {
        if (timeout_ms <= 0) {
            while (alive.load() > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return true;
        }
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (alive.load() > 0) {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    void join_server() {
        bool should_join = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!joined) {
                joined = true;
                should_join = true;
            }
        }
        if (!should_join)
            return;
        for (std::thread &thread : threads) {
            if (thread.joinable())
                thread.join();
        }
    }

    long long alive_workers() const { return alive.load(); }
    long long active_requests() const { return active.load(); }
    long long completed_requests() const { return completed.load(); }
    long long failed_requests() const { return failed.load(); }
    std::size_t workers() const { return worker_count; }
    std::shared_ptr<http_shared_state> shared_state() const {
        return shared;
    }
    std::size_t max_requests() const {
        return config ? (std::size_t)config->max_requests : 0;
    }
};

#endif

struct thread_server_state : std::enable_shared_from_this<thread_server_state> {
    std::shared_ptr<thread_pool_link> pool;
    std::shared_ptr<http_server_state> http;
    task_ptr server_task;
    std::string script;
    std::string strategy = "pool";
    long long worker_timeout_ms = 30000;
    bool joined = false;
    bool tls = false;
    bool unsupported_501 = false;
    std::string unsupported_message;
    std::mutex mutex;
    value_t *on_request_body = nullptr;
#if SKI_HAS_REUSE_PORT
    std::shared_ptr<reuse_port_server_state> reuse;
#endif

    ~thread_server_state() {
        freeval(on_request_body);
        on_request_body = nullptr;
#if SKI_HAS_REUSE_PORT
        if (reuse) {
            reuse->stop_server();
            reuse->join_server();
        }
#endif
    }
};

struct process_server_state
    : std::enable_shared_from_this<process_server_state> {
    std::string strategy;
    bool tls = false;
    bool unsupported_501 = false;
    std::string unsupported_message;
    std::shared_ptr<http_shared_state> shared;
    long long workers = 0;
    long long max_requests = 0;
    std::string script;
    std::string entry = "handle";

    value_t *pool = nullptr;
    task_ptr server_task;
    std::shared_ptr<http_server_state> http;
    bool pool_shutdown = false;

    std::vector<value_t *> children;
    bool joined = false;
    std::mutex mutex;

    ~process_server_state();
};

struct http_capabilities {
    bool http1 = true;
    bool http2 = false;
    bool tls = false;
    bool keep_alive = true;
    bool stream_request_body = false;
    bool stream_response = false;
    bool websocket = false;
    bool sse = false;
    bool raw_socket = false;
    bool reuse_port = false;
    bool dispatch = true;
    std::string strategy;
    std::vector<std::string> strategies;
    std::string platform;
};

struct unified_server_state
    : std::enable_shared_from_this<unified_server_state> {
    std::string model;
    std::string strategy;
    std::string protocol;
    bool tls = false;
    bool started = false;
    bool joined = false;
    bool stream_request_body = false;
    bool unsupported_501 = false;
    long long served = 0;
    std::string unsupported_message;
    value_t *config = nullptr;
    value_t *listener = nullptr;
    value_t *handler = nullptr;
    value_t *inner = nullptr;
    std::vector<value_t *> start_args;
    task_ptr fiber_task;
    std::shared_ptr<http_server_state> fiber_state;
    std::mutex mutex;

    ~unified_server_state() {
        for (value_t *value : start_args)
            freeval(value);
        if (config)
            freeval(config);
        if (listener)
            freeval(listener);
        if (handler)
            freeval(handler);
        if (inner)
            freeval(inner);
    }
};

/* http_server.cpp entry point and the small set of stable adapters it needs
 * from the protocol implementation. */
value_t *http_server_create(const std::vector<value_t *> &args);

bool http_server_positive_size_option(value_t *options, const char *key,
                                      std::size_t &out);
bool http_server_callable_value(value_t *value);
value_t *http_server_listen(const std::vector<value_t *> &args);
value_t *http_server_listen_tls(const std::vector<value_t *> &args);
http_capabilities http_server_make_capabilities(
    const std::string &strategy, bool tls, bool http2, bool stream_body);
bool http_server_capability_enabled(const http_capabilities &caps,
                                    const std::string &name);
value_t *http_server_wrap_state(
    const std::shared_ptr<unified_server_state> &state);

value_t *http_server_capabilities_value(const http_capabilities &caps);
value_t *http_server_await_task(value_t *task_value);
value_t *http_server_serve_fiber(
    const std::vector<value_t *> &args,
    std::shared_ptr<http_server_state> *out_state, task_ptr *out_task);
value_t *http_server_serve_threads(const std::vector<value_t *> &args);
value_t *http_server_serve_processes(const std::vector<value_t *> &args);
value_t *http_server_unsupported_handler(const std::string &message);
bool http_server_await_timeout(const task_ptr &task, long long timeout_ms);
int http_server_force_kill_signal();
long long http_server_shutdown_force_grace_ms();
void http_server_close_tracked_connections(
    const std::shared_ptr<http_server_state> &state);
void process_server_close_pool(process_server_state *server);
value_t *new_process_server_value(
    const std::shared_ptr<process_server_state> &server);
value_t *new_thread_server_value(
    const std::shared_ptr<thread_server_state> &server);
std::shared_ptr<http_shared_state> http_server_map_shared_state_file(
    const std::string &path, bool create, std::string &error);
std::shared_ptr<http_shared_state> map_shared_state_file(
    const std::string &path, bool create, std::string &error);
std::string http_server_escape_ski_string(const std::string &text);
std::string http_server_make_worker_bootstrap(const std::string &script,
                                              const std::string &entry);
bool http_server_write_worker_bootstrap(const std::string &source,
                                        std::string &path,
                                        std::string &error);
value_t *http_server_thread_response(int status, const std::string &message);
bool read_server_strategy(value_t *value, std::string &out, const char *who);
bool read_server_model(value_t *value, std::string &out, const char *who);
value_t *server_model_enum(const std::string &model);
value_t *http_protocol_enum(const std::string &protocol);
bool read_server_unsupported_policy(value_t *value, std::string &out,
                                    const char *who);
value_t *server_strategy_enum(const std::string &strategy);
std::string make_reuse_port_bootstrap(
    const std::string &host, long long port, const std::string &script,
    const std::string &entry, long long max_requests,
    long long max_per_connection, long long idle_timeout_ms,
    long long max_connections, std::size_t max_header_bytes,
    std::size_t max_headers, std::size_t max_body_bytes,
    long long h2_max_concurrent_streams, const std::string &protocol,
    bool stream_request_body, const std::string &shared_path,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    bool unsupported_501, const std::string &unsupported_message);bool http_server_request_unsupported_feature(value_t *request,
                                             std::string &message,
                                             bool allow_sse,
                                             bool allow_websocket = false);
bool http_server_body_value(value_t *value, std::string &out,
                            const char *who);
value_t *thread_dispatch(const std::shared_ptr<thread_server_state> &server,
                         const std::vector<value_t *> &args);
value_t *http_server_net_call(int functype, std::vector<value_t *> args);
value_t *http_server_io_call(int functype, std::vector<value_t *> args);
using http_connection_fn = std::function<void(
    value_t *, value_t *, http_server_state *)>;
bool http_server_parse_tls_certs(
    value_t *dict, const char *who,
    std::vector<ski_tls_server_options::sni_cert> &out);
task_ptr http_server_start_http_server(
    value_t *socket, value_t *handler,
    std::shared_ptr<http_server_state> state, const std::string &cert_file,
    const std::string &key_file, const std::string &client_ca_file = {},
    const std::string &client_auth = {},
    const std::vector<std::string> &alpn = {},
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs = {},
    const http_connection_fn &connection_fn = {});
std::string http_server_read_protocol_option(
    value_t *options, value_t *server, const std::string &fallback);
std::string http_server_platform_name();
#if SKI_HAS_REUSE_PORT
std::shared_ptr<reuse_port_server_state> http_server_create_reuse_port_server(
    const std::string &host, int port, const std::string &script,
    const std::string &entry, std::size_t workers, bool worker_vm,
    const std::string &cert_file, const std::string &key_file,
    const std::string &client_ca_file, const std::string &client_auth,
    const std::vector<ski_tls_server_options::sni_cert> &sni_certs,
    std::shared_ptr<http_server_state> config, std::string &error);
#endif
value_t *http_serve_threads(const std::vector<value_t *> &args);

#endif
