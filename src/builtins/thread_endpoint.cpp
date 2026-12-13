#include "thread_channel.h"
#include "thread_channel_internal.h"

#include "dict.h"
#include "symbol.h"
#include "valuetype.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ski {
namespace thread_internal {

extern const struct native_type kEndpointType;

namespace {

struct endpoint_handle_state {
    uint64_t id = 0;
};

std::mutex endpoint_registry_mutex;
std::unordered_map<uint64_t, std::weak_ptr<thread_endpoint_state>>
    endpoint_registry;
std::atomic<uint64_t> next_endpoint_id{1};
constexpr std::size_t kEndpointRegistryPruneThreshold = 4096;

uint64_t register_endpoint_id(
    const std::shared_ptr<thread_endpoint_state> &state) {
    const uint64_t id = next_endpoint_id.fetch_add(1);
    std::lock_guard<std::mutex> lock(endpoint_registry_mutex);
    if (endpoint_registry.size() >= kEndpointRegistryPruneThreshold) {
        for (auto it = endpoint_registry.begin();
             it != endpoint_registry.end();) {
            if (it->second.expired())
                it = endpoint_registry.erase(it);
            else
                ++it;
        }
    }
    endpoint_registry[id] = state;
    return id;
}

std::shared_ptr<thread_endpoint_state> resolve_endpoint_id(uint64_t id) {
    if (id == 0)
        return nullptr;
    std::lock_guard<std::mutex> lock(endpoint_registry_mutex);
    auto it = endpoint_registry.find(id);
    if (it == endpoint_registry.end())
        return nullptr;
    return it->second.lock();
}

} // namespace

std::shared_ptr<endpoint_pair_state> make_endpoint_pair(long long capacity) {
    std::shared_ptr<endpoint_pair_state> state =
        std::make_shared<endpoint_pair_state>();
    state->parent_to_child = make_channel_state(capacity);
    state->child_to_parent = make_channel_state(capacity);
    register_endpoint_pair_state(state);
    return state;
}

std::shared_ptr<thread_endpoint_state> make_endpoint_state() {
    std::shared_ptr<thread_endpoint_state> state =
        std::make_shared<thread_endpoint_state>();
    state->id = register_endpoint_id(state);
    return state;
}

std::string endpoint_describe(const void *) {
    return "<thread_endpoint>";
}

struct value_t *new_endpoint_value(
    std::shared_ptr<thread_endpoint_state> state) {
    return newuserdataval(&kEndpointType, std::move(state));
}

struct value_t *endpoint_get_field(void *data, const char *name) {
    thread_endpoint_state *raw = static_cast<thread_endpoint_state *>(data);
    if (!raw || !name) {
        yyerror("std.thread.Endpoint has no such field");
        return nullptr;
    }
    std::shared_ptr<thread_endpoint_state> endpoint = raw->shared_from_this();

