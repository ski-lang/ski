#include "refvalue.h"

#include "dict.h"
#include "runtime_context.h"
#include "structtype.h"
#include "symbol.h"
#include "tensor.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_set>
#include <utility>
#include <vector>

ref_object::~ref_object() {
    freeval(value);
    value = nullptr;
}

namespace {

struct ref_registry {
    uint64_t next_id = 1;
    std::vector<std::weak_ptr<ref_object>> objects;
    std::size_t allocations_since_collect = 0;
};

SKI_THREAD_LOCAL ref_registry tls_refs;

struct ref_handle {
    std::shared_ptr<ref_object> object;
};

struct weak_handle {
    uint64_t id = 0;
    uint64_t generation = 0;
    struct_def *def = nullptr;
    /* Kept after the target dies so its instantiation stays known. */
    const struct type_instance *instance = nullptr;
    std::weak_ptr<ref_object> object;
};

const struct type_instance *value_type_instance(const struct value_t *value) {
    if (!value)
        return nullptr;
    if (value->type == T_struct)
        return ((const struct struct_value_t *)value)->instance;
    if (value->type == T_enum)
        return ((const struct enum_value_t *)value)->instance;
    return nullptr;
}

value_t *ref_value_from_object(const std::shared_ptr<ref_object> &object) {
    if (!object)
        return nullptr;
    auto handle = std::make_shared<ref_handle>();
    handle->object = object;
    return newuserdataval(ref_native_type(), std::move(handle));
}

value_t *new_value_ref(value_t *owned) {
    auto object = std::make_shared<ref_object>();
    object->id = tls_refs.next_id++;
    object->generation = 1;
    object->instance = value_type_instance(owned);
    object->value = owned;
    tls_refs.objects.push_back(object);
    gc_note_ref_allocation();
    return ref_value_from_object(object);
}

bool field_is_weak(struct_def *def, int index) {
    return def && index >= 0 && index < (int)def->fields.size() &&
           def->fields[(size_t)index].type.kind == TYPE_WEAK;
}

value_t *get_field_from_object(const std::shared_ptr<ref_object> &object,
                               const char *name) {
    if (object && object->value) {
        yyerror("ref target has no fields; use index access or std.ref.get");
        return nullptr;
    }
    if (!object || !object->def || !object->payload || !name) {
        yyerror("invalid ref value");
        return nullptr;
    }
    const char *field_name = name;
    if (!private_member_access_allowed(field_name,
                                       object->def->package.c_str())) {
        yyerror("private member %s", field_name);
        return nullptr;
    }
    int field = structtype_field_index(object->def, field_name);
    if (field >= 0 && (size_t)field < object->payload->fields.size()) {
        value_t *value = object->payload->fields[(size_t)field];
        if (!value)
            return newnull();
        if (field_is_weak(object->def, field) && is_ref_value(value))
            return new_weak_from_ref(value);
        return dupval(value);
    }
    ski::intrusive_ptr<function_def> method =
        structtype_method(object->def, field_name);
    if (method) {
        value_t *receiver = ref_value_from_object(object);
        return newmethodval(receiver, method);
    }
    yyerror("field %s not found in %s", field_name,
            object->def->name.c_str());
    return nullptr;
}

bool set_field_on_object(const std::shared_ptr<ref_object> &object,
                         const char *name, value_t *value) {
    if (object && object->value) {
        yyerror("ref target has no fields; use index assignment or "
                "std.ref.set");
        freeval(value);
        return false;
    }
    if (!object || !object->def || !object->payload || !name || !value) {
        yyerror("invalid ref value");
        freeval(value);
        return false;
    }
    if (!private_member_access_allowed(name,
                                       object->def->package.c_str())) {
        yyerror("private member %s", name);
        freeval(value);
        return false;
    }
    int field = structtype_field_index(object->def, name);
    if (field < 0 || (size_t)field >= object->def->fields.size()) {
        yyerror("field %s not found in %s", name, object->def->name.c_str());
        freeval(value);
        return false;
    }
    const type_constraint &type = object->def->fields[(size_t)field].type;
    /* The caller owns `value`; store a private copy so the caller can free
     * its temporary after this callback returns. */
    value_t *stored = coerce_to_ref_type(&type, value);
    if (!stored)
        return false;
    if (!type_constraint_matches(&type, stored)) {
        yyerror("field %s of %s expects %s, got %s", name,
                object->def->name.c_str(), type_constraint_name(&type),
                typename_of(stored));
        freeval(stored);
        return false;
    }
    if ((size_t)field >= object->payload->fields.size()) {
        yyerror("invalid ref field assignment");
        freeval(stored);
        return false;
    }
    freeval(object->payload->fields[(size_t)field]);
    object->payload->fields[(size_t)field] = stored;
    return true;
}

std::string describe_ref(const void *data) {
    const ref_handle *handle = static_cast<const ref_handle *>(data);
    if (!handle || !handle->object || !handle->object->def)
        return "ref";
    return "ref " + handle->object->def->name;
}

std::string describe_weak(const void *data) {
    const weak_handle *handle = static_cast<const weak_handle *>(data);
    if (!handle || !handle->def)
        return "weak";
    std::string text = "weak " + handle->def->name;
    if (handle->object.expired() || !handle->object.lock())
        text += " (stale)";
    return text;
}

value_t *ref_get_field(void *data, const char *name) {
    ref_handle *handle = static_cast<ref_handle *>(data);
    return get_field_from_object(handle ? handle->object : nullptr, name);
}

bool ref_set_field(void *data, const char *name, value_t *value) {
    ref_handle *handle = static_cast<ref_handle *>(data);
    return set_field_on_object(handle ? handle->object : nullptr, name,
                               value);
}

value_t *weak_get_field(void *data, const char *name) {
    weak_handle *handle = static_cast<weak_handle *>(data);
    if (!handle)
        return nullptr;
    std::shared_ptr<ref_object> object = handle->object.lock();
    if (!object || object->id != handle->id ||
        object->generation != handle->generation) {
        yyerror("weak reference is no longer valid");
        return nullptr;
    }
    return get_field_from_object(object, name);
}

bool weak_set_field(void *data, const char *name, value_t *value) {
    (void)data;
    (void)name;
    freeval(value);
    yyerror("cannot write through a weak reference; upgrade it first");
    return false;
}

const native_type kRefType = {
    "ref",
    describe_ref,
    nullptr,
    ref_get_field,
    ref_set_field,
    nullptr,
};

const native_type kWeakType = {
    "weak",
    describe_weak,
    nullptr,
    weak_get_field,
    weak_set_field,
    nullptr,
};

struct snapshot_state {
    std::unordered_set<const ref_object *> seen;
};

value_t *snapshot_value_inner(value_t *value, snapshot_state &state);

value_t *snapshot_struct(struct_def *def,
                         const std::shared_ptr<struct_payload> &payload,
                         snapshot_state &state,
                         const struct type_instance *instance = nullptr) {
    if (!def || !payload)
        return nullptr;
    auto copy = make_struct_payload();
    copy->fields.resize(payload->fields.size(), nullptr);
    for (std::size_t i = 0; i < payload->fields.size(); ++i) {
        copy->fields[i] = snapshot_value_inner(payload->fields[i], state);
        if (!copy->fields[i]) {
            for (value_t *field : copy->fields)
                freeval(field);
            return nullptr;
        }
    }
    value_t *result = newstructval(def, std::move(copy));
    if (result && result->type == T_struct)
        ((struct struct_value_t *)result)->instance = instance;
    return result;
}

value_t *snapshot_value_inner(value_t *value, snapshot_state &state) {
    if (!value)
        return nullptr;
    if (is_ref_value(value)) {
        ref_object *raw = ref_target(value);
        if (!raw)
            return newnull();
        if (!state.seen.insert(raw).second) {
            yyerror("cannot snapshot a cyclic ref graph");
            return nullptr;
        }
        value_t *result = raw->value
                              ? snapshot_value_inner(raw->value, state)
                              : (raw->payload
                                     ? snapshot_struct(raw->def, raw->payload,
                                                       state, raw->instance)
                                     : newnull());
        state.seen.erase(raw);
        return result;
    }
    if (is_weak_value(value)) {
        value_t *strong = ref_upgrade(value);
        if (!strong)
            return nullptr;
        value_t *result = snapshot_value_inner(strong, state);
        freeval(strong);
        return result;
    }
    switch (value->type) {
        case T_struct: {
            struct struct_value_t *sv = (struct struct_value_t *)value;
            return snapshot_struct(sv->def, sv->payload, state, sv->instance);
        }
        case T_enum: {
            struct enum_value_t *ev = (struct enum_value_t *)value;
            if (!ev->def || !ev->payload) {
                yyerror("invalid enum value");
                return nullptr;
            }
            auto payload = make_struct_payload();
            payload->fields.resize(ev->payload->fields.size(), nullptr);
            for (std::size_t i = 0; i < ev->payload->fields.size(); ++i) {
                payload->fields[i] =
                    snapshot_value_inner(ev->payload->fields[i], state);
                if (!payload->fields[i]) {
                    for (value_t *field : payload->fields)
                        freeval(field);
                    return nullptr;
                }
            }
            value_t *result =
                newenumval(ev->def, ev->variant, std::move(payload));
            if (result && result->type == T_enum)
                ((struct enum_value_t *)result)->instance = ev->instance;
            return result;
        }
        case T_list: {
            struct list_value_t *src = (struct list_value_t *)value;
            struct list_value_t *dst = newlistval();
            if (!src->payload)
                return (value_t *)dst;
            dst->payload->frozen = src->payload->frozen;
            for (value_t *item : src->payload->items) {
                value_t *copy = snapshot_value_inner(item, state);
                if (!copy) {
                    freeval((value_t *)dst);
                    return nullptr;
                }
                dst->payload->items.push_back(copy);
            }
            return (value_t *)dst;
        }
        case T_dict: {
            struct dict_value_t *src = (struct dict_value_t *)value;
            struct dict_value_t *dst = newdictval();
            dst->payload->is_namespace = src->payload->is_namespace;
            dst->payload->logical_package = src->payload->logical_package;
            if (!src->payload)
                return (value_t *)dst;
            for (const auto &entry : src->payload->items) {
                value_t *key = snapshot_value_inner(entry.first, state);
                value_t *item = snapshot_value_inner(entry.second, state);
                if (!key || !item) {
                    freeval(key);
                    freeval(item);
                    freeval((value_t *)dst);
                    return nullptr;
                }
                dict_append_item(dst, key, item);
            }
            return (value_t *)dst;
        }
        case T_result: {
            struct result_value_t *rv = (struct result_value_t *)value;
            if (rv->ok) {
                value_t *inner = snapshot_value_inner(rv->value, state);
                if (!inner)
                    return nullptr;
                return newresultok(inner);
            }
            value_t *inner = snapshot_value_inner(rv->error, state);
            if (!inner)
                return nullptr;
            return newresulterr(inner);
        }
        default:
            return dupval(value);
    }
}

} // namespace

