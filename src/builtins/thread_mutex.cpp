#include "thread_mutex.h"

#include "ast.h"
#include "diagnostics.h"
#include "thread_channel_internal.h"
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
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ski {
namespace thread_internal {

struct mutex_state : std::enable_shared_from_this<mutex_state> {
    std::mutex mutex;
    std::condition_variable_any cv;
    value_t *value = nullptr; /* owned; data-only */
    bool held = false;
    /* Execution context that owns the lock: a fiber task or an OS thread. */
    task_ptr owner_task;
    std::thread::id owner_thread;
    /* Parked fibers to wake on release. */
    std::vector<void *> fiber_wakes;
    uint64_t wait_generation = 0;
    uint64_t id = 0;

    ~mutex_state() {
        if (value)
            freeval(value);
    }
};

struct mutex_handle_state : std::enable_shared_from_this<mutex_handle_state> {
    uint64_t id = 0;
};

struct mutex_guard_state
    : std::enable_shared_from_this<mutex_guard_state> {
    std::shared_ptr<mutex_state> mutex;
    bool released = false;

    ~mutex_guard_state();
};

namespace {

std::mutex &registry_lock() {
    static std::mutex lock;
    return lock;
}

std::unordered_map<uint64_t, std::weak_ptr<mutex_state>> &registry() {
    static std::unordered_map<uint64_t, std::weak_ptr<mutex_state>> entries;
    return entries;
}

std::atomic<uint64_t> next_mutex_id{1};

/* Mutexes acquired by this thread and not released yet.  A thread that exits
 * while holding one would otherwise leave waiters blocked forever. */
thread_local std::vector<std::weak_ptr<mutex_state>> held_mutexes;

uint64_t register_mutex(const std::shared_ptr<mutex_state> &state) {
    const uint64_t id = next_mutex_id.fetch_add(1);
    std::lock_guard<std::mutex> lock(registry_lock());
    registry()[id] = state;
    return id;
}

std::shared_ptr<mutex_state> resolve_mutex(uint64_t id) {
    if (id == 0)
        return nullptr;
    std::lock_guard<std::mutex> lock(registry_lock());
    auto it = registry().find(id);
    if (it == registry().end())
        return nullptr;
    return it->second.lock();
}

std::string mutex_describe(const void *) {
    return "<thread_mutex>";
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

bool owned_by_current_context(const mutex_state &state,
                              const task_ptr &task) {
    if (!state.held)
        return false;
    if (state.owner_task)
        return task && state.owner_task == task;
    if (task)
        return false;
    return state.owner_thread == std::this_thread::get_id();
}

bool take_lock(const std::shared_ptr<mutex_state> &state,
                long long timeout_ms) {
    const task_ptr task = fiber_current_task();
    std::unique_lock<std::mutex> lock(state->mutex);
    if (owned_by_current_context(*state, task)) {
        yyerror("thread.mutex_reentrant: mutex is already locked by this "
                "execution context");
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
                yyerror("thread.mutex_timeout: timed out waiting for mutex");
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
                yyerror("thread.mutex_timeout: timed out waiting for mutex");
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
                yyerror("thread.mutex_timeout: timed out waiting for mutex");
                return false;
            }
        }
    }
    state->held = true;
    state->owner_task = task;
    state->owner_thread =
        task ? std::thread::id() : std::this_thread::get_id();
    held_mutexes.push_back(state);
    return true;
}

void release_lock(const std::shared_ptr<mutex_state> &state) {
    std::erase_if(held_mutexes,
                  [&state](const std::weak_ptr<mutex_state> &entry) {
                      std::shared_ptr<mutex_state> locked = entry.lock();
                      return !locked || locked == state;
                  });
    std::vector<void *> wakes;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->held = false;
        state->owner_task.reset();
        state->owner_thread = std::thread::id();
        wakes = state->fiber_wakes;
    }
    for (void *wake : wakes)
        event_loop_wake(wake);
    state->cv.notify_all();
}

/*
 * Condition wait.  The caller must hold the lock; the lock is released while
 * the predicate runs and while waiting, and is held again on return.
 * Returns true when the predicate matched, false on timeout.
 */
value_t *mutex_wait(const std::shared_ptr<mutex_state> &state,
                    value_t *predicate, long long timeout_ms) {
    const task_ptr task = fiber_current_task();
    std::unique_lock<std::mutex> lock(state->mutex, std::adopt_lock);
    if (!owned_by_current_context(*state, task)) {
        yyerror("thread.mutex_wait: mutex must be locked by the caller");
        return nullptr;
    }
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        value_t *current = dupval(state->value);
        const uint64_t generation = state->wait_generation;
        // Condvar semantics: fully release while the predicate runs.
        state->held = false;
        state->owner_task.reset();
        state->owner_thread = std::thread::id();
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
        state->held = true;
        state->owner_task = task;
        state->owner_thread =
            task ? std::thread::id() : std::this_thread::get_id();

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
        state->held = false;
        state->owner_task.reset();
        state->owner_thread = std::thread::id();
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

value_t *mutex_notify(const std::shared_ptr<mutex_state> &state) {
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

const struct native_type kGuardType = {
    "thread_mutex_guard",
    [](const void *) -> std::string { return "<thread_mutex_guard>"; },
    nullptr,
    guard_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    nullptr,
    nullptr,
};

value_t *guard_get_field(void *data, const char *name) {
    mutex_guard_state *raw = static_cast<mutex_guard_state *>(data);
    if (!raw || !name || raw->released) {
        yyerror("std.thread.MutexGuard is released or has no such field");
        return nullptr;
    }
    std::shared_ptr<mutex_guard_state> guard = raw->shared_from_this();
    if (std::strcmp(name, "value") == 0) {
        std::lock_guard<std::mutex> lock(guard->mutex->mutex);
        return dupval(guard->mutex->value);
    }
    if (std::strcmp(name, "set") == 0) {
        return newnativeval(
            [guard](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("MutexGuard.set expects 1 argument");
                    return (value_t *)nullptr;
                }
                if (guard->released) {
                    yyerror("MutexGuard.set after release");
                    return (value_t *)nullptr;
                }
                std::lock_guard<std::mutex> lock(guard->mutex->mutex);
                if (guard->mutex->value)
                    freeval(guard->mutex->value);
                guard->mutex->value = dupval(args[0]);
                return dupval(args[0]);
            },
            guard);
    }
    if (std::strcmp(name, "release") == 0) {
        return newnativeval(
            [guard](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("MutexGuard.release expects no arguments");
                    return (value_t *)nullptr;
                }
                if (!guard->released) {
                    guard->released = true;
                    release_lock(guard->mutex);
                }
                return newboolval(true);
            },
            guard);
    }
    yyerror("std.thread.MutexGuard has no such field");
    return nullptr;
}

value_t *mutex_lock(const std::shared_ptr<mutex_state> &state,
                    value_t *fn, long long timeout_ms = 0) {
    if (!take_lock(state, timeout_ms))
        return nullptr;
    value_t *current = dupval(state->value);

    const int errors_before = active_eval_context().runtime_error_count;
    value_t *result = ski_call_function(fn, std::vector<value_t *>{current});
    const bool failed = result == nullptr ||
                        active_eval_context().runtime_error_count !=
                            errors_before;

    if (failed) {
        freeval(result);
        result = nullptr;
    } else {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->value)
            freeval(state->value);
        state->value = result;
        result = dupval(state->value);
    }
    release_lock(state);
    return result;
}

