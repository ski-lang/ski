#include "net_udp.h"

#include "net.h"
#include "net_address.h"
#include "ast.h"
#include "builtin_enum.h"
#include "diagnostics.h"
#include "runtime_state.h"
#include "structtype.h"

#include <cstring>
#include "control_runtime.h"

namespace ski {
namespace net_internal {

using ski_async::async_complete;
using ski_async::async_fail;
using ski_async::async_cancel;
using ski_async::async_timeout;
using ski_async::start_async_timeout;
using ski_async::prepare_async;
using ski_async::async_timeout_error;

// ---------------------------------------------------------------- UDP -----



void on_udp_close(uv_handle_t *handle) { delete (uv_udp_t *)handle; }


std::string udp_describe(const void *data) {
    const udp_socket_obj *udp = (const udp_socket_obj *)data;
    if (!udp || !udp->handle)
        return "<udp_socket closed>";
    return "<udp_socket>";
}

const struct native_type udp_socket_meta = {
    "udp_socket",
    udp_describe,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    &network_socket_capabilities,
    nullptr,
};

value_t *new_udp_value(std::shared_ptr<udp_socket_obj> udp) {
    return newuserdataval(&udp_socket_meta, udp);
}

bool is_udp_socket(struct value_t *value) {
    return value && value->type == T_userdata &&
           ((struct userdata_value_t *)value)->meta == &udp_socket_meta;
}

std::shared_ptr<udp_socket_obj> get_udp_socket(struct value_t *value) {
    if (!is_udp_socket(value)) {
        yyerror("expected a udp socket, got %s", typename_of(value));
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp =
        std::static_pointer_cast<udp_socket_obj>(
            ((struct userdata_value_t *)value)->data);
    if (!udp || !udp->handle) {
        yyerror("udp socket is closed");
        return NULL;
    }
    return udp;
}

std::shared_ptr<udp_socket_obj> new_udp_socket(int family) {
    if (!event_loop_init())
        return NULL;
    std::shared_ptr<udp_socket_obj> udp = std::make_shared<udp_socket_obj>();
    udp->handle = new uv_udp_t;
    int rc = uv_udp_init_ex(event_loop_handle(), udp->handle, family);
    if (rc < 0) {
        delete udp->handle;
        udp->handle = NULL;
        return NULL;
    }
    udp->handle->data = udp.get();
    return udp;
}

value_t *udp_completed_task(value_t *value) {
    task_ptr task = task_create();
    task_complete(task, value);
    return new_task_value(std::move(task));
}

value_t *udp_failed_task(const std::string &error) {
    task_ptr task = task_create();
    task_fail(task, error);
    return new_task_value(std::move(task));
}

bool get_udp_option(const std::vector<value_t *> &args, size_t index,
                    const char *name, bool &flag) {
    flag = false;
    if (args.size() <= index)
        return true;
    if (args[index]->type != T_dict) {
        yyerror("udp options must be a dict");
        return false;
    }
    value_t *entry_value = NULL;
    for (const auto &entry :
         ((struct dict_value_t *)args[index])->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((struct string_value_t *)entry.first)->value,
                        name) == 0) {
            entry_value = entry.second;
            break;
        }
    }
    if (entry_value) {
        if (entry_value->type != T_bool) {
            yyerror("udp %s must be a bool", name);
            return false;
        }
        flag = ((struct bool_value_t *)entry_value)->value;
    }
    return true;
}

value_t *udp_datagram_value(const udp_datagram &datagram) {
    std::string host;
    std::string family;
    int port = 0;
    if (!address_parts((const struct sockaddr *)&datagram.address, host,
                       family, port)) {
        yyerror("udp_recvfrom: unsupported address family");
        return NULL;
    }
    struct dict_value_t *result = newdictval();
    value_t *family_value =
        builtin_enum_value("std.net", "AddressFamily", family.c_str());
    if (!family_value) {
        freeval((value_t *)result);
        yyerror("std.net.AddressFamily is not registered");
        return NULL;
    }
    result->payload->items.push_back(std::make_pair(
        newstrval("data"), newbytesval(datagram.data)));
    result->payload->items.push_back(std::make_pair(
        newstrval("address"), newstrval(host.c_str())));
    result->payload->items.push_back(std::make_pair(
        newstrval("port"), newintval(port)));
    result->payload->items.push_back(std::make_pair(
        newstrval("family"), family_value));
    return (value_t *)result;
}

value_t *net_udp_open(const std::vector<value_t *> &args) {
    if (args.size() > 1) {
        yyerror("std.net.udp_open expects 0 or 1 argument");
        return NULL;
    }
    int family = AF_UNSPEC;
    if (!get_optional_family(args, 0, family))
        return NULL;
    if (runtime_interrupted())
        return NULL;
    std::shared_ptr<udp_socket_obj> udp = new_udp_socket(family);
    if (!udp) {
        yyerror("udp_open: cannot initialize udp socket");
        return NULL;
    }
    return new_udp_value(std::move(udp));
}

value_t *net_udp_bind(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 5) {
        yyerror("std.net.udp_bind expects 2 to 5 arguments");
        return NULL;
    }
    if (args[0]->type != T_string) {
        yyerror("udp_bind host must be a string");
        return NULL;
    }
    int port = 0;
    if (!get_port(args[1], port))
        return NULL;
    long long timeout_ms = 0;
    if (!get_optional_timeout(args, 2, timeout_ms))
        return NULL;
    int family = AF_UNSPEC;
    if (!get_optional_family(args, 3, family))
        return NULL;
    bool reuseaddr = false;
    if (!get_udp_option(args, 4, "reuseaddr", reuseaddr))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    struct addrinfo hints = {};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;

