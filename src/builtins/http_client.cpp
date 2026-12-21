#include "http.h"
#include "builtins_support.h"

#include "builtin_ids.h"
#include "builtins_io.h"
#include "dict.h"
#include "eval.h"
#include "fiber.h"
#include "io_options.h"
#include "net.h"
#include "net_internal.h"
#include "repl.h"
#include "task.h"
#ifdef SKI_ENABLE_HTTP2
#include "http2.h"
#endif
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif
#include "valuetype.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using ski::builtins_internal::close_socket;
using ski::builtins_internal::free_args;

using ski::builtins_internal::call_net;
using ski::builtins_internal::call_io;

#ifdef SKI_ENABLE_TLS
using ski::builtins_internal::call_tls;
#endif

using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;

bool skipped_key(const std::string &key,
                 const std::vector<std::string> &skip) {
    for (const std::string &item : skip) {
        if (item == key)
            return true;
    }
    return false;
}

value_t *clone_dict(value_t *dict,
                    const std::vector<std::string> &skip = {}) {
    if (!dict || dict->type != T_dict)
        return NULL;
    dict_value_t *source = (dict_value_t *)dict;
    dict_value_t *copy = newdictval();
    for (size_t i = 0; i < source->payload->items.size(); ++i) {
        value_t *key = source->payload->items[i].first;
        if (key->type != T_string ||
            skipped_key(((string_value_t *)key)->value, skip))
            continue;
        dict_append_item(copy, dupval(key),
                         dupval(source->payload->items[i].second));
    }
    return (value_t *)copy;
}

/* Protocol probes are best-effort: their errors must not leak into the real
 * request that follows a successful or failed negotiation. */
bool without_errors(const std::function<bool()> &body) {
    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    bool result = body();
    eval_capture_result captured = eval_capture_end(snapshot);
    freeval(captured.error);
    return result;
}

enum protocol_choice { PROTOCOL_AUTO, PROTOCOL_HTTP1, PROTOCOL_HTTP2 };

long long probe_timeout_ms(value_t *options) {
    value_t *value = dict_get(options, "timeout_ms");
    if (value && value->type == T_int &&
        ((int_value_t *)value)->value > 0)
        return ((int_value_t *)value)->value;
    return 1000;
}

bool parse_client_url(const std::string &url, std::string &host, int &port,
                      bool &tls) {
    std::size_t scheme_length = 0;
    if (url.starts_with("http://")) {
        tls = false;
        port = 80;
        scheme_length = 7;
    } else if (url.starts_with("https://")) {
        tls = true;
        port = 443;
        scheme_length = 8;
    } else {
        return false;
    }
    std::string rest = url.substr(scheme_length);
    std::size_t slash = rest.find('/');
    std::string authority =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;

    std::string port_text;
    if (authority[0] == '[') {
        std::size_t close = authority.find(']');
        if (close == std::string::npos)
            return false;
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':')
                return false;
            port_text = authority.substr(close + 2);
        }
    } else {
        std::size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            if (authority.find(':') != colon)
                return false;
            host = authority.substr(0, colon);
            port_text = authority.substr(colon + 1);
        } else {
            host = authority;
        }
    }
    if (host.empty())
        return false;
    if (!port_text.empty()) {
        char *end = NULL;
        errno = 0;
        long value = std::strtol(port_text.c_str(), &end, 10);
        if (errno != 0 || !end || *end != '\0' || value <= 0 ||
            value > 65535)
            return false;
        port = (int)value;
    }
    return true;
}

std::mutex protocol_cache_mutex;
std::map<std::string, protocol_choice> protocol_cache;

std::string protocol_cache_key(const std::string &url) {
    std::string host;
    int port = 0;
    bool tls = false;
    if (!parse_client_url(url, host, port, tls))
        return std::string();
    return std::string(tls ? "https://" : "http://") + host + ":" +
           std::to_string(port);
}