value_t *mutex_get(const std::shared_ptr<mutex_state> &state) {
    std::lock_guard<std::mutex> lock(state->mutex);
    return dupval(state->value);
}

value_t *mutex_set(const std::shared_ptr<mutex_state> &state,
                   value_t *value) {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->value)
        freeval(state->value);
    state->value = dupval(value);
    return dupval(value);
}

value_t *mutex_method(const std::shared_ptr<mutex_state> &state,
                      const char *name) {
    if (std::strcmp(name, "lock") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("thread.mutex.lock expects 1 argument");
                    return (value_t *)nullptr;
                }
                return mutex_lock(state, args[0]);
            },
            state);
    }
    if (std::strcmp(name, "lock_timeout") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 2 || args[1]->type != T_int) {
                    yyerror("thread.mutex.lock_timeout expects function and "
                            "timeout");
                    return (value_t *)nullptr;
                }
                return mutex_lock(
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
                    yyerror("thread.mutex.acquire expects optional timeout");
                    return (value_t *)nullptr;
                }
                if (args.size() == 1)
                    timeout_ms = ((int_value_t *)args[0])->value;
                if (!take_lock(state, timeout_ms))
                    return (value_t *)nullptr;
                auto guard = std::make_shared<mutex_guard_state>();
                guard->mutex = state;
                return newuserdataval(&kGuardType, guard);
            },
            state);
    }
    if (std::strcmp(name, "wait") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                long long timeout_ms = 0;
                if (args.empty() || args.size() > 2 ||
                    (args.size() == 2 && args[1]->type != T_int)) {
                    yyerror("thread.mutex.wait expects predicate and "
                            "optional timeout");
                    return (value_t *)nullptr;
                }
                if (args.size() == 2)
                    timeout_ms = ((int_value_t *)args[1])->value;
                return mutex_wait(state, args[0], timeout_ms);
            },
            state);
    }
    if (std::strcmp(name, "notify") == 0 ||
        std::strcmp(name, "notify_all") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.mutex.notify expects no arguments");
                    return (value_t *)nullptr;
                }
                return mutex_notify(state);
            },
            state);
    }
    if (std::strcmp(name, "get") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.mutex.get expects no arguments");
                    return (value_t *)nullptr;
                }
                return mutex_get(state);
            },
            state);
    }
    if (std::strcmp(name, "set") == 0) {
        return newnativeval(
            [state](const std::vector<value_t *> &args) {
                if (args.size() != 1) {
                    yyerror("thread.mutex.set expects 1 argument");
                    return (value_t *)nullptr;
                }
                return mutex_set(state, args[0]);
            },
            state);
    }
    yyerror("std.thread.Mutex has no such field");
    return nullptr;
}