    event_timeout timeout = make_event_timeout(timeout_ms);
    std::string service = service_string(port);
    const char *host = ((struct string_value_t *)args[0])->value;
    resolve_state resolved;
    if (!getaddrinfo_async(host[0] ? host : NULL, service.c_str(), &hints,
                            timeout, resolved)) {
        if (runtime_interrupted())
            return NULL;
        if (resolved.wait_result == EVENT_WAIT_TIMEOUT) {
            report_timeout("udp_bind", timeout_ms);
            return NULL;
        }
        yyerror("udp_bind: %s", uv_strerror(resolved.status));
        return NULL;
    }

    unsigned int flags = reuseaddr ? UV_UDP_REUSEADDR : 0;
    int last_status = 0;
    for (struct addrinfo *address = resolved.addresses; address;
         address = address->ai_next) {
        if (runtime_interrupted() || event_timeout_expired(timeout))
            break;
        std::shared_ptr<udp_socket_obj> udp =
            new_udp_socket(address->ai_family);
        if (!udp) {
            last_status = UV_ENOMEM;
            continue;
        }
        int rc = uv_udp_bind(udp->handle, address->ai_addr, flags);
        if (rc == 0) {
            uv_freeaddrinfo(resolved.addresses);
            return new_udp_value(std::move(udp));
        }
        last_status = rc;
        udp->close();
    }

    uv_freeaddrinfo(resolved.addresses);
    if (runtime_interrupted())
        return NULL;
    if (event_timeout_expired(timeout)) {
        report_timeout("udp_bind", timeout_ms);
        return NULL;
    }
    yyerror("udp_bind: %s",
            uv_strerror(last_status ? last_status : UV_EINVAL));
    return NULL;
}

value_t *udp_local_address(const udp_socket_obj *udp) {
    struct sockaddr_storage storage = {};
    int length = (int)sizeof storage;
    int rc = uv_udp_getsockname(udp->handle, (struct sockaddr *)&storage,
                                &length);
    if (rc < 0) {
        yyerror("local_addr: %s", uv_strerror(rc));
        return NULL;
    }
    value_t *result = address_value((const struct sockaddr *)&storage);
    if (!result)
        yyerror("local_addr: unsupported address family");
    return result;
}

