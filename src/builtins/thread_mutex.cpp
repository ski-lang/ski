#include "thread_mutex.h"

#include "ast.h"
#include "diagnostics.h"
#include "thread_channel_internal.h"
#include "eval_context.h"
#include "runtime_context.h"
#include "valuetype.h"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace ski {
namespace thread_internal {

struct mutex_state : std::enable_shared_from_this<mutex_state> {
    std::mutex mutex;
    std::condition_variable_any cv;
    value_t *value = nullptr; /* owned; data-only */
    bool held = false;
    std::thread::id owner;
    uint64_t id = 0;

    ~mutex_state() {
        if (value)
            freeval(value);
    }
};

struct mutex_handle_state : std::enable_shared_from_this<mutex_handle_state> {
    uint64_t id = 0;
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

value_t *mutex_lock(const std::shared_ptr<mutex_state> &state,
                    value_t *fn) {
    std::unique_lock<std::mutex> lock(state->mutex);
    if (state->held && state->owner == std::this_thread::get_id()) {
        yyerror("thread.mutex_reentrant: mutex is already locked on this "
                "thread");
        return nullptr;
    }
    while (state->held)
        state->cv.wait(lock);
    state->held = true;
    state->owner = std::this_thread::get_id();
    value_t *current = dupval(state->value);
    lock.unlock();

    const int errors_before = active_eval_context().runtime_error_count;
    value_t *result = ski_call_function(fn, std::vector<value_t *>{current});
    const bool failed = result == nullptr ||
                        active_eval_context().runtime_error_count !=
                            errors_before;

    lock.lock();
    if (failed) {
        freeval(result);
        result = nullptr;
    } else {
        if (state->value)
            freeval(state->value);
        state->value = result;
        result = dupval(state->value);
    }
    state->held = false;
    state->owner = std::thread::id();
    lock.unlock();
    state->cv.notify_one();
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

const int kMutexCapability = 0;

const struct native_type kMutexType = {
    "thread_mutex",
    mutex_describe,
    nullptr,
    mutex_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    &kMutexCapability,
    nullptr,
};

const struct native_type kMutexHandleType = {
    "thread_mutex_handle",
    mutex_describe,
    nullptr,
    mutex_handle_get_field,
    nullptr,
    nullptr,
    nullptr, nullptr, nullptr,
    &kMutexCapability,
    nullptr,
};

} // namespace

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
