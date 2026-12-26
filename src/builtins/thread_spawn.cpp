#include "thread_channel.h"
#include "thread_channel_internal.h"
#include "thread_locked.h"
#include "thread_transfer_codec.h"

#include "builtin_ids.h"
#include "builtins.h"
#include "capability_handle.h"
#include "cycle.h"
#include "dict.h"
#include "error_report.h"
#include "eval.h"
#include "image_store.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc.h"
#include "gc_roots.h"
#include "native_async.h"
#include "native_provider.h"
#include "os_info_builtin.h"
#include "package.h"
#include "parser_lock.h"
#include "path.h"
#include "platform.h"
#include "refvalue.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "std_namespace.h"
#include "structtype.h"
#include "symbol.h"
#include "task.h"
#include "vm.h"
#include "vm_internal.h"
#include "ipc_native_protocol.h"
#ifdef SKI_ENABLE_FFI
#include "ffi_module.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fcntl.h>
#include <limits>
#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#endif
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace thread_internal {

struct thread_state : std::enable_shared_from_this<thread_state> {
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool startup_done = false;
    std::string startup_error;
    bool done = false;
    bool detached = false;
    bool joined = false;
    bool canceled = false;
    long long id = 0;
    struct value_t *result = nullptr;
    std::shared_ptr<thread_endpoint_state> channel;
    /* Keep the injected child endpoint alive while Message.handles only
     * carries a weak capability id. */
    std::shared_ptr<thread_endpoint_state> channel_peer;
    /* Keeps a File-backed native provider/image alive while the worker
     * thread executes a native IPC entry. */
    std::shared_ptr<void> native_provider_session;

    ~thread_state() {
        if (thread.joinable())
            thread.detach();
        freeval(result);
        result = nullptr;
    }
};

static bool prepare_message_methods(const std::shared_ptr<message_state> &state) {
    if (!state)
        return false;
    struct value_t *payload = nullptr;
    std::string error;
    if (!decode_message_payload(state, payload, error))
        return false;
    bool ok = ski_vm_prepare_value_methods(payload);
    freeval(payload);
    return ok;
}

extern const struct native_type kThreadType;

std::atomic<long long> next_thread_id{1};

struct value_t *new_thread_value(std::shared_ptr<thread_state> state) {
    return newuserdataval(&kThreadType, std::move(state));
}

struct value_t *thread_ok_envelope(struct value_t *value) {
    struct value_t *envelope = (struct value_t *)newdictval();
    struct dict_value_t *dict = (struct dict_value_t *)envelope;
    dict_append_item(dict, newstrval("ok"), newboolval(true));
    dict_append_item(dict, newstrval("value"), value ? value : newnull());
    return envelope;
}

struct value_t *thread_error_envelope(struct value_t *error) {
    struct value_t *envelope = (struct value_t *)newdictval();
    struct dict_value_t *dict = (struct dict_value_t *)envelope;
    dict_append_item(dict, newstrval("ok"), newboolval(false));
    dict_append_item(dict, newstrval("error"),
                     error ? error : newerrorval("thread", "thread failed"));
    return envelope;
}

static void collect_upvalue_use(const ski::bc::BytecodeIr &proto,
                                std::vector<bool> &used) {
    if (proto.native_metadata_present &&
        proto.native_upvalue_used.size() == used.size()) {
        for (std::size_t i = 0; i < used.size(); ++i)
            used[i] = proto.native_upvalue_used[i] != 0;
        return;
    }
    for (const ski::bc::Instr &ins : proto.code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue:
            case ski::bc::Op::IncDecUpvalue:
                if (ins.b < used.size())
                    used[ins.b] = true;
                break;
            default:
                break;
        }
    }
    std::unordered_map<std::string, std::size_t> by_name;
    for (std::size_t i = 0; i < proto.upvalues.size(); ++i)
        by_name.emplace(proto.upvalues[i], i);
    auto note_name = [&](const std::string &name) {
        auto it = by_name.find(name);
        if (it != by_name.end())
            used[it->second] = true;
    };
    /*
     * A nested closure may be the only user of an upvalue.  The enclosing
     * bytecode still has to transfer it so the closure can capture it.
     */
    for (const ski::bc::Constant &constant : proto.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        std::vector<std::string> nested_names;
        ski_vm_collect_nested_upvalue_names(constant.function, nested_names);
        for (const std::string &name : nested_names)
            note_name(name);
    }
    for (const ski::bc::Instr &ins : proto.code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < proto.consts.size()) {
                    const ski::bc::Constant &constant = proto.consts[ins.b];
                    if (constant.kind == ski::bc::ConstantKind::Name)
                        note_name(constant.name);
                }
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < used.size())
            used[index.base_index] = true;
        else if (index.base_kind == ski::bc::IndexBaseKind::Name)
            note_name(index.base_name);
    }
}

static void collect_global_names(const ski::bc::BytecodeIr &proto,
                                 std::vector<std::string> &names) {
    std::unordered_set<std::string> seen;
    auto note = [&](const std::string &name) {
        if (name.empty() || name == "std")
            return;
        if (seen.insert(name).second)
            names.push_back(name);
    };
    if (proto.native_metadata_present) {
        for (const std::string &name : proto.native_global_names)
            note(name);
        return;
    }
    auto is_upvalue_name = [&](const std::string &name) {
        for (const std::string &upvalue : proto.upvalues) {
            if (upvalue == name)
                return true;
        }
        return false;
    };
    for (const ski::bc::Instr &ins : proto.code) {
        switch ((ski::bc::Op)ins.op) {
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::IncDecGlobal:
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < proto.consts.size()) {
                    const ski::bc::Constant &constant = proto.consts[ins.b];
                    if (constant.kind == ski::bc::ConstantKind::Name &&
                        !is_upvalue_name(constant.name))
                        note(constant.name);
                }
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Global)
            note(index.base_name);
    }
}

struct thread_value_deleter {
    void operator()(struct value_t *value) const { freeval(value); }
};

