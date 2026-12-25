#include "thread_channel_internal.h"
#include "capability_handle.h"
#include "filetype.h"
#include "process_spawn.h"
#include "thread_mutex.h"

#include "cycle.h"
#include "dict.h"
#include "refvalue.h"
#include "structtype.h"
#include "symbol.h"
#include "valuetype.h"

#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace thread_internal {

extern const struct native_type kMessageType;
extern const struct native_type kEndpointType;

std::shared_ptr<message_state> make_message_state() {
    /* Registration happens in new_message_value, once payload and handles
     * are populated: the cycle collector walks registered states from other
     * threads, so publishing a half-built state would be a data race. */
    return std::make_shared<message_state>();
}

bool is_handle_value(struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    std::intptr_t pipe_handle = 0;
    return userdata->meta == &kEndpointType ||
           is_endpoint_handle_value(value) ||
           is_mutex_handle_value(value) ||
           is_file_value(value) ||
           capability_is_value(value) ||
           process_pipe_native_handle(value, pipe_handle);
}

/* Messages store weak capability ids, not strong endpoint owners. */
struct value_t *copy_handle_value(struct value_t *value) {
    uint64_t id = 0;
    if (endpoint_handle_id(value, id))
        return new_endpoint_handle_value(id);
    if (mutex_handle_id(value, id))
        return new_mutex_handle_value(id);
    if (is_file_value(value) || capability_is_value(value))
        return dupval(value);
    return dupval(value);
}

struct value_t *copy_data_value(struct value_t *value,
                                std::unordered_set<const void *> &visiting,
                                std::string &error);

bool validate_data_value(struct value_t *value,
                         std::unordered_set<const void *> &visiting,
                         std::string &error);

struct value_t *copy_data_value(struct value_t *value,
                                std::unordered_set<const void *> &visiting,
                                std::string &error) {
    if (!value) {
        error = "Message payload is null";
        return nullptr;
    }
    if (!validate_data_value(value, visiting, error))
        return nullptr;
    // Containers use copy-on-write payloads, so a validated data value can be
    // shared across threads instead of deep-copied. Mutations detach the
    // payload on the writing side (see ensure_unique_* helpers).
    return dupval(value);
}

bool validate_heap_comparator(struct value_t *value, std::string &error) {
    if (!value || value->type != T_func) {
        error = "heap comparator must be a function";
        return false;
    }
    const struct func_value_t *function =
        (const struct func_value_t *)value;
    if (!function->def || !function->def->code) {
        error = "heap comparator has no function code";
        return false;
    }
    if (!function->def->upvalues.empty()) {
        error = "heap comparator captures a closure";
        return false;
    }
    return true;
}

