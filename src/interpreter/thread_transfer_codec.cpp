#include "thread_transfer_codec.h"

#include "refvalue.h"
#include "cycle.h"
#include "dict.h"
#include "static_type.h"
#include "structtype.h"
#include "symbol.h"
#include "tensor.h"
#include "type_text_parser.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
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

bool write_type_node(writer &out, const ski::typecheck::TypeNode *node) {
    if (!node) {
        out.u8(0);
        return true;
    }
    out.u8(1);
    out.u32((uint32_t)node->kind);
    out.str(node->name);
    out.str(node->source);
    out.u8(node->nullable ? 1 : 0);
    out.u32((uint32_t)node->optional_params);
    out.u8(node->variadic ? 1 : 0);
    out.u32((uint32_t)node->args.size());
    for (const ski::typecheck::TypeNode *arg : node->args)
        write_type_node(out, arg);
    return write_type_node(out, node->rest);
}

bool read_type_node(reader &in, const ski::typecheck::TypeNode *&node,
                    int depth) {
    node = nullptr;
    uint8_t present = 0;
    if (!in.u8(present))
        return false;
    if (!present)
        return true;
    if (depth > kMaxDepth)
        return false;
    uint32_t kind = 0;
    std::string name;
    std::string source;
    uint8_t nullable = 0;
    uint32_t optional_params = 0;
    uint8_t variadic = 0;
    uint32_t arg_count = 0;
    if (!in.u32(kind) || !in.str(name) || !in.str(source) ||
        !in.u8(nullable) || !in.u32(optional_params) ||
        !in.u8(variadic) || !in.count(arg_count) ||
        arg_count > kMaxTypeArguments)
        return false;
    std::vector<const ski::typecheck::TypeNode *> args;
    args.reserve(arg_count);
    for (uint32_t i = 0; i < arg_count; ++i) {
        const ski::typecheck::TypeNode *arg = nullptr;
        if (!read_type_node(in, arg, depth + 1))
            return false;
        args.push_back(arg);
    }
    const ski::typecheck::TypeNode *rest = nullptr;
    if (!read_type_node(in, rest, depth + 1))
        return false;
    node = ski::typecheck::type_intern(
        (enum type_constraint_kind)kind, name, source, nullable != 0, args,
        (int)optional_params, variadic != 0, rest);
    return true;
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
    /* Structured detail graph: every node keeps its kind, name and source,
     * so a decoded named type resolves against the same package as the
     * original instead of being rebuilt from display text. */
    const ski::typecheck::TypeNode *node = nullptr;
    if (type->detail)
        node = static_cast<const ski::typecheck::TypeNode *>(type->detail);
    else
        node = ski::typecheck::type_from_constraint(type);
    return write_type_node(out, node);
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
    uint8_t nullable = 0;
    uint32_t arity = 0;
    if (!in.u8(kind) || !in.str(name) || !in.str(source) ||
        !in.u8(nullable) || !in.u32(arity) || !in.str(display)) {
        error = in.error;
        return false;
    }
    const ski::typecheck::TypeNode *graph = nullptr;
    if (!read_type_node(in, graph, 0)) {
        error = in.error.empty() ? "invalid transferred type" : in.error;
        return false;
    }
    struct type_constraint *value =
        new_named_type_constraint(name.c_str(), source.c_str());
    value->kind = (enum type_constraint_kind)kind;
    value->nullable = nullable != 0;
    value->arity = (int)arity;
    value->display = nullptr;
    value->detail = nullptr;
    if (graph) {
        /* The interned graph outlives the constraint, so display may point
         * into it. */
        value->display = graph->display.c_str();
        value->detail = graph;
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
    Heap = 18,
    BackRef = 19,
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
bool read_value(reader &in, value_owner &value, int depth,
                std::string &error);

/* Snapshot values are value-semantics graphs, but immutable persistent
 * containers may share one payload through many paths (a DAG).  Memoize by
 * payload identity so encoding remains linear and decoding recreates the
 * intra-thread sharing instead of duplicating exponentially many copies. */
struct value_memo_key {
    const void *payload = nullptr;
    const void *aux = nullptr;
    uint8_t kind = 0;
    bool operator==(const value_memo_key &other) const {
        return payload == other.payload && aux == other.aux &&
               kind == other.kind;
    }
};

struct value_memo_key_hash {
    std::size_t operator()(const value_memo_key &key) const noexcept {
        const std::size_t first = std::hash<const void *>{}(key.payload);
        const std::size_t second = std::hash<const void *>{}(key.aux);
        const std::size_t third = std::hash<uint8_t>{}(key.kind);
        std::size_t hash = first ^ (second + 0x9e3779b97f4a7c15ull +
                                    (first << 6) + (first >> 2));
        return hash ^ (third + 0x9e3779b97f4a7c15ull + (hash << 6) +
                       (hash >> 2));
    }
};

value_memo_key value_memo_identity(const struct value_t *value) {
    if (!value)
        return value_memo_key();
    switch (value->type) {
        case T_list:
        case T_dict:
        case T_set:
        case T_deque:
        case T_heap:
            return value_memo_key{value_payload(value), nullptr,
                                  (uint8_t)value->type};
        case T_struct: {
            const struct struct_value_t *structure =
                (const struct struct_value_t *)value;
            return value_memo_key{structure->payload.get(),
                                  structure->instance,
                                  (uint8_t)value->type};
        }
        case T_enum: {
            const struct enum_value_t *enumeration =
                (const struct enum_value_t *)value;
            return value_memo_key{enumeration->payload.get(),
                                  enumeration->instance,
                                  (uint8_t)value->type};
        }
        case T_string: {
            const struct string_value_t *string =
                (const struct string_value_t *)value;
            if (string->storage)
                return value_memo_key{string->storage.get(),
                                      string->value,
                                      (uint8_t)value->type};
            return value_memo_key{value, nullptr, (uint8_t)value->type};
        }
        case T_bytes: {
            const struct bytes_value_t *bytes =
                (const struct bytes_value_t *)value;
            if (bytes->value.storage)
                return value_memo_key{bytes->value.storage.get(), nullptr,
                                      (uint8_t)value->type};
            return value_memo_key{value, nullptr, (uint8_t)value->type};
        }
        case T_tensor: {
            const struct tensor_value_t *tensor =
                (const struct tensor_value_t *)value;
            const tensor_storage_ptr &storage = tensor->value.read();
            if (storage)
                return value_memo_key{storage.get(), nullptr,
                                      (uint8_t)value->type};
            return value_memo_key{value, nullptr, (uint8_t)value->type};
        }
        default:
            return value_memo_key();
    }
}

struct value_write_memo {
    std::unordered_map<value_memo_key, uint32_t, value_memo_key_hash> seen;
    std::unordered_set<value_memo_key, value_memo_key_hash> active;
    uint32_t next_index = 0;
};

struct value_read_memo {
    std::vector<struct value_t *> values;
};

bool value_tag_is_memoized(value_tag tag) {
    return tag == value_tag::List || tag == value_tag::Dict ||
           tag == value_tag::Set || tag == value_tag::Deque ||
           tag == value_tag::Struct || tag == value_tag::Enum ||
           tag == value_tag::Heap || tag == value_tag::String ||
           tag == value_tag::Bytes || tag == value_tag::Tensor;
}

bool write_value_ctx(writer &out, const struct value_t *value, int depth,
                     std::string &error, value_write_memo &memo);
bool read_value_ctx(reader &in, value_owner &value, int depth,
                    std::string &error, value_read_memo &memo);
bool read_value_body(reader &in, value_tag tag, value_owner &value,
                     int depth, std::string &error, value_read_memo &memo);

bool validate_heap_comparator_proto_impl(
    const ski::bc::BytecodeIr &proto,
    std::unordered_set<const ski::bc::BytecodeIr *> &visited, int depth,
    std::string &error) {
    if (depth > kMaxDepth) {
        error = "heap comparator nesting is too deep";
        return false;
    }
    if (!visited.insert(&proto).second)
        return true;
    auto check_global = [&](const std::string &name) -> bool {
        if (name.empty() || name == "std")
            return true;
        error = "heap comparator references external global '" + name +
                "'; only parameters and std.* are available across threads";
        return false;
    };
    std::unordered_set<std::string> local_names;
    for (const std::string &name : proto.param_names)
        if (!name.empty())
            local_names.insert(name);
    for (const std::string &name : proto.upvalues)
        if (!name.empty())
            local_names.insert(name);
    for (const ski::bc::SlotDesc &slot : proto.slots)
        if (!slot.name.empty())
            local_names.insert(slot.name);
    if (proto.native_metadata_present) {
        for (const std::string &name : proto.native_global_names) {
            if (name.empty() || name == "std" || local_names.count(name))
                continue;
            if (!check_global(name))
                return false;
        }
    }
    auto check_name_ref = [&](const std::string &name) -> bool {
        if (name.empty() || name == "std" || local_names.count(name))
            return true;
        return check_global(name);
    };
    for (const ski::bc::Instr &ins : proto.code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::IncDecGlobal:
                if (ins.b < proto.consts.size()) {
                    const ski::bc::Constant &constant = proto.consts[ins.b];
                    if (constant.kind == ski::bc::ConstantKind::Name &&
                        !check_global(constant.name))
                        return false;
                }
                break;
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < proto.consts.size()) {
                    const ski::bc::Constant &constant = proto.consts[ins.b];
                    if (constant.kind == ski::bc::ConstantKind::Name &&
                        !check_name_ref(constant.name))
                        return false;
                }
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Global &&
            !check_global(index.base_name))
            return false;
        if (index.base_kind == ski::bc::IndexBaseKind::Name &&
            !check_name_ref(index.base_name))
            return false;
    }
    for (const ski::bc::ImportDesc &import : proto.imports) {
        if (!import.path.empty() && import.path != "std" &&
            import.path.rfind("std.", 0) != 0) {
            error = "heap comparator imports unsupported module '" +
                    import.path + "'; only std.* is available across threads";
            return false;
        }
    }
    if (!proto.packages.empty()) {
        error = "heap comparator cannot contain nested packages";
        return false;
    }
    for (const ski::bc::Constant &constant : proto.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function &&
            constant.function) {
            error = "heap comparator contains nested function definitions; "
                    "use a simple comparator expression";
            return false;
        }
    }
    for (const std::shared_ptr<const ski::bc::BytecodeIr> &defer :
         proto.defer_protos) {
        if (defer && !validate_heap_comparator_proto_impl(
                         *defer, visited, depth + 1, error))
            return false;
    }
    return true;
}

