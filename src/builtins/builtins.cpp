#include "builtins.h"

#include "binding_registry.h"

#include "analysis_mode.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "symbol.h"
#include "builtin_ids.h"
#include "builders.h"
#include "compress_builtin.h"
#include "crypto_builtin.h"
#ifdef SKI_ENABLE_DB
#include "db.h"
#endif
#include "dict.h"
#include "encoding.h"
#include "env_builtin.h"
#include "eval_helpers.h"
#include "error.h"
#include "file_lock.h"
#ifdef SKI_ENABLE_EXAMPLE_MODULE
#include "example_binding.h"
#endif
#include "fs_extra.h"
#include "fs_watch.h"
#include "gc.h"
#include "builtins_support.h"
#include "generator.h"
#ifdef SKI_ENABLE_HTTP
#include "http.h"
#include "http_multipart.h"
#endif
#ifdef SKI_ENABLE_HTTP2
#include "http2.h"
#endif
#include "kv_rocks.h"
#include "kv_leveldb.h"
#ifdef SKI_ENABLE_WEBSOCKET
#include "websocket.h"
#endif
#include "builtins_io.h"
#include "builtins_script.h"
#include "json.h"
#include "log.h"
#include "native_policy.h"
#include "native_artifact.h"
#include "modfile.h"
#ifdef SKI_ENABLE_NET
#include "net.h"
#include "net_registry.h"
#endif
#include "package.h"
#include "password.h"
#include "result.h"
#include "task.h"
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif
#ifdef SKI_ENABLE_FFI
#include "ffi_module.h"
#endif
#include "filetype.h"
#include "format.h"
#include "platform.h"
#include "process_builtin.h"
#include "process_spawn.h"
#include "process_io.h"
#include "ipc_shared.h"
#include "random_builtin.h"
#include "regex_builtin.h"
#include "refvalue.h"
#include "serialization.h"
#include "repl.h"
#include "stdio_stream.h"
#include "structtype.h"
#include "time_builtin.h"
#include "thread_channel.h"
#include "worker_pool.h"
#include "unicode.h"
#include "valuetype.h"
#include "value_runtime.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "builtins_internal.h"

#include "iter.h"

static struct value_t *native_load_builtin(
    const std::vector<struct value_t *> &args) {
    if (g_check_only) {
        std::string standalone;
        if (thread_env_get("SKI_IMAGE_STANDALONE", standalone) &&
            !standalone.empty() && standalone != "0" &&
            standalone != "false") {
            /* Standalone image builds preload declared native modules.  Keep
             * package bodies compilable without executing a second load. */
            if (args.size() == 1 && args[0]->type == T_string)
                return dupval(args[0]);
        }
    }
    if (!ski_native_load_allowed("std.native.load"))
        return NULL;
    if (args.size() != 1 || args[0]->type != T_string) {
        yyerror("std.native.load expects a string path");
        return NULL;
    }
    std::string import_path;
    std::string error;
    if (!ski::load_dynamic_module(
            ((struct string_value_t *)args[0])->value, import_path, error)) {
        yyerror("std.native.load: %s", error.c_str());
        return NULL;
    }
    return newstrval(import_path.c_str());
}

static struct value_t *native_unload_builtin(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1 || args[0]->type != T_string) {
        yyerror("std.native.unload expects a string name");
        return NULL;
    }
    std::string error;
    if (!ski::unload_module(((struct string_value_t *)args[0])->value,
                              error)) {
        yyerror("std.native.unload: %s", error.c_str());
        return NULL;
    }
    return newnull();
}

static bool resolve_required_module(const std::string &requested,
                                    std::string &path, std::string &version,
                                    std::string &error) {
    const std::string cwd = thread_cwd().empty() ? "." : thread_cwd();
    const std::string root = ski::modfile::find_root(cwd);
    if (root.empty()) {
        error = "no ski.mod found; run 'ski mod init' first";
        return false;
    }
    ski::modfile::mod_file mod;
    if (!ski::modfile::load(root, mod, error))
        return false;
    for (const ski::modfile::require_spec &req : mod.requirements) {
        const bool match =
            requested == req.path ||
            (requested.size() > req.path.size() &&
             requested.starts_with(req.path) &&
             requested[req.path.size()] == '/');
        if (!match)
            continue;
        path = req.path;
        version = req.version;
        if (!acquire_runtime_cache_lock(error))
            return false;
        return ski::modfile::verify_cached_module(root, path, version, error);
    }
    error = "module not required: " + requested + "; run 'ski get " +
            requested + "'";
    return false;
}

static struct value_t *module_dir_builtin(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1 || args[0]->type != T_string) {
        yyerror("std.module.dir expects a module path");
        return NULL;
    }
    std::string path;
    std::string version;
    std::string error;
    if (!resolve_required_module(((struct string_value_t *)args[0])->value,
                                 path, version, error)) {
        yyerror("std.module.dir: %s", error.c_str());
        return NULL;
    }
    return newstrval(ski::modfile::cache_path(path, version).c_str());
}

static struct value_t *module_native_builtin(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1 || args[0]->type != T_string) {
        yyerror("std.module.native expects a module path");
        return NULL;
    }
    const std::string requested =
        ((struct string_value_t *)args[0])->value;
    std::string bundled_artifact;
    std::string bundled_error;
    if (find_bundled_native_module(requested, bundled_artifact,
                                   bundled_error)) {
        return newstrval(bundled_artifact.c_str());
    }
    if (!bundled_error.empty()) {
        yyerror("std.module.native: %s", bundled_error.c_str());
        return NULL;
    }
    std::string path;
    std::string version;
    std::string error;
    if (!resolve_required_module(requested, path, version, error)) {
        yyerror("std.module.native: %s", error.c_str());
        return NULL;
    }
    module_native_spec spec;
    if (!load_cached_module_native(path, version, spec, error)) {
        yyerror("std.module.native: %s", error.c_str());
        return NULL;
    }
    if (!spec.present) {
        yyerror("std.module.native: module has no native build declaration: %s",
                path.c_str());
        return NULL;
    }
    std::string artifact;
    if (!validate_native_artifact(path, version, spec.output, artifact, error)) {
        yyerror("std.module.native: %s", error.c_str());
        return NULL;
    }
    return newstrval(artifact.c_str());
}

static struct value_t *enum_tag_from_value(struct value_t *value) {
    if (!value || value->type != T_enum) {
        yyerror("std.enum.tag expects an enum value");
        return NULL;
    }
    struct enum_value_t *ev = (struct enum_value_t *)value;
    if (!ev->def || ev->variant < 0 ||
        (size_t)ev->variant >= ev->def->variants.size()) {
        yyerror("invalid enum value");
        return NULL;
    }
    const struct variant_def &variant =
        ev->def->variants[(size_t)ev->variant];
    std::string tag = ev->def->package + "." + ev->def->name + "." +
                      variant.name;
    return newstrval(tag.c_str());
}

/* Type hints accept both the source syntax (`module.Type`) and the
 * historical internal form (`module::Type`). */
static void split_type_hint_name(std::string &type_name,
                                 std::string &package_name) {
    size_t sep = type_name.rfind("::");
    size_t sep_len = 2;
    size_t dot = type_name.rfind('.');
    if (dot != std::string::npos &&
        (sep == std::string::npos || dot > sep)) {
        sep = dot;
        sep_len = 1;
    }
    if (sep == std::string::npos)
        return;
    package_name = type_name.substr(0, sep);
    type_name = type_name.substr(sep + sep_len);
}

static struct value_t *enum_tag_from_name(struct value_t *type_value,
                                          struct value_t *variant_value) {
    if (!type_value || type_value->type != T_string) {
        yyerror("std.enum.tag expects a type name string");
        return NULL;
    }
    if (!variant_value || variant_value->type != T_string) {
        yyerror("std.enum.tag expects a variant name string");
        return NULL;
    }

    std::string type_name = ((struct string_value_t *)type_value)->value;
    std::string variant_name =
        ((struct string_value_t *)variant_value)->value;
    std::string package_name;
    split_type_hint_name(type_name, package_name);

    enum_def *def = structtype_find_enum_by_name(
        package_name.empty() ? NULL : package_name.c_str(),
        type_name.c_str());
    if (!def) {
        yyerror("unknown or ambiguous enum type %s", type_name.c_str());
        return NULL;
    }
    if (structtype_variant_index(def, variant_name) < 0) {
        yyerror("unknown enum variant %s.%s", def->name.c_str(),
                variant_name.c_str());
        return NULL;
    }

    std::string tag =
        def->package + "." + def->name + "." + variant_name;
    return newstrval(tag.c_str());
}

static bool parse_decode_options(const char *function_name,
                                 struct value_t *options,
                                 bool &defaults) {
    defaults = false;
    if (!options || options->type != T_dict) {
        yyerror("%s expects an options dict", function_name);
        return false;
    }
    struct dict_value_t *dict = (struct dict_value_t *)options;
    for (auto &entry : dict->payload->items) {
        if (!entry.first || entry.first->type != T_string) {
            yyerror("%s options keys must be strings", function_name);
            return false;
        }
        const char *key = ((struct string_value_t *)entry.first)->value;
        if (std::strcmp(key, "defaults") != 0) {
            yyerror("%s: unknown option %s", function_name, key);
            return false;
        }
        if (!entry.second || entry.second->type != T_bool) {
            yyerror("%s: option defaults expects bool", function_name);
            return false;
        }
        defaults = ((struct bool_value_t *)entry.second)->value;
    }
    return true;
}

