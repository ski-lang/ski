#include "ski_engine.h"

#include "ast.h"
#include "builtins.h"
#include "compiler.h"
#include "dict.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "http.h"
#include "http2.h"
#include "native_async.h"
#include "net.h"
#include "package.h"
#include "platform.h"
#include "process_spawn.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "script_eval.h"
#include "structtype.h"
#include "task.h"
#include "typecheck.h"
#include "valuetype.h"
#include "vm.h"

#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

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
};

namespace {

/* v1 supports one live engine per thread. */
thread_local bool engine_active = false;

std::mutex module_mutex;
bool modules_ready = false;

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
    structtype_shutdown();
    event_loop_shutdown();
    process_spawn_finish();
    set_active_eval_context(nullptr);
    ski_context_set(nullptr);
    value_runtime_thread_shutdown();
}

} // namespace

extern "C" {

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
    /* Embedding links the frontend; install the compiler seam it provides. */
    install_frontend_source_hooks();

    std::string module_error;
    if (!ensure_modules(module_error)) {
        set_error(engine, "engine.setup", module_error);
        ski_context_set(nullptr);
        delete engine;
        return nullptr;
    }

    package_configure(engine->source_path, engine->package_paths);
    set_active_eval_context(&engine->context);
    eval_begin_root_defers();
    initscope();
    package_install_default_std();
    engine->owner = std::this_thread::get_id();
    engine_active = true;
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
    engine_active = false;
    delete engine;
}

const char *ski_engine_last_error_kind(const ski_engine *engine) {
    return engine ? engine->last_error_kind.c_str() : "";
}

const char *ski_engine_last_error_message(const ski_engine *engine) {
    return engine ? engine->last_error_message.c_str() : "";
}

ski_status ski_engine_eval(ski_engine *engine, const char *source,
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

ski_status ski_engine_call(ski_engine *engine,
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
        set_error(engine, "script.call", "call failed");
        return SKI_ERROR;
    }
    if (result)
        *result = (ski_value *)value;
    else
        freeval(value);
    return SKI_OK;
}

ski_value *ski_engine_global(ski_engine *engine, const char *name) {
    if (!check_engine(engine, "ski_engine_global") || !name)
        return nullptr;
    struct value_t *value = lookup_global_symbol(name);
    return value ? (ski_value *)dupval(value) : nullptr;
}

void ski_engine_value_free(ski_engine *engine, ski_value *value) {
    (void)engine;
    freeval((struct value_t *)value);
}

ski_value *ski_engine_value_dup(ski_engine *engine,
                                    const ski_value *value) {
    (void)engine;
    return value ? (ski_value *)dupval((struct value_t *)value) : nullptr;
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

ski_value *ski_engine_string_len(ski_engine *engine, const char *value,
                                     size_t len) {
    if (!check_engine(engine, "ski_engine_string_len") || !value)
        return nullptr;
    return (ski_value *)newstrval(value, len);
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

} // extern "C"
