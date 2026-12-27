#include "ski_engine.h"
#include "ski_engine_embed.h"

#include "ast.h"
#include "builtins.h"
#include "diagnostics.h"
#include "dict.h"
#include "embed_image.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc.h"
#include "http.h"
#include "http2.h"
#include "image_store.h"
#include "native_async.h"
#include "native_provider.h"
#include "net.h"
#include "package.h"
#include "platform.h"
#include "path.h"
#include "process_spawn.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "source_encoding.h"
#include "structtype.h"
#include "task.h"
#include "typecheck.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"
#ifndef SKI_ENGINE_EMBEDDED
#include "compiler.h"
#include "script_eval.h"
#endif

#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

struct embedded_state {
    ski_engine_embedded_image descriptor{};
    std::string appended_payload;
    ski::bc::store::embed_image embed;
    ski::bc::store::application_image image;
    std::unique_ptr<ski::aot::native_provider> native_provider_holder;
    bool native_level = false;
    bool started = false;
};

struct ski_engine {
    ski_context hooks;
    eval_context context;
    std::thread::id owner;
    std::string last_error_kind;
    std::string last_error_message;
    void (*error_callback)(void *, const char *, const char *);
    void *userdata;
    std::string source_name;
    std::string source_path;
    std::vector<std::string> package_paths;
    std::unique_ptr<embedded_state> embedded;
    /* Async host work: ids handed to the host, completed on this thread by
     * posted callbacks. */
    std::mutex task_mutex;
    std::unordered_map<uint64_t, task_ptr> pending_tasks;
    std::atomic<uint64_t> next_task_id{1};
};

namespace {

/* v1 supports one live engine per thread. */
SKI_THREAD_LOCAL bool engine_active = false;
SKI_THREAD_LOCAL ski_engine *engine_active_ptr = nullptr;

std::mutex module_mutex;
bool modules_ready = false;

struct embedded_registry_state {
    std::mutex mutex;
    ski_engine_embedded_image image{};
    bool has_image = false;
};

embedded_registry_state &embedded_registry() {
    static embedded_registry_state state;
    return state;
}

static std::string current_module_path() {
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&current_module_path),
                            &module)) {
        return {};
    }
    std::wstring buffer(260, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(
            module, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0)
            return {};
        if (len < buffer.size() - 1) {
            buffer.resize(len);
            return ski::path_to_utf8(std::filesystem::path(buffer));
        }
        buffer.resize(buffer.size() * 2);
    }
#else
    Dl_info info;
    if (dladdr(reinterpret_cast<void *>(&current_module_path), &info) == 0 ||
        !info.dli_fname || !*info.dli_fname) {
        return {};
    }
    return info.dli_fname;
#endif
}

static bool load_appended_skie(std::string &out, std::string &error) {
    out.clear();
    const std::string path = current_module_path();
    if (path.empty())
        return false;
    std::ifstream in(std::filesystem::path(ski::path_from_utf8(path)),
                     std::ios::binary);
    if (!in)
        in.open(path, std::ios::binary);
    if (!in)
        return false;
    in.seekg(0, std::ios::end);
    const std::streamoff total = in.tellg();
    const std::streamoff trailer_size = static_cast<std::streamoff>(
        ski::bc::store::kPackedSkiEmbedTrailerSize);
    if (total < trailer_size)
        return false;
    char trailer[16] = {};
    in.seekg(total - trailer_size);
    if (!in.read(trailer, sizeof(trailer)))
        return false;
    if (std::memcmp(trailer + 8, ski::bc::store::kPackedSkiEmbedMagic, 8) != 0)
        return false;
    std::uint64_t size = 0;
    for (int i = 0; i < 8; ++i)
        size |= static_cast<std::uint64_t>(static_cast<unsigned char>(trailer[i]))
                << (8 * i);
    if (size > static_cast<std::uint64_t>(total - trailer_size) ||
        size > 512ull * 1024 * 1024) {
        error = "appended .skie payload is invalid";
        return false;
    }
    out.assign(static_cast<std::size_t>(size), '\0');
    in.seekg(total - trailer_size - static_cast<std::streamoff>(size));
    if (!in.read(out.data(), static_cast<std::streamsize>(size))) {
        out.clear();
        error = "failed to read appended .skie payload";
        return false;
    }
    return true;
}

bool copy_registered_embedding(ski_engine_embedded_image &out) {
    embedded_registry_state &registry = embedded_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (!registry.has_image)
        return false;
    out = registry.image;
    return true;
}

