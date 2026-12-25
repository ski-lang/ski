#include "http1_client_sync.h"
#include "builtins_support.h"

#include "builtin_ids.h"
#include "builtins_io.h"
#include "compression.h"
#include "cookie.h"
#include "fiber.h"
#include "http.h"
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
#include "symbol.h"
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
using ski::builtins_internal::call_io;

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

value_t *do_request_once(const std::string &method,
                         const std::string &url_text, value_t *options,
                         value_t *body_override) {
    url_parts url;
    std::string error;
    if (!parse_url(url_text, url, error)) {
        yyerror("std.http: %s", error.c_str());
        return NULL;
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
    std::shared_ptr<value_t> headers_holder(owned_headers, freeval);

    std::string body;
    value_t *body_value_option =
        body_override ? body_override : dict_get(options, "body");
    if (!body_value(body_value_option, body, "std.http"))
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

    bool tls_verify = true;
    std::string tls_ca_file;
    std::string tls_cert_file;
    std::string tls_key_file;
    value_t *tls_options = dict_get(options, "tls");
    if (url.tls) {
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

    std::string key =
        connection_key(url, tls_verify, tls_ca_file, tls_cert_file,
                       tls_key_file);
    std::string request = build_request(method, url, request_headers, body,
                                        true, chunked, upgrade);
    if (request.empty())
        return NULL;

    if (upgrade) {
        std::vector<value_t *> connect_args;
        connect_args.push_back(newstrval(url.host.c_str()));
        connect_args.push_back(newintval(url.port));
        connect_args.push_back(newintval(timeout_ms));
        value_t *client = call_net(B_net_tcp_connect, connect_args);
        if (!client)
            return NULL;
        value_t *stream = client;
        if (url.tls) {
#ifdef SKI_ENABLE_TLS
            std::vector<value_t *> tls_args;
            tls_args.push_back(dupval(client));
            tls_args.push_back(newstrval(url.host.c_str()));
            tls_args.push_back(tls_options ? dupval(tls_options)
                                           : newnull());
            stream = call_tls(B_tls_client, tls_args);
            if (!stream) {
                close_socket(client);
                freeval(client);
                return NULL;
            }
            freeval(client);
#else
            yyerror("std.http: https is not supported (TLS disabled)");
            close_socket(client);
            freeval(client);
            return NULL;
#endif
        }

        std::vector<value_t *> write_args;
        write_args.push_back(dupval(stream));
        write_args.push_back(newbytesval(request));
        write_args.push_back(io_timeout_options(timeout_ms));
        value_t *written = call_io(B_io_write_all, write_args);
        bool ok = written != NULL;
        if (written)
            freeval(written);
        http1::message message;
        if (ok)
            ok = read_message(stream, false, timeout_ms, message, NULL, NULL,
                              NULL, max_body_bytes, max_header_bytes,
                              max_headers);
        if (!ok) {
            close_socket(stream);
            freeval(stream);
            return NULL;
        }
        value_t *response = make_response(message);
        cookie_jar_update(cookie_jar, response, url.host, url.path,
                          url.tls);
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

    bool idempotent = method == "GET" || method == "HEAD" ||
                      method == "OPTIONS" || method == "TRACE";
    bool retryable = idempotent && !on_body && !chunked;
    for (int attempt = 0; attempt < 2; ++attempt) {
        pooled_connection *connection =
            attempt == 0 ? pool_acquire(key) : NULL;
        bool reused = connection != NULL;
        value_t *stream = connection ? connection->stream : NULL;
        if (!connection) {
            std::vector<value_t *> connect_args;
            connect_args.push_back(newstrval(url.host.c_str()));
            connect_args.push_back(newintval(url.port));
            connect_args.push_back(newintval(timeout_ms));
            value_t *client = call_net(B_net_tcp_connect, connect_args);
            if (!client)
                return NULL;

            stream = client;
            if (url.tls) {
#ifdef SKI_ENABLE_TLS
                std::vector<value_t *> tls_args;
                tls_args.push_back(dupval(client));
                tls_args.push_back(newstrval(url.host.c_str()));
                tls_args.push_back(tls_options ? dupval(tls_options)
                                               : newnull());
                stream = call_tls(B_tls_client, tls_args);
                if (!stream) {
                    close_socket(client);
                    freeval(client);
                    return NULL;
                }
                freeval(client);
#else
                yyerror("std.http: https is not supported (TLS disabled)");
                close_socket(client);
                freeval(client);
                return NULL;
#endif
            }
            connection = pool_add(key, stream);
        }

        bool capture_errors = attempt == 0 && reused;
        eval_capture_snapshot snapshot;
        if (capture_errors)
            eval_capture_begin(snapshot);

        std::vector<value_t *> write_args;
        write_args.push_back(dupval(stream));
        write_args.push_back(newbytesval(request));
        write_args.push_back(io_timeout_options(timeout_ms));
        value_t *written = call_io(B_io_write_all, write_args);
        bool ok = written != NULL;
        if (written)
            freeval(written);
        if (ok && chunked)
            ok = write_chunked_body(stream, body_generator, timeout_ms, false);
        http1::message message;
        if (ok)
            ok = read_message(stream, false, timeout_ms, message, NULL, NULL,
                              on_body, max_body_bytes, max_header_bytes,
                              max_headers);

        eval_capture_result captured;
        if (capture_errors)
            captured = eval_capture_end(snapshot);

        if (!ok) {
            freeval(captured.error);
            pool_discard(connection);
            if (capture_errors && retryable && !runtime_interrupted())
                continue;
            return NULL;
        }

        freeval(captured.error);
        if (message.keep_alive)
            pool_release(connection);
        else
            pool_discard(connection);
        value_t *response = make_response(message);
        cookie_jar_update(cookie_jar, response, url.host, url.path,
                          url.tls);
        if (decompress && !apply_response_decompression(response)) {
            freeval(response);
            return NULL;
        }
        return response;
    }
    return NULL;
}

value_t *do_request(const std::string &method, const std::string &url_text,
                    value_t *options, value_t *body_override) {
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
        return do_request_once(method, url_text, options, body_override);

    value_t *headers = copy_headers(dict_get(options, "headers"));
    value_t *body = body_override ? dupval(body_override) : NULL;
    if (!body) {
        value_t *option_body = dict_get(options, "body");
        if (option_body && option_body->type != T_null)
            body = dupval(option_body);
    }
    value_t *stream_value = dict_get(options, "body_stream");
    bool keep_stream = stream_value && stream_value->type != T_null;
    std::string method_cur = method;
    std::string url_cur = url_text;
    int redirects = 0;

    for (;;) {
        value_t *hop = redirect_options(options, headers, keep_stream);
        value_t *response = do_request_once(method_cur, url_cur, hop, body);
        freeval(hop);
        if (!response) {
            freeval(headers);
            freeval(body);
            return NULL;
        }

        value_t *status_value = dict_get(response, "status");
        int status = status_value && status_value->type == T_int
                         ? (int)((int_value_t *)status_value)->value
                         : 0;
        std::string location;
        if (is_redirect_status(status))
            location = header_value(dict_get(response, "headers"),
                                    "Location");
        if (!is_redirect_status(status) || location.empty()) {
            freeval(headers);
            freeval(body);
            return response;
        }
        if (redirects >= max_redirects) {
            freeval(response);
            freeval(headers);
            freeval(body);
            yyerror("std.http: too many redirects");
            return NULL;
        }

        bool drop_body = status == 303 ||
                         ((status == 301 || status == 302) &&
                          method_cur == "POST");
        if (drop_body) {
            method_cur = "GET";
            freeval(body);
            body = NULL;
            keep_stream = false;
        } else if (keep_stream) {
            freeval(response);
            freeval(headers);
            freeval(body);
            yyerror("std.http: body_stream cannot be replayed across "
                    "redirects");
            return NULL;
        }

        std::string next_url = resolve_redirect_url(url_cur, location);
        bool cross_origin = !same_http_origin(url_cur, next_url);
        value_t *next_headers = redirect_headers(headers, cross_origin);
        freeval(headers);
        headers = next_headers;
        freeval(response);
        url_cur = next_url;
        ++redirects;
    }
}

value_t *http_request(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.http.request expects 2 or 3 arguments");
        return NULL;
    }
    if (args[0]->type != T_string || args[1]->type != T_string) {
        yyerror("std.http.request expects method and URL strings");
        return NULL;
    }
    value_t *options = args.size() == 3 ? args[2] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http.request options must be a dict");
        return NULL;
    }
    return do_request(((string_value_t *)args[0])->value,
                      ((string_value_t *)args[1])->value, options, NULL);
}

value_t *http_get(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_string) {
        yyerror("std.http.get expects a URL and optional options dict");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http.get options must be a dict");
        return NULL;
    }
    return do_request("GET", ((string_value_t *)args[0])->value, options,
                      NULL);
}

value_t *http_post(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || args[0]->type != T_string) {
        yyerror("std.http.post expects a URL, body, and optional options dict");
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
        yyerror("std.http.post options must be a dict");
        return NULL;
    }
    return do_request("POST", ((string_value_t *)args[0])->value, options,
                      body);
}


} // namespace http_internal
} // namespace ski
