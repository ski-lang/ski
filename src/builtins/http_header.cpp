#include "http_header.h"
#include "builtins_support.h"

#include "text_internal.h"
#include "valuetype.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <utility>

namespace ski {
namespace http_internal {

namespace {

using ski::builtins_internal::lower_ascii;

using ski::builtins_internal::dict_get;
using ski::builtins_internal::dict_set;

bool valid_request_id(const std::string &value) {
    if (value.empty() || value.size() > 128)
        return false;
    for (unsigned char c : value) {
        if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.' ||
              c == ':'))
            return false;
    }
    return true;
}

std::string generate_request_id() {
    static std::atomic<unsigned long long> sequence{0};
    static const unsigned long long nonce = []() {
        std::random_device device;
        return (static_cast<unsigned long long>(device()) << 32) ^
               static_cast<unsigned long long>(device());
    }();
    const unsigned long long stamp =
        static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    const unsigned long long seq =
        sequence.fetch_add(1, std::memory_order_relaxed);
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "%016llx%012llx%08llx",
                  nonce, stamp & 0xffffffffffffull,
                  seq & 0xffffffffull);
    return std::string(buffer);
}

std::string random_hex_id(size_t bytes) {
    static const char hex[] = "0123456789abcdef";
    /* random_device can open /dev/urandom on every call.  Seed one generator
     * per worker thread instead so trace propagation stays off the hot path. */
    static SKI_THREAD_LOCAL std::mt19937_64 engine = []() {
        std::random_device device;
        const unsigned long long seed =
            ((unsigned long long)device() << 32) ^
            (unsigned long long)device();
        return std::mt19937_64(seed);
    }();
    std::string result;
    result.reserve(bytes * 2);
    unsigned long long word = 0;
    for (size_t i = 0; i < bytes; ++i) {
        if (i % 8 == 0)
            word = engine();
        const unsigned char value =
            (unsigned char)((word >> ((i % 8) * 8)) & 0xff);
        result.push_back(hex[(value >> 4) & 0x0f]);
        result.push_back(hex[value & 0x0f]);
    }
    return result;
}

bool hex_string(const std::string &value, size_t expected) {
    if (value.size() != expected)
        return false;
    for (unsigned char c : value) {
        if (!std::isxdigit(c))
            return false;
    }
    return true;
}

bool all_zero_hex(const std::string &value) {
    for (char c : value) {
        if (c != '0')
            return false;
    }
    return true;
}

struct trace_context {
    std::string trace_id;
    std::string span_id;
    std::string parent_span_id;
    std::string flags;
};

trace_context compute_trace_context(value_t *header_values) {
    trace_context result;
    result.trace_id = random_hex_id(16);
    result.span_id = random_hex_id(8);
    result.flags = "01";

    std::string incoming = first_header_value(header_values, "traceparent");
    std::string version;
    std::string trace_id;
    std::string parent_id;
    std::string flags;
    size_t start = 0;
    for (int part = 0; part < 4; ++part) {
        size_t end = incoming.find('-', start);
        if (end == std::string::npos) {
            end = incoming.size();
            if (part != 3)
                return result;
        }
        std::string value = incoming.substr(start, end - start);
        if (part == 0)
            version = value;
        else if (part == 1)
            trace_id = value;
        else if (part == 2)
            parent_id = value;
        else
            flags = value;
        start = end + 1;
    }
    if (start != incoming.size() + 1)
        return result;
    if (version != "00" || !hex_string(trace_id, 32) ||
        all_zero_hex(trace_id) || !hex_string(parent_id, 16) ||
        all_zero_hex(parent_id) || !hex_string(flags, 2))
        return result;

    result.trace_id = trace_id;
    result.parent_span_id = parent_id;
    result.flags = flags;
    return result;
}

} // namespace

bool header_exists(value_t *headers, const char *name) {
    if (!headers || headers->type != T_dict)
        return false;
    std::string target = lower_ascii(name);
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        if (key->type != T_string)
            continue;
        if (lower_ascii(((string_value_t *)key)->value) == target)
            return true;
    }
    return false;
}

std::string header_value(value_t *headers, const char *name) {
    if (!headers || headers->type != T_dict)
        return std::string();
    std::string target = lower_ascii(name);
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type != T_string ||
            lower_ascii(((string_value_t *)key)->value) != target)
            continue;
        if (value->type == T_string)
            return ((string_value_t *)value)->value;
        if (value->type == T_list) {
            list_value_t *list = (list_value_t *)value;
            if (!list->payload->items.empty()) {
                value_t *first = list->payload->items[0];
                if (first && first->type == T_string)
                    return ((string_value_t *)first)->value;
            }
        }
    }
    return std::string();
}

