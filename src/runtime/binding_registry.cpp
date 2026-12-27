#include "binding_registry.h"

#include "dict.h"
#include "dynamic_library.h"
#include "runtime_context.h"
#include "symbol.h"
#include "value_ops.h"
#include "valuetype.h"

#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ski {

SKI_THREAD_LOCAL std::shared_ptr<void> current_module_owner;

namespace {

/* -------------------------------------------------------------------------
 * Value API
 * ---------------------------------------------------------------------- */

const value_t *as_value(const ski_value *value) {
    return reinterpret_cast<const value_t *>(value);
}

value_t *as_value(ski_value *value) {
    return reinterpret_cast<value_t *>(value);
}

ski_value *as_handle(value_t *value) {
    return reinterpret_cast<ski_value *>(value);
}

ski_status api_error(ski_context *ctx, const char *kind,
                       const char *message) {
    (void)ctx;
    (void)kind;
    yyerror("%s", message ? message : "native module error");
    return SKI_ERROR;
}

bool api_is_null(const ski_value *value) {
    return value && as_value(value)->type == T_null;
}

bool api_as_bool(const ski_value *value, bool *out) {
    if (!value || !out || as_value(value)->type != T_bool)
        return false;
    *out = ((const bool_value_t *)as_value(value))->value;
    return true;
}

bool api_as_int(const ski_value *value, int64_t *out) {
    if (!value || !out || as_value(value)->type != T_int)
        return false;
    *out = (int64_t)((const int_value_t *)as_value(value))->value;
    return true;
}

bool api_as_float(const ski_value *value, double *out) {
    if (!value || !out)
        return false;
    const value_t *v = as_value(value);
    if (v->type != T_int && v->type != T_float)
        return false;
    *out = as_double(v);
    return true;
}

const char *api_as_string(const ski_value *value) {
    if (!value || as_value(value)->type != T_string)
        return NULL;
    return ((const string_value_t *)as_value(value))->value;
}

const void *api_as_bytes(const ski_value *value, size_t *len) {
    if (!value || as_value(value)->type != T_bytes)
        return NULL;
    const std::string &bytes = ((const bytes_value_t *)as_value(value))->value;
    if (len)
        *len = bytes.size();
    return bytes.data();
}

ski_value *api_new_null(ski_context *ctx) {
    (void)ctx;
    return as_handle(newnull());
}

ski_value *api_new_bool(ski_context *ctx, bool value) {
    (void)ctx;
    return as_handle(newboolval(value));
}

ski_value *api_new_int(ski_context *ctx, int64_t value) {
    (void)ctx;
    return as_handle(newintval((long long)value));
}

ski_value *api_new_float(ski_context *ctx, double value) {
    (void)ctx;
    return as_handle(newfloatval(value));
}

ski_value *api_new_string(ski_context *ctx, const char *value) {
    (void)ctx;
    return as_handle(newstrval(value ? value : ""));
}

ski_value *api_new_string_len(ski_context *ctx, const char *data,
                                size_t len) {
    (void)ctx;
    if (len > 0 && !data)
        return NULL;
    return as_handle(newstrval(data, len));
}

ski_value *api_new_bytes(ski_context *ctx, const void *data, size_t len) {
    (void)ctx;
    if (len > 0 && !data)
        return NULL;
    return as_handle(newbytesval(std::string((const char *)data, len)));
}

struct c_userdata {
    const ski_native_type *type = nullptr;
    void *data = nullptr;
    std::shared_ptr<void> module_owner;

