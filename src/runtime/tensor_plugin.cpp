#include "tensor_plugin.h"

#include "dynamic_library.h"
#include "ski_tensor_plugin.h"
#include "tensor_op.h"

#include <atomic>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

/* C ABI opaque handle.  Kept in this translation unit so plugins never see
 * tensor_storage or std::shared_ptr. */
struct ski_tensor {
    tensor_storage_ptr storage;
    std::vector<std::int64_t> shape;
    std::vector<std::int64_t> strides;
    std::atomic<std::size_t> refs{1};
};

namespace {

struct tensor_plugin_state;
struct plugin_op_binding {
    tensor_plugin_state *state = nullptr;
    const ski_tensor_op *op = nullptr;
};

struct tensor_plugin_state : tensor_op_owner {
    std::string name;
    std::string path;
    std::shared_ptr<dynamic_library> library;
    const ski_tensor_plugin *descriptor = nullptr;
    ski_tensor_api api{};
    std::vector<std::unique_ptr<plugin_op_binding>> bindings;
    std::vector<std::string> op_names;
    std::atomic<int> bound_ops{0};
    std::atomic<int> active_calls{0};
    std::atomic<int> pending_async{0};
    std::atomic<bool> unloading{false};

    void bind() override { bound_ops.fetch_add(1); }
    void unbind() override { bound_ops.fetch_sub(1); }
};

std::mutex &loader_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::mutex &plugin_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, std::shared_ptr<tensor_plugin_state>> &plugins() {
    static std::map<std::string, std::shared_ptr<tensor_plugin_state>> table;
    return table;
}

void fail(tensor_error *error, const char *kind, const std::string &message) {
    if (error)
        error->set(kind, message);
}

void copy_plugin_error(tensor_error *error, const ski_tensor_error &source,
                       const char *fallback) {
    const char *kind = source.kind ? source.kind : fallback;
    const char *message = source.message ? source.message : "tensor op failed";
    fail(error, kind, message);
}

ski_tensor *make_handle(const tensor_storage_ptr &storage) {
    if (!storage)
        return nullptr;
    auto *handle = new (std::nothrow) ski_tensor();
    if (!handle)
        return nullptr;
    handle->storage = storage;
    handle->shape.reserve(storage->shape.size());
    for (std::size_t value : storage->shape)
        handle->shape.push_back(static_cast<std::int64_t>(value));
    handle->strides.reserve(storage->strides.size());
    for (std::size_t value : storage->strides)
        handle->strides.push_back(static_cast<std::int64_t>(value));
    return handle;
}

ski_tensor *api_retain(const ski_tensor *tensor) {
    if (!tensor)
        return nullptr;
    auto *handle = const_cast<ski_tensor *>(tensor);
    handle->refs.fetch_add(1);
    return handle;
}

void api_release(ski_tensor *tensor) {
    if (!tensor)
        return;
    if (tensor->refs.fetch_sub(1) == 1)
        delete tensor;
}

int api_dtype(const ski_tensor *tensor) {
    return tensor && tensor->storage ? static_cast<int>(tensor->storage->dtype)
                                     : -1;
}

std::size_t api_rank(const ski_tensor *tensor) {
    return tensor ? tensor->shape.size() : 0;
}

const std::int64_t *api_shape(const ski_tensor *tensor) {
    return tensor && !tensor->shape.empty() ? tensor->shape.data() : nullptr;
}

const std::int64_t *api_strides(const ski_tensor *tensor) {
    return tensor && !tensor->strides.empty() ? tensor->strides.data()
                                             : nullptr;
}

const void *api_data(const ski_tensor *tensor) {
    return tensor && tensor->storage && tensor->storage->host_accessible()
               ? tensor->storage->host_bytes()
               : nullptr;
}

void *api_mutable_data(ski_tensor *tensor) {
    return tensor && tensor->storage && tensor->storage->host_writable()
               ? tensor->storage->host_bytes()
               : nullptr;
}

/* Keep host-generated error strings alive long enough for plugins to read
 * them before returning. */
SKI_THREAD_LOCAL std::string api_error_kind;
SKI_THREAD_LOCAL std::string api_error_message;

void api_set_error(ski_tensor_error *error, const char *kind,
                   const char *message) {
    if (!error)
        return;
    error->kind = kind;
    error->message = message;
}

bool api_view(const ski_tensor *tensor, ski_tensor_view *out,
              ski_tensor_error *error) {
    if (!tensor || !tensor->storage) {
        api_error_kind = "tensor.op_invalid";
        api_error_message = "tensor handle has no storage";
        api_set_error(error, api_error_kind.c_str(),
                      api_error_message.c_str());
        return false;
    }
    tensor_error failure;
    if (!tensor_view_from_storage(*tensor->storage, out, &failure)) {
        api_error_kind = failure.failed() ? failure.kind : "tensor.error";
        api_error_message = failure.message;
        api_set_error(error, api_error_kind.c_str(),
                      api_error_message.c_str());
        return false;
    }
    return true;
}

ski_tensor *api_create(int dtype, std::size_t rank,
                         const std::int64_t *shape,
                         ski_tensor_error *error) {
    if (dtype < SKI_TENSOR_F32 || dtype > SKI_TENSOR_I64) {
        api_error_kind = "tensor.unsupported_dtype";
        api_error_message = "unsupported tensor dtype";
        api_set_error(error, api_error_kind.c_str(), api_error_message.c_str());
        return nullptr;
    }
    if (rank > kMaxTensorRank) {
        api_error_kind = "tensor.rank";
        api_error_message =
            "tensor rank exceeds " + std::to_string(kMaxTensorRank);
        api_set_error(error, api_error_kind.c_str(), api_error_message.c_str());
        return nullptr;
    }
    if (rank > 0 && !shape) {
        api_error_kind = "tensor.shape";
        api_error_message = "tensor shape is required";
        api_set_error(error, api_error_kind.c_str(), api_error_message.c_str());
        return nullptr;
    }

    std::vector<std::size_t> dimensions;
    dimensions.reserve(rank);
    for (std::size_t i = 0; i < rank; ++i) {
        if (shape[i] < 0) {
            api_error_kind = "tensor.shape";
            api_error_message = "negative tensor dimension";
            api_set_error(error, api_error_kind.c_str(),
                          api_error_message.c_str());
            return nullptr;
        }
        dimensions.push_back(static_cast<std::size_t>(shape[i]));
    }

    tensor_error tensor_error_value;
    tensor_storage_ptr storage = tensor_new_storage(
        static_cast<tensor_dtype>(dtype), dimensions, &tensor_error_value);
    if (!storage) {
        api_error_kind = tensor_error_value.failed() ? tensor_error_value.kind
                                                     : "tensor.error";
        api_error_message = tensor_error_value.message;
        api_set_error(error, api_error_kind.c_str(), api_error_message.c_str());
        return nullptr;
    }

    ski_tensor *handle = make_handle(storage);
    if (!handle) {
        api_error_kind = "tensor.error";
        api_error_message = "cannot allocate tensor handle";
        api_set_error(error, api_error_kind.c_str(), api_error_message.c_str());
        return nullptr;
    }
    return handle;
}

ski_tensor_api make_api() {
    ski_tensor_api api{};
    api.abi_version = SKI_TENSOR_PLUGIN_ABI_VERSION;
    api.size = sizeof(api);
    api.dtype = api_dtype;
    api.rank = api_rank;
    api.shape = api_shape;
    api.strides = api_strides;
    api.data = api_data;
    api.mutable_data = api_mutable_data;
    api.create = api_create;
    api.retain = api_retain;
    api.release = api_release;
    api.set_error = api_set_error;
    api.view = api_view;
    return api;
}

struct active_call_guard {
    std::atomic<int> &counter;
    explicit active_call_guard(std::atomic<int> &value) : counter(value) {
        counter.fetch_add(1);
    }
    ~active_call_guard() { counter.fetch_sub(1); }
};

bool plugin_op_call(const std::vector<tensor_storage_ptr> &inputs,
                    const tensor_op_options &options,
                    std::vector<tensor_storage_ptr> *outputs, void *user_data,
                    tensor_error *error) {
    auto *binding = static_cast<plugin_op_binding *>(user_data);
    if (!binding || !binding->state || !binding->op) {
        fail(error, "tensor.op_invalid", "plugin op binding is empty");
        return false;
    }

    tensor_plugin_state &state = *binding->state;
    if (state.unloading.load()) {
        fail(error, "tensor.plugin_unloading",
             "tensor plugin is unloading: " + state.name);
        return false;
    }

    active_call_guard guard(state.active_calls);
    if (state.unloading.load()) {
        fail(error, "tensor.plugin_unloading",
             "tensor plugin is unloading: " + state.name);
        return false;
    }
    const ski_tensor_op &op = *binding->op;

    std::vector<ski_tensor *> input_handles;
    input_handles.reserve(inputs.size());
    for (const tensor_storage_ptr &storage : inputs) {
        ski_tensor *handle = make_handle(storage);
        if (!handle) {
            for (ski_tensor *created : input_handles)
                api_release(created);
            fail(error, "tensor.op_invalid",
                 "cannot create tensor handle for plugin input");
            return false;
        }
        input_handles.push_back(handle);
    }

    std::vector<ski_tensor *> output_handles(op.output_count, nullptr);
    ski_tensor_options c_options{};
    c_options.size = sizeof(c_options);
    c_options.deterministic = options.deterministic;
    c_options.allow_inplace = options.allow_inplace;
    ski_tensor_error c_error{nullptr, nullptr};

    ski_tensor_status status = SKI_TENSOR_ERROR;
    try {
        status = op.call(&state.api, input_handles.data(), input_handles.size(),
                         &c_options, output_handles.data(),
                         output_handles.size(), op.user_data, &c_error);
    } catch (const std::exception &exc) {
        fail(error, "tensor.op_error",
             "tensor plugin op threw: " + std::string(exc.what()));
    } catch (...) {
        fail(error, "tensor.op_error",
             "tensor plugin op threw an unknown exception");
    }

    for (ski_tensor *handle : input_handles)
        api_release(handle);

    if (status != SKI_TENSOR_OK) {
        if (error && !error->failed())
            copy_plugin_error(error, c_error, "tensor.op_error");
        for (ski_tensor *handle : output_handles)
            api_release(handle);
        return false;
    }

    for (std::size_t i = 0; i < output_handles.size(); ++i) {
        ski_tensor *handle = output_handles[i];
        if (!handle || !handle->storage) {
            fail(error, "tensor.op_invalid",
                 "tensor plugin op returned an empty output");
            for (std::size_t j = i; j < output_handles.size(); ++j)
                api_release(output_handles[j]);
            return false;
        }
        if (handle->refs.load() != 1) {
            fail(error, "tensor.op_invalid",
                 "tensor plugin op retained an output handle");
            for (std::size_t j = i; j < output_handles.size(); ++j)
                api_release(output_handles[j]);
            return false;
        }
        tensor_storage_ptr storage = std::move(handle->storage);
        handle->storage.reset();
        delete handle;
        outputs->push_back(std::move(storage));
    }
    return true;
}

bool validate_plugin(const ski_tensor_plugin &plugin, tensor_error *error) {
    if (plugin.abi_version != SKI_TENSOR_PLUGIN_ABI_VERSION) {
        fail(error, "tensor.abi_mismatch",
             "tensor plugin ABI version mismatch (expected 1)");
        return false;
    }
    if (plugin.size < offsetof(ski_tensor_plugin, fini) +
                           sizeof(plugin.fini)) {
        fail(error, "tensor.abi_mismatch",
             "tensor plugin descriptor is too small");
        return false;
    }
    if (!plugin.name || !*plugin.name) {
        fail(error, "tensor.op_invalid", "tensor plugin name is required");
        return false;
    }
    if (plugin.op_count > 0 && !plugin.ops) {
        fail(error, "tensor.op_invalid",
             "tensor plugin op table is missing");
        return false;
    }
    for (std::size_t i = 0; i < plugin.op_count; ++i) {
        const ski_tensor_op &op = plugin.ops[i];
        if (!op.name || !*op.name || !op.call || op.output_count == 0) {
            fail(error, "tensor.op_invalid",
                 "tensor plugin contains an invalid op");
            return false;
        }
    }
    return true;
}

void rollback_ops(tensor_plugin_state &state) {
    tensor_error ignored;
    for (const std::string &name : state.op_names)
        tensor_op_unregister(name, &ignored);
    state.op_names.clear();
}

} // namespace

