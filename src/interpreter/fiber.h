#ifndef SKI_FIBER_H
#define SKI_FIBER_H

#include "task.h"
#include "valuetype.h"

#include <functional>
#include <vector>

struct generator;
using generator_ptr = std::shared_ptr<generator>;

bool fiber_available();
bool fiber_in_fiber();
task_ptr fiber_current_task();
task_ptr fiber_start_async(std::function<value_t *()> body,
                           const task_ptr &parent = nullptr,
                           bool observed = false);
/* `launch callee(args)`: start a fiber running the call and return a task.
 * Explicit type arguments of `callee[int](...)` travel with the call. */
value_t *fiber_launch_value(
    value_t *callee, std::vector<value_t *> args, bool observed = false,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args =
        {});
value_t *fiber_await_task(const task_ptr &task);
bool fiber_wait_for(std::function<bool()> ready, long long timeout_ms);
value_t *fiber_yield_value(value_t *value);

generator_ptr generator_create(std::function<value_t *()> body);
value_t *new_generator_value(generator_ptr generator);
/*
 * Register values that the generator body keeps in C++ state (lazy
 * iterator arguments, generator parameters).  The generator takes its own
 * reference and releases it on destruction, so the values stay reachable
 * for as long as the generator value is alive.
 */
void generator_attach_roots(const generator_ptr &generator,
                            const std::vector<value_t *> &values);
bool get_generator_value(value_t *value, generator_ptr &generator);
bool generator_next_value(const generator_ptr &generator,
                          value_t *send_value,
                          value_t *&value, bool &done);
bool generator_close(const generator_ptr &generator);
bool generator_done(const generator_ptr &generator);
bool fiber_is_generator(value_t *value);

void fiber_pump();
void fiber_disable_generator_warnings();
void fiber_shutdown();
/* Stack pool counters for diagnostics and tests. */
void fiber_stack_pool_stats(size_t &allocated, size_t &reused,
                            size_t &pooled);

#endif
