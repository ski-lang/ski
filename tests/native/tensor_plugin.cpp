#include "ski_tensor_plugin.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

ski_tensor_status fail(ski_tensor_error *error, const char *kind,
                         const char *message) {
    if (error) {
        error->kind = kind;
        error->message = message;
    }
    return SKI_TENSOR_ERROR;
}

ski_tensor_status scale2(const ski_tensor_api *api,
                           const ski_tensor *const *inputs,
                           size_t input_count,
                           const ski_tensor_options *options,
                           ski_tensor **outputs, size_t output_count,
                           void *user_data, ski_tensor_error *error) {
    (void)options;
    (void)user_data;
    if (input_count != 1 || output_count != 1)
        return fail(error, "tensor.op_arity", "scale2 expects one output");
    if (!inputs || !inputs[0] || !outputs)
        return fail(error, "tensor.op_invalid", "scale2 received a null tensor");
    if (api->dtype(inputs[0]) != SKI_TENSOR_F64)
        return fail(error, "tensor.dtype_mismatch",
                    "test.scale2 only supports f64");

    const std::int64_t *shape = api->shape(inputs[0]);
    const std::size_t rank = api->rank(inputs[0]);
    ski_tensor *out =
        api->create(SKI_TENSOR_F64, rank, shape, error);
    if (!out)
        return SKI_TENSOR_ERROR;

    const double *source =
        static_cast<const double *>(api->data(inputs[0]));
    double *target = static_cast<double *>(api->mutable_data(out));
    if (!source || !target) {
        api->release(out);
        return fail(error, "tensor.op_invalid", "scale2 received null data");
    }

    if (api->size < offsetof(ski_tensor_api, view) + sizeof(api->view) ||
        !api->view) {
        api->release(out);
        return fail(error, "tensor.abi_mismatch",
                    "tensor plugin ABI does not expose view()");
    }
    ski_tensor_view input_view{};
    ski_tensor_view output_view{};
    ski_tensor_error view_error{nullptr, nullptr};
    if (!api->view(inputs[0], &input_view, &view_error)) {
        api->release(out);
        return fail(error, view_error.kind ? view_error.kind : "tensor.error",
                    view_error.message ? view_error.message
                                       : "cannot view input tensor");
    }
    if (!api->view(out, &output_view, &view_error)) {
        api->release(out);
        return fail(error, view_error.kind ? view_error.kind : "tensor.error",
                    view_error.message ? view_error.message
                                       : "cannot view output tensor");
    }
    if (input_view.abi_version != SKI_TENSOR_VIEW_ABI_VERSION ||
        input_view.struct_size != sizeof(ski_tensor_view) ||
        input_view.dtype != SKI_TENSOR_F64 || input_view.rank != rank ||
        (input_view.flags & SKI_TENSOR_VIEW_FLAG_HOST_ACCESSIBLE) == 0 ||
        input_view.data != source || output_view.data != target) {
        api->release(out);
        return fail(error, "tensor.op_invalid",
                    "scale2 received an inconsistent tensor view");
    }
    for (std::size_t i = 0; i < rank; ++i) {
        if (input_view.shape[i] != static_cast<uint64_t>(shape[i]) ||
            input_view.strides[i] !=
                static_cast<uint64_t>(api->strides(inputs[0])[i])) {
            api->release(out);
            return fail(error, "tensor.op_invalid",
                        "scale2 tensor view metadata mismatch");
        }
    }

    std::size_t count = 1;
    for (std::size_t i = 0; i < rank; ++i)
        count *= static_cast<std::size_t>(shape[i]);
    for (std::size_t i = 0; i < count; ++i)
        target[i] = source[i] * 2.0;

    outputs[0] = out;
    return SKI_TENSOR_OK;
}

const ski_tensor_op g_ops[] = {
    {
        "test.scale2",
        1,
        SKI_TENSOR_OP_DETERMINISTIC,
        1,
        1,
        scale2,
        nullptr,
    },
};

ski_tensor_status plugin_init(const ski_tensor_api *api,
                                ski_tensor_error *error) {
    if (!api || api->abi_version != SKI_TENSOR_PLUGIN_ABI_VERSION) {
        return fail(error, "tensor.abi_mismatch",
                    "test tensor plugin requires ABI v1");
    }
    return SKI_TENSOR_OK;
}

void plugin_fini() {}

const ski_tensor_plugin g_plugin = {
    SKI_TENSOR_PLUGIN_ABI_VERSION,
    sizeof(ski_tensor_plugin),
    "test.tensor",
    g_ops,
    sizeof(g_ops) / sizeof(g_ops[0]),
    plugin_init,
    plugin_fini,
};

} // namespace

extern "C" SKI_TENSOR_PLUGIN_EXPORT const ski_tensor_plugin *
ski_tensor_plugin_descriptor(void) {
    return &g_plugin;
}
