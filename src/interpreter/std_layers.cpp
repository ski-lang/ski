#include "std_layers.h"

#include <cstring>

namespace ski {
namespace stdlib {

namespace {

constexpr std_layer_spec kLayers[] = {
    {"std.utils", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.type", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.result", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.error", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.assert", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.task", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.thread", std_layer::runtime, std_feature::threads, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.inplace", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.gc", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.worker", std_layer::runtime, std_feature::threads, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.generator", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.meta", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.entry", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.ref", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.native", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.module", std_layer::runtime, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.string", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.list", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.dict", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.bytes", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.set", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.deque", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.heap", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.tuple", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.pair", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.iter", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.fn", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.math", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.complex", std_layer::data, std_feature::tensor, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.grad", std_layer::compute, std_feature::tensor, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.json", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.encoding", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.unicode", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.regex", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.path", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.tensor", std_layer::data, std_feature::tensor, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.struct", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.enum", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.array", std_layer::data, std_feature::tensor, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.matrix", std_layer::data, std_feature::tensor, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.vector", std_layer::data, std_feature::tensor, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.dict_key", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.ops", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.traits", std_layer::data, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.io", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.console", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.fs", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.process", std_layer::service, std_feature::process, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.env", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.sys", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.time", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.random", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.crypto", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.password", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.compress", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.log", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.net", std_layer::service, std_feature::net, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.http", std_layer::service, std_feature::http, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.websocket", std_layer::service, std_feature::websocket, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.server", std_layer::service, std_feature::http_server, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.cache", std_layer::service, std_feature::cache, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.kv", std_layer::service, std_feature::kv, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.ipc", std_layer::service, std_feature::process, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.rpc", std_layer::service, std_feature::process, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.config", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.test", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.syntax", std_layer::service, std_feature::always, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.metrics", std_layer::service, std_feature::http_server, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.linalg", std_layer::compute, std_feature::tensor, std_distribution::base, std_module_kind::script, std_visibility::public_api},
    {"std.ffi", std_layer::service, std_feature::ffi, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.db", std_layer::service, std_feature::db, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.tls", std_layer::service, std_feature::tls, std_distribution::base, std_module_kind::native, std_visibility::public_api},
    {"std.nn", std_layer::compute, std_feature::tensor, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
    {"std.train", std_layer::compute, std_feature::tensor, std_distribution::extension, std_module_kind::script, std_visibility::public_api},
};

constexpr std_private_module_spec kPrivateModules[] = {
    {"_math", "std.math"},
    {"_string", "std.string"},
    {"_bytes", "std.bytes"},
    {"_list", "std.list"},
    {"_tuple", "std.tuple"},
    {"_pair", "std.pair"},
    {"_fn", "std.fn"},
    {"_iter", "std.iter"},
    {"_dict", "std.dict"},
    {"_deque", "std.deque"},
    {"_heap", "std.heap"},
    {"_set", "std.set"},
    {"_json", "std.json"},
    {"_encoding", "std.encoding"},
    {"_unicode", "std.unicode"},
    {"_regex", "std.regex"},
    {"_time", "std.time"},
    {"_random", "std.random"},
    {"_ffi", "std.ffi"},
    {"_db", "std.db"},
    {"_tls", "std.tls"},
    {"_http", "std.http"},
    {"_tensor", "std.tensor"},
    {"_net", "std.net"},
    {"_thread", "std.thread"},
    {"_gc", "std.gc"},
    {"_io", "std.io"},
    {"_fs", "std.fs"},
    {"_process", "std.process"},
    {"_ipc_shared", "std.ipc"},
    {"_process_io", "std.ipc"},
    {"_server", "std.server"},
    {"_websocket", "std.websocket"},
    {"_complex", "std.complex"},
    {"_linalg", "std.linalg"},
    {"_console", "std.console"},
    {"_env", "std.env"},
    {"_sys", "std.sys"},
    {"_crypto", "std.crypto"},
    {"_password", "std.password"},
    {"_compress", "std.compress"},
    {"_worker", "std.worker"},
    {"_entry", "std.entry"},
    {"_kv_rocks", "std.kv"},
    {"_kv_leveldb", "std.kv"},
    {"_type", "std.type"},
    {"_utils", "std.utils"},
    {"_ref", "std.ref"},
    {"_meta", "std.meta"},
    {"_enum", "std.enum"},
    {"_struct", "std.struct"},
    {"_native", "std.native"},
    {"_module", "std.module"},
    {"_generator", "std.generator"},
    {"_result", "std.result"},
    {"_error", "std.error"},
    {"_assert", "std.assert"},
    {"_log", "std.log"},
    {"_task", "std.task"},
    {"_script", nullptr},
    {"_path", "std.path"},
};

constexpr std_feature_dependency kFeatureDependencies[] = {
    {std_feature::http, std_feature::net,
     std_feature_dependency_kind::hard},
    {std_feature::http_server, std_feature::http,
     std_feature_dependency_kind::hard},
    {std_feature::websocket, std_feature::http,
     std_feature_dependency_kind::hard},
    {std_feature::tls, std_feature::net,
     std_feature_dependency_kind::hard},
    {std_feature::http2, std_feature::http,
     std_feature_dependency_kind::hard},
    {std_feature::http_server, std_feature::process,
     std_feature_dependency_kind::soft},
    {std_feature::http_server, std_feature::threads,
     std_feature_dependency_kind::soft},
    {std_feature::http_server, std_feature::tls,
     std_feature_dependency_kind::soft},
    {std_feature::cache, std_feature::net,
     std_feature_dependency_kind::soft},
    {std_feature::cache, std_feature::tls,
     std_feature_dependency_kind::soft},
    {std_feature::kv, std_feature::db,
     std_feature_dependency_kind::soft},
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

const std_private_module_spec *std_private_module_specs(
    std::size_t &count) {
    count = sizeof(kPrivateModules) / sizeof(kPrivateModules[0]);
    return kPrivateModules;
}

const std_private_module_spec *find_std_private_module(
    const char *module) {
    if (!module)
        return nullptr;
    for (const std_private_module_spec &spec : kPrivateModules) {
        if (std::strcmp(spec.module, module) == 0)
            return &spec;
    }
    return nullptr;
}

const std_feature_dependency *std_feature_dependencies(
    std::size_t &count) {
    count = sizeof(kFeatureDependencies) /
            sizeof(kFeatureDependencies[0]);
    return kFeatureDependencies;
}

std_feature std_feature_for_module(const char *module) {
    if (!module)
        return std_feature::always;
    if (const std_private_module_spec *priv =
            find_std_private_module(module)) {
        if (!priv->public_module)
            return std_feature::always;
        if (const std_layer_spec *spec =
                find_std_layer(priv->public_module))
            return spec->feature;
        return std_feature::always;
    }
    if (const std_layer_spec *spec = find_std_layer(module))
        return spec->feature;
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
