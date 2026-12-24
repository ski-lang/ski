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

struct known_device_provider {
    const char *name;
    bool registered;
    bool available;
    const char *reason;
    std::vector<std::string> devices;
};

/* Device provider metadata known to the host.  Later stages register loaded
 * device backends here; storage and device-string parsing stay provider
 * agnostic. */
const std::vector<known_device_provider> &known_device_providers() {
    static const std::vector<known_device_provider> providers = {
        {"cuda", false, false, "built without SKI_ENABLE_CUDA", {}},
    };
    return providers;
}

const known_device_provider *find_known_provider(
    const std::string &name) {
    for (const known_device_provider &provider : known_device_providers()) {
        if (name == provider.name)
            return &provider;
    }
    return nullptr;
}

bool device_provider_known(const std::string &name) {
    return name == "cpu" || find_known_provider(name) != nullptr;
}

bool parse_device_index(const std::string &text, const std::string &suffix,
                        int *out, tensor_error *error) {
    if (suffix.empty()) {
        fail(error, "tensor.invalid_device",
             "invalid tensor device: " + text);
        return false;
    }
    long long value = 0;
    for (char ch : suffix) {
        if (ch < '0' || ch > '9') {
            fail(error, "tensor.invalid_device",
                 "invalid tensor device: " + text);
            return false;
        }
        const int digit = ch - '0';
        if (value > (std::numeric_limits<int>::max() - digit) / 10) {
            fail(error, "tensor.invalid_device",
                 "tensor device index is out of range: " + text);
            return false;
        }
        value = value * 10 + digit;
    }
    if (suffix.size() > 1 && suffix[0] == '0') {
        fail(error, "tensor.invalid_device",
             "invalid tensor device: " + text);
        return false;
    }
    if (out)
        *out = static_cast<int>(value);
    return true;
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

bool tensor_device_parse(const std::string &text, bool allow_family,
                         tensor_device_id *out, tensor_error *error) {
    if (text == "cpu") {
        if (out)
            *out = tensor_device_id{};
        return true;
    }
    const std::size_t colon = text.find(':');
    if (colon == std::string::npos) {
        if (!device_provider_known(text) || text == "cpu") {
            fail(error, "tensor.invalid_device",
                 "invalid tensor device: " + text);
            return false;
        }
        if (!allow_family) {
            fail(error, "tensor.invalid_device",
                 "device must name a concrete device: " + text + ":N");
            return false;
        }
        if (out) {
            out->provider = text;
            out->index = -1;
        }
        return true;
    }
    const std::string provider = text.substr(0, colon);
    const std::string suffix = text.substr(colon + 1);
    if (provider == "cpu" || !find_known_provider(provider)) {
        fail(error, "tensor.invalid_device",
             "invalid tensor device: " + text);
        return false;
    }
    int index = 0;
    if (!parse_device_index(text, suffix, &index, error))
        return false;
    if (out) {
        out->provider = provider;
        out->index = index;
    }
    return true;
}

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
    std::vector<std::string> devices = {"cpu"};
    for (const known_device_provider &provider : known_device_providers()) {
        if (!provider.available)
            continue;
        devices.insert(devices.end(), provider.devices.begin(),
                       provider.devices.end());
    }
    return devices;
}

bool tensor_device_is_available(const tensor_device_id &device, bool *available,
                                std::string *reason) {
    if (tensor_device_is_cpu(device)) {
        if (available)
            *available = true;
        if (reason)
            reason->clear();
        return true;
    }
    const known_device_provider *provider =
        find_known_provider(device.provider);
    if (!provider) {
        if (available)
            *available = false;
        if (reason)
            *reason = "unknown device provider: " + device.provider;
        return false;
    }
    if (device.index < 0) {
        if (available)
            *available = false;
        if (reason)
            *reason = "device family is not concrete: " + device.provider;
        return false;
    }
    if (available)
        *available = provider->available;
    if (reason) {
        *reason = provider->available ? std::string()
                                      : std::string(provider->reason);
    }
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

    for (const known_device_provider &provider : known_device_providers()) {
        tensor_backend_info info;
        info.name = provider.name;
        info.kind = "device";
        info.registered = provider.registered;
        info.available = provider.available;
        info.reason = provider.available ? std::string()
                                         : std::string(provider.reason);
        info.devices = provider.devices;
        result.push_back(std::move(info));
    }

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
    if (tensor_device_is_cpu(device))
        return true;

    /* All providers available in G0 are host providers.  Device backends will
     * register their own capability set in later stages. */
    fail(error, "tensor.device_mismatch",
         "backend " + impl_name + " does not support device " +
             tensor_device_name(device));
    return false;
}
