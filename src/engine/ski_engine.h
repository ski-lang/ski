#ifndef SKI_ENGINE_H
#define SKI_ENGINE_H

#include <stddef.h>
#include <stdint.h>

/* Minimal core handles: ski_engine.h is self-contained (one header for the
 * embedding API).  The same definitions live in ski_module.h behind the
 * shared guard. */
#ifndef SKI_CORE_TYPES_DEFINED
#define SKI_CORE_TYPES_DEFINED
typedef struct ski_value ski_value; /* opaque, host-owned value */

typedef enum ski_status {
    SKI_OK = 0,
    SKI_ERROR = 1
} ski_status;
#endif

/* Export decoration for the embedding API.  A static consumer needs nothing;
 * a shared library build defines SKI_ENGINE_BUILD (export) and its users
 * define SKI_ENGINE_SHARED (import on Windows). */
#if defined(_WIN32)
#  if defined(SKI_ENGINE_BUILD)
#    define SKI_ENGINE_API __declspec(dllexport)
#  elif defined(SKI_ENGINE_SHARED)
#    define SKI_ENGINE_API __declspec(dllimport)
#  else
#    define SKI_ENGINE_API
#  endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#  define SKI_ENGINE_API __attribute__((visibility("default")))
#else
#  define SKI_ENGINE_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Embedding API.
 *
 * An engine owns one interpreter instance: a global scope, the default `std`
 * namespace, parser state and runtime hooks.  Create it, run script files
 * (optionally calling a fixed entry function with host callbacks), then free
 * it.  All calls for one engine must happen on the thread that created it.
 * A process may create one engine at a time per thread.
 *
 * Values returned by this API are owned by the caller and must be released
 * with ski_engine_value_free() before the engine is freed.  Argument values
 * are borrowed for the duration of the call.  Do not mix values between
 * engines.
 */

typedef struct ski_engine ski_engine;

typedef struct ski_engine_config {
    /* Must be sizeof(ski_engine_config) for this build. */
    size_t size;
    void *userdata;
    /* Optional error observer, called on the thread that reports the error. */
    void (*error)(void *userdata, const char *kind, const char *message);
    /* 0 = off, 1 = loose, 2 = warn, 3 = strict; other values use warn. */
    int typecheck;
    /* Source name used for diagnostics; NULL means "<engine>". */
    const char *source_name;
    /* Entry source path.  Relative imports resolve from its directory.
     * NULL or "" uses the current working directory. */
    const char *source_path;
    /* Extra package search roots, in addition to the source directory. */
    const char *const *package_paths;
    size_t package_path_count;
} ski_engine_config;

/* Fill a config with defaults.  Call this before overriding fields. */
SKI_ENGINE_API void ski_engine_config_init(ski_engine_config *config);

/* Metadata of the image compiled into an embedded engine library. */
#define SKI_ENGINE_IMAGE_INFO_VERSION 1u

typedef struct ski_engine_image_info {
    /* Caller initializes this to sizeof(ski_engine_image_info). */
    size_t size;
    uint32_t version;             /* SKI_ENGINE_IMAGE_INFO_VERSION */
    uint32_t format_version;      /* .skie format_version */
    uint32_t runtime_abi_hash;
    uint32_t bytecode_ir_codec_version;
    uint32_t std_fingerprint;
    uint32_t profile;             /* 0 = embed, 1 = app, 2 = full */
    uint32_t level;               /* 0 = bytecode, 1 = native */
    uint32_t reserved;
    uint64_t build_id;
    const char *default_entry;    /* NULL when the library has no default */
    const char *source_name;      /* NULL when unavailable */
} ski_engine_image_info;

/* Create an engine.  Returns NULL when the configuration is invalid, another
 * engine already exists on this thread, or setup fails. */
SKI_ENGINE_API ski_engine *ski_engine_new(const ski_engine_config *config);
SKI_ENGINE_API void ski_engine_free(ski_engine *engine);

/* Last error recorded by a failed call.  Kind and message stay valid until
 * the next call on the same engine. */
SKI_ENGINE_API const char *ski_engine_last_error_kind(const ski_engine *engine);
SKI_ENGINE_API const char *ski_engine_last_error_message(
    const ski_engine *engine);

