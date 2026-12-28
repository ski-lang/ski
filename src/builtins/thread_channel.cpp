#include "thread_channel.h"
#include "thread_channel_internal.h"

#include "builtin_ids.h"
#include "builtins.h"
#include "cycle.h"
#include "dict.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc_roots.h"
#include "gc.h"
#include "native_async.h"
#include "native_provider.h"
#include "os_info_builtin.h"
#include "package.h"
#include "parser_lock.h"
#include "thread_locked.h"
#include "path.h"
#include "platform.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "std_namespace.h"
#include "structtype.h"
#include "symbol.h"
#include "task.h"
#include "vm.h"
#ifdef SKI_ENABLE_FFI
#include "ffi_module.h"
#endif

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <algorithm>
#include <atomic>
#include "control_runtime.h"

namespace ski {
namespace thread_internal {

std::shared_ptr<channel_state> make_channel_state(long long capacity) {
    std::shared_ptr<channel_state> state =
        std::make_shared<channel_state>(capacity);
    register_channel_state(state);
    return state;
}

void wake_fiber_handles(const std::vector<void *> &handles) {
    for (void *handle : handles)
        event_loop_wake(handle);
}

/* Wake one event loop per notification, rotating over unique handles so
 * multiple waiting loops do not all wake for a single queued item. */
void wake_one_fiber_handle(std::vector<void *> &handles, std::size_t &cursor) {
    if (handles.empty()) {
        cursor = 0;
        return;
    }
    const std::size_t count = handles.size();
    for (std::size_t step = 0; step < count; ++step) {
        const std::size_t index = (cursor + step) % count;
        void *handle = handles[index];
        if (!handle)
            continue;
        bool duplicate = false;
        for (std::size_t earlier = 0; earlier < index; ++earlier) {
            if (handles[earlier] == handle) {
                duplicate = true;
                break;
            }
        }
        if (duplicate)
            continue;
        cursor = (index + 1) % count;
        event_loop_wake(handle);
        return;
    }
    cursor = 0;
}

bool notify_one_waiter(std::vector<channel_waiter *> &waiters) {
    for (channel_waiter *waiter : waiters) {
        bool expected = false;
        if (waiter->ready.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel,
                std::memory_order_relaxed)) {
            waiter->cv.notify_one();
            return true;
        }
    }
    return false;
}

void add_fiber_handle(std::vector<void *> &handles, void *handle) {
    if (handle)
        handles.push_back(handle);
}

void remove_fiber_handle(std::vector<void *> &handles, void *handle) {
    if (!handle)
        return;
    auto it = std::find(handles.begin(), handles.end(), handle);
    if (it != handles.end())
        handles.erase(it);
}

void notify_recv_waiters(channel_state &state) {
    for (channel_waiter *waiter : state.recv_waiters) {
        waiter->ready.store(true, std::memory_order_release);
        waiter->cv.notify_all();
    }
    wake_fiber_handles(state.recv_fiber_wakes);
}

void notify_recv_waiter(channel_state &state) {
    /* Wake one not-yet-signaled waiter per queued item.  Each waiter has its
     * own condition variable, so this avoids a thundering herd while still
     * distinguishing successive sends before a woken waiter has consumed. */
    if (notify_one_waiter(state.recv_waiters))
        return;
    wake_one_fiber_handle(state.recv_fiber_wakes,
                          state.recv_fiber_wake_cursor);
}

void notify_send_waiters(channel_state &state) {
    for (channel_waiter *waiter : state.send_waiters) {
        waiter->ready.store(true, std::memory_order_release);
        waiter->cv.notify_all();
    }
    wake_fiber_handles(state.send_fiber_wakes);
}

void notify_send_waiter(channel_state &state) {
    /* Same one-slot/one-waiter rule as notify_recv_waiter: successive pops
     * signal distinct senders instead of waking the entire wait set. */
    if (notify_one_waiter(state.send_waiters))
        return;
    wake_one_fiber_handle(state.send_fiber_wakes,
                          state.send_fiber_wake_cursor);
}

bool channel_can_enqueue_locked(const channel_state &state) {
    if (state.capacity < 0)
        return true;
    if (state.capacity == 0)
        return state.queue.empty() && (!state.recv_waiters.empty() ||
                                       !state.recv_fiber_wakes.empty());
    return state.queue.size() < (size_t)state.capacity;
}

bool channel_has_receiver_locked(const channel_state &state) {
    return !state.recv_waiters.empty() || !state.recv_fiber_wakes.empty();
}

bool channel_can_enqueue_nonblocking_locked(const channel_state &state) {
    if (state.capacity < 0)
        return true;
    if (state.capacity == 0)
        return state.queue.empty() && channel_has_receiver_locked(state);
    return state.queue.size() < (size_t)state.capacity;
}

void remove_waiter(std::vector<channel_waiter *> &waiters,
                   channel_waiter *waiter) {
    std::erase(waiters, waiter);
}

void channel_fiber_sleep(long long ms) {
    if (ms <= 0)
        ms = 1;
    struct value_t *value = newintval(ms);
    struct value_t *sleep_value =
        call_task_builtin(B_task_sleep, {value});
    freeval(value);
    if (!sleep_value)
        return;
    task_ptr task;
    if (get_task_value(sleep_value, task)) {
        struct value_t *result = fiber_await_task(task);
        freeval(result);
    }
    freeval(sleep_value);
}

extern const struct native_type kMessageType;
extern const struct native_type kEndpointType;

void channel_close_state(const std::shared_ptr<channel_state> &state);

bool get_endpoint_state(struct value_t *value,
                        std::shared_ptr<thread_endpoint_state> &state);

struct value_t *channel_send_value(
    const std::shared_ptr<channel_state> &state, struct value_t *message,
    bool blocking, long long timeout_ms) {
    std::shared_ptr<message_state> message_data;
    if (!get_message_state(message, message_data)) {
        yyerror("std.thread.Channel.send expects a Message");
        return nullptr;
    }

    if (blocking && fiber_in_fiber()) {
        const auto start = std::chrono::steady_clock::now();
        void *wake_handle = event_loop_wake_handle();
        auto ready = [state] {
            std::lock_guard<std::mutex> lock(state->mutex);
            return state->closed || channel_can_enqueue_locked(*state);
        };
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (state->closed) {
                    yyerror("thread.closed: channel is closed");
                    return nullptr;
                }
                if (channel_can_enqueue_locked(*state)) {
                    state->queue.push_back(dupval(message));
                    ++state->total_sends;
                    notify_recv_waiter(*state);
                    state->cv.notify_all();
                    return newnull();
                }
                add_fiber_handle(state->send_fiber_wakes, wake_handle);
            }
            if (runtime_interrupted()) {
                std::lock_guard<std::mutex> lock(state->mutex);
                remove_fiber_handle(state->send_fiber_wakes, wake_handle);
                return nullptr;
            }
            long long remaining = 0;
            if (timeout_ms > 0) {
                const long long elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
                remaining = timeout_ms - elapsed;
                if (remaining <= 0) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    remove_fiber_handle(state->send_fiber_wakes, wake_handle);
                    ++state->send_timeouts;
                    yyerror("thread.timeout: channel send timed out");
                    return nullptr;
                }
            }
            bool alive = true;
            if (wake_handle) {
                alive = fiber_wait_for(ready, remaining);
            } else {
                channel_fiber_sleep(1);
            }
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                remove_fiber_handle(state->send_fiber_wakes, wake_handle);
            }
            if (!alive)
                return nullptr;
        }
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    channel_waiter waiter;
    if (blocking) {
        /* NOTE: this blocks the current OS thread.  The fiber-aware
         * transport will replace this with a task wait. */
        state->send_waiters.push_back(&waiter);
        auto ready = [&state, &waiter] {
            if (state->closed || channel_can_enqueue_locked(*state))
                return true;
            /* A signaled waiter that lost the race for a slot must become
             * eligible for the next precise notification again. */
            waiter.ready.store(false, std::memory_order_release);
            return false;
        };
        bool signaled = true;
        {
            parser_lock_suspend parse_suspend;
            if (timeout_ms > 0) {
                signaled = waiter.cv.wait_for(
                    lock, std::chrono::milliseconds(timeout_ms), ready);
            } else {
                waiter.cv.wait(lock, ready);
            }
        }
        remove_waiter(state->send_waiters, &waiter);
        if (!signaled && !ready()) {
            ++state->send_timeouts;
            yyerror("thread.timeout: channel send timed out");
            return nullptr;
        }
    } else if (state->closed ||
               !channel_can_enqueue_nonblocking_locked(*state)) {
        return newboolval(false);
    }

    if (state->closed) {
        yyerror("thread.closed: channel is closed");
        return nullptr;
    }
    state->queue.push_back(dupval(message));
    ++state->total_sends;
    notify_recv_waiter(*state);
    state->cv.notify_all();
    return blocking ? newnull() : newboolval(true);
}

struct value_t *channel_recv_value_status(
    const std::shared_ptr<channel_state> &state, long long timeout_ms,
    channel_recv_result &result) {
    result = channel_recv_result::closed;
    if (fiber_in_fiber()) {
        const auto start = std::chrono::steady_clock::now();
        void *wake_handle = event_loop_wake_handle();
        auto ready = [state] {
            std::lock_guard<std::mutex> lock(state->mutex);
            return state->closed || !state->queue.empty();
        };
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->queue.empty()) {
                    result = channel_recv_result::message;
                    struct value_t *message = state->queue.front();
                    state->queue.pop_front();
                    ++state->total_recvs;
                    notify_send_waiter(*state);
                    return message;
                }
                if (state->closed)
                    return newnull();
                add_fiber_handle(state->recv_fiber_wakes, wake_handle);
                if (state->capacity == 0)
                    notify_send_waiter(*state);
            }
            if (runtime_interrupted()) {
                std::lock_guard<std::mutex> lock(state->mutex);
                remove_fiber_handle(state->recv_fiber_wakes, wake_handle);
                return nullptr;
            }
            long long remaining = 0;
            if (timeout_ms > 0) {
                const long long elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
                remaining = timeout_ms - elapsed;
                if (remaining <= 0) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    remove_fiber_handle(state->recv_fiber_wakes, wake_handle);
                    ++state->recv_timeouts;
                    result = channel_recv_result::timeout;
                    return nullptr;
                }
            }
            bool alive = true;
            if (wake_handle) {
                alive = fiber_wait_for(ready, remaining);
            } else {
                channel_fiber_sleep(1);
            }
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                remove_fiber_handle(state->recv_fiber_wakes, wake_handle);
            }
            if (!alive)
                return nullptr;
        }
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    if (state->queue.empty() && !state->closed) {
        channel_waiter waiter;
        state->recv_waiters.push_back(&waiter);
        if (state->capacity == 0)
            notify_send_waiter(*state);
        auto ready = [&state, &waiter] {
            if (state->closed || !state->queue.empty())
                return true;
            waiter.ready.store(false, std::memory_order_release);
            return false;
        };
        bool signaled = true;
        {
            parser_lock_suspend parse_suspend;
            if (timeout_ms > 0) {
                signaled = waiter.cv.wait_for(
                    lock, std::chrono::milliseconds(timeout_ms), ready);
            } else {
                waiter.cv.wait(lock, ready);
            }
        }
        remove_waiter(state->recv_waiters, &waiter);
        if (!signaled && state->queue.empty()) {
            ++state->recv_timeouts;
            result = channel_recv_result::timeout;
            return nullptr;
        }
    }
    if (state->queue.empty())
        return newnull();
    result = channel_recv_result::message;
    struct value_t *message = state->queue.front();
    state->queue.pop_front();
    ++state->total_recvs;
    notify_send_waiter(*state);
    return message;
}

