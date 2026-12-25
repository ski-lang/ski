#ifndef SKI_MODULE_H
#define SKI_MODULE_H

/*
 * Ski native module ABI, version 5.
 *
 * This header is pure C and is the only contract between the host and a
 * native module.  Modules never link against runtime symbols: the host
 * passes a `ski_api` table to `ski_module::init`, and the module stores
 * it.  Values are opaque handles owned by the host; modules create and read
 * them only through the API table.
 *
 * The table is append-only within a major ABI: v1 added
 * new_list/new_dict/as_userdata, v2 added call_task/task_cancelled, v3 added
 * new_string_len, and v4 added post_callback/cancel_post_callback.  v5
 * renamed call_task to call_async in place and requires modules to recompile
 * against this header.  Check `size` before using a field that may not exist
 * in an older host.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SKI_MODULE_ABI_VERSION 5

#if defined(_WIN32)
#define SKI_MODULE_EXPORT __declspec(dllexport)
#else
#define SKI_MODULE_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ski_context ski_context; /* opaque, host-owned */

/* Core handles shared with ski_engine.h: either header can be included
 * alone.  Keep both definitions identical. */
#ifndef SKI_CORE_TYPES_DEFINED
#define SKI_CORE_TYPES_DEFINED
typedef struct ski_value ski_value;     /* opaque, host-owned value */

typedef enum ski_status {
    SKI_OK = 0,
    SKI_ERROR = 1
} ski_status;
#endif

typedef void (*ski_visit_fn)(void *ctx, const ski_value *value);

/*
 * A native type exposed through userdata values.  `get_field` and
 * `set_field` implement `value.field` on the script side; `visit_children`
 * lets the garbage collector see script values owned by `data`.
 */
typedef struct ski_native_type {
    const char *name;

    /* The returned string is copied by the host and must stay valid until
     * the next call for the same value. */
    const char *(*describe)(void *data);

    /* Called when the last reference to the userdata is released.  Required
     * whenever the userdata payload is non-null: the host never frees raw
     * module payload pointers directly, only through this callback. */
    void (*destroy)(void *data);

    /* Report errors through api->error and return NULL / SKI_ERROR. */
    ski_value *(*get_field)(ski_context *ctx, void *data,
                              const char *name);
    ski_status (*set_field)(ski_context *ctx, void *data,
                              const char *name, const ski_value *value);

    void (*visit_children)(void *data, void *ctx, ski_visit_fn fn);
} ski_native_type;

/*
 * Native function signature.  Arguments are borrowed for the duration of the
 * call.  On success the function stores a newly created value in *result and
 * transfers ownership to the host.  On failure it calls api->error and
 * returns SKI_ERROR; *result is ignored.
 */
typedef ski_status (*ski_native_fn)(
    ski_context *ctx,
    const ski_value *const *args,
    size_t argc,
    ski_value **result);

typedef struct ski_function {
    const char *name;
    ski_native_fn call;
} ski_function;

typedef enum ski_constant_kind {
    SKI_CONST_INT,
    SKI_CONST_FLOAT,
    SKI_CONST_STRING,
    SKI_CONST_BOOL,
    SKI_CONST_NULL
} ski_constant_kind;

typedef struct ski_constant {
    const char *name;
    ski_constant_kind kind;
    union {
        int64_t i;
        double f;
        const char *s;
        bool b;
    } value;
} ski_constant;

/* ABI v2 async task callbacks.  See `ski_api::call_async` below. */
typedef void (*ski_task_work_fn)(void *data);
typedef ski_value *(*ski_task_finish_fn)(ski_context *ctx, void *data);
typedef void (*ski_task_destroy_fn)(void *data);

/* ABI v4 posted-callback identifier.  Zero is never a valid id. */
typedef uint64_t ski_post_id;

/*
 * Value API.  Within a major ABI the table is append-only: new entries are
 * added at the end.  v5 is an explicit source break that renames the v2
 * call_task field to call_async in place.
 */