value_t *net_udp_set_flag(const std::vector<value_t *> &args,
                          const char *name, bool multicast) {
    if (args.size() != 2) {
        yyerror("std.net.%s expects 2 arguments", name);
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
    if (!udp)
        return NULL;
    if (args[1]->type != T_bool) {
        yyerror("%s expects a bool", name);
        return NULL;
    }
    int enabled = ((struct bool_value_t *)args[1])->value ? 1 : 0;
    int rc = multicast ? uv_udp_set_multicast_loop(udp->handle, enabled)
                       : uv_udp_set_broadcast(udp->handle, enabled);
    if (rc < 0) {
        yyerror("%s: %s", name, uv_strerror(rc));
        return NULL;
    }
    return newnull();
}

value_t *net_udp_set_ttl(const std::vector<value_t *> &args, bool multicast) {
    if (args.size() != 2) {
        yyerror("std.net.%s expects 2 arguments",
                multicast ? "udp_set_multicast_ttl" : "udp_set_ttl");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
    if (!udp)
        return NULL;
    if (args[1]->type != T_int) {
        yyerror("udp ttl must be an integer");
        return NULL;
    }
    long long ttl = ((struct int_value_t *)args[1])->value;
    if (ttl < 0 || ttl > 255) {
        yyerror("udp ttl must be in 0..255");
        return NULL;
    }
    int rc = multicast ? uv_udp_set_multicast_ttl(udp->handle, (int)ttl)
                       : uv_udp_set_ttl(udp->handle, (int)ttl);
    if (rc < 0) {
        yyerror("%s: %s", multicast ? "udp_set_multicast_ttl" : "udp_set_ttl",
                uv_strerror(rc));
        return NULL;
    }
    return newnull();
}

value_t *net_udp_set_membership(const std::vector<value_t *> &args) {
    if (args.size() != 4) {
        yyerror("std.net.udp_set_membership expects 4 arguments");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
    if (!udp)
        return NULL;
    if (args[1]->type != T_string || args[2]->type != T_string) {
        yyerror("udp_set_membership expects string addresses and action");
        return NULL;
    }
    int action = -1;
    if (!builtin_enum_arg(args[3], "std.net", "MulticastAction", action)) {
        yyerror("udp_set_membership mode must be std.net.MulticastAction");
        return NULL;
    }
    const std::string &mode =
        ((enum_value_t *)args[3])
            ->def->variants[(size_t)action]
            .name;
    uv_membership membership;
    if (mode == "Join") {
        membership = UV_JOIN_GROUP;
    } else if (mode == "Leave") {
        membership = UV_LEAVE_GROUP;
    } else {
        yyerror("udp_set_membership mode must be "
                "std.net.MulticastAction.Join or .Leave");
        return NULL;
    }
    const char *multicast =
        ((struct string_value_t *)args[1])->value;
    const char *iface_addr =
        ((struct string_value_t *)args[2])->value;
    int rc = uv_udp_set_membership(udp->handle, multicast,
                                   iface_addr[0] ? iface_addr : NULL,
                                   membership);
    if (rc < 0) {
        yyerror("udp_set_membership: %s", uv_strerror(rc));
        return NULL;
    }
    return newnull();
}

void on_udp_alloc(uv_handle_t *handle, size_t suggested_size, uv_buf_t *buf) {
    udp_socket_obj *udp = (udp_socket_obj *)handle->data;
    if (!udp) {
        buf->base = NULL;
        buf->len = 0;
        return;
    }
    size_t size = udp->recv_requested ? udp->recv_requested : suggested_size;
    if (size == 0)
        size = 1;
    udp->recv_buffer.resize(size);
    buf->base = &udp->recv_buffer[0];
    buf->len = size;
}

void on_udp_recv(uv_udp_t *handle, ssize_t nread, const uv_buf_t *buf,
                 const struct sockaddr *addr, unsigned int flags) {
    (void)flags;
    udp_socket_obj *udp = (udp_socket_obj *)handle->data;
    if (!udp || nread <= 0)
        return;

    udp_datagram datagram;
    datagram.data.assign(buf->base, (size_t)nread);
    if (addr) {
        size_t length = 0;
        if (addr->sa_family == AF_INET)
            length = sizeof(struct sockaddr_in);
        else if (addr->sa_family == AF_INET6)
            length = sizeof(struct sockaddr_in6);
        if (length && length <= sizeof datagram.address) {
            std::memcpy(&datagram.address, addr, length);
            datagram.address_len = (int)length;
        }
    }

    if (udp->sync_waiter) {
        udp_recv_sync_state *state = udp->sync_waiter;
        udp->sync_waiter = NULL;
        state->datagram = std::move(datagram);
        state->done = true;
        return;
    }
    if (udp->async_waiter) {
        udp_recv_async_op *op = udp->async_waiter;
        udp->async_waiter = NULL;
        value_t *result = udp_datagram_value(datagram);
        if (result)
            async_complete(op, result);
        else
            async_fail(op, "udp_recvfrom_async: unsupported address family");
        return;
    }
    udp->pending.push_back(std::move(datagram));
}

bool udp_start_receiving(udp_socket_obj *udp, size_t requested,
                         const char *operation) {
    if (udp->receiving)
        return true;
    udp->recv_requested = requested;
    int rc = uv_udp_recv_start(udp->handle, on_udp_alloc, on_udp_recv);
    if (rc < 0) {
        yyerror("%s: %s", operation, uv_strerror(rc));
        return false;
    }
    udp->receiving = true;
    return true;
}

value_t *net_udp_recvfrom(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.net.udp_recvfrom expects 2 or 3 arguments");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
    if (!udp)
        return NULL;
    if (args[1]->type != T_int ||
        ((struct int_value_t *)args[1])->value < 0) {
        yyerror("udp_recvfrom size must be a non-negative integer");
        return NULL;
    }
    size_t requested = (size_t)((struct int_value_t *)args[1])->value;
    long long timeout_ms = 0;
    if (!get_optional_timeout(args, 2, timeout_ms))
        return NULL;
    if (requested == 0)
        return newbytesval(std::string());
    if (!udp->pending.empty()) {
        udp_datagram datagram = std::move(udp->pending.front());
        udp->pending.pop_front();
        return udp_datagram_value(datagram);
    }
    udp->recv_requested = requested;
    if (!udp_start_receiving(udp.get(), requested, "udp_recvfrom"))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    udp_recv_sync_state state;
    udp->sync_waiter = &state;
    event_timeout timeout = make_event_timeout(timeout_ms);
    event_wait_result wait_result = event_wait(state.done, [&udp, &state] {
        if (udp->sync_waiter == &state)
            udp->sync_waiter = NULL;
        state.done = true;
    }, timeout);
    udp->sync_waiter = NULL;
    if (wait_result == EVENT_WAIT_TIMEOUT) {
        report_timeout("udp_recvfrom", timeout_ms);
        return NULL;
    }
    if (wait_result != EVENT_WAIT_OK)
        return NULL;
    return udp_datagram_value(state.datagram);
}

value_t *net_udp_recvfrom_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 3) {
        yyerror("std.net.udp_recvfrom_async expects 2 or 3 arguments");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp = get_udp_socket(args[0]);
    if (!udp)
        return NULL;
    if (args[1]->type != T_int ||
        ((struct int_value_t *)args[1])->value < 0) {
        yyerror("udp_recvfrom_async size must be a non-negative integer");
        return NULL;
    }
    size_t requested = (size_t)((struct int_value_t *)args[1])->value;
    long long timeout_ms = 0;
    if (!get_optional_timeout(args, 2, timeout_ms))
        return NULL;
    if (requested == 0)
        return udp_completed_task(newbytesval(std::string()));
    if (!udp->pending.empty()) {
        udp_datagram datagram = std::move(udp->pending.front());
        udp->pending.pop_front();
        value_t *result = udp_datagram_value(datagram);
        return result ? udp_completed_task(result) : udp_failed_task(
            "udp_recvfrom_async: unsupported address family");
    }
    if (udp->async_waiter) {
        yyerror("udp_recvfrom_async: a receive is already pending on this socket");
        return NULL;
    }
    udp->recv_requested = requested;
    if (!udp_start_receiving(udp.get(), requested, "udp_recvfrom_async"))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    udp_recv_async_op *op = new udp_recv_async_op;
    task_ptr task;
    std::string timeout_error =
        async_timeout_error("udp_recvfrom_async", timeout_ms);
    if (!prepare_async(op, task, timeout_ms, timeout_error)) {
        delete op;
        yyerror("udp_recvfrom_async: cannot initialize event loop");
        return NULL;
    }
    op->udp = udp;
    op->callback_after_cancel = false;
    op->cancel_operation = [op] {
        if (op->udp && op->udp->async_waiter == op)
            op->udp->async_waiter = NULL;
    };
    udp->async_waiter = op;
    return new_task_value(std::move(task));
}

struct udp_send_state {
    bool done = false;
    int status = 0;
    ssize_t sent = 0;
    uv_udp_send_t request = {};
};

void on_udp_send(uv_udp_send_t *request, int status) {
    udp_send_state *state = (udp_send_state *)request->data;
    state->status = status;
    state->sent = status >= 0 ? status : 0;
    state->done = true;
}

bool udp_resolve_peer(const char *host, int port, int family,
                      long long timeout_ms, struct sockaddr_storage &storage,
                      int &length, int &status, bool &timed_out) {
    struct addrinfo hints = {};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    std::string service = service_string(port);

    event_timeout timeout = make_event_timeout(timeout_ms);
    resolve_state resolved;
    if (getaddrinfo_async(host, service.c_str(), &hints, timeout, resolved)) {
        for (struct addrinfo *address = resolved.addresses; address;
             address = address->ai_next) {
            if ((size_t)address->ai_addrlen <= sizeof storage) {
                std::memcpy(&storage, address->ai_addr, address->ai_addrlen);
                length = (int)address->ai_addrlen;
                uv_freeaddrinfo(resolved.addresses);
                return true;
            }
        }
        status = UV_EINVAL;
        uv_freeaddrinfo(resolved.addresses);
        return false;
    }
    timed_out = resolved.wait_result == EVENT_WAIT_TIMEOUT ||
                event_timeout_expired(timeout);
    status = resolved.status;
    if (resolved.addresses)
        uv_freeaddrinfo(resolved.addresses);
    return false;
}

bool get_udp_send_args(const std::vector<value_t *> &args,
                       std::shared_ptr<udp_socket_obj> &udp,
                       std::string &data, int &port, long long &timeout_ms,
                       int &family, const char *operation) {
    udp = get_udp_socket(args[0]);
    if (!udp)
        return false;
    if (args[1]->type == T_string) {
        data = ((struct string_value_t *)args[1])->value;
    } else if (args[1]->type == T_bytes) {
        data = ((struct bytes_value_t *)args[1])->value;
    } else {
        yyerror("%s data must be string or bytes", operation);
        return false;
    }
    if (args[2]->type != T_string) {
        yyerror("%s host must be a string", operation);
        return false;
    }
    if (!get_port(args[3], port))
        return false;
    if (!get_optional_timeout(args, 4, timeout_ms))
        return false;
    if (!get_optional_family(args, 5, family))
        return false;
    return true;
}

value_t *net_udp_sendto(const std::vector<value_t *> &args) {
    if (args.size() < 4 || args.size() > 6) {
        yyerror("std.net.udp_sendto expects 4 to 6 arguments");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp;
    std::string data;
    int port = 0;
    long long timeout_ms = 0;
    int family = AF_UNSPEC;
    if (!get_udp_send_args(args, udp, data, port, timeout_ms, family,
                           "udp_sendto"))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    struct sockaddr_storage storage = {};
    int length = 0;
    int status = 0;
    bool timed_out = false;
    const char *host = ((struct string_value_t *)args[2])->value;
    if (!udp_resolve_peer(host, port, family, timeout_ms, storage, length,
                          status, timed_out)) {
        if (runtime_interrupted())
            return NULL;
        if (timed_out) {
            report_timeout("udp_sendto", timeout_ms);
            return NULL;
        }
        yyerror("udp_sendto: %s", uv_strerror(status));
        return NULL;
    }

    udp_send_state state;
    state.request.data = &state;
    uv_buf_t buf = uv_buf_init(const_cast<char *>(data.data()),
                               (unsigned int)data.size());
    int rc = uv_udp_send(&state.request, udp->handle, &buf, 1,
                         (const struct sockaddr *)&storage, on_udp_send);
    if (rc < 0) {
        yyerror("udp_sendto: %s", uv_strerror(rc));
        return NULL;
    }

    event_timeout timeout = make_event_timeout(timeout_ms);
    event_wait_result wait_result = event_wait(state.done, [&state] {
        uv_cancel((uv_req_t *)&state.request);
    }, timeout);
    if (wait_result == EVENT_WAIT_TIMEOUT) {
        report_timeout("udp_sendto", timeout_ms);
        return NULL;
    }
    if (wait_result != EVENT_WAIT_OK)
        return NULL;
    if (state.status < 0) {
        yyerror("udp_sendto: %s", uv_strerror(state.status));
        return NULL;
    }
    return newintval((long long)state.sent);
}

struct udp_send_async_op : async_state {
    std::shared_ptr<udp_socket_obj> udp;
    std::string data;
    struct addrinfo *addresses = NULL;
    struct addrinfo *current = NULL;
    uv_getaddrinfo_t resolve_request = {};
    uv_udp_send_t send_request = {};
    bool resolved = false;

    ~udp_send_async_op() override {
        if (addresses)
            uv_freeaddrinfo(addresses);
    }
};

void start_udp_send_async(udp_send_async_op *op);

void on_udp_send_async(uv_udp_send_t *request, int status) {
    udp_send_async_op *op = (udp_send_async_op *)request->data;
    if (op->finished) {
        delete op;
        return;
    }
    if (status < 0) {
        async_fail(op, std::string("udp_sendto_async: ") + uv_strerror(status));
        return;
    }
    async_complete(op, newintval((long long)status));
}

void start_udp_send_async(udp_send_async_op *op) {
    if (!op->current) {
        async_fail(op, "udp_sendto_async: no usable address");
        return;
    }
    op->send_request.data = op;
    uv_buf_t buf = uv_buf_init(const_cast<char *>(op->data.data()),
                               (unsigned int)op->data.size());
    int rc = uv_udp_send(&op->send_request, op->udp->handle, &buf, 1,
                         op->current->ai_addr, on_udp_send_async);
    if (rc < 0) {
        op->current = op->current->ai_next;
        start_udp_send_async(op);
    }
}

void on_udp_send_resolve(uv_getaddrinfo_t *request, int status,
                         struct addrinfo *addresses) {
    udp_send_async_op *op = (udp_send_async_op *)request->data;
    if (op->finished) {
        if (addresses)
            uv_freeaddrinfo(addresses);
        delete op;
        return;
    }
    if (status < 0) {
        if (addresses)
            uv_freeaddrinfo(addresses);
        async_fail(op, std::string("udp_sendto_async: ") + uv_strerror(status));
        return;
    }
    op->addresses = addresses;
    op->current = addresses;
    op->resolved = true;
    start_udp_send_async(op);
}

value_t *net_udp_sendto_async(const std::vector<value_t *> &args) {
    if (args.size() < 4 || args.size() > 6) {
        yyerror("std.net.udp_sendto_async expects 4 to 6 arguments");
        return NULL;
    }
    std::shared_ptr<udp_socket_obj> udp;
    std::string data;
    int port = 0;
    long long timeout_ms = 0;
    int family = AF_UNSPEC;
    if (!get_udp_send_args(args, udp, data, port, timeout_ms, family,
                           "udp_sendto_async"))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    struct addrinfo hints = {};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;

    udp_send_async_op *op = new udp_send_async_op;
    op->udp = udp;
    op->data = std::move(data);
    task_ptr task;
    std::string timeout_error =
        async_timeout_error("udp_sendto_async", timeout_ms);
    if (!prepare_async(op, task, timeout_ms, timeout_error)) {
        delete op;
        yyerror("udp_sendto_async: cannot initialize event loop");
        return NULL;
    }
    op->callback_after_cancel = true;
    op->cancel_operation = [op] {
        if (!op->resolved)
            uv_cancel((uv_req_t *)&op->resolve_request);
        else
            uv_cancel((uv_req_t *)&op->send_request);
    };
    op->resolve_request.data = op;

    const char *host = ((struct string_value_t *)args[2])->value;
    int rc = uv_getaddrinfo(event_loop_handle(), &op->resolve_request,
                            on_udp_send_resolve, host, service_string(port).c_str(),
                            &hints);
    if (rc < 0)
        async_fail(op, std::string("udp_sendto_async: ") + uv_strerror(rc));
    return new_task_value(std::move(task));
}

struct udp_bind_async_op : async_state {
    uv_getaddrinfo_t request = {};
    bool reuseaddr = false;
};

void on_udp_bind_resolve(uv_getaddrinfo_t *request, int status,
                         struct addrinfo *addresses) {
    udp_bind_async_op *op = (udp_bind_async_op *)request->data;
    if (op->finished) {
        if (addresses)
            uv_freeaddrinfo(addresses);
        delete op;
        return;
    }
    if (status < 0) {
        if (addresses)
            uv_freeaddrinfo(addresses);
        async_fail(op, std::string("udp_bind_async: ") + uv_strerror(status));
        return;
    }
    unsigned int flags = op->reuseaddr ? UV_UDP_REUSEADDR : 0;
    int last_status = 0;
    for (struct addrinfo *address = addresses; address;
         address = address->ai_next) {
        std::shared_ptr<udp_socket_obj> udp =
            new_udp_socket(address->ai_family);
        if (!udp) {
            last_status = UV_ENOMEM;
            continue;
        }
        int rc = uv_udp_bind(udp->handle, address->ai_addr, flags);
        if (rc == 0) {
            uv_freeaddrinfo(addresses);
            async_complete(op, new_udp_value(std::move(udp)));
            return;
        }
        last_status = rc;
        udp->close();
    }
    uv_freeaddrinfo(addresses);
    async_fail(op, std::string("udp_bind_async: ") +
                       uv_strerror(last_status ? last_status : UV_EINVAL));
}

value_t *net_udp_bind_async(const std::vector<value_t *> &args) {
    if (args.size() < 2 || args.size() > 5) {
        yyerror("std.net.udp_bind_async expects 2 to 5 arguments");
        return NULL;
    }
    if (args[0]->type != T_string) {
        yyerror("udp_bind_async host must be a string");
        return NULL;
    }
    int port = 0;
    if (!get_port(args[1], port))
        return NULL;
    long long timeout_ms = 0;
    if (!get_optional_timeout(args, 2, timeout_ms))
        return NULL;
    int family = AF_UNSPEC;
    if (!get_optional_family(args, 3, family))
        return NULL;
    bool reuseaddr = false;
    if (!get_udp_option(args, 4, "reuseaddr", reuseaddr))
        return NULL;
    if (runtime_interrupted())
        return NULL;

    struct addrinfo hints = {};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;

    udp_bind_async_op *op = new udp_bind_async_op;
    op->reuseaddr = reuseaddr;
    task_ptr task;
    std::string timeout_error =
        async_timeout_error("udp_bind_async", timeout_ms);
    if (!prepare_async(op, task, timeout_ms, timeout_error)) {
        delete op;
        yyerror("udp_bind_async: cannot initialize event loop");
        return NULL;
    }
    op->callback_after_cancel = true;
    op->cancel_operation = [op] {
        uv_cancel((uv_req_t *)&op->request);
    };
    op->request.data = op;

    std::string service = service_string(port);
    const char *host = ((struct string_value_t *)args[0])->value;
    int rc = uv_getaddrinfo(event_loop_handle(), &op->request,
                            on_udp_bind_resolve, host[0] ? host : NULL,
                            service.c_str(), &hints);
    if (rc < 0)
        async_fail(op, std::string("udp_bind_async: ") + uv_strerror(rc));
    return new_task_value(std::move(task));
}

} // namespace net_internal
} // namespace ski