struct value_t *channel_recv_value(
    const std::shared_ptr<channel_state> &state, long long timeout_ms) {
    channel_recv_result result = channel_recv_result::closed;
    struct value_t *message =
        channel_recv_value_status(state, timeout_ms, result);
    if (result == channel_recv_result::timeout) {
        yyerror("std.thread.Channel.recv timed out");
        return nullptr;
    }
    return message;
}

struct value_t *channel_try_recv_value(
    const std::shared_ptr<channel_state> &state) {
    std::unique_lock<std::mutex> lock(state->mutex);
    struct value_t *result = (struct value_t *)newdictval();
    struct dict_value_t *dict = (struct dict_value_t *)result;
    if (!state->queue.empty()) {
        struct value_t *message = state->queue.front();
        state->queue.pop_front();
        ++state->total_recvs;
        notify_send_waiter(*state);
        dict_append_item(dict, newstrval("ok"), newboolval(true));
        dict_append_item(dict, newstrval("closed"),
                         newboolval(state->closed));
        dict_append_item(dict, newstrval("value"), message);
        return result;
    }
    dict_append_item(dict, newstrval("ok"), newboolval(false));
    dict_append_item(dict, newstrval("closed"),
                     newboolval(state->closed));
    return result;
}

bool collect_endpoints(
    struct value_t *value,
    std::vector<std::shared_ptr<thread_endpoint_state>> &endpoints,
    std::string &error) {
    if (!value || value->type != T_list) {
        error = "expected a list of thread endpoints";
        return false;
    }
    struct list_value_t *list = (struct list_value_t *)value;
    for (struct value_t *item : list->payload->items) {
        std::shared_ptr<thread_endpoint_state> endpoint;
        if (!get_endpoint_state(item, endpoint)) {
            error = "expected a list of thread endpoints";
            return false;
        }
        endpoints.push_back(std::move(endpoint));
    }
    if (endpoints.empty()) {
        error = "endpoint list must not be empty";
        return false;
    }
    return true;
}

