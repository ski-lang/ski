#include "std_layers.h"

#include <cstring>

namespace ski {
namespace stdlib {

namespace {

constexpr std_layer_spec kLayers[] = {
    {"std.utils", std_layer::runtime, std_feature::always},
    {"std.type", std_layer::runtime, std_feature::always},
    {"std.result", std_layer::runtime, std_feature::always},
    {"std.error", std_layer::runtime, std_feature::always},
    {"std.assert", std_layer::runtime, std_feature::always},
    {"std.task", std_layer::runtime, std_feature::always},
    {"std.thread", std_layer::runtime, std_feature::always},
    {"std.inplace", std_layer::data, std_feature::always},
    {"std.gc", std_layer::runtime, std_feature::always},
    {"std.worker", std_layer::runtime, std_feature::always},
    {"std.generator", std_layer::runtime, std_feature::always},
    {"std.meta", std_layer::runtime, std_feature::always},
    {"std.entry", std_layer::runtime, std_feature::always},
    {"std.ref", std_layer::runtime, std_feature::always},
    {"std.native", std_layer::runtime, std_feature::always},
    {"std.module", std_layer::runtime, std_feature::always},

    {"std.string", std_layer::data, std_feature::always},
    {"std.list", std_layer::data, std_feature::always},
    {"std.dict", std_layer::data, std_feature::always},
    {"std.bytes", std_layer::data, std_feature::always},
    {"std.set", std_layer::data, std_feature::always},
    {"std.deque", std_layer::data, std_feature::always},
    {"std.heap", std_layer::data, std_feature::always},
    {"std.tuple", std_layer::data, std_feature::always},
    {"std.pair", std_layer::data, std_feature::always},
    {"std.iter", std_layer::data, std_feature::always},
    {"std.fn", std_layer::data, std_feature::always},
    {"std.math", std_layer::data, std_feature::always},
    {"std.complex", std_layer::data, std_feature::always},
    {"std.grad", std_layer::compute, std_feature::always},
    {"std.json", std_layer::data, std_feature::always},
    {"std.encoding", std_layer::data, std_feature::always},
    {"std.unicode", std_layer::data, std_feature::always},
    {"std.regex", std_layer::data, std_feature::always},
    {"std.path", std_layer::data, std_feature::always},
    {"std.tensor", std_layer::data, std_feature::always},
    {"std.struct", std_layer::data, std_feature::always},
    {"std.enum", std_layer::data, std_feature::always},
    {"std.array", std_layer::data, std_feature::always},
    {"std.dict_key", std_layer::data, std_feature::always},
    {"std.ops", std_layer::data, std_feature::always},
    {"std.traits", std_layer::data, std_feature::always},

    {"std.io", std_layer::service, std_feature::always},
    {"std.console", std_layer::service, std_feature::always},
    {"std.fs", std_layer::service, std_feature::always},
    {"std.process", std_layer::service, std_feature::always},
    {"std.env", std_layer::service, std_feature::always},
    {"std.sys", std_layer::service, std_feature::always},
    {"std.time", std_layer::service, std_feature::always},
    {"std.random", std_layer::service, std_feature::always},
    {"std.crypto", std_layer::service, std_feature::always},
    {"std.password", std_layer::service, std_feature::always},
    {"std.compress", std_layer::service, std_feature::always},
    {"std.log", std_layer::service, std_feature::always},
    {"std.net", std_layer::service, std_feature::always},
    {"std.http", std_layer::service, std_feature::always},
    {"std.websocket", std_layer::service, std_feature::always},
    {"std.server", std_layer::service, std_feature::always},
    {"std.cache", std_layer::service, std_feature::always},
    {"std.kv", std_layer::service, std_feature::always},
    {"std.ipc", std_layer::service, std_feature::always},
    {"std.rpc", std_layer::service, std_feature::always},
    {"std.config", std_layer::service, std_feature::always},
    {"std.metrics", std_layer::service, std_feature::always},
    {"std.linalg", std_layer::service, std_feature::always},
    {"std.ffi", std_layer::service, std_feature::ffi},
    {"std.db", std_layer::service, std_feature::db},
    {"std.tls", std_layer::service, std_feature::tls},

    {"std.nn", std_layer::compute, std_feature::always},
    {"std.train", std_layer::compute, std_feature::always},
};

} // namespace

const std_layer_spec *std_layer_specs(std::size_t &count) {
    count = sizeof(kLayers) / sizeof(kLayers[0]);
    return kLayers;
}

const std_layer_spec *find_std_layer(const char *module) {
    if (!module)
        return nullptr;
    for (const std_layer_spec &spec : kLayers) {
        if (std::strcmp(spec.module, module) == 0)
            return &spec;
    }
    return nullptr;
}

bool std_feature_enabled(std_feature feature) {
    switch (feature) {
        case std_feature::always:
            return true;
        case std_feature::ffi:
#ifdef SKI_ENABLE_FFI
            return true;
#else
            return false;
#endif
        case std_feature::db:
#ifdef SKI_ENABLE_DB
            return true;
#else
            return false;
#endif
        case std_feature::tls:
#ifdef SKI_ENABLE_TLS
            return true;
#else
            return false;
#endif
        case std_feature::http2:
#ifdef SKI_ENABLE_HTTP2
            return true;
#else
            return false;
#endif
    }
    return false;
}

} // namespace stdlib
} // namespace ski
