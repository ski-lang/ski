#ifndef SKI_NET_UDP_H
#define SKI_NET_UDP_H

#include "async_support.h"
#include "valuetype.h"

#include <uv.h>

#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace ski {
namespace net_internal {

using async_state = ski_async::state;

void on_udp_close(uv_handle_t *handle);


struct udp_datagram {
    std::string data;
    struct sockaddr_storage address = {};
    int address_len = 0;
};
struct udp_recv_sync_state;
struct udp_recv_async_op;
struct udp_socket_obj : std::enable_shared_from_this<udp_socket_obj> {
    uv_udp_t *handle = NULL;
    bool receiving = false;
    size_t recv_requested = 0;
    std::string recv_buffer;
    std::deque<udp_datagram> pending;
    udp_recv_sync_state *sync_waiter = NULL;
    udp_recv_async_op *async_waiter = NULL;

    ~udp_socket_obj() { close(); }

    void close() {
        if (!handle)
            return;
        uv_udp_t *old = handle;
        handle = NULL;
        old->data = NULL;
        if (!uv_is_closing((uv_handle_t *)old))
            uv_close((uv_handle_t *)old, on_udp_close);
    }
};

struct udp_recv_sync_state {
    bool done = false;
    udp_datagram datagram;
};

struct udp_recv_async_op : async_state {
    std::shared_ptr<udp_socket_obj> udp;
};

bool is_udp_socket(struct value_t *value);
std::shared_ptr<udp_socket_obj> get_udp_socket(struct value_t *value);
value_t *udp_local_address(const udp_socket_obj *udp);
value_t *net_udp_open(const std::vector<value_t *> &args);
value_t *net_udp_bind(const std::vector<value_t *> &args);
value_t *net_udp_set_flag(const std::vector<value_t *> &args,
                          const char *name, bool multicast);
value_t *net_udp_set_ttl(const std::vector<value_t *> &args, bool multicast);
value_t *net_udp_set_membership(const std::vector<value_t *> &args);
value_t *net_udp_recvfrom(const std::vector<value_t *> &args);
value_t *net_udp_recvfrom_async(const std::vector<value_t *> &args);
value_t *net_udp_sendto(const std::vector<value_t *> &args);
value_t *net_udp_sendto_async(const std::vector<value_t *> &args);
value_t *net_udp_bind_async(const std::vector<value_t *> &args);

} // namespace net_internal
} // namespace ski

#endif