const struct native_type *ref_native_type() { return &kRefType; }
const struct native_type *weak_native_type() { return &kWeakType; }

bool is_ref_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const struct userdata_value_t *u = (const struct userdata_value_t *)value;
    return u->meta == &kRefType;
}

bool is_weak_value(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return false;
    const struct userdata_value_t *u = (const struct userdata_value_t *)value;
    return u->meta == &kWeakType;
}

bool is_ref_like_value(const struct value_t *value) {
    return is_ref_value(value) || is_weak_value(value);
}

const char *ref_transfer_guidance() {
    return "use std.ref.snapshot() to send a value copy, or use an "
           "owner-thread message protocol";
}

value_t *ref_generic_target(value_t *value) {
    ref_object *object = ref_target(value);
    return object ? object->value : nullptr;
}

ref_object *ref_target(struct value_t *value) {
    if (!is_ref_value(value))
        return nullptr;
    struct userdata_value_t *u = (struct userdata_value_t *)value;
    ref_handle *handle = static_cast<ref_handle *>(u->data.get());
    return handle && handle->object && !handle->object->swept
               ? handle->object.get()
               : nullptr;
}

struct_def *ref_value_def(const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return nullptr;
    const struct userdata_value_t *u = (const struct userdata_value_t *)value;
    if (u->meta == &kRefType) {
        const ref_handle *handle = static_cast<const ref_handle *>(u->data.get());
        return handle && handle->object ? handle->object->def : nullptr;
    }
    if (u->meta == &kWeakType) {
        const weak_handle *handle = static_cast<const weak_handle *>(u->data.get());
        return handle ? handle->def : nullptr;
    }
    return nullptr;
}

