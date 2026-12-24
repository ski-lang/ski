#ifndef SKI_TENSOR_VIEW_H_
#define SKI_TENSOR_VIEW_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SKI_TENSOR_VIEW_ABI_VERSION 1u
#define SKI_TENSOR_VIEW_MAX_RANK 8u

enum ski_tensor_view_flags {
    /* The backing buffer must not be written. */
    SKI_TENSOR_VIEW_FLAG_READONLY = 1u << 0,
    /* `data` is a host pointer valid while the owning tensor lives; absent
     * for device buffers (host observation must sync/transfer explicitly). */
    SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE = 1u << 1,
    /* Logical row-major layout is contiguous (no padding between elements). */
    SKI_TENSOR_VIEW_FLAG_CONTIGUOUS = 1u << 2,
    /* dtype is complex64 / complex128 (interleaved [real, imag]). */
    SKI_TENSOR_VIEW_FLAG_COMPLEX = 1u << 3
};

/* Borrowed, non-owning view of a tensor storage passed across plugin and
 * device-backend C ABI boundaries.
 *
 * Ownership / lifetime:
 * - the view owns nothing; the caller must keep the source tensor/storage
 *   alive for as long as the view or its `data` / `provider` / `buffer_handle`
 *   pointers are read;
 * - `data` is the host pointer when HOST_ACCESSIBLE is set, otherwise an
 *   opaque device pointer (or null).  Reading a device buffer through host
 *   memory is never implicit; transfer or synchronize first;
 * - `provider` is a borrowed provider name ("cpu", "cuda", ...);
 * - `buffer_handle` is an opaque non-owning buffer identity usable by a
 *   device backend to recognize shared storage, not a C++ pointer contract.
 *
 * Field conventions:
 * - `dtype` uses the runtime tensor_dtype numeric values (append-only);
 * - `shape` / `strides` are in elements (row-major logical layout);
 * - `offset` / `nbytes` are in bytes;
 * - `device_index` is 0 for cpu or the concrete provider device index;
 * - a view without READONLY is writable only if the owner also owns the
 *   storage exclusively; readers must not assume mutability from the flag
 *   alone (COW values detach on write).
 */
typedef struct ski_tensor_view {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t dtype;
    uint32_t rank;
    uint64_t shape[SKI_TENSOR_VIEW_MAX_RANK];
    uint64_t strides[SKI_TENSOR_VIEW_MAX_RANK];
    uint64_t offset;
    uint64_t nbytes;
    const char *provider;
    int32_t device_index;
    uint32_t flags;
    void *data;
    void *buffer_handle;
} ski_tensor_view;

#ifdef __cplusplus
}
#endif

#endif
