#include "thread_transfer_codec.h"

#include "refvalue.h"
#include "dict.h"
#include "static_type.h"
#include "structtype.h"
#include "symbol.h"
#include "tensor.h"
#include "type_text_parser.h"
#include "valuetype.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace transfer_codec {

namespace {

constexpr int kMaxDepth = 64;
constexpr uint32_t kMaxString = 64u * 1024u * 1024u;
/* User type arity is small; cap untrusted generic instance arguments. */
constexpr uint32_t kMaxTypeArguments = 1024u;

void collect_type_vars(const ski::typecheck::TypeNode *node,
                       std::unordered_set<std::string> &out) {
    if (!node)
        return;
    if (node->kind == TYPE_VAR && !node->name.empty())
        out.insert(node->name);
    for (const ski::typecheck::TypeNode *arg : node->args)
        collect_type_vars(arg, out);
    collect_type_vars(node->rest, out);
}

} // namespace

bool write_type(writer &out, const struct type_constraint *type) {
    if (!type) {
        out.u8(0);
        return true;
    }
    out.u8(1);
    out.u8((uint8_t)type->kind);
    out.str(type->name ? type->name : "");
    out.str(type->source ? type->source : "");
    out.u8(type->nullable ? 1 : 0);
    out.u32((uint32_t)type->arity);
    out.str(type->display ? type->display : "");
    /* Canonical type text: the receiver parses it back into a full detail
     * graph so union members and container elements survive the transfer.
     * Prefer the interned detail display; it is already canonical and does
     * not expand generic defaults. */
    const ski::typecheck::TypeNode *node = nullptr;
    if (type->detail)
        node = static_cast<const ski::typecheck::TypeNode *>(type->detail);
    std::string text;
    if (node)
        text = node->display;
    else if (type->display)
        text = type->display;
    else
        text = ski::typecheck::type_from_constraint(type)->display;
    out.str(text);
    /* Type-variable names let the receiver rebuild TYPE_VAR nodes instead
     * of resolving them as unknown named types. */
    std::unordered_set<std::string> vars;
    collect_type_vars(node, vars);
    std::vector<std::string> sorted(vars.begin(), vars.end());
    std::sort(sorted.begin(), sorted.end());
    out.u32((uint32_t)sorted.size());
    for (const std::string &name : sorted)
        out.str(name);
    return true;
}

bool read_type_ptr(reader &in, owned_type &type, std::string &error) {
    uint8_t present = 0;
    if (!in.u8(present))
        return false;
    if (!present) {
        type.reset();
        return true;
    }
    uint8_t kind = 0;
    std::string name;
    std::string source;
    std::string display;
    std::string text;
    uint8_t nullable = 0;
    uint32_t arity = 0;
    if (!in.u8(kind) || !in.str(name) || !in.str(source) ||
        !in.u8(nullable) || !in.u32(arity) || !in.str(display) ||
        !in.str(text)) {
        error = in.error;
        return false;
    }
    uint32_t var_count = 0;
    if (!in.count(var_count)) {
        error = in.error;
        return false;
    }
    std::unordered_set<std::string> type_vars;
    for (uint32_t i = 0; i < var_count; ++i) {
        std::string var_name;
        if (!in.str(var_name)) {
            error = in.error;
            return false;
        }
        type_vars.insert(std::move(var_name));
    }
    struct type_constraint *value =
        new_named_type_constraint(name.c_str(), source.c_str());
    value->kind = (enum type_constraint_kind)kind;
    value->nullable = nullable != 0;
    value->arity = (int)arity;
    value->display = nullptr;
    value->detail = nullptr;
    if (!text.empty()) {
        std::vector<struct type_constraint *> parsed;
        std::string parse_error;
        if (!ski::typecheck::parse_type_list_text(
                text, source.c_str(), parsed, parse_error, true,
                type_vars.empty() ? nullptr : &type_vars)) {
            free_type_constraint(value);
            error = "cannot rebuild transferred type '" + text +
                    "': " + parse_error;
            return false;
        }
        if (parsed.size() != 1) {
            for (struct type_constraint *entry : parsed)
                free_type_constraint(entry);
            free_type_constraint(value);
            error = "transferred type text is not a single type: " + text;
            return false;
        }
        struct type_constraint *node = parsed[0];
        value->display = node->display;
        if (value->kind == TYPE_VAR && !name.empty())
            value->detail =
                ski::typecheck::type_variable(name.c_str());
        else
            value->detail = node->detail;
        free_type_constraint(node);
    }
    type = make_owned_type(value);
    return true;
}