bool contains_transfer_special(
    const struct value_t *value,
    std::unordered_set<const void *> &visiting,
    std::unordered_map<const void *, bool> &memo, int depth = 0) {
    if (!value || depth > 64)
        return false;
    switch (value->type) {
    case T_heap:
    case T_func:
    case T_native:
    case T_userdata:
        return true;
    default:
        break;
    }
    const void *identity = value_payload(value);
    if (identity) {
        auto found = memo.find(identity);
        if (found != memo.end())
            return found->second;
        if (!visiting.insert(identity).second)
            return false;
    }
    bool result = false;
    switch (value->type) {
    case T_dict: {
        const struct dict_value_t *dict =
            (const struct dict_value_t *)value;
        if (dict->payload && dict->payload->is_namespace) {
            result = true;
            break;
        }
        for (const auto &entry : dict->payload->items) {
            if (contains_transfer_special(entry.first, visiting, memo,
                                          depth + 1) ||
                contains_transfer_special(entry.second, visiting, memo,
                                          depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    case T_list: {
        const struct list_value_t *list =
            (const struct list_value_t *)value;
        for (const struct value_t *item : list->payload->items) {
            if (contains_transfer_special(item, visiting, memo, depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    case T_deque: {
        const struct deque_value_t *deque =
            (const struct deque_value_t *)value;
        std::vector<struct value_t *> items;
        deque_items_in_order(deque->payload.get(), items);
        for (struct value_t *item : items) {
            if (contains_transfer_special(item, visiting, memo, depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    case T_set: {
        const struct set_value_t *set = (const struct set_value_t *)value;
        std::vector<struct value_t *> keys;
        set_values_in_order(set->payload.get(), keys);
        for (struct value_t *key : keys) {
            if (contains_transfer_special(key, visiting, memo, depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    case T_result: {
        const struct result_value_t *result_value =
            (const struct result_value_t *)value;
        result = contains_transfer_special(
            result_value->ok ? result_value->value : result_value->error,
            visiting, memo, depth + 1);
        break;
    }
    case T_struct: {
        const struct struct_value_t *structure =
            (const struct struct_value_t *)value;
        for (const struct value_t *field : structure->payload->fields) {
            if (contains_transfer_special(field, visiting, memo, depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    case T_enum: {
        const struct enum_value_t *enumeration =
            (const struct enum_value_t *)value;
        for (const struct value_t *field : enumeration->payload->fields) {
            if (contains_transfer_special(field, visiting, memo, depth + 1)) {
                result = true;
                break;
            }
        }
        break;
    }
    default:
        break;
    }
    if (identity) {
        visiting.erase(identity);
        memo.emplace(identity, result);
    }
    return result;
}

struct thread_payload_builder {
    std::unordered_map<const function_def *,
                       std::shared_ptr<thread_transfer_function>>
        functions;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<thread_transfer_module> modules;
    std::unordered_set<std::string> global_names;
    std::unordered_set<std::string> module_keys;
    std::unordered_set<const void *> namespace_visiting;
    std::unordered_set<const void *> container_visiting;
    std::unordered_map<const void *, bool> special_memo;
    std::unordered_map<const void *, std::shared_ptr<thread_transfer_container>>
        container_cache;
    std::string error;

    bool transfer_value(struct value_t *value, const char *what,
                        thread_transfer_value &out) {
        out = thread_transfer_value();
        if (!value) {
            out.kind = thread_transfer_value::Kind::Null;
            return true;
        }
        if (value->type == T_dict) {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            if (dict->payload && dict->payload->is_namespace)
                return transfer_namespace(value, what, out);
        }
        if (value->type == T_heap)
            return transfer_heap(value, out);
        if (value->type == T_func)
            return transfer_function(value, what, out);
        if (value->type == T_builtin) {
            out.kind = thread_transfer_value::Kind::Data;
            out.data = std::shared_ptr<struct value_t>(
                dupval(value), thread_value_deleter());
            return true;
        }
        if (value->type == T_userdata && is_ref_like_value(value)) {
            error = std::string(what ? what : "value") +
                    " contains a ref or weak handle; " +
                    ref_transfer_guidance();
            return false;
        }
        if (value->type == T_userdata) {
            std::shared_ptr<void> capability;
            std::shared_ptr<thread_endpoint_state> endpoint;
            uint64_t endpoint_id = 0;
            if (shared_state_from_value(value, capability) ||
                locked_state_from_value(value, capability) ||
                endpoint_handle_id(value, endpoint_id) ||
                get_endpoint_state(value, endpoint)) {
                error = std::string(what ? what : "value") +
                        " is a thread capability handle; pass Shared, "
                        "Locked and endpoint handles through "
                        "Message.handles";
                return false;
            }
        }
        {
            std::unordered_set<const void *> special_visiting;
            if (contains_transfer_special(value, special_visiting,
                                          special_memo)) {
                if (value->type == T_list || value->type == T_dict ||
                    value->type == T_set || value->type == T_deque)
                    return transfer_container(value, out);
                error = std::string(what ? what : "value") +
                        " contains a heap/function but is not a container";
                return false;
            }
        }
        std::unordered_set<const void *> visiting;
        std::string copy_error;
        struct value_t *copy =
            copy_data_value(value, visiting, copy_error);
        if (!copy) {
            if (value->type == T_list || value->type == T_dict ||
                value->type == T_set || value->type == T_deque)
                return transfer_container(value, out);
            error = std::string(what ? what : "value") + ": " + copy_error;
            return false;
        }
        out.kind = thread_transfer_value::Kind::Data;
        out.data = std::shared_ptr<struct value_t>(copy, thread_value_deleter());
        return true;
    }

    bool transfer_container(struct value_t *value,
                            thread_transfer_value &out) {
        const void *identity = value_payload(value);
        if (identity && container_visiting.count(identity)) {
            error = "cyclic container";
            return false;
        }
        if (identity) {
            auto cached = container_cache.find(identity);
            if (cached != container_cache.end()) {
                out = thread_transfer_value();
                out.kind = thread_transfer_value::Kind::Container;
                out.container = cached->second;
                return true;
            }
            container_visiting.insert(identity);
        }
        std::shared_ptr<thread_transfer_container> container =
            std::make_shared<thread_transfer_container>();
        bool ok = true;
        switch (value->type) {
        case T_list: {
            container->kind = thread_transfer_container::Kind::List;
            const struct list_value_t *list =
                (const struct list_value_t *)value;
            for (struct value_t *item : list->payload->items) {
                thread_transfer_value transfer;
                if (!transfer_value(item, "list item", transfer)) {
                    ok = false;
                    break;
                }
                container->items.push_back(std::move(transfer));
            }
            break;
        }
        case T_dict: {
            container->kind = thread_transfer_container::Kind::Dict;
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            for (const auto &entry : dict->payload->items) {
                thread_transfer_value key;
                if (!transfer_value(entry.first, "dict key", key)) {
                    ok = false;
                    break;
                }
                thread_transfer_value item;
                if (!transfer_value(entry.second, "dict value", item)) {
                    ok = false;
                    break;
                }
                container->entries.emplace_back(std::move(key),
                                                std::move(item));
            }
            break;
        }
        case T_set: {
            container->kind = thread_transfer_container::Kind::Set;
            const struct set_value_t *set =
                (const struct set_value_t *)value;
            std::vector<struct value_t *> keys;
            set_values_in_order(set->payload.get(), keys);
            for (struct value_t *key : keys) {
                thread_transfer_value transfer;
                if (!transfer_value(key, "set value", transfer)) {
                    ok = false;
                    break;
                }
                container->items.push_back(std::move(transfer));
            }
            break;
        }
        case T_deque: {
            container->kind = thread_transfer_container::Kind::Deque;
            const struct deque_value_t *deque =
                (const struct deque_value_t *)value;
            std::vector<struct value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            for (struct value_t *item : items) {
                thread_transfer_value transfer;
                if (!transfer_value(item, "deque item", transfer)) {
                    ok = false;
                    break;
                }
                container->items.push_back(std::move(transfer));
            }
            break;
        }
        default:
            error = std::string("cannot transfer container ") +
                    typename_of(value);
            ok = false;
            break;
        }
        if (identity)
            container_visiting.erase(identity);
        if (!ok)
            return false;
        if (identity)
            container_cache.emplace(identity, container);
        out = thread_transfer_value();
        out.kind = thread_transfer_value::Kind::Container;
        out.container = std::move(container);
        return true;
    }

    bool transfer_namespace(struct value_t *value, const char *what,
                            thread_transfer_value &out) {
        struct dict_value_t *dict = (struct dict_value_t *)value;
        const void *identity = dict->payload.get();
        if (!namespace_visiting.insert(identity).second) {
            error = std::string("cyclic module namespace") +
                    (what && *what ? std::string(": ") + what : "");
            return false;
        }
        out = thread_transfer_value();
        out.kind = thread_transfer_value::Kind::Namespace;
        bool ok = true;
        for (const auto &item : dict->payload->items) {
            if (!item.first || item.first->type != T_string)
                continue;
            std::string name =
                ((const struct string_value_t *)item.first)->value;
            std::string what = "module export " + name;
            thread_transfer_value field;
            if (!transfer_value(item.second, what.c_str(), field)) {
                ok = false;
                break;
            }
            thread_transfer_field field_item;
            field_item.name = std::move(name);
            field_item.value =
                std::make_shared<thread_transfer_value>(std::move(field));
            out.fields.push_back(std::move(field_item));
        }
        namespace_visiting.erase(identity);
        return ok;
    }

    bool transfer_heap(struct value_t *value,
                       thread_transfer_value &out) {
        const struct heap_value_t *heap =
            (const struct heap_value_t *)value;
        if (!heap->payload) {
            error = "invalid heap value";
            return false;
        }
        std::shared_ptr<thread_transfer_heap> payload =
            std::make_shared<thread_transfer_heap>();
        if (!transfer_value(heap->payload->less, "heap comparator",
                            payload->less))
            return false;
        payload->size = heap->payload->size;

        std::unordered_map<const void *, uint32_t> ids;
        std::vector<const struct heap_node *> order;
        auto collect = [&](auto &&self,
                           const std::shared_ptr<heap_node> &node) -> bool {
            if (!node || ids.count(node.get()))
                return true;
            ids.emplace(node.get(), (uint32_t)order.size());
            order.push_back(node.get());
            return self(self, node->left) && self(self, node->right);
        };
        if (!collect(collect, heap->payload->root))
            return false;
        payload->nodes.reserve(order.size());
        for (const struct heap_node *node : order) {
            thread_transfer_heap_node record;
            record.rank = (uint32_t)node->rank;
            if (!transfer_value(node->value, "heap value", record.value))
                return false;
            auto left = ids.find(node->left.get());
            if (left != ids.end())
                record.left = left->second;
            auto right = ids.find(node->right.get());
            if (right != ids.end())
                record.right = right->second;
            payload->nodes.push_back(std::move(record));
        }
        if (heap->payload->root) {
            auto root = ids.find(heap->payload->root.get());
            if (root == ids.end()) {
                error = "invalid heap root";
                return false;
            }
            payload->root = root->second;
        }
        out = thread_transfer_value();
        out.kind = thread_transfer_value::Kind::Heap;
        out.heap = std::move(payload);
        return true;
    }

    bool transfer_function(struct value_t *value, const char *what,
                           thread_transfer_value &out) {
        const func_value_t *function = (const func_value_t *)value;
        if (!function->def || !function->def->code) {
            error = "function value has no function code";
            return false;
        }
        const ski::intrusive_ptr<function_def> &def = function->def;
        auto existing = functions.find(def.get());
        if (existing != functions.end()) {
            out.kind = thread_transfer_value::Kind::Function;
            out.function = existing->second;
            return true;
        }
        if (!ski_vm_native_ipc_available()) {
            for (struct symlist *param = def->code->sl; param;
                 param = param->next) {
                if (param->has_pattern) {
                    error = "cannot transfer a function with pattern "
                            "parameters";
                    return false;
                }
            }
        }
        ski::bc::BytecodeIrPtr proto;
        std::string prepare_error;
        if (!ski_vm_prepare_thread_helper(value, proto, prepare_error)) {
            error = prepare_error;
            return false;
        }
        std::shared_ptr<thread_transfer_function> payload =
            std::make_shared<thread_transfer_function>();
        payload->name = def->code->name;
        payload->proto = std::move(proto);
        payload->upvalue_slots = def->code->upvalue_slots;
        copy_pattern_metadata(payload, def->code.get());
        if (!ski_vm_prepare_function_defaults(def, payload, prepare_error)) {
            error = std::string(what ? what : "function") + ": " +
                    prepare_error;
            return false;
        }
        functions.emplace(def.get(), payload);
        out.kind = thread_transfer_value::Kind::Function;
        out.function = payload;
        if (!fill_captures(payload, def))
            return false;
        if (!collect_globals(payload, def))
            return false;
        return collect_imports(payload);
    }

    bool fill_captures(
        const std::shared_ptr<thread_transfer_function> &payload,
        const ski::intrusive_ptr<function_def> &def) {
        const ski::bc::BytecodeIr &proto = *payload->proto;
        std::vector<bool> used(proto.upvalues.size(), false);
        collect_upvalue_use(proto, used);
        payload->captures.assign(proto.upvalues.size(),
                                 thread_transfer_value());
        for (std::size_t i = 0; i < used.size(); ++i) {
            if (!used[i])
                continue;
            struct value_t *captured = nullptr;
            if (i < def->upvalues.size()) {
                const ski::intrusive_ptr<upvalue_cell> &cell = def->upvalues[i];
                if (cell)
                    captured = cell->slot ? *cell->slot : cell->value;
            }
            if (!captured && def->closure) {
                std::string_view name(proto.upvalues[i]);
                for (scope_t *scope = def->closure.get();
                     scope && !scope->is_global; scope = scope->parent.get()) {
                    struct symbol *sym = scope->syms.find(name);
                    if (sym) {
                        captured = sym->val;
                        break;
                    }
                }
            }
            std::string what = "captured " + proto.upvalues[i];
            if (proto.upvalues[i] == "std")
                continue;
            if (!transfer_value(captured, what.c_str(), payload->captures[i]))
                return false;
        }
        return true;
    }

    bool collect_globals(
        const std::shared_ptr<thread_transfer_function> &payload,
        const ski::intrusive_ptr<function_def> &def = nullptr) {
        std::vector<std::string> names;
        collect_global_names(*payload->proto, names);
        for (const std::string &name : names) {
            if (!global_names.insert(name).second)
                continue;
            struct value_t *value = lookup_global_symbol(name.c_str());
            if (!value && def && def->closure) {
                for (scope_t *scope = def->closure.get();
                     scope && !scope->is_global;
                     scope = scope->parent.get()) {
                    if (struct symbol *sym = scope->syms.find(name.c_str())) {
                        value = sym->val;
                        break;
                    }
                }
            }
            if (!value)
                continue;
            std::string what = "global " + name;
            thread_transfer_value transfer;
            if (!transfer_value(value, what.c_str(), transfer))
                return false;
            globals.emplace_back(name, std::move(transfer));
        }
        return true;
    }

    bool collect_imports(
        const std::shared_ptr<thread_transfer_function> &payload) {
        for (const ski::bc::ImportDesc &import : payload->proto->imports) {
            if (import.path.empty() || import.path == "std")
                continue;
            std::string key;
            std::string import_error;
            if (!package_import_cache_key(
                    import.path.c_str(),
                    import.base.empty() ? nullptr : import.base.c_str(), key,
                    import_error)) {
                error = "import " + import.path + ": " + import_error;
                return false;
            }
            if (!module_keys.insert(key).second)
                continue;
            struct value_t *namespace_value =
                package_import(import.path.c_str(),
                               import.base.empty() ? nullptr
                                                   : import.base.c_str(),
                               nullptr, import_error);
            if (!namespace_value) {
                error = "import " + import.path + ": " + import_error;
                return false;
            }
            std::string what = "module " + import.path;
            thread_transfer_value transfer;
            bool ok =
                transfer_value(namespace_value, what.c_str(), transfer);
            freeval(namespace_value);
            if (!ok)
                return false;
            thread_transfer_module module;
            module.key = std::move(key);
            module.path = import.path;
            module.base = import.base;
            module.value = std::move(transfer);
            modules.push_back(std::move(module));
        }
        return true;
    }

    void copy_pattern_metadata(
        const std::shared_ptr<thread_transfer_function> &payload,
        const function_code *code) {
        if (!payload || !code)
            return;
        ski::bc::BytecodeIrPtr pattern_proto;
        std::vector<std::uint32_t> pattern_roots;
        if (ski_vm_cached_param_pattern_proto(code, pattern_proto,
                                              pattern_roots)) {
            payload->pattern_proto = std::move(pattern_proto);
            payload->pattern_roots = std::move(pattern_roots);
        }
    }

    bool build_entry(
        struct value_t *entry,
        std::shared_ptr<thread_transfer_function> &payload,
        std::vector<std::pair<std::string, thread_transfer_value>> &out,
        std::vector<thread_transfer_module> &out_modules) {
        ski::bc::BytecodeIrPtr proto;
        if (!ski_vm_prepare_thread_proto(entry, proto, error))
            return false;
        const func_value_t *function = (const func_value_t *)entry;
        const ski::intrusive_ptr<function_def> &def = function->def;
        payload = std::make_shared<thread_transfer_function>();
        payload->name = def->code->name;
        payload->proto = std::move(proto);
        payload->upvalue_slots = def->code->upvalue_slots;
        copy_pattern_metadata(payload, def->code.get());
        if (!ski_vm_prepare_function_defaults(def, payload, error))
            return false;
        functions.emplace(def.get(), payload);
        if (!fill_captures(payload, def))
            return false;
        if (!collect_globals(payload, def))
            return false;
        if (!collect_imports(payload))
            return false;
        out = std::move(globals);
        out_modules = std::move(modules);
        return true;
    }
};

void thread_proto_entry_main(
    std::shared_ptr<thread_state> state,
    std::shared_ptr<thread_transfer_function> entry,
    std::vector<std::pair<std::string, thread_transfer_value>> globals,
    std::vector<thread_transfer_module> modules,
    std::vector<thread_transfer_type> types,
    struct value_t *argument,
    std::shared_ptr<const thread_env_snapshot> env_snapshot,
    native_ipc_thread_env native_env,
    exec_cancel_token *cancel_token) {
    thread_env_install(env_snapshot);
    if (cancel_token)
        exec_cancel_install(cancel_token);
    struct cancel_guard {
        bool active;
        ~cancel_guard() {
            if (active)
                exec_cancel_clear();
        }
    } cancel_scope{cancel_token != nullptr};
    const bool native_env_active =
        native_env.provider != nullptr || native_env.image != nullptr;
    if (native_env_active)
        ski_vm_install_native_ipc_env(native_env);
    struct native_env_guard {
        bool active;
        ~native_env_guard() {
            if (active)
                ski_vm_clear_native_ipc_env();
        }
    } native_guard{native_env_active};
    std::string begin_error;
    thread_worker_begin(true, begin_error);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->startup_done = true;
        if (!entry)
            state->startup_error = "invalid thread entry proto";
    }
    state->cv.notify_all();
    if (!entry) {
        freeval(argument);
        thread_worker_end();
        return;
    }

    package_install_default_std();
    std::shared_ptr<thread_transfer_context> transfer_context =
        ski_vm_thread_transfer_context_create();
    std::string setup_error;
    if (!ski_vm_apply_thread_types(transfer_context, types, setup_error))
        setup_error = "types: " + setup_error;
    types.clear();
    if (setup_error.empty()) {
        for (auto &item : modules) {
            struct value_t *value = nullptr;
            std::string error;
            if (!ski_vm_materialize_thread_value(transfer_context, item.value,
                                                   value, error)) {
                setup_error = "module " + item.path + ": " + error;
                break;
            }
            package_seed_import(item.key, dupval(value));
            package_seed_import_path(
                item.path.c_str(),
                item.base.empty() ? nullptr : item.base.c_str(), value);
        }
    }
    modules.clear();
    if (setup_error.empty()) {
        for (auto &item : globals) {
            struct value_t *value = nullptr;
            std::string error;
            if (!ski_vm_materialize_thread_value(
                    transfer_context, item.second, value, error)) {
                setup_error = "global " + item.first + ": " + error;
                break;
            }
            if (value)
                save_global_symbol(item.first.c_str(), value);
        }
    }
    globals.clear();

    eval_capture_snapshot snapshot;
    eval_capture_begin(snapshot);
    struct value_t *result = nullptr;
    std::string call_error;
    bool call_started = false;
    if (setup_error.empty()) {
        thread_transfer_value entry_value;
        entry_value.kind = thread_transfer_value::Kind::Function;
        entry_value.function = std::move(entry);
        struct value_t *function = nullptr;
        if (!ski_vm_materialize_thread_value(transfer_context, entry_value,
                                               function, call_error)) {
            call_error = "thread entry: " + call_error;
        } else {
            result = ski_call_function(function, {argument});
            call_started = true;
            freeval(function);
        }
    } else {
        call_error = setup_error;
    }
    if (!call_started)
        freeval(argument);
    eval_capture_result captured = eval_capture_end(snapshot);

    struct value_t *envelope = nullptr;
    if (captured.failed || !result) {
        struct value_t *err = captured.error;
        captured.error = nullptr;
        if (!err)
            err = newerrorval("thread", call_error.empty()
                                           ? "thread function failed"
                                           : call_error.c_str());
        std::unordered_set<const void *> visiting;
        std::string copy_error;
        struct value_t *safe_error =
            copy_data_value(err, visiting, copy_error);
        freeval(err);
        envelope = thread_error_envelope(
            safe_error ? safe_error : newerrorval("thread", copy_error));
    } else {
        std::unordered_set<const void *> visiting;
        std::string copy_error;
        struct value_t *safe_value =
            copy_data_value(result, visiting, copy_error);
        freeval(result);
        if (safe_value)
            envelope = thread_ok_envelope(safe_value);
        else
            envelope = thread_error_envelope(
                newerrorval("thread", copy_error));
    }
    freeval(captured.error);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->result = envelope;
        state->done = true;
    }
    state->cv.notify_all();
    transfer_context.reset();
    thread_worker_end();
}

void thread_entry_main(
    std::shared_ptr<thread_state> state, const std::string &script,
    const std::string &entry, struct value_t *argument,
    std::shared_ptr<const thread_env_snapshot> env_snapshot,
    ski::aot::native_provider *native_provider,
    const ski::bc::store::application_image *active_image) {
    thread_env_install(env_snapshot);
    if (active_image)
        ski::bc::store::install_active_image(*active_image);
    ski::aot::set_active_native_provider(native_provider);
    struct ski_context hooks = {
        pool_worker_call,
        pool_worker_call_builtin,
        pool_worker_call_builtin_raw,
        runtime_error_report,
#ifdef SKI_ENABLE_FFI
        ffi::background_drain,
#else
        nullptr,
#endif
    };
    ski::native_async::install(&hooks);
    ski_context_set(&hooks);
    ski_vm_set_enabled(false);
    g_interactive = false;
    g_show_prompt = false;

    std::unique_ptr<eval_context> context =
        std::make_unique<eval_context>();
    set_active_eval_context(context.get());
    initscope();
    eval_begin_root_defers();

    package_configure(script, {});
    package_install_default_std();
    std::string error;
    struct value_t *handler = nullptr;
    bool loaded = parse_worker_source(script, error);
    if (loaded) {
        handler = lookup_global_symbol(entry.c_str());
        if (!callable_value(handler)) {
            loaded = false;
            error = "thread entry function not found: " + entry;
        }
    }

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->startup_done = true;
        if (!loaded)
            state->startup_error = error;
    }
    state->cv.notify_all();

    if (!loaded) {
        freeval(argument);
        argument = nullptr;
    } else {
        eval_capture_snapshot snapshot;
        eval_capture_begin(snapshot);
        struct value_t *result =
            ski_call_function(handler, {argument});
        argument = nullptr;
        if (result && is_task_value(result)) {
            task_ptr task;
            if (get_task_value(result, task)) {
                freeval(result);
                result = fiber_await_task(task);
            }
        }
        eval_capture_result captured = eval_capture_end(snapshot);

        struct value_t *envelope = nullptr;
        if (captured.failed || !result) {
            struct value_t *err = captured.error;
            captured.error = nullptr;
            if (!err)
                err = newerrorval("thread", "thread function failed");
            std::unordered_set<const void *> visiting;
            std::string copy_error;
            struct value_t *safe_error =
                copy_data_value(err, visiting, copy_error);
            freeval(err);
            envelope = thread_error_envelope(
                safe_error ? safe_error : newerrorval("thread", copy_error));
        } else {
            std::unordered_set<const void *> visiting;
            std::string copy_error;
            struct value_t *safe_value =
                copy_data_value(result, visiting, copy_error);
            freeval(result);
            if (safe_value)
                envelope = thread_ok_envelope(safe_value);
            else
                envelope = thread_error_envelope(
                    newerrorval("thread", copy_error));
        }
        freeval(captured.error);

        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->result = envelope;
            state->done = true;
        }
        state->cv.notify_all();
    }

    eval_run_root_defers();
    thread_locked_cleanup();
    fiber_disable_generator_warnings();
#ifdef SKI_ENABLE_FFI
    ffi::background_discard_owned();
#endif
    task_shutdown();
    fiber_shutdown();
    event_loop_shutdown();
    ast_thread_shutdown();
    ref_shutdown();
    ski_vm_stats_merge_thread();
    ski_vm_shutdown();
    set_active_eval_context(nullptr);
    ski_context_set(nullptr);
    context.reset();
    package_clear_import_seeds();
    value_runtime_thread_shutdown();
}

struct value_t *thread_spawn_function(
    const std::vector<struct value_t *> &args);

struct value_t *message_with_handle(
    const std::shared_ptr<message_state> &source, const char *name,
    struct value_t *handle);

struct value_t *thread_spawn_script(
    const std::vector<struct value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 ||
        args[0]->type != T_string || args[1]->type != T_userdata) {
        yyerror("std.thread.spawn_script expects script, Message "
                "and optional options");
        return nullptr;
    }
    std::shared_ptr<message_state> message;
    if (!get_message_state(args[1], message)) {
        yyerror("std.thread.spawn_script expects a Message");
        return nullptr;
    }
    std::string entry = "main";
    bool with_channel = false;
    long long capacity = 0;
    if (args.size() == 3) {
        if (args[2]->type != T_dict) {
            yyerror("std.thread.spawn_script options must be a dict");
            return nullptr;
        }
        struct value_t *entry_value = dict_get_handle(args[2], "entry");
        if (entry_value) {
            if (entry_value->type != T_string) {
                yyerror("std.thread.spawn_script entry must be a string");
                return nullptr;
            }
            entry = ((string_value_t *)entry_value)->value;
        }
        struct value_t *channel_value = dict_get_handle(args[2], "channel");
        if (channel_value) {
            if (channel_value->type != T_int) {
                yyerror("std.thread.spawn_script channel must be an integer");
                return nullptr;
            }
            capacity = ((int_value_t *)channel_value)->value;
            if (capacity < -1) {
                yyerror("std.thread.spawn_script channel capacity must be "
                        ">= 0 or -1");
                return nullptr;
            }
            with_channel = true;
        }
    }

    endpoint_link link;
    std::shared_ptr<thread_endpoint_state> child_peer;
    struct value_t *injected = nullptr;
    std::shared_ptr<message_state> spawn_message = message;
    if (with_channel) {
        if (!make_endpoint_link(capacity, link))
            return nullptr;
        child_peer = link.child;
        struct value_t *child_value =
            new_endpoint_value(std::move(link.child));
        injected = message_with_handle(message, "channel", child_value);
        freeval(child_value);
        if (!get_message_state(injected, spawn_message))
            return nullptr;
    }
    if (!prepare_message_methods(spawn_message)) {
        yyerror("std.thread.spawn_script: cannot prepare custom key methods");
        return nullptr;
    }

    std::shared_ptr<thread_state> state = std::make_shared<thread_state>();
    state->id = next_thread_id.fetch_add(1);
    state->channel_peer = std::move(child_peer);
    struct value_t *argument = injected ? injected : dupval(args[1]);
    try {
        state->thread = std::thread(thread_entry_main, state,
                                    ((string_value_t *)args[0])->value,
                                    entry, argument,
                                    thread_env_capture(),
                                    ski::aot::active_native_provider(),
                                    ski::bc::store::active_image());
    } catch (const std::exception &) {
        freeval(argument);
        yyerror("std.thread.spawn_script could not start thread");
        return nullptr;
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    {
        parser_lock_suspend parse_suspend;
        state->cv.wait(lock, [&state] { return state->startup_done; });
    }
    if (!state->startup_error.empty()) {
        std::string error = state->startup_error;
        lock.unlock();
        if (state->thread.joinable())
            state->thread.join();
        yyerror("std.thread.spawn_script: %s", error.c_str());
        return nullptr;
    }
    lock.unlock();
    if (with_channel) {
        std::lock_guard<std::mutex> channel_lock(state->mutex);
        state->channel = std::move(link.parent);
    }
    return new_thread_value(std::move(state));
}

struct value_t *thread_spawn(const std::vector<struct value_t *> &args) {
    if (args.size() < 2 || args.size() > 3 ||
        args[1]->type != T_userdata) {
        yyerror("std.thread.spawn_script expects script or function, Message "
                "and optional options");
        return nullptr;
    }
    if (args[0]->type == T_func) {
        if (args.size() != 2) {
            yyerror("std.thread.spawn_script function form does not accept options");
            return nullptr;
        }
        return thread_spawn_function(args);
    }
    if (args[0]->type != T_string) {
        yyerror("std.thread.spawn_script expects script or function, Message "
                "and optional options");
        return nullptr;
    }
    return thread_spawn_script(args);
}

static struct value_t *thread_spawn_payload(
    std::shared_ptr<thread_transfer_function> entry,
    std::vector<std::pair<std::string, thread_transfer_value>> globals,
    std::vector<thread_transfer_module> modules,
    std::vector<thread_transfer_type> types,
    struct value_t *message, const char *what,
    std::shared_ptr<void> native_session = nullptr,
    exec_cancel_token *cancel_token = nullptr) {
    std::shared_ptr<message_state> message_payload;
    if (get_message_state(message, message_payload) &&
        !prepare_message_methods(message_payload)) {
        yyerror("%s: cannot prepare custom key methods", what);
        return nullptr;
    }
    std::shared_ptr<thread_state> state = std::make_shared<thread_state>();
    state->id = next_thread_id.fetch_add(1);
    state->native_provider_session = std::move(native_session);
    struct value_t *argument = dupval(message);
    native_ipc_thread_env native_env = ski_vm_capture_native_ipc_env();
    try {
        state->thread = std::thread(thread_proto_entry_main, state,
                                    std::move(entry), std::move(globals),
                                    std::move(modules), std::move(types),
                                    argument, thread_env_capture(),
                                    native_env, cancel_token);
    } catch (const std::exception &) {
        freeval(argument);
        yyerror("%s could not start thread", what);
        return nullptr;
    }

    std::unique_lock<std::mutex> lock(state->mutex);
    {
        parser_lock_suspend parse_suspend;
        state->cv.wait(lock, [&state] { return state->startup_done; });
    }
    if (!state->startup_error.empty()) {
        std::string startup_error = state->startup_error;
        lock.unlock();
        if (state->thread.joinable())
            state->thread.join();
        yyerror("%s: %s", what, startup_error.c_str());
        return nullptr;
    }
    lock.unlock();
    return new_thread_value(std::move(state));
}

struct value_t *thread_spawn_function(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 2 || args[0]->type != T_func ||
        args[1]->type != T_userdata) {
        yyerror("std.thread.spawn_function expects function and Message");
        return nullptr;
    }
    thread_payload_builder builder;
    std::shared_ptr<thread_transfer_function> entry;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<thread_transfer_module> modules;
    if (!builder.build_entry(args[0], entry, globals, modules)) {
        yyerror("std.thread.spawn_function: %s", builder.error.c_str());
        return nullptr;
    }
    std::vector<thread_transfer_type> types;
    if (!ski_vm_collect_thread_types(entry, globals, modules, types,
                                       builder.error)) {
        yyerror("std.thread.spawn_function: %s", builder.error.c_str());
        return nullptr;
    }
    return thread_spawn_payload(std::move(entry), std::move(globals),
                                std::move(modules), std::move(types),
                                args[1], "std.thread.spawn_function");
}

struct value_t *entry_encode(const std::vector<struct value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.entry.encode expects a function");
        return nullptr;
    }
    std::string bytes;
    std::string error;
    if (!thread_entry_encode(args[0], bytes, error)) {
        yyerror("std.entry.encode: %s", error.c_str());
        return nullptr;
    }
    return newbytesval(std::move(bytes));
}

/*
 * Generic binary codec for data-only values: the same wire format used to
 * move values between threads.  Unlike std.entry.encode it accepts any data
 * value (bytes, structs, enums, containers), not just functions.
 */
struct value_t *entry_encode_value(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1) {
        yyerror("std.entry.encode_value expects 1 argument");
        return nullptr;
    }
    ski::transfer_codec::writer out;
    std::string error;
    if (!ski::transfer_codec::write_value(out, args[0], 0, error)) {
        yyerror("std.entry.encode_value: %s", error.c_str());
        return nullptr;
    }
    return newbytesval(std::move(out.data));
}

struct value_t *entry_decode_value(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 1 || args[0]->type != T_bytes) {
        yyerror("std.entry.decode_value expects bytes");
        return nullptr;
    }
    const std::string &text =
        ((const struct bytes_value_t *)args[0])->value.read();
    ski::transfer_codec::reader in(text);
    ski::transfer_codec::value_owner owned;
    std::string error;
    if (!ski::transfer_codec::read_value(in, owned, 0, error)) {
        yyerror("std.entry.decode_value: %s", error.c_str());
        return nullptr;
    }
    return owned.release();
}

bool is_native_entry_blob(const std::string &bytes) {
    return bytes.size() >= 9 && bytes.compare(0, 4, "SKNP") == 0 &&
           static_cast<unsigned char>(bytes[8]) ==
               static_cast<unsigned char>(ski::ipc::FrameType::EntryDescriptor);
}

struct value_t *thread_spawn_entry(
    const std::vector<struct value_t *> &args) {
    if (args.size() != 2 || args[0]->type != T_bytes ||
        args[1]->type != T_userdata) {
        yyerror("std.thread.spawn_entry expects bytes and Message");
        return nullptr;
    }
    const std::string &bytes =
        ((const struct bytes_value_t *)args[0])->value.read();
    std::shared_ptr<thread_transfer_function> entry;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<thread_transfer_module> modules;
    std::vector<thread_transfer_type> types;
    std::shared_ptr<void> native_session;
    std::string error;
    bool decoded = false;
    if (is_native_entry_blob(bytes)) {
        if (!ski_vm_prepare_native_entry_provider(bytes, native_session,
                                                  error)) {
            yyerror("std.thread.spawn_entry: %s", error.c_str());
            return nullptr;
        }
        decoded = ski_vm_deserialize_thread_payload_native(
            bytes, entry, globals, modules, types, error);
    } else {
        if (!ski_vm_skpr_bytecode_entry_allowed()) {
            yyerror("std.thread.spawn_entry: ipc.native_code_unavailable: "
                    "SKPR Bytecode Entry Transport payloads are disabled; "
                    "use a native --level=native entry descriptor");
            return nullptr;
        }
        decoded = ski_vm_deserialize_thread_payload(bytes, entry, globals,
                                                    modules, types, error);
    }
    if (!decoded) {
        yyerror("std.thread.spawn_entry: %s", error.c_str());
        return nullptr;
    }
    return thread_spawn_payload(std::move(entry), std::move(globals),
                                std::move(modules), std::move(types), args[1],
                                "std.thread.spawn_entry",
                                std::move(native_session));
}

struct value_t *thread_spawn_source(
    const std::vector<struct value_t *> &args) {    if (args.size() < 2 || args.size() > 3 ||
        args[0]->type != T_string || args[1]->type != T_userdata) {
        yyerror("std.thread.spawn_source expects source, Message and "
                "optional options");
        return nullptr;
    }
    const std::string &source = ((string_value_t *)args[0])->value;
    namespace fs = std::filesystem;
    static std::atomic<unsigned long long> source_counter{0};
    std::vector<fs::path> directories;
    const std::string cwd = thread_cwd();
    if (!cwd.empty())
        directories.emplace_back(ski::path_from_utf8(cwd));
    std::error_code fs_error;
    fs::path temp_dir = fs::temp_directory_path(fs_error);
    if (!fs_error && !temp_dir.empty())
        directories.push_back(temp_dir);
    if (directories.empty()) {
        yyerror("std.thread.spawn_source: no writable temporary directory");
        return nullptr;
    }

    fs::path path;
    std::string write_error;
    for (const fs::path &directory : directories) {
        for (int attempt = 0; attempt < 32; ++attempt) {
            const unsigned long long id =
                source_counter.fetch_add(1, std::memory_order_relaxed);
            path = directory /
                   ("ski-thread-source-" + std::to_string(id) +
                    ".ski");
            if (platform_write_file(ski::path_to_utf8(path), source, false,
                                    write_error))
                break;
            path.clear();
        }
        if (!path.empty())
            break;
    }
    if (path.empty()) {
        yyerror("std.thread.spawn_source: %s",
                write_error.c_str());
        return nullptr;
    }

    std::vector<struct value_t *> spawn_args;
    const std::string path_text = ski::path_to_utf8(path);
    spawn_args.push_back(newstrval(path_text.c_str()));
    spawn_args.push_back(dupval(args[1]));
    if (args.size() == 3)
        spawn_args.push_back(dupval(args[2]));
    struct value_t *thread = thread_spawn(spawn_args);
    for (struct value_t *arg : spawn_args)
        freeval(arg);
    std::error_code remove_error;
    fs::remove(path, remove_error);
    return thread;
}

struct value_t *message_with_handle(
    const std::shared_ptr<message_state> &source, const char *name,
    struct value_t *handle) {
    message_handle_descriptor descriptor;
    if (!source || !message_handle_descriptor_from_value(handle, descriptor))
        return nullptr;
    message_handles handles =
        with_message_handle(source->handles, name, descriptor);
    return new_message_from_snapshot(source->payload_snapshot,
                                     std::move(handles));
}

std::shared_ptr<thread_state> thread_state_of(struct value_t *value) {
    if (!value || value->type != T_userdata)
        return nullptr;
    struct userdata_value_t *userdata = (struct userdata_value_t *)value;
    if (userdata->meta != &kThreadType || !userdata->data)
        return nullptr;
    return std::static_pointer_cast<thread_state>(userdata->data);
}

std::string thread_describe(const void *) {
    return "<thread>";
}

struct value_t *thread_get_field(void *data, const char *name) {
    thread_state *raw = static_cast<thread_state *>(data);
    if (!raw || !name) {
        yyerror("thread has no such field");
        return nullptr;
    }
    std::shared_ptr<thread_state> state = raw->shared_from_this();

    if (std::strcmp(name, "join") == 0) {
        return newnativeval(
            [state](const std::vector<struct value_t *> &args) {
                long long timeout_ms = 0;
                if (args.size() > 1) {
                    yyerror("thread.join expects 0 or 1 argument");
                    return (struct value_t *)nullptr;
                }
                if (args.size() == 1) {
                    if (args[0]->type != T_int ||
                        ((int_value_t *)args[0])->value < 0) {
                        yyerror("thread.join timeout must be a "
                                "non-negative integer");
                        return (struct value_t *)nullptr;
                    }
                    timeout_ms = ((int_value_t *)args[0])->value;
                }
                std::unique_lock<std::mutex> lock(state->mutex);
                if (!state->done) {
                    parser_lock_suspend parse_suspend;
                    if (timeout_ms > 0) {
                        if (!state->cv.wait_for(
                                lock, std::chrono::milliseconds(timeout_ms),
                                [&state] { return state->done; })) {
                            yyerror("std.thread.join timed out");
                            return (struct value_t *)nullptr;
                        }
                    } else {
                        state->cv.wait(lock, [&state] { return state->done; });
                    }
                }
                if (!state->joined) {
                    state->joined = true;
                    lock.unlock();
                    if (state->thread.joinable())
                        state->thread.join();
                    lock.lock();
                }
                return state->result ? dupval(state->result) : newnull();
            },
            state);
    }
    if (std::strcmp(name, "detach") == 0) {
        return newnativeval(
            [state](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.detach expects no arguments");
                    return (struct value_t *)nullptr;
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                if (!state->detached) {
                    if (state->thread.joinable())
                        state->thread.detach();
                    state->detached = true;
                }
                return newnull();
            },
            state);
    }
    if (std::strcmp(name, "is_alive") == 0) {
        return newnativeval(
            [state](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.is_alive expects no arguments");
                    return (struct value_t *)nullptr;
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                return newboolval(!state->done);
            },
            state);
    }
    if (std::strcmp(name, "cancel") == 0) {
        return newnativeval(
            [state](const std::vector<struct value_t *> &args) {
                if (!args.empty()) {
                    yyerror("thread.cancel expects no arguments");
                    return (struct value_t *)nullptr;
                }
                std::lock_guard<std::mutex> lock(state->mutex);
                state->canceled = true;
                return newboolval(true);
            },
            state);
    }
    if (std::strcmp(name, "channel") == 0) {
        std::lock_guard<std::mutex> lock(state->mutex);
        return state->channel ? new_endpoint_value(state->channel)
                              : newnull();
    }
    if (std::strcmp(name, "id") == 0)
        return newintval(state->id);

    yyerror("thread has no field %s", name);
    return nullptr;
}

const struct native_type kThreadType = {
    "thread",
    thread_describe,
    nullptr,
    thread_get_field,
    nullptr,
    nullptr,
};

} // namespace thread_internal
} // namespace ski

using namespace ski::thread_internal;

namespace {

constexpr uint32_t kSkprRequestMagic = 0x52504B53u; /* "SKPR" */
/* Version 2 appends the Message payload's type table after the entry. */
constexpr uint32_t kSkprRequestVersion = 2u;

bool take_u32(const std::string &data, std::size_t &pos, uint32_t &value) {
    if (pos + 4 > data.size())
        return false;
    value = (uint32_t)(unsigned char)data[pos] |
            ((uint32_t)(unsigned char)data[pos + 1] << 8) |
            ((uint32_t)(unsigned char)data[pos + 2] << 16) |
            ((uint32_t)(unsigned char)data[pos + 3] << 24);
    pos += 4;
    return true;
}

} // namespace

bool thread_entry_encode(struct value_t *value, std::string &bytes,
                         std::string &error) {
    bytes.clear();
    error.clear();
    if (!value || value->type != T_func) {
        error = "expected a function";
        return false;
    }
    const func_value_t *function = (const func_value_t *)value;
    if (!function->def || !function->def->code) {
        error = "expected a function";
        return false;
    }
    if (!ski_vm_native_ipc_available() &&
        !ski_vm_skpr_bytecode_entry_allowed()) {
        error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
                "Transport is disabled; build a --level=native image for "
                "SKNP";
        return false;
    }
    thread_payload_builder builder;
    std::shared_ptr<thread_transfer_function> entry;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<thread_transfer_module> modules;
    if (!builder.build_entry(value, entry, globals, modules)) {
        error = builder.error;
        return false;
    }
    if (ski_vm_native_ipc_available()) {
        return ski_vm_serialize_thread_payload_native(
            entry, globals, modules, bytes, error);
    }
    return ski_vm_serialize_thread_payload(entry, globals, modules, bytes,
                                             error);
}

namespace {

/* Entry blob split from execution so callers can decode (and thereby
 * register its types) before reading a Message payload that references
 * them. */
struct thread_entry_decoded {
    std::shared_ptr<thread_transfer_function> entry;
    std::vector<std::pair<std::string, thread_transfer_value>> globals;
    std::vector<thread_transfer_module> modules;
    std::vector<thread_transfer_type> types;
    std::shared_ptr<void> native_provider_session;
};

bool thread_entry_decode(const std::string &bytes,
                         thread_entry_decoded &decoded, std::string &error) {
    if (is_native_entry_blob(bytes)) {
        if (!ski_vm_prepare_native_entry_provider(
                bytes, decoded.native_provider_session, error))
            return false;
        return ski_vm_deserialize_thread_payload_native(
            bytes, decoded.entry, decoded.globals, decoded.modules,
            decoded.types, error);
    }
    if (!ski_vm_skpr_bytecode_entry_allowed()) {
        error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
                "Transport payloads are disabled; use a native --level=native "
                "entry descriptor";
        return false;
    }
    return ski_vm_deserialize_thread_payload(
        bytes, decoded.entry, decoded.globals, decoded.modules, decoded.types,
        error);
}

bool thread_entry_execute(thread_entry_decoded decoded,
                          struct value_t *message,
                          struct value_t *&result, std::string &error,
                          exec_cancel_token *cancel_token = nullptr) {
    struct value_t *thread = thread_spawn_payload(
        std::move(decoded.entry), std::move(decoded.globals),
        std::move(decoded.modules), std::move(decoded.types), message,
        "std.process.spawn_entry",
        std::move(decoded.native_provider_session), cancel_token);
    if (!thread) {
        error = "could not start encoded process entry";
        return false;
    }
    std::shared_ptr<thread_state> state = thread_state_of(thread);
    if (!state) {
        freeval(thread);
        error = "invalid encoded process entry";
        return false;
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    {
        parser_lock_suspend parse_suspend;
        state->cv.wait(lock, [&state] { return state->done; });
    }
    if (!state->joined) {
        state->joined = true;
        lock.unlock();
        if (state->thread.joinable())
            state->thread.join();
        lock.lock();
    }
    result = state->result ? dupval(state->result) : newnull();
    freeval(thread);
    return true;
}

} // namespace

bool thread_run_entry_blocking(const std::string &bytes,
                                 struct value_t *message,
                                 struct value_t *&result,
                                 std::string &error) {
    thread_entry_decoded decoded;
    if (!thread_entry_decode(bytes, decoded, error))
        return false;
    return thread_entry_execute(std::move(decoded), message, result, error);
}

bool thread_run_entry_request(const std::string &request,
                                std::string &result, std::string &error) {
    std::size_t pos = 0;
    uint32_t magic = 0;
    uint32_t version = 0;
    if (!take_u32(request, pos, magic) || !take_u32(request, pos, version)) {
        error = "truncated SKPR request";
        return false;
    }
    if (magic != kSkprRequestMagic) {
        error = "invalid SKPR request header";
        return false;
    }
    if (version != 1u && version != kSkprRequestVersion) {
        error = "unsupported SKPR request version";
        return false;
    }
    uint32_t entry_size = 0;
    if (!take_u32(request, pos, entry_size) ||
        entry_size > request.size() - pos) {
        error = "truncated SKPR entry payload";
        return false;
    }
    std::string entry_bytes = request.substr(pos, entry_size);
    pos += entry_size;
    std::string type_bytes;
    if (version >= 2) {
        uint32_t type_size = 0;
        if (!take_u32(request, pos, type_size) ||
            type_size > request.size() - pos) {
            error = "truncated SKPR type payload";
            return false;
        }
        type_bytes = request.substr(pos, type_size);
        pos += type_size;
    }
    uint32_t payload_size = 0;
    if (!take_u32(request, pos, payload_size) ||
        payload_size > request.size() - pos) {
        error = "truncated process message payload";
        return false;
    }
    std::string payload_bytes = request.substr(pos, payload_size);
    /* Decode the entry first: it registers the struct/enum types that the
     * entry code and the following Message payload may reference. */
    thread_entry_decoded decoded;
    if (!thread_entry_decode(entry_bytes, decoded, error))
        return false;
    std::vector<thread_transfer_type> payload_types;
    if (!ski_vm_register_message_types(type_bytes, payload_types, error))
        return false;
    for (thread_transfer_type &type : payload_types)
        decoded.types.push_back(std::move(type));
    struct value_t *payload = nullptr;
    if (!decode_message_payload_snapshot(payload_bytes, payload, error))
        return false;
    freeval(payload);
    std::shared_ptr<message_state> message_state = make_message_state();
    message_state->payload_snapshot =
        std::make_shared<const std::string>(std::move(payload_bytes));
    struct value_t *message = new_message_value(std::move(message_state));
    struct value_t *envelope = nullptr;
    bool ok = thread_entry_execute(std::move(decoded), message, envelope,
                                   error);
    freeval(message);
    if (!ok)
        return false;
    ok = ski_vm_serialize_message_payload(envelope, result, error);
    freeval(envelope);
    return ok;
}

bool thread_entry_is_native(const std::string &bytes) {
    return is_native_entry_blob(bytes);
}

namespace {

bool worker_read_exact(FILE *stream, std::size_t count, std::string &out) {
    out.resize(count);
    std::size_t done = 0;
    while (done < count) {
        const std::size_t got =
            std::fread(out.data() + done, 1, count - done, stream);
        if (got == 0)
            return false;
        done += got;
    }
    return true;
}

bool worker_write_all(FILE *stream, const std::string &bytes) {
    std::size_t done = 0;
    while (done < bytes.size()) {
        const std::size_t wrote =
            std::fwrite(bytes.data() + done, 1, bytes.size() - done, stream);
        if (wrote == 0)
            return false;
        done += wrote;
    }
    return std::fflush(stream) == 0;
}

std::uint32_t worker_read_u32(const char *data) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(
                     static_cast<unsigned char>(data[i]))
                 << (8 * i);
    return value;
}

std::uint64_t worker_read_u64(const char *data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(data[i]))
                 << (8 * i);
    return value;
}

bool worker_read_frame(FILE *stream, std::string &frame, bool &eof) {
    eof = false;
    frame.clear();
    char header[ski::ipc::kFrameHeaderSize];
    std::size_t first = 0;
    while (first < sizeof(header)) {
        const std::size_t got =
            std::fread(header + first, 1, sizeof(header) - first, stream);
        if (got == 0) {
            if (first == 0)
                eof = true;
            return first == 0;
        }
        first += got;
    }
    if (std::memcmp(header, ski::ipc::kFrameMagic,
                    sizeof(ski::ipc::kFrameMagic)) != 0)
        return false;
    const std::uint32_t meta_len = worker_read_u32(header + 16);
    const std::uint64_t body_len = worker_read_u64(header + 24);
    if (meta_len > ski::ipc::kDefaultMaxMetaBytes ||
        body_len > ski::ipc::kDefaultMaxBodyBytes)
        return false;
    frame.assign(header, sizeof(header));
    if (meta_len != 0) {
        std::string meta;
        if (!worker_read_exact(stream, meta_len, meta))
            return false;
        frame += meta;
    }
    if (body_len != 0) {
        if (body_len > static_cast<std::uint64_t>(
                           std::numeric_limits<std::size_t>::max()))
            return false;
        std::string body;
        if (!worker_read_exact(stream, static_cast<std::size_t>(body_len),
                               body))
            return false;
        frame += body;
    }
    return true;
}

bool worker_detach_stdio(FILE *&worker_in, FILE *&worker_out,
                         std::string &error) {
    worker_in = stdin;
    worker_out = stdout;
#if defined(_WIN32)
    const int in_fd = _dup(_fileno(stdin));
    const int out_fd = _dup(_fileno(stdout));
    if (in_fd < 0 || out_fd < 0) {
        if (in_fd >= 0)
            _close(in_fd);
        if (out_fd >= 0)
            _close(out_fd);
        error = "native worker: cannot duplicate stdio handles";
        return false;
    }
    FILE *in_file = _fdopen(in_fd, "rb");
    FILE *out_file = _fdopen(out_fd, "wb");
    if (!in_file || !out_file) {
        if (in_file)
            std::fclose(in_file);
        else
            _close(in_fd);
        if (out_file)
            std::fclose(out_file);
        else
            _close(out_fd);
        error = "native worker: cannot open protocol streams";
        return false;
    }
    const int null_fd = _open("NUL", _O_RDONLY);
    if (null_fd >= 0) {
        _dup2(null_fd, _fileno(stdin));
        _close(null_fd);
    }
    _dup2(_fileno(stderr), _fileno(stdout));
    worker_in = in_file;
    worker_out = out_file;
    return true;
#else
    const int in_fd = dup(STDIN_FILENO);
    const int out_fd = dup(STDOUT_FILENO);
    if (in_fd < 0 || out_fd < 0) {
        if (in_fd >= 0)
            close(in_fd);
        if (out_fd >= 0)
            close(out_fd);
        error = "native worker: cannot duplicate protocol descriptors";
        return false;
    }
    FILE *in_file = fdopen(in_fd, "rb");
    FILE *out_file = fdopen(out_fd, "wb");
    if (!in_file || !out_file) {
        if (in_file)
            std::fclose(in_file);
        else
            close(in_fd);
        if (out_file)
            std::fclose(out_file);
        else
            close(out_fd);
        error = "native worker: cannot open protocol streams";
        return false;
    }
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        close(null_fd);
    }
    /* Keep script stdout away from the protocol stream; diagnostics and
     * script prints go to the worker's stderr instead. */
    dup2(STDERR_FILENO, STDOUT_FILENO);
    worker_in = in_file;
    worker_out = out_file;
    return true;
#endif
}

bool worker_encode_error(std::uint32_t request_id,
                         ski::ipc::ErrorCode code,
                         const std::string &message,
                         std::string &frame, std::string &error) {
    ski::ipc::ErrorMessage failure;
    failure.code = code;
    failure.message = message;
    return ski::ipc::encode_error(request_id, failure, frame, error);
}

bool worker_send_error(FILE *worker_out, std::uint32_t request_id,
                       ski::ipc::ErrorCode code,
                       const std::string &message) {
    std::string frame;
    std::string encode_error;
    if (!worker_encode_error(request_id, code, message, frame,
                             encode_error))
        return false;
    return worker_write_all(worker_out, frame);
}

bool worker_parse_budget_env(const char *name, std::uint64_t &limit,
                             std::string &error) {
    limit = 0;
    std::string value;
    if (!platform_get_env(name, value) || value.empty())
        return true;
    errno = 0;
    char *end = nullptr;
    const unsigned long long parsed =
        std::strtoull(value.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || value[0] == '-') {
        error = std::string("invalid native worker budget env ") + name;
        return false;
    }
    limit = static_cast<std::uint64_t>(parsed);
    return true;
}

struct native_worker_context {
    FILE *worker_out = nullptr;
    std::mutex out_mutex;
    bool output_failed = false;

    std::mutex state_mutex;
    std::condition_variable state_cv;
    std::size_t active = 0;
    std::unordered_map<std::uint32_t, std::shared_ptr<exec_cancel_token>>
        cancellations;

    /* Cumulative worker budgets (0 = unlimited). */
    std::uint64_t max_requests = 0;
    std::uint64_t max_input_bytes = 0;
    std::uint64_t max_output_bytes = 0;
    std::uint64_t max_handles = 0;
    std::uint64_t used_requests = 0;
    std::uint64_t used_input_bytes = 0;
    std::uint64_t used_handles = 0;
    std::uint64_t used_output_bytes = 0;
    std::mutex output_budget_mutex;

    static bool budget_exceeded(std::uint64_t used, std::uint64_t add,
                                std::uint64_t limit) {
        return limit != 0 &&
               (used > limit || add > limit - used);
    }

    bool reserve_input_budget(std::size_t bytes, std::size_t handles,
                              std::string &error) {
        if (max_requests != 0 && used_requests >= max_requests) {
            error = "native worker request budget exceeded";
            return false;
        }
        if (budget_exceeded(used_input_bytes, bytes, max_input_bytes)) {
            error = "native worker input byte budget exceeded";
            return false;
        }
        if (budget_exceeded(used_handles, handles, max_handles)) {
            error = "native worker handle budget exceeded";
            return false;
        }
        ++used_requests;
        used_input_bytes += bytes;
        used_handles += handles;
        return true;
    }

    bool account_output(std::size_t bytes, std::string &error) {
        std::lock_guard<std::mutex> lock(output_budget_mutex);
        if (budget_exceeded(used_output_bytes, bytes, max_output_bytes)) {
            error = "native worker output byte budget exceeded";
            return false;
        }
        used_output_bytes += bytes;
        return true;
    }

    bool write_frame(const std::string &frame) {
        std::lock_guard<std::mutex> lock(out_mutex);
        if (output_failed)
            return false;
        if (!worker_write_all(worker_out, frame)) {
            output_failed = true;
            return false;
        }
        return true;
    }

    bool send_error(std::uint32_t request_id, ski::ipc::ErrorCode code,
                    const std::string &message) {
        std::string frame;
        std::string encode_error;
        if (!worker_encode_error(request_id, code, message, frame,
                                 encode_error))
            return false;
        return write_frame(frame);
    }

    bool register_request(std::uint32_t request_id,
                          const std::shared_ptr<exec_cancel_token> &token,
                          std::string &error) {
        std::lock_guard<std::mutex> lock(state_mutex);
        if (cancellations.find(request_id) != cancellations.end()) {
            error = "duplicate in-flight native worker request id";
            return false;
        }
        cancellations.emplace(request_id, token);
        ++active;
        return true;
    }

    void cancel_request(std::uint32_t request_id) {
        std::shared_ptr<exec_cancel_token> token;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            auto found = cancellations.find(request_id);
            if (found != cancellations.end())
                token = found->second;
        }
        if (token)
            exec_cancel_request(token.get());
    }

    void cancel_all() {
        std::vector<std::shared_ptr<exec_cancel_token>> tokens;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            tokens.reserve(cancellations.size());
            for (auto &entry : cancellations)
                tokens.push_back(entry.second);
        }
        for (const std::shared_ptr<exec_cancel_token> &token : tokens)
            exec_cancel_request(token.get());
    }

    void finish_request(std::uint32_t request_id) {
        std::lock_guard<std::mutex> lock(state_mutex);
        cancellations.erase(request_id);
        if (active > 0)
            --active;
        if (active == 0)
            state_cv.notify_all();
    }

    void wait_idle() {
        std::unique_lock<std::mutex> lock(state_mutex);
        state_cv.wait(lock, [&] { return active == 0; });
    }
};

void native_worker_execute_invoke(
    std::shared_ptr<native_worker_context> context,
    std::uint32_t request_id,
    ski::ipc::InvokeMessage invoke,
    std::shared_ptr<exec_cancel_token> cancel_token,
    native_ipc_thread_env native_env,
    std::shared_ptr<void> provider_session,
    std::vector<ski::ipc::ProviderRef> providers,
    std::vector<capability_native_handle> handle_fds) {
    /* Declared first so it is destroyed last: the main worker loop may exit
     * as soon as the request is marked inactive. */
    struct active_scope {
        std::shared_ptr<native_worker_context> context;
        std::uint32_t request_id;
        ~active_scope() { context->finish_request(request_id); }
    } active_scope_instance{context, request_id};
    struct value_pool_cleanup {
        ~value_pool_cleanup() {
            ski_vm_shutdown();
            value_runtime_thread_shutdown();
        }
    } value_pool_cleanup_instance;
    struct fd_cleanup {
        std::vector<capability_native_handle> &handles;
        ~fd_cleanup() { capability_close_handles(handles); }
    } fd_cleanup_instance{handle_fds};
    struct cancel_scope {
        bool active;
        explicit cancel_scope(exec_cancel_token *token)
            : active(token != nullptr) {
            if (active)
                exec_cancel_install(token);
        }
        ~cancel_scope() {
            if (active)
                exec_cancel_clear();
        }
    } cancel_scope_instance(cancel_token.get());
    const bool native_env_active =
        native_env.provider != nullptr || native_env.image != nullptr;
    if (native_env_active)
        ski_vm_install_native_ipc_env(native_env);
    struct env_scope {
        bool active;
        ~env_scope() {
            if (active)
                ski_vm_clear_native_ipc_env();
        }
    } env_scope_instance{native_env_active};

    std::string error;
    try {
        ski::ipc::EntryDescriptorMessage descriptor;
        descriptor.providers = std::move(providers);
        descriptor.entry.code = invoke.entry;
        descriptor.entry.upvalue_names =
            std::move(invoke.entry_upvalue_names);
        descriptor.entry.captures = std::move(invoke.entry_captures);
        descriptor.types = std::move(invoke.types);
        descriptor.globals = std::move(invoke.globals);
        descriptor.modules = std::move(invoke.modules);
        ski::ipc::WireValue message_value;
        if (!invoke.args.empty())
            message_value = std::move(invoke.args[0]);
        std::shared_ptr<thread_transfer_function> entry;
        std::vector<std::pair<std::string, thread_transfer_value>> globals;
        std::vector<thread_transfer_module> modules;
        std::vector<thread_transfer_type> types;
        struct value_t *payload = nullptr;
        if (!ski_vm_native_worker_decode_invoke(
                descriptor, message_value, entry, globals, modules, types,
                payload, error)) {
            context->send_error(request_id, ski::ipc::ErrorCode::InvalidValue,
                                error);
            freeval(payload);
            return;
        }
        struct value_t *handles_dict = nullptr;
        if (!capability_build_handles(invoke.handles, invoke.handle_names,
                                      handle_fds, handles_dict, error)) {
            freeval(payload);
            context->send_error(request_id,
                                ski::ipc::ErrorCode::HandleUnsupported,
                                error);
            return;
        }
        message_payload_snapshot snapshot;
        message_handles handles;
        if (!encode_message_payload_snapshot(payload, snapshot, error)) {
            freeval(payload);
            freeval(handles_dict);
            context->send_error(request_id, ski::ipc::ErrorCode::InvalidValue,
                                error);
            return;
        }
        if (!encode_message_handles(handles_dict, handles, error)) {
            freeval(payload);
            freeval(handles_dict);
            context->send_error(request_id,
                                ski::ipc::ErrorCode::HandleUnsupported,
                                error);
            return;
        }
        freeval(payload);
        freeval(handles_dict);
        struct value_t *message =
            new_message_from_snapshot(std::move(snapshot),
                                      std::move(handles));
        if (!message) {
            context->send_error(request_id, ski::ipc::ErrorCode::InvalidValue,
                                "cannot build worker message");
            return;
        }
        thread_entry_decoded decoded;
        decoded.entry = std::move(entry);
        decoded.globals = std::move(globals);
        decoded.modules = std::move(modules);
        decoded.types = std::move(types);
        decoded.native_provider_session = std::move(provider_session);
        struct value_t *envelope = nullptr;
        const bool executed = thread_entry_execute(
            std::move(decoded), message, envelope, error,
            cancel_token.get());
        freeval(message);
        if (cancel_token->canceled.load(std::memory_order_acquire)) {
            freeval(envelope);
            context->send_error(request_id,
                                ski::ipc::ErrorCode::Canceled,
                                "request canceled");
            return;
        }
        if (!executed) {
            context->send_error(request_id,
                                ski::ipc::ErrorCode::RuntimeError, error);
            return;
        }
        ski::ipc::ResultMessage result;
        if (!ski_vm_native_worker_encode_result(
                envelope, result.value, result.types, error)) {
            freeval(envelope);
            context->send_error(request_id,
                                ski::ipc::ErrorCode::RuntimeError, error);
            return;
        }
        freeval(envelope);
        std::string result_frame;
        if (!ski::ipc::encode_result(request_id, result, result_frame,
                                     error)) {
            context->send_error(request_id,
                                ski::ipc::ErrorCode::RuntimeError, error);
            return;
        }
        if (!context->account_output(result_frame.size(), error)) {
            context->send_error(request_id,
                                ski::ipc::ErrorCode::BudgetExceeded, error);
            return;
        }
        context->write_frame(result_frame);
    } catch (const std::exception &exception) {
        context->send_error(request_id,
                            ski::ipc::ErrorCode::RuntimeError,
                            exception.what());
    } catch (...) {
        context->send_error(request_id,
                            ski::ipc::ErrorCode::RuntimeError,
                            "native worker request failed");
    }
}

} // namespace

bool thread_native_worker_run(std::string &error) {
    FILE *worker_in = stdin;
    FILE *worker_out = stdout;
    if (!worker_detach_stdio(worker_in, worker_out, error))
        return false;
    std::string handle_error;
    const capability_channel_handle handle_channel =
        capability_open_channel(handle_error);
    auto cleanup_streams = [&]() {
        if (capability_channel_valid(handle_channel))
            capability_close_channel(handle_channel);
        if (worker_in != stdin)
            std::fclose(worker_in);
        if (worker_out != stdout)
            std::fclose(worker_out);
    };
    if (!handle_error.empty()) {
        error = handle_error;
        cleanup_streams();
        return false;
    }
    std::string hello_frame;
    bool eof = false;
    if (!worker_read_frame(worker_in, hello_frame, eof) || eof) {
        error = eof ? "native worker: missing HELLO frame"
                    : "native worker: cannot read HELLO frame";
        cleanup_streams();
        return false;
    }
    ski::ipc::FrameHeader header;
    std::string_view meta;
    std::string_view body;
    if (!ski::ipc::decode_frame(hello_frame, header, meta, body, error)) {
        cleanup_streams();
        return false;
    }
    if (header.type != ski::ipc::FrameType::Hello) {
        error = "native worker expected HELLO frame";
        cleanup_streams();
        return false;
    }
    ski::ipc::HelloMessage hello;
    if (!ski::ipc::decode_hello(hello_frame, hello, error)) {
        cleanup_streams();
        return false;
    }
    std::shared_ptr<void> provider_session;
    if (!ski_vm_native_worker_open_providers(hello.providers,
                                             provider_session, error)) {
        worker_send_error(worker_out, 0,
                          ski::ipc::ErrorCode::MissingProvider, error);
        cleanup_streams();
        return false;
    }
    ski::ipc::HelloAckMessage ack;
    ack.selected_major = ski::ipc::kProtocolMajor;
    ack.selected_minor = ski::ipc::kProtocolMinor;
    std::uint32_t supported_capabilities =
        ski::ipc::kCapNativeOnly | ski::ipc::kCapCrc32 |
        ski::ipc::kCapBodySlicing | ski::ipc::kCapWorkerReuse |
        ski::ipc::kCapCancel;
    if (capability_channel_valid(handle_channel))
        supported_capabilities |= ski::ipc::kCapHandlePass;
    ack.capabilities = hello.capabilities & supported_capabilities;
    ack.error_code = 0;
    std::string ack_frame;
    if (!ski::ipc::encode_hello_ack(0, ack, ack_frame, error)) {
        cleanup_streams();
        return false;
    }
    if (!worker_write_all(worker_out, ack_frame)) {
        error = "native worker: cannot write HELLO_ACK";
        cleanup_streams();
        return false;
    }

    auto context = std::make_shared<native_worker_context>();
    context->worker_out = worker_out;
    if (!worker_parse_budget_env("SKI_IPC_WORKER_MAX_REQUESTS",
                                 context->max_requests, error) ||
        !worker_parse_budget_env("SKI_IPC_WORKER_MAX_INPUT_BYTES",
                                 context->max_input_bytes, error) ||
        !worker_parse_budget_env("SKI_IPC_WORKER_MAX_OUTPUT_BYTES",
                                 context->max_output_bytes, error) ||
        !worker_parse_budget_env("SKI_IPC_WORKER_MAX_HANDLES",
                                 context->max_handles, error)) {
        cleanup_streams();
        return false;
    }
    const native_ipc_thread_env worker_env =
        ski_vm_capture_native_ipc_env();
    bool draining = false;
    bool stop = false;
    bool ok = true;
    for (;;) {
        std::string frame;
        if (!worker_read_frame(worker_in, frame, eof)) {
            error = "native worker: malformed or truncated frame";
            ok = false;
            break;
        }
        if (eof)
            break;
        if (!ski::ipc::decode_frame(frame, header, meta, body, error)) {
            ok = false;
            break;
        }
        const std::uint32_t request_id = header.request_id;
        switch (header.type) {
            case ski::ipc::FrameType::Invoke: {
                if (draining) {
                    context->send_error(request_id,
                                        ski::ipc::ErrorCode::RuntimeError,
                                        "native worker is draining");
                    break;
                }
                ski::ipc::InvokeMessage invoke;
                if (!ski::ipc::decode_invoke(frame, invoke, error)) {
                    context->send_error(request_id,
                                        ski::ipc::ErrorCode::InvalidFrame,
                                        error);
                    break;
                }
                std::vector<capability_native_handle> handle_fds;
                if (!invoke.handles.empty()) {
                    if (!capability_channel_valid(handle_channel) ||
                        (ack.capabilities & ski::ipc::kCapHandlePass) == 0) {
                        context->send_error(
                            request_id,
                            ski::ipc::ErrorCode::HandleUnsupported,
                            "capability handle passing was not negotiated");
                        break;
                    }
                    if (!capability_recv_handles(
                            handle_channel, request_id,
                            invoke.handles.size(), handle_fds, error)) {
                        context->send_error(
                            request_id,
                            ski::ipc::ErrorCode::HandleUnsupported, error);
                        break;
                    }
                }
                if (!context->reserve_input_budget(
                        frame.size(), handle_fds.size(), error)) {
                    capability_close_handles(handle_fds);
                    context->send_error(request_id,
                                        ski::ipc::ErrorCode::BudgetExceeded,
                                        error);
                    break;
                }
                auto cancel_token =
                    std::make_shared<exec_cancel_token>();
                std::string register_error;
                if (!context->register_request(request_id, cancel_token,
                                               register_error)) {
                    capability_close_handles(handle_fds);
                    context->send_error(request_id,
                                        ski::ipc::ErrorCode::InvalidFrame,
                                        register_error);
                    break;
                }
                try {
                    /* Copy the small fd list: if thread construction throws
                     * after consuming a moved vector, the descriptors would
                     * be lost without being closed. */
                    std::thread worker(
                        native_worker_execute_invoke, context, request_id,
                        std::move(invoke), cancel_token, worker_env,
                        provider_session, hello.providers, handle_fds);
                    worker.detach();
                    handle_fds.clear(); /* thread's copy owns the descriptors */
                } catch (const std::exception &) {
                    capability_close_handles(handle_fds);
                    context->finish_request(request_id);
                    context->send_error(request_id,
                                        ski::ipc::ErrorCode::RuntimeError,
                                        "cannot start native worker request");
                }
                break;
            }
            case ski::ipc::FrameType::Ping: {
                ski::ipc::FrameHeader pong;
                pong.type = ski::ipc::FrameType::Pong;
                pong.flags = ski::ipc::kFrameFlagResponse;
                pong.request_id = request_id;
                std::string pong_frame;
                if (!ski::ipc::encode_frame(pong, std::string_view(),
                                            std::string_view(), pong_frame,
                                            error)) {
                    ok = false;
                    stop = true;
                    break;
                }
                if (!context->write_frame(pong_frame)) {
                    ok = false;
                    stop = true;
                }
                break;
            }
            case ski::ipc::FrameType::Drain:
                draining = true;
                break;
            case ski::ipc::FrameType::Cancel:
                context->cancel_request(request_id);
                break;
            case ski::ipc::FrameType::Shutdown: {
                context->cancel_all();
                context->wait_idle();
                ski::ipc::FrameHeader ack_header;
                ack_header.type = ski::ipc::FrameType::ShutdownAck;
                ack_header.flags = ski::ipc::kFrameFlagResponse;
                ack_header.request_id = request_id;
                std::string ack_out;
                if (!ski::ipc::encode_frame(ack_header, std::string_view(),
                                            std::string_view(), ack_out,
                                            error)) {
                    ok = false;
                } else if (!context->write_frame(ack_out)) {
                    ok = false;
                }
                stop = true;
                break;
            }
            default:
                context->send_error(request_id,
                                    ski::ipc::ErrorCode::InvalidFrame,
                                    "unsupported native worker frame");
                break;
        }
        if (stop)
            break;
    }
    if (!ok)
        context->cancel_all();
    context->wait_idle();
    cleanup_streams();
    return ok;
}

struct value_t *thread_message_payload(struct value_t *message) {
    std::shared_ptr<message_state> state;
    if (!get_message_state(message, state))
        return nullptr;
    struct value_t *payload = nullptr;
    std::string error;
    if (!decode_message_payload(state, payload, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return payload;
}

struct value_t *thread_message_handles(struct value_t *message) {
    std::shared_ptr<message_state> state;
    if (!get_message_state(message, state))
        return nullptr;
    return materialize_message_handles(state->handles);
}