    if (std::strcmp(name, "send") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("Endpoint.send expects 1 argument");
                    return (struct value_t *)nullptr;
                }
                return channel_send_value(endpoint->out(), args[0], true, 0);
            },
            endpoint);
    }
    if (std::strcmp(name, "try_send") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("Endpoint.try_send expects 1 argument");
                    return (struct value_t *)nullptr;
                }
                return channel_send_value(endpoint->out(), args[0], false);
            },
            endpoint);
    }
    if (std::strcmp(name, "recv") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("Endpoint.recv expects 0 or 1 argument");
                    return (struct value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((struct int_value_t *)args[0])->value < 0) {
                        yyerror("Endpoint.recv timeout must be a "
                                "non-negative integer");
                        return (struct value_t *)nullptr;
                    }
                    timeout_ms = ((struct int_value_t *)args[0])->value;
                }
                return channel_recv_value(endpoint->in(), timeout_ms);
            },
            endpoint);
    }
    if (std::strcmp(name, "try_recv") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Endpoint.try_recv expects no arguments");
                    return (struct value_t *)nullptr;
                }
                return channel_try_recv_value(endpoint->in());
            },
            endpoint);
    }
    if (std::strcmp(name, "close_send") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Endpoint.close_send expects no arguments");
                    return (struct value_t *)nullptr;
                }
                channel_close_state(endpoint->out());
                return newnull();
            },
            endpoint);
    }
    if (std::strcmp(name, "close_recv") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Endpoint.close_recv expects no arguments");
                    return (struct value_t *)nullptr;
                }
                channel_close_state(endpoint->in());
                return newnull();
            },
            endpoint);
    }
    if (std::strcmp(name, "close") == 0) {
        return newnativeval(
            [endpoint](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Endpoint.close expects no arguments");
                    return (struct value_t *)nullptr;
                }
                channel_close_state(endpoint->out());
                channel_close_state(endpoint->in());
                return newnull();
            },
            endpoint);
    }
    if (std::strcmp(name, "child") == 0 ||
        std::strcmp(name, "peer") == 0) {
        std::shared_ptr<thread_endpoint_state> peer = make_endpoint_state();
        peer->pair = endpoint->pair;
        peer->parent = !endpoint->parent;
        return new_endpoint_value(std::move(peer));
    }
    if (std::strcmp(name, "closed") == 0 ||
        std::strcmp(name, "send_closed") == 0 ||
        std::strcmp(name, "recv_closed") == 0) {
        bool out_closed = false;
        bool in_closed = false;
        {
            std::lock_guard<std::mutex> lock(endpoint->out()->mutex);
            out_closed = endpoint->out()->closed;
        }
        {
            std::lock_guard<std::mutex> lock(endpoint->in()->mutex);
            in_closed = endpoint->in()->closed;
        }
        if (std::strcmp(name, "send_closed") == 0)
            return newboolval(out_closed);
        if (std::strcmp(name, "recv_closed") == 0)
            return newboolval(in_closed);
        return newboolval(out_closed || in_closed);
    }
    /* Send-side statistics follow the out lane; receive-side statistics
     * follow the in lane. */
    if (std::strcmp(name, "capacity") == 0)
        return newintval(endpoint->out()->capacity);
    if (std::strcmp(name, "length") == 0) {
        std::lock_guard<std::mutex> lock(endpoint->out()->mutex);
        return newintval((long long)endpoint->out()->queue.size());
    }
    if (std::strcmp(name, "waiters") == 0 ||
        std::strcmp(name, "send_waiters") == 0 ||
        std::strcmp(name, "recv_waiters") == 0) {
        long long count = 0;
        if (std::strcmp(name, "recv_waiters") != 0) {
            std::lock_guard<std::mutex> lock(endpoint->out()->mutex);
            count += (long long)(endpoint->out()->send_waiters.size() +
                                 endpoint->out()->send_fiber_wakes.size());
        }
        if (std::strcmp(name, "send_waiters") != 0) {
            std::lock_guard<std::mutex> lock(endpoint->in()->mutex);
            count += (long long)(endpoint->in()->recv_waiters.size() +
                                 endpoint->in()->recv_fiber_wakes.size());
        }
        return newintval(count);
    }
    if (std::strcmp(name, "total_sends") == 0 ||
        std::strcmp(name, "send_timeouts") == 0) {
        std::lock_guard<std::mutex> lock(endpoint->out()->mutex);
        return newintval(std::strcmp(name, "total_sends") == 0
                             ? endpoint->out()->total_sends
                             : endpoint->out()->send_timeouts);
    }
    if (std::strcmp(name, "total_recvs") == 0 ||
        std::strcmp(name, "recv_timeouts") == 0) {
        std::lock_guard<std::mutex> lock(endpoint->in()->mutex);
        return newintval(std::strcmp(name, "total_recvs") == 0
                             ? endpoint->in()->total_recvs
                             : endpoint->in()->recv_timeouts);
    }
    if (std::strcmp(name, "stats") == 0) {
        bool out_closed = false;
        bool in_closed = false;
        long long out_length = 0;
        long long out_sends = 0;
        long long out_timeouts = 0;
        long long out_waiters = 0;
        long long in_recvs = 0;
        long long in_timeouts = 0;
        long long in_waiters = 0;
        {
            std::lock_guard<std::mutex> lock(endpoint->out()->mutex);
            out_closed = endpoint->out()->closed;
            out_length = (long long)endpoint->out()->queue.size();
            out_sends = endpoint->out()->total_sends;
            out_timeouts = endpoint->out()->send_timeouts;
            out_waiters = (long long)(endpoint->out()->send_waiters.size() +
                                      endpoint->out()->send_fiber_wakes.size());
        }
        {
            std::lock_guard<std::mutex> lock(endpoint->in()->mutex);
            in_closed = endpoint->in()->closed;
            in_recvs = endpoint->in()->total_recvs;
            in_timeouts = endpoint->in()->recv_timeouts;
            in_waiters = (long long)(endpoint->in()->recv_waiters.size() +
                                     endpoint->in()->recv_fiber_wakes.size());
        }
        struct value_t *result = (struct value_t *)newdictval();
        struct dict_value_t *dict = (struct dict_value_t *)result;
        dict_append_item(dict, newstrval("capacity"),
                         newintval(endpoint->out()->capacity));
        dict_append_item(dict, newstrval("length"), newintval(out_length));
        dict_append_item(dict, newstrval("closed"),
                         newboolval(out_closed || in_closed));
        dict_append_item(dict, newstrval("send_closed"),
                         newboolval(out_closed));
        dict_append_item(dict, newstrval("recv_closed"),
                         newboolval(in_closed));
        dict_append_item(dict, newstrval("waiters"),
                         newintval(out_waiters + in_waiters));
        dict_append_item(dict, newstrval("send_waiters"),
                         newintval(out_waiters));
        dict_append_item(dict, newstrval("recv_waiters"),
                         newintval(in_waiters));
        dict_append_item(dict, newstrval("total_sends"), newintval(out_sends));
        dict_append_item(dict, newstrval("total_recvs"), newintval(in_recvs));
        dict_append_item(dict, newstrval("send_timeouts"),
                         newintval(out_timeouts));
        dict_append_item(dict, newstrval("recv_timeouts"),
                         newintval(in_timeouts));
        return result;
    }

    yyerror("std.thread.Endpoint has no field %s", name);
    return nullptr;
}