bool read_type_value(reader &in, struct type_constraint &type,
                     std::string &error) {
    owned_type parsed;
    if (!read_type_ptr(in, parsed, error))
        return false;
    if (parsed)
        type_constraint_assign(&type, parsed.get());
    else
        type_constraint_set_any(&type);
    return true;
}

enum class value_tag : uint8_t {
    Null = 0,
    Bool = 1,
    Int = 2,
    Float = 3,
    Char = 4,
    Byte = 5,
    String = 6,
    Bytes = 7,
    Error = 8,
    Result = 9,
    List = 10,
    Dict = 11,
    Set = 12,
    Deque = 13,
    Builtin = 14,
    Struct = 15,
    Enum = 16,
    Tensor = 17,
};

/* Generic instance of a transferred value: argument count plus one canonical
 * type text per argument.  Zero arguments means erased. */
void write_instance(writer &out, const struct type_instance *instance) {
    out.u32(instance ? (uint32_t)instance->args.size() : 0);
    if (!instance)
        return;
    for (const std::shared_ptr<const struct type_constraint> &arg :
         instance->args)
        write_type(out, arg.get());
}

bool read_instance(
    reader &in,
    std::vector<std::shared_ptr<const struct type_constraint>> &args,
    std::string &error) {
    uint32_t count = 0;
    if (!in.count(count)) {
        error = in.error;
        return false;
    }
    if (count > kMaxTypeArguments) {
        error = "thread payload type has too many arguments";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        owned_type arg;
        if (!read_type_ptr(in, arg, error))
            return false;
        if (!arg) {
            error = "invalid type argument in thread payload";
            return false;
        }
        args.push_back(
            std::shared_ptr<const struct type_constraint>(std::move(arg)));
    }
    return true;
}

bool write_value(writer &out, const struct value_t *value, int depth,
                 std::string &error);

