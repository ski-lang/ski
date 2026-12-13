#include "thread_channel_internal.h"

#include "dict.h"
#include "gc.h"
#include "gc_roots.h"
#include "symbol.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

std::mutex thread_cycle_registry_mutex;
std::vector<std::weak_ptr<message_state>> thread_message_registry;
std::vector<std::weak_ptr<channel_state>> thread_channel_registry;
std::vector<std::weak_ptr<endpoint_pair_state>> endpoint_pair_registry;
std::vector<std::weak_ptr<thread_endpoint_state>> endpoint_registry;

std::mutex thread_runtime_gate;
long long active_thread_runtimes = 0;
std::atomic<long long> thread_gc_collected{0};

template <typename T>
void prune_registry(std::vector<std::weak_ptr<T>> &registry) {
    if (registry.size() < 1024)
        return;
    size_t write = 0;
    for (size_t i = 0; i < registry.size(); ++i) {
        if (!registry[i].expired())
            registry[write++] = registry[i];
    }
    registry.resize(write);
}

void visit_thread_value_roots(void *, gc_mark_fn mark, void *mark_ctx,
                              gc_pin_fn pin, void *pin_ctx) {
    std::vector<std::shared_ptr<message_state>> messages;
    std::vector<std::shared_ptr<channel_state>> channels;
    {
        std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
        for (const std::weak_ptr<message_state> &weak :
             thread_message_registry) {
            if (std::shared_ptr<message_state> state = weak.lock())
                messages.push_back(std::move(state));
        }
        for (const std::weak_ptr<channel_state> &weak :
             thread_channel_registry) {
            if (std::shared_ptr<channel_state> state = weak.lock())
                channels.push_back(std::move(state));
        }
    }
    for (const std::shared_ptr<message_state> &state : messages) {
        gc_mark_pinned_value(pin, pin_ctx, mark, mark_ctx, state->payload);
        gc_mark_pinned_value(pin, pin_ctx, mark, mark_ctx, state->handles);
    }
    for (const std::shared_ptr<channel_state> &state : channels) {
        std::lock_guard<std::mutex> lock(state->mutex);
        for (value_t *value : state->queue)
            gc_mark_pinned_value(pin, pin_ctx, mark, mark_ctx, value);
    }
}

struct thread_gc_node {
    enum class kind { message, channel, pair, endpoint };
    kind type = kind::message;
    void *identity = nullptr;
    std::shared_ptr<void> keepalive;
    long long refs = 0;
    long long internal_in = 0;
    bool marked = false;
    std::vector<thread_gc_node *> out;
};

