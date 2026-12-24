#ifndef SKI_DEVICE_BACKEND_H_
#define SKI_DEVICE_BACKEND_H_

#include <stddef.h>
#include <stdint.h>

#include "ski_tensor_view.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SKI_DEVICE_BACKEND_ABI_VERSION 1u

#ifdef _WIN32
#define SKI_DEVICE_BACKEND_EXPORT __declspec(dllexport)
#else
#define SKI_DEVICE_BACKEND_EXPORT __attribute__((visibility("default")))
#endif

typedef enum ski_device_status {
    SKI_DEVICE_OK = 0,
    SKI_DEVICE_ERROR = 1,
    SKI_DEVICE_UNSUPPORTED = 2,
    SKI_DEVICE_UNAVAILABLE = 3,
    SKI_DEVICE_OUT_OF_MEMORY = 4
} ski_device_status;

/* Minimal handshake shared by the host loader and every device backend DLL
 * (CUDA, Metal, HIP, ...).  The backend-specific implementation is selected
 * by `name` ("cuda", "metal", "hip", ...).  The host only relies on
 * abi_version, struct_size, name and the descriptor function; operation
 * function tables are added append-only in later stages. */
typedef struct ski_device_backend_desc {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t capabilities;
    uint32_t device_count;
    const char *name;
} ski_device_backend_desc;

SKI_DEVICE_BACKEND_EXPORT const ski_device_backend_desc *
ski_device_backend_descriptor(void);

#ifdef __cplusplus
}
#endif

#endif
