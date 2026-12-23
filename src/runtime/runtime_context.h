#ifndef SKI_RUNTIME_CONTEXT_H
#define SKI_RUNTIME_CONTEXT_H

#include "ski_module.h"
#include "valuetype.h"

#include <utility>
#include <vector>

/*
 * Internal runtime boundary.  The interpreter/native frontend installs the
 * callbacks; builtins only see this small interface, never eval.h.
 */
struct ski_context {
    struct value_t *(*call)(struct value_t *callee,
                            std::vector<struct value_t *> args);
    struct value_t *(*call_builtin)(
        int functype, const std::vector<struct value_t *> &args);
    /* Internal raw async entry used by compiler-recognized direct builtin
     * calls; bypasses the public fiber guard/await wrapper. */
    struct value_t *(*call_builtin_raw)(
        int functype, const std::vector<struct value_t *> &args) = nullptr;
    void (*error)(const char *message);
    /* Optional background work (for example queued FFI callbacks) drained
     * while the interpreter pumps the event loop. */
    void (*drain_background)() = nullptr;

    /* ABI v2 native task hooks.  Installed by ski::native_async::install().
     * `drain_native_tasks` is separate from `drain_background` so the FFI
     * callback drain is not replaced.  v5 renamed `call_task` to
     * `call_async` in the public ski_api table. */
    void (*drain_native_tasks)() = nullptr;
    struct value_t *(*call_async)(ski_task_work_fn work,
                                  ski_task_finish_fn finish,
                                  ski_task_destroy_fn destroy,
                                  void *data) = nullptr;
    bool (*task_cancelled)(struct value_t *task) = nullptr;

    /* ABI v4 posted callbacks.  `post_callback` is thread-safe and may be
     * called from native task workers; it queues values for the owner thread.
     * Installed by ski::native_async::install() alongside the task hooks. */
    ski_post_id (*post_callback)(ski_context *ctx,
                                   const struct value_t *callee,
                                   const struct value_t *const *args,
                                   size_t argc) = nullptr;
    bool (*cancel_post_callback)(ski_context *ctx, ski_post_id id) = nullptr;
};

struct ski_context *ski_context_current();
void ski_context_set(struct ski_context *ctx);

/* Builtin container method lookup.  The interpreter registers the resolver;
 * value_runtime calls it without depending on the builtin registry. */
typedef int (*ski_builtin_method_resolver)(int receiver, const char *name);
void ski_context_set_builtin_method_resolver(
    ski_builtin_method_resolver resolver);
/* Builtin id for a container receiver and method name, or -1. */
int ski_context_builtin_method_id(int receiver, const char *name);

inline struct value_t *ski_call_function(
    struct value_t *callee, std::vector<struct value_t *> args) {
    struct ski_context *ctx = ski_context_current();
    if (!ctx || !ctx->call)
        return NULL;
    return ctx->call(callee, std::move(args));
}

#endif