bool validate_heap_comparator_proto(const ski::bc::BytecodeIr &proto,
                                    std::string &error) {
    std::unordered_set<const ski::bc::BytecodeIr *> visited;
    return validate_heap_comparator_proto_impl(proto, visited, 0, error);
}

bool prepare_heap_comparator(const struct value_t *less,
                             ski::bc::BytecodeIrPtr &proto, std::string &error) {
    proto.reset();
    if (!less || less->type != T_func) {
        error = "heap comparator must be a function";
        return false;
    }
    const struct func_value_t *function = (const struct func_value_t *)less;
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
    std::string prepare_error;
    if (!ski_vm_prepare_thread_helper(const_cast<struct value_t *>(less),
                                      proto, prepare_error)) {
        error = prepare_error.empty() ? "cannot serialize heap comparator"
                                      : prepare_error;
        return false;
    }
    return validate_heap_comparator_proto(*proto, error);
}

bool validate_heap_comparator_value(const struct value_t *less,
                                    std::string &error) {
    ski::bc::BytecodeIrPtr proto;
    return prepare_heap_comparator(less, proto, error);
}

bool write_heap_comparator(writer &out, const struct value_t *less,
                           std::string &error) {
    const struct func_value_t *function =
        less && less->type == T_func
            ? (const struct func_value_t *)less
            : nullptr;
    ski::bc::BytecodeIrPtr proto;
    if (!prepare_heap_comparator(less, proto, error))
        return false;
    std::string proto_bytes;
    if (!ski_vm_encode_thread_proto_payload(*proto, proto_bytes, error))
        return false;
    out.str(function->def->code->name);
    out.str(proto_bytes);
    out.u8(proto->has_native_code_id ? 1 : 0);
    if (proto->has_native_code_id) {
        for (std::uint8_t byte : proto->native_code_id)
            out.u8(byte);
    }
    return true;
}