    ~c_userdata() {
        if (type && type->destroy)
            type->destroy(data);
    }
};

std::string c_describe(const void *payload) {
    const c_userdata *userdata = (const c_userdata *)payload;
    if (!userdata || !userdata->type)
        return "<userdata>";
    if (userdata->type->describe) {
        const char *text = userdata->type->describe(userdata->data);
        if (text)
            return text;
    }
    return userdata->type->name ? userdata->type->name : "<userdata>";
}

value_t *c_get_field(void *payload, const char *name) {
    c_userdata *userdata = (c_userdata *)payload;
    if (!userdata || !userdata->type || !userdata->type->get_field) {
        yyerror("userdata does not have named fields");
        return NULL;
    }
    return as_value(userdata->type->get_field(
        ski_context_current(), userdata->data, name));
}

bool c_set_field(void *payload, const char *name, value_t *value) {
    c_userdata *userdata = (c_userdata *)payload;
    if (!userdata || !userdata->type || !userdata->type->set_field) {
        yyerror("userdata fields are read-only");
        return false;
    }
    return userdata->type->set_field(ski_context_current(),
                                     userdata->data, name,
                                     as_handle(value)) == SKI_OK;
}

struct visit_bridge {
    const std::function<void(const value_t *)> *fn = nullptr;
};

void visit_thunk(void *ctx, const ski_value *value) {
    visit_bridge *bridge = (visit_bridge *)ctx;
    if (bridge && bridge->fn)
        (*bridge->fn)(as_value(value));
}

void c_for_each_child(
    const void *payload,
    const std::function<void(const value_t *)> &fn) {
    const c_userdata *userdata = (const c_userdata *)payload;
    if (!userdata || !userdata->type || !userdata->type->visit_children)
        return;
    visit_bridge bridge;
    bridge.fn = &fn;
    userdata->type->visit_children(userdata->data, &bridge, visit_thunk);
}

std::mutex &registry_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<const ski_native_type *, std::unique_ptr<native_type>>
    &type_metas() {
    static std::unordered_map<const ski_native_type *,
                              std::unique_ptr<native_type>>
        metas;
    return metas;
}

const native_type *meta_for(const ski_native_type *type) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    std::unique_ptr<native_type> &slot = type_metas()[type];
    if (!slot) {
        slot = std::make_unique<native_type>();
        slot->name = (type && type->name) ? type->name : "native";
        slot->describe = c_describe;
        slot->get_field = c_get_field;
        slot->set_field = c_set_field;
        slot->for_each_child = c_for_each_child;
    }
    return slot.get();
}

ski_value *api_new_userdata(ski_context *ctx,
                              const ski_native_type *type, void *data) {
    (void)ctx;
    if (!type) {
        api_error(ctx, "type", "new_userdata requires a type");
        return NULL;
    }
    if (data && !type->destroy) {
        api_error(ctx, "type",
                  "new_userdata with non-null data requires a destroy "
                  "callback");
        return NULL;
    }
    std::shared_ptr<c_userdata> payload = std::make_shared<c_userdata>();
    payload->type = type;
    payload->data = data;
    payload->module_owner = current_module_owner;
    return as_handle(newuserdataval(meta_for(type), payload));
}

size_t api_list_len(const ski_value *value) {
    if (!value || as_value(value)->type != T_list)
        return 0;
    return ((const list_value_t *)as_value(value))->payload->items.size();
}

ski_value *api_list_get(const ski_value *value, size_t index) {
    if (!value || as_value(value)->type != T_list)
        return NULL;
    const list_value_t *list = (const list_value_t *)as_value(value);
    if (index >= list->payload->items.size())
        return NULL;
    return as_handle(list->payload->items[index]);
}

bool api_list_push(ski_context *ctx, ski_value *list,
                   ski_value *value) {
    (void)ctx;
    if (!list || !value || as_value(list)->type != T_list)
        return false;
    ((list_value_t *)as_value(list))
        ->payload->items.push_back(as_value(value));
    return true;
}

size_t api_dict_len(const ski_value *value) {
    if (!value || as_value(value)->type != T_dict)
        return 0;
    return ((const dict_value_t *)as_value(value))->payload->items.size();
}

ski_value *api_dict_get(const ski_value *value, const char *key) {
    if (!value || !key || as_value(value)->type != T_dict)
        return NULL;
    const dict_value_t *dict = (const dict_value_t *)as_value(value);
    for (const auto &entry : dict->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((const string_value_t *)entry.first)->value, key) ==
                0)
            return as_handle(entry.second);
    }
    return NULL;
}

bool api_dict_set(ski_context *ctx, ski_value *dict, const char *key,
                  ski_value *value) {
    (void)ctx;
    if (!dict || !key || !value || as_value(dict)->type != T_dict)
        return false;
    dict_value_t *target = (dict_value_t *)as_value(dict);
    for (auto &entry : target->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((const string_value_t *)entry.first)->value, key) ==
                0) {
            freeval(entry.second);
            entry.second = as_value(value);
            dict_invalidate_index(target);
            return true;
        }
    }
    dict_append_item(target, newstrval(key), as_value(value));
    return true;
}

ski_value *api_dup_value(ski_context *ctx, const ski_value *value) {
    (void)ctx;
    return as_handle(dupval(const_cast<value_t *>(as_value(value))));
}

void api_free_value(ski_context *ctx, ski_value *value) {
    (void)ctx;
    freeval(as_value(value));
}

ski_value *api_call(ski_context *ctx, const ski_value *callee,
                      const ski_value *const *args, size_t argc) {
    (void)ctx;
    std::vector<value_t *> call_args;
    call_args.reserve(argc);
    for (size_t i = 0; i < argc; ++i)
        call_args.push_back(dupval(const_cast<value_t *>(as_value(args[i]))));
    return as_handle(
        ski_call_function(const_cast<value_t *>(as_value(callee)),
                            std::move(call_args)));
}