static struct value_t *struct_decode_builtin(
    const std::vector<struct value_t *> &args) {
    bool defaults = false;
    if (args.size() == 3 &&
        !parse_decode_options("std.struct.decode", args[2], defaults))
        return NULL;
    struct value_t *type_arg = args.size() > 1 ? args[1] : NULL;
    return struct_decode_value_ex(args[0], type_arg, defaults);
}

static struct value_t *enum_decode_builtin(
    const std::vector<struct value_t *> &args) {
    bool defaults = false;
    bool typed = false;

    if (args.size() >= 2 && args[1]->type != T_null) {
        if (args[1]->type == T_string) {
            typed = true;
        } else if (args[1]->type == T_dict) {
            if (args.size() != 2) {
                yyerror("std.enum.decode expects a type name before options");
                return NULL;
            }
            if (!parse_decode_options("std.enum.decode", args[1], defaults))
                return NULL;
        } else {
            yyerror("std.enum.decode expects a type name, options dict, or null");
            return NULL;
        }
    }

    if (args.size() == 3) {
        if (args[1]->type != T_string && args[1]->type != T_null) {
            yyerror("std.enum.decode expects a type name or null");
            return NULL;
        }
        if (!parse_decode_options("std.enum.decode", args[2], defaults))
            return NULL;
    }

    if (typed)
        return enum_decode_typed_value(args[0], args[1], defaults);
    return enum_decode_value_ex(args[0], NULL, defaults);
}


bool builtins_register_modules(std::string &error) {
#ifdef SKI_ENABLE_FFI
    ffi::install_gc_roots();
    if (struct ski_context *context = ski_context_current())
        context->drain_background = ffi::background_drain;
#endif
#ifdef SKI_ENABLE_EXAMPLE_MODULE
    return ski::register_module(ski_example_module(), nullptr, error);
#else
    (void)error;
    return true;
#endif
}

namespace {

struct slice_indices {
    long long start;
    long long stop;
    long long step;
};

bool slice_int_argument(const struct value_t *value, const char *name,
                        bool &present, long long &out) {
    present = false;
    out = 0;
    if (!value || value->type == T_null)
        return true;
    if (value->type != T_int) {
        yyerror("slice %s must be an integer or null, got %s", name,
                typename_of(value));
        return false;
    }
    present = true;
    out = ((const struct int_value_t *)value)->value;
    return true;
}

bool normalize_slice(long long length, bool start_present, long long start,
                     bool stop_present, long long stop, bool step_present,
                     long long step, slice_indices &out) {
    if (step_present && step == 0) {
        yyerror("slice step cannot be zero");
        return false;
    }
    if (!step_present)
        step = 1;

    const __int128 n = length;
    const __int128 lower = step > 0 ? 0 : -1;
    const __int128 upper = step > 0 ? n : n - 1;

    __int128 first;
    if (!start_present) {
        first = step > 0 ? lower : upper;
    } else {
        first = start;
        if (first < 0)
            first += n;
        if (first < lower)
            first = lower;
        else if (first > upper)
            first = upper;
    }

    __int128 last;
    if (!stop_present) {
        last = step > 0 ? upper : lower;
    } else {
        last = stop;
        if (last < 0)
            last += n;
        if (last < lower)
            last = lower;
        else if (last > upper)
            last = upper;
    }

    out.start = (long long)first;
    out.stop = (long long)last;
    out.step = step;
    return true;
}

template <typename Append>
void for_each_slice_index(const slice_indices &indices, Append append) {
    /* Use a wider accumulator so extreme step values cannot overflow the
     * loop index. */
    if (indices.step > 0) {
        for (__int128 i = indices.start; i < indices.stop; i += indices.step)
            append((long long)i);
    } else {
        for (__int128 i = indices.start; i > indices.stop; i += indices.step)
            append((long long)i);
    }
}

void utf8_slice_offsets(const std::string &text,
                        std::vector<size_t> &offsets) {
    offsets.clear();
    const size_t length = text.size();
    size_t pos = 0;
    while (pos < length) {
        offsets.push_back(pos);
        pos += utf8_valid_sequence_length(text.data() + pos, length - pos);
    }
    offsets.push_back(length);
}

/* View wrappers expose `slice_range(start, stop, step)` for single-axis
 * subscript slices; `length()` provides the axis size for slice
 * normalization. */
static value_t *call_struct_slice_method(value_t *container,
                                         const char *method_name,
                                         std::vector<value_t *> args,
                                         bool &found) {
    if (!container || container->type != T_struct) {
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    struct struct_value_t *sv = (struct struct_value_t *)container;
    if (!sv->def) {
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    ski::intrusive_ptr<function_def> method =
        structtype_method(sv->def, method_name);
    if (!method || structtype_is_constructor(method.get())) {
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    found = true;
    if (!private_member_access_allowed(method_name,
                                       sv->def->package.c_str())) {
        yyerror("private member %s", method_name);
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    if (structtype_method_self_is_inout(method.get())) {
        yyerror("&self method %s cannot be used as a value", method_name);
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    struct ski_context *ctx = ski_context_current();
    if (!ctx || !ctx->call) {
        yyerror("no interpreter context for slicing");
        for (value_t *arg : args) freeval(arg);
        return NULL;
    }
    value_t *callee = newmethodval(dupval(container), method);
    value_t *result = ctx->call(callee, std::move(args));
    freeval(callee);
    return result;
}

static bool struct_has_method(value_t *container, const char *method_name) {
    if (!container || container->type != T_struct || !method_name)
        return false;
    struct struct_value_t *sv = (struct struct_value_t *)container;
    if (!sv->def)
        return false;
    ski::intrusive_ptr<function_def> method =
        structtype_method(sv->def, method_name);
    return method && !structtype_is_constructor(method.get());
}

static bool wrapper_slice_length(value_t *container, long long &length) {
    const char *method_name =
        struct_has_method(container, "slice_axis_length")
            ? "slice_axis_length"
            : "length";
    bool found = false;
    value_t *result = call_struct_slice_method(container, method_name, {},
                                               found);
    if (!found) {
        yyerror("type %s must implement length() to be sliced",
                typename_of(container));
        return false;
    }
    if (!result)
        return false;
    if (result->type != T_int) {
        freeval(result);
        yyerror("slice length must be an integer");
        return false;
    }
    length = ((struct int_value_t *)result)->value;
    freeval(result);
    return true;
}

struct value_t *call_slice_builtin(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 4) {
        yyerror("slice expects 4 arguments, got %d", (int)args.size());
        return NULL;
    }

    bool start_present = false;
    bool stop_present = false;
    bool step_present = false;
    long long start = 0;
    long long stop = 0;
    long long step = 1;
    if (!slice_int_argument(args[1], "start", start_present, start) ||
        !slice_int_argument(args[2], "stop", stop_present, stop) ||
        !slice_int_argument(args[3], "step", step_present, step))
        return NULL;

    struct value_t *container = args[0];

    if (container->type == T_list) {
        const struct list_value_t *source =
            (const struct list_value_t *)container;
        const long long length =
            (long long)source->payload->items.size();
        slice_indices indices;
        if (!normalize_slice(length, start_present, start, stop_present,
                             stop, step_present, step, indices))
            return NULL;

        struct list_value_t *result = newlistval();
        for_each_slice_index(indices, [&](long long index) {
            result->payload->items.push_back(
                dupval(source->payload->items[(size_t)index]));
        });
        return (struct value_t *)result;
    }

    if (container->type == T_string) {
        const std::string &text =
            ((const struct string_value_t *)container)->value;
        std::vector<size_t> offsets;
        utf8_slice_offsets(text, offsets);
        const long long length = (long long)(offsets.size() - 1);
        slice_indices indices;
        if (!normalize_slice(length, start_present, start, stop_present,
                             stop, step_present, step, indices))
            return NULL;

        std::string result;
        for_each_slice_index(indices, [&](long long index) {
            const size_t begin = offsets[(size_t)index];
            const size_t end = offsets[(size_t)index + 1];
            result.append(text.data() + begin, end - begin);
        });
        return newstrval(result.c_str());
    }

    if (container->type == T_bytes) {
        const std::string &data =
            ((const struct bytes_value_t *)container)->value;
        const long long length = (long long)data.size();
        slice_indices indices;
        if (!normalize_slice(length, start_present, start, stop_present,
                             stop, step_present, step, indices))
            return NULL;

        std::string result;
        for_each_slice_index(indices, [&](long long index) {
            result.push_back(data[(size_t)index]);
        });
        return newbytesval(std::move(result));
    }

    if (container->type == T_struct &&
        struct_has_method(container, "slice_range")) {
        long long length = 0;
        if (!wrapper_slice_length(container, length))
            return NULL;
        slice_indices indices;
        if (!normalize_slice(length, start_present, start, stop_present,
                             stop, step_present, step, indices))
            return NULL;
        long long first = indices.start;
        long long last = indices.stop;
        if (indices.step > 0 && last < first)
            last = first;
        bool found = false;
        std::vector<value_t *> args{newintval(first), newintval(last),
                                    newintval(indices.step)};
        return call_struct_slice_method(container, "slice_range",
                                        std::move(args), found);
    }

    yyerror("slice expects list, string, or bytes, got %s",
            typename_of(container));
    return NULL;
}

static struct value_t *call_ref_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype == B_ref_wrap) {
        if (args.size() != 1) {
            yyerror("ref expects 1 argument, got %d", (int)args.size());
            return NULL;
        }
        return wrap_struct_as_ref(args[0]);
    }
    if (functype == B_weak_wrap) {
        if (args.size() != 1) {
            yyerror("weak expects 1 argument, got %d", (int)args.size());
            return NULL;
        }
        return new_weak_from_ref(args[0]);
    }
    const char *name = functype == B_ref_set ? "std.ref.set"
                       : functype == B_ref_upgrade ? "std.ref.upgrade"
                       : functype == B_ref_get ? "std.ref.get"
                                                   : "std.ref.snapshot";
    if (functype == B_ref_set) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d", name,
                    (int)args.size());
            return NULL;
        }
        if (!ref_replace_target(args[0], args[1]))
            return NULL;
        return dupval(args[1]);
    }
    if (args.size() != 1) {
        yyerror("%s expects 1 argument, got %d", name, (int)args.size());
        return NULL;
    }
    if (functype == B_ref_upgrade)
        return ref_upgrade(args[0]);
    return ref_snapshot(args[0]);
}