std::vector<std::shared_ptr<channel_state>> endpoint_in_lanes(
    const std::vector<std::shared_ptr<thread_endpoint_state>> &endpoints) {
    std::vector<std::shared_ptr<channel_state>> lanes;
    lanes.reserve(endpoints.size());
    for (const auto &endpoint : endpoints)
        lanes.push_back(endpoint->in());
    return lanes;
}

std::vector<std::shared_ptr<channel_state>> endpoint_out_lanes(
    const std::vector<std::shared_ptr<thread_endpoint_state>> &endpoints) {
    std::vector<std::shared_ptr<channel_state>> lanes;
    lanes.reserve(endpoints.size());
    for (const auto &endpoint : endpoints)
        lanes.push_back(endpoint->out());
    return lanes;
}

void unregister_select_waiter(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    channel_waiter *waiter) {
    for (const auto &channel : channels) {
        std::lock_guard<std::mutex> lock(channel->mutex);
        remove_waiter(channel->recv_waiters, waiter);
    }
}

void register_select_fiber_wakes(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    void *handle) {
    if (!handle)
        return;
    for (const auto &channel : channels) {
        std::lock_guard<std::mutex> lock(channel->mutex);
        add_fiber_handle(channel->recv_fiber_wakes, handle);
        if (channel->capacity == 0)
            notify_send_waiter(*channel);
    }
}

void unregister_select_fiber_wakes(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    void *handle) {
    if (!handle)
        return;
    for (const auto &channel : channels) {
        std::lock_guard<std::mutex> lock(channel->mutex);
        remove_fiber_handle(channel->recv_fiber_wakes, handle);
    }
}

struct value_t *select_value_result(size_t index, struct value_t *message) {
    struct value_t *result = (struct value_t *)newdictval();
    dict_append_item((struct dict_value_t *)result, newstrval("index"),
                     newintval((long long)index));
    dict_append_item((struct dict_value_t *)result, newstrval("value"),
                     message);
    return result;
}

struct value_t *select_closed_result(size_t index) {
    struct value_t *result = (struct value_t *)newdictval();
    dict_append_item((struct dict_value_t *)result, newstrval("index"),
                     newintval((long long)index));
    dict_append_item((struct dict_value_t *)result, newstrval("closed"),
                     newboolval(true));
    return result;
}