ski_value *api_new_list(ski_context *ctx) {
    (void)ctx;
    return as_handle((value_t *)newlistval());
}

ski_value *api_new_dict(ski_context *ctx) {
    (void)ctx;
    return as_handle((value_t *)newdictval());
}

bool api_as_userdata(const ski_value *value,
                     const ski_native_type *type, void **data) {
    if (!value || !type || as_value(value)->type != T_userdata)
        return false;
    const userdata_value_t *userdata =
        (const userdata_value_t *)as_value(value);
    if (userdata->meta != meta_for(type))
        return false;
    const c_userdata *payload = (const c_userdata *)userdata->data.get();
    if (!payload || payload->type != type)
        return false;
    if (data)
        *data = payload->data;
    return true;
}

ski_value *api_call_async(ski_context *ctx, ski_task_work_fn work,
                            ski_task_finish_fn finish,
                            ski_task_destroy_fn destroy, void *data) {
    if (!ctx || !ctx->call_async) {
        yyerror("native async tasks are not available");
        return NULL;
    }
    return as_handle(ctx->call_async(work, finish, destroy, data));
}

bool api_task_cancelled(ski_context *ctx, ski_value *task) {
    /* Deliberately usable from worker threads: only the task handle is read. */
    if (!task)
        return false;
    ski_context *owner = ctx ? ctx : ski_context_current();
    if (!owner || !owner->task_cancelled)
        return false;
    return owner->task_cancelled(as_value(task));
}

ski_post_id api_post_callback(ski_context *ctx, const ski_value *callee,
                                const ski_value *const *args, size_t argc) {
    if (!ctx || !ctx->post_callback) {
        yyerror("native posted callbacks are not available");
        return 0;
    }
    if (argc > 0 && !args) {
        yyerror("native post_callback requires an argument array");
        return 0;
    }
    std::vector<const value_t *> call_args;
    call_args.reserve(argc);
    for (size_t i = 0; i < argc; ++i)
        call_args.push_back(as_value(args[i]));
    return ctx->post_callback(ctx, as_value(callee), call_args.data(), argc);
}

bool api_cancel_post_callback(ski_context *ctx, ski_post_id id) {
    if (!ctx || !ctx->cancel_post_callback)
        return false;
    return ctx->cancel_post_callback(ctx, id);
}

const ski_api *api_table() {
    static const ski_api api = {
        SKI_MODULE_ABI_VERSION,
        sizeof(ski_api),
        api_error,
        api_is_null,
        api_as_bool,
        api_as_int,
        api_as_float,
        api_as_string,
        api_as_bytes,
        api_new_null,
        api_new_bool,
        api_new_int,
        api_new_float,
        api_new_string,
        api_new_bytes,
        api_new_userdata,
        api_list_len,
        api_list_get,
        api_list_push,
        api_dict_len,
        api_dict_get,
        api_dict_set,
        api_dup_value,
        api_free_value,
        api_call,
        api_new_list,
        api_new_dict,
        api_as_userdata,
        api_call_async,
        api_task_cancelled,
        api_new_string_len,
        api_post_callback,
        api_cancel_post_callback,
    };
    return &api;
}

/* -------------------------------------------------------------------------
 * Registry
 * ---------------------------------------------------------------------- */

struct module_state {
    const ski_module *module = nullptr;
    std::shared_ptr<dynamic_library> library;
    std::mutex init_mutex;
    bool initialized = false;
    bool finished = false;

    ~module_state() {
        if (!finished && initialized && module && module->fini &&
            ski_context_current())
            module->fini(ski_context_current());
        finished = true;
    }
};

struct registered_module {
    std::string import_path;
    std::string internal_key;
    std::shared_ptr<module_state> state;
};

std::vector<registered_module> &modules() {
    static std::vector<registered_module> entries;
    return entries;
}

registered_module *find_module(const std::string &name) {
    for (registered_module &entry : modules()) {
        if (entry.import_path == name)
            return &entry;
    }
    return NULL;
}

value_t *constant_value(const ski_constant &constant) {
    switch (constant.kind) {
        case SKI_CONST_INT:
            return newintval((long long)constant.value.i);
        case SKI_CONST_FLOAT:
            return newfloatval(constant.value.f);
        case SKI_CONST_STRING:
            return newstrval(constant.value.s ? constant.value.s : "");
        case SKI_CONST_BOOL:
            return newboolval(constant.value.b);
        case SKI_CONST_NULL:
        default:
            return newnull();
    }
}

