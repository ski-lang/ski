#include "std_namespace.h"

#include "builtin_ids.h"
#include "builtin_registry.h"
#include "std_layers.h"
#include "dict.h"
#include "stdio_stream.h"
#include "valuetype.h"

#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>

namespace ski {
namespace stdlib {
namespace {

#ifndef SKI_NO_SOURCE_FALLBACK
#include "std_container_adapter_source.inc"
#else
/* CLI-free runtimes load std.adapter (like other script std modules) from
 * the application image; only module discovery needs the name. */
static const char kStdContainerAdapterSource[] = "";
#endif

value_t *builtin_module(
    std::initializer_list<std::pair<const char *, int>> functions) {
    struct dict_value_t *module = newdictval();
    module->payload->is_namespace = true;
    module->payload->items.reserve(functions.size());
    for (const auto &entry : functions) {
        module->payload->items.push_back(std::make_pair(
            newstrval(entry.first), newbuiltinval(entry.second)));
    }
    return (value_t *)module;
}

value_t *registry_module(const char *name) {
    struct dict_value_t *module = newdictval();
    module->payload->is_namespace = true;
    if (const builtins::builtin_module_spec *descriptor =
            builtins::find_builtin_module(name)) {
        if (const stdlib::std_layer_spec *layer =
                stdlib::find_std_layer(descriptor->public_name)) {
            if (!stdlib::std_feature_enabled(layer->feature))
                return (value_t *)module;
        }
    }
    std::size_t count = 0;
    const builtins::builtin_spec *specs = builtins::builtin_specs(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (std::strcmp(specs[i].module, name) != 0)
            continue;
        if (!stdlib::std_feature_enabled(specs[i].feature))
            continue;
        module->payload->items.push_back(std::make_pair(
            newstrval(specs[i].name), newbuiltinval(specs[i].id)));
    }
    return (value_t *)module;
}

value_t *build_namespace_impl() {
    struct dict_value_t *root = newdictval();
    root->payload->is_namespace = true;
    root->payload->logical_package = "std";
    value_t *list_module = registry_module("_list");
    value_t *tuple_module = registry_module("_tuple");
    value_t *pair_module = registry_module("_pair");
    value_t *fn_module = registry_module("_fn");
    value_t *iter_module = registry_module("_iter");
    value_t *dict_module = registry_module("_dict");
    value_t *bytes_module = registry_module("_bytes");
    auto copy_module = [](value_t *module) -> value_t * {
        value_t *copy = (value_t *)newdictval();
        ((dict_value_t *)copy)->payload->is_namespace = true;
        for (const auto &entry : ((dict_value_t *)module)->payload->items) {
            dict_append_item((dict_value_t *)copy, dupval(entry.first),
                             dupval(entry.second));
        }
        return copy;
    };
    struct dict_value_t *raw = newdictval();
    raw->payload->is_namespace = true;
    raw->payload->items.push_back(std::make_pair(
        newstrval("list"), copy_module(list_module)));
    raw->payload->items.push_back(std::make_pair(
        newstrval("dict"), copy_module(dict_module)));
    raw->payload->items.push_back(std::make_pair(
        newstrval("bytes"), copy_module(bytes_module)));
    root->payload->items.push_back(std::make_pair(
        newstrval("_list"), list_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_tuple"), tuple_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_pair"), pair_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_fn"), fn_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_iter"), iter_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_dict"), dict_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_bytes"), bytes_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_raw"), (value_t *)raw));
    root->payload->items.push_back(std::make_pair(
        newstrval("_json"), registry_module("_json")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_string"), registry_module("_string")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_encoding"), registry_module("_encoding")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_unicode"), registry_module("_unicode")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_regex"), registry_module("_regex")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_time"), registry_module("_time")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_random"), registry_module("_random")));
    value_t *math_module = registry_module("_math");
    dict_value_t *math_dict = (dict_value_t *)math_module;
    math_dict->payload->items.push_back(std::make_pair(
        newstrval("pi"), newfloatval(3.14159265358979323846)));
    math_dict->payload->items.push_back(std::make_pair(
        newstrval("e"), newfloatval(2.71828182845904523536)));
    math_dict->payload->items.push_back(std::make_pair(
        newstrval("tau"), newfloatval(6.28318530717958647692)));
    root->payload->items.push_back(std::make_pair(
        newstrval("_math"), math_module));
    if (stdlib::std_feature_enabled(stdlib::std_feature::tensor)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_complex"), registry_module("_complex")));
        root->payload->items.push_back(std::make_pair(
            newstrval("_tensor"), registry_module("_tensor")));
        root->payload->items.push_back(std::make_pair(
            newstrval("_linalg"), registry_module("_linalg")));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_console"), registry_module("_console")));
    value_t *io_module = registry_module("_io");
    dict_value_t *io_dict = (dict_value_t *)io_module;
    io_dict->payload->items.push_back(std::make_pair(
        newstrval("stdin"),
        new_stdio_stream_value(stdin, "stdin", true, false)));
    io_dict->payload->items.push_back(std::make_pair(
        newstrval("stdout"),
        new_stdio_stream_value(stdout, "stdout", false, true)));
    io_dict->payload->items.push_back(std::make_pair(
        newstrval("stderr"),
        new_stdio_stream_value(stderr, "stderr", false, true)));
    root->payload->items.push_back(std::make_pair(
        newstrval("_io"), io_module));
    root->payload->items.push_back(std::make_pair(
        newstrval("_fs"), registry_module("_fs")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_env"), registry_module("_env")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_sys"), registry_module("_sys")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_crypto"), registry_module("_crypto")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_password"), registry_module("_password")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_compress"), registry_module("_compress")));
    if (stdlib::std_feature_enabled(stdlib::std_feature::process)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_process"), registry_module("_process")));
        root->payload->items.push_back(std::make_pair(
            newstrval("_ipc_shared"), registry_module("_ipc_shared")));
        root->payload->items.push_back(std::make_pair(
            newstrval("_process_io"), registry_module("_process_io")));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_script"), registry_module("_script")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_path"), registry_module("_path")));
    if (stdlib::std_feature_enabled(stdlib::std_feature::threads)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_worker"), registry_module("_worker")));
        value_t *message_namespace = builtin_module({
            {"from", B_thread_message_from},
        });
        value_t *thread_module = registry_module("_thread");
        dict_append_item((struct dict_value_t *)thread_module,
                         newstrval("Message"), message_namespace);
        root->payload->items.push_back(std::make_pair(
            newstrval("_thread"), thread_module));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_gc"), registry_module("_gc")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_entry"), registry_module("_entry")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_type"), registry_module("_type")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_utils"), registry_module("_utils")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_ref"), registry_module("_ref")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_meta"), registry_module("_meta")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_enum"), registry_module("_enum")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_struct"), registry_module("_struct")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_deque"), registry_module("_deque")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_heap"), registry_module("_heap")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_set"), registry_module("_set")));
    if (stdlib::std_feature_enabled(stdlib::std_feature::net)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_net"), registry_module("_net")));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_ffi"), registry_module("_ffi")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_native"), registry_module("_native")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_module"), registry_module("_module")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_task"), registry_module("_task")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_generator"), registry_module("_generator")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_result"), registry_module("_result")));
    if (stdlib::std_feature_enabled(stdlib::std_feature::http_server)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_server"), registry_module("_server")));
    }
    if (stdlib::std_feature_enabled(stdlib::std_feature::http)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_http"), registry_module("_http")));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_db"), registry_module("_db")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_tls"), registry_module("_tls")));
    if (stdlib::std_feature_enabled(stdlib::std_feature::websocket)) {
        root->payload->items.push_back(std::make_pair(
            newstrval("_websocket"), registry_module("_websocket")));
    }
    root->payload->items.push_back(std::make_pair(
        newstrval("_error"), registry_module("_error")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_assert"), registry_module("_assert")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_log"), registry_module("_log")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_kv_rocks"), registry_module("_kv_rocks")));
    root->payload->items.push_back(std::make_pair(
        newstrval("_kv_leveldb"), registry_module("_kv_leveldb")));
    return (value_t *)root;
}

} // namespace

