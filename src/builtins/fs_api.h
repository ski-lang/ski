#ifndef SKI_FS_API_H
#define SKI_FS_API_H

#include "builtins_internal.h"
#include "dict.h"
#include "eval.h"
#include "fiber.h"
#include "task.h"
#include "valuetype.h"

#include <cctype>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <system_error>
#include <vector>
#include "control_runtime.h"

/* Shared helpers for the normalized std.fs builtins: options dicts,
 * structured errors, and filesystem task spawning. */
namespace ski_fs {

inline void raise_error(const char *kind, const std::string &message) {
    if (runtime_interrupted())
        return;
    eval_raise(newerrorval(kind, message));
}

inline value_t *dict_get(value_t *dict, const char *key) {
    if (!dict || dict->type != T_dict)
        return NULL;
    dict_value_t *object = (dict_value_t *)dict;
    for (std::size_t i = 0; i < object->payload->items.size(); ++i) {
        value_t *item_key = object->payload->items[i].first;
        if (item_key && item_key->type == T_string &&
            std::strcmp(((string_value_t *)item_key)->value, key) == 0)
            return object->payload->items[i].second;
    }
    return NULL;
}

inline bool check_arg_count(const std::vector<value_t *> &args,
                            std::size_t minimum, std::size_t maximum) {
    if (args.size() >= minimum && args.size() <= maximum)
        return true;
    raise_error("fs.invalid_option", "wrong number of arguments");
    return false;
}

inline bool get_options_arg(const std::vector<value_t *> &args,
                            std::size_t index, value_t *&options,
                            const char *who) {
    (void)who;
    options = NULL;
    if (args.size() <= index)
        return true;
    if (!args[index] || args[index]->type != T_dict) {
        raise_error("fs.invalid_option", "optional arguments must be a dict");
        return false;
    }
    options = args[index];
    return true;
}

/* Reject keys that are not part of the public contract of the API. */
inline bool validate_options(value_t *options, const char *who,
                             const std::vector<const char *> &allowed) {
    (void)who;
    if (!options)
        return true;
    dict_value_t *object = (dict_value_t *)options;
    for (const auto &item : object->payload->items) {
        value_t *key = item.first;
        if (!key || key->type != T_string) {
            raise_error("fs.invalid_option", "option keys must be strings");
            return false;
        }
        const char *name = ((string_value_t *)key)->value;
        bool known = false;
        for (const char *candidate : allowed) {
            if (std::strcmp(name, candidate) == 0) {
                known = true;
                break;
            }
        }
        if (!known) {
            raise_error("fs.invalid_option",
                        std::string("unknown option ") + name);
            return false;
        }
    }
    return true;
}

inline bool option_bool(value_t *options, const char *key, bool fallback,
                        bool &out, const char *who) {
    (void)who;
    out = fallback;
    if (!options)
        return true;
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_bool) {
        raise_error("fs.invalid_option",
                    std::string("option ") + key + " must be a bool");
        return false;
    }
    out = ((bool_value_t *)value)->value;
    return true;
}

inline bool option_int(value_t *options, const char *key, long long fallback,
                       long long &out, const char *who) {
    (void)who;
    out = fallback;
    if (!options)
        return true;
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_int) {
        raise_error("fs.invalid_option",
                    std::string("option ") + key + " must be an int");
        return false;
    }
    out = ((int_value_t *)value)->value;
    return true;
}

inline bool option_string(value_t *options, const char *key,
                          const std::string &fallback, std::string &out,
                          const char *who) {
    (void)who;
    out = fallback;
    if (!options)
        return true;
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_string) {
        raise_error("fs.invalid_option",
                    std::string("option ") + key + " must be a string");
        return false;
    }
    out = ((string_value_t *)value)->value;
    return true;
}

inline bool timeout_option(value_t *options, long long &timeout_ms,
                           const char *who) {
    if (!option_int(options, "timeout_ms", 0, timeout_ms, who))
        return false;
    if (timeout_ms < 0) {
        raise_error("fs.invalid_option",
                    "option timeout_ms must be non-negative");
        return false;
    }
    return true;
}

inline bool require_string(value_t *value, const char *what, std::string &out) {
    if (value && value->type == T_string) {
        out = ((string_value_t *)value)->value;
        return true;
    }
    raise_error("fs.invalid_option", std::string(what) + " must be a string");
    return false;
}

inline bool require_bytes(value_t *value, std::string &out) {
    if (value && value->type == T_bytes) {
        out = ((bytes_value_t *)value)->value;
        return true;
    }
    raise_error("fs.invalid_option", "data must be bytes");
    return false;
}

inline const char *error_kind(const std::error_code &error) {
    if (error == std::errc::no_such_file_or_directory)
        return "fs.not_found";
    if (error == std::errc::file_exists)
        return "fs.already_exists";
    if (error == std::errc::not_a_directory)
        return "fs.not_dir";
    if (error == std::errc::is_a_directory ||
        error == std::errc::directory_not_empty)
        return "fs.is_dir";
    if (error == std::errc::permission_denied ||
        error == std::errc::operation_not_permitted)
        return "fs.permission";
    if (error == std::errc::invalid_argument ||
        error == std::errc::filename_too_long)
        return "fs.invalid_path";
    return "fs.invalid_path";
}

inline std::string lowercase(std::string text) {
    for (char &c : text)
        c = (char)std::tolower((unsigned char)c);
    return text;
}

inline const char *error_kind(const std::string &message) {
    const std::string text = lowercase(message);
    if (text.find("no such file") != std::string::npos ||
        text.find("not found") != std::string::npos)
        return "fs.not_found";
    if (text.find("permission denied") != std::string::npos ||
        text.find("access denied") != std::string::npos ||
        text.find("operation not permitted") != std::string::npos)
        return "fs.permission";
    if (text.find("file exists") != std::string::npos ||
        text.find("already exists") != std::string::npos)
        return "fs.already_exists";
    if (text.find("not a directory") != std::string::npos ||
        text.find("not directory") != std::string::npos)
        return "fs.not_dir";
    if (text.find("is a directory") != std::string::npos ||
        text.find("directory not empty") != std::string::npos)
        return "fs.is_dir";
    return "fs.invalid_path";
}

inline void report_error(const std::error_code &error,
                         const std::string &fallback) {
    if (runtime_interrupted())
        return;
    raise_error(error_kind(error), error ? error.message() : fallback);
}

inline void report_message_error(const std::string &message,
                                 const std::string &fallback) {
    if (runtime_interrupted())
        return;
    raise_error(error_kind(message), message.empty() ? fallback : message);
}

inline bool read_file_data(const std::string &resolved_path,
                           std::string &data) {
    std::string error;
    if (platform_read_file(resolved_path, data, error))
        return true;
    data.clear();
    report_message_error(error, "cannot read file");
    return false;
}

inline bool write_file_data(const std::string &resolved_path,
                            const std::string &data, bool append) {
    std::string error;
    if (platform_write_file(resolved_path, data, append, error))
        return true;
    report_message_error(error, "cannot write file");
    return false;
}

/* All argument checking happens before this point; the fiber body only
 * performs the (possibly blocking) filesystem work. */
inline value_t *spawn_task(std::function<value_t *()> body) {
    task_ptr task = fiber_start_async(std::move(body));
    if (!task)
        return NULL;
    return new_task_value(std::move(task));
}

}  // namespace ski_fs

#endif
