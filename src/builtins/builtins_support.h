#ifndef SKI_BUILTINS_SUPPORT_H
#define SKI_BUILTINS_SUPPORT_H

#include "builtins_io.h"
#include "net.h"
#include "net_internal.h"
#include "runtime_context.h"
#include "structtype.h"
#include "symbol.h"
#include "valuetype.h"
#ifdef SKI_ENABLE_TLS
#include "tls.h"
#endif

#include <cstring>
#include <string>
#include <vector>

namespace ski {
namespace builtins_internal {

/* Read a string-keyed dict entry without copying.  Returns null when the
 * value is missing or is not a dict. */
inline value_t *dict_get(value_t *dict, const char *key) {
    if (!dict || dict->type != T_dict || !key)
        return nullptr;
    dict_value_t *object = (dict_value_t *)dict;
    for (std::size_t i = 0; i < object->payload->items.size(); ++i) {
        value_t *item_key = object->payload->items[i].first;
        if (item_key && item_key->type == T_string &&
            std::strcmp(((string_value_t *)item_key)->value, key) == 0)
            return object->payload->items[i].second;
    }
    return nullptr;
}

/* Set a string-keyed dict entry, taking ownership of `value`. */
inline void dict_set(value_t *dict, const std::string &key, value_t *value) {
    if (!dict || dict->type != T_dict) {
        freeval(value);
        return;
    }
    dict_value_t *object = (dict_value_t *)dict;
    for (std::size_t i = 0; i < object->payload->items.size(); ++i) {
        value_t *item_key = object->payload->items[i].first;
        if (item_key && item_key->type == T_string &&
            key == ((string_value_t *)item_key)->value) {
            freeval(object->payload->items[i].second);
            object->payload->items[i].second = value;
            return;
        }
    }
    object->payload->items.push_back(
        std::make_pair(newstrval(key.c_str()), value));
}

/* Builtin call wrappers that release the argument vector after the call. */
inline value_t *call_net(int functype, std::vector<value_t *> args) {
    value_t *result = call_net_builtin(functype, args);
    free_args(args);
    return result;
}

inline value_t *call_io(int functype, std::vector<value_t *> args) {
    value_t *result = call_io_builtin(functype, args);
    free_args(args);
    return result;
}

#ifdef SKI_ENABLE_TLS
inline value_t *call_tls(int functype, std::vector<value_t *> args) {
    value_t *result = call_tls_builtin(functype, args);
    free_args(args);
    return result;
}
#endif

/* Parse an optional positive integer option from an HTTP options dict. */
inline bool positive_size_option(value_t *options, const char *key,
                                 std::size_t &out) {
    value_t *value = dict_get(options, key);
    if (!value)
        return true;
    if (value->type != T_int || ((int_value_t *)value)->value <= 0) {
        yyerror("std.http: %s must be a positive integer", key);
        return false;
    }
    out = (std::size_t)((int_value_t *)value)->value;
    return true;
}

/* User-facing conversion for print / str: honor std.traits.Printable when a
 * struct or enum provides display(self) -> string, otherwise keep the
 * structural value form.  Diagnostics and logs must not use this, so error
 * paths never execute user code. */
inline int &display_depth() {
    static SKI_THREAD_LOCAL int depth = 0;
    return depth;
}

inline std::string display_value(struct value_t *value) {
    if (!value ||
        (value->type != T_struct && value->type != T_enum))
        return value_to_string(value);
    const type_def *definition =
        value->type == T_struct
            ? static_cast<const type_def *>(
                  ((struct struct_value_t *)value)->def)
            : static_cast<const type_def *>(
                  ((struct enum_value_t *)value)->def);
    if (!definition)
        return value_to_string(value);
    protocol_def *protocol =
        structtype_find_protocol_by_name(NULL, "Printable");
    if (!protocol || !structtype_has_protocol(definition, protocol))
        return value_to_string(value);
    ski::intrusive_ptr<function_def> method =
        structtype_method(definition, "display");
    if (!method)
        return value_to_string(value);
    /* A display method that formats itself again falls back to the
     * structural form instead of recursing forever. */
    if (display_depth() > 8)
        return value_to_string(value);
    std::string out;
    ++display_depth();
    struct value_t *callee = newmethodval(dupval(value), method);
    struct value_t *result =
        callee ? ski_call_function(callee, {}) : NULL;
    freeval(callee);
    --display_depth();
    if (result && result->type == T_string)
        out = ((struct string_value_t *)result)->value;
    else
        out = value_to_string(value);
    freeval(result);
    return out;
}

} // namespace builtins_internal
} // namespace ski

#endif