struct value_t *select_timeout_result() {
    struct value_t *result = (struct value_t *)newdictval();
    dict_append_item((struct dict_value_t *)result, newstrval("index"),
                     newintval(-1));
    dict_append_item((struct dict_value_t *)result, newstrval("timeout"),
                     newboolval(true));
    return result;
}

/* Poll the channels without registering a waiter. */
struct value_t *select_poll(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    size_t start) {
    const size_t count = channels.size();
    for (size_t k = 0; k < count; ++k) {
        size_t i = (start + k) % count;
        struct value_t *message = nullptr;
        bool closed = false;
        {
            std::lock_guard<std::mutex> lock(channels[i]->mutex);
            if (!channels[i]->queue.empty()) {
                message = channels[i]->queue.front();
                channels[i]->queue.pop_front();
                ++channels[i]->total_recvs;
                notify_send_waiter(*channels[i]);
            } else if (channels[i]->closed) {
                closed = true;
            }
        }
        if (message)
            return select_value_result(i, message);
        if (closed)
            return select_closed_result(i);
    }
    return nullptr;
}

struct value_t *channel_select(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    long long timeout_ms) {
    static SKI_THREAD_LOCAL size_t cursor = 0;
    const size_t count = channels.size();
    const size_t start = cursor++ % count;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(
                              timeout_ms > 0 ? timeout_ms : 0);

    if (fiber_in_fiber()) {
        void *wake_handle = event_loop_wake_handle();
        auto ready = [channels] {
            for (const auto &channel : channels) {
                std::lock_guard<std::mutex> lock(channel->mutex);
                if (!channel->queue.empty() || channel->closed)
                    return true;
            }
            return false;
        };
        for (;;) {
            if (struct value_t *ready_value = select_poll(channels, start))
                return ready_value;
            if (runtime_interrupted())
                return nullptr;
            long long remaining = 0;
            if (timeout_ms > 0) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    return select_timeout_result();
                remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - now).count();
                if (remaining <= 0)
                    remaining = 1;
            }
            bool alive = true;
            if (wake_handle) {
                register_select_fiber_wakes(channels, wake_handle);
                alive = fiber_wait_for(ready, remaining);
                unregister_select_fiber_wakes(channels, wake_handle);
            } else {
                channel_fiber_sleep(1);
            }
            if (!alive)
                return nullptr;
        }
    }

    for (;;) {
        if (struct value_t *ready = select_poll(channels, start))
            return ready;
        if (timeout_ms > 0 &&
            std::chrono::steady_clock::now() >= deadline)
            return select_timeout_result();

        channel_waiter waiter;
        for (const auto &channel : channels) {
            std::lock_guard<std::mutex> lock(channel->mutex);
            channel->recv_waiters.push_back(&waiter);
            if (channel->capacity == 0)
                notify_send_waiter(*channel);
        }

        if (struct value_t *ready = select_poll(channels, start)) {
            unregister_select_waiter(channels, &waiter);
            return ready;
        }

        std::mutex wait_mutex;
        std::unique_lock<std::mutex> wait_lock(wait_mutex);
        {
            parser_lock_suspend parse_suspend;
            if (timeout_ms > 0) {
                waiter.cv.wait_until(wait_lock, deadline, [&waiter] {
                    return waiter.ready.load(std::memory_order_acquire);
                });
            } else {
                waiter.cv.wait(wait_lock, [&waiter] {
                    return waiter.ready.load(std::memory_order_acquire);
                });
            }
        }
        wait_lock.unlock();
        unregister_select_waiter(channels, &waiter);
    }
}


/* ------------------------------------------------------------------ */
/* Channel push helpers                                                */
/* ------------------------------------------------------------------ */

enum class push_result {
    sent,
    full,
    closed,
};

push_result channel_push_impl(const std::shared_ptr<channel_state> &state,
                              struct value_t *message) {
    if (!state || !message)
        return push_result::closed;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->closed)
        return push_result::closed;
    if (state->capacity >= 0 &&
        state->queue.size() >= (size_t)state->capacity)
        return push_result::full;
    state->queue.push_back(dupval(message));
    ++state->total_sends;
    notify_recv_waiter(*state);
    state->cv.notify_all();
    return push_result::sent;
}