bool prepare_application_image(embedded_state &state) {
    const ski::bc::store::embed_image &embed = state.embed;
    ski::bc::store::application_image &image = state.image;
    image = ski::bc::store::application_image{};
    image.fingerprint.format_version =
        static_cast<std::uint32_t>(ski::bc::store::kFormatVersion);
    image.fingerprint.runtime_abi_hash = embed.runtime_abi_hash;
    image.fingerprint.bytecode_ir_codec_version = embed.bytecode_ir_codec_version;
    image.fingerprint.std_hash = embed.std_fingerprint;
    image.fingerprint.typecheck_mode = embed.typecheck_mode;
    image.fingerprint.build_id = embed.build_id;
    image.entry.source_name = embed.source_name;
    image.entry.source = std::string_view();
    image.entry.source_size = 0;
    image.entry.line_count = embed.line_count;
    image.entry.ir_count =
        static_cast<std::uint32_t>(embed.entry_irs.size());
    image.entry.irs.reserve(embed.entry_irs.size());
    for (const std::string &ir : embed.entry_irs)
        image.entry.irs.push_back(ir);
    const ski_engine_embedded_native_provider *native =
        state.native_level ? state.descriptor.native_provider : nullptr;
    if (native && native->entry_code_ids &&
        native->entry_code_count == embed.entry_irs.size()) {
        image.entry.native_code_ids.resize(native->entry_code_count);
        for (std::size_t i = 0; i < native->entry_code_count; ++i) {
            std::memcpy(image.entry.native_code_ids[i].data(),
                        native->entry_code_ids[i], 16);
        }
    }
    image.modules.reserve(embed.modules.size());
    for (std::size_t i = 0; i < embed.modules.size(); ++i) {
        const ski::bc::store::embed_image_module &module =
            embed.modules[i];
        ski::bc::store::image_module converted;
        converted.path = module.path;
        converted.version = module.version;
        converted.key = module.key;
        converted.source_name = module.source_name;
        converted.payload = module.payload;
        converted.stored_kind = 1;
        converted.stored_size =
            static_cast<std::uint32_t>(module.payload.size());
        if (native && native->module_code_ids &&
            native->module_code_count == embed.modules.size()) {
            std::memcpy(converted.native_code_id.data(),
                        native->module_code_ids[i], 16);
            converted.has_native_code_id = true;
        }
        image.modules.push_back(std::move(converted));
    }
    image.hermetic = true;
    image.compressed = false;
    image.native_provider.clear();
    return true;
}

struct value_t *engine_call(struct value_t *callee,
                            std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

struct value_t *engine_call_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin(functype, args);
}

struct value_t *engine_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_raw(functype, args);
}

void set_error(ski_engine *engine, const std::string &kind,
               const std::string &message) {
    if (!engine)
        return;
    engine->last_error_kind = kind;
    engine->last_error_message = message;
    if (engine->error_callback)
        engine->error_callback(engine->userdata, kind.c_str(),
                               message.c_str());
}

void set_error_from_value(ski_engine *engine, struct value_t *error) {
    if (!engine)
        return;
    if (error && error->type == T_error) {
        const error_value_t *value = (const error_value_t *)error;
        set_error(engine, value->kind, value->message);
    } else {
        set_error(engine, "script.eval", "script evaluation failed");
    }
}

bool check_engine(ski_engine *engine, const char *operation) {
    if (!engine)
        return false;
    if (engine->owner != std::this_thread::get_id()) {
        set_error(engine, "engine.thread",
                  std::string(operation) +
                      " must be called from the engine owner thread");
        return false;
    }
    return true;
}

bool ensure_modules(std::string &error) {
    std::lock_guard<std::mutex> lock(module_mutex);
    if (modules_ready)
        return true;
    if (!builtins_register_modules(error))
        return false;
    modules_ready = true;
    return true;
}

ski::typecheck::Mode typecheck_mode(int configured) {
    switch (configured) {
        case 0:
            return ski::typecheck::Mode::Off;
        case 1:
            return ski::typecheck::Mode::Loose;
        case 3:
            return ski::typecheck::Mode::Strict;
        case 2:
        default:
            return ski::typecheck::Mode::Warn;
    }
}

void shutdown_engine() {
    eval_run_root_defers();
    fiber_disable_generator_warnings();
    task_shutdown();
    fiber_shutdown();
#ifdef SKI_ENABLE_HTTP
    http_shutdown();
#endif
#ifdef SKI_ENABLE_HTTP2
    http2_shutdown();
#endif
#ifdef SKI_ENABLE_NET
    net_shutdown();
#endif
    donescope();
    package_clear_import_seeds();
    ref_shutdown();
    ast_thread_shutdown();
    process_spawn_shutdown();
    ski_vm_shutdown();
    ski::bc::store::uninstall_active_image();
    ski::bc::store::set_active_image_path(std::string());
    ski::aot::set_active_native_provider(nullptr);
    structtype_shutdown();
    event_loop_shutdown();
    process_spawn_finish();
    set_active_eval_context(nullptr);
    ski_context_set(nullptr);
    value_runtime_thread_shutdown();
}

} // namespace

