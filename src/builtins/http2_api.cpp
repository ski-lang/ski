#include "http2_internal.h"

namespace ski {
namespace http2_internal {

using ski::builtins_internal::dict_set;
using ski::builtins_internal::dict_get;
using ski::builtins_internal::call_net;
using ski::builtins_internal::free_args;
using ski::builtins_internal::close_socket;

value_t *http2_request(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || args[0]->type != T_string ||
        args[1]->type != T_string) {
        yyerror("std.http.request expects method, URL, and optional options");
        return NULL;
    }
    value_t *options = args.size() == 3 ? args[2] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    return exchange(((string_value_t *)args[0])->value,
                    ((string_value_t *)args[1])->value, options, NULL, false);
}

value_t *http2_get(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_string) {
        yyerror("std.http.get expects URL and optional options");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    return exchange("GET", ((string_value_t *)args[0])->value, options, NULL,
                    false);
}

value_t *http2_post(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 3 || args[0]->type != T_string) {
        yyerror("std.http.post expects URL, optional body, and options");
        return NULL;
    }
    value_t *body = NULL;
    value_t *options = NULL;
    if (args.size() == 2) {
        if (args[1]->type == T_dict)
            options = args[1];
        else
            body = args[1];
    } else if (args.size() == 3) {
        body = args[1];
        options = args[2];
    }
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    return exchange("POST", ((string_value_t *)args[0])->value, options, body,
                    false);
}

