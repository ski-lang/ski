#include "http1_client_async.h"
#include "builtins_support.h"

#include "builtin_ids.h"
#include "builtins_io.h"
#include "compression.h"
#include "cookie.h"
#include "event_loop.h"
#include "fiber.h"
#include "http.h"
#include "http_async.h"
#include "http1_client_util.h"
#include "http1_message.h"
#include "http1_pool.h"
#include "http_header.h"
#include "http_message.h"
#include "http_response.h"
#include "http_url.h"
#include "io_options.h"
#include "net.h"
#include "net_internal.h"
#include "path_option.h"
#include "runtime_state.h"
#include "symbol.h"
#include "task.h"
#include "text_internal.h"
#include "valuetype.h"
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif

#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "control_runtime.h"

namespace ski {
namespace http_internal {

namespace {

using ski::builtins_internal::close_socket;
using ski::builtins_internal::free_args;

using ski::builtins_internal::call_net;

#ifdef SKI_ENABLE_TLS
using ski::builtins_internal::call_tls;
#endif

using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;

bool option_bool(value_t *options, const char *key, bool fallback) {
    value_t *value = dict_get(options, key);
    if (!value || value->type != T_bool)
        return fallback;
    return ((bool_value_t *)value)->value;
}

using ski::builtins_internal::positive_size_option;

bool callable_value(value_t *value) {
    return value && (value->type == T_func || value->type == T_builtin ||
                     value->type == T_method);
}

} // namespace

value_t *await_task_value_timeout(value_t *task_value, long long timeout_ms,
                                  bool &timed_out) {
    timed_out = false;
    if (!task_value)
        return NULL;
    task_ptr task;
    if (!get_task_value(task_value, task)) {
        freeval(task_value);
        return NULL;
    }
    if (timeout_ms > 0 &&
        task_get_state(task) == TASK_STATE_PENDING &&
        !await_task_timeout(task, timeout_ms)) {
        if (!runtime_interrupted()) {
            std::vector<value_t *> cancel_args;
            cancel_args.push_back(dupval(task_value));
            call_task_builtin(B_task_cancel, cancel_args);
            timed_out = true;
        }
        freeval(task_value);
        return NULL;
    }
    freeval(task_value);
    return fiber_await_task(task);
}

value_t *async_connect(const std::string &host, int port,
                       long long timeout_ms) {
    std::vector<value_t *> args;
    args.push_back(newstrval(host.c_str()));
    args.push_back(newintval(port));
    args.push_back(newintval(timeout_ms));
    return await_task_value(call_net(B_net_tcp_connect_async, args));
}

value_t *do_request_async_once(const std::string &method,
                               const std::string &url_text,
                               value_t *options, value_t *body_override) {
    url_parts url;
    std::string error;
    if (!parse_url(url_text, url, error)) {
        yyerror("std.http: %s", error.c_str());
        return NULL;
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

    value_t *headers = dict_get(options, "headers");
    if (headers && headers->type != T_dict) {
        yyerror("std.http: headers must be a dict");
        return NULL;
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
    value_t *request_headers = headers;
    value_t *owned_headers = NULL;
    if (cookie_jar && !header_exists(headers, "Cookie")) {
        std::string cookie = cookie_header_value(cookie_jar, url.host, url.path,
                                           url.tls);
        if (!cookie.empty()) {
            owned_headers = copy_headers(headers);
            dict_set(owned_headers, "Cookie",
                     newstrval(cookie.c_str()));
            request_headers = owned_headers;
        }
    }
    if (decompress && !header_exists(request_headers, "Accept-Encoding")) {
        std::string encodings = compression_accept_encoding();
        if (encodings.empty()) {
            yyerror("std.http: compression support is disabled");
            return NULL;
        }
        if (!owned_headers) {
            owned_headers = copy_headers(request_headers);
            request_headers = owned_headers;
        }
        dict_set(owned_headers, "Accept-Encoding",
                 newstrval(encodings.c_str()));
    }

    std::string body;
    value_t *body_option =
        body_override ? body_override : dict_get(options, "body");
    if (!body_value(body_option, body, "std.http"))
        return NULL;

    value_t *body_stream_value = dict_get(options, "body_stream");
    generator_ptr body_generator;
    bool chunked = false;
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
        chunked = true;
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
    std::size_t max_body_bytes = 16 * 1024 * 1024;
    value_t *max_body_value = dict_get(options, "max_body_bytes");
    if (max_body_value) {
        if (max_body_value->type != T_int ||
            ((int_value_t *)max_body_value)->value <= 0) {
            yyerror("std.http: max_body_bytes must be a positive integer");
            return NULL;
        }
        max_body_bytes =
            (std::size_t)((int_value_t *)max_body_value)->value;
    }
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_headers = 100;
    if (!positive_size_option(options, "max_header_bytes",
                              max_header_bytes) ||
        !positive_size_option(options, "max_headers", max_headers))
        return NULL;

    bool upgrade = false;
    value_t *upgrade_value = dict_get(options, "upgrade");
    if (upgrade_value) {
        if (upgrade_value->type != T_bool) {
            yyerror("std.http: upgrade must be a bool");
            return NULL;
        }
        upgrade = ((bool_value_t *)upgrade_value)->value;
    }

    std::string request = build_request(method, url, request_headers, body,
                                        true, chunked, upgrade);
    freeval(owned_headers);
    if (request.empty())
        return NULL;

    std::string host = url.host;
    std::string request_path = url.path;
    value_t *jar_owned = cookie_jar ? dupval(cookie_jar) : NULL;
    int port = url.port;
    bool use_tls = url.tls;
    std::string key =
        connection_key(url, tls_verify, tls_ca_file, tls_cert_file,
                       tls_key_file);
    bool idempotent = method == "GET" || method == "HEAD" ||
                      method == "OPTIONS" || method == "TRACE";
    bool retryable = idempotent && !on_body && !chunked;
    value_t *on_body_owned = on_body ? dupval(on_body) : NULL;
    task_ptr task = fiber_start_async(
        [host, port, request, timeout_ms, use_tls, tls_verify,
         tls_ca_file, tls_cert_file, tls_key_file, key, retryable,
         on_body_owned, max_body_bytes,
         body_generator, chunked, upgrade, jar_owned, request_path,
         decompress, max_header_bytes, max_headers]() {
        std::shared_ptr<value_t> on_body_holder;
        if (on_body_owned)
            on_body_holder =
                std::shared_ptr<value_t>(on_body_owned, freeval);
        std::shared_ptr<value_t> jar_holder;
        if (jar_owned)
            jar_holder = std::shared_ptr<value_t>(jar_owned, freeval);
        if (upgrade) {
            value_t *client = async_connect(host, port, timeout_ms);
            if (!client)
                return (value_t *)NULL;
            value_t *stream = client;
            if (use_tls) {
#ifdef SKI_ENABLE_TLS
                value_t *tls_options = (value_t *)newdictval();
                dict_set(tls_options, "verify", newboolval(tls_verify));
                if (!tls_ca_file.empty())
                    dict_set(tls_options, "ca_path",
                             newstrval(tls_ca_file.c_str()));
                if (!tls_cert_file.empty())
                    dict_set(tls_options, "cert_path",
                             newstrval(tls_cert_file.c_str()));
                if (!tls_key_file.empty())
                    dict_set(tls_options, "key_path",
                             newstrval(tls_key_file.c_str()));
                std::vector<value_t *> tls_args;
                tls_args.push_back(dupval(client));
                tls_args.push_back(newstrval(host.c_str()));
                tls_args.push_back(tls_options);
                stream = call_tls(B_tls_client, tls_args);
                if (!stream) {
                    close_socket(client);
                    freeval(client);
                    return (value_t *)NULL;
                }
                freeval(client);
#else
                yyerror("std.http: https is not supported (TLS disabled)");
                close_socket(client);
                freeval(client);
                return (value_t *)NULL;
#endif
            }
            bool ok = async_write(stream, request, timeout_ms);
            http1::message message;
            if (ok)
                ok = read_message_async(
                    stream, false, timeout_ms, message, on_body_owned,
                    max_body_bytes, NULL, max_header_bytes, max_headers);
            if (!ok) {
                close_socket(stream);
                freeval(stream);
                return (value_t *)NULL;
            }
            value_t *response = make_response(message);
            cookie_jar_update(jar_owned, response, host, request_path,
                              use_tls);
            bool upgraded = message.status_code == 101;
            dict_set(response, "upgraded", newboolval(upgraded));
            if (upgraded) {
                dict_set(response, "socket", dupval(stream));
                freeval(stream);
                return response;
            }
            close_socket(stream);
            freeval(stream);
            return response;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            pooled_connection *connection =
                attempt == 0 ? pool_acquire(key) : NULL;
            bool reused = connection != NULL;
            if (!connection) {
                value_t *client = async_connect(host, port, timeout_ms);
                if (!client)
                    return (value_t *)NULL;

                value_t *stream = client;
                if (use_tls) {
#ifdef SKI_ENABLE_TLS
                    value_t *tls_options = (value_t *)newdictval();
                    dict_set(tls_options, "verify", newboolval(tls_verify));
                    if (!tls_ca_file.empty())
                        dict_set(tls_options, "ca_path",
                                 newstrval(tls_ca_file.c_str()));
                    if (!tls_cert_file.empty())
                        dict_set(tls_options, "cert_path",
                                 newstrval(tls_cert_file.c_str()));
                    if (!tls_key_file.empty())
                        dict_set(tls_options, "key_path",
                                 newstrval(tls_key_file.c_str()));
                    std::vector<value_t *> tls_args;
                    tls_args.push_back(dupval(client));
                    tls_args.push_back(newstrval(host.c_str()));
                    tls_args.push_back(tls_options);
                    stream = call_tls(B_tls_client, tls_args);
                    if (!stream) {
                        close_socket(client);
                        freeval(client);
                        return (value_t *)NULL;
                    }
                    freeval(client);
#else
                    yyerror("std.http: https is not supported "
                            "(TLS disabled)");
                    close_socket(client);
                    freeval(client);
                    return (value_t *)NULL;
#endif
                }
                connection = pool_add(key, stream);
            }

            bool capture_errors = attempt == 0 && reused;
            eval_capture_snapshot snapshot;
            if (capture_errors)
                eval_capture_begin(snapshot);

            value_t *stream = connection->stream;
            bool ok = async_write(stream, request, timeout_ms);
            if (ok && chunked)
                ok = write_chunked_body(stream, body_generator, timeout_ms,
                                        true);
            http1::message message;
            if (ok)
                ok = read_message_async(
                    stream, false, timeout_ms, message, on_body_owned,
                    max_body_bytes, NULL, max_header_bytes, max_headers);

            eval_capture_result captured;
            if (capture_errors)
                captured = eval_capture_end(snapshot);

            if (!ok) {
                freeval(captured.error);
                pool_discard(connection);
                if (capture_errors && retryable && !runtime_interrupted())
                    continue;
                return (value_t *)NULL;
            }

            freeval(captured.error);
            if (message.keep_alive)
                pool_release(connection);
            else
                pool_discard(connection);
            value_t *response = make_response(message);
            cookie_jar_update(jar_owned, response, host, request_path,
                              use_tls);
            if (decompress && !apply_response_decompression(response)) {
                freeval(response);
                return (value_t *)NULL;
            }
            return response;
        }
        return (value_t *)NULL;
    });
    if (!task) {
        freeval(on_body_owned);
        freeval(jar_owned);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *do_request_async(const std::string &method,
                          const std::string &url_text, value_t *options,
                          value_t *body_override) {
    value_t *follow_value = dict_get(options, "follow_redirects");
    if (follow_value && follow_value->type != T_bool) {
        yyerror("std.http: follow_redirects must be a bool");
        return NULL;
    }
    bool follow = follow_value &&
                  ((bool_value_t *)follow_value)->value;
    long long max_redirects = 5;
    value_t *max_value = dict_get(options, "max_redirects");
    if (max_value) {
        if (max_value->type != T_int ||
            ((int_value_t *)max_value)->value < 0) {
            yyerror("std.http: max_redirects must be a non-negative integer");
            return NULL;
        }
        max_redirects = ((int_value_t *)max_value)->value;
    }
    if (!follow)
        return do_request_async_once(method, url_text, options,
                                     body_override);

    std::string method_initial = method;
    std::string url_initial = url_text;
    value_t *owned_options = options ? dupval(options) : NULL;
    value_t *owned_body = body_override ? dupval(body_override) : NULL;
    task_ptr task = fiber_start_async(
        [method_initial, url_initial, owned_options, owned_body,
         max_redirects]() {
        auto releaser = [](value_t *value) { freeval(value); };
        typedef std::unique_ptr<value_t, decltype(releaser)> value_holder;
        value_holder options_holder(owned_options, releaser);
        value_holder body_holder(owned_body, releaser);
        value_t *headers =
            copy_headers(dict_get(owned_options, "headers"));
        value_holder headers_holder(headers, releaser);

        value_t *body = owned_body;
        if (!body) {
            value_t *option_body = dict_get(owned_options, "body");
            if (option_body && option_body->type != T_null)
                body = option_body;
        }
        value_t *stream_value = dict_get(owned_options, "body_stream");
        bool keep_stream = stream_value && stream_value->type != T_null;
        std::string method_cur = method_initial;
        std::string url_cur = url_initial;
        int redirects = 0;

        for (;;) {
            value_t *hop = redirect_options(
                owned_options, headers_holder.get(), keep_stream);
            value_t *task_value = do_request_async_once(
                method_cur, url_cur, hop, body);
            freeval(hop);
            value_t *response = await_task_value(task_value);
            if (!response)
                return (value_t *)NULL;

            value_t *status_value = dict_get(response, "status");
            int status = status_value && status_value->type == T_int
                             ? (int)((int_value_t *)status_value)->value
                             : 0;
            std::string location;
            if (is_redirect_status(status))
                location = header_value(dict_get(response, "headers"),
                                        "Location");
            if (!is_redirect_status(status) || location.empty())
                return response;
            if (redirects >= max_redirects) {
                freeval(response);
                yyerror("std.http: too many redirects");
                return (value_t *)NULL;
            }

            bool drop_body = status == 303 ||
                             ((status == 301 || status == 302) &&
                              method_cur == "POST");
            if (drop_body) {
                method_cur = "GET";
                body = NULL;
                body_holder.reset();
                keep_stream = false;
            } else if (keep_stream) {
                freeval(response);
                yyerror("std.http: body_stream cannot be replayed across "
                        "redirects");
                return (value_t *)NULL;
            }

            std::string next_url =
                resolve_redirect_url(url_cur, location);
            bool cross_origin = !same_http_origin(url_cur, next_url);
            value_t *next_headers =
                redirect_headers(headers_holder.get(), cross_origin);
            headers_holder.reset(next_headers);
            freeval(response);
            url_cur = next_url;
            ++redirects;
        }
    });
    if (!task) {
        freeval(owned_options);
        freeval(owned_body);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *http_request_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.http.request_async expects 2 or 3 arguments");
        return NULL;
    }
    if (args[0]->type != T_string || args[1]->type != T_string) {
        yyerror("std.http.request_async expects method and URL strings");
        return NULL;
    }
    value_t *options = args.size() == 3 ? args[2] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http.request_async options must be a dict");
        return NULL;
    }
    return do_request_async(((string_value_t *)args[0])->value,
                            ((string_value_t *)args[1])->value, options,
                            NULL);
}

value_t *http_get_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_string) {
        yyerror("std.http.get_async expects a URL and optional options dict");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http.get_async options must be a dict");
        return NULL;
    }
    return do_request_async("GET", ((string_value_t *)args[0])->value,
                            options, NULL);
}

value_t *http_post_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || args[0]->type != T_string) {
        yyerror("std.http.post_async expects a URL, body, and optional "
                "options dict");
        return NULL;
    }
    value_t *body = NULL;
    value_t *options = NULL;
    if (args.size() == 2) {
        if (args[1]->type == T_dict)
            options = args[1];
        else
            body = args[1];
    } else {
        body = args[1];
        options = args[2];
    }
    if (options && options->type != T_dict) {
        yyerror("std.http.post_async options must be a dict");
        return NULL;
    }
    return do_request_async("POST", ((string_value_t *)args[0])->value,
                            options, body);
}


} // namespace http_internal
} // namespace ski