const struct type_instance *ref_value_instance(
    const struct value_t *value) {
    if (!value || value->type != T_userdata)
        return nullptr;
    const struct userdata_value_t *u =
        (const struct userdata_value_t *)value;
    if (u->meta == &kRefType) {
        const ref_handle *handle =
            static_cast<const ref_handle *>(u->data.get());
        return handle && handle->object ? handle->object->instance
                                        : nullptr;
    }
    if (u->meta == &kWeakType) {
        const weak_handle *handle =
            static_cast<const weak_handle *>(u->data.get());
        return handle ? handle->instance : nullptr;
    }
    return nullptr;
}

void ref_set_instance(struct value_t *value,
                      const struct type_instance *instance) {
    if (!value || value->type != T_userdata)
        return;
    struct userdata_value_t *u = (struct userdata_value_t *)value;
    if (u->meta == &kRefType) {
        ref_handle *handle = static_cast<ref_handle *>(u->data.get());
        if (handle && handle->object)
            handle->object->instance = instance;
    } else if (u->meta == &kWeakType) {
        weak_handle *handle = static_cast<weak_handle *>(u->data.get());
        if (handle)
            handle->instance = instance;
    }
}

struct value_t *new_ref_value(struct_def *def,
                              const std::shared_ptr<struct_payload> &payload,
                              const struct type_instance *instance) {
    if (!def) {
        yyerror("invalid ref type");
        return nullptr;
    }
    auto object = std::make_shared<ref_object>();
    object->id = tls_refs.next_id++;
    object->generation = 1;
    object->def = def;
    object->instance = instance;
    object->payload = payload ? payload : make_struct_payload();
    if (object->payload->fields.size() < def->fields.size())
        object->payload->fields.resize(def->fields.size(), nullptr);
    for (std::size_t i = 0; i < object->payload->fields.size() &&
                           i < def->fields.size(); ++i) {
        if (def->fields[i].type.kind != TYPE_WEAK)
            continue;
        value_t *field = object->payload->fields[i];
        if (!is_ref_value(field))
            continue;
        value_t *weak = new_weak_from_ref(field);
        freeval(field);
        object->payload->fields[i] = weak;
    }
    tls_refs.objects.push_back(object);
    gc_note_ref_allocation();
    return ref_value_from_object(object);
}

struct value_t *wrap_struct_as_ref(struct value_t *value) {
    if (!value || is_ref_like_value(value) || value->type == T_null) {
        yyerror("ref expects a non-null value, got %s",
                value ? typename_of(value) : "null");
        return nullptr;
    }
    if (value->type != T_struct) {
        value_t *copy = dupval(value);
        value_thaw_for_store(copy);
        return new_value_ref(copy);
    }
    struct struct_value_t *source = (struct struct_value_t *)value;
    if (!source->def) {
        yyerror("invalid struct value");
        return nullptr;
    }
    auto payload = make_struct_payload();
    if (source->payload) {
        payload->fields.reserve(source->payload->fields.size());
        for (value_t *field : source->payload->fields) {
            value_t *copy = dupval(field);
            value_thaw_for_store(copy);
            payload->fields.push_back(copy);
        }
    }
    return new_ref_value(source->def, payload, source->instance);
}

bool weak_value_same_target(const struct value_t *a,
                            const struct value_t *b) {
    if (!a || !b || !is_weak_value(a) || !is_weak_value(b))
        return false;
    const struct userdata_value_t *ua =
        (const struct userdata_value_t *)a;
    const struct userdata_value_t *ub =
        (const struct userdata_value_t *)b;
    const weak_handle *ha = static_cast<const weak_handle *>(ua->data.get());
    const weak_handle *hb = static_cast<const weak_handle *>(ub->data.get());
    return ha && hb && ha->id == hb->id && ha->generation == hb->generation;
}

struct value_t *ref_key_target(const struct value_t *value) {
    if (!value || !is_ref_value(value))
        return nullptr;
    return ref_iteration_target(const_cast<struct value_t *>(value));
}

struct value_t *ref_key_stored(struct value_t *key) {
    if (!key || !is_ref_value(key))
        return key;
    struct value_t *target = ref_iteration_target(key);
    if (!target)
        return key;
    freeval(key);
    return target;
}

struct value_t *ref_iteration_target(struct value_t *value) {
    if (!value || !is_ref_value(value))
        return dupval(value);
    ref_object *object = ref_target(value);
    if (!object)
        return nullptr;
    if (object->def && !object->value) {
        struct value_t *target =
            newstructval(object->def, object->payload);
        if (target && target->type == T_struct)
            ((struct struct_value_t *)target)->instance =
                object->instance;
        return target;
    }
    return dupval(object->value);
}

