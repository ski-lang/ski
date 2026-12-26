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
    {"std.thread", std_layer::runtime, std_feature::threads},
    {"std.inplace", std_layer::data, std_feature::always},
    {"std.gc", std_layer::runtime, std_feature::always},
    {"std.worker", std_layer::runtime, std_feature::threads},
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
    {"std.complex", std_layer::data, std_feature::tensor},
    {"std.grad", std_layer::compute, std_feature::tensor},
    {"std.json", std_layer::data, std_feature::always},
    {"std.encoding", std_layer::data, std_feature::always},
    {"std.unicode", std_layer::data, std_feature::always},
    {"std.regex", std_layer::data, std_feature::always},
    {"std.path", std_layer::data, std_feature::always},
    {"std.tensor", std_layer::data, std_feature::tensor},
    {"std.struct", std_layer::data, std_feature::always},
    {"std.enum", std_layer::data, std_feature::always},
    {"std.array", std_layer::data, std_feature::tensor},
    {"std.matrix", std_layer::data, std_feature::tensor},
    {"std.vector", std_layer::data, std_feature::tensor},
    {"std.dict_key", std_layer::data, std_feature::always},
    {"std.ops", std_layer::data, std_feature::always},
    {"std.traits", std_layer::data, std_feature::always},

    {"std.io", std_layer::service, std_feature::always},
    {"std.console", std_layer::service, std_feature::always},
    {"std.fs", std_layer::service, std_feature::always},
    {"std.process", std_layer::service, std_feature::process},
    {"std.env", std_layer::service, std_feature::always},
    {"std.sys", std_layer::service, std_feature::always},
    {"std.time", std_layer::service, std_feature::always},
    {"std.random", std_layer::service, std_feature::always},
    {"std.crypto", std_layer::service, std_feature::always},
    {"std.password", std_layer::service, std_feature::always},
    {"std.compress", std_layer::service, std_feature::always},
    {"std.log", std_layer::service, std_feature::always},
    {"std.net", std_layer::service, std_feature::net},
    {"std.http", std_layer::service, std_feature::http},
    {"std.websocket", std_layer::service, std_feature::websocket},
    {"std.server", std_layer::service, std_feature::http_server},
    {"std.cache", std_layer::service, std_feature::cache},
    {"std.kv", std_layer::service, std_feature::kv},
    {"std.ipc", std_layer::service, std_feature::process},
    {"std.rpc", std_layer::service, std_feature::process},
    {"std.config", std_layer::service, std_feature::always},
    {"std.test", std_layer::service, std_feature::always},
    {"std.syntax", std_layer::service, std_feature::always},
    {"std.metrics", std_layer::service, std_feature::http_server},
    {"std.linalg", std_layer::compute, std_feature::tensor},
    {"std.ffi", std_layer::service, std_feature::ffi},
    {"std.db", std_layer::service, std_feature::db},
    {"std.tls", std_layer::service, std_feature::tls},

    {"std.nn", std_layer::compute, std_feature::tensor},
    {"std.train", std_layer::compute, std_feature::tensor},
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

std_feature std_feature_for_module(const char *module) {
    if (!module)
        return std_feature::always;
    if (std::strcmp(module, "_net") == 0)
        return std_feature::net;
    if (std::strcmp(module, "_http") == 0)
        return std_feature::http;
    if (std::strcmp(module, "_websocket") == 0)
        return std_feature::websocket;
    if (std::strcmp(module, "_server") == 0)
        return std_feature::http_server;
    if (std::strcmp(module, "_tensor") == 0 ||
        std::strcmp(module, "_linalg") == 0 ||
        std::strcmp(module, "_complex") == 0)
        return std_feature::tensor;
    if (std::strcmp(module, "_thread") == 0 ||
        std::strcmp(module, "_worker") == 0)
        return std_feature::threads;
    if (std::strcmp(module, "_process") == 0 ||
        std::strcmp(module, "_ipc_shared") == 0)
        return std_feature::process;
    if (std::strcmp(module, "_db") == 0)
        return std_feature::db;
    if (std::strcmp(module, "_tls") == 0)
        return std_feature::tls;
    if (std::strcmp(module, "_ffi") == 0)
        return std_feature::ffi;
    return std_feature::always;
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
        case std_feature::net:
#ifdef SKI_ENABLE_NET
            return true;
#else
            return false;
#endif
        case std_feature::http:
#ifdef SKI_ENABLE_HTTP
            return true;
#else
            return false;
#endif
        case std_feature::http_server:
#ifdef SKI_ENABLE_HTTP_SERVER
            return true;
#else
            return false;
#endif
        case std_feature::websocket:
#ifdef SKI_ENABLE_WEBSOCKET
            return true;
#else
            return false;
#endif
        case std_feature::threads:
#ifdef SKI_ENABLE_THREADS
            return true;
#else
            return false;
#endif
        case std_feature::process:
#ifdef SKI_ENABLE_PROCESS
            return true;
#else
            return false;
#endif
        case std_feature::tensor:
#ifdef SKI_ENABLE_TENSOR
            return true;
#else
            return false;
#endif
        case std_feature::cache:
#ifdef SKI_ENABLE_CACHE
            return true;
#else
            return false;
#endif
        case std_feature::kv:
#ifdef SKI_ENABLE_KV
            return true;
#else
            return false;
#endif
    }
    return false;
}

} // namespace stdlib
} // namespace ski