bool validate_data_value(struct value_t *value,
                         std::unordered_set<const void *> &visiting,
                         std::string &error) {
    if (!value) {
        error = "Message payload is null";
        return false;
    }
    switch (value->type) {
        case T_null:
        case T_bool:
        case T_int:
        case T_float:
        case T_char:
        case T_byte:
        case T_string:
        case T_bytes:
        case T_tensor:
        case T_error:
            return true;
        case T_result: {
            struct result_value_t *result = (struct result_value_t *)value;
            return validate_data_value(
                result->ok ? result->value : result->error, visiting, error);
        }
        case T_list: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct list_value_t *list = (struct list_value_t *)value;
            for (struct value_t *item : list->payload->items) {
                if (!validate_data_value(item, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_dict: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct dict_value_t *dict = (struct dict_value_t *)value;
            for (const auto &entry : dict->payload->items) {
                if (!validate_data_value(entry.first, visiting, error) ||
                    !validate_data_value(entry.second, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_deque: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct deque_value_t *deque = (struct deque_value_t *)value;
            std::vector<struct value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            for (struct value_t *item : items) {
                if (!validate_data_value(item, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_set: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct set_value_t *set = (struct set_value_t *)value;
            std::vector<struct value_t *> keys;
            set_values_in_order(set->payload.get(), keys);
            for (struct value_t *key : keys) {
                if (!validate_data_value(key, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_struct: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct struct_value_t *structure =
                (struct struct_value_t *)value;
            for (struct value_t *field : structure->payload->fields) {
                if (!validate_data_value(field, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_enum: {
            const void *payload = value_payload(value);
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct enum_value_t *enumeration = (struct enum_value_t *)value;
            for (struct value_t *field : enumeration->payload->fields) {
                if (!validate_data_value(field, visiting, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload)
                visiting.erase(payload);
            return true;
        }
        case T_heap: {
            const struct heap_value_t *heap =
                (const struct heap_value_t *)value;
            if (!heap->payload) {
                error = "invalid heap value";
                return false;
            }
            if (!validate_heap_comparator(heap->payload->less, error))
                return false;
            std::vector<struct value_t *> items;
            heap_items_level_order(heap->payload.get(), items);
            for (struct value_t *item : items) {
                if (!validate_data_value(item, visiting, error))
                    return false;
            }
            return true;
        }
        case T_func:
            error = "Message payload does not support standalone function "
                    "values";
            return false;
        case T_userdata:
            if (is_ref_like_value(value)) {
                error = std::string(
                            "Message payload cannot contain a ref or weak "
                            "handle; ") +
                        ref_transfer_guidance();
                return false;
            }
            error = std::string("Message payload does not support ") +
                    typename_of(value);
            return false;
        default:
            error = std::string("Message payload does not support ") +
                    typename_of(value);
            return false;
    }
}

struct value_t *copy_handles_value(struct value_t *handles) {
    struct value_t *copy = (struct value_t *)newdictval();
    if (!handles || handles->type != T_dict)
        return copy;
    struct dict_value_t *source = (struct dict_value_t *)handles;
    for (const auto &entry : source->payload->items) {
        dict_append_item((struct dict_value_t *)copy, dupval(entry.first),
                         copy_handle_value(entry.second));
    }
    return copy;
}

bool get_message_state(struct value_t *value,
                       std::shared_ptr<message_state> &state) {
    if (!value || value->type != T_userdata)
        return false;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta != &kMessageType || !userdata->data)
        return false;
    state = std::static_pointer_cast<message_state>(userdata->data);
    return true;
}

struct value_t *new_message_value(std::shared_ptr<message_state> state) {
    if (state)
        register_message_state(state);
    return newuserdataval(&kMessageType, std::move(state));
}

std::string message_describe(const void *) {
    return "<thread_message>";
}

struct value_t *message_get_field(void *data, const char *name) {
    message_state *state = static_cast<message_state *>(data);
    if (!state || !name) {
        yyerror("thread.Message has no such field");
        return nullptr;
    }
    if (std::strcmp(name, "payload") == 0)
        return dupval(state->payload);
    if (std::strcmp(name, "handles") == 0)
        return copy_handles_value(state->handles);
    yyerror("thread.Message has no field %s", name);
    return nullptr;
}

void message_for_each_child(
    const void *data,
    const std::function<void(const struct value_t *child)> &visit) {
    const message_state *state = static_cast<const message_state *>(data);
    if (!state)
        return;
    if (state->payload)
        visit(state->payload);
    if (state->handles)
        visit(state->handles);
}

const struct native_type kMessageType = {
    "thread_message",
    message_describe,
    nullptr,
    message_get_field,
    nullptr,
    message_for_each_child,
};

struct value_t *make_message_owned(struct value_t *payload,
                                   struct value_t *handles) {
    std::shared_ptr<message_state> state = make_message_state();
    state->payload = payload;
    state->handles = handles ? handles : (struct value_t *)newdictval();
    if (state->handles->type == T_dict) {
        for (auto &entry :
             ((struct dict_value_t *)state->handles)->payload->items) {
            struct value_t *weak = copy_handle_value(entry.second);
            freeval(entry.second);
            entry.second = weak;
        }
    }
    return new_message_value(std::move(state));
}

void dict_set_owned(struct value_t *dict, const char *key,
                    struct value_t *value) {
    if (!dict || dict->type != T_dict)
        return;
    struct dict_value_t *object = (struct dict_value_t *)dict;
    for (auto &entry : object->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((struct string_value_t *)entry.first)->value,
                        key) == 0) {
            freeval(entry.second);
            entry.second = value;
            return;
        }
    }
    dict_append_item(object, newstrval(key), value);
}

struct value_t *dict_get_handle(struct value_t *dict, const char *key) {
    if (!dict || dict->type != T_dict)
        return nullptr;
    struct dict_value_t *object = (struct dict_value_t *)dict;
    for (const auto &entry : object->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((struct string_value_t *)entry.first)->value,
                        key) == 0)
            return entry.second;
    }
    return nullptr;
}

/* ------------------------------------------------------------------ */
/* Messages and channels                                               */
/* ------------------------------------------------------------------ */

struct value_t *thread_message_from(const std::vector<struct value_t *> &args) {
    if (args.empty() || args.size() > 2) {
        yyerror("std.thread.Message.from expects payload and optional handles");
        return nullptr;
    }
    std::unordered_set<const void *> visiting;
    std::string error;
    if (!validate_data_value(args[0], visiting, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    struct value_t *payload = dupval(args[0]);

    struct value_t *handles = (struct value_t *)newdictval();
    if (args.size() == 2) {
        if (args[1]->type != T_dict) {
            freeval(payload);
            freeval(handles);
            yyerror("std.thread.Message.from handles must be a dict");
            return nullptr;
        }
        struct dict_value_t *source = (struct dict_value_t *)args[1];
        for (const auto &entry : source->payload->items) {
            if (entry.first->type != T_string ||
                !is_handle_value(entry.second)) {
                freeval(payload);
                freeval(handles);
                yyerror("Message handles must map strings to capability handles");
                return nullptr;
            }
            dict_append_item((struct dict_value_t *)handles,
                             dupval(entry.first), dupval(entry.second));
        }
    }

    return make_message_owned(payload, handles);
}

} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

const struct native_type *thread_message_native_type() {
    return &kMessageType;
}