bool unwrap_ref_for_iteration(struct value_t *&value) {
    if (!value || !is_ref_value(value))
        return true;
    struct value_t *target = ref_iteration_target(value);
    if (!target) {
        yyerror("ref target is no longer available");
        freeval(value);
        value = nullptr;
        return false;
    }
    freeval(value);
    value = target;
    return true;
}

static struct_def *constraint_named_struct(const struct type_constraint *type,
                                          std::string &base_name) {
    if (!type || type->kind != TYPE_NAMED || !type->name)
        return nullptr;
    structtype_lookup_result lookup;
    std::string lookup_error;
    if (structtype_lookup_type(type->source, nullptr, type->name, lookup,
                               lookup_error) == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.kind == STRUCTTYPE_LOOKUP_STRUCT && lookup.structure) {
        base_name = lookup.structure->name;
        return lookup.structure;
    }
    if (struct_def *def = structtype_find_struct(type->source, type->name)) {
        base_name = def->name;
        return def;
    }
    std::string name(type->name);
    std::size_t dot = name.rfind('.');
    if (dot != std::string::npos) {
        base_name = name.substr(dot + 1);
        if (struct_def *def =
                structtype_find_struct_by_name(name.substr(0, dot).c_str(),
                                               base_name.c_str()))
            return def;
    } else {
        base_name = name;
    }
    return nullptr;
}

static enum_def *constraint_named_enum(const struct type_constraint *type) {
    if (!type || type->kind != TYPE_NAMED || !type->name)
        return nullptr;
    structtype_lookup_result lookup;
    std::string lookup_error;
    if (structtype_lookup_type(type->source, nullptr, type->name, lookup,
                               lookup_error) == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.enumeration)
        return lookup.enumeration;
    if (enum_def *def = structtype_find_enum(type->source, type->name))
        return def;
    std::string name(type->name);
    std::size_t dot = name.rfind('.');
    if (dot != std::string::npos)
        return structtype_find_enum_by_name(name.substr(0, dot).c_str(),
                                           name.substr(dot + 1).c_str());
    return nullptr;
}

/* Unwraps a strong ref when `type` is a value target it can be read as.
 * Returns the original value when no conversion applies. */
static struct value_t *unwrap_ref_for_type(const struct type_constraint *type,
                                           struct value_t *value) {
    if (!type || !value || !is_ref_value(value))
        return value;
    if (type->kind == TYPE_NAMED) {
        std::string base_name;
        if (!constraint_named_struct(type, base_name) &&
            !constraint_named_enum(type))
            return value;
        struct value_t *target = ref_iteration_target(value);
        if (!target) {
            yyerror("ref target is no longer available");
            return nullptr;
        }
        freeval(value);
        return target;
    }
    if (type->kind != TYPE_UNION) {
        if (type->kind == TYPE_ANY || type->kind == TYPE_VAR ||
            type->kind == TYPE_REF || type->kind == TYPE_WEAK)
            return value;
        /* Nullable value types (int?, list[int]?, ...): the static union rule
         * accepts the unique non-null member, so unwrap here and let the store
         * check validate the target. */
        if (type->nullable) {
            struct value_t *target = ref_iteration_target(value);
            if (!target) {
                yyerror("ref target is no longer available");
                return nullptr;
            }
            freeval(value);
            return target;
        }
        /* Other explicit value targets (int, list[int], ...) unwrap only
         * when the target itself matches. */
        struct value_t *target = ref_iteration_target(value);
        if (!target)
            return value;
        if (!type_constraint_matches(type, target)) {
            freeval(target);
            return value;
        }
        freeval(value);
        return target;
    }
    /* An explicit ref member wins: keep the handle. */
    if (type_constraint_matches(type, value, false))
        return value;
    struct value_t *target = ref_iteration_target(value);
    if (!target)
        return value;
    type_detail_unique_fn unique = type_detail_unique_matcher();
    if (unique && type->detail && unique(type->detail, target)) {
        freeval(value);
        return target;
    }
    freeval(target);
    return value;
}

struct value_t *coerce_return_ref(const struct type_constraint *type,
                                  struct value_t *value) {
    return unwrap_ref_for_type(type, value);
}

/* A Matrix view whose shape is [1, n] or [n, 1] can be used where a
 * Vector-typed target is expected; convert it explicitly to a rank-1 view. */
static bool is_linalg_wrapper_value(const struct value_t *value,
                                   const char *name) {
    if (!value || value->type != T_struct)
        return false;
    const struct struct_value_t *sv =
        (const struct struct_value_t *)value;
    return sv->def && sv->def->name == name &&
           sv->def->package == "std.linalg";
}

static struct value_t *coerce_matrix_like_to_vector(
    const struct type_constraint *type, struct value_t *current,
    struct value_t *value, const char *matrix_name,
    const char *vector_name) {
    if (!value || value->type != T_struct)
        return value;
    struct struct_value_t *sv = (struct struct_value_t *)value;
    if (!sv->def || sv->def->name != matrix_name ||
        sv->def->package != "std.linalg" || !sv->payload)
        return value;
    std::string target_name;
    struct_def *target = constraint_named_struct(type, target_name);
    if ((!target || target->name != vector_name ||
         target->package != "std.linalg") &&
        !is_linalg_wrapper_value(current, vector_name))
        return value;
    if (!target || target->name != vector_name ||
        target->package != "std.linalg") {
        target = structtype_find_struct_by_name("std.linalg", vector_name);
        if (!target)
            return value;
    }
    int source_field = structtype_field_index(sv->def, "_t");
    int target_field = structtype_field_index(target, "_t");
    if (source_field < 0 || (std::size_t)source_field >= sv->payload->fields.size() ||
        target_field < 0)
        return value;
    struct value_t *tensor = sv->payload->fields[(std::size_t)source_field];
    if (!tensor || tensor->type != T_tensor)
        return value;
    const tensor_storage_ptr &storage =
        ((struct tensor_value_t *)tensor)->value.read();
    if (!storage || storage->shape.size() != 2)
        return value;
    std::size_t length = 0;
    if (storage->shape[0] == 1)
        length = storage->shape[1];
    else if (storage->shape[1] == 1)
        length = storage->shape[0];
    else {
        yyerror("matrix must have shape [1, n] or [n, 1] to convert to %s",
                vector_name);
        freeval(value);
        return nullptr;
    }
    tensor_error error;
    tensor_storage_ptr view =
        tensor_reshape_view(storage, std::vector<std::size_t>{length}, &error);
    if (!view)
        return value;
    struct value_t *vector_tensor = newtensorval(std::move(view));
    if (!vector_tensor)
        return value;
    auto payload = make_struct_payload();
    payload->fields.resize(target->fields.size(), nullptr);
    if ((std::size_t)target_field >= payload->fields.size()) {
        freeval(vector_tensor);
        return value;
    }
    payload->fields[(std::size_t)target_field] = vector_tensor;
    struct value_t *converted = newstructval(target, std::move(payload));
    if (!converted) {
        freeval(vector_tensor);
        return value;
    }
    freeval(value);
    return converted;
}