bool channel_try_push(const std::shared_ptr<channel_state> &state,
                      struct value_t *message) {
    return channel_push_impl(state, message) == push_result::sent;
}

bool channel_take_queued_value(const std::shared_ptr<channel_state> &state,
                               struct value_t *&out) {
    out = nullptr;
    if (!state)
        return false;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->queue.empty())
        return false;
    out = state->queue.front();
    state->queue.pop_front();
    ++state->total_recvs;
    notify_send_waiter(*state);
    state->cv.notify_all();
    return true;
}

void channel_close_state(const std::shared_ptr<channel_state> &state) {
    if (!state)
        return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->closed = true;
        notify_recv_waiters(*state);
        notify_send_waiters(*state);
    }
    state->cv.notify_all();
}

struct value_t *channel_try_broadcast(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    struct value_t *message) {
    std::shared_ptr<message_state> message_data;
    if (!get_message_state(message, message_data)) {
        yyerror("std.thread.try_broadcast expects a Message");
        return nullptr;
    }
    struct value_t *result = (struct value_t *)newdictval();
    struct dict_value_t *dict = (struct dict_value_t *)result;
    struct value_t *sent = (struct value_t *)newlistval();
    struct value_t *full = (struct value_t *)newlistval();
    struct value_t *closed = (struct value_t *)newlistval();
    for (size_t i = 0; i < channels.size(); ++i) {
        push_result outcome = channel_push_impl(channels[i], message);
        struct value_t *index = newintval((long long)i);
        if (outcome == push_result::sent)
            ((struct list_value_t *)sent)->payload->items.push_back(index);
        else if (outcome == push_result::full)
            ((struct list_value_t *)full)->payload->items.push_back(index);
        else
            ((struct list_value_t *)closed)->payload->items.push_back(index);
    }
    dict_append_item(dict, newstrval("sent"), sent);
    dict_append_item(dict, newstrval("full"), full);
    dict_append_item(dict, newstrval("closed"), closed);
    return result;
}

struct value_t *channel_broadcast(
    const std::vector<std::shared_ptr<channel_state>> &channels,
    struct value_t *message) {
    for (const auto &channel : channels) {
        struct value_t *result =
            channel_send_value(channel, message, true);
        if (!result)
            return nullptr;
        freeval(result);
    }
    return newnull();
}




} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

namespace {
SKI_THREAD_LOCAL std::unique_ptr<eval_context> worker_runtime_context;
SKI_THREAD_LOCAL ski_context worker_runtime_hooks;
}

bool thread_worker_begin(bool worker_vm, std::string &error) {
    (void)error;
    worker_runtime_hooks.call = pool_worker_call;
    worker_runtime_hooks.call_builtin = pool_worker_call_builtin;
    worker_runtime_hooks.call_builtin_raw = pool_worker_call_builtin_raw;
    worker_runtime_hooks.error = runtime_error_report;
#ifdef SKI_ENABLE_FFI
    worker_runtime_hooks.drain_background = ffi::background_drain;
#else
    worker_runtime_hooks.drain_background = nullptr;
#endif
    ski::native_async::install(&worker_runtime_hooks);
    ski_context_set(&worker_runtime_hooks);
    ski_vm_set_enabled(worker_vm);
    g_interactive = false;
    g_show_prompt = false;
    worker_runtime_context = std::make_unique<eval_context>();
    set_active_eval_context(worker_runtime_context.get());
    initscope();
    package_install_default_std();
    eval_begin_root_defers();
    return true;
}

void thread_worker_end() {
    thread_locked_cleanup();
    eval_run_root_defers();
    fiber_disable_generator_warnings();
#ifdef SKI_ENABLE_FFI
    ffi::background_discard_owned();
#endif
    task_shutdown();
    fiber_shutdown();
    event_loop_shutdown();
    ast_thread_shutdown();
    ref_shutdown();
    ski_vm_stats_merge_thread();
    ski_vm_shutdown();
    set_active_eval_context(nullptr);
    ski_context_set(nullptr);
    worker_runtime_context.reset();
    package_clear_import_seeds();
    ski::aot::clear_literal_string_cache();
    value_runtime_thread_shutdown();
}