bool cached_protocol(const std::string &url, protocol_choice &protocol) {
    std::string key = protocol_cache_key(url);
    if (key.empty())
        return false;
    std::lock_guard<std::mutex> lock(protocol_cache_mutex);
    auto found = protocol_cache.find(key);
    if (found == protocol_cache.end())
        return false;
    protocol = found->second;
    return true;
}

void remember_protocol(const std::string &url, protocol_choice protocol) {
    std::string key = protocol_cache_key(url);
    if (key.empty())
        return;
    std::lock_guard<std::mutex> lock(protocol_cache_mutex);
    protocol_cache[key] = protocol;
}

#ifdef SKI_ENABLE_TLS
bool probe_alpn(const std::string &host, int port, value_t *tls_options,
                long long timeout_ms) {
    bool selected_h2 = false;
    without_errors([&]() {
        std::vector<value_t *> connect_args;
        connect_args.push_back(newstrval(host.c_str()));
        connect_args.push_back(newintval(port));
        connect_args.push_back(newintval(timeout_ms));
        value_t *client = call_net(B_net_tcp_connect, connect_args);
        if (!client)
            return false;

        value_t *options = tls_options ? clone_dict(tls_options)
                                       : (value_t *)newdictval();
        if (!options) {
            close_socket(client);
            freeval(client);
            return false;
        }
        list_value_t *alpn = newlistval();
        alpn->payload->items.push_back(newstrval("h2"));
        alpn->payload->items.push_back(newstrval("http/1.1"));
        dict_set(options, "alpn", (value_t *)alpn);

        std::vector<value_t *> tls_args;
        tls_args.push_back(dupval(client));
        tls_args.push_back(newstrval(host.c_str()));
        tls_args.push_back(options);
        value_t *stream = call_tls(B_tls_client, tls_args);
        if (!stream) {
            close_socket(client);
            freeval(client);
            return false;
        }
        freeval(client);

        std::vector<value_t *> alpn_args;
        alpn_args.push_back(dupval(stream));
        value_t *selected = call_tls(B_tls_alpn, alpn_args);
        if (selected && selected->type == T_string &&
            std::strcmp(((string_value_t *)selected)->value, "h2") == 0)
            selected_h2 = true;
        freeval(selected);

        close_socket(stream);
        freeval(stream);
        return true;
    });
    return selected_h2;
}
#endif

bool probe_h2c(const std::string &host, int port, long long timeout_ms) {
    bool h2 = false;
    without_errors([&]() {
        std::vector<value_t *> connect_args;
        connect_args.push_back(newstrval(host.c_str()));
        connect_args.push_back(newintval(port));
        connect_args.push_back(newintval(timeout_ms));
        value_t *socket = call_net(B_net_tcp_connect, connect_args);
        if (!socket)
            return false;

        std::string preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
        preface += std::string(9, '\0');
        preface[preface.size() - 9] = '\0';
        preface[preface.size() - 8] = '\0';
        preface[preface.size() - 7] = '\4';
        preface[preface.size() - 6] = '\4';

        std::vector<value_t *> write_args;
        write_args.push_back(dupval(socket));
        write_args.push_back(newbytesval(preface));
        write_args.push_back(io_timeout_options(timeout_ms));
        value_t *written = call_io(B_io_write_all, write_args);
        if (!written) {
            close_socket(socket);
            freeval(socket);
            return false;
        }
        freeval(written);

        std::string data;
        for (int attempt = 0; attempt < 4 && data.size() < 9; ++attempt) {
            std::vector<value_t *> read_args;
            read_args.push_back(dupval(socket));
            read_args.push_back(newintval(9));
            read_args.push_back(io_timeout_options(timeout_ms));
            value_t *chunk = call_io(B_io_read, read_args);
            if (!chunk)
                break;
            if (chunk->type == T_null || chunk->type != T_bytes) {
                freeval(chunk);
                break;
            }
            data += ((bytes_value_t *)chunk)->value;
            freeval(chunk);
        }

        if (data.size() >= 9) {
            unsigned char length0 = (unsigned char)data[0];
            unsigned char length1 = (unsigned char)data[1];
            unsigned char length2 = (unsigned char)data[2];
            unsigned char type = (unsigned char)data[3];
            std::size_t length =
                ((std::size_t)length0 << 16) | ((std::size_t)length1 << 8) |
                length2;
            if (type == 0x04 && length <= 16384)
                h2 = true;
        }

        close_socket(socket);
        freeval(socket);
        return true;
    });
    return h2;
}