static struct value_t *list_new_from_value(struct value_t *arg) {
    std::vector<struct value_t *> collect_args;
    collect_args.push_back(arg);
    return call_iter_builtin(B_iter_collect, collect_args);
}

static struct value_t *dict_new_from_value(struct value_t *arg) {
    if (arg->type == T_dict) {
        struct dict_value_t *source = (struct dict_value_t *)arg;
        struct dict_value_t *out = newdictval();
        out->payload->items.reserve(source->payload->items.size());
        for (const auto &entry : source->payload->items)
            dict_append_item(out, dupval(entry.first), dupval(entry.second));
        return (struct value_t *)out;
    }

    struct value_t *collected = list_new_from_value(arg);
    if (!collected)
        return NULL;
    struct list_value_t *items = (struct list_value_t *)collected;
    struct dict_value_t *out = newdictval();
    out->payload->items.reserve(items->payload->items.size());
    for (struct value_t *item : items->payload->items) {
        if (!item || item->type != T_list) {
            yyerror("std.dict.new expects pairs, got %s",
                    typename_of(item));
            freeval(collected);
            return NULL;
        }
        struct list_value_t *pair = (struct list_value_t *)item;
        if (pair->payload->items.size() != 2) {
            yyerror("std.dict.new expects pairs of length 2, got %zu",
                    pair->payload->items.size());
            freeval(collected);
            return NULL;
        }
        struct value_t *key = pair->payload->items[0];
        struct value_t *value = pair->payload->items[1];
        if (!dict_key_allowed(key)) {
            yyerror("std.dict.new: %s, got %s", dict_key_error(),
                    typename_of(key));
            freeval(collected);
            return NULL;
        }
        dict_append_item(out, dupval(key), dupval(value));
    }
    freeval(collected);
    return (struct value_t *)out;
}

using builtin_dispatch_fn = struct value_t *(*)(
    int, const std::vector<struct value_t *> &);

struct builtin_dispatch_entry {
    int first;
    int last;
    builtin_dispatch_fn handler;
};

static struct value_t *dispatch_slice(
    int, const std::vector<struct value_t *> &args) {
    return call_slice_builtin(args);
}

static struct value_t *dispatch_module_load(
    int, const std::vector<struct value_t *> &args) {
    return native_load_builtin(args);
}

static struct value_t *dispatch_module_unload(
    int, const std::vector<struct value_t *> &args) {
    return native_unload_builtin(args);
}

static struct value_t *dispatch_module_dir(
    int, const std::vector<struct value_t *> &args) {
    return module_dir_builtin(args);
}

static struct value_t *dispatch_module_native(
    int, const std::vector<struct value_t *> &args) {
    return module_native_builtin(args);
}

static struct value_t *dispatch_script_eval(
    int, const std::vector<struct value_t *> &args) {
    return call_script_eval_builtin(args);
}

static struct value_t *dispatch_ffi_bind(
    int functype, const std::vector<struct value_t *> &args) {
#ifdef SKI_ENABLE_FFI
    return call_ffi_builtin(functype, args);
#else
    (void)functype;
    (void)args;
    yyerror("ffi bindings require an FFI-enabled build");
    return NULL;
#endif
}

static struct value_t *dispatch_path_host_style(
    int, const std::vector<struct value_t *> &) {
#if defined(_WIN32)
    return newstrval("windows");
#else
    return newstrval("posix");
#endif
}

static struct value_t *call_gc_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    switch (functype) {
        case B_gc_stats: {
            if (!args.empty()) {
                yyerror("std.gc.stats expects no arguments");
                return NULL;
            }
            struct gc_stats stats;
            gc_get_stats(stats);
            struct value_t *result = (struct value_t *)newdictval();
            auto set_int = [result](const char *key, long long value) {
                ski::builtins_internal::dict_set(result, key, newintval(value));
            };
            set_int("collections", (long long)stats.collections);
            set_int("cleared_scopes", (long long)stats.cleared_scopes);
            set_int("swept_cells", (long long)stats.swept_cells);
            set_int("swept_refs", (long long)stats.swept_refs);
            set_int("live_scopes", (long long)stats.live_scopes);
            set_int("live_cells", (long long)stats.live_cells);
            set_int("live_function_values",
                    (long long)stats.live_function_values);
            set_int("live_refs", (long long)stats.live_refs);
            set_int("scope_budget", (long long)stats.scope_budget);
            set_int("cell_budget", (long long)stats.cell_budget);
            set_int("pending_scopes", (long long)stats.pending_scopes);
            ski::builtins_internal::dict_set(result, "stress",
                                              newboolval(stats.stress));
            return result;
        }
        default:
            yyerror("unknown std.gc function");
            return NULL;
    }
}

static const struct native_type kInoutTokenType = {
    "inout_token",
    [](const void *) { return std::string("<inout_token>"); },
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

static struct value_t *call_inout_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    auto token_of = [](struct value_t *value)
        -> std::shared_ptr<struct inout_token> {
        if (!value || value->type != T_userdata)
            return nullptr;
        struct userdata_value_t *userdata =
            (struct userdata_value_t *)value;
        if (userdata->meta != &kInoutTokenType || !userdata->data)
            return nullptr;
        return std::static_pointer_cast<struct inout_token>(userdata->data);
    };
    if (functype == B_inout_token) {
        std::shared_ptr<struct inout_token> token = inout_token_make();
        return newuserdataval(&kInoutTokenType,
                              std::static_pointer_cast<void>(token));
    }
    if (functype == B_inout_bind) {
        if (args.size() != 2 || !args[0]) {
            yyerror("_inout.bind expects function and token");
            return NULL;
        }
        std::shared_ptr<struct inout_token> token = token_of(args[1]);
        if (!token) {
            yyerror("_inout.bind expects a token");
            return NULL;
        }
        struct value_t *fn = args[0];
        if (fn->type == T_func) {
            struct func_value_t *source = (struct func_value_t *)fn;
            if (!source->def)
                return dupval(fn);
            struct value_t *result = newfuncval(
                source->def->code, source->def->closure,
                source->def->upvalues);
            ((struct func_value_t *)result)->def->out_token = token;
            return result;
        }
        if (fn->type == T_method) {
            struct method_value_t *source = (struct method_value_t *)fn;
            if (!source->method)
                return dupval(fn);
            ski::intrusive_ptr<function_def> copy =
                ski::make_intrusive<function_def>(*source->method);
            copy->out_token = token;
            return newmethodval(dupval(source->receiver), copy);
        }
        return dupval(fn);
    }
    if (functype == B_inout_finish) {
        if (args.size() != 1) {
            yyerror("_inout.finish expects a token");
            return NULL;
        }
        std::shared_ptr<struct inout_token> token = token_of(args[0]);
        if (!token) {
            yyerror("_inout.finish expects a token");
            return NULL;
        }
        token->alive = false;
        if (token->fills > 1)
            yyerror("decorated &self method called its body more than once");
        if (token->fills == 1 && token->value) {
            if (std::getenv("SKI_INOUT_DEBUG"))
                std::fprintf(stderr, "[inout] finish publish\n");
            inout_token_publish(token);
        }
        return newnull();
    }
    yyerror("unknown _inout function");
    return NULL;
}

/* `key in container` / `key not in container`.  Arguments arrive as
 * (container, key) so the value follows the same order as std.list.contains,
 * std.dict.has and std.set.has. */