bool headers_request_close(value_t *headers) {
    std::string connection = lower_ascii(header_value(headers, "Connection"));
    return connection.find("close") != std::string::npos;
}

bool append_headers(std::string &out, value_t *headers, std::string &error) {
    if (!headers || headers->type == T_null)
        return true;
    if (headers->type != T_dict) {
        error = "headers must be a dict";
        return false;
    }
    dict_value_t *dict = (dict_value_t *)headers;
    for (size_t i = 0; i < dict->payload->items.size(); ++i) {
        value_t *key = dict->payload->items[i].first;
        value_t *value = dict->payload->items[i].second;
        if (key->type != T_string) {
            error = "header names must be strings";
            return false;
        }
        const char *name = ((string_value_t *)key)->value;
        if (value->type == T_string) {
            out += name;
            out += ": ";
            out += ((string_value_t *)value)->value;
            out += "\r\n";
            continue;
        }
        if (value->type == T_list) {
            list_value_t *list = (list_value_t *)value;
            for (value_t *item : list->payload->items) {
                if (!item || item->type != T_string) {
                    error = "header list values must be strings";
                    return false;
                }
                out += name;
                out += ": ";
                out += ((string_value_t *)item)->value;
                out += "\r\n";
            }
            continue;
        }
        error = "header names and values must be strings or string lists";
        return false;
    }
    return true;
}

value_t *headers_dict(const http1::message &message) {
    value_t *headers = (value_t *)newdictval();
    for (size_t i = 0; i < message.headers.size(); ++i) {
        std::string name = lower_ascii(message.headers[i].name);
        dict_set(headers, name, newstrval(message.headers[i].value.c_str()));
    }
    return headers;
}

std::string trim_header_text(const std::string &text) {
    size_t start = 0;
    size_t end = text.size();
    while (start < end &&
           (text[start] == ' ' || text[start] == '\t' ||
            text[start] == '\r' || text[start] == '\n'))
        ++start;
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' ||
            text[end - 1] == '\r' || text[end - 1] == '\n'))
        --end;
    return text.substr(start, end - start);
}

value_t *make_header_values_dict() {
    return (value_t *)newdictval();
}

void add_header_value(value_t *values, const std::string &name,
                      const std::string &value) {
    if (!values || values->type != T_dict)
        return;
    std::string key = lower_ascii(name);
    value_t *existing = dict_get(values, key.c_str());
    if (!existing) {
        dict_set(values, key, newstrval(value.c_str()));
        return;
    }
    if (existing->type == T_string) {
        list_value_t *list = (list_value_t *)newlistval();
        list->payload->items.push_back(dupval(existing));
        list->payload->items.push_back(newstrval(value.c_str()));
        dict_set(values, key, (value_t *)list);
        return;
    }
    if (existing->type == T_list) {
        ((list_value_t *)existing)->payload->items.push_back(
            newstrval(value.c_str()));
        return;
    }
    dict_set(values, key, newstrval(value.c_str()));
}

std::string first_header_value(value_t *values, const char *name) {
    if (!values || values->type != T_dict)
        return std::string();
    value_t *value = dict_get(values, name);
    if (!value)
        return std::string();
    if (value->type == T_string)
        return ((string_value_t *)value)->value;
    if (value->type == T_list) {
        list_value_t *list = (list_value_t *)value;
        if (!list->payload->items.empty()) {
            value_t *first = list->payload->items[0];
            if (first && first->type == T_string)
                return ((string_value_t *)first)->value;
        }
    }
    return std::string();
}

std::string compute_request_id(value_t *header_values) {
    std::string incoming = first_header_value(header_values, "x-request-id");
    if (valid_request_id(incoming))
        return incoming;
    return generate_request_id();
}

void add_trace_context(value_t *request, value_t *header_values) {
    trace_context trace = compute_trace_context(header_values);
    dict_set(request, "trace_id", newstrval(trace.trace_id.c_str()));
    dict_set(request, "span_id", newstrval(trace.span_id.c_str()));
    dict_set(request, "trace_flags", newstrval(trace.flags.c_str()));
    if (!trace.parent_span_id.empty()) {
        dict_set(request, "parent_span_id",
                 newstrval(trace.parent_span_id.c_str()));
    }
    std::string traceparent = "00-" + trace.trace_id + "-" +
                              trace.span_id + "-" + trace.flags;
    dict_set(request, "traceparent", newstrval(traceparent.c_str()));
}

} // namespace http_internal
} // namespace ski
