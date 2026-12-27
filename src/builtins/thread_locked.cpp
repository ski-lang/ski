#include "thread_locked.h"

#include "thread_channel_internal.h"

#include "ast.h"
#include "diagnostics.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "parser_lock.h"
#include "task.h"
#include "runtime_context.h"
#include "valuetype.h"
#include "value_ops.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace ski {
namespace thread_internal {

/*
 * Shared<T>: immutable snapshot shared by capability handle.  The snapshot is
 * the same immutable byte form used by Message payloads; every get()/load()
 * decodes a fresh private graph for the calling thread.
 */
struct shared_state : std::enable_shared_from_this<shared_state> {
    message_payload_snapshot payload_snapshot;
};

/*
 * Locked<T>: explicit lock-protected shared data-only cell.  Handles carry a
 * strong shared_ptr to this state, so passing one through Message.handles or
 * onto another thread keeps the cell alive independently of the sender.
 */
struct locked_state : std::enable_shared_from_this<locked_state> {
    std::mutex mutex;
    std::condition_variable_any cv;
    /* Immutable data-only snapshot.  Every get()/lock()/wait() decodes a
     * private graph, so no mutable COW payload escapes one thread to another
     * through an escaped copy. */
    message_payload_snapshot snapshot;
    bool held = false;
    /* Execution context that owns the lock: a fiber task or an OS thread. */
    task_ptr owner_task;
    uint64_t owner_thread_token = 0;
    /* Lock-free mirror for wait()'s pre-adoption ownership check. */
    std::atomic<bool> held_atomic{false};
    std::atomic<const void *> owner_task_atomic{nullptr};
    std::atomic<uint64_t> owner_thread_atomic{0};
    /* Parked fibers to wake on release. */
    std::vector<void *> fiber_wakes;
    uint64_t wait_generation = 0;
};

struct locked_guard_state
    : std::enable_shared_from_this<locked_guard_state> {
    std::shared_ptr<locked_state> cell;
    bool released = false;

    ~locked_guard_state();
};

namespace {

/* Locked cells acquired by this thread and not released yet.  A thread that
 * exits while holding one would otherwise leave waiters blocked forever. */
SKI_THREAD_LOCAL std::vector<std::weak_ptr<locked_state>> held_locks;

std::string locked_describe(const void *) {
    return "<thread_locked>";
}

std::string shared_describe(const void *) {
    return "<thread_shared>";
}

void add_wake(std::vector<void *> &wakes, void *handle) {
    if (handle)
        wakes.push_back(handle);
}

void remove_wake(std::vector<void *> &wakes, void *handle) {
    if (!handle)
        return;
    auto it = std::find(wakes.begin(), wakes.end(), handle);
    if (it != wakes.end())
        wakes.erase(it);
}

uint64_t current_thread_token() {
    static SKI_THREAD_LOCAL const uint64_t token =
        (uint64_t)std::hash<std::thread::id>{}(std::this_thread::get_id());
    return token;
}

void publish_owner(locked_state &state) {
    if (state.held) {
        state.owner_task_atomic.store(
            state.owner_task ? state.owner_task.get() : nullptr,
            std::memory_order_relaxed);
        state.owner_thread_atomic.store(state.owner_thread_token,
                                        std::memory_order_relaxed);
        state.held_atomic.store(true, std::memory_order_release);
    } else {
        state.held_atomic.store(false, std::memory_order_release);
        state.owner_task_atomic.store(nullptr, std::memory_order_relaxed);
        state.owner_thread_atomic.store(0, std::memory_order_relaxed);
    }
}

void assign_owner(locked_state &state, const task_ptr &task) {
    state.held = true;
    state.owner_task = task;
    state.owner_thread_token = task ? 0 : current_thread_token();
    publish_owner(state);
}

void clear_owner(locked_state &state) {
    state.held = false;
    state.owner_task.reset();
    state.owner_thread_token = 0;
    publish_owner(state);
}

bool owned_by_current_context(const locked_state &state,
                              const task_ptr &task) {
    if (!state.held_atomic.load(std::memory_order_acquire))
        return false;
    const void *owner_task =
        state.owner_task_atomic.load(std::memory_order_relaxed);
    if (owner_task)
        return task && owner_task == task.get();
    if (task)
        return false;
    const uint64_t owner_thread =
        state.owner_thread_atomic.load(std::memory_order_relaxed);
    return owner_thread != 0 && owner_thread == current_thread_token();
}

bool take_lock(const std::shared_ptr<locked_state> &state,
               long long timeout_ms) {
    const task_ptr task = fiber_current_task();
    std::unique_lock<std::mutex> lock(state->mutex);
    if (owned_by_current_context(*state, task)) {
        yyerror("thread.mutex_reentrant: Locked value is already locked by "
                "this execution context");
        return false;
    }
    const auto started = std::chrono::steady_clock::now();
    long long remaining = timeout_ms;
    while (state->held) {
        if (fiber_in_fiber()) {
            /* Park the fiber: blocking the worker thread here could
             * deadlock against the fiber that holds the lock. */
            void *wake = event_loop_wake_handle();
            add_wake(state->fiber_wakes, wake);
            lock.unlock();
            bool alive = fiber_wait_for(
                [state] {
                    std::lock_guard<std::mutex> inner(state->mutex);
                    return !state->held;
                },
                remaining);
            lock.lock();
            remove_wake(state->fiber_wakes, wake);
            if (!alive) {
                yyerror("thread.mutex_timeout: timed out waiting for Locked "
                        "value");
                return false;
            }
        } else if (timeout_ms > 0) {
            bool timed_out = false;
            {
                parser_lock_suspend parse_suspend;
                timed_out =
                    state->cv.wait_for(
                        lock, std::chrono::milliseconds(remaining)) ==
                        std::cv_status::timeout &&
                    state->held;
            }
            if (timed_out) {
                yyerror("thread.mutex_timeout: timed out waiting for Locked "
                        "value");
                return false;
            }
        } else {
            parser_lock_suspend parse_suspend;
            state->cv.wait(lock);
        }
        if (timeout_ms > 0) {
            remaining = timeout_ms -
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();
            if (remaining <= 0 && state->held) {
                yyerror("thread.mutex_timeout: timed out waiting for Locked "
                        "value");
                return false;
            }
        }
    }
    assign_owner(*state, task);
    held_locks.push_back(state);
    return true;
}

void release_lock(const std::shared_ptr<locked_state> &state) {
    std::erase_if(held_locks,
                  [&state](const std::weak_ptr<locked_state> &entry) {
                      std::shared_ptr<locked_state> locked = entry.lock();
                      return !locked || locked == state;
                  });
    std::vector<void *> wakes;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        clear_owner(*state);
        wakes = state->fiber_wakes;
    }
    for (void *wake : wakes)
        event_loop_wake(wake);
    state->cv.notify_all();
}

bool encode_locked_snapshot(struct value_t *value,
                            message_payload_snapshot &snapshot,
                            std::string &error, const char *what = nullptr) {
    if (encode_message_payload_snapshot(value, snapshot, error))
        return true;
    if (what)
        yyerror("%s value must be data-only: %s", what, error.c_str());
    return false;
}

bool decode_locked_snapshot(const message_payload_snapshot &snapshot,
                            struct value_t *&out, std::string &error) {
    out = nullptr;
    if (!snapshot) {
        error = "invalid Locked value snapshot";
        return false;
    }
    return decode_message_payload_snapshot(*snapshot, out, error);
}

/*
 * Condition wait.  The caller must hold the lock; the lock is released while
 * the predicate runs and while waiting, and is held again on return.
 * Returns true when the predicate matched, false on timeout.
 */
value_t *locked_wait(const std::shared_ptr<locked_state> &state,
                     value_t *predicate, long long timeout_ms) {
    const task_ptr task = fiber_current_task();
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!owned_by_current_context(*state, task)) {
        yyerror("thread.mutex_wait: Locked value must be locked by the "
                "caller");
        return nullptr;
    }
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        value_t *current = nullptr;
        std::string decode_error;
        if (!decode_locked_snapshot(state->snapshot, current, decode_error)) {
            yyerror("thread.locked.wait: %s", decode_error.c_str());
            return nullptr;
        }
        const uint64_t generation = state->wait_generation;
        // Condvar semantics: fully release while the predicate runs.
        clear_owner(*state);
        lock.unlock();