static struct value_t *call_in_builtin(
    int, const std::vector<struct value_t *> &args) {
    if (args.size() != 2 || !args[0] || !args[1]) {
        yyerror("operator in expects a container and a key");
        return NULL;
    }
    struct value_t *container = args[0];
    struct value_t *key = args[1];
    bool found = false;
    switch (container->type) {
        case T_list: {
            struct list_value_t *list = (struct list_value_t *)container;
            for (struct value_t *item : list->payload->items) {
                if (value_equals(item, key)) {
                    found = true;
                    break;
                }
            }
            break;
        }
        case T_dict: {
            if (!dict_key_allowed(key)) {
                yyerror("operator in: %s, got %s", dict_key_error(),
                        typename_of(key));
                return NULL;
            }
            found = dict_find_index((struct dict_value_t *)container, key) >= 0;
            break;
        }
        case T_set: {
            if (!dict_key_allowed(key)) {
                yyerror("operator in: %s, got %s", dict_key_error(),
                        typename_of(key));
                return NULL;
            }
            found = set_contains(((struct set_value_t *)container)->payload.get(),
                                 key);
            break;
        }
        case T_deque: {
            std::vector<struct value_t *> items;
            deque_items_in_order(
                ((struct deque_value_t *)container)->payload.get(), items);
            for (struct value_t *item : items) {
                if (value_equals(item, key)) {
                    found = true;
                    break;
                }
            }
            break;
        }
        case T_heap: {
            std::vector<struct value_t *> items;
            heap_items_level_order(
                ((struct heap_value_t *)container)->payload.get(), items);
            for (struct value_t *item : items) {
                if (value_equals(item, key)) {
                    found = true;
                    break;
                }
            }
            break;
        }
        case T_string: {
            const char *text =
                ((struct string_value_t *)container)->value;
            std::string needle;
            if (key->type == T_string) {
                needle = ((struct string_value_t *)key)->value;
            } else if (key->type == T_char) {
                if (!utf8_encode(((struct char_value_t *)key)->value,
                                 needle)) {
                    yyerror("operator in: invalid character");
                    return NULL;
                }
            } else {
                yyerror("operator in expects string or char on the left of "
                        "string, got %s",
                        typename_of(key));
                return NULL;
            }
            found = std::strstr(text, needle.c_str()) != NULL;
            break;
        }
        case T_bytes: {
            const std::string &data =
                ((struct bytes_value_t *)container)->value.read();
            if (key->type == T_bytes) {
                const std::string needle =
                    ((struct bytes_value_t *)key)->value.read();
                found = data.find(needle) != std::string::npos;
            } else if (key->type == T_byte) {
                const char byte = (char)((struct byte_value_t *)key)->value;
                found = data.find(byte) != std::string::npos;
            } else {
                yyerror("operator in expects bytes or byte on the left of "
                        "bytes, got %s",
                        typename_of(key));
                return NULL;
            }
            break;
        }
        default:
            yyerror("operator in is not defined for %s",
                    typename_of(container));
            return NULL;
    }
    return newboolval(found);
}

static const builtin_dispatch_entry kBuiltinDispatch[] = {
    {B_in_op, B_in_op, call_in_builtin},
    {B_slice, B_slice, dispatch_slice},
    {B_ref_set, B_ref_wrap, call_ref_builtin},
    {B_weak_wrap, B_weak_wrap, call_ref_builtin},
    {B_ref_get, B_ref_get, call_ref_builtin},
    {B_meta_type_info, B_meta_type_params, call_meta_builtin},
    {B_meta_has_variant, B_meta_has_variant, call_meta_builtin},
    {B_meta_field, B_meta_variant, call_meta_builtin},
    {B_fn_compose, B_fn_always, call_fn_builtin},
    {B_iter_map, B_iter_items, call_iter_builtin},
    {B_ffi_bind, B_ffi_bind, dispatch_ffi_bind},
    {B_module_load, B_module_load, dispatch_module_load},
    {B_module_unload, B_module_unload, dispatch_module_unload},
    {B_module_dir, B_module_dir, dispatch_module_dir},
    {B_module_native, B_module_native, dispatch_module_native},
#ifdef SKI_ENABLE_NET
    {B_net_tcp_connect, B_net_udp_recvfrom_async, call_net_builtin},
    {B_net_address_family, B_net_address_family, call_net_builtin},
    {B_net_connection_registry, B_net_connection_registry,
     call_net_registry_builtin},
#endif
#ifdef SKI_ENABLE_FFI
    {B_ffi_open, B_ffi_declare, call_ffi_builtin},
#endif
    {B_task_sleep, B_task_bounded_parallel_map, call_task_builtin},
    {B_task_in_fiber, B_task_in_fiber, call_task_builtin},
    {B_task_launch, B_task_launch, call_task_builtin},
    {B_task_select, B_task_select, call_task_builtin},
    {B_generator_next, B_generator_close, call_generator_builtin},
    {B_result_ok, B_result_capture, call_result_builtin},
    {B_error_new, B_error_format_trace, call_error_builtin},
    {B_assert_that, B_assert_that, call_error_builtin},
    {B_assert_schema, B_assert_schema, call_error_builtin},
    {B_log_new, B_log_enabled, call_log_builtin},
    {B_log_levels, B_log_levels, call_log_builtin},
    {B_log_format, B_log_format, call_log_builtin},
    {B_log_output, B_log_output, call_log_builtin},
    {B_log_timezone, B_log_timezone, call_log_builtin},
    {B_log_on_error, B_log_on_error, call_log_builtin},
    {B_list_builder, B_string_builder, call_builder_builtin},
    {B_bytes_builder, B_bytes_builder, call_builder_builtin},
    {B_io_read, B_io_write_async, call_io_builtin},
    {B_io_read_text, B_io_close_async, call_io_builtin},
    {B_io_select, B_io_select, call_io_builtin},
    {B_io_seek_whence, B_io_seek_whence, call_io_builtin},
    {B_json_parse, B_json_stringify, call_json_builtin},
    {B_encoding_decode, B_encoding_supports, call_encoding_builtin},
    {B_encoding_error_mode, B_encoding_error_mode, call_encoding_builtin},
    {B_encoding_base64_encode, B_encoding_url_decode,
     call_encoding_builtin},
    {B_unicode_normalize, B_unicode_casefold, call_unicode_builtin},
    {B_unicode_normalization_form, B_unicode_normalization_form,
     call_unicode_builtin},
    {B_regex_match, B_regex_split, call_regex_builtin},
    {B_time_now, B_time_sleep, call_time_builtin},
    {B_random_seed, B_random_uuid, call_random_builtin},
    {B_fs_listdir, B_fs_glob, call_fs_extra_builtin},
    {B_fs_mkdtemp, B_fs_mkdtemp, call_fs_extra_builtin},
    {B_fs_watch, B_fs_watch, call_fs_watch_builtin},
    {B_env_get, B_env_all, call_env_builtin},
    {B_sys_args, B_sys_os_info, call_sys_builtin},
    {B_sys_capabilities, B_sys_capabilities, call_sys_builtin},
    {B_sys_cpu_count, B_sys_cpu_count, call_sys_builtin},
    {B_sys_drain_requested, B_sys_drain_requested, call_sys_builtin},
    {B_sys_drain_remaining_ms, B_sys_drain_remaining_ms, call_sys_builtin},
    {B_sys_drain_expired, B_sys_drain_expired, call_sys_builtin},
    {B_sys_drain_effective_timeout, B_sys_drain_effective_timeout,
     call_sys_builtin},
    {B_process_run_command, B_process_run_command, call_process_builtin},
    {B_process_spawn_command, B_process_result, call_process_spawn_builtin},
    {B_process_spawn_worker, B_process_spawn_worker,
     call_process_spawn_builtin},
    {B_process_worker_call, B_process_worker_call,
     call_process_spawn_builtin},
    {B_process_worker_submit, B_process_worker_submit,
     call_process_spawn_builtin},
    {B_process_worker_result, B_process_worker_result,
     call_process_spawn_builtin},
    {B_process_worker_cancel, B_process_worker_cancel,
     call_process_spawn_builtin},
    {B_process_worker_drain, B_process_worker_drain,
     call_process_spawn_builtin},
    {B_process_worker_ping, B_process_worker_ping,
     call_process_spawn_builtin},
    {B_process_worker_shutdown, B_process_worker_shutdown,
     call_process_spawn_builtin},
    {B_process_run_function, B_process_run_function,
     call_process_spawn_builtin},
    {B_process_spawn_function, B_process_spawn_function,
     call_process_spawn_builtin},
    {B_process_stderr_mode, B_process_stderr_mode,
     call_process_spawn_builtin},
    {B_process_spawn_pipe, B_process_io, call_process_io_builtin},
    {B_process_io_fill, B_process_io_pending_size,
     call_process_io_builtin},
    {B_ipc_shared_open, B_ipc_shared_open, call_ipc_shared_builtin},
    {B_ipc_lock, B_ipc_lock, call_ipc_shared_builtin},
    {B_ipc_native_encode, B_ipc_native_encode, call_ipc_shared_builtin},
    {B_ipc_native_decode, B_ipc_native_decode, call_ipc_shared_builtin},
    {B_ipc_native_inspect, B_ipc_native_inspect, call_ipc_shared_builtin},
    {B_script_eval, B_script_eval, dispatch_script_eval},
    {B_path_host_style, B_path_host_style, dispatch_path_host_style},
    {B_worker_pool, B_worker_stats, call_worker_builtin},
    {B_thread_message_from, B_thread_capabilities,
     call_thread_channel_builtin},
    {B_thread_mutex, B_thread_mutex, call_thread_channel_builtin},
    {B_thread_shared, B_thread_locked, call_thread_channel_builtin},
    {B_entry_encode_value, B_entry_decode_value,
     call_thread_channel_builtin},
    {B_gc_stats, B_gc_stats, call_gc_builtin},
    {B_crypto_sha256, B_crypto_hmac_sha256_bytes, call_crypto_builtin},
    {B_password_hash, B_password_verify, call_password_builtin},
#ifdef SKI_ENABLE_DB
    {B_db_open, B_db_pool, call_db_builtin},
    {B_db_drivers, B_db_drivers, call_db_builtin},
    {B_db_available, B_db_available, call_db_builtin},
#endif
    {B_compress_gzip, B_compress_inflate, call_compress_builtin},
#ifdef SKI_ENABLE_HTTP
    {B_http_client_request, B_http_request_many_async,
     call_http_client_builtin},
    {B_http_request, B_http_set_cookie, call_http_builtin},
    {B_http_server, B_http_server, call_http_builtin},
    {B_http_protocol, B_http_protocol, call_http_builtin},
    {B_http_protocol_name, B_http_protocol_name, call_http_builtin},
    {B_http_same_site, B_http_same_site, call_http_builtin},
    {B_http_same_site_name, B_http_same_site_name, call_http_builtin},
    {B_http_multipart, B_http_multipart, call_http_multipart_builtin},
#endif
    {B_kv_rocks_available, B_kv_rocks_close, call_kv_rocks_builtin},
    {B_kv_leveldb_available, B_kv_leveldb_close, call_kv_leveldb_builtin},
#ifdef SKI_ENABLE_HTTP2
    {B_http2_request, B_http2_serve, call_http2_builtin},
    {B_http2_h2_session, B_http2_h2_session, call_http2_builtin},
#endif
#ifdef SKI_ENABLE_TLS
    {B_tls_client, B_tls_server_name, call_tls_builtin},
    {B_tls_client_auth, B_tls_client_auth, call_tls_builtin},
#endif
#ifdef SKI_ENABLE_WEBSOCKET
    {B_ws_connect, B_ws_close, call_websocket_builtin},
#endif
};


} // namespace