static struct value_t *coerce_matrix_line(
    const struct type_constraint *type, struct value_t *value) {
    if (!value || value->type != T_struct)
        return value;
    struct struct_value_t *sv = (struct struct_value_t *)value;
    if (!sv->def || sv->def->name != "MatrixLine" ||
        sv->def->package != "std.linalg" || !sv->payload)
        return value;
    int source_field = structtype_field_index(sv->def, "_t");
    if (source_field < 0 ||
        (std::size_t)source_field >= sv->payload->fields.size())
        return value;
    struct value_t *tensor = sv->payload->fields[(std::size_t)source_field];
    if (!tensor || tensor->type != T_tensor)
        return value;
    const tensor_storage_ptr &storage =
        ((struct tensor_value_t *)tensor)->value.read();
    if (!storage || storage->rank() != 2)
        return value;
    std::string target_name;
    struct_def *target = constraint_named_struct(type, target_name);
    const bool wants_matrix =
        target && target->package == "std.linalg" && target->name == "Matrix";
    const bool wants_vector =
        target && target->package == "std.linalg" && target->name == "Vector";
    if (wants_matrix || wants_vector) {
        struct value_t *converted_tensor = dupval(tensor);
        if (wants_vector) {
            tensor_error error;
            tensor_storage_ptr view = tensor_reshape_view(
                storage, std::vector<std::size_t>{storage->count()}, &error);
            if (!view) {
                freeval(converted_tensor);
                return value;
            }
            freeval(converted_tensor);
            converted_tensor = newtensorval(std::move(view));
        }
        auto payload = make_struct_payload();
        payload->fields.resize(target->fields.size(), nullptr);
        int tensor_field = structtype_field_index(target, "_t");
        if (tensor_field < 0 ||
            (std::size_t)tensor_field >= payload->fields.size()) {
            freeval(converted_tensor);
            return value;
        }
        payload->fields[(std::size_t)tensor_field] = converted_tensor;
        int axis_field = structtype_field_index(target, "_slice_axis");
        if (axis_field >= 0 &&
            (std::size_t)axis_field < payload->fields.size())
            payload->fields[(std::size_t)axis_field] = newintval(0);
        struct value_t *converted = newstructval(target, std::move(payload));
        if (!converted)
            return value;
        freeval(value);
        return converted;
    }
    if (type && (type->kind == TYPE_NUMBER || type->kind == TYPE_FLOAT)) {
        if (storage->count() != 1)
            return value;
        double number = tensor_read_double(*storage, 0);
        freeval(value);
        return newfloatval(number);
    }
    return value;
}

static struct value_t *coerce_complex_matrix_line(
    const struct type_constraint *type, struct value_t *value) {
    if (!value || value->type != T_struct)
        return value;
    struct struct_value_t *sv = (struct struct_value_t *)value;
    if (!sv->def || sv->def->name != "ComplexMatrixLine" ||
        sv->def->package != "std.linalg" || !sv->payload)
        return value;
    int source_field = structtype_field_index(sv->def, "_t");
    if (source_field < 0 ||
        (std::size_t)source_field >= sv->payload->fields.size())
        return value;
    struct value_t *tensor = sv->payload->fields[(std::size_t)source_field];
    if (!tensor || tensor->type != T_tensor)
        return value;
    const tensor_storage_ptr &storage =
        ((struct tensor_value_t *)tensor)->value.read();
    if (!storage || storage->rank() != 2)
        return value;
    std::string target_name;
    struct_def *target = constraint_named_struct(type, target_name);
    const bool wants_matrix =
        target && target->package == "std.linalg" &&
        target->name == "ComplexMatrix";
    const bool wants_vector =
        target && target->package == "std.linalg" &&
        target->name == "ComplexVector";
    if (wants_matrix || wants_vector) {
        struct value_t *converted_tensor = dupval(tensor);
        if (wants_vector) {
            tensor_error error;
            tensor_storage_ptr view = tensor_reshape_view(
                storage, std::vector<std::size_t>{storage->count()}, &error);
            if (!view) {
                freeval(converted_tensor);
                return value;
            }
            freeval(converted_tensor);
            converted_tensor = newtensorval(std::move(view));
        }
        auto payload = make_struct_payload();
        payload->fields.resize(target->fields.size(), nullptr);
        int tensor_field = structtype_field_index(target, "_t");
        if (tensor_field < 0 ||
            (std::size_t)tensor_field >= payload->fields.size()) {
            freeval(converted_tensor);
            return value;
        }
        payload->fields[(std::size_t)tensor_field] = converted_tensor;
        int axis_field = structtype_field_index(target, "_slice_axis");
        if (axis_field >= 0 &&
            (std::size_t)axis_field < payload->fields.size())
            payload->fields[(std::size_t)axis_field] = newintval(0);
        struct value_t *converted = newstructval(target, std::move(payload));
        if (!converted)
            return value;
        freeval(value);
        return converted;
    }
    if (target && target->package == "std.complex" &&
        target->name == "Complex") {
        if (storage->count() != 1)
            return value;
        double re = 0.0;
        double im = 0.0;
        if (!tensor_read_pair(*storage, 0, &re, &im))
            return value;
        int re_field = structtype_field_index(target, "re");
        int im_field = structtype_field_index(target, "im");
        if (re_field < 0 || im_field < 0)
            return value;
        auto payload = make_struct_payload();
        payload->fields.resize(target->fields.size(), nullptr);
        payload->fields[(std::size_t)re_field] = newfloatval(re);
        payload->fields[(std::size_t)im_field] = newfloatval(im);
        struct value_t *converted = newstructval(target, std::move(payload));
        if (!converted)
            return value;
        freeval(value);
        return converted;
    }
    return value;
}