SKI_ENGINE_API void ski_engine_value_free(ski_engine *engine,
                                         ski_value *value);
SKI_ENGINE_API ski_value *ski_engine_value_dup(ski_engine *engine,
                                               const ski_value *value);

SKI_ENGINE_API ski_value *ski_engine_null(ski_engine *engine);
SKI_ENGINE_API ski_value *ski_engine_bool(ski_engine *engine, int value);
SKI_ENGINE_API ski_value *ski_engine_int(ski_engine *engine, int64_t value);
SKI_ENGINE_API ski_value *ski_engine_float(ski_engine *engine, double value);
SKI_ENGINE_API ski_value *ski_engine_string(ski_engine *engine,
                                           const char *value);
SKI_ENGINE_API ski_value *ski_engine_bytes(ski_engine *engine,
                                          const void *data, size_t len);
SKI_ENGINE_API ski_value *ski_engine_list(ski_engine *engine);
SKI_ENGINE_API ski_value *ski_engine_dict(ski_engine *engine);

SKI_ENGINE_API int ski_engine_is_null(const ski_value *value);
SKI_ENGINE_API int ski_engine_as_bool(const ski_value *value, int *out);
SKI_ENGINE_API int ski_engine_as_int(const ski_value *value, int64_t *out);
SKI_ENGINE_API int ski_engine_as_float(const ski_value *value, double *out);
/* Returned strings stay valid while `value` is alive. */
SKI_ENGINE_API const char *ski_engine_as_string(const ski_value *value);
SKI_ENGINE_API const void *ski_engine_as_bytes(const ski_value *value,
                                              size_t *len);

SKI_ENGINE_API size_t ski_engine_list_len(const ski_value *value);
SKI_ENGINE_API ski_value *ski_engine_list_get(ski_engine *engine,
                                             const ski_value *list,
                                             size_t index);
/* Transfers ownership of `item` to the list. */
SKI_ENGINE_API int ski_engine_list_push(ski_engine *engine, ski_value *list,
                                       ski_value *item);

SKI_ENGINE_API size_t ski_engine_dict_len(const ski_value *value);
SKI_ENGINE_API ski_value *ski_engine_dict_get(ski_engine *engine,
                                             const ski_value *dict,
                                             const char *key);
/* Transfers ownership of `value` to the dict. */
SKI_ENGINE_API int ski_engine_dict_set(ski_engine *engine, ski_value *dict,
                                      const char *key, ski_value *value);

/*
 * Host value mapping (not every Ski type has a dedicated C constructor):
 *
 *   C                        Ski
 *   ---------------------------------------------------------------
 *   (no value) / NULL        null
 *   int (non-zero)           bool          ski_engine_bool
 *   int64_t                  int
 *   double                   float
 *   const char *             string        UTF-8, NUL terminated
 *   const void * + len       bytes         buffers, including text slices
 *   ski_value *              any Ski value; opaque, engine-owned
 *
 * Lists and dicts are built with ski_engine_list / ski_engine_dict and the
 * push/set functions.  Structs, enums, tensors, errors and callables have no
 * C constructor: pass them as opaque ski_value handles (from globals,
 * callback arguments or results) or model them with dicts and lists.
 */

/*
 * Host callbacks.
 *
 * A host function is script-callable code backed by the host.  Exactly one of
 * `call` (synchronous) or `submit` (asynchronous) must be set.
 *
 * Synchronous: `call` runs on the engine thread; arguments are borrowed for
 * the call and the returned value is owned by the script.  Returning NULL
 * reports an error (see ski_engine_set_error).
 *
 * Script-facing convention: interfaces that produce a result use the `*_async`
 * suffix and are backed by `submit` (scripts use launch/await); one-way
 * fire-and-forget interfaces use the `post_*` prefix and are backed by a
 * synchronous `call` that copies arguments, enqueues work and returns
 * immediately without creating a task.  `post_*` call failures are reported
 * synchronously; failures after enqueue are not delivered to the script.
 *
 * Asynchronous: the engine creates a pending task and passes its id to
 * `submit`; the script receives the task value.  The host completes it later
 * with ski_engine_task_post (from any thread).  Returning 0 from `submit`
 * fails the task immediately.
 *
 * Callbacks must not throw, must not block the engine, and must not call back
 * into ski_engine_run_file.
 */
