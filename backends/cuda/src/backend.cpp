#include "ski_cuda_backend.h"

namespace {

const ski_cuda_backend_desc g_descriptor = {
    SKI_CUDA_BACKEND_ABI_VERSION,
    static_cast<uint32_t>(sizeof(ski_cuda_backend_desc)),
    0u,
    0u,
    "cuda",
};

} // namespace

extern "C" SKI_CUDA_BACKEND_EXPORT const ski_cuda_backend_desc *
ski_cuda_backend_descriptor(void) {
    return &g_descriptor;
}