extern "C" {

void ski_embed_register_image(const ski_engine_embedded_image *image) {
    if (!image || image->version != SKI_ENGINE_EMBEDDED_IMAGE_VERSION ||
        !image->data || image->size == 0 ||
        (image->level != SKI_ENGINE_LEVEL_BYTECODE &&
         image->level != SKI_ENGINE_LEVEL_NATIVE))
        return;
    embedded_registry_state &registry = embedded_registry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.image = *image;
    registry.has_image = true;
}

void ski_engine_config_init(ski_engine_config *config) {
    if (!config)
        return;
    std::memset(config, 0, sizeof(*config));
    config->size = sizeof(*config);
    config->typecheck = 2;
}

ski_engine *ski_engine_new(const ski_engine_config *config) {
    if (config && config->size != 0 &&
        config->size < sizeof(ski_engine_config))
        return nullptr;
    if (config && config->package_path_count > 0 && !config->package_paths)
        return nullptr;

    if (engine_active)
        return nullptr;

    ski_engine *engine = new (std::nothrow) ski_engine();
    if (!engine)
        return nullptr;
    if (config) {
        engine->error_callback = config->error;
        engine->userdata = config->userdata;
        engine->source_name =
            config->source_name ? config->source_name : "<engine>";
        engine->source_path = config->source_path ? config->source_path : "";
        if (config->package_paths) {
            engine->package_paths.reserve(config->package_path_count);
            for (size_t i = 0; i < config->package_path_count; ++i) {
                if (config->package_paths[i])
                    engine->package_paths.emplace_back(config->package_paths[i]);
            }
        }
    } else {
        engine->source_name = "<engine>";
    }

    platform_init();
    g_interactive = false;
    ski::typecheck::set_mode(
        typecheck_mode(config ? config->typecheck : 2));

    engine->hooks = {engine_call, engine_call_builtin,
                     engine_call_builtin_raw, runtime_error_report};
    ski::native_async::install(&engine->hooks);
    ski_context_set(&engine->hooks);
#ifndef SKI_ENGINE_EMBEDDED
    /* Full embedding links the frontend; install the compiler seam. */
    install_frontend_source_hooks();
#endif

    std::string module_error;
    if (!ensure_modules(module_error)) {
        set_error(engine, "engine.setup", module_error);
        ski_context_set(nullptr);
        delete engine;
        return nullptr;
    }

    ski_engine_embedded_image descriptor{};
    bool has_descriptor = copy_registered_embedding(descriptor);
    std::string appended_payload;
    std::string appended_error;
    if (!has_descriptor) {
        if (load_appended_skie(appended_payload, appended_error) &&
            !appended_payload.empty()) {
            std::memset(&descriptor, 0, sizeof(descriptor));
            descriptor.size = static_cast<uint32_t>(appended_payload.size());
            descriptor.data =
                reinterpret_cast<const unsigned char *>(appended_payload.data());
            descriptor.level = SKI_ENGINE_LEVEL_BYTECODE;
            has_descriptor = true;
        } else if (!appended_error.empty()) {
            set_error(engine, "engine.embed", appended_error);
            ski_context_set(nullptr);
            delete engine;
            return nullptr;
        }
    }
    if (has_descriptor) {
        auto state = std::make_unique<embedded_state>();
        state->appended_payload = std::move(appended_payload);
        if (!state->appended_payload.empty()) {
            descriptor.data = reinterpret_cast<const unsigned char *>(
                state->appended_payload.data());
            descriptor.size = static_cast<uint32_t>(state->appended_payload.size());
        }
        state->descriptor = descriptor;
        state->native_level =
            descriptor.level == SKI_ENGINE_LEVEL_NATIVE;
#ifdef SKI_NATIVE_AOT_RUNTIME
        if (!state->native_level) {
            set_error(engine, "engine.embed",
                      "native embedded runtime requires a native image");
            ski_context_set(nullptr);
            delete engine;
            return nullptr;
        }
#else
        if (state->native_level) {
            set_error(engine, "engine.embed",
                      "native embedded image requires a native runtime");
            ski_context_set(nullptr);
            delete engine;
            return nullptr;
        }
#endif
        ski::bc::store::embed_error embed_error;
        const ski::bc::store::embed_runtime_profile expected =
            ski::bc::store::current_embed_runtime_profile();
        if (!ski::bc::store::decode_embed_image(
                std::string_view(
                    reinterpret_cast<const char *>(descriptor.data),
                    descriptor.size),
                expected, state->embed, embed_error, true)) {
            set_error(engine,
                      ski::bc::store::embed_error_kind_name(embed_error.kind),
                      embed_error.message);
            ski_context_set(nullptr);
            delete engine;
            return nullptr;
        }
        prepare_application_image(*state);
        if (state->native_level) {
#ifdef SKI_NATIVE_AOT_RUNTIME
            const ski_engine_embedded_native_provider *native =
                descriptor.native_provider;
            if (!native ||
                native->version !=
                    SKI_ENGINE_EMBEDDED_NATIVE_PROVIDER_VERSION ||
                !native->entry_table || !native->manifest) {
                set_error(engine, "engine.embed",
                          "native embedded image has no static provider");
                ski_context_set(nullptr);
                delete engine;
                return nullptr;
            }
            state->native_provider_holder =
                std::make_unique<ski::aot::native_provider>();
            std::string native_error;
            if (!state->native_provider_holder->attach_static(
                    static_cast<const ski_aot_entry_table *>(
                        native->entry_table),
                    static_cast<const ski_aot_manifest *>(
                        native->manifest),
                    native_error)) {
                set_error(engine, "embed.runtime", native_error);
                ski_context_set(nullptr);
                delete engine;
                return nullptr;
            }
#endif
        }
        engine->embedded = std::move(state);
    }

    package_configure(engine->source_path, engine->package_paths);
    set_active_eval_context(&engine->context);
    eval_begin_root_defers();
    initscope();
    ski_vm_ensure_host();
    if (engine->embedded) {
        ski::bc::store::install_active_image(engine->embedded->image);
        ski::bc::store::set_active_image_path(std::string());
#ifndef SKI_NATIVE_AOT_RUNTIME
        if (!engine->embedded->native_level)
            ski_vm_set_enabled(true);
#else
        if (engine->embedded->native_provider_holder) {
            ski::aot::set_active_native_provider(
                engine->embedded->native_provider_holder.get());
        }
#endif
    }
    package_install_default_std();
    engine->owner = std::this_thread::get_id();
    engine_active = true;
    engine_active_ptr = engine;
    return engine;
}

void ski_engine_free(ski_engine *engine) {
    if (!engine)
        return;
    if (engine->owner != std::this_thread::get_id()) {
        set_error(engine, "engine.thread",
                  "ski_engine_free must be called from the owner thread");
        return;
    }
    shutdown_engine();
    {
        std::lock_guard<std::mutex> lock(engine->task_mutex);
        engine->pending_tasks.clear();
    }
    engine_active = false;
    engine_active_ptr = nullptr;
    delete engine;
}

const char *ski_engine_last_error_kind(const ski_engine *engine) {
    return engine ? engine->last_error_kind.c_str() : "";
}

const char *ski_engine_last_error_message(const ski_engine *engine) {
    return engine ? engine->last_error_message.c_str() : "";
}

#ifndef SKI_ENGINE_EMBEDDED
static ski_status engine_eval(ski_engine *engine, const char *source,
                               ski_value **result) {
    if (result)
        *result = nullptr;
    if (!check_engine(engine, "ski_engine_eval"))
        return SKI_ERROR;
    if (!source) {
        set_error(engine, "engine.argument", "source must not be null");
        return SKI_ERROR;
    }

    script_eval_options options;
    options.source_name = engine->source_name;
    options.package_name = "engine";
    options.module_name = engine->source_name;
    options.isolated_scope = false;
    options.typecheck = true;
    options.collect_diagnostics = true;

    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    struct value_t *value = nullptr;
    std::string error;
    const bool ok = script_eval(source, options, value, error);
    eval_capture_result captured = eval_capture_end(snapshot);

    if (!ok || captured.failed) {
        if (captured.failed)
            set_error_from_value(engine, captured.error);
        else
            set_error(engine, "script.eval", error);
        freeval(value);
        freeval(captured.error);
        return SKI_ERROR;
    }
    freeval(captured.error);
    if (result)
        *result = (ski_value *)value;
    else
        freeval(value);
    return SKI_OK;
}
#endif

static ski_status engine_invoke(ski_engine *engine,
                               const ski_value *callee,
                               const ski_value *const *args, size_t argc,
                               ski_value **result) {
    if (result)
        *result = nullptr;
    if (!check_engine(engine, "ski_engine_call"))
        return SKI_ERROR;
    if (!callee || (argc > 0 && !args)) {
        set_error(engine, "engine.argument",
                  "callee and arguments must not be null");
        return SKI_ERROR;
    }

    std::vector<struct value_t *> call_args;
    call_args.reserve(argc);
    for (size_t i = 0; i < argc; ++i)
        call_args.push_back(dupval((struct value_t *)args[i]));

    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    struct value_t *value =
        call_value_args((struct value_t *)callee, std::move(call_args));
    eval_capture_result captured = eval_capture_end(snapshot);
    if (captured.failed) {
        set_error_from_value(engine, captured.error);
        freeval(captured.error);
        freeval(value);
        return SKI_ERROR;
    }
    freeval(captured.error);
    if (!value) {
        /* A host callback may already have set a specific error. */
        if (engine->last_error_kind.empty())
            set_error(engine, "script.call", "call failed");
        return SKI_ERROR;
    }
    if (result)
        *result = (ski_value *)value;
    else
        freeval(value);
    return SKI_OK;
}

static ski_value *engine_lookup_global(ski_engine *engine, const char *name) {
    if (!check_engine(engine, "ski_engine_global") || !name)
        return nullptr;
    struct value_t *value = lookup_global_symbol(name);
    return value ? (ski_value *)dupval(value) : nullptr;
}

void ski_engine_value_free(ski_engine *engine, ski_value *value) {
    if (!value)
        return;
    if (!engine || engine != engine_active_ptr)
        return;
    if (engine->owner != std::this_thread::get_id()) {
        set_error(engine, "engine.thread",
                  "ski_engine_value_free must be called on the engine owner "
                  "thread");
        return;
    }
    freeval((struct value_t *)value);
}

ski_value *ski_engine_value_dup(ski_engine *engine,
                                    const ski_value *value) {
    if (!value)
        return nullptr;
    if (!engine || engine != engine_active_ptr)
        return nullptr;
    if (engine->owner != std::this_thread::get_id()) {
        set_error(engine, "engine.thread",
                  "ski_engine_value_dup must be called on the engine owner "
                  "thread");
        return nullptr;
    }
    return (ski_value *)dupval((struct value_t *)value);
}

ski_value *ski_engine_null(ski_engine *engine) {
    return check_engine(engine, "ski_engine_null")
               ? (ski_value *)newnull()
               : nullptr;
}

ski_value *ski_engine_bool(ski_engine *engine, int value) {
    return check_engine(engine, "ski_engine_bool")
               ? (ski_value *)newboolval(value != 0)
               : nullptr;
}

ski_value *ski_engine_int(ski_engine *engine, int64_t value) {
    return check_engine(engine, "ski_engine_int")
               ? (ski_value *)newintval((long long)value)
               : nullptr;
}

ski_value *ski_engine_float(ski_engine *engine, double value) {
    return check_engine(engine, "ski_engine_float")
               ? (ski_value *)newfloatval(value)
               : nullptr;
}

ski_value *ski_engine_string(ski_engine *engine, const char *value) {
    if (!check_engine(engine, "ski_engine_string") || !value)
        return nullptr;
    return (ski_value *)newstrval(value);
}

ski_value *ski_engine_bytes(ski_engine *engine, const void *data,
                                size_t len) {
    if (!check_engine(engine, "ski_engine_bytes") || (len > 0 && !data))
        return nullptr;
    return (ski_value *)newbytesval(
        std::string((const char *)data ? (const char *)data : "", len));
}

ski_value *ski_engine_list(ski_engine *engine) {
    return check_engine(engine, "ski_engine_list")
               ? (ski_value *)newlistval()
               : nullptr;
}

ski_value *ski_engine_dict(ski_engine *engine) {
    return check_engine(engine, "ski_engine_dict")
               ? (ski_value *)newdictval()
               : nullptr;
}

int ski_engine_is_null(const ski_value *value) {
    return !value || ((const struct value_t *)value)->type == T_null;
}

int ski_engine_as_bool(const ski_value *value, int *out) {
    if (!value || ((const struct value_t *)value)->type != T_bool)
        return 0;
    if (out)
        *out = ((const bool_value_t *)value)->value ? 1 : 0;
    return 1;
}

int ski_engine_as_int(const ski_value *value, int64_t *out) {
    if (!value || ((const struct value_t *)value)->type != T_int)
        return 0;
    if (out)
        *out = (int64_t)((const int_value_t *)value)->value;
    return 1;
}

int ski_engine_as_float(const ski_value *value, double *out) {
    if (!value || ((const struct value_t *)value)->type != T_float)
        return 0;
    if (out)
        *out = ((const float_value_t *)value)->value;
    return 1;
}

const char *ski_engine_as_string(const ski_value *value) {
    if (!value || ((const struct value_t *)value)->type != T_string)
        return nullptr;
    return ((const string_value_t *)value)->value;
}

const void *ski_engine_as_bytes(const ski_value *value, size_t *len) {
    if (!value || ((const struct value_t *)value)->type != T_bytes)
        return nullptr;
    const bytes_value_t *bytes = (const bytes_value_t *)value;
    if (len)
        *len = bytes->value.size();
    return bytes->value.data();
}

size_t ski_engine_list_len(const ski_value *value) {
    if (!value || ((const struct value_t *)value)->type != T_list)
        return 0;
    return ((const list_value_t *)value)->payload->items.size();
}

ski_value *ski_engine_list_get(ski_engine *engine,
                                   const ski_value *list, size_t index) {
    if (!check_engine(engine, "ski_engine_list_get"))
        return nullptr;
    if (!list || ((const struct value_t *)list)->type != T_list)
        return nullptr;
    const list_value_t *items = (const list_value_t *)list;
    if (index >= items->payload->items.size())
        return nullptr;
    return (ski_value *)dupval(items->payload->items[index]);
}

int ski_engine_list_push(ski_engine *engine, ski_value *list,
                           ski_value *item) {
    if (!check_engine(engine, "ski_engine_list_push"))
        return 0;
    if (!list || ((struct value_t *)list)->type != T_list || !item)
        return 0;
    list_value_t *items = (list_value_t *)list;
    if (items->payload->frozen)
        return 0;
    items->payload->items.push_back((struct value_t *)item);
    return 1;
}

size_t ski_engine_dict_len(const ski_value *value) {
    if (!value || ((const struct value_t *)value)->type != T_dict)
        return 0;
    return ((const dict_value_t *)value)->payload->items.size();
}

static struct value_t *dict_find(struct dict_value_t *dict, const char *key) {
    for (auto &entry : dict->payload->items) {
        if (entry.first && entry.first->type == T_string &&
            std::strcmp(((string_value_t *)entry.first)->value, key) == 0)
            return entry.second;
    }
    return nullptr;
}

ski_value *ski_engine_dict_get(ski_engine *engine,
                                   const ski_value *dict,
                                   const char *key) {
    if (!check_engine(engine, "ski_engine_dict_get") || !dict || !key)
        return nullptr;
    if (((const struct value_t *)dict)->type != T_dict)
        return nullptr;
    struct value_t *value = dict_find((dict_value_t *)dict, key);
    return value ? (ski_value *)dupval(value) : nullptr;
}

int ski_engine_dict_set(ski_engine *engine, ski_value *dict,
                          const char *key, ski_value *value) {
    if (!check_engine(engine, "ski_engine_dict_set") || !dict || !key ||
        !value)
        return 0;
    if (((struct value_t *)dict)->type != T_dict)
        return 0;
    dict_value_t *object = (dict_value_t *)dict;
    for (auto &entry : object->payload->items) {
        if (entry.first && entry.first->type == T_string &&
            std::strcmp(((string_value_t *)entry.first)->value, key) == 0) {
            freeval(entry.second);
            entry.second = (struct value_t *)value;
            return 1;
        }
    }
    dict_append_item(object, newstrval(key), (struct value_t *)value);
    return 1;
}

uint64_t ski_engine_task_new(ski_engine *engine, ski_value **task);

namespace {

value_t *dict_member(dict_value_t *dict, const std::string &name) {
    if (!dict)
        return nullptr;
    for (auto &entry : dict->payload->items) {
        if (entry.first && entry.first->type == T_string &&
            name == ((string_value_t *)entry.first)->value)
            return entry.second;
    }
    return nullptr;
}

/* Host function state kept alive by the native value (and its owner handle). */
struct host_function_state {
    ski_engine *engine = nullptr;
    std::string name;
    void *userdata = nullptr;
    void (*finalize)(void *) = nullptr;
    ski_host_fn call = nullptr;
    int (*submit)(void *, ski_engine *, const ski_value *const *, size_t,
                  uint64_t) = nullptr;

    ~host_function_state() {
        if (finalize)
            finalize(userdata);
    }
};

/* State of one pending asynchronous completion. */
struct task_completion {
    ski_engine *engine = nullptr;
    uint64_t task_id = 0;
    value_t *result = nullptr;

    ~task_completion() {
        /* Only reaches here when the posted callback was cancelled. */
        freeval(result);
    }
};

void fail_pending_task(ski_engine *engine, uint64_t task_id,
                       const std::string &message) {
    task_ptr target;
    {
        std::lock_guard<std::mutex> lock(engine->task_mutex);
        auto found = engine->pending_tasks.find(task_id);
        if (found != engine->pending_tasks.end()) {
            target = found->second;
            engine->pending_tasks.erase(found);
        }
    }
    if (target)
        task_fail(target, message);
}

} // namespace

ski_value *ski_engine_native(ski_engine *engine,
                             const ski_host_function *function) {
    if (!check_engine(engine, "ski_engine_native"))
        return nullptr;
    if (!function || (!function->call && !function->submit) ||
        (function->call && function->submit)) {
        set_error(engine, "engine.argument",
                  "a host function needs exactly one of call or submit");
        return nullptr;
    }
    auto state = std::make_shared<host_function_state>();
    state->engine = engine;
    state->name = function->name ? function->name : "";
    state->userdata = function->userdata;
    state->finalize = function->finalize;
    state->call = function->call;
    state->submit = function->submit;
    auto invoke = [state](const std::vector<struct value_t *> &args)
        -> struct value_t * {
        std::vector<const ski_value *> views;
        views.reserve(args.size());
        for (struct value_t *arg : args)
            views.push_back((const ski_value *)arg);
        state->engine->last_error_kind.clear();
        state->engine->last_error_message.clear();
        if (state->call) {
            ski_value *result = state->call(
                state->userdata, state->engine, views.data(), views.size());
            if (!result) {
                std::string kind = state->engine->last_error_kind;
                std::string message = state->engine->last_error_message;
                if (kind.empty()) {
                    kind = "host.callback";
                    message = "host callback failed";
                }
                /* A C callback reports errors with a NULL return; raise them
                 * as a Ski runtime error so the failure propagates. */
                yyerror("%s: %s", kind.c_str(), message.c_str());
            }
            return (struct value_t *)result;
        }
        ski_value *task_value = nullptr;
        const uint64_t id = ski_engine_task_new(state->engine, &task_value);
        if (id == 0)
            return nullptr;
        if (!state->submit(state->userdata, state->engine, views.data(),
                           views.size(), id)) {
            fail_pending_task(
                state->engine, id,
                state->engine->last_error_kind.empty()
                    ? std::string("host task failed")
                    : state->engine->last_error_message);
            return (struct value_t *)task_value;
        }
        return (struct value_t *)task_value;
    };
    return (ski_value *)newnativeval(std::move(invoke), state);
}

ski_value *ski_engine_host_context(ski_engine *engine,
                                   const ski_host_function *functions,
                                   size_t function_count) {
    if (!check_engine(engine, "ski_engine_host_context"))
        return nullptr;
    if (function_count > 0 && !functions) {
        set_error(engine, "engine.argument", "functions must not be null");
        return nullptr;
    }
    ski_value *root = (ski_value *)newdictval();
    ((dict_value_t *)root)->payload->is_namespace = true;
    for (size_t i = 0; i < function_count; ++i) {
        const char *raw_name = functions[i].name;
        if (!raw_name || !*raw_name) {
            set_error(engine, "engine.argument", "host function name is empty");
            freeval((struct value_t *)root);
            return nullptr;
        }
        ski_value *native = ski_engine_native(engine, &functions[i]);
        if (!native) {
            freeval((struct value_t *)root);
            return nullptr;
        }
        std::vector<std::string> parts;
        const std::string name(raw_name);
        size_t start = 0;
        bool invalid = false;
        for (;;) {
            const size_t dot = name.find('.', start);
            const std::string part =
                name.substr(start, dot == std::string::npos
                                       ? std::string::npos
                                       : dot - start);
            if (part.empty()) {
                invalid = true;
                break;
            }
            parts.push_back(part);
            if (dot == std::string::npos)
                break;
            start = dot + 1;
        }
        if (invalid) {
            set_error(engine, "engine.argument",
                      "invalid host function name: " + name);
            freeval((struct value_t *)native);
            freeval((struct value_t *)root);
            return nullptr;
        }
        dict_value_t *current = (dict_value_t *)root;
        bool conflict = false;
        for (size_t p = 0; p + 1 < parts.size() && !conflict; ++p) {
            value_t *child = dict_member(current, parts[p]);
            if (!child) {
                child = (value_t *)newdictval();
                ((dict_value_t *)child)->payload->is_namespace = true;
                dict_append_item(current, newstrval(parts[p].c_str()), child);
            } else if (child->type != T_dict) {
                conflict = true;
                break;
            }
            current = (dict_value_t *)child;
        }
        if (!conflict && dict_member(current, parts.back()))
            conflict = true;
        if (conflict) {
            set_error(engine, "engine.argument",
                      "host function path conflicts with an existing value: " +
                          name);
            freeval((struct value_t *)native);
            freeval((struct value_t *)root);
            return nullptr;
        }
        dict_append_item(current, newstrval(parts.back().c_str()),
                         (struct value_t *)native);
    }
    return root;
}

int ski_engine_set_global(ski_engine *engine, const char *name,
                          ski_value *value) {
    if (!check_engine(engine, "ski_engine_set_global") || !name || !value) {
        set_error(engine, "engine.argument", "invalid global binding");
        return 0;
    }
    save_global_symbol(name, (struct value_t *)value);
    return 1;
}

void ski_engine_set_error(ski_engine *engine, const char *kind,
                          const char *message) {
    if (!engine)
        return;
    set_error(engine, kind ? kind : "host.error", message ? message : "");
}

uint64_t ski_engine_task_new(ski_engine *engine, ski_value **task) {
    if (task)
        *task = nullptr;
    if (!check_engine(engine, "ski_engine_task_new") || !task)
        return 0;
    task_ptr pending = task_create();
    if (!pending)
        return 0;
    const uint64_t id = engine->next_task_id.fetch_add(1);
    {
        std::lock_guard<std::mutex> lock(engine->task_mutex);
        engine->pending_tasks.emplace(id, pending);
    }
    *task = (ski_value *)new_task_value(pending);
    return id;
}

int ski_engine_task_post(ski_engine *engine, uint64_t task_id,
                         ski_value *result) {
    if (!engine || task_id == 0) {
        freeval((struct value_t *)result);
        return 0;
    }
    auto state = std::make_shared<task_completion>();
    state->engine = engine;
    state->task_id = task_id;
    state->result = (struct value_t *)result;
    auto deliver = [state](const std::vector<struct value_t *> &)
        -> struct value_t * {
        task_ptr target;
        {
            std::lock_guard<std::mutex> lock(state->engine->task_mutex);
            auto found = state->engine->pending_tasks.find(state->task_id);
            if (found != state->engine->pending_tasks.end()) {
                target = found->second;
                state->engine->pending_tasks.erase(found);
            }
        }
        value_t *delivered = state->result;
        state->result = nullptr;
        if (!target) {
            freeval(delivered);
            return newnull();
        }
        if (delivered && delivered->type == T_error)
            task_fail_error(target, delivered);
        else
            task_complete(target, delivered);
        return newnull();
    };
    value_t *callee = newnativeval(deliver, state);
    const ski_post_id id = ski::native_async::post_callback(
        &engine->hooks, callee, nullptr, 0);
    freeval(callee);
    return id == 0 ? 0 : 1;
}

uint64_t ski_engine_post(ski_engine *engine, ski_value *callee,
                         ski_value **args, size_t argc) {
    if (!engine || !callee)
        return 0;
    std::vector<const struct value_t *> views;
    views.reserve(argc);
    for (size_t i = 0; i < argc; ++i)
        views.push_back((const struct value_t *)args[i]);
    return (uint64_t)ski::native_async::post_callback(
        &engine->hooks, (const struct value_t *)callee, views.data(), argc);
}

int ski_engine_cancel_post(ski_engine *engine, uint64_t id) {
    if (!engine)
        return 0;
    return ski::native_async::cancel_post_callback(&engine->hooks,
                                                   (ski_post_id)id)
               ? 1
               : 0;
}

void ski_engine_run_pending(ski_engine *engine) {
    if (!check_engine(engine, "ski_engine_run_pending"))
        return;
    fiber_pump();
}

#ifndef SKI_ENGINE_EMBEDDED
ski_status ski_engine_run_file(ski_engine *engine, const char *path,
                               const char *entry,
                               const ski_host_function *functions,
                               size_t function_count, ski_value **result) {
    if (result)
        *result = nullptr;
    if (!check_engine(engine, "ski_engine_run_file"))
        return SKI_ERROR;
    if (!path || !*path) {
        set_error(engine, "engine.argument", "path must not be empty");
        return SKI_ERROR;
    }
    std::string source;
    std::string read_error;
    if (!load_source_file(path, source_encoding_get(), source, read_error)) {
        set_error(engine, "engine.io", read_error);
        return SKI_ERROR;
    }

    /* Run with the file's directory as the import base, then restore. */
    const std::string saved_name = engine->source_name;
    const std::string saved_path = engine->source_path;
    const std::filesystem::path file_path(path);
    const std::string directory =
        file_path.has_parent_path() ? file_path.parent_path().string()
                                   : std::string(".");
    package_configure(directory, engine->package_paths);
    engine->source_name = path;
    engine->source_path = directory;
    const ski_status status =
        engine_eval(engine, source.c_str(), entry ? nullptr : result);
    package_configure(saved_path, engine->package_paths);
    engine->source_name = saved_name;
    engine->source_path = saved_path;
    if (status != SKI_OK)
        return status;
    if (!entry || !*entry)
        return SKI_OK;

    ski_value *callee = engine_lookup_global(engine, entry);
    if (!callee) {
        set_error(engine, "engine.entry",
                  std::string("entry function not found: ") + entry);
        return SKI_ERROR;
    }
    ski_value *context = ski_engine_host_context(engine, functions,
                                                 function_count);
    if (!context) {
        ski_engine_value_free(engine, callee);
        return SKI_ERROR;
    }
    const ski_value *args[1] = {context};
    const ski_status call_status = engine_invoke(engine, callee, args, 1,
                                                   result);
    ski_engine_value_free(engine, context);
    ski_engine_value_free(engine, callee);
    return call_status;
}
#else
ski_status ski_engine_run_file(ski_engine *engine, const char *path,
                               const char *entry,
                               const ski_host_function *functions,
                               size_t function_count, ski_value **result) {
    (void)path;
    (void)entry;
    (void)functions;
    (void)function_count;
    if (result)
        *result = nullptr;
    if (!check_engine(engine, "ski_engine_run_file"))
        return SKI_ERROR;
    set_error(engine, "engine.unsupported",
              "source execution is not available in the embedded runtime");
    return SKI_ERROR;
}
#endif

#ifdef SKI_NATIVE_AOT_RUNTIME
static bool ensure_embedded_started(ski_engine *engine) {
    embedded_state *state = engine->embedded.get();
    if (!state) {
        set_error(engine, "engine.embed", "engine has no embedded image");
        return false;
    }
    if (state->started)
        return true;
    if (!state->native_provider_holder) {
        set_error(engine, "engine.embed",
                  "native embedded provider is not attached");
        return false;
    }
    ski::aot::native_provider *provider =
        state->native_provider_holder.get();
    if (state->image.entry.native_code_ids.size() !=
        state->image.entry.irs.size()) {
        set_error(engine, "engine.embed",
                  "native embedded image has no entry code ids");
        return false;
    }
    using entry_type = value_t *(*)(void *, value_t **);
    for (const std::array<std::uint8_t, 16> &bytes :
         state->image.entry.native_code_ids) {
        ski::ipc::CodeId id;
        id.bytes = bytes;
        const ski_aot_entry *native_entry = provider->find_code(id);
        ski::aot::native_metadata_function metadata;
        if (!native_entry || !native_entry->entry ||
            !provider->find_metadata(id, metadata) || !metadata.ir) {
            set_error(engine, "engine.entry",
                      "embedded image entry has no native implementation");
            return false;
        }
        const int errors_before = diag_error_count();
        ski::aot::native_call_scope scope(metadata.ir.get(), nullptr,
                                          true);
        value_t *value =
            ((entry_type)native_entry->entry)(provider->helpers(), nullptr);
        freeval(value);
        if (diag_error_count() != errors_before) {
            set_error(engine, "script.runtime",
                      "embedded native image entry execution failed");
            return false;
        }
    }
    state->started = true;
    return true;
}
#else
static bool ensure_embedded_started(ski_engine *engine) {
    embedded_state *state = engine->embedded.get();
    if (!state) {
        set_error(engine, "engine.embed", "engine has no embedded image");
        return false;
    }
    if (state->started)
        return true;
    bool ok = true;
    std::string decode_error;
    const int diag_before = diag_error_count();
    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    for (std::string_view payload : state->image.entry.irs) {
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        if (!ski_vm_decode_proto_payload(payload, ir, decode_error)) {
            set_error(engine, "embed.payload",
                      "invalid embedded entry BytecodeIr: " + decode_error);
            ok = false;
            break;
        }
        const int errors_before =
            active_eval_context().runtime_error_count;
        value_t *value = ski_vm_execute_proto(*ir);
        freeval(value);
        if (eval_control_pending())
            eval_finish_statement_control();
        maybe_collect_cycles();
        if (active_eval_context().runtime_error_count != errors_before ||
            diag_error_count() != diag_before) {
            set_error(engine, "script.runtime",
                      "embedded image entry execution failed");
            ok = false;
            break;
        }
    }
    eval_capture_result captured = eval_capture_end(snapshot);
    if (captured.failed) {
        if (ok)
            set_error_from_value(engine, captured.error);
        ok = false;
    }
    freeval(captured.error);
    if (!ok)
        return false;
    state->started = true;
    return true;
}
#endif

ski_status ski_engine_run_entry(ski_engine *engine, const char *entry,
                                const ski_host_function *functions,
                                size_t function_count, ski_value **result) {
    if (result)
        *result = nullptr;
    if (!check_engine(engine, "ski_engine_run_entry"))
        return SKI_ERROR;
    if (!engine->embedded) {
        set_error(engine, "engine.embed",
                  "engine library has no embedded image");
        return SKI_ERROR;
    }
    if (!ensure_embedded_started(engine))
        return SKI_ERROR;
    const char *selected = entry && *entry ? entry : nullptr;
    if (!selected && !engine->embedded->embed.entry_name.empty())
        selected = engine->embedded->embed.entry_name.c_str();
    if (!selected && engine->embedded->descriptor.default_entry &&
        *engine->embedded->descriptor.default_entry)
        selected = engine->embedded->descriptor.default_entry;
    if (!selected || !*selected) {
        set_error(engine, "engine.entry",
                  "embedded image has no default entry");
        return SKI_ERROR;
    }
    ski_value *callee = engine_lookup_global(engine, selected);
    if (!callee) {
        set_error(engine, "engine.entry",
                  std::string("entry function not found: ") + selected);
        return SKI_ERROR;
    }
    ski_value *context =
        ski_engine_host_context(engine, functions, function_count);
    if (!context) {
        ski_engine_value_free(engine, callee);
        return SKI_ERROR;
    }
    const ski_value *args[1] = {context};
    const ski_status call_status =
        engine_invoke(engine, callee, args, 1, result);
    ski_engine_value_free(engine, context);
    ski_engine_value_free(engine, callee);
    return call_status;
}

int ski_engine_embed_info(const ski_engine *const_engine,
                          ski_engine_image_info *out) {
    if (!const_engine)
        return 0;
    ski_engine *engine = const_cast<ski_engine *>(const_engine);
    if (!check_engine(engine, "ski_engine_embed_info"))
        return 0;
    if (!out) {
        set_error(engine, "engine.argument",
                  "ski_engine_embed_info output must not be null");
        return 0;
    }
    if (out->size < sizeof(*out)) {
        set_error(engine, "engine.argument",
                  "ski_engine_image_info size is too small");
        return 0;
    }
    if (!engine->embedded) {
        set_error(engine, "engine.embed",
                  "engine library has no embedded image");
        return 0;
    }
    const embedded_state &state = *engine->embedded;
    out->size = sizeof(*out);
    out->version = SKI_ENGINE_IMAGE_INFO_VERSION;
    out->format_version = state.embed.format_version;
    out->runtime_abi_hash = state.embed.runtime_abi_hash;
    out->bytecode_ir_codec_version = state.embed.bytecode_ir_codec_version;
    out->std_fingerprint = state.embed.std_fingerprint;
    out->profile = state.embed.profile;
    out->level = state.native_level ? 1u : 0u;
    out->reserved = 0;
    out->build_id = state.embed.build_id;
    if (!state.embed.entry_name.empty())
        out->default_entry = state.embed.entry_name.c_str();
    else if (state.descriptor.default_entry &&
             *state.descriptor.default_entry)
        out->default_entry = state.descriptor.default_entry;
    else
        out->default_entry = nullptr;
    if (!state.embed.source_name.empty())
        out->source_name = state.embed.source_name.c_str();
    else if (state.descriptor.source_name && *state.descriptor.source_name)
        out->source_name = state.descriptor.source_name;
    else
        out->source_name = nullptr;
    return 1;
}

} // extern "C"
