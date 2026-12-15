#include "net_address.h"

#include "builtin_enum.h"
#include "ast.h"
#include "diagnostics.h"
#include "structtype.h"

#include <cstring>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#endif

namespace ski {
namespace net_internal {

static bool parse_address_family_text(const char *text,
                                      const char *&variant);

void on_resolve(uv_getaddrinfo_t *request, int status,
                struct addrinfo *addresses) {
    resolve_state *state = (resolve_state *)request->data;
    state->status = status;
    state->addresses = addresses;
    state->done = true;
}

bool getaddrinfo_async(const char *node, const char *service,
                       const struct addrinfo *hints,
                       const event_timeout &timeout, resolve_state &state) {
    if (!event_loop_init()) {
        state.status = UV_ENOMEM;
        return false;
    }
    state.request.data = &state;
    int rc = uv_getaddrinfo(event_loop_handle(), &state.request, on_resolve,
                            node, service, hints);
    if (rc < 0) {
        state.status = rc;
        return false;
    }
    state.wait_result = event_wait(state.done, [&state] {
        uv_cancel((uv_req_t *)&state.request);
    }, timeout);
    if (state.wait_result != EVENT_WAIT_OK) {
        if (state.addresses)
            uv_freeaddrinfo(state.addresses);
        state.addresses = NULL;
        return false;
    }
    if (state.status < 0) {
        if (state.addresses)
            uv_freeaddrinfo(state.addresses);
        state.addresses = NULL;
        return false;
    }
    return true;
}

std::string service_string(int port) {
    return std::to_string(port);
}

bool get_port(struct value_t *value, int &port) {
    if (!value || value->type != T_int) {
        yyerror("port must be an integer");
        return false;
    }
    long long n = ((struct int_value_t *)value)->value;
    if (n < 0 || n > 65535) {
        yyerror("port must be in 0..65535");
        return false;
    }
    port = (int)n;
    return true;
}

bool get_optional_timeout(const std::vector<value_t *> &args, size_t index,
                          long long &timeout_ms) {
    timeout_ms = 0;
    if (args.size() <= index)
        return true;
    if (args[index]->type != T_int) {
        yyerror("timeout_ms must be an integer");
        return false;
    }
    long long value = ((struct int_value_t *)args[index])->value;
    if (value < 0) {
        yyerror("timeout_ms must be non-negative");
        return false;
    }
    timeout_ms = value;
    return true;
}
bool get_optional_family(const std::vector<value_t *> &args, size_t index,
                         int &family) {
    family = AF_UNSPEC;
    if (args.size() <= index)
        return true;
    std::string name;
    if (args[index]->type == T_string) {
        /* Internal script wrappers may still pass the legacy spelling. */
        const char *variant = NULL;
        if (!parse_address_family_text(
                ((string_value_t *)args[index])->value, variant)) {
            yyerror("family must be std.net.AddressFamily");
            return false;
        }
        name = variant;
    } else {
        int variant = -1;
        if (!builtin_enum_arg(args[index], "std.net", "AddressFamily",
                              variant)) {
            yyerror("family must be std.net.AddressFamily");
            return false;
        }
        name = ((enum_value_t *)args[index])
                   ->def->variants[(size_t)variant]
                   .name;
    }
    if (name == "Any") {
        family = AF_UNSPEC;
    } else if (name == "Ipv4") {
        family = AF_INET;
    } else if (name == "Ipv6") {
        family = AF_INET6;
    } else {
        yyerror("family must be std.net.AddressFamily.Any, .Ipv4, or .Ipv6");
        return false;
    }
    return true;
}
static bool parse_address_family_text(const char *text,
                                      const char *&variant) {
    if (std::strcmp(text, "ipv4") == 0) {
        variant = "Ipv4";
        return true;
    }
    if (std::strcmp(text, "ipv6") == 0) {
        variant = "Ipv6";
        return true;
    }
    if (std::strcmp(text, "any") == 0 || text[0] == '\0') {
        variant = "Any";
        return true;
    }
    return false;
}
value_t *net_address_family(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.net.address_family expects 1 argument");
        return NULL;
    }
    if (args[0]->type != T_string) {
        yyerror("address_family expects a string");
        return NULL;
    }
    const char *variant = NULL;
    if (!parse_address_family_text(
            ((string_value_t *)args[0])->value, variant)) {
        yyerror("address_family must be \"any\", \"ipv4\", or \"ipv6\"");
        return NULL;
    }
    value_t *result =
        builtin_enum_value("std.net", "AddressFamily", variant);
    if (!result)
        yyerror("std.net.AddressFamily is not registered");
    return result;
}
void report_timeout(const char *operation, long long timeout_ms) {
    yyerror("%s: timed out after %lld ms", operation, timeout_ms);
}
value_t *address_list_from_addrinfo(struct addrinfo *addresses) {
    struct list_value_t *list = newlistval();
    for (struct addrinfo *address = addresses; address;
         address = address->ai_next) {
        char host[64];
        int rc = -1;
        if (address->ai_family == AF_INET) {
            rc = uv_ip4_name((const struct sockaddr_in *)address->ai_addr,
                             host, sizeof host);
        } else if (address->ai_family == AF_INET6) {
            rc = uv_ip6_name((const struct sockaddr_in6 *)address->ai_addr,
                             host, sizeof host);
        }
        if (rc != 0)
            continue;

        bool duplicate = false;
        for (size_t i = 0; i < list->payload->items.size(); ++i) {
            if (std::strcmp(
                    ((struct string_value_t *)list->payload->items[i])->value,
                    host) == 0) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            list->payload->items.push_back(newstrval(host));
    }
    return (value_t *)list;
}
bool address_parts(const struct sockaddr *address, std::string &host,
                   std::string &family, int &port) {
    char text[64];
    if (address->sa_family == AF_INET) {
        const struct sockaddr_in *ipv4 =
            (const struct sockaddr_in *)address;
        if (uv_ip4_name(ipv4, text, sizeof text) != 0)
            return false;
        host = text;
        family = "Ipv4";
        port = (int)ntohs(ipv4->sin_port);
    } else if (address->sa_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 =
            (const struct sockaddr_in6 *)address;
        if (uv_ip6_name(ipv6, text, sizeof text) != 0)
            return false;
        host = text;
        family = "Ipv6";
        port = (int)ntohs(ipv6->sin6_port);
    } else {
        return false;
    }
    return true;
}
value_t *address_value(const struct sockaddr *address) {
    std::string host;
    std::string family;
    int port = 0;
    if (!address_parts(address, host, family, port))
        return NULL;

    struct dict_value_t *result = newdictval();
    value_t *family_value =
        builtin_enum_value("std.net", "AddressFamily", family.c_str());
    if (!family_value) {
        freeval((value_t *)result);
        yyerror("std.net.AddressFamily is not registered");
        return NULL;
    }
    result->payload->items.push_back(std::make_pair(
        newstrval("address"), newstrval(host.c_str())));
    result->payload->items.push_back(std::make_pair(
        newstrval("port"), newintval(port)));
    result->payload->items.push_back(std::make_pair(
        newstrval("family"), family_value));
    return (value_t *)result;
}

} // namespace net_internal
} // namespace ski
