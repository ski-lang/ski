#include "builtins_tensor_internal.h"
#include "builtin_enum.h"
#include "native_policy.h"
#include "platform.h"
#include "tensor_backend.h"
#include "tensor_op.h"
#include "tensor_plugin.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using namespace tensor_builtin;

namespace {

#ifdef SKI_ENABLE_TENSOR_PLUGIN
/*
 * Tensor plugins are optional installs released with the main program.
 * `plugin_load` accepts either an explicit library path or a short name that
 * is resolved under SKI_TENSOR_PLUGIN_PATH, <exe>/plugins and
 * <exe>/../lib/ski/plugins.
 */
std::vector<std::string> tensor_plugin_search_dirs() {
    std::vector<std::string> dirs;
#ifdef _WIN32
    const char separator = ';';
#else
    const char separator = ':';
#endif
    if (const char *configured = std::getenv("SKI_TENSOR_PLUGIN_PATH")) {
        std::string text = configured;
        std::size_t start = 0;
        while (start <= text.size()) {
            std::size_t end = text.find(separator, start);
            if (end == std::string::npos)
                end = text.size();
            if (end > start)
                dirs.push_back(text.substr(start, end - start));
            start = end + 1;
        }
    }
    const std::string executable = platform_executable_path();
    if (!executable.empty()) {
        std::filesystem::path base =
            std::filesystem::path(executable).parent_path();
        dirs.push_back((base / "plugins").string());
        dirs.push_back((base / ".." / "lib" / "ski" / "plugins")
                           .lexically_normal()
                           .string());
    }
    return dirs;
}

bool tensor_plugin_argument_is_path(const std::string &text) {
    if (text.find('/') != std::string::npos ||
        text.find('\\') != std::string::npos)
        return true;
    for (const char *suffix : {".so", ".dll", ".dylib"}) {
        const std::size_t length = std::strlen(suffix);
        if (text.size() >= length &&
            text.compare(text.size() - length, length, suffix) == 0)
            return true;
    }
    return false;
}

std::vector<std::string> tensor_plugin_file_names(const std::string &name) {
#ifdef _WIN32
    return {"ski_tensor_" + name + ".dll",
            "libski_tensor_" + name + ".dll"};
#elif defined(__APPLE__)
    return {"libski_tensor_" + name + ".dylib",
            "ski_tensor_" + name + ".dylib"};
#else
    return {"libski_tensor_" + name + ".so",
            "ski_tensor_" + name + ".so"};
#endif
}

bool resolve_tensor_plugin_path(const std::string &argument,
                                std::string &resolved,
                                tensor_error &error) {
    if (tensor_plugin_argument_is_path(argument)) {
        resolved = argument;
        return true;
    }
    const std::vector<std::string> dirs = tensor_plugin_search_dirs();
    const std::vector<std::string> names =
        tensor_plugin_file_names(argument);
    for (const std::string &dir : dirs) {
        for (const std::string &name : names) {
            std::filesystem::path candidate =
                std::filesystem::path(dir) / name;
            std::error_code ec;
            if (std::filesystem::is_regular_file(candidate, ec)) {
                resolved = candidate.string();
                return true;
            }
        }
    }
    std::string message =
        "cannot find tensor plugin '" + argument + "'";
    if (dirs.empty()) {
        message += "; no plugin search directories are configured";
    } else {
        message += "; searched: ";
        for (std::size_t i = 0; i < dirs.size(); ++i) {
            if (i)
                message += ", ";
            message += dirs[i];
        }
    }
    error.set("tensor.plugin_load", message);
    return false;
}
#endif

struct value_t *apply_binary(int functype, struct value_t *left,
                             struct value_t *right, tensor_binary_kind op) {
    struct tensor_value_t *a = require_tensor(functype, left);
    struct tensor_value_t *b = require_tensor(functype, right);
    if (!a || !b)
        return NULL;
    tensor_error error;
    const tensor_storage_ptr &left_storage = tensor_storage_of(a);
    const tensor_storage_ptr &right_storage = tensor_storage_of(b);
    if (!left_storage || !right_storage) {
        error.set("tensor.shape", "cannot operate on an empty tensor");
        return raise_tensor_error(error);
    }
    tensor_storage_ptr result;
    if (!tensor_binary_op(left_storage, right_storage, op, &result, &error))
        return raise_tensor_error(error);
    return newtensorval(std::move(result));
}

struct value_t *apply_reduction(int functype, struct value_t *value,
                                tensor_reduction_op op) {
    struct tensor_value_t *tensor = require_tensor(functype, value);
    if (!tensor)
        return NULL;
    tensor_error error;
    const tensor_storage_ptr &storage = tensor_storage_of(tensor);
    if (!storage) {
        error.set("tensor.shape", "cannot reduce an empty tensor");
        return raise_tensor_error(error);
    }
    tensor_number result;
    if (!tensor_reduce(storage, op, &result, &error))
        return raise_tensor_error(error);
    if (result.is_int)
        return newintval((long long)result.integer);
    return newfloatval(result.real);
}

const char *tensor_string_arg(int functype, struct value_t *value,
                              const char *what) {
    if (!value || value->type != T_string) {
        yyerror("%s expects %s to be a string", tensor_builtin_name(functype),
                what);
        return NULL;
    }
    return ((struct string_value_t *)value)->value;
}

bool collect_tensor_op_inputs(int functype, struct value_t *value,
                              std::vector<tensor_storage_ptr> &inputs) {
    if (value && value->type == T_tensor) {
        inputs.push_back(
            tensor_storage_of((struct tensor_value_t *)value));
        return true;
    }
    if (!value || value->type != T_list) {
        yyerror("%s expects a tensor or a list of tensors",
                tensor_builtin_name(functype));
        return false;
    }

    const auto &items = ((struct list_value_t *)value)->payload->items;
    inputs.reserve(items.size());
    for (struct value_t *item : items) {
        if (!item || item->type != T_tensor) {
            yyerror("%s inputs must be tensors, got %s",
                    tensor_builtin_name(functype), typename_of(item));
            return false;
        }
        inputs.push_back(
            tensor_storage_of((struct tensor_value_t *)item));
    }
    return true;
}

bool parse_tensor_op_options(int functype, struct value_t *value,
                             tensor_op_options &options) {
    if (!value)
        return true;
    if (value->type != T_dict) {
        yyerror("%s options must be a dict", tensor_builtin_name(functype));
        return false;
    }

    struct dict_value_t *dict = (struct dict_value_t *)value;
    for (auto &entry : dict->payload->items) {
        if (!entry.first || entry.first->type != T_string) {
            yyerror("%s option keys must be strings",
                    tensor_builtin_name(functype));
            return false;
        }
        const char *key = ((struct string_value_t *)entry.first)->value;
        if (std::strcmp(key, "deterministic") == 0) {
            if (!entry.second || entry.second->type != T_bool) {
                yyerror("%s: option deterministic expects bool",
                        tensor_builtin_name(functype));
                return false;
            }
            options.deterministic =
                ((struct bool_value_t *)entry.second)->value;
        } else if (std::strcmp(key, "allow_inplace") == 0) {
            if (!entry.second || entry.second->type != T_bool) {
                yyerror("%s: option allow_inplace expects bool",
                        tensor_builtin_name(functype));
                return false;
            }
            options.allow_inplace =
                ((struct bool_value_t *)entry.second)->value;
        } else {
            yyerror("%s: unknown option %s", tensor_builtin_name(functype),
                    key);
            return false;
        }
    }
    return true;
}

struct backend_options {
    std::string dtype;
    std::string device = "cpu";
    tensor_device_id device_id{};
};

bool parse_backend_options(int functype, struct value_t *value,
                           backend_options &options, tensor_error &error) {
    if (!value)
        return true;
    if (value->type != T_dict) {
        yyerror("%s options must be a dict", tensor_builtin_name(functype));
        return false;
    }
    struct dict_value_t *dict = (struct dict_value_t *)value;
    for (auto &entry : dict->payload->items) {
        if (!entry.first || entry.first->type != T_string) {
            yyerror("%s option keys must be strings",
                    tensor_builtin_name(functype));
            return false;
        }
        const char *key = ((struct string_value_t *)entry.first)->value;
        if (std::strcmp(key, "dtype") == 0) {
            if (!entry.second) {
                yyerror("%s: option dtype expects std.tensor.DType",
                        tensor_builtin_name(functype));
                return false;
            }
            tensor_error dtype_error;
            tensor_dtype parsed_dtype = TENSOR_F64;
            if (!tensor_dtype_enum_arg(entry.second, parsed_dtype,
                                       dtype_error)) {
                yyerror("%s: %s", tensor_builtin_name(functype),
                        dtype_error.message.c_str());
                return false;
            }
            options.dtype = tensor_dtype_name(parsed_dtype);
        } else if (std::strcmp(key, "device") == 0) {
            if (!entry.second || entry.second->type != T_string) {
                yyerror("%s: option device expects a string",
                        tensor_builtin_name(functype));
                return false;
            }
            tensor_device_id parsed;
            if (!tensor_device_parse(
                    ((struct string_value_t *)entry.second)->value, true,
                    &parsed, &error))
                return false;
            options.device_id = parsed;
            options.device = tensor_device_name(parsed);
        } else {
            yyerror("%s: unknown option %s", tensor_builtin_name(functype),
                    key);
            return false;
        }
    }
    return true;
}

struct value_t *backend_option_result(bool ok, tensor_error &error) {
    if (ok)
        return NULL;
    if (error.failed())
        return raise_tensor_error(error);
    return NULL;
}

struct value_t *backend_dtype_value(const std::string &dtype) {
    if (dtype.empty())
        return newnull();
    std::string variant;
    variant.reserve(dtype.size());
    for (char ch : dtype)
        variant.push_back(
            (char)std::toupper((unsigned char)ch));
    value_t *value = builtin_enum_value("std.tensor", "DType",
                                        variant.c_str());
    return value ? value : newnull();
}

struct value_t *wrap_tensor_op_outputs(
    std::vector<tensor_storage_ptr> &outputs) {
    if (outputs.size() == 1)
        return newtensorval(std::move(outputs[0]));

    struct list_value_t *list = newlistval();
    list->payload->items.reserve(outputs.size());
    for (tensor_storage_ptr &output : outputs)
        list->payload->items.push_back(newtensorval(std::move(output)));
    return (struct value_t *)list;
}

struct tensor_bound_op_payload {
    tensor_bound_op_ptr op;
};

std::string describe_tensor_bound_op(const void *data) {
    const auto *payload =
        static_cast<const tensor_bound_op_payload *>(data);
    if (!payload || !payload->op)
        return "<tensor op: closed>";
    return "<tensor op: " + payload->op->desc.name + ">";
}

const struct native_type kTensorBoundOpType = {
    "tensor_op",
    describe_tensor_bound_op,
};

struct tensor_bound_op_payload *tensor_bound_payload(int functype,
                                                     struct value_t *value) {
    if (!value || value->type != T_userdata) {
        yyerror("%s expects a tensor op handle, got %s",
                tensor_builtin_name(functype), typename_of(value));
        return NULL;
    }
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta != &kTensorBoundOpType || !userdata->data) {
        yyerror("%s expects a tensor op handle", tensor_builtin_name(functype));
        return NULL;
    }
    return static_cast<tensor_bound_op_payload *>(userdata->data.get());
}

} // namespace