bool write_value_inner(writer &out, const struct value_t *value, int depth,
                       std::string &error) {
    if (!value) {
        error = "cannot serialize a null value pointer";
        return false;
    }
    if (depth > kMaxDepth) {
        error = "thread payload value nesting is too deep";
        return false;
    }
    switch (value->type) {
        case T_null:
            out.u8((uint8_t)value_tag::Null);
            return true;
        case T_bool:
            out.u8((uint8_t)value_tag::Bool);
            out.u8(((const struct bool_value_t *)value)->value ? 1 : 0);
            return true;
        case T_int:
            out.u8((uint8_t)value_tag::Int);
            out.i64(((const struct int_value_t *)value)->value);
            return true;
        case T_float:
            out.u8((uint8_t)value_tag::Float);
            out.f64(((const struct float_value_t *)value)->value);
            return true;
        case T_char:
            out.u8((uint8_t)value_tag::Char);
            out.u32(((const struct char_value_t *)value)->value);
            return true;
        case T_byte:
            out.u8((uint8_t)value_tag::Byte);
            out.u32(((const struct byte_value_t *)value)->value);
            return true;
        case T_string:
            out.u8((uint8_t)value_tag::String);
            out.str(((const struct string_value_t *)value)->value
                        ? ((const struct string_value_t *)value)->value
                        : "");
            return true;
        case T_bytes:
            out.u8((uint8_t)value_tag::Bytes);
            out.str(((const struct bytes_value_t *)value)->value.read());
            return true;
        case T_tensor: {
            const tensor_storage_ptr &source =
                ((const struct tensor_value_t *)value)->value.read();
            tensor_error tensor_failure;
            tensor_storage_ptr storage =
                tensor_contiguous_copy(source, &tensor_failure);
            if (!storage) {
                error = tensor_failure.failed()
                            ? tensor_failure.message
                            : "cannot serialize tensor";
                return false;
            }
            out.u8((uint8_t)value_tag::Tensor);
            out.u8((uint8_t)storage->dtype);
            out.u32((uint32_t)storage->rank());
            for (std::size_t dim : storage->shape)
                out.u64((uint64_t)dim);
            const std::size_t bytes = storage->count() * storage->itemsize();
            if (bytes > kMaxString) {
                error = "tensor payload is too large";
                return false;
            }
            std::string raw;
            if (bytes != 0)
                raw.assign(reinterpret_cast<const char *>(storage->bytes()),
                           bytes);
            out.str(raw);
            return true;
        }
        case T_error: {
            const struct error_value_t *error_value =
                (const struct error_value_t *)value;
            out.u8((uint8_t)value_tag::Error);
            out.str(error_value->kind);
            out.str(error_value->message);
            out.str(error_value->source);
            out.u32((uint32_t)error_value->line);
            out.u32((uint32_t)error_value->column);
            out.u32((uint32_t)error_value->trace.size());
            for (const struct error_frame &frame : error_value->trace) {
                out.str(frame.source);
                out.str(frame.function);
                out.u32((uint32_t)frame.line);
                out.u32((uint32_t)frame.column);
            }
            return true;
        }
        case T_result: {
            const struct result_value_t *result =
                (const struct result_value_t *)value;
            out.u8((uint8_t)value_tag::Result);
            out.u8(result->ok ? 1 : 0);
            return write_value(out, result->ok ? result->value : result->error,
                               depth + 1, error);
        }
        case T_list: {
            const struct list_value_t *list =
                (const struct list_value_t *)value;
            out.u8((uint8_t)value_tag::List);
            out.u8(list->payload->frozen ? 1 : 0);
            out.u32((uint32_t)list->payload->items.size());
            for (const struct value_t *item : list->payload->items) {
                if (!write_value(out, item, depth + 1, error))
                    return false;
            }
            return true;
        }
        case T_dict: {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            out.u8((uint8_t)value_tag::Dict);
            out.u8(dict->payload->is_namespace ? 1 : 0);
            out.u32((uint32_t)dict->payload->items.size());
            for (const auto &item : dict->payload->items) {
                if (!write_value(out, item.first, depth + 1, error) ||
                    !write_value(out, item.second, depth + 1, error))
                    return false;
            }
            return true;
        }
        case T_set: {
            const struct set_value_t *set = (const struct set_value_t *)value;
            std::vector<struct value_t *> items;
            set_values_in_order(set->payload.get(), items);
            out.u8((uint8_t)value_tag::Set);
            out.u32((uint32_t)items.size());
            for (const struct value_t *item : items) {
                if (!write_value(out, item, depth + 1, error))
                    return false;
            }
            return true;
        }
        case T_deque: {
            const struct deque_value_t *deque =
                (const struct deque_value_t *)value;
            std::vector<struct value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            out.u8((uint8_t)value_tag::Deque);
            out.u32((uint32_t)items.size());
            for (const struct value_t *item : items) {
                if (!write_value(out, item, depth + 1, error))
                    return false;
            }
            return true;
        }
        case T_builtin:
            out.u8((uint8_t)value_tag::Builtin);
            out.u32((uint32_t)((const struct builtin_value_t *)value)
                        ->functype);
            return true;
        case T_struct: {
            const struct struct_value_t *structure =
                (const struct struct_value_t *)value;
            out.u8((uint8_t)value_tag::Struct);
            out.str(structure->def ? structure->def->source : "");
            out.str(structure->def ? structure->def->name : "");
            out.u32((uint32_t)structure->payload->fields.size());
            for (const struct value_t *field : structure->payload->fields) {
                if (!write_value(out, field, depth + 1, error))
                    return false;
            }
            write_instance(out, structure->instance);
            return true;
        }
        case T_enum: {
            const struct enum_value_t *enumeration =
                (const struct enum_value_t *)value;
            out.u8((uint8_t)value_tag::Enum);
            out.str(enumeration->def ? enumeration->def->source : "");
            out.str(enumeration->def ? enumeration->def->name : "");
            out.u32((uint32_t)enumeration->variant);
            out.u32((uint32_t)enumeration->payload->fields.size());
            for (const struct value_t *field : enumeration->payload->fields) {
                if (!write_value(out, field, depth + 1, error))
                    return false;
            }
            write_instance(out, enumeration->instance);
            return true;
        }
        case T_userdata:
            if (is_ref_like_value(value)) {
                error = std::string("cannot serialize a ref or weak handle; ") +
                        ref_transfer_guidance();
                return false;
            }
            error = std::string("cannot serialize value of type ") +
                    typename_of(value);
            return false;
        default:
            error = std::string("cannot serialize value of type ") +
                    typename_of(value);
            return false;
    }
}