        const int errors_before = active_eval_context().runtime_error_count;
        value_t *matches = ski_call_function(predicate, {current});
        const bool failed = matches == nullptr ||
            active_eval_context().runtime_error_count != errors_before;
        const bool satisfied = !failed && truthy(matches);
        freeval(matches);

        // Reacquire: wait always returns holding the lock.
        lock.lock();
        while (state->held) {
            if (fiber_in_fiber()) {
                void *wake = event_loop_wake_handle();
                add_wake(state->fiber_wakes, wake);
                lock.unlock();
                fiber_wait_for(
                    [state] {
                        std::lock_guard<std::mutex> inner(state->mutex);
                        return !state->held;
                    },
                    0);
                lock.lock();
                remove_wake(state->fiber_wakes, wake);
            } else {
                parser_lock_suspend parse_suspend;
                state->cv.wait(lock);
            }
        }
        assign_owner(*state, task);

        if (failed)
            return nullptr;
        if (satisfied)
            return newboolval(true);

        long long remaining = 0;
        if (timeout_ms > 0) {
            remaining = timeout_ms -
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();
            if (remaining <= 0)
                return newboolval(false);
        }
        // Wait for a notify without holding the lock.
        clear_owner(*state);
        if (fiber_in_fiber()) {
            lock.unlock();
            fiber_wait_for(
                [state, generation] {
                    std::lock_guard<std::mutex> inner(state->mutex);
                    return state->wait_generation != generation;
                },
                remaining);
            lock.lock();
        } else if (timeout_ms > 0) {
            parser_lock_suspend parse_suspend;
            state->cv.wait_for(
                lock, std::chrono::milliseconds(remaining));
        } else {
            parser_lock_suspend parse_suspend;
            state->cv.wait(lock);
        }
    }
}