value_t *build_namespace(const std::shared_ptr<module_state> &state) {
    dict_value_t *namespace_value = newdictval();
    namespace_value->payload->is_namespace = true;

    const ski_module *module = state->module;
    for (size_t i = 0; i < module->function_count; ++i) {
        const ski_function &function = module->functions[i];
        if (!function.name || !function.call)
            continue;
        value_t *native = newnativeval(
            [state, call = function.call](
                const std::vector<value_t *> &args) -> value_t * {
                module_owner_guard guard(state);
                std::vector<const ski_value *> call_args;
                call_args.reserve(args.size());
                for (value_t *arg : args)
                    call_args.push_back(as_handle(arg));
                ski_value *result = NULL;
                ski_status status = call(
                    ski_context_current(),
                    call_args.empty() ? NULL : call_args.data(),
                    call_args.size(), &result);
                if (status != SKI_OK)
                    return NULL;
                return as_value(result);
            },
            state);
        dict_append_item(namespace_value, newstrval(function.name), native);
    }

    for (size_t i = 0; i < module->constant_count; ++i) {
        const ski_constant &constant = module->constants[i];
        if (!constant.name)
            continue;
        dict_append_item(namespace_value, newstrval(constant.name),
                         constant_value(constant));
    }

    return (value_t *)namespace_value;
}

} // namespace

bool register_module(const ski_module *module,
                     std::shared_ptr<dynamic_library> library,
                     std::string &error) {
    if (!module) {
        error = "native module descriptor is null";
        return false;
    }
    /* v5 renamed the public ski_api.call_task field to call_async.  Treat
     * this as an explicit break so v1-v4 modules are recompiled. */
    if (module->abi_version != SKI_MODULE_ABI_VERSION) {
        error = "native module ABI version mismatch (expected 5)";
        return false;
    }
    if (!module->name || !*module->name) {
        error = "native module name is required";
        return false;
    }
    if (std::strcmp(module->name, "std") == 0 ||
        std::strcmp(module->name, "main") == 0) {
        error = std::string("native module name \"") + module->name +
                "\" is reserved";
        return false;
    }

    registered_module entry;
    entry.import_path = module->name;
    const bool dynamic = library != nullptr;
    entry.internal_key = dynamic ? std::string("dyn:") + module->name
                                 : std::string("static:") + module->name;
    entry.state = std::make_shared<module_state>();
    entry.state->module = module;
    entry.state->library = std::move(library);

    std::lock_guard<std::mutex> lock(registry_mutex());
    if (find_module(module->name)) {
        error = std::string("duplicate native module ") + module->name;
        return false;
    }
    modules().push_back(std::move(entry));
    return true;
}

bool module_registered(const std::string &name) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    return find_module(name) != NULL;
}

bool load_dynamic_module(const std::string &path, std::string &import_path,
                         std::string &error) {
    std::shared_ptr<dynamic_library> library =
        dynamic_library::open(path, error);
    if (!library)
        return false;

    void *symbol = library->symbol("ski_module_descriptor", error);
    if (!symbol) {
        error = "missing ski_module_descriptor: " + error;
        return false;
    }
    using descriptor_fn = const ski_module *(*)();
    descriptor_fn descriptor = (descriptor_fn)symbol;
    const ski_module *module = descriptor();
    if (!module) {
        error = "ski_module_descriptor returned null";
        return false;
    }
    if (!register_module(module, library, error))
        return false;
    import_path = module->name;
    return true;
}

struct value_t *import_module(const std::string &name, std::string &error) {
    std::shared_ptr<module_state> state;
    {
        std::lock_guard<std::mutex> lock(registry_mutex());
        registered_module *entry = find_module(name);
        if (!entry) {
            error = "native module not found: " + name;
            return NULL;
        }
        state = entry->state;
    }

    {
        std::lock_guard<std::mutex> init_lock(state->init_mutex);
        if (!state->initialized) {
            module_owner_guard guard(state);
            if (state->module->init &&
                state->module->init(ski_context_current(), api_table()) !=
                    SKI_OK) {
                error = "native module " + name + " failed to initialize";
                return NULL;
            }
            state->initialized = true;
        }
    }
    return build_namespace(state);
}

bool unload_module(const std::string &name, std::string &error) {
    std::lock_guard<std::mutex> lock(registry_mutex());
    std::vector<registered_module> &entries = modules();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        if (it->import_path != name)
            continue;
        if (!it->state->library) {
            error = "cannot unload a static native module";
            return false;
        }
        entries.erase(it);
        return true;
    }
    error = "native module not found: " + name;
    return false;
}

} // namespace ski
