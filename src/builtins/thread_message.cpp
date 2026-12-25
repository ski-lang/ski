#include "thread_channel_internal.h"
#include "capability_handle.h"
#include "filetype.h"
#include "process_spawn.h"
#include "thread_locked.h"

#include "cycle.h"
#include "dict.h"
#include "refvalue.h"
#include "structtype.h"
#include "symbol.h"
#include "valuetype.h"
#include "vm.h"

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
    for (const ski::intrusive_ptr<upvalue_cell> &cell :
         function->def->upvalues) {
        if (cell) {
            error = "heap comparator captures a closure";
            return false;
        }
    }
    return true;
}

bool validate_data_value_impl(struct value_t *value,
                              std::unordered_set<const void *> &visiting,
                              std::unordered_set<const void *> &validated,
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
            return validate_data_value_impl(
                result->ok ? result->value : result->error, visiting,
                validated, error);
        }
        case T_list: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct list_value_t *list = (struct list_value_t *)value;
            for (struct value_t *item : list->payload->items) {
                if (!validate_data_value_impl(item, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_dict: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct dict_value_t *dict = (struct dict_value_t *)value;
            for (const auto &entry : dict->payload->items) {
                if (!validate_data_value_impl(entry.first, visiting,
                                              validated, error) ||
                    !validate_data_value_impl(entry.second, visiting,
                                              validated, error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_deque: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct deque_value_t *deque = (struct deque_value_t *)value;
            std::vector<struct value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            for (struct value_t *item : items) {
                if (!validate_data_value_impl(item, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_set: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct set_value_t *set = (struct set_value_t *)value;
            std::vector<struct value_t *> keys;
            set_values_in_order(set->payload.get(), keys);
            for (struct value_t *key : keys) {
                if (!validate_data_value_impl(key, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_struct: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct struct_value_t *structure =
                (struct struct_value_t *)value;
            for (struct value_t *field : structure->payload->fields) {
                if (!validate_data_value_impl(field, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_enum: {
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            struct enum_value_t *enumeration = (struct enum_value_t *)value;
            for (struct value_t *field : enumeration->payload->fields) {
                if (!validate_data_value_impl(field, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
            }
            return true;
        }
        case T_heap: {
            const struct heap_value_t *heap =
                (const struct heap_value_t *)value;
            if (!heap->payload) {
                error = "invalid heap value";
                return false;
            }
            const void *payload = value_payload(value);
            if (payload && validated.count(payload))
                return true;
            if (payload && !visiting.insert(payload).second) {
                error = "Message payload contains a cycle";
                return false;
            }
            if (!validate_heap_comparator(heap->payload->less, error)) {
                if (payload)
                    visiting.erase(payload);
                return false;
            }
            std::vector<struct value_t *> items;
            heap_items_level_order(heap->payload.get(), items);
            for (struct value_t *item : items) {
                if (!validate_data_value_impl(item, visiting, validated,
                                              error)) {
                    if (payload)
                        visiting.erase(payload);
                    return false;
                }
            }
            if (payload) {
                visiting.erase(payload);
                validated.insert(payload);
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

bool validate_data_value(struct value_t *value,
                         std::unordered_set<const void *> &visiting,
                         std::string &error) {
    std::unordered_set<const void *> validated;
    return validate_data_value_impl(value, visiting, validated, error);
}

bool encode_message_payload_snapshot(const struct value_t *payload,
                                     message_payload_snapshot &snapshot,
                                     std::string &error) {
    snapshot.reset();
    if (!payload) {
        error = "Message payload is null";
        return false;
    }
    std::unordered_set<const void *> visiting;
    if (!validate_data_value(const_cast<struct value_t *>(payload), visiting,
                             error))
        return false;
    std::string bytes;
    if (!ski_vm_serialize_message_payload(payload, bytes, error))
        return false;
    snapshot = std::make_shared<const std::string>(std::move(bytes));
    return true;
}

bool decode_message_payload_snapshot(const std::string &bytes,
                                     struct value_t *&payload,
                                     std::string &error) {
    payload = nullptr;
    if (!ski_vm_deserialize_message_payload(bytes, payload, error))
        return false;
    std::unordered_set<const void *> visiting;
    if (!validate_data_value(payload, visiting, error)) {
        freeval(payload);
        payload = nullptr;
        return false;
    }
    return true;
}

bool decode_message_payload(const std::shared_ptr<message_state> &state,
                            struct value_t *&payload,
                            std::string &error) {
    payload = nullptr;
    if (!state || !state->payload_snapshot) {
        error = "invalid Message payload snapshot";
        return false;
    }
    return decode_message_payload_snapshot(*state->payload_snapshot, payload,
                                           error);
}

bool message_handle_descriptor_from_value(
    struct value_t *value, message_handle_descriptor &out) {
    out = message_handle_descriptor();
    uint64_t id = 0;
    if (endpoint_handle_id(value, id)) {
        out.kind = message_handle_kind::endpoint;
        out.id = id;
        return true;
    }
    std::shared_ptr<void> state;
    if (shared_state_from_value(value, state)) {
        out.kind = message_handle_kind::shared;
        out.state = std::move(state);
        return true;
    }
    if (locked_state_from_value(value, state)) {
        out.kind = message_handle_kind::locked;
        out.state = std::move(state);
        return true;
    }
    std::intptr_t pipe_handle = 0;
    if (is_file_value(value) || capability_is_value(value) ||
        process_pipe_native_handle(value, pipe_handle)) {
        struct userdata_value_t *userdata =
            (struct userdata_value_t *)value;
        if (!userdata->meta || !userdata->data)
            return false;
        out.kind = message_handle_kind::userdata;
        out.meta = userdata->meta;
        out.state = userdata->data;
        out.readonly = userdata->readonly;
        return true;
    }
    return false;
}

struct value_t *materialize_message_handle(
    const message_handle_descriptor &handle) {
    switch (handle.kind) {
        case message_handle_kind::endpoint:
            return new_endpoint_handle_value(handle.id);
        case message_handle_kind::shared:
            return new_shared_handle_value(handle.state);
        case message_handle_kind::locked:
            return new_locked_handle_value(handle.state);
        case message_handle_kind::userdata: {
            if (!handle.meta)
                return nullptr;
            struct value_t *value =
                newuserdataval(handle.meta, handle.state);
            if (value)
                ((struct userdata_value_t *)value)->readonly =
                    handle.readonly;
            return value;
        }
    }
    return nullptr;
}

bool encode_message_handles(struct value_t *handles, message_handles &out,
                            std::string &error) {
    out.reset();
    auto map = std::make_shared<message_handle_map>();
    if (handles) {
        if (handles->type != T_dict) {
            error = "Message handles must be a dict";
            return false;
        }
        struct dict_value_t *source = (struct dict_value_t *)handles;
        for (const auto &entry : source->payload->items) {
            if (!entry.first || entry.first->type != T_string) {
                error = "Message handles must map strings to capability "
                        "handles";
                return false;
            }
            message_handle_descriptor descriptor;
            if (!message_handle_descriptor_from_value(entry.second,
                                                      descriptor)) {
                error = "Message handles must map strings to capability "
                        "handles";
                return false;
            }
            const struct string_value_t *key =
                (const struct string_value_t *)entry.first;
            (*map)[std::string(key->value ? key->value : "")] = descriptor;
        }
    }
    out = std::move(map);
    return true;
}

message_handles with_message_handle(const message_handles &source,
                                    const char *name,
                                    const message_handle_descriptor &handle) {
    auto map = std::make_shared<message_handle_map>();
    if (source) {
        for (const auto &entry : *source)
            (*map)[entry.first] = entry.second;
    }
    if (name)
        (*map)[std::string(name)] = handle;
    return map;
}

bool get_message_handle(const std::shared_ptr<message_state> &state,
                        const char *name, message_handle_descriptor &out) {
    if (!state || !state->handles || !name)
        return false;
    auto it = state->handles->find(std::string(name));
    if (it == state->handles->end())
        return false;
    out = it->second;
    return true;
}

struct value_t *materialize_message_handles(
    const message_handles &handles) {
    struct value_t *copy = (struct value_t *)newdictval();
    if (!handles)
        return copy;
    for (const auto &entry : *handles) {
        struct value_t *value = materialize_message_handle(entry.second);
        if (!value)
            value = newnull();
        dict_append_item((struct dict_value_t *)copy,
                         newstrval(entry.first.c_str()), value);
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

struct value_t *new_message_from_snapshot(message_payload_snapshot snapshot,
                                          message_handles handles) {
    if (!snapshot)
        return nullptr;
    std::shared_ptr<message_state> state = make_message_state();
    state->payload_snapshot = std::move(snapshot);
    state->handles = std::move(handles);
    return new_message_value(std::move(state));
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
    if (std::strcmp(name, "payload") == 0) {
        struct value_t *payload = nullptr;
        std::string decode_error;
        if (!state->payload_snapshot ||
            !decode_message_payload_snapshot(*state->payload_snapshot,
                                             payload, decode_error)) {
            yyerror("thread.Message.payload: %s",
                    decode_error.empty() ? "invalid payload snapshot"
                                         : decode_error.c_str());
            return nullptr;
        }
        return payload;
    }
    if (std::strcmp(name, "handles") == 0)
        return materialize_message_handles(state->handles);
    yyerror("thread.Message has no field %s", name);
    return nullptr;
}

void message_for_each_child(
    const void *, const std::function<void(const struct value_t *child)> &) {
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
    message_payload_snapshot snapshot;
    message_handles descriptors;
    std::string error;
    if (!encode_message_payload_snapshot(payload, snapshot, error) ||
        !encode_message_handles(handles, descriptors, error)) {
        freeval(payload);
        freeval(handles);
        yyerror("%s", error.c_str());
        return nullptr;
    }
    freeval(payload);
    freeval(handles);
    return new_message_from_snapshot(std::move(snapshot),
                                     std::move(descriptors));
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
    message_payload_snapshot snapshot;
    std::string error;
    if (!encode_message_payload_snapshot(args[0], snapshot, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }

    message_handles handles;
    if (args.size() == 2) {
        if (args[1]->type != T_dict) {
            yyerror("std.thread.Message.from handles must be a dict");
            return nullptr;
        }
        if (!encode_message_handles(args[1], handles, error)) {
            yyerror("%s", error.c_str());
            return nullptr;
        }
    } else {
        handles = std::make_shared<message_handle_map>();
    }
    return new_message_from_snapshot(std::move(snapshot), std::move(handles));
}

} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

const struct native_type *thread_message_native_type() {
    return &kMessageType;
}