value_t *http2_request_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || args[0]->type != T_string ||
        args[1]->type != T_string) {
        yyerror("std.http.request_async expects method, URL, and optional "
                "options");
        return NULL;
    }
    value_t *options = args.size() == 3 ? args[2] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    std::string method = ((string_value_t *)args[0])->value;
    std::string url = ((string_value_t *)args[1])->value;
    value_t *owned_options = options ? dupval(options) : NULL;
    task_ptr task = fiber_start_async([method, url, owned_options]() {
        std::unique_ptr<value_t, void (*)(value_t *)> holder(
            owned_options, freeval);
        return exchange(method, url, owned_options, NULL, true);
    });
    if (!task) {
        freeval(owned_options);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *http2_get_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_string) {
        yyerror("std.http.get_async expects URL and optional options");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    std::string url = ((string_value_t *)args[0])->value;
    value_t *owned_options = options ? dupval(options) : NULL;
    task_ptr task = fiber_start_async([url, owned_options]() {
        std::unique_ptr<value_t, void (*)(value_t *)> holder(
            owned_options, freeval);
        return exchange("GET", url, owned_options, NULL, true);
    });
    if (!task) {
        freeval(owned_options);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *http2_post_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 3 || args[0]->type != T_string) {
        yyerror("std.http.post_async expects URL, optional body, and "
                "options");
        return NULL;
    }
    std::string url = ((string_value_t *)args[0])->value;
    value_t *body = NULL;
    value_t *options = NULL;
    if (args.size() == 2) {
        if (args[1]->type == T_dict)
            options = args[1];
        else
            body = args[1];
    } else if (args.size() == 3) {
        body = args[1];
        options = args[2];
    }
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    value_t *owned_body = body ? dupval(body) : NULL;
    value_t *owned_options = options ? dupval(options) : NULL;
    task_ptr task = fiber_start_async([url, owned_body, owned_options]() {
        std::unique_ptr<value_t, void (*)(value_t *)> body_holder(
            owned_body, freeval);
        std::unique_ptr<value_t, void (*)(value_t *)> options_holder(
            owned_options, freeval);
        return exchange("POST", url, owned_options, owned_body, true);
    });
    if (!task) {
        freeval(owned_body);
        freeval(owned_options);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *http2_request_many(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_list) {
        yyerror("std.http.request_many expects a request list and optional "
                "options");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    return exchange_many(args[0], options, false);
}

value_t *http2_request_many_async(const std::vector<value_t *> &args) {
    if (args.size() < 1 || args.size() > 2 || args[0]->type != T_list) {
        yyerror("std.http.request_many_async expects a request list and "
                "optional options");
        return NULL;
    }
    value_t *options = args.size() == 2 ? args[1] : NULL;
    if (options && options->type != T_dict) {
        yyerror("std.http: options must be a dict");
        return NULL;
    }
    value_t *owned_requests = dupval(args[0]);
    value_t *owned_options = options ? dupval(options) : NULL;
    task_ptr task = fiber_start_async([owned_requests, owned_options]() {
        std::unique_ptr<value_t, void (*)(value_t *)> requests_holder(
            owned_requests, freeval);
        std::unique_ptr<value_t, void (*)(value_t *)> options_holder(
            owned_options, freeval);
        return exchange_many(owned_requests, owned_options, true);
    });
    if (!task) {
        freeval(owned_requests);
        freeval(owned_options);
        return NULL;
    }
    return new_task_value(std::move(task));
}

value_t *http2_listen(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 || args[0]->type != T_string ||
        args[1]->type != T_int) {
        yyerror("std.http.listen expects host, port, and optional timeout");
        return NULL;
    }
    long long port = ((int_value_t *)args[1])->value;
    if (port < 0 || port > 65535) {
        yyerror("std.http.listen port must be between 0 and 65535");
        return NULL;
    }
    long long timeout_ms = 0;
    if (args.size() == 3) {
        if (args[2]->type != T_int ||
            ((int_value_t *)args[2])->value < 0) {
            yyerror("std.http.listen timeout must be a non-negative "
                    "integer");
            return NULL;
        }
        timeout_ms = ((int_value_t *)args[2])->value;
    }
    std::vector<value_t *> listen_args;
    listen_args.push_back(dupval(args[0]));
    listen_args.push_back(newintval(port));
    listen_args.push_back(newintval(timeout_ms));
    value_t *listener = call_net(B_net_tcp_listen, listen_args);
    if (!listener)
        return NULL;

    std::vector<value_t *> addr_args;
    addr_args.push_back(dupval(listener));
    value_t *addr = call_net(B_net_local_addr, addr_args);
    if (!addr) {
        close_socket(listener);
        freeval(listener);
        return NULL;
    }
    value_t *server = (value_t *)newdictval();
    dict_set(server, "socket", listener);
    dict_set(server, "host", dupval(args[0]));
    value_t *actual_port = dict_get(addr, "port");
    if (actual_port)
        dict_set(server, "port", dupval(actual_port));
    else
        dict_set(server, "port", newintval(port));
    freeval(addr);
    return server;
}

[[maybe_unused]] value_t *
http2_listen_tls(const std::vector<value_t *> &args) {
    if (args.size() < 4 || args.size() > 6 || args[0]->type != T_string ||
        args[1]->type != T_int || args[2]->type != T_string ||
        args[3]->type != T_string) {
        yyerror("std.http.listen_tls expects host, port, cert file, key "
                "file, optional timeout, and optional options");
        return NULL;
    }
#ifndef SKI_ENABLE_TLS
    yyerror("std.http.listen_tls: TLS is disabled");
    return NULL;
#else
    value_t *tls_options = NULL;
    std::string cert_path;
    std::string key_path;
    if (!ski_path::value_file(((string_value_t *)args[2])->value,
                                "std.http.listen_tls", cert_path) ||
        !ski_path::value_file(((string_value_t *)args[3])->value,
                                "std.http.listen_tls", key_path))
        return NULL;
    std::vector<value_t *> listen_args;
    listen_args.push_back(dupval(args[0]));
    listen_args.push_back(dupval(args[1]));
    if (args.size() > 4) {
        if (args[4]->type == T_int) {
            listen_args.push_back(dupval(args[4]));
            if (args.size() == 6) {
                if (args[5]->type != T_dict) {
                    free_args(listen_args);
                    yyerror("std.http.listen_tls options must be a dict");
                    return NULL;
                }
                tls_options = args[5];
            }
        } else if (args[4]->type == T_dict) {
            if (args.size() == 6) {
                free_args(listen_args);
                yyerror("std.http.listen_tls options must be the last "
                        "argument");
                return NULL;
            }
            tls_options = args[4];
        } else {
            free_args(listen_args);
            yyerror("std.http.listen_tls expects an optional timeout or "
                    "options dict");
            return NULL;
        }
    }
    value_t *server = http2_listen(listen_args);
    free_args(listen_args);
    if (!server)
        return NULL;
    dict_set(server, "cert_path", newstrval(cert_path.c_str()));
    dict_set(server, "key_path", newstrval(key_path.c_str()));
    if (tls_options) {
        std::string ignored;
        if (!ski_path::option_file(tls_options, "client_ca_path",
                                     "std.http.listen_tls", ignored)) {
            freeval(server);
            return NULL;
        }
        value_t *client_ca = dict_get(tls_options, "client_ca_path");
        value_t *client_auth = dict_get(tls_options, "client_auth");
        value_t *alpn = dict_get(tls_options, "alpn");
        if (client_auth && client_auth->type != T_string) {
            yyerror("std.http.listen_tls client_auth must be a string");
            return NULL;
        }
        std::vector<h2_tls_sni_cert> certs;
        if (!parse_h2_tls_certs(tls_options, "std.http.listen_tls", certs))
            return NULL;
        if (client_ca)
            dict_set(server, "client_ca_path", dupval(client_ca));
        if (client_auth)
            dict_set(server, "client_auth", dupval(client_auth));
        if (alpn)
            dict_set(server, "alpn", dupval(alpn));
        value_t *certs_value = dict_get(tls_options, "certs");
        if (certs_value)
            dict_set(server, "certs", dupval(certs_value));
    }
    return server;
#endif
}

} // namespace http2_internal
} // namespace ski