/* Console output honors std.traits.Printable; value_to_string stays the
 * fallback and is still used by diagnostics and logs. */
static void print_display_value(struct value_t *value) {
    std::string text = ski::builtins_internal::display_value(value);
    std::fputs(text.c_str(), stdout);
    note_stdout_bytes_locked(text.data(), text.size());
}

static struct value_t *call_builtin_legacy(
    int functype, const std::vector<struct value_t *> &args);

struct builtin_dispatch_table {
    std::vector<builtin_dispatch_fn> handlers;

    builtin_dispatch_table()
        : handlers(static_cast<std::size_t>(B_process_io_pending_size) + 1, nullptr) {
        for (const builtin_dispatch_entry &entry : kBuiltinDispatch) {
            const int first = entry.first < 0 ? 0 : entry.first;
            const int last = entry.last > B_process_io_pending_size
                                 ? B_process_io_pending_size
                                 : entry.last;
            for (int id = first; id <= last; ++id) {
                if (!handlers[(std::size_t)id])
                    handlers[(std::size_t)id] = entry.handler;
            }
        }
    }
};

struct value_t *call_builtin_inner(int functype,
                                   const std::vector<struct value_t *> &args) {
    static const builtin_dispatch_table table;
    if (functype >= 0 && functype <= B_process_io_pending_size) {
        builtin_dispatch_fn handler =
            table.handlers[(std::size_t)functype];
        if (handler)
            return handler(functype, args);
    }
    return call_builtin_legacy(functype, args);
}

