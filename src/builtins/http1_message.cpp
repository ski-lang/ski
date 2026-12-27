#include "http1_message.h"
#include "builtins_support.h"

#include "http_cookie.h"
#include "http_header.h"
#include "http_url.h"
#include "http1_message.h"
#include "encoding.h"
#include "net.h"
#include "net_internal.h"
#include "http_header.h"
#include "symbol.h"

#include <cstring>
#include <string>
#include <vector>
#include <utility>

namespace ski {
namespace http_internal {

namespace {

using ski::builtins_internal::free_args;

using ski::builtins_internal::call_net;
using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;
} // namespace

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

const char *reason_phrase(int status) {
    switch (status) {
        case 101: return "Switching Protocols";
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
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "";
    }
}

value_t *make_response(const http1::message &message) {
    value_t *response = (value_t *)newdictval();
    dict_set(response, "status", newintval(message.status_code));
    dict_set(response, "status_text",
             newstrval(message.status_text.c_str()));
    dict_set(response, "headers", headers_dict(message));
    dict_set(response, "body", newbytesval(message.body));
    dict_set(response, "http_major", newintval(message.http_major));
    dict_set(response, "http_minor", newintval(message.http_minor));
    std::string protocol = "http/" + std::to_string(message.http_major) +
                           "." + std::to_string(message.http_minor);
    dict_set(response, "protocol", newstrval(protocol.c_str()));
    dict_set(response, "set_cookie", set_cookie_list(message.headers));
    return response;
}

std::string build_response(int status, value_t *headers,
                           const std::string &body, bool keep_alive,
                           std::string &error, bool chunked) {
    std::string response = "HTTP/1.1 ";
    response += std::to_string(status);
    response += " ";
    response += reason_phrase(status);
    response += "\r\n";
    if (chunked) {
        if (!header_exists(headers, "Content-Length") &&
            !header_exists(headers, "Transfer-Encoding"))
            response += "Transfer-Encoding: chunked\r\n";
    } else if (!body.empty() && !header_exists(headers, "Content-Length")) {
        response += "Content-Length: ";
        response += std::to_string(body.size());
        response += "\r\n";
    }
    if (!header_exists(headers, "Connection"))
        response += keep_alive ? "Connection: keep-alive\r\n"
                               : "Connection: close\r\n";
    if (!append_headers(response, headers, error))
        return std::string();
    response += "\r\n";
    if (!chunked)
        response += body;
    return response;
}

std::string decoded_query_part(const std::string &text) {
    std::string decoded;
    std::string ignored;
    if (url_decode_component(text, decoded, ignored))
        return decoded;
    return text;
}

void add_query_value(value_t *query, const std::string &key,
                     const std::string &value) {
    value_t *existing = dict_get(query, key.c_str());
    if (!existing) {
        dict_set(query, key, newstrval(value.c_str()));
        return;
    }
    if (existing->type == T_string) {
        list_value_t *list = (list_value_t *)newlistval();
        list->payload->items.push_back(dupval(existing));
        list->payload->items.push_back(newstrval(value.c_str()));
        dict_set(query, key, (value_t *)list);
        return;
    }
    if (existing->type == T_list) {
        ((list_value_t *)existing)->payload->items.push_back(
            newstrval(value.c_str()));
        return;
    }
    dict_set(query, key, newstrval(value.c_str()));
}

value_t *parse_query_string(const std::string &query) {
    value_t *result = (value_t *)newdictval();
    size_t start = 0;
    while (start <= query.size()) {
        size_t end = query.find('&', start);
        if (end == std::string::npos)
            end = query.size();
        if (end > start) {
            std::string pair = query.substr(start, end - start);
            size_t equals = pair.find('=');
            std::string key =
                equals == std::string::npos ? pair : pair.substr(0, equals);
            std::string value =
                equals == std::string::npos ? "" : pair.substr(equals + 1);
            add_query_value(result, decoded_query_part(key),
                            decoded_query_part(value));
        }
        if (end == query.size())
            break;
        start = end + 1;
    }
    return result;
}

void fill_request_context(value_t *request, const std::string &target,
                          value_t *header_values) {
    if (!request || request->type != T_dict)
        return;
    std::string path;
    std::string query;
    split_request_target(target, path, query);
    dict_set(request, "target", newstrval(target.c_str()));
    dict_set(request, "path", newstrval(path.c_str()));
    dict_set(request, "query", parse_query_string(query));
    dict_set(request, "header_values", dupval(header_values));
    dict_set(request, "cookies", cookies_from_header_values(header_values));
    dict_set(request, "request_id",
             newstrval(compute_request_id(header_values).c_str()));
    add_trace_context(request, header_values);

    std::string forwarded_for =
        first_header_value(header_values, "x-forwarded-for");
    if (!forwarded_for.empty())
        dict_set(request, "forwarded_for",
                 newstrval(forwarded_for.c_str()));
    std::string forwarded_proto =
        first_header_value(header_values, "x-forwarded-proto");
    if (!forwarded_proto.empty())
        dict_set(request, "forwarded_proto",
                 newstrval(forwarded_proto.c_str()));

    value_t *remote = dict_get(request, "remote_addr");
    if (remote && remote->type == T_string)
        dict_set(request, "client_ip", dupval(remote));
}

value_t *make_request(value_t *client, const http1::message &message) {
    value_t *request = (value_t *)newdictval();
    dict_set(request, "method", newstrval(message.method.c_str()));
    dict_set(request, "headers", headers_dict(message));
    dict_set(request, "body", newbytesval(message.body));
    dict_set(request, "http_major", newintval(message.http_major));
    dict_set(request, "http_minor", newintval(message.http_minor));
    dict_set(request, "keep_alive", newboolval(message.keep_alive));
    dict_set(request, "socket", dupval(client));

    value_t *header_values = make_header_values_dict();
    for (const http1::header &header : message.headers)
        add_header_value(header_values, header.name, header.value);

    value_t *peer = call_net(B_net_tcp_peer_addr, {dupval(client)});
    if (peer && peer->type == T_dict) {
        value_t *address = dict_get(peer, "address");
        value_t *port = dict_get(peer, "port");
        if (address)
            dict_set(request, "remote_addr", dupval(address));
        if (port)
            dict_set(request, "remote_port", dupval(port));
    }
    freeval(peer);
    fill_request_context(request, message.url, header_values);
    freeval(header_values);
    return request;
}


value_t *make_pull_request(
    value_t *stream, const http1::message &message,
    const std::shared_ptr<http1_pull_body> &body) {
    value_t *request = make_request(stream, message);
    dict_set(request, "body_reader", new_request_body_value(body));
    return request;
}


} // namespace http_internal
} // namespace ski