struct value_t *call_thread_channel_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    switch (functype) {
        case B_thread_message_from:
            return thread_message_from(args);
        case B_thread_shared:
            return thread_shared(args);
        case B_thread_locked:
            return thread_locked(args);
        case B_thread_mutex:
            yyerror("std.thread.mutex was removed; use std.thread.Locked");
            return nullptr;
        case B_thread_channel: {
            if (args.size() != 1 || args[0]->type != T_int) {
                yyerror("std.thread.Channel expects a capacity integer");
                return nullptr;
            }
            return thread_channel(((int_value_t *)args[0])->value);
        }
        case B_thread_unbounded_channel:
            if (!args.empty()) {
                yyerror("std.thread.Channel.unbounded expects no arguments");
                return nullptr;
            }
            return thread_channel(-1);
        case B_thread_pool:
            return thread_pool(args);
        case B_thread_spawn:
            return thread_spawn(args);
        case B_thread_spawn_script:
            return thread_spawn_script(args);
        case B_thread_spawn_source:
            return thread_spawn_source(args);
        case B_thread_spawn_function:
            return thread_spawn_function(args);
        case B_entry_encode:
            return entry_encode(args);
        case B_entry_encode_value:
            return entry_encode_value(args);
        case B_entry_decode_value:
            return entry_decode_value(args);
        case B_thread_spawn_entry:
            return thread_spawn_entry(args);
        case B_thread_select: {
            if (args.empty() || args.size() > 2) {
                yyerror("std.thread.select expects endpoints and optional "
                        "timeout");
                return nullptr;
            }
            long long timeout_ms = 0;
            if (args.size() == 2) {
                if (args[1]->type != T_int ||
                    ((int_value_t *)args[1])->value < 0) {
                    yyerror("std.thread.select timeout must be a "
                            "non-negative integer");
                    return nullptr;
                }
                timeout_ms = ((int_value_t *)args[1])->value;
            }
            std::vector<std::shared_ptr<thread_endpoint_state>> endpoints;
            std::string error;
            if (!collect_endpoints(args[0], endpoints, error)) {
                yyerror("std.thread.select: %s", error.c_str());
                return nullptr;
            }
            return channel_select(endpoint_in_lanes(endpoints), timeout_ms);
        }
        case B_thread_try_broadcast:
        case B_thread_broadcast: {
            if (args.size() != 2) {
                yyerror("std.thread.broadcast expects endpoints and Message");
                return nullptr;
            }
            std::vector<std::shared_ptr<thread_endpoint_state>> endpoints;
            std::string error;
            if (!collect_endpoints(args[0], endpoints, error)) {
                yyerror("std.thread.broadcast: %s", error.c_str());
                return nullptr;
            }
            std::vector<std::shared_ptr<channel_state>> lanes =
                endpoint_out_lanes(endpoints);
            if (functype == B_thread_try_broadcast)
                return channel_try_broadcast(lanes, args[1]);
            return channel_broadcast(lanes, args[1]);
        }
        case B_thread_duplex:
            yyerror("std.thread.duplex was removed; use std.thread.Channel");
            return nullptr;
        case B_thread_spawn_with_channel:
        case B_thread_spawn_script_with_channel:
            yyerror("std.thread.spawn_script_with_channel was removed; use "
                    "std.thread.spawn_script with {\"channel\": capacity}");
            return nullptr;
        case B_thread_spawn_with_duplex:
        case B_thread_spawn_script_with_duplex:
            yyerror("std.thread.spawn_script_with_duplex was removed; use "
                    "std.thread.spawn_script with {\"channel\": capacity}");
            return nullptr;
        case B_thread_debug_counts:
            return thread_debug_counts(args);
        case B_thread_capabilities:
            yyerror("std.thread.capabilities was removed; use "
                    "std.sys.capabilities");
            return nullptr;
        default:
            yyerror("unknown thread function");
            return nullptr;
    }
}

