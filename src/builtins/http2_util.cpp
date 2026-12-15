#include "http2_internal.h"

namespace ski {
namespace http2_internal {

using ski::builtins_internal::dict_set;
using ski::builtins_internal::dict_get;
using ski::builtins_internal::lower_ascii;

bool dict_has_header(value_t *headers, const char *name) {
    if (!headers || headers->type != T_dict)
        return false;
    std::string target = lower_ascii(name);
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        if (key->type == T_string &&
            lower_ascii(((string_value_t *)key)->value) == target)
            return true;
    }
    return false;
}

std::string dict_header_value(value_t *headers, const char *name) {
    if (!headers || headers->type != T_dict)
        return std::string();
    std::string target = lower_ascii(name);
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type == T_string && value->type == T_string &&
            lower_ascii(((string_value_t *)key)->value) == target)
            return ((string_value_t *)value)->value;
    }
    return std::string();
}

value_t *copy_header_dict(value_t *headers) {
    value_t *output = (value_t *)newdictval();
    if (!headers || headers->type != T_dict)
        return output;
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type == T_string && value->type == T_string)
            dict_set(output, ((string_value_t *)key)->value, dupval(value));
    }
    return output;
}

void dict_delete(value_t *dict, const char *key) {
    if (!dict || dict->type != T_dict)
        return;
    dict_value_t *object = (dict_value_t *)dict;
    for (size_t i = 0; i < object->payload->items.size(); ++i) {
        value_t *item_key = object->payload->items[i].first;
        if (item_key->type == T_string &&
            std::strcmp(((string_value_t *)item_key)->value, key) == 0) {
            freeval(object->payload->items[i].first);
            freeval(object->payload->items[i].second);
            object->payload->items.erase(
                object->payload->items.begin() + (std::ptrdiff_t)i);
            return;
        }
    }
}

bool apply_http2_decompression(value_t *response) {
    value_t *headers = dict_get(response, "headers");
    std::string encoding = dict_header_value(headers, "Content-Encoding");
    if (encoding.empty() || lower_ascii(encoding) == "identity")
        return true;
    value_t *body = dict_get(response, "body");
    if (!body || body->type != T_bytes)
        return true;
    std::string output;
    std::string error;
    if (!decompress_content_encoding(
            encoding, ((bytes_value_t *)body)->value, output, error)) {
        yyerror("std.http: %s", error.c_str());
        return false;
    }
    dict_set(response, "body", newbytesval(output));
    dict_set(response, "decompressed", newboolval(true));
    if (headers && headers->type == T_dict) {
        dict_delete(headers, "Content-Encoding");
        dict_delete(headers, "Content-Length");
        dict_set(headers, "Content-Length",
                 newstrval(std::to_string(output.size()).c_str()));
    }
    return true;
}

bool build_h2_settings(value_t *settings, bool server,
                       std::vector<nghttp2_settings_entry> &entries) {
    entries.clear();
    if (!settings || settings->type == T_null)
        return true;
    if (settings->type != T_dict) {
        yyerror("std.http: settings must be a dict");
        return false;
    }
    dict_value_t *dict = (dict_value_t *)settings;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type != T_string) {
            yyerror("std.http: settings keys must be strings");
            return false;
        }
        std::string name = ((string_value_t *)key)->value;
        nghttp2_settings_entry entry;
        if (name == "max_concurrent_streams") {
            if (value->type != T_int ||
                ((int_value_t *)value)->value <= 0) {
                yyerror("std.http: max_concurrent_streams must be a "
                        "positive integer");
                return false;
            }
            entry.settings_id = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS;
            entry.value = (uint32_t)((int_value_t *)value)->value;
        } else if (name == "initial_window_size") {
            if (value->type != T_int ||
                ((int_value_t *)value)->value <= 0 ||
                ((int_value_t *)value)->value > 2147483647LL) {
                yyerror("std.http: initial_window_size must be between 1 "
                        "and 2147483647");
                return false;
            }
            entry.settings_id = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE;
            entry.value = (uint32_t)((int_value_t *)value)->value;
        } else if (name == "max_frame_size") {
            if (value->type != T_int ||
                ((int_value_t *)value)->value < 16384 ||
                ((int_value_t *)value)->value > 16777215LL) {
                yyerror("std.http: max_frame_size must be between 16384 "
                        "and 16777215");
                return false;
            }
            entry.settings_id = NGHTTP2_SETTINGS_MAX_FRAME_SIZE;
            entry.value = (uint32_t)((int_value_t *)value)->value;
        } else if (name == "max_header_list_size") {
            if (value->type != T_int ||
                ((int_value_t *)value)->value <= 0) {
                yyerror("std.http: max_header_list_size must be a "
                        "positive integer");
                return false;
            }
            entry.settings_id = NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE;
            entry.value = (uint32_t)((int_value_t *)value)->value;
        } else if (name == "enable_push") {
            if (server) {
                yyerror("std.http: enable_push is only valid for clients");
                return false;
            }
            if (value->type != T_bool) {
                yyerror("std.http: enable_push must be a bool");
                return false;
            }
            entry.settings_id = NGHTTP2_SETTINGS_ENABLE_PUSH;
            entry.value = ((bool_value_t *)value)->value ? 1 : 0;
        } else {
            yyerror("std.http: unknown setting '%s'", name.c_str());
            return false;
        }
        entries.push_back(entry);
    }
    return true;
}

