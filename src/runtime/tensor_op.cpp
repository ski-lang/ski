#include "tensor_op.h"

#include <exception>
#include <map>
#include <mutex>
#include <utility>

namespace {

bool copy_op(const std::vector<tensor_storage_ptr> &inputs,
             const tensor_op_options &options,
             std::vector<tensor_storage_ptr> *outputs,
             void *user_data, tensor_error *error) {
    (void)options;
    (void)user_data;
    tensor_storage_ptr result = tensor_contiguous_copy(inputs[0], error);
    if (!result)
        return false;
    outputs->push_back(std::move(result));
    return true;
}

std::mutex &registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, tensor_op_desc> &registry() {
    static std::map<std::string, tensor_op_desc> ops;
    return ops;
}

struct backend_key {
    std::string op;
    std::string device;
    std::string dtype;

    bool operator<(const backend_key &other) const {
        if (op != other.op)
            return op < other.op;
        if (device != other.device)
            return device < other.device;
        return dtype < other.dtype;
    }
};

std::mutex &backend_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<backend_key, tensor_bound_op_ptr> &backends() {
    static std::map<backend_key, tensor_bound_op_ptr> table;
    return table;
}

std::string normalize_device(const std::string &device) {
    return device.empty() ? "cpu" : device;
}

std::string device_family(const std::string &device) {
    const std::size_t colon = device.find(':');
    return colon == std::string::npos ? device : device.substr(0, colon);
}

void fail(tensor_error *error, const char *kind, const std::string &message) {
    if (error)
        error->set(kind, message);
}

bool validate_desc(const tensor_op_desc &op, tensor_error *error) {
    if (op.name.empty()) {
        fail(error, "tensor.op_invalid", "tensor op name must not be empty");
        return false;
    }
    if (!op.call) {
        fail(error, "tensor.op_invalid",
             "tensor op " + op.name + " has no call function");
        return false;
    }
    if (op.output_count == 0) {
        fail(error, "tensor.op_invalid",
             "tensor op " + op.name + " must declare at least one output");
        return false;
    }
    return true;
}

void ensure_builtin_ops() {
    static std::once_flag once;
    std::call_once(once, [] {
        tensor_op_desc op;
        op.name = "copy";
        op.version = 1;
        op.flags = TENSOR_OP_FLAG_DETERMINISTIC |
                   TENSOR_OP_FLAG_THREAD_SAFE;
        op.input_count = 1;
        op.output_count = 1;
        op.call = copy_op;
        tensor_error error;
        tensor_op_register(op, &error);
    });
}

} // namespace

bool tensor_op_register(const tensor_op_desc &op, tensor_error *error) {
    if (!validate_desc(op, error))
        return false;

    std::lock_guard<std::mutex> lock(registry_mutex());
    auto found = registry().find(op.name);
    if (found != registry().end()) {
        fail(error, "tensor.op_exists",
             "tensor op already registered: " + op.name);
        return false;
    }
    registry().emplace(op.name, op);
    return true;
}

bool tensor_op_unregister(const std::string &name, tensor_error *error) {
    if (name.empty()) {
        fail(error, "tensor.op_invalid", "tensor op name must not be empty");
        return false;
    }

    std::lock_guard<std::mutex> lock(registry_mutex());
    auto found = registry().find(name);
    if (found == registry().end()) {
        fail(error, "tensor.op_unknown", "unknown tensor op: " + name);
        return false;
    }
    registry().erase(found);
    return true;
}

bool tensor_op_has(const std::string &name) {
    ensure_builtin_ops();
    std::lock_guard<std::mutex> lock(registry_mutex());
    return registry().find(name) != registry().end();
}

std::vector<std::string> tensor_op_names() {
    ensure_builtin_ops();
    std::lock_guard<std::mutex> lock(registry_mutex());
    std::vector<std::string> names;
    names.reserve(registry().size());
    for (const auto &entry : registry())
        names.push_back(entry.first);
    return names;
}

tensor_bound_op_ptr tensor_op_bind(const std::string &name,
                                   tensor_error *error) {
    ensure_builtin_ops();
    if (name.empty()) {
        fail(error, "tensor.op_invalid", "tensor op name must not be empty");
        return nullptr;
    }

    tensor_op_desc desc;
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        auto found = registry().find(name);
        if (found == registry().end()) {
            fail(error, "tensor.op_unknown", "unknown tensor op: " + name);
            return nullptr;
        }
        desc = found->second;
    }

    return std::make_shared<tensor_bound_op>(std::move(desc));
}