static struct value_t *coerce_matrix_view_to_vector(
    const struct type_constraint *type, struct value_t *current,
    struct value_t *value) {
    return coerce_matrix_like_to_vector(type, current, value, "Matrix",
                                       "Vector");
}

static struct value_t *coerce_complex_matrix_view_to_vector(
    const struct type_constraint *type, struct value_t *current,
    struct value_t *value) {
    return coerce_matrix_like_to_vector(type, current, value,
                                       "ComplexMatrix", "ComplexVector");
}

struct value_t *coerce_store_exact(struct value_t *value) {
    if (!value)
        return nullptr;
    value_thaw_for_store(value);
    return value;
}

struct value_t *coerce_store_unconstrained(struct value_t *value,
                                           struct value_t *current) {
    if (!value)
        return nullptr;
    if (current && is_ref_value(current) && !is_ref_value(value) &&
        value->type != T_null && !is_weak_value(value)) {
        value_t *ref = wrap_struct_as_ref(value);
        freeval(value);
        return ref;
    }
    /* A `std.linalg` Matrix view stored over a Vector wrapper keeps the
     * current-value conversion rule even for an untyped slot. */
    if (current && current->type == T_struct && value->type == T_struct) {
        const struct_value_t *value_struct =
            (const struct_value_t *)value;
        if (value_struct->def &&
            value_struct->def->package == "std.linalg") {
            value = coerce_matrix_view_to_vector(nullptr, current, value);
            if (!value)
                return nullptr;
            value = coerce_complex_matrix_view_to_vector(nullptr, current,
                                                        value);
            if (!value)
                return nullptr;
        }
    }
    value_thaw_for_store(value);
    return value;
}

struct value_t *coerce_store_value(const struct type_constraint *type,
                                   struct value_t *current,
                                   struct value_t *value) {
    if (!value)
        return nullptr;
    if (type && type->kind == TYPE_ANY)
        return coerce_store_unconstrained(value, current);
    if (type && !(current && is_ref_value(current))) {
        switch (type->kind) {
            case TYPE_INT:
                if (value->type == T_int) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_FLOAT:
                if (value->type == T_float) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_BYTE:
                if (value->type == T_byte) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_CHAR:
                if (value->type == T_char) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_BOOL:
                if (value->type == T_bool) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_STRING:
                if (value->type == T_string) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_BYTES:
                if (value->type == T_bytes) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_TENSOR:
                if (value->type == T_tensor) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            case TYPE_NULL:
                if (value->type == T_null) {
                    value_thaw_for_store(value);
                    return value;
                }
                break;
            default:
                break;
        }
    }
    if (type && type->kind == TYPE_REF) {
        if (is_ref_value(value))
            return value;
        if (value->type != T_null && !is_weak_value(value)) {
            value_t *ref = wrap_struct_as_ref(value);
            freeval(value);
            return ref;
        }
        return value;
    }
    if (type && type->kind == TYPE_WEAK) {
        if (is_ref_value(value)) {
            value_t *weak = new_weak_from_ref(value);
            freeval(value);
            return weak;
        }
        return value;
    }
    if (type && type->kind == TYPE_BYTE && value->type == T_int) {
        long long number = ((struct int_value_t *)value)->value;
        if (number < 0 || number > 255) {
            yyerror("byte value %lld out of range", number);
            freeval(value);
            return nullptr;
        }
        value_t *converted = newbyteval((unsigned int)number);
        freeval(value);
        return converted;
    }
    if (type && type->kind == TYPE_INT && value->type == T_byte) {
        unsigned int number = ((struct byte_value_t *)value)->value;
        value_t *converted = newintval((long long)number);
        freeval(value);
        return converted;
    }
    if (type && type->kind == TYPE_CHAR && value->type == T_byte) {
        unsigned int number = ((struct byte_value_t *)value)->value;
        value_t *converted = newcharval(number);
        freeval(value);
        return converted;
    }
    if (type && type->kind == TYPE_INT && value->type == T_char) {
        unsigned int number = ((struct char_value_t *)value)->value;
        value_t *converted = newintval((long long)number);
        freeval(value);
        return converted;
    }
    if (type && type->kind == TYPE_FLOAT &&
        (value->type == T_int || value->type == T_byte ||
         value->type == T_char)) {
        double number = 0.0;
        if (value->type == T_int)
            number = (double)((struct int_value_t *)value)->value;
        else if (value->type == T_byte)
            number = (double)((struct byte_value_t *)value)->value;
        else
            number = (double)((struct char_value_t *)value)->value;
        value_t *converted = newfloatval(number);
        freeval(value);
        return converted;
    }
    if (current && is_ref_value(current) && !is_ref_value(value) &&
        value->type != T_null && !is_weak_value(value)) {
        value_t *ref = wrap_struct_as_ref(value);
        freeval(value);
        return ref;
    }
    /* A strong ref stored into an explicit value target is read as its
     * target snapshot; protocol slots keep accepting refs. */
    value = unwrap_ref_for_type(type, value);
    if (!value)
        return nullptr;
    value = coerce_matrix_line(type, value);
    value = coerce_complex_matrix_line(type, value);
    value = coerce_matrix_view_to_vector(type, current, value);
    value = coerce_complex_matrix_view_to_vector(type, current, value);
    if (type && type->kind == TYPE_NAMED && value &&
        value->type != T_return && value->type != T_break &&
        value->type != T_continue &&
        !type_constraint_matches(type, value)) {
        std::string base_name;
        struct_def *def = constraint_named_struct(type, base_name);
        ski::intrusive_ptr<function_def> ctor =
            def ? structtype_constructor(def) : nullptr;
        bool accepts = false;
        if (ctor && ctor->code) {
            accepts = true;
            struct symlist *param = ctor->code->sl;
            if (param && param->type) {
                const type_constraint *param_type = param->type;
                accepts = type_constraint_matches(param_type, value) ||
                          param_type->kind == TYPE_ANY ||
                          param_type->kind == TYPE_UNION ||
                          (param_type->kind == TYPE_INT &&
                           (value->type == T_byte ||
                            value->type == T_char)) ||
                          (param_type->kind == TYPE_CHAR &&
                           value->type == T_byte) ||
                          (param_type->kind == TYPE_FLOAT &&
                           (value->type == T_int ||
                            value->type == T_byte ||
                            value->type == T_char));
            }
        }
        if (accepts) {
            value_t *callee = structtype_constructor_value(def);
            if (callee) {
                value_t *arg = dupval(value);
                value_t *constructed =
                    ski_call_function(callee, {arg});
                freeval(callee);
                if (!constructed) {
                    freeval(value);
                    return nullptr;
                }
                freeval(value);
                return constructed;
            }
        }
    }
    /* A frame type parameter resolves through the runtime type environment;
     * the interpreter validates the stored value against the binding. */
    if (type && type->kind == TYPE_VAR && type->name && value &&
        value->type != T_return && value->type != T_break &&
        value->type != T_continue) {
        type_var_store_fn check = type_var_store_checker();
        if (check && !check(type->name, value)) {
            freeval(value);
            return nullptr;
        }
    }
    /* Generic instances are part of the stored value: a target with known
     * type arguments only accepts a compatible instantiation.  Erased
     * values and erased targets stay permissive. */
    if (type && type->detail && value &&
        (type->kind == TYPE_NAMED || type->kind == TYPE_UNION ||
         type->kind == TYPE_INTERSECTION)) {
        type_detail_instance_fn check = type_detail_instance_matcher();
        if (check && !check(type->detail, value)) {
            yyerror("type argument mismatch: %s is not %s",
                    typename_of(value), type_constraint_name(type));
            freeval(value);
            return nullptr;
        }
    }
    value_thaw_for_store(value);
    return value;
}