bool tensor_plugin_load(const std::string &path, tensor_plugin_info *info,
                        tensor_error *error) {
    std::lock_guard<std::mutex> load_lock(loader_mutex());
    std::string open_error;
    std::shared_ptr<dynamic_library> library =
        dynamic_library::open(path, open_error);
    if (!library) {
        fail(error, "tensor.plugin_load",
             "cannot open tensor plugin: " + open_error);
        return false;
    }

    void *symbol = library->symbol("ski_tensor_plugin_descriptor",
                                   open_error);
    if (!symbol) {
        fail(error, "tensor.plugin_load",
             "missing ski_tensor_plugin_descriptor: " + open_error);
        return false;
    }
    using descriptor_fn = const ski_tensor_plugin *(*)();
    descriptor_fn descriptor = reinterpret_cast<descriptor_fn>(symbol);
    const ski_tensor_plugin *plugin = descriptor();
    if (!plugin) {
        fail(error, "tensor.plugin_load",
             "ski_tensor_plugin_descriptor returned null");
        return false;
    }
    if (!validate_plugin(*plugin, error))
        return false;

    auto state = std::make_shared<tensor_plugin_state>();
    state->name = plugin->name;
    state->path = path;
    state->library = library;
    state->descriptor = plugin;
    state->api = make_api();

    std::string name = state->name;
    {
        std::lock_guard<std::mutex> lock(plugin_mutex());
        if (plugins().find(name) != plugins().end()) {
            fail(error, "tensor.op_exists",
                 "tensor plugin already loaded: " + name);
            return false;
        }
    }

    if (plugin->init) {
        ski_tensor_error init_error{nullptr, nullptr};
        ski_tensor_status status = plugin->init(&state->api, &init_error);
        if (status != SKI_TENSOR_OK) {
            copy_plugin_error(error, init_error, "tensor.plugin_load");
            return false;
        }
    }

    // Register after init so a failing init cannot leave half-registered ops.
    for (std::size_t i = 0; i < plugin->op_count; ++i) {
        const ski_tensor_op &source = plugin->ops[i];
        auto binding = std::make_unique<plugin_op_binding>();
        binding->state = state.get();
        binding->op = &source;

        tensor_op_desc desc;
        desc.name = source.name;
        desc.version = source.version;
        desc.flags = source.flags;
        desc.input_count = source.input_count;
        desc.output_count = source.output_count;
        desc.call = plugin_op_call;
        desc.user_data = binding.get();
        desc.owner = state;

        tensor_error register_error;
        if (!tensor_op_register(desc, &register_error)) {
            rollback_ops(*state);
            if (plugin->fini)
                plugin->fini();
            if (register_error.failed())
                fail(error, register_error.kind.c_str(),
                     register_error.message);
            else
                fail(error, "tensor.op_invalid",
                     "cannot register tensor op");
            return false;
        }
        state->op_names.push_back(desc.name);
        state->bindings.push_back(std::move(binding));
    }

    tensor_plugin_info loaded;
    loaded.name = state->name;
    loaded.path = state->path;
    loaded.op_count = state->op_names.size();
    {
        std::lock_guard<std::mutex> lock(plugin_mutex());
        plugins()[state->name] = state;
    }
    if (info)
        *info = std::move(loaded);
    return true;
}

