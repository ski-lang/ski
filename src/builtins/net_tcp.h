#ifndef SKI_NET_TCP_H
#define SKI_NET_TCP_H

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

void on_tcp_close(uv_handle_t *handle);


struct net_socket;
struct accept_async_op;
struct recv_async_op;
struct accept_state {
    bool done = false;
    int status = 0;
    std::shared_ptr<net_socket> client;
};
struct net_socket : std::enable_shared_from_this<net_socket> {
    uv_tcp_t *handle = NULL;
    bool listening = false;
    accept_state *pending_accept = NULL;
    std::deque<std::shared_ptr<net_socket>> pending_clients;
    std::deque<accept_async_op *> pending_async_accepts;
    recv_async_op *pending_async_read = NULL;

    bool reading = false;
    bool read_done = false;
    bool read_eof = false;
    bool read_failed = false;
    int read_status = 0;
    int read_error = 0;
    size_t read_requested = 0;
    std::string read_buffer;
    std::string read_result;

    ~net_socket() {
        close();
    }

    void close() {
        if (!handle)
            return;
        uv_tcp_t *old = handle;
        handle = NULL;
        old->data = NULL;
        if (!uv_is_closing((uv_handle_t *)old))
            uv_close((uv_handle_t *)old, on_tcp_close);
    }
};
struct accept_async_op : async_state {
    std::shared_ptr<net_socket> listener;
};
struct recv_async_op : async_state {
    std::shared_ptr<net_socket> socket;
    bool stream_mode = false;
};

bool get_tcp_socket(struct value_t *value,
                    std::shared_ptr<net_socket> &socket);
bool get_tcp_socket_or_listener(struct value_t *value,
                                std::shared_ptr<net_socket> &socket);
void close_net_socket(net_socket *socket);
value_t *net_tcp_connect(const std::vector<value_t *> &args);
value_t *net_tcp_listen(const std::vector<value_t *> &args);
value_t *net_accept(const std::vector<value_t *> &args);
value_t *net_send(const std::vector<value_t *> &args);
value_t *net_recv(const std::vector<value_t *> &args);
value_t *net_resolve(const std::vector<value_t *> &args);
value_t *net_socket_shutdown(const std::vector<value_t *> &args);
value_t *net_address(const std::vector<value_t *> &args, bool peer);
value_t *net_tcp_connect_async(const std::vector<value_t *> &args);
value_t *net_tcp_listen_async(const std::vector<value_t *> &args);
value_t *net_accept_async(const std::vector<value_t *> &args);
value_t *net_send_async(const std::vector<value_t *> &args);
value_t *net_recv_async(const std::vector<value_t *> &args);
value_t *net_resolve_async(const std::vector<value_t *> &args);
value_t *net_shutdown_async(const std::vector<value_t *> &args);

std::shared_ptr<net_socket> new_socket();
value_t *new_socket_value(std::shared_ptr<net_socket> socket);
value_t *new_listener_value(std::shared_ptr<net_socket> socket);
bool get_tcp_listener(struct value_t *value,
                      std::shared_ptr<net_socket> &listener);
void on_connection(uv_stream_t *server, int status);
void on_alloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf);
void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *);
void cancel_accept_async(accept_async_op *op);
void cancel_recv_async(recv_async_op *op);

} // namespace net_internal
} // namespace ski

#endif