value_t *mutex_get_field(void *data, const char *name) {
    mutex_state *raw = static_cast<mutex_state *>(data);
    if (!raw || !name) {
        yyerror("std.thread.Mutex has no such field");
        return nullptr;
    }
    return mutex_method(raw->shared_from_this(), name);
}

value_t *mutex_handle_get_field(void *data, const char *name) {
    mutex_handle_state *raw = static_cast<mutex_handle_state *>(data);
    if (!raw || !name) {
        yyerror("std.thread.Mutex has no such field");
        return nullptr;
    }
    std::shared_ptr<mutex_state> state = resolve_mutex(raw->id);
    if (!state) {
        yyerror("thread.mutex handle is no longer available");
        return nullptr;
    }
    return mutex_method(state, name);
}

const int kLockableCapability = 0;

const struct native_type kMutexType = {
    "thread_mutex",
    mutex_describe,
    nullptr,
    mutex_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kLockableCapability,
};

const struct native_type kMutexHandleType = {
    "thread_mutex_handle",
    mutex_describe,
    nullptr,
    mutex_handle_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    &kLockableCapability,
};

} // namespace

mutex_guard_state::~mutex_guard_state() {
    if (!released && mutex)
        release_lock(mutex);
}

void thread_mutex_cleanup() {
    std::vector<std::weak_ptr<mutex_state>> held = held_mutexes;
    held_mutexes.clear();
    for (const std::weak_ptr<mutex_state> &entry : held) {
        std::shared_ptr<mutex_state> state = entry.lock();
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

struct value_t *thread_mutex(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.thread.mutex expects 1 argument");
        return nullptr;
    }
    std::unordered_set<const void *> visiting;
    std::string error;
    if (!validate_data_value(args[0], visiting, error)) {
        yyerror("std.thread.mutex value must be data-only: %s",
                error.c_str());
        return nullptr;
    }
    std::shared_ptr<mutex_state> state = std::make_shared<mutex_state>();
    state->value = dupval(args[0]);
    state->id = register_mutex(state);
    return newuserdataval(&kMutexType, state);
}

bool is_mutex_handle_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const struct userdata_value_t *userdata =
        (const struct userdata_value_t *)value;
    return userdata->meta == &kMutexType ||
           userdata->meta == &kMutexHandleType;
}

bool mutex_handle_id(struct value_t *value, uint64_t &id) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta == &kMutexType && userdata->data) {
        auto state =
            std::static_pointer_cast<mutex_state>(userdata->data);
        if (!state || state->id == 0)
            return false;
        id = state->id;
        return true;
    }
    if (userdata->meta == &kMutexHandleType && userdata->data) {
        auto handle = std::static_pointer_cast<mutex_handle_state>(
            userdata->data);
        if (!handle || handle->id == 0)
            return false;
        id = handle->id;
        return true;
    }
    return false;
}

struct value_t *new_mutex_handle_value(uint64_t id) {
    auto handle = std::make_shared<mutex_handle_state>();
    handle->id = id;
    return newuserdataval(&kMutexHandleType, std::move(handle));
}

} // namespace thread_internal
} // namespace ski
