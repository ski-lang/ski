#ifndef SKI_STD_LAYERS_H
#define SKI_STD_LAYERS_H

#include <cstddef>

namespace ski {
namespace stdlib {

enum class std_layer {
    runtime,
    data,
    service,
    compute,
    application,
};

enum class std_feature {
    always,
    ffi,
    db,
    tls,
    http2,
    net,
    http,
    http_server,
    websocket,
    threads,
    process,
    tensor,
    cache,
    kv,
};

struct std_layer_spec {
    const char *module;
    std_layer layer;
    std_feature feature;
};

const std_layer_spec *std_layer_specs(std::size_t &count);
const std_layer_spec *find_std_layer(const char *module);
/* Feature of a private native module key such as "_net". */
std_feature std_feature_for_module(const char *module);
bool std_feature_enabled(std_feature feature);

} // namespace stdlib
} // namespace ski

#endif