protocol_choice protocol_from_options(value_t *options, bool &ok) {
    ok = true;
    value_t *value = dict_get(options, "protocol");
    if (!value)
        return PROTOCOL_AUTO;
    std::string name;
    if (!http_protocol_name_from_value(value, name)) {
        yyerror("std.http: protocol must be std.http.Protocol");
        ok = false;
        return PROTOCOL_AUTO;
    }
    if (name == "auto")
        return PROTOCOL_AUTO;
    if (name == "http1")
        return PROTOCOL_HTTP1;
    if (name == "http2")
        return PROTOCOL_HTTP2;
    yyerror("std.http: unknown protocol '%s'", name.c_str());
    ok = false;
    return PROTOCOL_AUTO;
}

bool resolve_protocol(protocol_choice requested, value_t *options,
                      const std::string &url, protocol_choice &resolved,
                      bool &fallback_allowed) {
    fallback_allowed = false;
    if (requested != PROTOCOL_AUTO) {
        resolved = requested;
        return true;
    }
    std::string host;
    int port = 80;
    bool tls = false;
    if (!parse_client_url(url, host, port, tls)) {
        yyerror("std.http: only http:// and https:// URLs are supported");
        return false;
    }
    if (cached_protocol(url, resolved))
        return true;

    long long timeout_ms = probe_timeout_ms(options);
    (void)timeout_ms;
    if (tls) {
#ifdef SKI_ENABLE_TLS
        resolved = probe_alpn(host, port, dict_get(options, "tls"), timeout_ms)
                       ? PROTOCOL_HTTP2
                       : PROTOCOL_HTTP1;
#else
        resolved = PROTOCOL_HTTP1;
#endif
        remember_protocol(url, resolved);
        return true;
    }

    /* A dedicated h2c probe consumes a connection, which breaks servers that
     * only accept one connection (common in tests and inetd-style services).
     * Try HTTP/1.1 first; only if that fails do we probe with an h2c preface.
     * An h2c server rejects the HTTP/1.1 bytes before processing the request,
     * so the later HTTP/2 attempt never duplicates a non-idempotent request. */
    resolved = PROTOCOL_HTTP1;
    fallback_allowed = true;
    return true;
}

bool positive_int(value_t *value, const char *name) {
    if (!value || value->type != T_int ||
        ((int_value_t *)value)->value <= 0) {
        yyerror("std.http: %s must be a positive integer", name);
        return false;
    }
    return true;
}

value_t *prepare_options(value_t *options, protocol_choice protocol, bool &ok) {
    ok = true;
    if (!options)
        return NULL;
    if (options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        ok = false;
        return NULL;
    }

    if (protocol == PROTOCOL_HTTP1) {
        if (dict_get(options, "settings") ||
            dict_get(options, "max_connections")) {
            yyerror("std.http: settings and max_connections require "
                    "protocol \"http2\"");
            ok = false;
            return NULL;
        }
    } else if (protocol == PROTOCOL_HTTP2) {
        static const char *unsupported[] = {"follow_redirects",
                                            "max_redirects", "upgrade"};
        for (const char *name : unsupported) {
            if (dict_get(options, name)) {
                yyerror("std.http: %s is not supported with protocol "
                        "\"http2\"", name);
                ok = false;
                return NULL;
            }
        }
    }

    value_t *prepared = clone_dict(options, {"protocol"});
    if (!prepared) {
        yyerror("std.http: options must be a dict");
        ok = false;
        return NULL;
    }

    if (protocol == PROTOCOL_HTTP2) {
        value_t *max_header = dict_get(options, "max_header_bytes");
        if (max_header) {
            if (!positive_int(max_header, "max_header_bytes")) {
                freeval(prepared);
                ok = false;
                return NULL;
            }
            value_t *settings = dict_get(prepared, "settings");
            if (!settings || settings->type != T_dict) {
                settings = (value_t *)newdictval();
                dict_set(prepared, "settings", settings);
            }
            if (!dict_get(settings, "max_header_list_size")) {
                dict_set(settings, "max_header_list_size",
                         newintval(((int_value_t *)max_header)->value));
            }
        }
    }
    return prepared;
}