value_t *locked_notify(const std::shared_ptr<locked_state> &state) {
    std::vector<void *> wakes;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->wait_generation = state->wait_generation + 1;
        wakes = state->fiber_wakes;
    }
    for (void *wake : wakes)
        event_loop_wake(wake);
    state->cv.notify_all();
    return newnull();
}

value_t *guard_get_field(void *data, const char *name);

const struct native_type kLockedGuardType = {
    "LockedGuard",
    [](const void *) -> std::string { return "<thread_locked_guard>"; },
    nullptr,
    guard_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    nullptr,
    nullptr,
    nullptr,
};

value_t *guard_get_field(void *data, const char *name) {
    locked_guard_state *raw = static_cast<locked_guard_state *>(data);
    if (!raw || !name || raw->released) {
        yyerror("std.thread.LockedGuard is released or has no such field");
        return nullptr;
    }
    std::shared_ptr<locked_guard_state> guard = raw->shared_from_this();
    if (std::strcmp(name, "value") == 0) {
        message_payload_snapshot snapshot;
        {
            std::lock_guard<std::mutex> lock(guard->cell->mutex);
            snapshot = guard->cell->snapshot;
        }
        struct value_t *value = nullptr;
        std::string error;
        if (!decode_locked_snapshot(snapshot, value, error)) {
            yyerror("thread.locked.value: %s", error.c_str());
            return nullptr;
        }
        return value;
    }
    if (std::strcmp(name, "set") == 0) {
        return newnativeval(
            [guard](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("LockedGuard.set expects 1 argument");
                    return (value_t *)nullptr;
                }
                if (guard->released) {
                    yyerror("LockedGuard.set after release");
                    return (value_t *)nullptr;
                }
                message_payload_snapshot snapshot;
                std::string error;
                if (!encode_locked_snapshot(args[0], snapshot, error,
                                            "std.thread.Locked"))
                    return (value_t *)nullptr;
                {
                    std::lock_guard<std::mutex> lock(guard->cell->mutex);
                    guard->cell->snapshot = std::move(snapshot);
                }
                return dupval(args[0]);
            },
            guard);
    }
    if (std::strcmp(name, "release") == 0) {
        return newnativeval(
            [guard](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("LockedGuard.release expects no arguments");
                    return (value_t *)nullptr;
                }
                if (!guard->released) {
                    guard->released = true;
                    release_lock(guard->cell);
                }
                return newboolval(true);
            },
            guard);
    }
    yyerror("std.thread.LockedGuard has no such field");
    return nullptr;
}