typedef struct ski_api {
    uint32_t abi_version;
    size_t size; /* sizeof(ski_api) for the host build */

    /* ---- errors ---- */
    ski_status (*error)(ski_context *ctx, const char *kind,
                          const char *message);

    /* ---- inspection ---- */
    bool (*is_null)(const ski_value *value);
    bool (*as_bool)(const ski_value *value, bool *out);
    bool (*as_int)(const ski_value *value, int64_t *out);
    bool (*as_float)(const ski_value *value, double *out);
    const char *(*as_string)(const ski_value *value);   /* borrowed */
    const void *(*as_bytes)(const ski_value *value,
                            size_t *len);                 /* borrowed */

    /* ---- construction (result owned by the module until returned) ---- */
    ski_value *(*new_null)(ski_context *ctx);
    ski_value *(*new_bool)(ski_context *ctx, bool value);
    ski_value *(*new_int)(ski_context *ctx, int64_t value);
    ski_value *(*new_float)(ski_context *ctx, double value);
    ski_value *(*new_string)(ski_context *ctx, const char *value);
    ski_value *(*new_bytes)(ski_context *ctx, const void *data,
                              size_t len);
    /* If `data` is non-null, `type->destroy` must also be non-null; ownership
     * stays with the module and is reclaimed only via that callback. */
    ski_value *(*new_userdata)(ski_context *ctx,
                                 const ski_native_type *type, void *data);

    /* ---- containers ---- */
    size_t (*list_len)(const ski_value *value);
    ski_value *(*list_get)(const ski_value *value, size_t index);
    bool (*list_push)(ski_context *ctx, ski_value *list,
                      ski_value *value); /* transfers value */
    size_t (*dict_len)(const ski_value *value);
    ski_value *(*dict_get)(const ski_value *value, const char *key);
    bool (*dict_set)(ski_context *ctx, ski_value *dict, const char *key,
                     ski_value *value); /* transfers value */

    /* ---- lifetime and calls ---- */
    ski_value *(*dup_value)(ski_context *ctx, const ski_value *value);
    void (*free_value)(ski_context *ctx, ski_value *value);
    /* Returns an owned value; the module must call free_value when done. */
    ski_value *(*call)(ski_context *ctx, const ski_value *callee,
                         const ski_value *const *args, size_t argc);

    /*
     * Added after the initial v1 table.  Modules compiled against this header
     * may use them; check `size` before using fields past the original call
     * entry when loading into an older host.
     */
    ski_value *(*new_list)(ski_context *ctx);
    ski_value *(*new_dict)(ski_context *ctx);
    /* `type` must be non-null; on success stores the module payload. */
    bool (*as_userdata)(const ski_value *value,
                        const ski_native_type *type, void **data);

    /*
     * ABI v2: asynchronous exports.  Renamed from call_task in v5.
     *
     * `work` runs on a worker thread and must not call any ski_api function
     * (the value API is not thread-safe).  When it returns, `finish` runs on
     * the owner thread; its result completes a standard Ski task, which the
     * script can wait on with `task.wait()` or `std.task.wait`.  `destroy`
     * releases `data` on the owner thread; it must be non-null whenever `data`
     * is non-null.  The host never frees `data` directly.
     *
     * `task_cancelled` is safe to poll from the worker thread.
     */
    ski_value *(*call_async)(ski_context *ctx, ski_task_work_fn work,
                               ski_task_finish_fn finish,
                               ski_task_destroy_fn destroy, void *data);
    bool (*task_cancelled)(ski_context *ctx, ski_value *task);

    /*
     * ABI v3: length-aware string construction.  Builds a string from an
     * explicit (data, len) buffer, so the input need not be NUL-terminated and
     * embedded NUL bytes are stored in the value's buffer.  Note that script
     * string operations still use UTF-8/NUL-terminated semantics; use bytes
     * values for arbitrary binary data.  Check `size` before using this field
     * on older hosts.
     */
    ski_value *(*new_string_len)(ski_context *ctx, const char *data,
                                   size_t len);

    /*
     * ABI v4: owner-thread callback delivery from worker threads.
     *
     * `post_callback` is safe to call from any thread, including a `call_async`
     * worker.  It copies `callee` and `args` and queues them for execution on
     * the owner thread; the caller keeps ownership of its handles and may free
     * them as soon as this function returns.  The callback may then use the
     * value API normally.  Returns a non-zero id, or zero on failure.
     *
     * `cancel_post_callback` removes a not-yet-executed callback.  It returns
     * true when the callback was removed; false means it already ran, was
     * cancelled, or the id is unknown.  Cancellation is safe from any thread;
     * queued values are always released on the owner thread.
     *
     * Callbacks are drained while the script pumps its event loop.  A callback
     * that is still pending when the interpreter shuts down is discarded.
     * When posted from a `call_async` worker, the plugin library is kept loaded
     * until the callback has executed; posts from other threads must keep the
     * module loaded themselves.  Check `size` before using these fields on
     * older hosts.
     */
    ski_post_id (*post_callback)(ski_context *ctx,
                                   const ski_value *callee,
                                   const ski_value *const *args,
                                   size_t argc);
    bool (*cancel_post_callback)(ski_context *ctx, ski_post_id id);
} ski_api;

typedef struct ski_module {
    uint32_t abi_version;

    /* Suggested import path, for example "example.math".  The host owns the
     * internal registry key; modules never declare one. */
    const char *name;

    /* Called once, on first import.  Must not retain `ctx`. */
    ski_status (*init)(ski_context *ctx, const ski_api *api);

    /* Called before a dynamically loaded module is unloaded. */
    void (*fini)(ski_context *ctx);

    const ski_function *functions;
    size_t function_count;

    const ski_native_type *const *types;
    size_t type_count;

    const ski_constant *constants;
    size_t constant_count;
} ski_module;

/* Dynamic modules export exactly this symbol. */
SKI_MODULE_EXPORT const ski_module *ski_module_descriptor(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif
