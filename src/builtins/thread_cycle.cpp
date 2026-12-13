#include "thread_channel_internal.h"

#include "dict.h"
#include "gc.h"
#include "gc_roots.h"
#include "symbol.h"

#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace {

std::mutex thread_cycle_registry_mutex;
std::vector<std::weak_ptr<message_state>> thread_message_registry;
std::vector<std::weak_ptr<channel_state>> thread_channel_registry;
std::vector<std::weak_ptr<endpoint_pair_state>> endpoint_pair_registry;
std::vector<std::weak_ptr<thread_endpoint_state>> endpoint_registry;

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

void ensure_thread_value_roots() {
    static const bool registered = [] {
        gc_add_global_root_visitor(&visit_thread_value_roots);
        return true;
    }();
    (void)registered;
}

void register_message_state(const std::shared_ptr<message_state> &state) {
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    thread_message_registry.push_back(state);
    prune_registry(thread_message_registry);
}

void register_channel_state(const std::shared_ptr<channel_state> &state) {
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    thread_channel_registry.push_back(state);
    prune_registry(thread_channel_registry);
}

void register_endpoint_pair_state(
    const std::shared_ptr<endpoint_pair_state> &state) {
    ensure_thread_value_roots();
    std::lock_guard<std::mutex> lock(thread_cycle_registry_mutex);
    endpoint_pair_registry.push_back(state);
    prune_registry(endpoint_pair_registry);
}

void register_endpoint_state(
    const std::shared_ptr<thread_endpoint_state> &state) {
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
    /* Kept for compatibility; the graph collector has been removed. */
    dict_append_item((struct dict_value_t *)result, newstrval("collected"),
                     newintval(0));
    return result;
}

struct value_t *thread_collect(
    const std::vector<struct value_t *> &args) {
    if (!args.empty()) {
        yyerror("std.thread.collect expects no arguments");
        return nullptr;
    }
    /* Compatibility no-op: Message handles are weak capabilities now. */
    return newnull();
}