bool read_heap_comparator(reader &in, struct value_t *&less,
                          std::string &error) {
    less = nullptr;
    std::string name;
    std::string proto_bytes;
    if (!in.str(name) || !in.str(proto_bytes)) {
        error = in.error;
        return false;
    }
    std::shared_ptr<ski::bc::BytecodeIr> proto;
    if (!ski_vm_decode_thread_proto_payload(proto_bytes, proto, error))
        return false;
    std::uint8_t has_native_code_id = 0;
    if (!in.u8(has_native_code_id) || has_native_code_id > 1) {
        error = in.error.empty() ? "invalid heap comparator native code id"
                                 : in.error;
        return false;
    }
    if (has_native_code_id) {
        for (std::uint8_t &byte : proto->native_code_id) {
            if (!in.u8(byte)) {
                error = in.error;
                return false;
            }
        }
        proto->has_native_code_id = true;
    }
    for (const std::string &upvalue : proto->upvalues) {
        if (upvalue != "std") {
            error = "heap comparator captures an unsupported upvalue";
            return false;
        }
    }
    if (!validate_heap_comparator_proto(*proto, error))
        return false;
    std::shared_ptr<thread_transfer_function> function =
        std::make_shared<thread_transfer_function>();
    function->name = std::move(name);
    function->proto = std::move(proto);
    function->captures.assign(function->proto->upvalues.size(),
                              thread_transfer_value());
    thread_transfer_value value;
    value.kind = thread_transfer_value::Kind::Function;
    value.function = std::move(function);
    std::shared_ptr<thread_transfer_context> context =
        ski_vm_thread_transfer_context_create();
    struct value_t *raw = nullptr;
    if (!ski_vm_materialize_thread_value(context, value, raw, error))
        return false;
    less = raw;
    return true;
}

