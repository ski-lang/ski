#include "embedded_includes.h"

#ifdef SKI_ENABLE_TENSOR
#include "std_nn_internal_source.inc"
#include "std_nn_layers_source.inc"
#include "std_nn_ops_source.inc"
#include "std_nn_attention_source.inc"
#include "std_nn_tensor_ops_source.inc"
#include "std_nn_rope_source.inc"
#include "std_nn_norm_source.inc"
#include "std_nn_losses_source.inc"
#include "std_nn_activations_source.inc"
#include "std_nn_init_source.inc"
#include "std_nn_conv_source.inc"
#include "std_nn_state_source.inc"
#include "std_nn_quant_source.inc"
#endif

namespace ski {
namespace package_internal {

namespace {

const embedded_include_source kEmbeddedIncludes[] = {
#ifdef SKI_ENABLE_TENSOR
    {"std.nn", "nn/internal.ski", kStdNnInternalSource},
    {"std.nn", "nn/layers.ski", kStdNnLayersSource},
    {"std.nn", "nn/ops.ski", kStdNnOpsSource},
    {"std.nn", "nn/attention.ski", kStdNnAttentionSource},
    {"std.nn", "nn/tensor_ops.ski", kStdNnTensorOpsSource},
    {"std.nn", "nn/rope.ski", kStdNnRopeSource},
    {"std.nn", "nn/norm.ski", kStdNnNormSource},
    {"std.nn", "nn/losses.ski", kStdNnLossesSource},
    {"std.nn", "nn/activations.ski", kStdNnActivationsSource},
    {"std.nn", "nn/init.ski", kStdNnInitSource},
    {"std.nn", "nn/conv.ski", kStdNnConvSource},
    {"std.nn", "nn/state.ski", kStdNnStateSource},
    {"std.nn", "nn/quant.ski", kStdNnQuantSource},
#endif
};

} // namespace

const embedded_include_source *find_embedded_include(
    const std::string &package, const std::string &path) {
    for (const embedded_include_source &entry : kEmbeddedIncludes) {
        if (package == entry.package && path == entry.path)
            return &entry;
    }
    return nullptr;
}

} // namespace package_internal
} // namespace ski