std::string h2_settings_tag(
    const std::vector<nghttp2_settings_entry> &settings) {
    if (settings.empty())
        return std::string();
    std::string tag = "|settings:";
    for (size_t i = 0; i < settings.size(); ++i) {
        tag += std::to_string((int)settings[i].settings_id);
        tag += "=";
        tag += std::to_string(settings[i].value);
        tag += ",";
    }
    return tag;
}

bool option_bool(value_t *options, const char *key, bool fallback) {
    value_t *value = dict_get(options, key);
    if (!value || value->type != T_bool)
        return fallback;
    return ((bool_value_t *)value)->value;
}

std::string option_string(value_t *options, const char *key) {
    value_t *value = dict_get(options, key);
    if (!value || value->type != T_string)
        return std::string();
    return ((string_value_t *)value)->value;
}

bool parse_h2_tls_certs(value_t *dict, const char *who,
                        std::vector<h2_tls_sni_cert> &out) {
    value_t *value = dict ? dict_get(dict, "certs") : NULL;
    if (!value || value->type == T_null)
        return true;
    if (value->type != T_list) {
        yyerror("%s certs must be a list", who);
        return false;
    }
    list_value_t *list = (list_value_t *)value;
    for (size_t i = 0; i < list->payload->items.size(); ++i) {
        value_t *item = list->payload->items[i];
        if (!item || item->type != T_dict) {
            yyerror("%s certs entries must be dicts", who);
            return false;
        }
        h2_tls_sni_cert entry;
        entry.server_name = option_string(item, "server_name");
        entry.cert_file =
            ski_path::resolve(option_string(item, "cert_path"));
        entry.key_file =
            ski_path::resolve(option_string(item, "key_path"));
        if (entry.server_name.empty() || entry.cert_file.empty() ||
            entry.key_file.empty()) {
            yyerror("%s certs entries require server_name, cert_path and "
                    "key_path", who);
            return false;
        }
        if (!ski_path::require_existing_file(entry.cert_file, who) ||
            !ski_path::require_existing_file(entry.key_file, who))
            return false;
        if (entry.server_name.find('*') != std::string::npos &&
            entry.server_name.rfind("*.", 0) != 0) {
            yyerror("%s certs wildcard server_name must start with \"*.\"",
                    who);
            return false;
        }
        for (const h2_tls_sni_cert &existing : out) {
            if (existing.server_name == entry.server_name) {
                yyerror("%s certs contains duplicate server_name", who);
                return false;
            }
        }
        out.push_back(std::move(entry));
    }
    return true;
}

value_t *h2_tls_certs_value(const std::vector<h2_tls_sni_cert> &certs) {
    value_t *list = (value_t *)newlistval();
    for (const h2_tls_sni_cert &cert : certs) {
        value_t *item = (value_t *)newdictval();
        dict_set(item, "server_name", newstrval(cert.server_name.c_str()));
        dict_set(item, "cert_path", newstrval(cert.cert_file.c_str()));
        dict_set(item, "key_path", newstrval(cert.key_file.c_str()));
        ((list_value_t *)list)->payload->items.push_back(item);
    }
    return list;
}

bool body_value(value_t *value, std::string &out, const char *who) {
    if (!value || value->type == T_null) {
        out.clear();
        return true;
    }
    if (value->type == T_string) {
        out = ((string_value_t *)value)->value;
        return true;
    }
    if (value->type == T_bytes) {
        out = ((bytes_value_t *)value)->value;
        return true;
    }
    yyerror("%s body must be string or bytes", who);
    return false;
}

bool parse_url(const std::string &url, url_parts &parts, std::string &error) {
    size_t scheme_length = 0;
    if (url.starts_with("http://")) {
        parts.tls = false;
        parts.port = 80;
        scheme_length = 7;
    } else if (url.starts_with("https://")) {
        parts.tls = true;
        parts.port = 443;
        scheme_length = 8;
    } else {
        error = "only http:// and https:// URLs are supported";
        return false;
    }
    std::string rest = url.substr(scheme_length);
    if (rest.empty()) {
        error = "URL is missing a host";
        return false;
    }

    size_t slash = rest.find('/');
    std::string authority =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    parts.path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (parts.path.empty())
        parts.path = "/";
    if (authority.empty()) {
        error = "URL is missing a host";
        return false;
    }
    if (authority.find('@') != std::string::npos) {
        error = "userinfo in URLs is not supported";
        return false;
    }

    std::string host = authority;
    std::string port_text;
    if (authority[0] == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos) {
            error = "URL has an invalid IPv6 host";
            return false;
        }
        host = authority.substr(1, close - 1);
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                error = "URL has an invalid host";
                return false;
            }
            port_text = authority.substr(close + 2);
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port_text = authority.substr(colon + 1);
        }
    }
    if (host.empty()) {
        error = "URL is missing a host";
        return false;
    }
    if (!port_text.empty()) {
        char *end = NULL;
        long port = std::strtol(port_text.c_str(), &end, 10);
        if (!end || *end != '\0' || port <= 0 || port > 65535) {
            error = "URL has an invalid port";
            return false;
        }
        parts.port = (int)port;
    }
    parts.host = host;
    parts.authority = host;
    bool default_port = (parts.tls && parts.port == 443) ||
                        (!parts.tls && parts.port == 80);
    if (!default_port)
        parts.authority += ":" + std::to_string(parts.port);
    return true;
}

bool header_is_connection_specific(const std::string &name) {
    std::string lower = lower_ascii(name);
    return lower == "connection" || lower == "host" ||
           lower == "keep-alive" || lower == "proxy-connection" ||
           lower == "transfer-encoding" || lower == "upgrade";
}

} // namespace http2_internal
} // namespace ski
