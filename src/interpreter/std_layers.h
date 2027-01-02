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

enum class std_distribution {
    base,
    extension,
    application,
};

enum class std_module_kind {
    native,
    script,
};

enum class std_visibility {
    public_api,
    internal,
};

enum class std_feature_dependency_kind {
    hard,
    soft,
};

struct std_layer_spec {
    const char *module;
    std_layer layer;
    std_feature feature;
    std_distribution distribution;
    std_module_kind kind;
    std_visibility visibility;
};

struct std_private_module_spec {
    const char *module;
    const char *public_module;
};

struct std_feature_dependency {
    std_feature feature;
    std_feature target;
    std_feature_dependency_kind kind;
};

const std_layer_spec *std_layer_specs(std::size_t &count);
const std_layer_spec *find_std_layer(const char *module);
const std_private_module_spec *std_private_module_specs(std::size_t &count);
const std_private_module_spec *find_std_private_module(const char *module);
const std_feature_dependency *std_feature_dependencies(std::size_t &count);
/* Feature of a private native module key such as "_net". */
std_feature std_feature_for_module(const char *module);
bool std_feature_enabled(std_feature feature);

} // namespace stdlib
} // namespace ski

#endif