bool write_value(writer &out, const struct value_t *value, int depth,
                 std::string &error) {
    return write_value_inner(out, value, depth, error);
}

bool read_value(reader &in, value_owner &value, int depth,
                std::string &error);

bool read_value_inner(reader &in, value_owner &value, int depth,
                      std::string &error) {
    if (depth > kMaxDepth) {
        error = "thread payload value nesting is too deep";
        return false;
    }
    uint8_t tag = 0;
    if (!in.u8(tag)) {
        error = in.error;
        return false;
    }
    switch ((value_tag)tag) {
        case value_tag::Null:
            value = value_owner(newnull());
            return true;
        case value_tag::Bool: {
            uint8_t raw = 0;
            if (!in.u8(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newboolval(raw != 0));
            return true;
        }
        case value_tag::Int: {
            int64_t raw = 0;
            if (!in.i64(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newintval((long long)raw));
            return true;
        }
        case value_tag::Float: {
            double raw = 0;
            if (!in.f64(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newfloatval(raw));
            return true;
        }
        case value_tag::Char: {
            uint32_t raw = 0;
            if (!in.u32(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newcharval(raw));
            return true;
        }
        case value_tag::Byte: {
            uint32_t raw = 0;
            if (!in.u32(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newbyteval(raw));
            return true;
        }
        case value_tag::String: {
            std::string raw;
            if (!in.str(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newstrval(raw.c_str()));
            return true;
        }
        case value_tag::Bytes: {
            std::string raw;
            if (!in.str(raw)) {
                error = in.error;
                return false;
            }
            value = value_owner(newbytesval(std::move(raw)));
            return true;
        }
        case value_tag::Tensor: {
            uint8_t dtype_raw = 0;
            uint32_t rank = 0;
            if (!in.u8(dtype_raw) || !in.u32(rank)) {
                error = in.error;
                return false;
            }
            if (rank > 8 || dtype_raw > (uint8_t)TENSOR_BF16) {
                error = "invalid tensor payload metadata";
                return false;
            }
            std::vector<std::size_t> shape;
            shape.reserve(rank);
            for (uint32_t i = 0; i < rank; ++i) {
                uint64_t dim = 0;
                if (!in.u64(dim) || dim > (uint64_t)SIZE_MAX) {
                    error = in.error.empty() ? "invalid tensor dimension"
                                             : in.error;
                    return false;
                }
                shape.push_back((std::size_t)dim);
            }
            tensor_error tensor_failure;
            tensor_storage_ptr storage = tensor_new_storage(
                (tensor_dtype)dtype_raw, shape, &tensor_failure);
            if (!storage) {
                error = tensor_failure.message;
                return false;
            }
            std::string raw;
            if (!in.str(raw)) {
                error = in.error;
                return false;
            }
            const std::size_t expected = storage->count() * storage->itemsize();
            if (raw.size() != expected) {
                error = "tensor payload size mismatch";
                return false;
            }
            if (expected != 0)
                std::memcpy(storage->bytes(), raw.data(), expected);
            value = value_owner(newtensorval(std::move(storage)));
            return true;
        }
        case value_tag::Error: {
            std::string kind;
            std::string message;
            std::string source;
            uint32_t line = 0;
            uint32_t column = 0;
            uint32_t frame_count = 0;
            if (!in.str(kind) || !in.str(message) || !in.str(source) ||
                !in.u32(line) || !in.u32(column) || !in.u32(frame_count)) {
                error = in.error;
                return false;
            }
            if (frame_count > 4096) {
                error = "error trace is too deep";
                return false;
            }
            std::vector<error_frame> trace;
            trace.reserve((size_t)frame_count);
            for (uint32_t i = 0; i < frame_count; ++i) {
                error_frame frame;
                uint32_t frame_line = 0;
                uint32_t frame_column = 0;
                if (!in.str(frame.source) || !in.str(frame.function) ||
                    !in.u32(frame_line) || !in.u32(frame_column)) {
                    error = in.error;
                    return false;
                }
                frame.line = (int)frame_line;
                frame.column = (int)frame_column;
                trace.push_back(std::move(frame));
            }
            struct value_t *created = newerrorval(kind, message);
            error_set_trace(created, source, (int)line, (int)column, trace);
            value = value_owner(created);
            return true;
        }
        case value_tag::Result: {
            uint8_t ok = 0;
            if (!in.u8(ok)) {
                error = in.error;
                return false;
            }
            value_owner nested;
            if (!read_value(in, nested, depth + 1, error))
                return false;
            struct value_t *raw = nested.release();
            value = value_owner(ok ? newresultok(raw)
                                   : newresulterr(raw));
            return true;
        }
        case value_tag::List: {
            uint8_t frozen = 0;
            uint32_t count = 0;
            if (!in.u8(frozen) || !in.count(count)) {
                error = in.error;
                return false;
            }
            struct list_value_t *list =
                frozen ? newtupleval() : newlistval();
            value = value_owner((struct value_t *)list);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner item;
                if (!read_value(in, item, depth + 1, error))
                    return false;
                list->payload->items.push_back(item.release());
            }
            return true;
        }
        case value_tag::Dict: {
            uint8_t namespace_flag = 0;
            uint32_t count = 0;
            if (!in.u8(namespace_flag) || !in.count(count)) {
                error = in.error;
                return false;
            }
            struct dict_value_t *dict = newdictval();
            value = value_owner((struct value_t *)dict);
            dict->payload->is_namespace = namespace_flag != 0;
            for (uint32_t i = 0; i < count; ++i) {
                value_owner key;
                value_owner item;
                if (!read_value(in, key, depth + 1, error) ||
                    !read_value(in, item, depth + 1, error)) {
                    return false;
                }
                dict_append_item(dict, key.release(), item.release());
            }
            return true;
        }
        case value_tag::Set: {
            uint32_t count = 0;
            if (!in.count(count)) {
                error = in.error;
                return false;
            }
            struct set_value_t *set = newsetval();
            value = value_owner((struct value_t *)set);
            std::shared_ptr<set_node> root = set->payload->root;
            std::shared_ptr<deque_payload> order = set->payload->order;
            std::size_t size = 0;
            for (uint32_t i = 0; i < count; ++i) {
                value_owner item;
                if (!read_value(in, item, depth + 1, error))
                    return false;
                bool added = false;
                root = set_insert(root, item.get(), added);
                if (added) {
                    order = deque_push_back_payload(order, item.get());
                    ++size;
                }
            }
            set->payload->root = std::move(root);
            set->payload->order = std::move(order);
            set->payload->size = size;
            return true;
        }
        case value_tag::Deque: {
            uint32_t count = 0;
            if (!in.count(count)) {
                error = in.error;
                return false;
            }
            struct deque_value_t *deque = newdequeval();
            value = value_owner((struct value_t *)deque);
            std::shared_ptr<deque_payload> payload = deque->payload;
            for (uint32_t i = 0; i < count; ++i) {
                value_owner item;
                if (!read_value(in, item, depth + 1, error))
                    return false;
                payload = deque_push_back_payload(payload, item.get());
            }
            deque->payload = std::move(payload);
            return true;
        }
        case value_tag::Builtin: {
            uint32_t functype = 0;
            if (!in.u32(functype)) {
                error = in.error;
                return false;
            }
            value = value_owner(newbuiltinval((int)functype));
            return true;
        }
        case value_tag::Struct: {
            std::string source;
            std::string name;
            uint32_t count = 0;
            if (!in.str(source) || !in.str(name) || !in.count(count)) {
                error = in.error;
                return false;
            }
            struct struct_def *def =
                structtype_find_struct(source.c_str(), name.c_str());
            if (!def) {
                error = "thread payload struct type is not registered: " +
                        source + "." + name;
                return false;
            }
            if (count != def->fields.size()) {
                error = "thread payload struct field count mismatch for " +
                        source + "." + name;
                return false;
            }
            std::shared_ptr<struct_payload> payload =
                std::make_shared<struct_payload>();
            payload->fields.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner field;
                if (!read_value(in, field, depth + 1, error))
                    return false;
                payload->fields.push_back(field.release());
            }
            std::vector<std::shared_ptr<const struct type_constraint>>
                instance_args;
            if (!read_instance(in, instance_args, error))
                return false;
            if (instance_args.size() > def->generic_params.size()) {
                error = "thread payload struct type has too many type "
                        "arguments: " + source + "." + name;
                return false;
            }
            value = value_owner(newstructval(def, std::move(payload)));
            if (!instance_args.empty())
                ((struct struct_value_t *)value.get())->instance =
                    structtype_intern_instance(def,
                                               std::move(instance_args));
            return true;
        }
        case value_tag::Enum: {
            std::string source;
            std::string name;
            uint32_t variant = 0;
            uint32_t count = 0;
            if (!in.str(source) || !in.str(name) || !in.u32(variant) ||
                !in.count(count)) {
                error = in.error;
                return false;
            }
            struct enum_def *def =
                structtype_find_enum(source.c_str(), name.c_str());
            if (!def) {
                error = "thread payload enum type is not registered: " +
                        source + "." + name;
                return false;
            }
            if (variant >= def->variants.size()) {
                error = "thread payload enum variant is out of range";
                return false;
            }
            if (count != def->variants[variant].fields.size()) {
                error = "thread payload enum field count mismatch for " +
                        source + "." + name;
                return false;
            }
            std::shared_ptr<struct_payload> payload =
                std::make_shared<struct_payload>();
            payload->fields.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner field;
                if (!read_value(in, field, depth + 1, error))
                    return false;
                payload->fields.push_back(field.release());
            }
            std::vector<std::shared_ptr<const struct type_constraint>>
                instance_args;
            if (!read_instance(in, instance_args, error))
                return false;
            if (instance_args.size() > def->generic_params.size()) {
                error = "thread payload enum type has too many type "
                        "arguments: " + source + "." + name;
                return false;
            }
            value = value_owner(newenumval(def, (int)variant,
                                           std::move(payload)));
            if (!instance_args.empty())
                ((struct enum_value_t *)value.get())->instance =
                    structtype_intern_instance(
                        static_cast<const struct type_def *>(def),
                        std::move(instance_args));
            return true;
        }
    }
    error = "invalid thread payload value tag";
    return false;
}

bool read_value(reader &in, value_owner &value, int depth,
                std::string &error) {
    return read_value_inner(in, value, depth, error);
}


} // namespace transfer_codec
} // namespace ski