struct value_t *coerce_return_value(const struct type_constraint *ret,
                                    struct value_t *value) {
    if (!value || !ret)
        return value;
    switch (ret->kind) {
        case TYPE_INT:
            if (value->type == T_int)
                return value;
            break;
        case TYPE_FLOAT:
            if (value->type == T_float)
                return value;
            break;
        case TYPE_BYTE:
            if (value->type == T_byte)
                return value;
            break;
        case TYPE_CHAR:
            if (value->type == T_char)
                return value;
            break;
        case TYPE_BOOL:
            if (value->type == T_bool)
                return value;
            break;
        case TYPE_STRING:
            if (value->type == T_string)
                return value;
            break;
        case TYPE_NULL:
            if (value->type == T_null)
                return value;
            break;
        default:
            break;
    }
    value = coerce_return_ref(ret, value);
    if (!value)
        return nullptr;
    if (value->type != T_null &&
        (ret->kind == TYPE_BYTE || ret->kind == TYPE_INT ||
         ret->kind == TYPE_CHAR || ret->kind == TYPE_FLOAT ||
         ret->kind == TYPE_VAR)) {
        value = coerce_store_value(ret, nullptr, value);
        if (!value)
            return nullptr;
    }
    return value;
}

bool type_constraint_set_from_ref(struct type_constraint *type,
                                  const struct value_t *value) {
    if (!type || !value)
        return false;
    struct_def *def = ref_value_def(value);
    if (!def)
        return false;
    type->kind = is_ref_value(value) ? TYPE_REF : TYPE_WEAK;
    type->name = def->name.c_str();
    type->source = def->source.c_str();
    type->nullable = false;
    type->member_mask = 0;
    type->exact_mask = 0;
    type->arity = 0;
    type->display = NULL;
    type->detail = NULL;
    return true;
}

struct value_t *new_weak_from_ref(struct value_t *value) {    if (!value)
        return nullptr;
    if (is_weak_value(value))
        return dupval(value);
    if (!is_ref_value(value)) {
        yyerror("weak reference expects a ref value, got %s",
                typename_of(value));
        return nullptr;
    }
    struct userdata_value_t *u = (struct userdata_value_t *)value;
    ref_handle *handle = static_cast<ref_handle *>(u->data.get());
    if (!handle || !handle->object) {
        yyerror("invalid ref value");
        return nullptr;
    }
    auto weak = std::make_shared<weak_handle>();
    weak->id = handle->object->id;
    weak->generation = handle->object->generation;
    weak->def = handle->object->def;
    weak->instance = handle->object->instance;
    weak->object = handle->object;
    value_t *result = newuserdataval(weak_native_type(), std::move(weak));
    if (value_is_readonly(value))
        value_mark_readonly(result);
    return result;
}

