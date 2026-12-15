#ifndef SKI_NET_ADDRESS_H
#define SKI_NET_ADDRESS_H

#include "event_loop.h"
#include "valuetype.h"

#include <uv.h>

#include <string>
#include <vector>

namespace ski {
namespace net_internal {

struct resolve_state {
    bool done = false;
    int status = 0;
    struct addrinfo *addresses = NULL;
    uv_getaddrinfo_t request = {};
    event_wait_result wait_result = EVENT_WAIT_OK;
};

bool getaddrinfo_async(const char *node, const char *service,
                       const struct addrinfo *hints,
                       const event_timeout &timeout, resolve_state &state);
std::string service_string(int port);
bool get_port(struct value_t *value, int &port);
inline const struct socket_ops network_socket_capabilities = {};
bool get_optional_timeout(const std::vector<value_t *> &args, size_t index,
                          long long &timeout_ms);
bool get_optional_family(const std::vector<value_t *> &args, size_t index,
                         int &family);
value_t *net_address_family(const std::vector<value_t *> &args);
void report_timeout(const char *operation, long long timeout_ms);
value_t *address_list_from_addrinfo(struct addrinfo *addresses);
bool address_parts(const struct sockaddr *address, std::string &host,
                   std::string &family, int &port);
value_t *address_value(const struct sockaddr *address);

} // namespace net_internal
} // namespace ski

#endif
