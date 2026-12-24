#include "ski_device_backend.h"

namespace {

const ski_device_backend_desc g_descriptor = {
    SKI_DEVICE_BACKEND_ABI_VERSION,
    static_cast<uint32_t>(sizeof(ski_device_backend_desc)),
    0u,
    0u,
    "cuda",
};

} // namespace

extern "C" SKI_DEVICE_BACKEND_EXPORT const ski_device_backend_desc *
ski_device_backend_descriptor(void) {
    return &g_descriptor;
}