bool tensor_plugin_unload(const std::string &name, tensor_error *error) {
    std::lock_guard<std::mutex> load_lock(loader_mutex());
    std::shared_ptr<tensor_plugin_state> state;
    {
        std::lock_guard<std::mutex> lock(plugin_mutex());
        auto found = plugins().find(name);
        if (found == plugins().end()) {
            fail(error, "tensor.plugin_not_loaded",
                 "tensor plugin not loaded: " + name);
            return false;
        }
        state = found->second;
    }

    if (state->bound_ops.load() > 0 || state->active_calls.load() > 0 ||
        state->pending_async.load() > 0) {
        fail(error, "tensor.plugin_busy",
             "tensor plugin is busy: " + name + " (" +
                 std::to_string(state->bound_ops.load()) + " bound, " +
                 std::to_string(state->active_calls.load()) + " active, " +
                 std::to_string(state->pending_async.load()) + " pending)");
        return false;
    }
    if (state->unloading.load()) {
        fail(error, "tensor.plugin_unloading",
             "tensor plugin is already unloading: " + name);
        return false;
    }
    state->unloading.store(true);

    tensor_error unregister_error;
    for (const std::string &op_name : state->op_names) {
        if (!tensor_op_unregister(op_name, &unregister_error)) {
            state->unloading.store(false);
            fail(error, "tensor.plugin_busy",
                 "cannot unregister tensor op " + op_name + ": " +
                     unregister_error.message);
            return false;
        }
    }
    state->op_names.clear();

    if (state->descriptor && state->descriptor->fini)
        state->descriptor->fini();
    state->bindings.clear();
    state->descriptor = nullptr;

    {
        std::lock_guard<std::mutex> lock(plugin_mutex());
        plugins().erase(name);
    }
    return true;
}

std::vector<tensor_plugin_info> tensor_plugin_list() {
    std::lock_guard<std::mutex> lock(plugin_mutex());
    std::vector<tensor_plugin_info> result;
    result.reserve(plugins().size());
    for (const auto &entry : plugins()) {
        tensor_plugin_info info;
        info.name = entry.second->name;
        info.path = entry.second->path;
        info.op_count = entry.second->op_names.size();
        info.op_names = entry.second->op_names;
        result.push_back(std::move(info));
    }
    return result;
}
