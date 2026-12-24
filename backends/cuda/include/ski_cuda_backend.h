#ifndef SKI_CUDA_BACKEND_H_
#define SKI_CUDA_BACKEND_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SKI_CUDA_BACKEND_ABI_VERSION 1u

#ifdef _WIN32
#define SKI_CUDA_BACKEND_EXPORT __declspec(dllexport)
#else
#define SKI_CUDA_BACKEND_EXPORT __attribute__((visibility("default")))
#endif

typedef enum ski_cuda_status {
    SKI_CUDA_OK = 0,
    SKI_CUDA_ERROR = 1,
    SKI_CUDA_UNSUPPORTED = 2,
    SKI_CUDA_DEVICE_UNAVAILABLE = 3,
    SKI_CUDA_OUT_OF_MEMORY = 4
} ski_cuda_status;

/* Minimal handshake shared by the host loader and the CUDA backend DLL.
 * The host only relies on abi_version, struct_size and the descriptor
 * function; function tables are added append-only in later stages. */
typedef struct ski_cuda_backend_desc {
    uint32_t abi_version;
    uint32_t struct_size;
    uint32_t capabilities;
    uint32_t device_count;
    const char *name;
} ski_cuda_backend_desc;

SKI_CUDA_BACKEND_EXPORT const ski_cuda_backend_desc *
ski_cuda_backend_descriptor(void);

#ifdef __cplusplus
}
#endif

#endif
