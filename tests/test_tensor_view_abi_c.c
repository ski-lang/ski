/* Compile-time/runtime layout probe for the pure C tensor view ABI. */
#include "ski_device_backend.h"
#include "ski_tensor_view.h"

#include <stddef.h>
#include <stdint.h>

typedef struct ski_tensor_view_abi_layout {
    uint64_t size;
    uint64_t align;
    uint64_t abi_version;
    uint64_t struct_size;
    uint64_t dtype;
    uint64_t rank;
    uint64_t shape;
    uint64_t strides;
    uint64_t offset;
    uint64_t nbytes;
    uint64_t provider;
    uint64_t device_index;
    uint64_t flags;
    uint64_t data;
    uint64_t buffer_handle;
    uint64_t max_rank;
    uint64_t view_abi_version;
} ski_tensor_view_abi_layout;

ski_tensor_view_abi_layout ski_tensor_view_c_layout(void) {
    ski_tensor_view_abi_layout layout;
    layout.size = (uint64_t)sizeof(ski_tensor_view);
    layout.align = (uint64_t)_Alignof(ski_tensor_view);
    layout.abi_version = (uint64_t)offsetof(ski_tensor_view, abi_version);
    layout.struct_size = (uint64_t)offsetof(ski_tensor_view, struct_size);
    layout.dtype = (uint64_t)offsetof(ski_tensor_view, dtype);
    layout.rank = (uint64_t)offsetof(ski_tensor_view, rank);
    layout.shape = (uint64_t)offsetof(ski_tensor_view, shape);
    layout.strides = (uint64_t)offsetof(ski_tensor_view, strides);
    layout.offset = (uint64_t)offsetof(ski_tensor_view, offset);
    layout.nbytes = (uint64_t)offsetof(ski_tensor_view, nbytes);
    layout.provider = (uint64_t)offsetof(ski_tensor_view, provider);
    layout.device_index = (uint64_t)offsetof(ski_tensor_view, device_index);
    layout.flags = (uint64_t)offsetof(ski_tensor_view, flags);
    layout.data = (uint64_t)offsetof(ski_tensor_view, data);
    layout.buffer_handle = (uint64_t)offsetof(ski_tensor_view, buffer_handle);
    layout.max_rank = (uint64_t)SKI_TENSOR_VIEW_MAX_RANK;
    layout.view_abi_version = (uint64_t)SKI_TENSOR_VIEW_ABI_VERSION;
    return layout;
}

/* The shared header must stay valid C and keep the device backend descriptor
 * layout reachable from C. */
int ski_device_backend_c_header_check(void) {
    ski_device_backend_desc desc;
    desc.abi_version = SKI_DEVICE_BACKEND_ABI_VERSION;
    desc.struct_size = (uint32_t)sizeof(ski_device_backend_desc);
    desc.capabilities = 0;
    desc.device_count = 0;
    desc.name = "cpu";
    return desc.struct_size == sizeof(ski_device_backend_desc) ? 0 : 1;
}