struct value_t *ref_upgrade(struct value_t *value) {
    if (!value)
        return nullptr;
    if (!is_weak_value(value))
        return dupval(value);
    weak_handle *handle =
        static_cast<weak_handle *>(((struct userdata_value_t *)value)->data.get());
    if (!handle)
        return newnull();
    std::shared_ptr<ref_object> object = handle->object.lock();
    if (!object || object->id != handle->id ||
        object->generation != handle->generation || object->swept)
        return newnull();
    value_t *result = ref_value_from_object(object);
    if (value_is_readonly(value))
        value_mark_readonly(result);
    return result;
}

struct value_t *ref_snapshot(struct value_t *value) {
    snapshot_state state;
    return snapshot_value_inner(value, state);
}

bool ref_replace_target(struct value_t *ref, struct value_t *value) {
    if (is_weak_value(ref)) {
        yyerror("cannot write through a weak reference; upgrade it first");
        freeval(value);
        return false;
    }
    if (ref && is_ref_value(ref) && value_is_readonly(ref)) {
        yyerror("cannot modify a read-only reference view");
        return false;
    }
    ref_object *object = ref_target(ref);
    if (!object) {
        yyerror("ref_replace_target expects a live ref value");
        return false;
    }
    value_t *owned = nullptr;
    if (is_ref_like_value(value)) {
        owned = ref_snapshot(value);
        if (!owned)
            return false;
        value = owned;
    }
    if (object->value) {
        if (!value) {
            yyerror("ref target replacement expects a value");
            freeval(owned);
            return false;
        }
        freeval(object->value);
        value_t *stored = dupval(value);
        value_thaw_for_store(stored);
        object->value = stored;
        if (const struct type_instance *instance =
                value_type_instance(value))
            object->instance = instance;
        freeval(owned);
        return true;
    }
    if (!object->def) {
        yyerror("ref_replace_target expects a live ref value");
        freeval(owned);
        return false;
    }
    if (!value || value->type != T_struct) {
        yyerror("ref target replacement expects a struct value, got %s",
                value ? typename_of(value) : "null");
        freeval(owned);
        return false;
    }
    struct struct_value_t *source = (struct struct_value_t *)value;
    if (source->def != object->def) {
        yyerror("ref target replacement expects %s, got %s",
                object->def->name.c_str(),
                source->def ? source->def->name.c_str() : "struct");
        freeval(owned);
        return false;
    }
    auto payload = make_struct_payload();
    payload->fields.resize(object->def->fields.size(), nullptr);
    for (std::size_t i = 0; i < payload->fields.size(); ++i) {
        const type_constraint &type = object->def->fields[i].type;
        value_t *field = i < source->payload->fields.size()
                             ? source->payload->fields[i]
                             : nullptr;
        value_t *stored =
            field ? coerce_to_ref_type(&type, field) : newnull();
        if (!stored || !type_constraint_matches(&type, stored)) {
            yyerror("field %zu of %s expects %s", i,
                    object->def->name.c_str(), type_constraint_name(&type));
            freeval(stored);
            freeval(owned);
            return false;
        }
        value_thaw_for_store(stored);
        payload->fields[i] = stored;
    }
    object->payload = std::move(payload);
    object->instance = source->instance;
    freeval(owned);
    return true;
}

struct value_t *coerce_to_ref_type(const struct type_constraint *type,
                                   struct value_t *value) {
    if (!type || !value)
        return NULL;
    if (type->kind == TYPE_WEAK && is_ref_value(value))
        return new_weak_from_ref(value);
    return dupval(value);
}

void gc_mark_ref_value(struct value_t *value, uint64_t epoch,
                       const std::function<void(struct value_t *)> &mark) {
    if (!is_ref_value(value))
        return;
    ref_object *object = ref_target(value);
    if (!object)
        return;
    object->gc_epoch = epoch;
    if (object->value) {
        mark(object->value);
        return;
    }
    if (!object->payload)
        return;
    std::vector<value_t *> fields(object->payload->fields.begin(),
                                  object->payload->fields.end());
    for (value_t *field : fields)
        mark(field);
}

std::size_t gc_sweep_unmarked_refs(uint64_t epoch) {
    std::vector<value_t *> doomed;
    std::size_t swept = 0;
    for (const auto &weak : tls_refs.objects) {
        std::shared_ptr<ref_object> object = weak.lock();
        if (!object || object->swept || object->gc_epoch == epoch)
            continue;
        object->swept = true;
        ++object->generation;
        ++swept;
        if (object->value) {
            doomed.push_back(object->value);
            object->value = nullptr;
            continue;
        }
        if (!object->payload)
            continue;
        for (value_t *&field : object->payload->fields) {
            if (field)
                doomed.push_back(field);
            field = nullptr;
        }
    }
    for (value_t *value : doomed)
        freeval(value);
    std::erase_if(tls_refs.objects, [](const std::weak_ptr<ref_object> &weak) {
        return weak.expired();
    });
    return swept;
}

std::size_t gc_live_ref_count() {
    std::size_t live = 0;
    for (const auto &weak : tls_refs.objects) {
        std::shared_ptr<ref_object> object = weak.lock();
        if (object && !object->swept)
            ++live;
    }
    return live;
}

void gc_note_ref_allocation() { ++tls_refs.allocations_since_collect; }

bool gc_ref_allocation_due(std::size_t threshold) {
    return tls_refs.allocations_since_collect >= threshold;
}

void gc_reset_ref_allocation_counter() {
    tls_refs.allocations_since_collect = 0;
}

std::size_t *gc_ref_allocations_address() {
    return &tls_refs.allocations_since_collect;
}

void ref_shutdown() {
    for (const auto &weak : tls_refs.objects) {
        std::shared_ptr<ref_object> object = weak.lock();
        if (!object || object->swept)
            continue;
        object->swept = true;
        ++object->generation;
        if (object->value) {
            freeval(object->value);
            object->value = nullptr;
            continue;
        }
        if (!object->payload)
            continue;
        for (value_t *&field : object->payload->fields) {
            freeval(field);
            field = nullptr;
        }
    }
    tls_refs.objects.clear();
}