typedef ski_value *(*ski_host_fn)(void *userdata, ski_engine *engine,
                                  const ski_value *const *args, size_t argc);

typedef struct ski_host_function {
    /* Script-side member name.  Dots nest dictionaries: "task.io_submit"
     * becomes host["task"]["io_submit"]. */
    const char *name;
    void *userdata;
    /* Called when the native value is collected, or NULL. */
    void (*finalize)(void *);

    ski_value *(*call)(void *userdata, ski_engine *engine,
                       const ski_value *const *args, size_t argc);
    int (*submit)(void *userdata, ski_engine *engine,
                  const ski_value *const *args, size_t argc,
                  uint64_t task_id);
} ski_host_function;

/* One callable value from a host function description. */
SKI_ENGINE_API ski_value *ski_engine_native(
    ski_engine *engine, const ski_host_function *function);

/* A dictionary of host functions, nested by dotted name. */
SKI_ENGINE_API ski_value *ski_engine_host_context(
    ski_engine *engine, const ski_host_function *functions,
    size_t function_count);

/* Bind a global name.  The engine takes ownership of `value` on success; on
 * failure the caller keeps it. */
SKI_ENGINE_API int ski_engine_set_global(ski_engine *engine,
                                        const char *name, ski_value *value);

/* From a host callback: describe the failure that a NULL return means. */
SKI_ENGINE_API void ski_engine_set_error(ski_engine *engine,
                                        const char *kind,
                                        const char *message);

/*
 * Asynchronous work.  Values are only touched on the engine thread: the post
 * queue copies `callee` / `args` when posting and releases them when the
 * callback runs or is cancelled.  `ski_engine_run_pending` drains queued
 * callbacks and ready fibers when the host is idle (engine thread).
 *
 * `ski_engine_post` / `ski_engine_cancel_post` are low-level engine callback
 * delivery; they are distinct from the script-facing `post_*` convention,
 * which is implemented by a synchronous host callback that only enqueues data.
 */
/* Create a pending task value and return its id (0 on failure). */
SKI_ENGINE_API uint64_t ski_engine_task_new(ski_engine *engine,
                                           ski_value **task);
/* Complete a task from any thread.  The engine takes ownership of `result`. */
SKI_ENGINE_API int ski_engine_task_post(ski_engine *engine,
                                       uint64_t task_id, ski_value *result);
/* Queue a callback call on the engine thread; returns its id (0 on failure).
 * The caller keeps ownership of `callee` and `args`. */
SKI_ENGINE_API uint64_t ski_engine_post(ski_engine *engine,
                                       ski_value *callee, ski_value **args,
                                       size_t argc);
/* Cancel a callback that has not run yet. */
SKI_ENGINE_API int ski_engine_cancel_post(ski_engine *engine, uint64_t id);
SKI_ENGINE_API void ski_engine_run_pending(ski_engine *engine);

/*
 * Run a script file, then call `entry` (a global function) with the host
 * context dictionary built from `functions` as its single argument.  `entry`
 * may be NULL to only execute the file.  `result` receives the entry's return
 * value when the entry is called, or the file's last value otherwise.
 */
SKI_ENGINE_API ski_status ski_engine_run_file(
    ski_engine *engine, const char *path, const char *entry,
    const ski_host_function *functions, size_t function_count,
    ski_value **result);

/* Run an entry of the .skie image compiled into this engine library.  `entry`
 * is NULL or empty to use the image/default entry. */
SKI_ENGINE_API ski_status ski_engine_run_entry(
    ski_engine *engine, const char *entry,
    const ski_host_function *functions, size_t function_count,
    ski_value **result);

/* Query the compiled-in image metadata.  Returns 1 on success, 0 on failure. */
SKI_ENGINE_API int ski_engine_embed_info(
    const ski_engine *engine, ski_engine_image_info *out);

#ifdef __cplusplus
}
#endif

#endif