bool read_heap_value(reader &in, value_owner &value, int depth,
                     std::string &error, value_read_memo &memo) {
    struct value_t *less = nullptr;
    if (!read_heap_comparator(in, less, error)) {
        freeval(less);
        return false;
    }
    uint64_t logical_size = 0;
    uint32_t node_count = 0;
    uint32_t root_index = UINT32_MAX;
    if (!in.u64(logical_size) || !in.count(node_count) ||
        !in.u32(root_index)) {
        freeval(less);
        error = in.error;
        return false;
    }
    if (node_count == 0) {
        if (root_index != UINT32_MAX || logical_size != 0) {
            freeval(less);
            error = "invalid empty heap snapshot";
            return false;
        }
    } else if (root_index >= node_count) {
        freeval(less);
        error = "heap snapshot root is out of range";
        return false;
    }
    if (node_count > 0 && logical_size != (uint64_t)node_count) {
        freeval(less);
        error = "heap snapshot size mismatch";
        return false;
    }

    struct heap_value_t *heap = newheapval(less);
    value_owner heap_guard((struct value_t *)heap);
    std::vector<std::shared_ptr<heap_node>> nodes;
    nodes.reserve(node_count);
    std::vector<uint32_t> left_links;
    std::vector<uint32_t> right_links;
    std::vector<uint32_t> ranks;
    left_links.reserve(node_count);
    right_links.reserve(node_count);
    ranks.reserve(node_count);
    for (uint32_t i = 0; i < node_count; ++i) {
        value_owner item;
        uint32_t rank = 0;
        uint32_t left = UINT32_MAX;
        uint32_t right = UINT32_MAX;
        if (!read_value_ctx(in, item, depth + 1, error, memo))
            return false;
        if (!in.u32(rank) || !in.u32(left) || !in.u32(right)) {
            error = in.error;
            return false;
        }
        if ((left != UINT32_MAX && left >= node_count) ||
            (right != UINT32_MAX && right >= node_count)) {
            error = "heap snapshot child index is out of range";
            return false;
        }
        std::shared_ptr<heap_node> node = std::make_shared<heap_node>();
        node->value = item.release();
        node->rank = (int)rank;
        nodes.push_back(std::move(node));
        left_links.push_back(left);
        right_links.push_back(right);
        ranks.push_back(rank);
    }

    if (node_count > 0) {
        std::vector<uint8_t> state(node_count, 0);
        std::vector<std::pair<uint32_t, bool>> stack;
        stack.emplace_back(root_index, false);
        uint64_t reached = 0;
        while (!stack.empty()) {
            uint32_t index = stack.back().first;
            bool exiting = stack.back().second;
            stack.pop_back();
            if (exiting) {
                state[index] = 2;
                continue;
            }
            if (state[index] == 1) {
                error = "heap snapshot contains a cycle";
                return false;
            }
            if (state[index] == 2)
                continue;
            state[index] = 1;
            ++reached;
            stack.emplace_back(index, true);
            if (right_links[index] != UINT32_MAX)
                stack.emplace_back(right_links[index], false);
            if (left_links[index] != UINT32_MAX)
                stack.emplace_back(left_links[index], false);
        }
        if (reached != node_count) {
            error = "heap snapshot contains unreachable nodes";
            return false;
        }
    }

    for (uint32_t i = 0; i < node_count; ++i) {
        nodes[i]->rank = (int)ranks[i];
        if (left_links[i] != UINT32_MAX)
            nodes[i]->left = nodes[left_links[i]];
        if (right_links[i] != UINT32_MAX)
            nodes[i]->right = nodes[right_links[i]];
    }
    heap->payload->root =
        node_count ? nodes[root_index] : std::shared_ptr<heap_node>();
    heap->payload->size = (std::size_t)logical_size;
    value = std::move(heap_guard);
    return true;
}