static bool validate_legacy_builtin_args(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype == B_command || functype == B_command_status) {
        if (args.empty() || args.size() > 2) {
            yyerror("%s expects 1 or 2 arguments, got %d",
                    functype == B_command ? "command" : "command_status",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_open) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.fs.open expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_open_mode) {
        if (args.size() != 1) {
            yyerror("std.fs.open_mode expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_watch) {
        if (args.empty() || args.size() > 2) {
            yyerror("std.fs.watch expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_read_text || functype == B_fs_read_text_async) {
        if (args.size() < 1 || args.size() > 2) {
            const char *name = functype == B_fs_read_text_async
                                   ? "std.fs.read_text_async"
                                   : "std.fs.read_text";
            yyerror("%s expects 1 or 2 arguments, got %d", name,
                    (int)args.size());
            return false;
        }
    } else if (functype == B_write_text || functype == B_fs_append_text ||
               functype == B_fs_write_text_async ||
               functype == B_fs_append_text_async) {
        if (args.size() < 2 || args.size() > 3) {
            const char *name =
                functype == B_fs_append_text ? "std.fs.append_text"
                : functype == B_fs_write_text_async ? "std.fs.write_text_async"
                : functype == B_fs_append_text_async
                    ? "std.fs.append_text_async"
                    : "std.fs.write_text";
            yyerror("%s expects 2 or 3 arguments, got %d", name,
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_stat_async || functype == B_fs_listdir_async ||
               functype == B_fs_glob_async || functype == B_fs_mkdir_async ||
               functype == B_fs_remove_async || functype == B_fs_which_async) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.fs task expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_rename_async || functype == B_fs_copy_async) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.fs task expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_exists_async) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.fs.exists_async expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_fs_mkdtemp_async) {
        if (args.size() > 1) {
            yyerror("std.fs.mkdtemp_async expects 0 or 1 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_input) {
        if (args.size() > 1) {
            yyerror("input expects 0 or 1 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_console_read_line) {
        if (!args.empty()) {
            yyerror("std.console.read_line expects no arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_split) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("split expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_find) {
        if (args.size() != 2) {
            yyerror("find expects 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_substr) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("substr expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_extend_in_place) {
        if (args.size() != 2) {
            yyerror("std.bytes.extend_in_place expects 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_get || functype == B_bytes_concat) {
        if (args.size() != 2) {
            const char *name =
                functype == B_bytes_get ? "bytes_get" : "bytes_concat";
            yyerror("%s expects 2 arguments, got %d", name, (int)args.size());
            return false;
        }
    } else if (functype == B_read_bytes || functype == B_fs_read_bytes_async) {
        if (args.size() < 1 || args.size() > 2) {
            const char *name = functype == B_fs_read_bytes_async
                                   ? "std.fs.read_bytes_async"
                                   : "std.fs.read_bytes";
            yyerror("%s expects 1 or 2 arguments, got %d", name,
                    (int)args.size());
            return false;
        }
    } else if (functype == B_write_bytes || functype == B_append_bytes ||
               functype == B_fs_write_bytes_async ||
               functype == B_fs_append_bytes_async) {
        if (args.size() < 2 || args.size() > 3) {
            const char *name =
                functype == B_append_bytes ? "std.fs.append_bytes"
                : functype == B_fs_write_bytes_async
                    ? "std.fs.write_bytes_async"
                : functype == B_fs_append_bytes_async
                    ? "std.fs.append_bytes_async"
                    : "std.fs.write_bytes";
            yyerror("%s expects 2 or 3 arguments, got %d", name,
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_slice) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("bytes_slice expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_view) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("bytes_view expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_to_int) {
        if (args.size() < 3 || args.size() > 5) {
            yyerror("bytes_to_int expects 3 to 5 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_int_to_bytes) {
        if (args.size() != 3) {
            yyerror("int_to_bytes expects 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_byte_order) {
        if (args.size() != 1) {
            yyerror("bytes_byte_order expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_range) {
        if (args.empty() || args.size() > 3) {
            yyerror("range expects 1 to 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_utils_die) {
        if (args.empty() || args.size() > 2) {
            yyerror("std.utils.die expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_slice) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.list.slice expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_contains || functype == B_list_index ||
               functype == B_dict_has || functype == B_string_join ||
               functype == B_string_starts_with ||
               functype == B_string_ends_with) {
        if (args.size() != 2) {
            const char *name =
                functype == B_list_contains ? "std.list.contains" :
                functype == B_list_index ? "std.list.index" :
                functype == B_dict_has ? "std.dict.has" :
                functype == B_string_join ? "std.string.join" :
                functype == B_string_starts_with ? "std.string.starts_with" :
                "std.string.ends_with";
            yyerror("%s expects 2 arguments, got %d", name, (int)args.size());
            return false;
        }
    } else if (functype == B_dict_get) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.dict.get expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_string_replace) {
        if (args.size() != 3) {
            yyerror("std.string.replace expects 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_string_to_lower || functype == B_string_to_upper) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d",
                    functype == B_string_to_lower ? "std.string.to_lower"
                                                  : "std.string.to_upper",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_append || functype == B_dict_delete ||
               functype == B_dict_merge || functype == B_dict_index_by ||
               functype == B_string_contains ||
               functype == B_string_repeat || functype == B_list_map ||
               functype == B_list_filter) {
        if (args.size() != 2) {
            const char *name =
                functype == B_list_append ? "std.list.append" :
                functype == B_dict_delete ? "std.dict.delete" :
                functype == B_dict_merge ? "std.dict.merge" :
                functype == B_dict_index_by ? "std.dict.index_by" :
                functype == B_string_contains ? "std.string.contains" :
                functype == B_string_repeat ? "std.string.repeat" :
                functype == B_list_map ? "std.list.map" : "std.list.filter";
            yyerror("%s expects 2 arguments, got %d", name, (int)args.size());
            return false;
        }
    } else if (functype == B_list_reduce) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.list.reduce expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_sin || functype == B_cos ||
               functype == B_tan || functype == B_asin ||
               functype == B_acos || functype == B_atan ||
               functype == B_floor || functype == B_ceil ||
               functype == B_round || functype == B_trunc ||
               functype == B_log2 || functype == B_log10) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_atan2 || functype == B_pow ||
               functype == B_hypot || functype == B_math_ipow ||
               functype == B_pow_numeric) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype >= B_math_exp2 && functype <= B_math_lgamma) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_math_copysign ||
               functype == B_math_nextafter) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_math_fma) {
        if (args.size() != 3) {
            yyerror("std.math.fma expects 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_math_isqrt) {
        if (args.size() != 1) {
            yyerror("std.math.isqrt expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype >= B_complex_exp && functype <= B_complex_tanh) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_complex_pow) {
        if (args.size() != 4) {
            yyerror("std._complex.pow expects 4 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_math_sign ||
               functype == B_math_is_nan ||
               functype == B_math_is_inf ||
               functype == B_math_is_finite ||
               functype == B_math_cbrt ||
               functype == B_math_degrees ||
               functype == B_math_radians) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_math_fmod ||
               functype == B_math_mod ||
               functype == B_math_gcd ||
               functype == B_math_lcm) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_math_clamp) {
        if (args.size() != 3) {
            yyerror("%s expects 3 arguments, got %d",
                    math_builtin_name(functype), (int)args.size());
            return false;
        }
    } else if (functype == B_min || functype == B_max) {
        if (args.empty()) {
            yyerror("%s expects at least 1 argument", math_builtin_name(functype));
            return false;
        }
    } else if (functype == B_enum_decode) {
        if (args.empty() || args.size() > 3) {
            yyerror("std.enum.decode expects 1 to 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_struct_decode) {
        if (args.empty() || args.size() > 3) {
            yyerror("std.struct.decode expects 1 to 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_struct_encode ||
               functype == B_enum_encode) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    functype == B_struct_encode ? "std.struct.encode"
                                                : "std.enum.encode",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_enum_tag) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.enum.tag expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_sort ||
               functype == B_list_sort_in_place) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.list.sort expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_sort_by) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.list.sort_by expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_is_sorted) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.list.is_sorted expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_unique ||
               functype == B_list_unique_in_place) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.list.unique expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_unique_by) {
        if (args.size() != 2) {
            yyerror("std.list.unique_by expects 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_group_by ||
               functype == B_list_chunk) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    functype == B_list_group_by ? "std.list.group_by"
                                                : "std.list.chunk",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_window) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("std.list.window expects 2 or 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_zip) {
        if (args.size() < 2) {
            yyerror("std.list.zip expects at least 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_top_k ||
               functype == B_list_binary_search) {
        if (args.size() < 2 || args.size() > 3) {
            yyerror("%s expects 2 or 3 arguments, got %d",
                    functype == B_list_top_k ? "std.list.top_k"
                                             : "std.list.binary_search",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_insert) {
        if (args.size() != 3) {
            yyerror("std.list.insert expects 3 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_list_remove_at) {
        if (args.size() != 2) {
            yyerror("std.list.remove_at expects 2 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_deque_new) {
        if (!args.empty()) {
            yyerror("std.deque.new expects 0 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_deque_push_front ||
               functype == B_deque_push_back) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    functype == B_deque_push_front
                        ? "std.deque.push_front"
                        : "std.deque.push_back",
                    (int)args.size());
            return false;
        }
    } else if (functype >= B_deque_from_list &&
               functype <= B_deque_to_list) {
        if (args.size() != 1) {
            yyerror("std.deque function expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_heap_new) {
        if (args.size() != 1) {
            yyerror("std.heap.new expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_heap_from_list || functype == B_heap_push) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    functype == B_heap_from_list ? "std.heap.from_list"
                                                 : "std.heap.push",
                    (int)args.size());
            return false;
        }
    } else if (functype >= B_heap_size && functype <= B_heap_to_list) {
        if (args.size() != 1) {
            yyerror("std.heap function expects 1 argument, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_set_new) {
        if (!args.empty()) {
            yyerror("std.set.new expects 0 arguments, got %d",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_set_from_list || functype == B_set_size ||
               functype == B_set_values) {
        if (args.size() != 1) {
            yyerror("%s expects 1 argument, got %d",
                    functype == B_set_from_list ? "std.set.from_list"
                    : functype == B_set_size ? "std.set.size"
                                             : "std.set.values",
                    (int)args.size());
            return false;
        }
    } else if (functype == B_set_add || functype == B_set_remove ||
               functype == B_set_has || functype == B_set_union ||
               functype == B_set_intersect || functype == B_set_difference ||
               functype == B_set_is_subset) {
        if (args.size() != 2) {
            yyerror("%s expects 2 arguments, got %d",
                    functype == B_set_add ? "std.set.add"
                    : functype == B_set_remove ? "std.set.remove"
                    : functype == B_set_has ? "std.set.has"
                    : functype == B_set_union ? "std.set.union"
                    : functype == B_set_intersect ? "std.set.intersect"
                    : functype == B_set_difference ? "std.set.difference"
                                                   : "std.set.is_subset",
                    (int)args.size());
            return false;
        }
    } else if (functype >= B_tensor_zeros && functype <= B_tensor_all_close) {
        /* Tensor builtins validate their own arity in call_tensor_builtin. */
    } else if (functype >= B_tensor_sum_axis && functype <= B_tensor_top_k) {
        /* P1 tensor core builtins validate their own arity. */
    } else if (functype >= B_tensor_from_raw_bytes &&
               functype <= B_tensor_count_nonzero) {
        /* T0-T4 tensor interfaces validate their own arity. */
    } else if (functype == B_tensor_set_threads ||
               functype == B_tensor_threads) {
        /* Tensor thread configuration validates its own arity. */
    } else if (functype == B_tensor_call || functype == B_tensor_has_op ||
               functype == B_tensor_ops || functype == B_tensor_plugin_load ||
               functype == B_tensor_plugin_unload ||
               functype == B_tensor_plugin_list || functype == B_tensor_bind ||
               functype == B_tensor_call_bound ||
               functype == B_tensor_op_close ||
               functype == B_tensor_set_backend ||
               functype == B_tensor_clear_backend ||
               functype == B_tensor_backend ||
               functype == B_tensor_backends ||
               functype == B_tensor_device ||
               functype == B_tensor_devices ||
               functype == B_tensor_to_device ||
               functype == B_tensor_cpu ||
               functype == B_tensor_synchronize ||
               functype == B_tensor_backend_providers ||
               functype == B_tensor_resolve_backend ||
               functype == B_tensor_get_pair ||
               functype == B_tensor_set_pair ||
               functype == B_tensor_set_many ||
               functype == B_tensor_set_slice ||
               functype == B_tensor_set_slice_in_place ||
               functype == B_tensor_set_at ||
               functype == B_tensor_set_many_at ||
               functype == B_tensor_real ||
               functype == B_tensor_imag ||
               functype == B_tensor_conj ||
               functype == B_tensor_from_parts ||
               functype == B_tensor_bmm ||
               functype == B_tensor_broadcast_to ||
               functype == B_tensor_concat ||
               functype == B_tensor_split ||
               functype == B_tensor_gather ||
               functype == B_tensor_quantize_symmetric ||
               functype == B_tensor_quantize_symmetric_axis ||
               functype == B_tensor_dequantize_symmetric ||
               functype == B_tensor_unfold2d ||
               functype == B_tensor_fill_in_place ||
        functype == B_tensor_add_assign ||
        functype == B_tensor_sub_assign ||
        functype == B_tensor_mul_assign ||
        functype == B_tensor_scale_assign ||
        functype == B_tensor_copy_from ||
        functype == B_tensor_div_assign ||
        functype == B_tensor_abs_assign ||
        functype == B_tensor_clamp_assign ||
               functype == B_tensor_add_assign ||
               functype == B_tensor_sub_assign ||
               functype == B_tensor_mul_assign ||
               functype == B_tensor_scale_assign ||
               functype == B_tensor_copy_from ||
               functype == B_tensor_div_assign ||
               functype == B_tensor_abs_assign ||
               functype == B_tensor_clamp_assign ||
               functype == B_tensor_matmul_i8_scaled ||
               functype == B_tensor_conv2d_i8_scaled ||
               functype == B_tensor_atan2) {
        /* Tensor extension entry points validate their own arity. */
    } else if (functype == B_linalg_solve ||
               functype == B_linalg_identity ||
               functype == B_linalg_qr ||
               functype == B_linalg_svd ||
               functype == B_linalg_cholesky ||
               functype == B_linalg_lstsq ||
               functype == B_linalg_eigh ||
               functype == B_linalg_eigvals ||
               functype == B_linalg_eig ||
               functype == B_linalg_complex_solve ||
               functype == B_linalg_complex_inverse ||
               functype == B_linalg_complex_det ||
               functype == B_linalg_complex_eig ||
               functype == B_linalg_complex_eigvals) {
        /* Internal linalg builtins validate their own arity. */
    } else if (functype == B_inout_token) {
        if (!args.empty()) {
            yyerror("_inout.token expects no arguments");
            return false;
        }
    } else if (functype == B_inout_bind) {
        if (args.size() != 2) {
            yyerror("_inout.bind expects 2 arguments");
            return false;
        }
    } else if (functype == B_inout_finish) {
        if (args.size() != 1) {
            yyerror("_inout.finish expects 1 argument");
            return false;
        }
    } else if (functype == B_list_append_in_place ||
               functype == B_dict_delete_in_place) {
        /* In-place container variants validate their own arity. */
    } else if (functype == B_ipc_lock) {
        if (args.size() < 1 || args.size() > 2) {
            yyerror("std.ipc.lock expects path and optional "
                    "options, got %d", (int)args.size());
            return false;
        }
    } else if (functype == B_bytes_find) {
        /* std.bytes.find validates its own 2-or-3 argument form. */
    } else if (functype >= B_bytes_from_f16 && functype <= B_bytes_from_byte) {
        /* std.bytes scalar packers validate their own arity. */
    } else if (args.size() != 1) {
        yyerror("built-in function expects 1 argument, got %d", (int)args.size());
        return false;
    }
    return true;
}

static struct value_t *call_builtin_legacy(
    int functype, const std::vector<struct value_t *> &args) {
    if (functype >= B_inout_token && functype <= B_inout_finish)
        return call_inout_builtin(functype, args);
    if (functype == B_list || functype == B_dict) {
        const char *name = functype == B_list ? "std.list.new"
                                              : "std.dict.new";
        if (args.size() > 1) {
            yyerror("%s expects 0 or 1 arguments, got %d", name,
                    (int)args.size());
            return NULL;
        }
        if (args.empty())
            return (functype == B_list)
                       ? (struct value_t *)newlistval()
                       : (struct value_t *)newdictval();
        return (functype == B_list) ? list_new_from_value(args[0])
                                    : dict_new_from_value(args[0]);
    }

    if (functype == B_tuple) {
        if (args.size() > 1) {
            yyerror("std.tuple.new expects 0 or 1 arguments, got %d",
                    (int)args.size());
            return NULL;
        }
        if (args.empty())
            return (struct value_t *)newtupleval();
        struct value_t *collected = list_new_from_value(args[0]);
        if (!collected)
            return NULL;
        ((struct list_value_t *)collected)->payload->frozen = true;
        return collected;
    }

    if (functype == B_pair) {
        if (args.empty() || args.size() > 2) {
            yyerror("std.pair.new expects 1 or 2 arguments, got %d",
                    (int)args.size());
            return NULL;
        }
        if (args.size() == 2) {
            struct list_value_t *out = newtupleval();
            out->payload->items.push_back(dupval(args[0]));
            out->payload->items.push_back(dupval(args[1]));
            return (struct value_t *)out;
        }
        struct value_t *collected = list_new_from_value(args[0]);
        if (!collected)
            return NULL;
        struct list_value_t *items = (struct list_value_t *)collected;
        if (items->payload->items.size() != 2) {
            yyerror("std.pair.new expects exactly 2 elements, got %d",
                    (int)items->payload->items.size());
            freeval(collected);
            return NULL;
        }
        items->payload->frozen = true;
        return collected;
    }

    if (functype == B_format || functype == B_print ||
        functype == B_println || functype == B_console_write ||
        functype == B_console_write_line) {
        const bool is_raw_write = functype == B_console_write ||
                                  functype == B_console_write_line;
        const bool is_print = functype == B_print || functype == B_println ||
                              is_raw_write;
        const bool add_newline = functype == B_println ||
                                 functype == B_console_write_line;
        const char *name =
            functype == B_format ? "format"
            : functype == B_console_write ? "std.console.write"
            : functype == B_console_write_line ? "std.console.write_line"
            : functype == B_println ? "println"
                                    : "print";
        struct value_t *ret = NULL;
        if (is_raw_write) {
            if (args.size() > 1) {
                yyerror("%s expects 0 or 1 argument, got %d", name,
                        (int)args.size());
            } else {
                std::lock_guard<std::mutex> lock(stdio_output_mutex());
                if (!args.empty())
                    print_display_value(args[0]);
                if (add_newline) {
                    std::fputc('\n', stdout);
                    note_stdout_bytes_locked("\n", 1);
                }
                ret = newnull();
            }
        } else if (functype == B_format && args.empty()) {
            yyerror("format expects at least 1 argument");
        } else if (is_print && args.empty()) {
            if (add_newline) {
                std::lock_guard<std::mutex> lock(stdio_output_mutex());
                std::fputc('\n', stdout);
                note_stdout_bytes_locked("\n", 1);
            }
            ret = newnull();
        } else if (is_print && args.size() == 1) {
            std::lock_guard<std::mutex> lock(stdio_output_mutex());
            print_display_value(args[0]);
            if (add_newline) {
                std::fputc('\n', stdout);
                note_stdout_bytes_locked("\n", 1);
            }
            ret = newnull();
        } else if (args[0]->type != T_string) {
            yyerror("%s first argument must be a string, got %s", name,
                    typename_of(args[0]));
        } else {
            std::vector<struct value_t *> fmt_args(args.begin() + 1, args.end());
            std::string out;
            std::string error;
            if (!format_values(((struct string_value_t *)args[0])->value,
                               fmt_args, out, error)) {
                yyerror("%s", error.c_str());
            } else if (functype == B_format) {
                ret = newstrval(out.c_str());
            } else {
                std::lock_guard<std::mutex> lock(stdio_output_mutex());
                std::string text = out;
                if (add_newline)
                    text += '\n';
                std::fwrite(text.data(), 1, text.size(), stdout);
                note_stdout_bytes_locked(text.data(), text.size());
                ret = newnull();
            }
        }
        if (is_print && g_interactive) {
            std::lock_guard<std::mutex> lock(stdio_output_mutex());
            std::fflush(stdout);
        }
        return ret;
    }

    if (!validate_legacy_builtin_args(functype, args))
        return NULL;

    struct value_t *arg = args.empty() ? NULL : args[0];
    struct value_t *ret = NULL;

    if (functype >= B_sqrt && functype <= B_math_radians)
        return call_math_builtin(functype, args);
    if (functype >= B_math_exp2 && functype <= B_math_isqrt)
        return call_math_builtin(functype, args);
    if (functype == B_math_ipow || functype == B_pow_numeric)
        return call_math_builtin(functype, args);
    if (functype >= B_complex_exp && functype <= B_complex_pow)
        return call_math_builtin(functype, args);
#ifdef SKI_ENABLE_TENSOR
    if (functype >= B_tensor_zeros && functype <= B_tensor_all_close)
        return call_tensor_builtin(functype, args);
    if (functype >= B_tensor_sum_axis && functype <= B_tensor_top_k)
        return call_tensor_builtin(functype, args);
    if (functype >= B_tensor_from_raw_bytes &&
        functype <= B_tensor_count_nonzero)
        return call_tensor_builtin(functype, args);
    if (functype == B_tensor_dtype_name ||
        functype == B_tensor_dtype_from_string)
        return call_tensor_builtin(functype, args);
    if (functype == B_tensor_call || functype == B_tensor_has_op ||
        functype == B_tensor_ops || functype == B_tensor_plugin_load ||
        functype == B_tensor_plugin_unload ||
        functype == B_tensor_plugin_list || functype == B_tensor_bind ||
        functype == B_tensor_call_bound || functype == B_tensor_op_close ||
        functype == B_tensor_set_backend ||
        functype == B_tensor_clear_backend || functype == B_tensor_backend ||
        functype == B_tensor_backends ||
        functype == B_tensor_device ||
        functype == B_tensor_devices ||
        functype == B_tensor_to_device ||
        functype == B_tensor_cpu ||
        functype == B_tensor_synchronize ||
        functype == B_tensor_backend_providers ||
        functype == B_tensor_resolve_backend ||
        functype == B_tensor_get_pair || functype == B_tensor_set_pair ||
        functype == B_tensor_set_many || functype == B_tensor_set_slice ||
        functype == B_tensor_set_slice_in_place ||
        functype == B_tensor_set_at || functype == B_tensor_set_many_at ||
        functype == B_tensor_real || functype == B_tensor_imag ||
        functype == B_tensor_conj || functype == B_tensor_from_parts ||
        functype == B_tensor_bmm || functype == B_tensor_broadcast_to ||
        functype == B_tensor_concat || functype == B_tensor_split ||
        functype == B_tensor_gather ||
        functype == B_tensor_quantize_symmetric ||
        functype == B_tensor_quantize_symmetric_axis ||
        functype == B_tensor_dequantize_symmetric ||
        functype == B_tensor_unfold2d ||
        functype == B_tensor_fill_in_place ||
        functype == B_tensor_add_assign ||
        functype == B_tensor_sub_assign ||
        functype == B_tensor_mul_assign ||
        functype == B_tensor_scale_assign ||
        functype == B_tensor_copy_from ||
        functype == B_tensor_div_assign ||
        functype == B_tensor_abs_assign ||
        functype == B_tensor_clamp_assign ||
        functype == B_tensor_matmul_i8_scaled ||
        functype == B_tensor_conv2d_i8_scaled ||
        functype == B_tensor_set_threads ||
        functype == B_tensor_threads ||
        functype == B_tensor_atan2)
        return call_tensor_builtin(functype, args);
    if (functype == B_linalg_det || functype == B_linalg_solve ||
        functype == B_linalg_inverse || functype == B_linalg_identity ||
        functype == B_linalg_diag || functype == B_linalg_qr ||
        functype == B_linalg_svd || functype == B_linalg_cholesky ||
        functype == B_linalg_lstsq || functype == B_linalg_eigh ||
        functype == B_linalg_eigvals || functype == B_linalg_eig ||
        functype == B_linalg_complex_solve ||
        functype == B_linalg_complex_inverse ||
        functype == B_linalg_complex_det ||
        functype == B_linalg_complex_eig ||
        functype == B_linalg_complex_eigvals)
        return call_linalg_builtin(functype, args);
#endif
    if (functype >= B_list_slice && functype <= B_list_binary_search)
        return call_list_builtin(functype, args);
    if (functype == B_list_insert || functype == B_list_remove_at ||
        functype == B_list_append_in_place ||
        functype == B_list_reverse_in_place ||
        functype == B_list_sort_in_place ||
        functype == B_list_unique_in_place)
        return call_list_builtin(functype, args);
    if (functype >= B_dict_get && functype <= B_dict_merge)
        return call_dict_builtin(functype, args);
    if (functype == B_dict_delete_in_place)
        return call_dict_builtin(functype, args);
    if (functype == B_dict_index_by)
        return call_dict_builtin(functype, args);
    if (functype >= B_string_join && functype <= B_string_to_upper)
        return call_string_builtin(functype, args);
    if (functype >= B_int && functype <= B_type_source)
        return call_convert_builtin(functype, args);
    if (functype == B_type_package || functype == B_type_module_name)
        return call_convert_builtin(functype, args);
    /* Retained std.fs IDs and appended std.fs tasks. */
    if (functype == B_read_text || functype == B_write_text ||
        functype == B_fs_append_text || functype == B_fs_exists ||
        functype == B_fs_open || functype == B_fs_open_mode ||
        functype == B_fs_read_text_async ||
        functype == B_fs_write_text_async ||
        functype == B_fs_append_text_async || functype == B_fs_exists_async)
        return call_file_builtin(functype, args);
    if (functype == B_read_bytes || functype == B_write_bytes ||
        functype == B_append_bytes || functype == B_fs_read_bytes_async ||
        functype == B_fs_write_bytes_async ||
        functype == B_fs_append_bytes_async)
        return call_bytes_builtin(functype, args);
    if (functype == B_fs_stat_async || functype == B_fs_listdir_async ||
        functype == B_fs_mkdir_async || functype == B_fs_remove_async ||
        functype == B_fs_rename_async || functype == B_fs_copy_async ||
        functype == B_fs_glob_async || functype == B_fs_which_async ||
        functype == B_fs_mkdtemp_async)
        return call_fs_extra_builtin(functype, args);
    if (functype == B_command || functype == B_command_status ||
        functype == B_input || functype == B_console_read_line)
        return call_file_builtin(functype, args);
    if ((functype >= B_split && functype <= B_substr) ||
        functype == B_string_as_bytes)
        return call_text_builtin(functype, args);
    if ((functype >= B_bytes_from_string && functype <= B_append_bytes) ||
        functype == B_bytes_byte_order)
        return call_bytes_builtin(functype, args);
    if (functype == B_bytes_find ||
        functype == B_bytes_extend_in_place ||
        functype == B_bytes_view)
        return call_bytes_builtin(functype, args);
    if (functype >= B_bytes_from_f16 && functype <= B_bytes_from_byte)
        return call_bytes_builtin(functype, args);
    if (functype >= B_deque_new && functype <= B_deque_to_list)
        return call_deque_builtin(functype, args);
    if (functype >= B_heap_new && functype <= B_heap_to_list)
        return call_heap_builtin(functype, args);
    if (functype >= B_set_new && functype <= B_set_is_subset)
        return call_set_builtin(functype, args);

    switch (functype) {
        case B_enum_decode:
            ret = enum_decode_builtin(args);
            break;
        case B_enum_tag:
            if (args.size() == 1)
                ret = enum_tag_from_value(arg);
            else
                ret = enum_tag_from_name(args[0], args[1]);
            break;
        case B_struct_decode:
            ret = struct_decode_builtin(args);
            break;
        case B_struct_encode:
            ret = struct_encode_value(args[0], args[1]);
            break;
        case B_enum_encode:
            ret = enum_encode_value(args[0], args[1]);
            break;

        case B_len:
            if (arg->type == T_string) {
                ret = newintval((long long)string_length(
                    (struct string_value_t *)arg));
            } else if (arg->type == T_char || arg->type == T_byte) {
                ret = newintval(1);
            } else if (arg->type == T_bytes) {
                ret = newintval((long long)((struct bytes_value_t *)arg)->value.size());
            } else if (arg->type == T_list) {
                ret = newintval((long long)((struct list_value_t *)arg)->payload->items.size());
            } else if (arg->type == T_dict) {
                ret = newintval((long long)((struct dict_value_t *)arg)->payload->items.size());
            } else if (arg->type == T_deque) {
                struct deque_value_t *deque = (struct deque_value_t *)arg;
                ret = newintval((long long)(deque->payload->front_size +
                                            deque->payload->back_size));
            } else if (arg->type == T_heap) {
                ret = newintval(
                    (long long)((struct heap_value_t *)arg)->payload->size);
            } else if (arg->type == T_set) {
                ret = newintval(
                    (long long)((struct set_value_t *)arg)->payload->size);
            } else {
                yyerror("length expects char, byte, string, bytes, list, "
                        "dict, deque, heap, or set, got %s",
                        typename_of(arg));
            }
            break;
        case B_utils_die: {
            if (!args[0] || args[0]->type != T_string) {
                yyerror("std.utils.die expects a string message, got %s",
                        typename_of(args[0]));
                break;
            }
            long long code = 2;
            if (args.size() == 2) {
                if (!args[1] || args[1]->type != T_int) {
                    yyerror("std.utils.die expects an int exit code, got %s",
                            typename_of(args[1]));
                    break;
                }
                code = ((struct int_value_t *)args[1])->value;
                if (code < 0 || code > 255) {
                    yyerror("std.utils.die code must be between 0 and 255, "
                            "got %lld", code);
                    break;
                }
            }
            const char *message =
                ((struct string_value_t *)args[0])->value;
            std::fflush(stdout);
            std::fputs(message ? message : "", stderr);
            std::fputc('\n', stderr);
            std::fflush(stderr);
            sys_exit_request((int)code);
            return newnull();
        }
        case B_range: {
            long long start = 0;
            long long length = 0;
            long long step = 1;

            if (args.size() == 1) {
                if (args[0]->type != T_int) {
                    yyerror("range length must be an integer");
                    break;
                }
                length = ((struct int_value_t *)args[0])->value;
            } else {
                if (args[0]->type != T_int) {
                    yyerror("range start must be an integer");
                    break;
                }
                start = ((struct int_value_t *)args[0])->value;
                if (args[1]->type != T_int) {
                    yyerror("range length must be an integer");
                    break;
                }
                length = ((struct int_value_t *)args[1])->value;
                if (args.size() == 3) {
                    if (args[2]->type != T_int) {
                        yyerror("range step must be an integer");
                        break;
                    }
                    step = ((struct int_value_t *)args[2])->value;
                }
            }

            if (length < 0) {
                yyerror("range length must be non-negative");
                break;
            }
            if (step == 0) {
                yyerror("range step must not be zero");
                break;
            }

            struct list_value_t *list = newlistval();
            list->payload->items.reserve((size_t)length);
            for (long long i = 0; i < length; ++i) {
                __int128 value = (__int128)start + (__int128)i * step;
                if (value < LLONG_MIN || value > LLONG_MAX) {
                    yyerror("range value overflow");
                    freeval((struct value_t *)list);
                    list = NULL;
                    break;
                }
                list->payload->items.push_back(newintval((long long)value));
            }
            if (list)
                ret = (struct value_t *)list;
            break;
        }
        default:
            yyerror("unknown built-in function %d", functype);
            break;
    }
    return ret;
}

namespace {

const char *async_api_name(int functype) {
    switch (functype) {
        case B_io_read_async: return "std.io.read_async";
        case B_io_read_exact_async: return "std.io.read_exact_async";
        case B_io_read_all_async: return "std.io.read_all_async";
        case B_io_read_line_async: return "std.io.read_line_async";
        case B_io_read_text_async: return "std.io.read_text_async";
        case B_io_read_line_text_async: return "std.io.read_line_text_async";
        case B_io_write_async: return "std.io.write_async";
        case B_io_write_all_async: return "std.io.write_all_async";
        case B_io_write_text_async: return "std.io.write_text_async";
        case B_io_copy_async: return "std.io.copy_async";
        case B_io_flush_async: return "std.io.flush_async";
        case B_io_close_async: return "std.io.close_async";

        case B_fs_read_bytes_async: return "std.fs.read_bytes_async";
        case B_fs_read_text_async: return "std.fs.read_text_async";
        case B_fs_write_bytes_async: return "std.fs.write_bytes_async";
        case B_fs_write_text_async: return "std.fs.write_text_async";
        case B_fs_append_bytes_async: return "std.fs.append_bytes_async";
        case B_fs_append_text_async: return "std.fs.append_text_async";
        case B_fs_exists_async: return "std.fs.exists_async";
        case B_fs_stat_async: return "std.fs.stat_async";
        case B_fs_listdir_async: return "std.fs.listdir_async";
        case B_fs_mkdir_async: return "std.fs.mkdir_async";
        case B_fs_remove_async: return "std.fs.remove_async";
        case B_fs_rename_async: return "std.fs.rename_async";
        case B_fs_copy_async: return "std.fs.copy_async";
        case B_fs_glob_async: return "std.fs.glob_async";
        case B_fs_which_async: return "std.fs.which_async";
        case B_fs_mkdtemp_async: return "std.fs.mkdtemp_async";

        case B_net_tcp_connect_async: return "std.net.tcp_connect_async";
        case B_net_tcp_listen_async: return "std.net.tcp_listen_async";
        case B_net_tcp_accept_async: return "std.net.tcp_accept_async";
        case B_net_tcp_send_async: return "std.net.tcp_send_async";
        case B_net_tcp_recv_async: return "std.net.tcp_recv_async";
        case B_net_resolve_async: return "std.net.resolve_async";
        case B_net_tcp_shutdown_async: return "std.net.tcp_shutdown_async";
        case B_net_udp_bind_async: return "std.net.udp_bind_async";
        case B_net_udp_sendto_async: return "std.net.udp_sendto_async";
        case B_net_udp_recvfrom_async: return "std.net.udp_recvfrom_async";

        case B_ffi_call_async: return "std.ffi.call_async";

        case B_http_client_request_async: return "std.http.request_async";
        case B_http_client_get_async: return "std.http.get_async";
        case B_http_client_post_async: return "std.http.post_async";
        case B_http_request_many_async: return "std.http.request_many_async";
        case B_http_accept_async: return "std.http.accept_async";
        case B_http_respond_async: return "std.http.respond_async";

        case B_ws_connect_async: return "std.websocket.connect_async";
        case B_ws_send_async: return "std.websocket.send_async";
        case B_ws_receive_async: return "std.websocket.receive_async";

        default:
            return nullptr;
    }
}

}  // namespace

struct value_t *call_builtin(int functype,
                             const std::vector<struct value_t *> &args) {
    const char *name = async_api_name(functype);
    if (name && !async_require_fiber(name))
        return NULL;
    struct value_t *result = call_builtin_inner(functype, args);
    return name ? async_await_task_value(result) : result;
}

struct value_t *call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_inner(functype, args);
}