std::string endpoint_handle_describe(const void *) {
    return "<thread_endpoint_handle>";
}

struct value_t *endpoint_handle_get_field(void *data, const char *name) {
    struct endpoint_handle_state *handle =
        static_cast<struct endpoint_handle_state *>(data);
    std::shared_ptr<thread_endpoint_state> endpoint =
        resolve_endpoint_id(handle ? handle->id : 0);
    if (!endpoint) {
        yyerror("thread.handle_stale: endpoint is no longer available");
        return nullptr;
    }
    return endpoint_get_field(endpoint.get(), name);
}

const struct native_type kEndpointHandleType = {
    "thread_endpoint_handle",
    endpoint_handle_describe,
    nullptr,
    endpoint_handle_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    &kEndpointCapability,
    nullptr,
};

const struct native_type kEndpointType = {
    "thread_endpoint",
    endpoint_describe,
    nullptr,
    endpoint_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    &kEndpointCapability,
    nullptr,
};

bool make_endpoint_link(long long capacity, endpoint_link &link) {
    if (capacity < -1) {
        yyerror("std.thread.Channel capacity must be >= 0 or -1");
        return false;
    }
    std::shared_ptr<endpoint_pair_state> pair = make_endpoint_pair(capacity);
    link.parent = make_endpoint_state();
    link.parent->pair = pair;
    link.parent->parent = true;
    link.child = make_endpoint_state();
    link.child->pair = pair;
    link.child->parent = false;
    return true;
}

struct value_t *endpoint_pair_value(long long capacity) {
    endpoint_link link;
    if (!make_endpoint_link(capacity, link))
        return nullptr;
    struct value_t *result = (struct value_t *)newtupleval();
    struct list_value_t *tuple = (struct list_value_t *)result;
    tuple->payload->items.push_back(new_endpoint_value(std::move(link.parent)));
    tuple->payload->items.push_back(new_endpoint_value(std::move(link.child)));
    return result;
}

struct value_t *new_endpoint_handle_value(uint64_t id) {
    auto handle = std::make_shared<endpoint_handle_state>();
    handle->id = id;
    return newuserdataval(&kEndpointHandleType, std::move(handle));
}

bool is_endpoint_handle_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const struct userdata_value_t *userdata =
        (const struct userdata_value_t *)value;
    return userdata->meta == &kEndpointHandleType;
}

bool endpoint_handle_id(struct value_t *value, uint64_t &id) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta == &kEndpointType && userdata->data) {
        auto endpoint =
            std::static_pointer_cast<thread_endpoint_state>(userdata->data);
        if (!endpoint || endpoint->id == 0)
            return false;
        id = endpoint->id;
        return true;
    }
    if (userdata->meta == &kEndpointHandleType && userdata->data) {
        auto handle =
            std::static_pointer_cast<endpoint_handle_state>(userdata->data);
        if (!handle || handle->id == 0)
            return false;
        id = handle->id;
        return true;
    }
    return false;
}

const struct native_type *thread_endpoint_handle_native_type() {
    return &kEndpointHandleType;
}

bool get_endpoint_state(struct value_t *value,
                        std::shared_ptr<thread_endpoint_state> &state) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta == &kEndpointType && userdata->data) {
        state =
            std::static_pointer_cast<thread_endpoint_state>(userdata->data);
        return state != nullptr;
    }
    if (userdata->meta == &kEndpointHandleType && userdata->data) {
        auto handle =
            std::static_pointer_cast<endpoint_handle_state>(userdata->data);
        if (!handle)
            return false;
        state = resolve_endpoint_id(handle->id);
        return state != nullptr;
    }
    return false;
}

struct value_t *thread_channel(long long capacity) {
    return endpoint_pair_value(capacity);
}
} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

const struct native_type *thread_endpoint_native_type() {
    return &kEndpointType;
}
