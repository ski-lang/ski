#ifndef SKI_TENSOR_BACKEND_H_
#define SKI_TENSOR_BACKEND_H_

#include "tensor.h"

#include <string>
#include <vector>

/* Unified tensor device/backend query surface.
 *
 * Devices describe where tensor data lives ("cpu", "cuda:N").  Backend
 * providers describe implementations ("native", "cuda", or a loaded tensor
 * plugin).  This layer is deliberately independent of CUDA: when CUDA is not
 * built, the CUDA provider is reported as unavailable and devices() only
 * contains "cpu". */

struct tensor_backend_info {
    std::string name;
    std::string kind; /* "host" or "device" */
    bool registered = false;
    bool available = false;
    std::string reason;
    std::vector<std::string> devices;
    std::vector<std::string> ops;
};

const std::vector<std::string> &tensor_native_backend_ops();
bool tensor_native_backend_supports(const std::string &op);

/* Concrete devices currently usable, always including "cpu". */
std::vector<std::string> tensor_available_devices();
bool tensor_device_is_available(const tensor_device_id &device, bool *available,
                                std::string *reason);

/* All known providers: native, CUDA metadata, and loaded host-op plugins. */
std::vector<tensor_backend_info> tensor_backend_providers();

/* Validate a backend override target against the selected device. */
bool tensor_backend_validate_device(const std::string &impl_name,
                                    const tensor_device_id &device,
                                    tensor_error *error);

#endif
