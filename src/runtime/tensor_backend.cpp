#include "tensor_backend.h"

#ifdef SKI_ENABLE_TENSOR_PLUGIN
#include "tensor_plugin.h"
#endif

#include <algorithm>
#include <limits>

namespace {

void fail(tensor_error *error, const char *kind, const std::string &message) {
    if (error)
        error->set(kind, message);
}

#ifdef SKI_ENABLE_TENSOR_PLUGIN
std::string logical_plugin_op(const std::string &op_name) {
    const std::size_t dot = op_name.rfind('.');
    if (dot != std::string::npos && dot < op_name.size() - 1)
        return op_name.substr(dot + 1);
    return op_name;
}
#endif

} // namespace

const std::vector<std::string> &tensor_native_backend_ops() {
    static const std::vector<std::string> ops = {
        "abs", "add", "all_close", "argmax", "argmax_axis", "argmin",
        "argmin_axis", "argsort", "astype", "atan2", "attention",
        "attention_backward", "bmm", "broadcast_to", "clamp", "concat",
        "contiguous", "conj", "conv2d_i8_scaled", "cos", "cross_entropy",
        "dequantize_symmetric", "det", "div", "dot", "eigh", "eig", "eigvals",
        "equal", "exp", "from_bytes", "from_parts", "gather", "imag",
        "inverse", "layer_norm", "lerp_assign", "log", "matmul",
        "matmul_epilogue", "matmul_i8_scaled", "max", "max_abs", "max_axis",
        "mean", "mean_axis", "min", "min_axis", "mul", "mul_add", "neg",
        "pow", "qr", "quantize_symmetric", "quantize_symmetric_axis", "rand",
        "randint", "randn", "real", "reshape", "rms_norm", "scale", "scale_add",
        "sin", "slice", "solve", "sort", "split", "sqrt", "squeeze", "sum",
        "sum_axis", "sum_squares", "svd", "tanh", "to_bytes", "top_k",
        "transpose", "unfold2d", "unsqueeze", "where", "complex_det",
        "complex_eig", "complex_eigvals", "complex_inverse", "complex_solve",
        "cholesky", "lstsq"
    };
    return ops;
}

bool tensor_native_backend_supports(const std::string &op) {
    const auto &ops = tensor_native_backend_ops();
    return std::find(ops.begin(), ops.end(), op) != ops.end() ||
           op == "copy";
}

std::vector<std::string> tensor_available_devices() {
    return {"cpu"};
}

bool tensor_device_is_available(const tensor_device_id &device, bool *available,
                                std::string *reason) {
    if (device.kind == TENSOR_DEVICE_CPU) {
        if (available)
            *available = true;
        if (reason)
            reason->clear();
        return true;
    }
    if (available)
        *available = false;
    if (reason)
        *reason = "built without SKI_ENABLE_CUDA";
    return true;
}

std::vector<tensor_backend_info> tensor_backend_providers() {
    std::vector<tensor_backend_info> result;

    tensor_backend_info native;
    native.name = "native";
    native.kind = "host";
    native.registered = true;
    native.available = true;
    native.devices = {"cpu"};
    native.ops = tensor_native_backend_ops();
    result.push_back(std::move(native));

    tensor_backend_info cuda;
    cuda.name = "cuda";
    cuda.kind = "device";
    cuda.registered = false;
    cuda.available = false;
    cuda.reason = "built without SKI_ENABLE_CUDA";
    result.push_back(std::move(cuda));

#ifdef SKI_ENABLE_TENSOR_PLUGIN
    for (const tensor_plugin_info &plugin : tensor_plugin_list()) {
        tensor_backend_info info;
        info.name = plugin.name;
        info.kind = "host";
        info.registered = true;
        info.available = true;
        info.devices = {"cpu"};
        info.ops.reserve(plugin.op_names.size());
        for (const std::string &op_name : plugin.op_names)
            info.ops.push_back(logical_plugin_op(op_name));
        std::sort(info.ops.begin(), info.ops.end());
        info.ops.erase(std::unique(info.ops.begin(), info.ops.end()),
                       info.ops.end());
        result.push_back(std::move(info));
    }
#endif
    return result;
}

bool tensor_backend_validate_device(const std::string &impl_name,
                                    const tensor_device_id &device,
                                    tensor_error *error) {
    if (impl_name.empty()) {
        fail(error, "tensor.op_invalid", "backend op name must not be empty");
        return false;
    }
    if (device.kind == TENSOR_DEVICE_CPU)
        return true;

    /* All providers available in G0 are host providers.  Device backends will
     * register their own capability set in later stages. */
    fail(error, "tensor.device_mismatch",
         "backend " + impl_name + " does not support device " +
             tensor_device_name(device));
    return false;
}
