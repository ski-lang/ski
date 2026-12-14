#include "embedded_includes.h"

#include "std_nn_internal_source.inc"
#include "std_nn_layers_source.inc"

namespace ski {
namespace package_internal {

namespace {

const embedded_include_source kEmbeddedIncludes[] = {
    {"std.nn", "nn/internal.ski", kStdNnInternalSource},
    {"std.nn", "nn/layers.ski", kStdNnLayersSource},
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