void collect_thread_cycles_impl() {
    std::vector<std::unique_ptr<thread_gc_node>> nodes;
    std::unordered_map<const void *, thread_gc_node *> by_identity;

    auto add_registry = [&nodes, &by_identity](auto &registry,
                                               thread_gc_node::kind type) {
        size_t write = 0;
        for (size_t i = 0; i < registry.size(); ++i) {
            auto locked = registry[i].lock();
            if (!locked)
                continue;
            registry[write++] = registry[i];
            auto node = std::make_unique<thread_gc_node>();
            node->type = type;
            node->identity = locked.get();
            node->refs = locked.use_count();
            node->keepalive = locked;
            by_identity[node->identity] = node.get();
            nodes.push_back(std::move(node));
        }
        registry.resize(write);
    };

    {
        std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
        add_registry(thread_message_registry, thread_gc_node::kind::message);
        add_registry(thread_channel_registry, thread_gc_node::kind::channel);
        add_registry(endpoint_pair_registry, thread_gc_node::kind::pair);
        add_registry(endpoint_registry, thread_gc_node::kind::endpoint);
    }
    if (nodes.empty())
        return;

    auto node_for = [&by_identity](const void *identity) -> thread_gc_node * {
        auto it = by_identity.find(identity);
        return it == by_identity.end() ? nullptr : it->second;
    };
    auto add_edge = [&node_for](thread_gc_node *from, const void *identity) {
        thread_gc_node *to = node_for(identity);
        if (!to)
            return;
        from->out.push_back(to);
        ++to->internal_in;
    };

    for (auto &node : nodes) {
        switch (node->type) {
            case thread_gc_node::kind::message: {
                auto *state = static_cast<message_state *>(node->identity);
                if (!state->handles || state->handles->type != T_dict)
                    break;
                for (const auto &entry :
                     ((dict_value_t *)state->handles)->payload->items) {
                    value_t *value = entry.second;
                    if (!value || value->type != T_userdata)
                        continue;
                    auto *userdata = (userdata_value_t *)value;
                    if (userdata->meta == thread_endpoint_native_type() && userdata->data)
                        add_edge(node.get(),
                                 static_cast<thread_endpoint_state *>(
                                     userdata->data.get()));
                }
                break;
            }
            case thread_gc_node::kind::channel: {
                auto *state = static_cast<channel_state *>(node->identity);
                std::lock_guard<std::mutex> lock(state->mutex);
                for (value_t *value : state->queue) {
                    if (!value || value->type != T_userdata)
                        continue;
                    auto *userdata = (userdata_value_t *)value;
                    if (userdata->meta == thread_message_native_type() && userdata->data)
                        add_edge(node.get(),
                                 static_cast<message_state *>(
                                     userdata->data.get()));
                }
                break;
            }
            case thread_gc_node::kind::pair: {
                auto *state =
                    static_cast<endpoint_pair_state *>(node->identity);
                if (state->parent_to_child)
                    add_edge(node.get(), state->parent_to_child.get());
                if (state->child_to_parent)
                    add_edge(node.get(), state->child_to_parent.get());
                break;
            }
            case thread_gc_node::kind::endpoint: {
                auto *state =
                    static_cast<thread_endpoint_state *>(node->identity);
                if (state->pair)
                    add_edge(node.get(), state->pair.get());
                break;
            }
        }
    }

    std::vector<thread_gc_node *> stack;
    for (auto &node : nodes) {
        if (node->refs - 1 - node->internal_in > 0)
            stack.push_back(node.get());
    }
    while (!stack.empty()) {
        thread_gc_node *node = stack.back();
        stack.pop_back();
        if (node->marked)
            continue;
        node->marked = true;
        for (thread_gc_node *child : node->out)
            stack.push_back(child);
    }

    for (auto &node : nodes) {
        if (node->marked)
            continue;
        ++thread_gc_collected;
        switch (node->type) {
            case thread_gc_node::kind::message: {
                auto *state = static_cast<message_state *>(node->identity);
                value_t *handles = state->handles;
                state->handles = nullptr;
                value_t *payload = state->payload;
                state->payload = nullptr;
                freeval(handles);
                freeval(payload);
                break;
            }
            case thread_gc_node::kind::channel: {
                auto *state = static_cast<channel_state *>(node->identity);
                std::deque<value_t *> queued;
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    queued.swap(state->queue);
                    state->closed = true;
                }
                for (value_t *value : queued)
                    freeval(value);
                break;
            }
            case thread_gc_node::kind::pair: {
                auto *state =
                    static_cast<endpoint_pair_state *>(node->identity);
                std::shared_ptr<channel_state> parent_to_child =
                    std::move(state->parent_to_child);
                std::shared_ptr<channel_state> child_to_parent =
                    std::move(state->child_to_parent);
                break;
            }
            case thread_gc_node::kind::endpoint: {
                auto *state =
                    static_cast<thread_endpoint_state *>(node->identity);
                std::shared_ptr<endpoint_pair_state> pair =
                    std::move(state->pair);
                break;
            }
        }
    }
}

bool thread_cycle_debug_enabled() {
    static const bool enabled = [] {
        const char *value = std::getenv("SKI_THREAD_GC_DEBUG");
        return value && *value &&
               std::strcmp(value, "0") != 0 &&
               std::strcmp(value, "false") != 0 &&
               std::strcmp(value, "off") != 0 &&
               std::strcmp(value, "no") != 0;
    }();
    return enabled;
}