bool is_async_client_id(int functype) {
    return functype == B_http_client_request_async ||
           functype == B_http_client_get_async ||
           functype == B_http_client_post_async ||
           functype == B_http_request_many_async;
}

int options_index(int functype, const std::vector<value_t *> &args) {
    switch (functype) {
        case B_http_client_request:
        case B_http_client_request_async:
            return args.size() >= 3 ? 2 : -1;
        case B_http_client_get:
        case B_http_client_get_async:
            return args.size() >= 2 ? 1 : -1;
        case B_http_client_post:
        case B_http_client_post_async:
            if (args.size() >= 3)
                return 2;
            if (args.size() == 2 && args[1] && args[1]->type == T_dict)
                return 1;
            return -1;
        case B_http_request_many:
        case B_http_request_many_async:
            return args.size() >= 2 ? 1 : -1;
        default:
            return -1;
    }
}

bool request_url(int functype, const std::vector<value_t *> &args,
                 std::string &url) {
    int index = -1;
    switch (functype) {
        case B_http_client_request:
        case B_http_client_request_async:
            index = 1;
            break;
        case B_http_client_get:
        case B_http_client_get_async:
        case B_http_client_post:
        case B_http_client_post_async:
            index = 0;
            break;
        default:
            return true;
    }
    if ((int)args.size() <= index || !args[index] ||
        args[index]->type != T_string) {
        yyerror("std.http: URL must be a string");
        return false;
    }
    url = ((string_value_t *)args[index])->value;
    return true;
}