bool write_value_body(writer &out, const struct value_t *value, int depth,
                      std::string &error, value_write_memo &memo) {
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
            out.u8(((const struct bytes_value_t *)value)->readonly ? 1 : 0);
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
                raw.assign(reinterpret_cast<const char *>(storage->host_bytes()),
                           bytes);
            out.str(raw);
            out.u8(((const struct tensor_value_t *)value)->readonly ? 1 : 0);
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
            return write_value_ctx(out, result->ok ? result->value
                                                   : result->error,
                                   depth + 1, error, memo);
        }
        case T_list: {
            const struct list_value_t *list =
                (const struct list_value_t *)value;
            out.u8((uint8_t)value_tag::List);
            out.u8((list->payload->frozen ? 1 : 0) |
                   (list->readonly ? 2 : 0));
            out.u32((uint32_t)list->payload->items.size());
            for (const struct value_t *item : list->payload->items) {
                if (!write_value_ctx(out, item, depth + 1, error, memo))
                    return false;
            }
            return true;
        }
        case T_dict: {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            out.u8((uint8_t)value_tag::Dict);
            out.u8((dict->payload->is_namespace ? 1 : 0) |
                   (dict->readonly ? 2 : 0));
            out.u32((uint32_t)dict->payload->items.size());
            for (const auto &item : dict->payload->items) {
                if (!write_value_ctx(out, item.first, depth + 1, error,
                                     memo) ||
                    !write_value_ctx(out, item.second, depth + 1, error,
                                     memo))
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
                if (!write_value_ctx(out, item, depth + 1, error, memo))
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
                if (!write_value_ctx(out, item, depth + 1, error, memo))
                    return false;
            }
            return true;
        }
        case T_builtin: {
            const struct builtin_value_t *builtin =
                (const struct builtin_value_t *)value;
            if (builtin->receiver) {
                error = "cannot transfer a bound builtin method";
                return false;
            }
            out.u8((uint8_t)value_tag::Builtin);
            out.u32((uint32_t)builtin->functype);
            return true;
        }
        case T_heap: {
            const struct heap_value_t *heap =
                (const struct heap_value_t *)value;
            if (!heap->payload) {
                error = "invalid heap value";
                return false;
            }
            out.u8((uint8_t)value_tag::Heap);
            if (!write_heap_comparator(out, heap->payload->less, error))
                return false;
            out.u64((uint64_t)heap->payload->size);
            std::vector<const heap_node *> order;
            std::unordered_map<const heap_node *, uint32_t> ids;
            if (heap->payload->root) {
                ids.emplace(heap->payload->root.get(), 0);
                order.push_back(heap->payload->root.get());
            }
            for (size_t i = 0; i < order.size(); ++i) {
                const heap_node *node = order[i];
                if (order.size() > kCodecMaxCount) {
                    error = "heap snapshot has too many nodes";
                    return false;
                }
                if (node->left) {
                    auto inserted = ids.emplace(
                        node->left.get(), (uint32_t)order.size());
                    if (inserted.second)
                        order.push_back(node->left.get());
                }
                if (node->right) {
                    auto inserted = ids.emplace(
                        node->right.get(), (uint32_t)order.size());
                    if (inserted.second)
                        order.push_back(node->right.get());
                }
            }
            out.u32((uint32_t)order.size());
            uint32_t root_index =
                heap->payload->root ? ids[heap->payload->root.get()]
                                    : UINT32_MAX;
            out.u32(root_index);
            for (const heap_node *node : order) {
                if (!write_value_ctx(out, node->value, depth + 1, error,
                                     memo))
                    return false;
                out.u32((uint32_t)node->rank);
                uint32_t left = UINT32_MAX;
                uint32_t right = UINT32_MAX;
                if (node->left)
                    left = ids[node->left.get()];
                if (node->right)
                    right = ids[node->right.get()];
                out.u32(left);
                out.u32(right);
            }
            return true;
        }
        case T_struct: {
            const struct struct_value_t *structure =
                (const struct struct_value_t *)value;
            out.u8((uint8_t)value_tag::Struct);
            out.str(structure->def ? structure->def->source : "");
            out.str(structure->def ? structure->def->name : "");
            out.u8(structure->readonly ? 1 : 0);
            out.u32((uint32_t)structure->payload->fields.size());
            for (const struct value_t *field : structure->payload->fields) {
                if (!write_value_ctx(out, field, depth + 1, error, memo))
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
                if (!write_value_ctx(out, field, depth + 1, error, memo))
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

bool write_value_ctx(writer &out, const struct value_t *value, int depth,
                     std::string &error, value_write_memo &memo) {
    if (!value) {
        error = "cannot serialize a null value pointer";
        return false;
    }
    if (depth > kMaxDepth) {
        error = "thread payload value nesting is too deep";
        return false;
    }
    const value_memo_key identity = value_memo_identity(value);
    if (identity.payload) {
        auto found = memo.seen.find(identity);
        if (found != memo.seen.end()) {
            if (memo.active.count(identity)) {
                error = "thread payload contains a cycle";
                return false;
            }
            out.u8((uint8_t)value_tag::BackRef);
            out.u32(found->second);
            out.u8(value_is_readonly(value) ? 1 : 0);
            return true;
        }
        if (memo.next_index == UINT32_MAX) {
            error = "thread payload has too many values";
            return false;
        }
        memo.seen.emplace(identity, memo.next_index++);
        memo.active.insert(identity);
        const bool ok = write_value_body(out, value, depth, error, memo);
        memo.active.erase(identity);
        return ok;
    }
    return write_value_body(out, value, depth, error, memo);
}

bool write_value(writer &out, const struct value_t *value, int depth,
                 std::string &error) {
    value_write_memo memo;
    return write_value_ctx(out, value, depth, error, memo);
}

bool read_value(reader &in, value_owner &value, int depth,
                std::string &error);

bool read_value_body(reader &in, value_tag tag, value_owner &value,
                     int depth, std::string &error, value_read_memo &memo) {
    switch (tag) {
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
            uint8_t readonly = 0;
            if (!in.str(raw) || !in.u8(readonly)) {
                error = in.error;
                return false;
            }
            value = value_owner(newbytesval(std::move(raw)));
            if (readonly)
                value_set_readonly(value.get(), true);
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
            uint8_t readonly = 0;
            if (!in.str(raw) || !in.u8(readonly)) {
                error = in.error;
                return false;
            }
            const std::size_t expected = storage->count() * storage->itemsize();
            if (raw.size() != expected) {
                error = "tensor payload size mismatch";
                return false;
            }
            if (expected != 0)
                std::memcpy(storage->host_bytes(), raw.data(), expected);
            value = value_owner(newtensorval(std::move(storage)));
            if (readonly)
                value_set_readonly(value.get(), true);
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
            if (!read_value_ctx(in, nested, depth + 1, error, memo))
                return false;
            struct value_t *raw = nested.release();
            value = value_owner(ok ? newresultok(raw)
                                   : newresulterr(raw));
            return true;
        }
        case value_tag::List: {
            uint8_t flags = 0;
            uint32_t count = 0;
            if (!in.u8(flags) || !in.count(count)) {
                error = in.error;
                return false;
            }
            if (flags & ~3u) {
                error = "invalid list payload flags";
                return false;
            }
            const bool frozen = (flags & 1u) != 0;
            const bool readonly = (flags & 2u) != 0;
            struct list_value_t *list =
                frozen ? newtupleval() : newlistval();
            value = value_owner((struct value_t *)list);
            if (readonly)
                value_set_readonly(value.get(), true);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner item;
                if (!read_value_ctx(in, item, depth + 1, error, memo))
                    return false;
                list->payload->items.push_back(item.release());
            }
            return true;
        }
        case value_tag::Dict: {
            uint8_t flags = 0;
            uint32_t count = 0;
            if (!in.u8(flags) || !in.count(count)) {
                error = in.error;
                return false;
            }
            if (flags & ~3u) {
                error = "invalid dict payload flags";
                return false;
            }
            struct dict_value_t *dict = newdictval();
            value = value_owner((struct value_t *)dict);
            dict->payload->is_namespace = (flags & 1u) != 0;
            if (flags & 2u)
                value_set_readonly(value.get(), true);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner key;
                value_owner item;
                if (!read_value_ctx(in, key, depth + 1, error, memo) ||
                    !read_value_ctx(in, item, depth + 1, error, memo)) {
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
                if (!read_value_ctx(in, item, depth + 1, error, memo))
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
                if (!read_value_ctx(in, item, depth + 1, error, memo))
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
        case value_tag::Heap:
            return read_heap_value(in, value, depth, error, memo);
        case value_tag::BackRef:
            error = "unexpected thread payload backreference";
            return false;
        case value_tag::Struct: {
            std::string source;
            std::string name;
            uint8_t readonly = 0;
            uint32_t count = 0;
            if (!in.str(source) || !in.str(name) || !in.u8(readonly) ||
                !in.count(count)) {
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
                make_struct_payload();
            payload->fields.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner field;
                if (!read_value_ctx(in, field, depth + 1, error, memo))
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
            if (readonly)
                value_set_readonly(value.get(), true);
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
                make_struct_payload();
            payload->fields.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                value_owner field;
                if (!read_value_ctx(in, field, depth + 1, error, memo))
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

bool read_value_ctx(reader &in, value_owner &value, int depth,
                    std::string &error, value_read_memo &memo) {
    if (depth > kMaxDepth) {
        error = "thread payload value nesting is too deep";
        return false;
    }
    uint8_t raw_tag = 0;
    if (!in.u8(raw_tag)) {
        error = in.error;
        return false;
    }
    const value_tag tag = (value_tag)raw_tag;
    if (tag == value_tag::BackRef) {
        uint32_t index = 0;
        uint8_t flags = 0;
        if (!in.u32(index) || !in.u8(flags)) {
            error = in.error;
            return false;
        }
        if (flags & ~1u) {
            error = "invalid thread payload backreference flags";
            return false;
        }
        if (index >= memo.values.size() || !memo.values[index]) {
            error = "invalid thread payload backreference";
            return false;
        }
        struct value_t *copy = dupval(memo.values[index]);
        if (!copy) {
            error = "cannot copy backreferenced thread payload value";
            return false;
        }
        value_set_readonly(copy, (flags & 1u) != 0);
        value = value_owner(copy);
        return true;
    }
    if ((uint8_t)tag > (uint8_t)value_tag::Heap) {
        error = "invalid thread payload value tag";
        return false;
    }
    const bool memoized = value_tag_is_memoized(tag);
    const std::size_t slot =
        memoized ? memo.values.size() : (std::size_t)0;
    if (memoized)
        memo.values.push_back(nullptr);
    const bool ok = read_value_body(in, tag, value, depth, error, memo);
    if (ok && memoized)
        memo.values[slot] = value.get();
    return ok;
}

bool read_value(reader &in, value_owner &value, int depth,
                std::string &error) {
    value_read_memo memo;
    return read_value_ctx(in, value, depth, error, memo);
}


} // namespace transfer_codec
} // namespace ski
