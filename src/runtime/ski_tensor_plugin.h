#ifndef SKI_TENSOR_PLUGIN_H
#define SKI_TENSOR_PLUGIN_H

/*
 * Tensor extension plugin ABI, version 1.
 *
 * This ABI is intentionally independent of ski_module / ski_api.  A
 * plugin receives opaque ski_tensor handles and accesses them only through
 * the host-provided function table.  It must not link against interpreter
 * symbols or depend on the C++ tensor_storage layout.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ski_tensor_view.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SKI_TENSOR_PLUGIN_ABI_VERSION 1

#if defined(_WIN32)
#define SKI_TENSOR_PLUGIN_EXPORT __declspec(dllexport)
#else
#define SKI_TENSOR_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

typedef struct ski_tensor ski_tensor;

typedef enum ski_tensor_dtype {
    SKI_TENSOR_F32 = 0,
    SKI_TENSOR_F64 = 1,
    SKI_TENSOR_I32 = 2,
    SKI_TENSOR_I64 = 3,
    /* Interleaved [real, imag] pairs.  Appended for ABI compatibility. */
    SKI_TENSOR_C64 = 4,
    SKI_TENSOR_C128 = 5
} ski_tensor_dtype;

typedef enum ski_tensor_status {
    SKI_TENSOR_OK = 0,
    SKI_TENSOR_ERROR = 1
} ski_tensor_status;

typedef struct ski_tensor_error {
    const char *kind;
    const char *message;
} ski_tensor_error;

typedef struct ski_tensor_options {
    uint32_t size;
    bool deterministic;
    bool allow_inplace;
} ski_tensor_options;

/*
 * Host tensor access.
 *
 * Inputs are borrowed for the duration of the call.  A plugin that keeps a
 * handle beyond the call must call retain() and release() exactly once for
 * that extra reference.  Outputs created with create() are transferred to the
 * host when the op returns.
 *
 * data() is read-only.  mutable_data() is intended for outputs or explicitly
 * in-place tensors and must not be used to mutate borrowed inputs.
 */
typedef struct ski_tensor_api {
    uint32_t abi_version;
    size_t size;

    int (*dtype)(const ski_tensor *tensor);
    size_t (*rank)(const ski_tensor *tensor);
    const int64_t *(*shape)(const ski_tensor *tensor);
    const int64_t *(*strides)(const ski_tensor *tensor);

    const void *(*data)(const ski_tensor *tensor);
    void *(*mutable_data)(ski_tensor *tensor);

    /* Creates a dense tensor with one reference owned by the caller. */
    ski_tensor *(*create)(int dtype, size_t rank, const int64_t *shape,
                            ski_tensor_error *error);
    ski_tensor *(*retain)(const ski_tensor *tensor);
    void (*release)(ski_tensor *tensor);

    void (*set_error)(ski_tensor_error *error, const char *kind,
                      const char *message);

    /* Appended in a backward-compatible way (guarded by `api->size`): fills a
     * borrowed ski_tensor_view describing the input/output storage.  Returns
     * false and populates `error` on failure.  The view does not own storage
     * and is valid only while the handle lives. */
    bool (*view)(const ski_tensor *tensor, ski_tensor_view *out,
                 ski_tensor_error *error);
} ski_tensor_api;

typedef enum ski_tensor_op_flags {
    SKI_TENSOR_OP_DETERMINISTIC = 1U << 0,
    SKI_TENSOR_OP_THREAD_SAFE = 1U << 1,
    SKI_TENSOR_OP_IN_PLACE = 1U << 2
} ski_tensor_op_flags;

typedef ski_tensor_status (*ski_tensor_op_fn)(
    const ski_tensor_api *api,
    const ski_tensor *const *inputs,
    size_t input_count,
    const ski_tensor_options *options,
    ski_tensor **outputs,
    size_t output_count,
    void *user_data,
    ski_tensor_error *error);

typedef struct ski_tensor_op {
    const char *name;
    uint32_t version;
    uint32_t flags;
    size_t input_count;
    size_t output_count;
    ski_tensor_op_fn call;
    void *user_data;
} ski_tensor_op;

typedef ski_tensor_status (*ski_tensor_plugin_init_fn)(
    const ski_tensor_api *api,
    ski_tensor_error *error);

typedef struct ski_tensor_plugin {
    uint32_t abi_version;
    size_t size;
    const char *name;
    const ski_tensor_op *ops;
    size_t op_count;
    ski_tensor_plugin_init_fn init;
    void (*fini)(void);
} ski_tensor_plugin;

/* Dynamic plugins export exactly this symbol. */
SKI_TENSOR_PLUGIN_EXPORT const ski_tensor_plugin *
ski_tensor_plugin_descriptor(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif
