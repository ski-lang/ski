#include "net.h"
#include "net_address.h"
#include "net_udp.h"
#include "net_tcp.h"

#include "ast.h"
#include "async_support.h"
#include "builtin_enum.h"
#include "dict.h"
#include "event_loop.h"
#include "platform.h"
#include "repl.h"
#include "structtype.h"
#include "task.h"
#include "valuetype.h"

#include <uv.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#endif

namespace {

using namespace ski::net_internal;

using async_state = ski_async::state;
using ski_async::async_complete;
using ski_async::async_fail;
using ski_async::async_cancel;
using ski_async::async_timeout;
using ski_async::start_async_timeout;
using ski_async::prepare_async;
using ski_async::async_timeout_error;

value_t *net_close(const std::vector<value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.net.close expects 1 argument");
        return NULL;
    }
    if (is_udp_socket(args[0])) {
        std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
        if (!udp)
            return NULL;
        udp->close();
        return newnull();
    }
    std::shared_ptr<net_socket> socket;
    if (!get_tcp_socket_or_listener(args[0], socket))
        return NULL;
    close_net_socket(socket.get());
    return newnull();
}

} // namespace


bool net_peek(value_t *socket_value, std::string &data, std::size_t size,
              long long timeout_ms) {
    data.clear();
    std::shared_ptr<net_socket> socket;
    if (!get_tcp_socket(socket_value, socket) || !socket || !socket->handle)
        return false;
    if (size == 0)
        return true;
    uv_os_fd_t fd = (uv_os_fd_t)-1;
    if (uv_fileno((uv_handle_t *)socket->handle, &fd) != 0)
        return false;
    std::vector<char> buffer(size);
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 50);
    for (;;) {
        int received = -1;
#ifdef _WIN32
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET((SOCKET)fd, &readfds);
        timeval tv = {0, 0};
        int ready = select(0, &readfds, nullptr, nullptr, &tv);
        if (ready > 0)
            received = ::recv((SOCKET)fd, buffer.data(), (int)size, MSG_PEEK);
        else if (ready < 0)
            return false;
#else
        struct pollfd pfd;
        pfd.fd = (int)fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int ready = poll(&pfd, 1, 0);
        if (ready > 0)
            received = (int)::recv((int)fd, buffer.data(), size, MSG_PEEK);
        else if (ready < 0)
            return false;
#endif
        if (received > 0) {
            data.assign(buffer.data(), (std::size_t)received);
            return true;
        }
        if (received == 0)
            return false;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void net_shutdown() {
    uv_loop_t *loop = event_loop_handle();
    if (!loop)
        return;
    uv_walk(loop, [](uv_handle_t *handle, void *) {
        if (handle->type == UV_UDP) {
            udp_socket_obj *udp = (udp_socket_obj *)handle->data;
            if (udp) {
                udp->handle = NULL;
                handle->data = NULL;
            }
            if (!uv_is_closing(handle))
                uv_close(handle, on_udp_close);
            return;
        }
        if (handle->type != UV_TCP)
            return;
        net_socket *socket = (net_socket *)handle->data;
        if (socket) {
            socket->handle = NULL;
            handle->data = NULL;
        }
        if (!uv_is_closing(handle))
            uv_close(handle, on_tcp_close);
    }, NULL);
}

struct value_t *call_net_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    switch (functype) {
        case B_net_tcp_connect:
            return net_tcp_connect(args);
        case B_net_tcp_listen:
            return net_tcp_listen(args);
        case B_net_tcp_accept:
            return net_accept(args);
        case B_net_tcp_send:
            return net_send(args);
        case B_net_tcp_recv:
            return net_recv(args);
        case B_net_close:
            return net_close(args);
        case B_net_resolve:
            return net_resolve(args);
        case B_net_address_family:
            return net_address_family(args);
        case B_net_tcp_shutdown:
            return net_socket_shutdown(args);
        case B_net_local_addr:
            return net_address(args, false);
        case B_net_tcp_peer_addr:
            return net_address(args, true);
        case B_net_tcp_connect_async:
            return net_tcp_connect_async(args);
        case B_net_tcp_listen_async:
            return net_tcp_listen_async(args);
        case B_net_tcp_accept_async:
            return net_accept_async(args);
        case B_net_tcp_send_async:
            return net_send_async(args);
        case B_net_tcp_recv_async:
            return net_recv_async(args);
        case B_net_resolve_async:
            return net_resolve_async(args);
        case B_net_tcp_shutdown_async:
            return net_shutdown_async(args);
        case B_net_udp_open:
            return net_udp_open(args);
        case B_net_udp_bind:
            return net_udp_bind(args);
        case B_net_udp_sendto:
            return net_udp_sendto(args);
        case B_net_udp_recvfrom:
            return net_udp_recvfrom(args);
        case B_net_udp_set_broadcast:
            return net_udp_set_flag(args, "udp_set_broadcast", false);
        case B_net_udp_set_multicast_loop:
            return net_udp_set_flag(args, "udp_set_multicast_loop", true);
        case B_net_udp_set_ttl:
            return net_udp_set_ttl(args, false);
        case B_net_udp_set_multicast_ttl:
            return net_udp_set_ttl(args, true);
        case B_net_udp_set_membership:
            return net_udp_set_membership(args);
        case B_net_udp_bind_async:
            return net_udp_bind_async(args);
        case B_net_udp_sendto_async:
            return net_udp_sendto_async(args);
        case B_net_udp_recvfrom_async:
            return net_udp_recvfrom_async(args);
        default:
            yyerror("unknown network function");
            return NULL;
    }
}