value_t *locked_lock(const std::shared_ptr<locked_state> &state,
                     value_t *fn, long long timeout_ms = 0) {
    if (!take_lock(state, timeout_ms))
        return nullptr;
    message_payload_snapshot current_snapshot;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        current_snapshot = state->snapshot;
    }
    value_t *current = nullptr;
    std::string decode_error;
    if (!decode_locked_snapshot(current_snapshot, current, decode_error)) {
        yyerror("thread.locked.lock: %s", decode_error.c_str());
        release_lock(state);
        return nullptr;
    }

    const int errors_before = active_eval_context().runtime_error_count;
    value_t *result = ski_call_function(fn, std::vector<value_t *>{current});
    const bool failed = result == nullptr ||
                        active_eval_context().runtime_error_count !=
                            errors_before;

    if (failed) {
        freeval(result);
        result = nullptr;
    } else {
        message_payload_snapshot next_snapshot;
        std::string encode_error;
        if (!encode_locked_snapshot(result, next_snapshot, encode_error,
                                    "std.thread.Locked")) {
            freeval(result);
            result = nullptr;
        } else {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->snapshot = std::move(next_snapshot);
        }
    }
    release_lock(state);
    return result;
}

value_t *locked_get(const std::shared_ptr<locked_state> &state) {
    message_payload_snapshot snapshot;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        snapshot = state->snapshot;
    }
    struct value_t *value = nullptr;
    std::string error;
    if (!decode_locked_snapshot(snapshot, value, error)) {
        yyerror("thread.locked.get: %s", error.c_str());
        return nullptr;
    }
    return value;
}

value_t *locked_set(const std::shared_ptr<locked_state> &state,
                    value_t *value) {
    message_payload_snapshot snapshot;
    std::string error;
    if (!encode_locked_snapshot(value, snapshot, error,
                                "std.thread.Locked"))
        return nullptr;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->snapshot = std::move(snapshot);
    }
    return dupval(value);
}

value_t *locked_method(const std::shared_ptr<locked_state> &state,
                       const char *name) {
    if (std::strcmp(name, "lock") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("thread.locked.lock expects 1 argument");
                    return (value_t *)nullptr;
                }
                return locked_lock(state, args[0]);
            },
            state);
    }
    if (std::strcmp(name, "lock_timeout") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 2 || args[1]->type != T_int) {
                    yyerror("thread.locked.lock_timeout expects function and "
                            "timeout");
                    return (value_t *)nullptr;
                }
                return locked_lock(
                    state, args[0], ((int_value_t *)args[1])->value);
            },
            state);
    }
    if (std::strcmp(name, "acquire") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1 ||
                    (args.size() == 1 && args[0]->type != T_int)) {
                    yyerror("thread.locked.acquire expects optional timeout");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1)
                    timeout_ms = ((int_value_t *)args[0])->value;
                if (!take_lock(state, timeout_ms))
                    return (value_t *)nullptr;
                auto guard = std::make_shared<locked_guard_state>();
                guard->cell = state;
                return newuserdataval(&kLockedGuardType, guard);
            },
            state);
    }
    if (std::strcmp(name, "wait") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.empty() || args.size() > 2 ||
                    (args.size() == 2 && args[1]->type != T_int)) {
                    yyerror("thread.locked.wait expects predicate and "
                            "optional timeout");
                    return (value_t *)nullptr;
                }
                if (args.size() == 2)
                    timeout_ms = ((int_value_t *)args[1])->value;
                return locked_wait(state, args[0], timeout_ms);
            },
            state);
    }
    if (std::strcmp(name, "notify") == 0 ||
        std::strcmp(name, "notify_all") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.locked.notify expects no arguments");
                    return (value_t *)nullptr;
                }
                return locked_notify(state);
            },
            state);
    }
    if (std::strcmp(name, "get") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.locked.get expects no arguments");
                    return (value_t *)nullptr;
                }
                return locked_get(state);
            },
            state);
    }
    if (std::strcmp(name, "set") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("thread.locked.set expects 1 argument");
                    return (value_t *)nullptr;
                }
                return locked_set(state, args[0]);
            },
            state);
    }
    yyerror("std.thread.Locked has no such field");
    return nullptr;
}

value_t *locked_get_field(void *data, const char *name) {
    locked_state *raw = static_cast<locked_state *>(data);
    if (!raw || !name) {
        yyerror("std.thread.Locked has no such field");
        return nullptr;
    }
    return locked_method(raw->shared_from_this(), name);
}