bool first_request_url(value_t *requests, std::string &url, bool &empty) {
    empty = false;
    if (!requests || requests->type != T_list) {
        yyerror("std.http.request_many expects a request list");
        return false;
    }
    list_value_t *items = (list_value_t *)requests;
    if (items->payload->items.empty()) {
        empty = true;
        return true;
    }
    value_t *item = items->payload->items[0];
    if (!item || item->type != T_dict) {
        yyerror("std.http.request_many items must be dicts");
        return false;
    }
    value_t *value = dict_get(item, "url");
    if (!value || value->type != T_string) {
        yyerror("std.http.request_many item is missing a URL");
        return false;
    }
    url = ((string_value_t *)value)->value;
    return true;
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

int backend_id(int functype, protocol_choice protocol) {
    bool h2 = protocol == PROTOCOL_HTTP2;
    switch (functype) {
        case B_http_client_request:
            return h2 ? B_http2_request : B_http_request;
        case B_http_client_request_async:
            return h2 ? B_http2_request_async : B_http_request_async;
        case B_http_client_get:
            return h2 ? B_http2_get : B_http_get;
        case B_http_client_get_async:
            return h2 ? B_http2_get_async : B_http_get_async;
        case B_http_client_post:
            return h2 ? B_http2_post : B_http_post;
        case B_http_client_post_async:
            return h2 ? B_http2_post_async : B_http_post_async;
        case B_http_request_many:
            return h2 ? B_http2_request_many : B_http_request_many;
        case B_http_request_many_async:
            return h2 ? B_http2_request_many_async : B_http_request_many;
        default:
            return -1;
    }
}

value_t *call_backend(int id, const std::vector<value_t *> &args,
                      int option_index, value_t *prepared_options,
                      protocol_choice protocol) {
    std::vector<value_t *> call_args;
    for (value_t *arg : args)
        call_args.push_back(dupval(arg));
    if (option_index >= 0 && prepared_options) {
        freeval(call_args[option_index]);
        call_args[option_index] = dupval(prepared_options);
    }

    value_t *result = NULL;
    if (protocol == PROTOCOL_HTTP2) {
#ifdef SKI_ENABLE_HTTP2
        result = call_http2_builtin(id, call_args);
#else
        yyerror("std.http: HTTP/2 is not available");
#endif
    } else {
        result = call_http_builtin(id, call_args);
    }
    free_args(call_args);
    return result;
}

struct attempt_result {
    value_t *result;
    std::string error;
};

attempt_result capture_attempt(const std::function<value_t *()> &body) {
    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    value_t *result = body();
    eval_capture_result captured = eval_capture_end(snapshot);
    if (captured.failed) {
        std::string message = error_message_of(captured.error);
        freeval(captured.error);
        freeval(result);
        return {NULL, message};
    }
    freeval(captured.error);
    return {result, std::string()};
}

bool fallback_supported(value_t *options) {
    static const char *http1_only[] = {"follow_redirects", "max_redirects",
                                       "upgrade"};
    for (const char *name : http1_only) {
        if (dict_get(options, name))
            return false;
    }
    return true;
}

bool body_stream_option(value_t *dict) {
    return dict && dict->type == T_dict && dict_get(dict, "body_stream");
}

bool has_body_stream(int functype, value_t *options, value_t *requests) {
    if (body_stream_option(options))
        return true;
    if (functype != B_http_request_many &&
        functype != B_http_request_many_async)
        return false;
    if (!requests || requests->type != T_list)
        return false;
    list_value_t *items = (list_value_t *)requests;
    for (value_t *item : items->payload->items) {
        if (body_stream_option(item))
            return true;
    }
    return false;
}

value_t *http1_request_many(value_t *requests, value_t *options) {
    if (!requests || requests->type != T_list) {
        yyerror("std.http.request_many expects a request list");
        return NULL;
    }
    list_value_t *items = (list_value_t *)requests;
    if (items->payload->items.empty())
        return (value_t *)newlistval();

    std::vector<task_ptr> tasks;
    for (value_t *item : items->payload->items) {
        if (!item || item->type != T_dict) {
            yyerror("std.http.request_many items must be dicts");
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
        value_t *url_value = dict_get(item, "url");
        if (!url_value || url_value->type != T_string) {
            yyerror("std.http.request_many item is missing a URL");
            return NULL;
        }

        value_t *item_options =
            options ? clone_dict(options) : (value_t *)newdictval();
        if (!item_options) {
            yyerror("std.http: options must be a dict");
            return NULL;
        }
        static const char *item_keys[] = {"headers", "body", "body_stream",
                                          "on_body"};
        for (const char *key : item_keys) {
            value_t *value = dict_get(item, key);
            if (value)
                dict_set(item_options, key, dupval(value));
        }

        std::vector<value_t *> call_args;
        call_args.push_back(newstrval(method.c_str()));
        call_args.push_back(dupval(url_value));
        call_args.push_back(item_options);
        value_t *task_value = call_http_builtin(B_http_request_async,
                                                call_args);
        free_args(call_args);
        if (!task_value)
            return NULL;
        task_ptr task;
        if (!get_task_value(task_value, task)) {
            freeval(task_value);
            return NULL;
        }
        freeval(task_value);
        tasks.push_back(task);
    }

    list_value_t *results = newlistval();
    for (const task_ptr &task : tasks) {
        value_t *result = fiber_await_task(task);
        if (!result) {
            freeval((value_t *)results);
            return NULL;
        }
        results->payload->items.push_back(result);
    }
    return (value_t *)results;
}

value_t *execute_client(int functype, const std::vector<value_t *> &args) {
    std::vector<value_t *> work = args;
    std::unique_ptr<value_t, void (*)(value_t *)> appended_body(NULL, freeval);
    if ((functype == B_http_client_post ||
         functype == B_http_client_post_async) &&
        work.size() == 1) {
        appended_body.reset(newnull());
        work.push_back(appended_body.get());
    }

    int option_index = options_index(functype, work);
    value_t *raw_options = option_index >= 0 ? work[option_index] : NULL;
    if (raw_options && raw_options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }

    std::string url;
    if (!request_url(functype, work, url))
        return NULL;
    bool empty_batch = false;
    if (functype == B_http_request_many ||
        functype == B_http_request_many_async) {
        if (!first_request_url(raw_options ? work[0] : work[0], url,
                               empty_batch))
            return NULL;
    }

    bool ok = false;
    protocol_choice requested = protocol_from_options(raw_options, ok);
    if (!ok)
        return NULL;

    protocol_choice protocol = requested;
    bool fallback_allowed = false;
    if (!empty_batch && !resolve_protocol(requested, raw_options, url,
                                          protocol, fallback_allowed))
        return NULL;
    if (empty_batch) {
        protocol = PROTOCOL_HTTP1;
        fallback_allowed = false;
    }

    value_t *prepared = prepare_options(raw_options, protocol, ok);
    if (!ok)
        return NULL;

    auto run_protocol = [&](protocol_choice selected) -> value_t * {
        if ((functype == B_http_request_many ||
             functype == B_http_request_many_async) &&
            selected == PROTOCOL_HTTP1)
            return http1_request_many(work[0], prepared);
        int id = backend_id(functype, selected);
        if (id < 0) {
            yyerror("unknown std.http client function");
            return NULL;
        }
        std::vector<value_t *> batch = work;
        value_t *result =
            call_backend(id, batch, option_index, prepared, selected);
        if (result && is_async_client_id(functype) &&
            !(functype == B_http_request_many_async &&
              selected == PROTOCOL_HTTP1))
            result = await_task_value(result);
        return result;
    };

    attempt_result attempt =
        capture_attempt([&]() { return run_protocol(protocol); });
    if (!attempt.result && fallback_allowed && fallback_supported(raw_options) &&
        !has_body_stream(functype, raw_options, work[0])) {
        std::string host;
        int port = 0;
        bool tls = false;
        if (parse_client_url(url, host, port, tls) && !tls &&
            probe_h2c(host, port, probe_timeout_ms(raw_options))) {
            bool h2_ok = false;
            value_t *h2_options = prepare_options(raw_options, PROTOCOL_HTTP2,
                                                  h2_ok);
            if (h2_ok) {
                remember_protocol(url, PROTOCOL_HTTP2);
                freeval(prepared);
                prepared = h2_options;
                attempt = capture_attempt(
                    [&]() { return run_protocol(PROTOCOL_HTTP2); });
            } else {
                freeval(h2_options);
            }
        }
    }

    if (!attempt.result && !attempt.error.empty())
        yyerror("%s", attempt.error.c_str());
    freeval(prepared);
    return attempt.result;
}

value_t *start_client_task(int functype, const std::vector<value_t *> &args) {
    auto owned = std::make_shared<std::vector<value_t *>>();
    for (value_t *arg : args)
        owned->push_back(dupval(arg));

    task_ptr task = fiber_start_async([functype, owned]() {
        value_t *result = execute_client(functype, *owned);
        for (value_t *value : *owned)
            freeval(value);
        owned->clear();
        return result;
    });
    if (!task) {
        for (value_t *value : *owned)
            freeval(value);
        return NULL;
    }
    return new_task_value(std::move(task));
}

} // namespace

value_t *call_http_client_builtin(int functype,
                                  const std::vector<value_t *> &args) {
    if (is_async_client_id(functype))
        return start_client_task(functype, args);
    return execute_client(functype, args);
}