struct value_t *call_tensor_ops_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    tensor_error error;
    switch (functype) {
        case B_tensor_add:
        case B_tensor_sub:
        case B_tensor_mul:
        case B_tensor_div: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            tensor_binary_kind op = TENSOR_ADD;
            if (functype == B_tensor_sub)
                op = TENSOR_SUB;
            else if (functype == B_tensor_mul)
                op = TENSOR_MUL;
            else if (functype == B_tensor_div)
                op = TENSOR_DIV;
            return apply_binary(functype, args[0], args[1], op);
        }
        case B_tensor_atan2: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_storage_ptr result;
            if (!tensor_atan2(tensor_storage_of(left),
                              tensor_storage_of(right), &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_neg: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            tensor_error error;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "cannot negate an empty tensor");
                return raise_tensor_error(error);
            }
            tensor_storage_ptr result;
            if (!tensor_neg(storage, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_fill_in_place: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (value->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            if (!is_numeric(args[1])) {
                yyerror("%s expects a numeric value, got %s",
                        tensor_builtin_name(functype),
                        typename_of(args[1]));
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = value->value.storage;
            const bool is_int = args[1]->type == T_int;
            const long long int_value =
                is_int ? ((struct int_value_t *)args[1])->value : 0;
            if (!tensor_fill_in_place(storage, as_double(args[1]), is_int,
                                     (std::int64_t)int_value, &error))
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_add_assign:
        case B_tensor_sub_assign:
        case B_tensor_mul_assign:
        case B_tensor_div_assign: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            if (left->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = left->value.storage;
            const bool ok =
                functype == B_tensor_add_assign
                    ? tensor_add_assign(storage, tensor_storage_of(right),
                                        &error)
                    : functype == B_tensor_sub_assign
                          ? tensor_sub_assign(storage,
                                              tensor_storage_of(right),
                                              &error)
                          : functype == B_tensor_mul_assign
                                ? tensor_mul_assign(
                                      storage, tensor_storage_of(right),
                                      &error)
                                : tensor_div_assign(
                                      storage, tensor_storage_of(right),
                                      &error);
            if (!ok)
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_abs_assign: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (value->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = value->value.storage;
            if (!tensor_abs_assign(storage, &error))
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_clamp_assign: {
            if (!check_arity(functype, args.size(), 3))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (value->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            if (!is_numeric(args[1]) || !is_numeric(args[2])) {
                yyerror("%s expects numeric bounds",
                        tensor_builtin_name(functype));
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = value->value.storage;
            if (!tensor_clamp_assign(storage, true, as_double(args[1]),
                                     true, as_double(args[2]), &error))
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_copy_from: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            if (left->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = left->value.storage;
            if (!tensor_copy_from(storage, tensor_storage_of(right),
                                  &error))
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_scale_assign: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (value->readonly) {
                yyerror("cannot modify a read-only tensor");
                return NULL;
            }
            if (!is_numeric(args[1])) {
                yyerror("%s expects a numeric factor, got %s",
                        tensor_builtin_name(functype),
                        typename_of(args[1]));
                return NULL;
            }
            tensor_error error;
            tensor_storage_ptr &storage = value->value.storage;
            const bool factor_is_int = args[1]->type == T_int;
            const long long int_factor =
                factor_is_int ? ((struct int_value_t *)args[1])->value : 0;
            if (!tensor_scale_assign(storage, as_double(args[1]),
                                     factor_is_int,
                                     (std::int64_t)int_factor, &error))
                return raise_tensor_error(error);
            return dupval(args[0]);
        }
        case B_tensor_scale: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *value = require_tensor(functype, args[0]);
            if (!value)
                return NULL;
            if (!is_numeric(args[1])) {
                yyerror("%s expects a numeric factor, got %s",
                        tensor_builtin_name(functype), typename_of(args[1]));
                return NULL;
            }
            tensor_error error;
            const tensor_storage_ptr &storage = tensor_storage_of(value);
            if (!storage) {
                error.set("tensor.shape", "cannot scale an empty tensor");
                return raise_tensor_error(error);
            }
            const bool factor_is_int = args[1]->type == T_int;
            const long long int_factor =
                factor_is_int ? ((struct int_value_t *)args[1])->value : 0;
            tensor_storage_ptr result;
            if (!tensor_scale(storage, as_double(args[1]), factor_is_int,
                              (std::int64_t)int_factor, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_sum:
        case B_tensor_mean:
        case B_tensor_min:
        case B_tensor_max: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            tensor_reduction_op op = TENSOR_SUM;
            if (functype == B_tensor_mean)
                op = TENSOR_MEAN;
            else if (functype == B_tensor_min)
                op = TENSOR_MIN;
            else if (functype == B_tensor_max)
                op = TENSOR_MAX;
            return apply_reduction(functype, args[0], op);
        }
        case B_tensor_matmul: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            tensor_error error;
            const tensor_storage_ptr &left_storage = tensor_storage_of(left);
            const tensor_storage_ptr &right_storage = tensor_storage_of(right);
            if (!left_storage || !right_storage) {
                error.set("tensor.shape", "cannot multiply an empty tensor");
                return raise_tensor_error(error);
            }
            /* Complex matmul stays on the native complex kernel; the
             * real-dtype matmul backend override is for real BLAS plugins
             * such as OpenBLAS and does not accept interleaved complex
             * tensors. */
            tensor_bound_op_ptr backend =
                tensor_dtype_is_complex(left_storage->dtype)
                    ? nullptr
                    : tensor_op_backend_get(
                          "matmul", tensor_dtype_name(left_storage->dtype));
            if (backend) {
                std::vector<tensor_storage_ptr> inputs{left_storage,
                                                       right_storage};
                std::vector<tensor_storage_ptr> outputs;
                tensor_op_options options;
                if (!tensor_op_call_bound(backend, inputs, options, &outputs,
                                          &error))
                    return raise_tensor_error(error);
                if (outputs.size() != 1) {
                    error.set("tensor.op_invalid",
                              "matmul backend must return one tensor");
                    return raise_tensor_error(error);
                }
                return newtensorval(std::move(outputs[0]));
            }
            tensor_storage_ptr result;
            if (!tensor_matmul(left_storage, right_storage, &result, &error))
                return raise_tensor_error(error);
            return newtensorval(std::move(result));
        }
        case B_tensor_equal:
        case B_tensor_all_close: {
            if (!check_arity(functype, args.size(), 2))
                return NULL;
            struct tensor_value_t *left = require_tensor(functype, args[0]);
            struct tensor_value_t *right = require_tensor(functype, args[1]);
            if (!left || !right)
                return NULL;
            const tensor_storage_ptr &left_storage = tensor_storage_of(left);
            const tensor_storage_ptr &right_storage = tensor_storage_of(right);
            if (!left_storage || !right_storage)
                return newboolval(left_storage == right_storage);
            const bool equal =
                functype == B_tensor_equal
                    ? tensor_equal(*left_storage, *right_storage)
                    : tensor_all_close(*left_storage, *right_storage, 1e-5,
                                       1e-8);
            return newboolval(equal);
        }
        case B_tensor_call: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            const char *name = tensor_string_arg(functype, args[0], "name");
            if (!name)
                return NULL;

            std::vector<tensor_storage_ptr> inputs;
            if (!collect_tensor_op_inputs(functype, args[1], inputs))
                return NULL;

            tensor_op_options options;
            if (args.size() == 3 &&
                !parse_tensor_op_options(functype, args[2], options))
                return NULL;

            std::vector<tensor_storage_ptr> outputs;
            if (!tensor_op_call(name, inputs, options, &outputs, &error))
                return raise_tensor_error(error);
            if (outputs.empty()) {
                error.set("tensor.op_invalid",
                          std::string("tensor op returned no outputs: ") +
                              name);
                return raise_tensor_error(error);
            }
            return wrap_tensor_op_outputs(outputs);
        }
        case B_tensor_has_op: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            const char *name = tensor_string_arg(functype, args[0], "name");
            if (!name)
                return NULL;
            return newboolval(tensor_op_has(name));
        }
        case B_tensor_ops: {
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            struct list_value_t *list = newlistval();
            for (const std::string &name : tensor_op_names())
                list->payload->items.push_back(newstrval(name.c_str()));
            return (struct value_t *)list;
        }
        case B_tensor_plugin_load: {
#ifdef SKI_ENABLE_TENSOR_PLUGIN
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            const char *path = tensor_string_arg(functype, args[0], "path");
            if (!path)
                return NULL;
            if (!ski_native_load_allowed("std.tensor.plugin_load"))
                return NULL;
            std::string resolved;
            if (!resolve_tensor_plugin_path(path, resolved, error))
                return raise_tensor_error(error);
            tensor_plugin_info info;
            if (!tensor_plugin_load(resolved, &info, &error))
                return raise_tensor_error(error);
            return newstrval(info.name.c_str());
#else
            error.set("tensor.plugin_load",
                      "tensor backend plugins are not available in this build");
            return raise_tensor_error(error);
#endif
        }
        case B_tensor_plugin_unload: {
#ifdef SKI_ENABLE_TENSOR_PLUGIN
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            const char *name = tensor_string_arg(functype, args[0], "name");
            if (!name)
                return NULL;
            if (!tensor_plugin_unload(name, &error))
                return raise_tensor_error(error);
            return newboolval(true);
#else
            error.set("tensor.plugin_load",
                      "tensor backend plugins are not available in this build");
            return raise_tensor_error(error);
#endif
        }
        case B_tensor_plugin_list: {
#ifdef SKI_ENABLE_TENSOR_PLUGIN
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            struct list_value_t *list = newlistval();
            for (const tensor_plugin_info &info : tensor_plugin_list()) {
                struct dict_value_t *item = newdictval();
                dict_append_item(item, newstrval("name"),
                                 newstrval(info.name.c_str()));
                dict_append_item(item, newstrval("path"),
                                 newstrval(info.path.c_str()));
                dict_append_item(item, newstrval("op_count"),
                                 newintval((long long)info.op_count));
                list->payload->items.push_back((struct value_t *)item);
            }
            return (struct value_t *)list;
#else
            return (struct value_t *)newlistval();
#endif
        }
        case B_tensor_bind: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            const char *name = tensor_string_arg(functype, args[0], "name");
            if (!name)
                return NULL;
            tensor_bound_op_ptr bound = tensor_op_bind(name, &error);
            if (!bound)
                return raise_tensor_error(error);
            auto payload = std::make_shared<tensor_bound_op_payload>();
            payload->op = std::move(bound);
            return newuserdataval(
                &kTensorBoundOpType,
                std::static_pointer_cast<void>(std::move(payload)));
        }
        case B_tensor_call_bound: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            tensor_bound_op_payload *payload =
                tensor_bound_payload(functype, args[0]);
            if (!payload)
                return NULL;
            if (!payload->op) {
                error.set("tensor.op_closed",
                          "tensor op handle is already closed");
                return raise_tensor_error(error);
            }
            std::vector<tensor_storage_ptr> inputs;
            if (!collect_tensor_op_inputs(functype, args[1], inputs))
                return NULL;
            tensor_op_options options;
            if (args.size() == 3 &&
                !parse_tensor_op_options(functype, args[2], options))
                return NULL;
            std::vector<tensor_storage_ptr> outputs;
            if (!tensor_op_call_bound(payload->op, inputs, options, &outputs,
                                      &error))
                return raise_tensor_error(error);
            if (outputs.empty()) {
                error.set("tensor.op_invalid",
                          "tensor op returned no outputs");
                return raise_tensor_error(error);
            }
            return wrap_tensor_op_outputs(outputs);
        }
        case B_tensor_op_close: {
            if (!check_arity(functype, args.size(), 1))
                return NULL;
            tensor_bound_op_payload *payload =
                tensor_bound_payload(functype, args[0]);
            if (!payload)
                return NULL;
            payload->op.reset();
            return newboolval(true);
        }
        case B_tensor_set_backend: {
            if (!check_arity_range(functype, args.size(), 2, 3))
                return NULL;
            const char *op_name =
                tensor_string_arg(functype, args[0], "op name");
            const char *backend_name =
                tensor_string_arg(functype, args[1], "backend");
            if (!op_name || !backend_name)
                return NULL;
            backend_options options;
            tensor_error option_error;
            if (!parse_backend_options(functype,
                                       args.size() == 3 ? args[2] : NULL,
                                       options, option_error))
                return backend_option_result(false, option_error);
            tensor_bound_op_ptr bound = tensor_op_bind(backend_name, &error);
            if (!bound)
                return raise_tensor_error(error);
            if (!tensor_backend_validate_device(backend_name,
                                                options.device_id, &error))
                return raise_tensor_error(error);
            const std::string device = tensor_device_name(options.device_id);
            if (!tensor_op_backend_set(op_name, options.dtype, device,
                                       std::move(bound), &error))
                return raise_tensor_error(error);
            return newstrval(backend_name);
        }
        case B_tensor_clear_backend: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            const char *op_name =
                tensor_string_arg(functype, args[0], "op name");
            if (!op_name)
                return NULL;
            backend_options options;
            tensor_error option_error;
            if (!parse_backend_options(functype,
                                       args.size() == 2 ? args[1] : NULL,
                                       options, option_error))
                return backend_option_result(false, option_error);
            return newboolval(tensor_op_backend_clear(
                op_name, options.dtype, options.device));
        }
        case B_tensor_backend: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            const char *op_name =
                tensor_string_arg(functype, args[0], "op name");
            if (!op_name)
                return NULL;
            backend_options options;
            tensor_error option_error;
            if (!parse_backend_options(functype,
                                       args.size() == 2 ? args[1] : NULL,
                                       options, option_error))
                return backend_option_result(false, option_error);
            tensor_bound_op_ptr bound = tensor_op_backend_get(
                op_name, options.dtype, options.device);
            if (!bound)
                return newnull();
            return newstrval(bound->desc.name.c_str());
        }
        case B_tensor_backends: {
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            struct list_value_t *list = newlistval();
            for (const tensor_backend_override_info &entry :
                 tensor_op_backend_entries()) {
                struct dict_value_t *item = newdictval();
                dict_append_item(item, newstrval("op"),
                                 newstrval(entry.op.c_str()));
                dict_append_item(item, newstrval("device"),
                                 newstrval(entry.device.c_str()));
                dict_append_item(item, newstrval("dtype"),
                                 backend_dtype_value(entry.dtype));
                dict_append_item(item, newstrval("backend"),
                                 newstrval(entry.backend.c_str()));
                list->payload->items.push_back((struct value_t *)item);
            }
            return (struct value_t *)list;
        }
        case B_tensor_backend_providers: {
            if (!check_arity(functype, args.size(), 0))
                return NULL;
            struct list_value_t *list = newlistval();
            for (const tensor_backend_info &info :
                 tensor_backend_providers()) {
                struct dict_value_t *item = newdictval();
                dict_append_item(item, newstrval("name"),
                                 newstrval(info.name.c_str()));
                dict_append_item(item, newstrval("kind"),
                                 newstrval(info.kind.c_str()));
                dict_append_item(item, newstrval("registered"),
                                 newboolval(info.registered));
                dict_append_item(item, newstrval("available"),
                                 newboolval(info.available));
                dict_append_item(
                    item, newstrval("reason"),
                    info.reason.empty() ? newnull()
                                        : newstrval(info.reason.c_str()));
                struct list_value_t *devices = newlistval();
                for (const std::string &device : info.devices)
                    devices->payload->items.push_back(
                        newstrval(device.c_str()));
                dict_append_item(item, newstrval("devices"),
                                 (struct value_t *)devices);
                struct list_value_t *ops = newlistval();
                for (const std::string &op : info.ops)
                    ops->payload->items.push_back(newstrval(op.c_str()));
                dict_append_item(item, newstrval("ops"),
                                 (struct value_t *)ops);
                list->payload->items.push_back((struct value_t *)item);
            }
            return (struct value_t *)list;
        }
        case B_tensor_resolve_backend: {
            if (!check_arity_range(functype, args.size(), 1, 2))
                return NULL;
            const char *op_name =
                tensor_string_arg(functype, args[0], "op name");
            if (!op_name)
                return NULL;
            if (!*op_name) {
                error.set("tensor.op_invalid",
                          "backend op name must not be empty");
                return raise_tensor_error(error);
            }
            backend_options options;
            tensor_error option_error;
            if (!parse_backend_options(functype,
                                       args.size() == 2 ? args[1] : NULL,
                                       options, option_error))
                return backend_option_result(false, option_error);
            if (!tensor_device_is_cpu(options.device_id))
                return newnull();
            tensor_bound_op_ptr bound = tensor_op_backend_get(
                op_name, options.dtype, options.device);
            if (bound)
                return newstrval(bound->desc.name.c_str());
            if (options.device_id.index < 0)
                return newnull();
            if (!tensor_native_backend_supports(op_name))
                return newnull();
            const std::string impl = "native." + std::string(op_name);
            return newstrval(impl.c_str());
        }
        default:
            yyerror("unknown built-in function %d", functype);
            return NULL;
    }
}