bool tensor_op_call_bound(const tensor_bound_op_ptr &op,
                          const std::vector<tensor_storage_ptr> &inputs,
                          const tensor_op_options &options,
                          std::vector<tensor_storage_ptr> *outputs,
                          tensor_error *error) {
    if (!op) {
        fail(error, "tensor.op_unknown", "tensor op handle is empty");
        return false;
    }
    if (!outputs) {
        fail(error, "tensor.op_invalid",
             "tensor op " + op->desc.name + " requires an output vector");
        return false;
    }
    if (inputs.size() != op->desc.input_count) {
        fail(error, "tensor.op_arity",
             "tensor op " + op->desc.name + " expects " +
                 std::to_string(op->desc.input_count) + " input(s), got " +
                 std::to_string(inputs.size()));
        return false;
    }
    if (!op->desc.call) {
        fail(error, "tensor.op_invalid",
             "tensor op " + op->desc.name + " has no call function");
        return false;
    }

    try {
        if (!op->desc.call(inputs, options, outputs, op->desc.user_data,
                           error)) {
            if (!error || !error->failed()) {
                fail(error, "tensor.op_error",
                     "tensor op " + op->desc.name + " failed");
            }
            return false;
        }
    } catch (const std::exception &exc) {
        fail(error, "tensor.op_error",
             "tensor op " + op->desc.name + " threw: " + exc.what());
        return false;
    } catch (...) {
        fail(error, "tensor.op_error",
             "tensor op " + op->desc.name + " threw an unknown exception");
        return false;
    }

    if (outputs->size() != op->desc.output_count) {
        fail(error, "tensor.op_invalid",
             "tensor op " + op->desc.name + " produced " +
                 std::to_string(outputs->size()) + " output(s), expected " +
                 std::to_string(op->desc.output_count));
        return false;
    }
    return true;
}

bool tensor_op_call(const std::string &name,
                    const std::vector<tensor_storage_ptr> &inputs,
                    const tensor_op_options &options,
                    std::vector<tensor_storage_ptr> *outputs,
                    tensor_error *error) {
    tensor_bound_op_ptr op = tensor_op_bind(name, error);
    if (!op)
        return false;
    return tensor_op_call_bound(op, inputs, options, outputs, error);
}

bool tensor_op_backend_set(const std::string &op_name,
                           const std::string &dtype,
                           const std::string &device,
                           tensor_bound_op_ptr backend, tensor_error *error) {
    if (op_name.empty()) {
        fail(error, "tensor.op_invalid", "backend op name must not be empty");
        return false;
    }
    if (!backend) {
        fail(error, "tensor.op_invalid", "backend handle is empty");
        return false;
    }
    backend_key key{op_name, normalize_device(device), dtype};
    std::lock_guard<std::mutex> lock(backend_mutex());
    backends()[std::move(key)] = std::move(backend);
    return true;
}

bool tensor_op_backend_clear(const std::string &op_name,
                             const std::string &dtype,
                             const std::string &device) {
    backend_key key{op_name, normalize_device(device), dtype};
    std::lock_guard<std::mutex> lock(backend_mutex());
    return backends().erase(key) > 0;
}

tensor_bound_op_ptr tensor_op_backend_get(const std::string &op_name,
                                          const std::string &dtype,
                                          const std::string &device) {
    const std::string concrete = normalize_device(device);
    const std::string family = device_family(concrete);
    std::lock_guard<std::mutex> lock(backend_mutex());

    auto find_key = [&](const std::string &scope,
                        const std::string &scope_dtype)
        -> tensor_bound_op_ptr {
        auto found =
            backends().find(backend_key{op_name, scope, scope_dtype});
        return found == backends().end() ? nullptr : found->second;
    };

    if (!dtype.empty()) {
        if (tensor_bound_op_ptr exact = find_key(concrete, dtype))
            return exact;
    }
    if (tensor_bound_op_ptr generic = find_key(concrete, ""))
        return generic;

    if (family != concrete) {
        if (!dtype.empty()) {
            if (tensor_bound_op_ptr exact = find_key(family, dtype))
                return exact;
        }
        if (tensor_bound_op_ptr generic = find_key(family, ""))
            return generic;
    }
    return nullptr;
}

std::vector<tensor_backend_override_info> tensor_op_backend_entries() {
    std::lock_guard<std::mutex> lock(backend_mutex());
    std::vector<tensor_backend_override_info> entries;
    entries.reserve(backends().size());
    for (const auto &entry : backends()) {
        tensor_backend_override_info info;
        info.op = entry.first.op;
        info.device = entry.first.device;
        info.dtype = entry.first.dtype;
        info.backend =
            entry.second ? entry.second->desc.name : std::string();
        entries.push_back(std::move(info));
    }
    return entries;
}