void collect_thread_cycles_entry() {
    /*
     * Message handles are weak capabilities, so the normal runtime should not
     * have Message/Channel/Endpoint cycles.  Keep the graph collector as an
     * explicit debug check instead of paying for it in normal operation.
     */
    if (!thread_cycle_debug_enabled())
        return;
    std::unique_lock<std::mutex> lock(thread_runtime_gate);
    if (active_thread_runtimes != 0)
        return;
    collect_thread_cycles_impl();
}

} // namespace

message_state::~message_state() {
    freeval(payload);
    payload = nullptr;
    freeval(handles);
    handles = nullptr;
}

channel_state::~channel_state() {
    for (struct value_t *value : queue)
        freeval(value);
    queue.clear();
}

void thread_runtime_enter() {
    std::lock_guard<std::mutex> lock(thread_runtime_gate);
    ++active_thread_runtimes;
}

void thread_runtime_leave() {
    std::lock_guard<std::mutex> lock(thread_runtime_gate);
    --active_thread_runtimes;
}

void ensure_thread_cycle_collector() {
    static std::once_flag once;
    std::call_once(once, [] {
        gc_set_thread_cycle_collector(&collect_thread_cycles_entry);
    });
}

void ensure_thread_value_roots() {
    static const bool registered = [] {
        gc_add_global_root_visitor(&visit_thread_value_roots);
        return true;
    }();
    (void)registered;
}

void register_message_state(const std::shared_ptr<message_state> &state) {
    ensure_thread_cycle_collector();
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    thread_message_registry.push_back(state);
    prune_registry(thread_message_registry);
}

void register_channel_state(const std::shared_ptr<channel_state> &state) {
    ensure_thread_cycle_collector();
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    thread_channel_registry.push_back(state);
    prune_registry(thread_channel_registry);
}

void register_endpoint_pair_state(
    const std::shared_ptr<endpoint_pair_state> &state) {
    ensure_thread_cycle_collector();
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    endpoint_pair_registry.push_back(state);
    prune_registry(endpoint_pair_registry);
}

void register_endpoint_state(
    const std::shared_ptr<thread_endpoint_state> &state) {
    ensure_thread_cycle_collector();
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    endpoint_registry.push_back(state);
    prune_registry(endpoint_registry);
}

struct value_t *thread_debug_counts(
    const std::vector<struct value_t *> &args) {
    if (!args.empty()) {
        yyerror("std.thread.debug_counts expects no arguments");
        return nullptr;
    }
    auto count_live = [](auto &registry) {
        long long live = 0;
        size_t write = 0;
        for (size_t i = 0; i < registry.size(); ++i) {
            if (registry[i].lock()) {
                ++live;
                registry[write++] = registry[i];
            }
        }
        registry.resize(write);
        return live;
    };
    long long messages = 0;
    long long channels = 0;
    long long pairs = 0;
    long long endpoints = 0;
    {
        std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
        messages = count_live(thread_message_registry);
        channels = count_live(thread_channel_registry);
        pairs = count_live(endpoint_pair_registry);
        endpoints = count_live(endpoint_registry);
    }
    struct value_t *result = (struct value_t *)newdictval();
    dict_append_item((struct dict_value_t *)result, newstrval("messages"),
                     newintval(messages));
    dict_append_item((struct dict_value_t *)result, newstrval("channels"),
                     newintval(channels));
    dict_append_item((struct dict_value_t *)result, newstrval("pairs"),
                     newintval(pairs));
    dict_append_item((struct dict_value_t *)result, newstrval("endpoints"),
                     newintval(endpoints));
    dict_append_item((struct dict_value_t *)result, newstrval("collected"),
                     newintval(thread_gc_collected.load()));
    return result;
}

struct value_t *thread_collect(
    const std::vector<struct value_t *> &args) {
    if (!args.empty()) {
        yyerror("std.thread.collect expects no arguments");
        return nullptr;
    }
    collect_thread_cycles();
    return newnull();
}