value_t *build_namespace() { return build_namespace_impl(); }

struct std_adapter_binding {
    const char *module;
    const char *name;
    const char *export_name;
};

const std_adapter_binding kStdAdapterBindings[] = {
    {"_list", "slice", "adapter_list_slice"},
    {"_list", "sort", "adapter_list_sort"},
    {"_list", "sort_by", "adapter_list_sort_by"},
    {"_list", "is_sorted", "adapter_list_is_sorted"},
    {"_list", "top_k", "adapter_list_top_k"},
    {"_list", "binary_search", "adapter_list_binary_search"},
    {"_list", "reduce", "adapter_list_reduce"},
    {"_dict", "get", "adapter_dict_get"},
    {"_bytes", "slice", "adapter_bytes_slice"},
};

value_t *take_adapter_export(dict_value_t *adapter, const char *name) {
    if (!adapter || !name)
        return NULL;
    for (const auto &entry : adapter->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((const string_value_t *)entry.first)->value,
                        name) == 0)
            return dupval(entry.second);
    }
    return NULL;
}

bool replace_module_function(dict_value_t *root, const char *module,
                             const char *name, value_t *wrapper) {
    if (!root || !module || !name || !wrapper)
        return false;
    for (auto &module_entry : root->payload->items) {
        if (module_entry.first->type != T_string ||
            std::strcmp(((const string_value_t *)module_entry.first)->value,
                        module) != 0)
            continue;
        if (module_entry.second->type != T_dict)
            return false;
        dict_value_t *functions = (dict_value_t *)module_entry.second;
        for (auto &entry : functions->payload->items) {
            if (entry.first->type == T_string &&
                std::strcmp(((const string_value_t *)entry.first)->value,
                            name) == 0) {
                freeval(entry.second);
                entry.second = wrapper;
                dict_invalidate_index(functions);
                return true;
            }
        }
        return false;
    }
    return false;
}

bool install_adapters(value_t *root, const adapter_parser &parse,
                      std::string &error) {
    value_t *adapter = NULL;
    if (!parse(kStdContainerAdapterSource, "<std.adapter>",
               "container_adapter", "std.adapter", adapter, error))
        return false;

    dict_value_t *adapter_dict = (dict_value_t *)adapter;
    for (const std_adapter_binding &binding : kStdAdapterBindings) {
        value_t *wrapper =
            take_adapter_export(adapter_dict, binding.export_name);
        if (!wrapper ||
            !replace_module_function((dict_value_t *)root, binding.module,
                                     binding.name, wrapper)) {
            if (wrapper)
                freeval(wrapper);
            freeval(adapter);
            error = std::string("std adapter could not install ") +
                    binding.module + "." + binding.name;
            return false;
        }
    }
    freeval(adapter);
    return true;
}

} // namespace stdlib
} // namespace ski