value_t *shared_get_field(void *data, const char *name) {
    shared_state *raw = static_cast<shared_state *>(data);
    if (!raw || !name) {
        yyerror("std.thread.Shared has no such field");
        return nullptr;
    }
    std::shared_ptr<shared_state> state = raw->shared_from_this();
    if (std::strcmp(name, "get") == 0 ||
        std::strcmp(name, "load") == 0) {
        return newnativeval(
            [state, name](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("Shared.%s expects no arguments", name);
                    return (value_t *)nullptr;
                }
                if (!state->payload_snapshot) {
                    yyerror("Shared.%s: invalid shared snapshot", name);
                    return (value_t *)nullptr;
                }
                struct value_t *payload = nullptr;
                std::string error;
                if (!decode_message_payload_snapshot(
                        *state->payload_snapshot, payload, error)) {
                    yyerror("Shared.%s: %s", name, error.c_str());
                    return (value_t *)nullptr;
                }
                return payload;
            },
            state);
    }
    yyerror("std.thread.Shared has no such field");
    return nullptr;
}

const int kLockableCapability = 0;

const struct native_type kLockedType = {
    "Locked",
    locked_describe,
    nullptr,
    locked_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    nullptr,
    nullptr,
    nullptr,
    &kLockableCapability,
};

const struct native_type kSharedType = {
    "Shared",
    shared_describe,
    nullptr,
    shared_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    nullptr,
    nullptr,
    nullptr,
};

} // namespace

locked_guard_state::~locked_guard_state() {
    if (!released && cell)
        release_lock(cell);
}

void thread_locked_cleanup() {
    std::vector<std::weak_ptr<locked_state>> held = held_locks;
    held_locks.clear();
    for (const std::weak_ptr<locked_state> &entry : held) {
        std::shared_ptr<locked_state> state = entry.lock();
        if (!state)
            continue;
        bool owned = false;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            owned = state->held;
        }
        if (owned)
            release_lock(state);
    }
}

struct value_t *thread_shared(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.thread.Shared expects 1 argument");
        return nullptr;
    }
    std::shared_ptr<void> existing;
    if (shared_state_from_value(args[0], existing))
        return newuserdataval(&kSharedType, existing);
    message_payload_snapshot snapshot;
    std::string error;
    if (!encode_message_payload_snapshot(args[0], snapshot, error)) {
        yyerror("std.thread.Shared value must be data-only: %s",
                error.c_str());
        return nullptr;
    }
    std::shared_ptr<shared_state> state = std::make_shared<shared_state>();
    state->payload_snapshot = std::move(snapshot);
    return newuserdataval(&kSharedType, state);
}

struct value_t *thread_locked(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.thread.Locked expects 1 argument");
        return nullptr;
    }
    message_payload_snapshot snapshot;
    std::string error;
    if (!encode_locked_snapshot(args[0], snapshot, error,
                                "std.thread.Locked"))
        return nullptr;
    std::shared_ptr<locked_state> state = std::make_shared<locked_state>();
    state->snapshot = std::move(snapshot);
    return newuserdataval(&kLockedType, state);
}

bool shared_state_from_value(struct value_t *value,
                             std::shared_ptr<void> &state) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta != &kSharedType || !userdata->data)
        return false;
    state = std::static_pointer_cast<shared_state>(userdata->data);
    return true;
}

bool locked_state_from_value(struct value_t *value,
                             std::shared_ptr<void> &state) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta != &kLockedType || !userdata->data)
        return false;
    state = std::static_pointer_cast<locked_state>(userdata->data);
    return true;
}

struct value_t *new_shared_handle_value(std::shared_ptr<void> state) {
    if (!state)
        return nullptr;
    auto typed = std::static_pointer_cast<shared_state>(state);
    if (!typed)
        return nullptr;
    return newuserdataval(&kSharedType, std::move(typed));
}

struct value_t *new_locked_handle_value(std::shared_ptr<void> state) {
    if (!state)
        return nullptr;
    auto typed = std::static_pointer_cast<locked_state>(state);
    if (!typed)
        return nullptr;
    return newuserdataval(&kLockedType, std::move(typed));
}

} // namespace thread_internal
} // namespace ski
