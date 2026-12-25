#include "http_async.h"
#include "builtins_support.h"

#include "event_loop.h"
#include "fiber.h"
#include "runtime_state.h"
#include "builtins_io.h"
#include "io_options.h"
#include "net_internal.h"
#include "symbol.h"
#include "task.h"

#include <vector>
#include "control_runtime.h"

namespace ski {
namespace http_internal {

namespace {

using ski::builtins_internal::free_args;

using ski::builtins_internal::call_io;
} // namespace

value_t *await_task_value(value_t *task_value) {
    if (!task_value)
        return NULL;
    task_ptr task;
    if (!get_task_value(task_value, task)) {
        freeval(task_value);
        return NULL;
    }
    freeval(task_value);
    return fiber_await_task(task);
}

bool async_write(value_t *socket, const std::string &data,
                 long long timeout_ms) {
    std::vector<value_t *> args;
    args.push_back(dupval(socket));
    args.push_back(newbytesval(data));
    args.push_back(io_timeout_options(timeout_ms));
    value_t *result = await_task_value(call_io(B_io_write_async, args));
    if (!result)
        return false;
    bool ok = result->type == T_int &&
              ((int_value_t *)result)->value == (long long)data.size();
    freeval(result);
    if (!ok) {
        yyerror("std.http: short async write");
        return false;
    }
    return true;
}

bool await_task_timeout(const task_ptr &task, long long timeout_ms) {
    if (!task)
        return true;
    if (task_get_state(task) != TASK_STATE_PENDING) {
        value_t *result = fiber_await_task(task);
        freeval(result);
        return true;
    }
    if (timeout_ms <= 0) {
        value_t *result = fiber_await_task(task);
        freeval(result);
        return true;
    }
    if (fiber_in_fiber()) {
        auto ready = [task]() {
            return task_get_state(task) != TASK_STATE_PENDING;
        };
        if (!fiber_wait_for(ready, timeout_ms))
            return false;
        if (task_get_state(task) == TASK_STATE_PENDING)
            return false;
    } else {
        if (!event_loop_init())
            return false;
        event_timeout timeout = make_event_timeout(timeout_ms);
        while (task_get_state(task) == TASK_STATE_PENDING) {
            if (runtime_interrupted())
                return false;
            if (event_timeout_expired(timeout))
                return false;
            uv_run(event_loop_handle(), UV_RUN_ONCE);
            fiber_pump();
        }
    }
    value_t *result = fiber_await_task(task);
    freeval(result);
    return true;
}


} // namespace http_internal
} // namespace ski
