#include "vm.h"

#include "ast.h"
#include "compiler.h"
#include "compiler_optimize.h"
#include "cycle.h"
#include "dict.h"
#include "diagnostics.h"
#include "eval.h"
#include "refvalue.h"
#include "scopestack.h"
#include "source_compile.h"
#include "structeval.h"
#include "structtype.h"
#include "symbol.h"
#include "verifier.h"
#include "vm_internal.h"
#include "thread_transfer_codec.h"
#include "ipc_native_protocol.h"
#include "image_store.h"
#include "native_provider.h"
#include "platform.h"
#include "sha256.h"
#include "typecheck.h"
#include "bytecode_ir_codec.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace ski::transfer_codec;

namespace {

#ifndef SKI_NATIVE_AOT_RUNTIME
constexpr uint32_t kStthPayloadMagic = 0x48545453u; /* "STTH" */
constexpr uint32_t kStthPayloadVersion = 25u;
constexpr uint32_t kStthEndianMarker = 0x01020304u;
#endif
constexpr int kMaxDepth = 64;
/* Cumulative budget for one serialized type table (entry or payload). */
constexpr uint32_t kMaxTypeRecords = 65536u;
constexpr uint32_t kMaxTypeEntries = 1000000u;

SKI_THREAD_LOCAL std::unordered_map<
    const function_code *,
    std::shared_ptr<thread_transfer_function>>
    g_inline_function_payloads;

bool write_thread_proto(writer &out, const ski::bc::BytecodeIr &ir,
                 std::string &error);
bool read_thread_proto(reader &in, std::shared_ptr<ski::bc::BytecodeIr> &ir,
                std::string &error);

struct type_record {
    bool is_enum = false;
    const struct struct_def *structure = nullptr;
    const struct enum_def *enumeration = nullptr;
    std::vector<std::pair<std::string,
                          std::shared_ptr<thread_transfer_function>>>
        methods;
    std::unordered_map<std::string,
                       std::shared_ptr<thread_transfer_function>>
        field_defaults;
};

using type_map = std::unordered_map<std::string, type_record>;

std::string type_identity(const std::string &source,
                          const std::string &name) {
    return source + '\x1f' + name;
}

struct type_collect_context {
    std::vector<std::pair<std::string, thread_transfer_value>> *globals = nullptr;
    std::unordered_set<std::string> *global_names = nullptr;
};

void collect_used_upvalues(const ski::bc::BytecodeIr &ir,
                           std::vector<bool> &used) {
    if (ir.native_metadata_present &&
        ir.native_upvalue_used.size() == used.size()) {
        for (std::size_t i = 0; i < used.size(); ++i)
            used[i] = ir.native_upvalue_used[i] != 0;
        return;
    }
    for (const ski::bc::Instr &ins : ir.code) {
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
    for (std::size_t i = 0; i < ir.upvalues.size(); ++i)
        by_name.emplace(ir.upvalues[i], i);
    auto note_name = [&](const std::string &name) {
        auto it = by_name.find(name);
        if (it != by_name.end())
            used[it->second] = true;
    };
    /*
     * Nested closures capture free variables through this function's upvalue
     * slots even when the enclosing bytecode never loads them directly.
     */
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        std::vector<std::string> nested_names;
        ski_vm_collect_nested_upvalue_names(constant.function, nested_names);
        for (const std::string &name : nested_names)
            note_name(name);
    }
    for (const ski::bc::Instr &ins : ir.code) {
        switch ((ski::bc::Op)ins.op) {
        case ski::bc::Op::LoadName:
        case ski::bc::Op::StoreName:
        case ski::bc::Op::CompoundName:
        case ski::bc::Op::IncDecName:
            if (ins.b < ir.consts.size()) {
                const ski::bc::Constant &constant = ir.consts[ins.b];
                if (constant.kind == ski::bc::ConstantKind::Name)
                    note_name(constant.name);
            }
            break;
        default:
            break;
        }
    }
    for (const ski::bc::IndexDesc &index : ir.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < used.size())
            used[index.base_index] = true;
        else if (index.base_kind == ski::bc::IndexBaseKind::Name)
            note_name(index.base_name);
    }
}

void collect_used_globals(const ski::bc::BytecodeIr &ir,
                          std::vector<std::string> &names) {
    std::unordered_set<std::string> seen;
    auto note = [&](const std::string &name) {
        if (name.empty() || name == "std")
            return;
        if (seen.insert(name).second)
            names.push_back(name);
    };
    if (ir.native_metadata_present) {
        for (const std::string &name : ir.native_global_names)
            note(name);
        return;
    }
    auto is_upvalue_name = [&](const std::string &name) {
        for (const std::string &upvalue : ir.upvalues) {
            if (upvalue == name)
                return true;
        }
        return false;
    };
    for (const ski::bc::Instr &ins : ir.code) {
        switch ((ski::bc::Op)ins.op) {
        case ski::bc::Op::LoadGlobal:
        case ski::bc::Op::StoreGlobal:
        case ski::bc::Op::CompoundGlobal:
        case ski::bc::Op::IncDecGlobal:
        case ski::bc::Op::LoadName:
        case ski::bc::Op::StoreName:
        case ski::bc::Op::CompoundName:
        case ski::bc::Op::IncDecName:
            if (ins.b < ir.consts.size()) {
                const ski::bc::Constant &constant = ir.consts[ins.b];
                if (constant.kind == ski::bc::ConstantKind::Name &&
                    !is_upvalue_name(constant.name))
                    note(constant.name);
            }
            break;
        default:
            break;
        }
    }
    for (const ski::bc::IndexDesc &index : ir.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Global)
            note(index.base_name);
    }
}

bool contains_ref_like_value(
    const struct value_t *value, std::unordered_set<const void *> &visiting,
    int depth = 0) {
    if (!value || depth > 64)
        return false;
    if (is_ref_like_value(value))
        return true;
    const void *identity = value_payload(value);
    if (identity && !visiting.insert(identity).second)
        return false;
    bool found = false;
    for_each_value_child(value, [&](const struct value_t *child) {
        if (!found)
            found = contains_ref_like_value(child, visiting, depth + 1);
    });
    if (identity)
        visiting.erase(identity);
    return found;
}

bool data_capture_supported(const struct value_t *value,
                            std::string *detail = nullptr) {
    if (!value)
        return true;
    if (detail)
        detail->clear();
    std::unordered_set<const void *> visiting;
    if (contains_ref_like_value(value, visiting)) {
        if (detail)
            *detail = ref_transfer_guidance();
        return false;
    }
    if (value->type == T_func || value->type == T_heap ||
        value->type == T_native)
        return false;
    if (value->type == T_dict) {
        const struct dict_value_t *dict = (const struct dict_value_t *)value;
        if (dict->payload && dict->payload->is_namespace)
            return false;
    }
    return true;
}

struct value_t *find_captured_value(const ski::intrusive_ptr<function_def> &def,
                                    const std::string &name, std::size_t index) {
    struct value_t *captured = nullptr;
    if (index < def->upvalues.size() && def->upvalues[index]) {
        const ski::intrusive_ptr<upvalue_cell> &cell = def->upvalues[index];
        captured = cell->slot ? *cell->slot : cell->value;
    }
    if (!captured && def->closure) {
        for (scope_t *scope = def->closure.get();
             scope && !scope->is_global; scope = scope->parent.get()) {
            struct symbol *sym = scope->syms.find(name);
            if (sym) {
                captured = sym->val;
                break;
            }
        }
    }
    return captured;
}

struct function_default_diag_guard {
    diag_source_checkpoint checkpoint;
    explicit function_default_diag_guard(const function_code &code) {
        diag_save_source(checkpoint);
        diag_set_source_name(code.source);
        diag_set_package_name(code.package);
        diag_set_module_name(code.module);
    }
    ~function_default_diag_guard() { diag_restore_source(checkpoint); }
};

bool build_function_defaults(
    const ski::intrusive_ptr<function_def> &def, const char *what,
    std::vector<ski::bc::BytecodeIrPtr> &defaults, std::string &error) {
    function_default_diag_guard diag_guard(*def->code);
    defaults.assign((std::size_t)def->code->nparams, nullptr);
    const std::vector<ski::bc::BytecodeIrPtr> cached_defaults =
        ski_vm_default_protos(def->code.get());
    int param_index = 0;
    for (struct symlist *param = def->code->sl;
         param && param_index < def->code->nparams;
         param = param->next, ++param_index) {
        if (!param->has_default)
            continue;
        if ((std::size_t)param_index < cached_defaults.size() &&
            cached_defaults[(std::size_t)param_index]) {
            defaults[(std::size_t)param_index] =
                cached_defaults[(std::size_t)param_index];
            continue;
        }
        struct ast *default_ast = symlist_default_ast(param);
        const char *param_name =
            param->sym && param->sym->name ? param->sym->name : "parameter";
        if (!default_ast) {
            error = std::string(what) + " has no default expression for " +
                    param_name;
            return false;
        }
        /* Compile, never evaluate: the package scope may not exist yet and
         * the default must run in the callee's context. */
#ifdef SKI_NO_SOURCE_FALLBACK
        (void)default_ast;
        error = std::string(what) +
                " cannot compile defaults in this runtime";
        return false;
#else
        std::string compile_error;
        const ski::source_compile::hooks &source_hooks =
            ski::source_compile::current();
        if (!source_hooks.compile_default_expression) {
            error = std::string(what) +
                    " cannot compile defaults in this runtime";
            return false;
        }
        ski::bc::BytecodeIrPtr ir = source_hooks.compile_default_expression(
            def->code.get(), default_ast, param_index, def->code->package,
            compile_error);
        if (!ir) {
            error = std::string(what) + " cannot compile default for " +
                    param_name;
            if (!compile_error.empty())
                error += ": " + compile_error;
            return false;
        }
        defaults[(std::size_t)param_index] = std::move(ir);
#endif
    }
    return true;
}

bool build_simple_function(const ski::intrusive_ptr<function_def> &def,
                           const char *what,
                           std::shared_ptr<thread_transfer_function> &out,
                           std::string &error,
                           type_collect_context *context = nullptr,
                           bool allow_unresolved_upvalues = false) {
    if (!def || !def->code) {
        error = std::string(what) + " has no function code";
        return false;
    }
    std::vector<ski::bc::BytecodeIrPtr> defaults;
    if (!build_function_defaults(def, what, defaults, error))
        return false;
    ski::bc::BytecodeIrPtr prepared = ski_vm_prepare_function_body(def);
    if (!prepared) {
        error = std::string("cannot compile ") + what;
        return false;
    }
    if (!prepared->packages.empty()) {
        error = std::string(what) + " contains nested packages";
        return false;
    }
    std::shared_ptr<ski::bc::BytecodeIr> copy =
        std::make_shared<ski::bc::BytecodeIr>(*prepared);
    copy->name_ic.clear();
    copy->member_ic.clear();
    copy->index_read_ic.clear();
    copy->index_write_ic.clear();
    copy->global_ic.clear();
    copy->call_ic.clear();
    copy->call_method_ic.clear();
    out = std::make_shared<thread_transfer_function>();
    out->name = def->code->name;
    out->ir = std::move(copy);
    out->defaults = std::move(defaults);
    out->upvalue_slots = def->code->upvalue_slots;

    std::vector<bool> used(out->ir->upvalues.size(), false);
    collect_used_upvalues(*out->ir, used);
    out->captures.assign(out->ir->upvalues.size(), thread_transfer_value());
    for (std::size_t i = 0; i < used.size(); ++i) {
        if (!used[i])
            continue;
        const std::string &name = out->ir->upvalues[i];
        struct value_t *captured = find_captured_value(def, name, i);
        if (!captured) {
            if (allow_unresolved_upvalues)
                continue;
            error = std::string(what) + " captures an unavailable value: " +
                    name;
            return false;
        }
        std::string detail;
        if (!data_capture_supported(captured, &detail)) {
            error = std::string(what) + " captures a non-data value: " + name;
            if (!detail.empty())
                error += std::string("; ") + detail;
            return false;
        }
        thread_transfer_value capture;
        capture.kind = thread_transfer_value::Kind::Data;
        capture.data = std::shared_ptr<struct value_t>(
            dupval(captured), value_deleter());
        out->captures[i] = std::move(capture);
    }

    bool has_param_patterns = false;
    for (struct symlist *param = def->code->sl; param; param = param->next) {
        if (param->has_pattern) {
            has_param_patterns = true;
            break;
        }
    }
    if (has_param_patterns) {
        ski::bc::BytecodeIrPtr cached_pattern;
        std::vector<std::uint32_t> cached_roots;
        if (ski_vm_cached_param_pattern_proto(def->code.get(),
                                              cached_pattern, cached_roots)) {
            out->pattern_proto = std::move(cached_pattern);
            out->pattern_roots = std::move(cached_roots);
        } else {
#ifdef SKI_NO_SOURCE_FALLBACK
            error = std::string(what) +
                    " cannot compile parameter patterns in this runtime";
            return false;
#else
            std::string pattern_error;
            const ski::source_compile::hooks &source_hooks =
                ski::source_compile::current();
            if (!source_hooks.compile_parameter_patterns) {
                error = std::string(what) +
                        " cannot compile parameter patterns in this runtime";
                return false;
            }
            std::shared_ptr<const compiled_pattern_set> compiled =
                source_hooks.compile_parameter_patterns(def->code.get(),
                                                        def->code->package,
                                                        pattern_error);
            if (!compiled || compiled->failed || !compiled->ir) {
                error = std::string(what) +
                        " cannot compile parameter patterns" +
                        (pattern_error.empty() ? "" : ": " + pattern_error);
                return false;
            }
            out->pattern_proto = compiled->ir;
            out->pattern_roots = compiled->roots;
#endif
        }
    }

    if (context && context->globals && context->global_names) {
        std::vector<std::string> names;
        collect_used_globals(*out->ir, names);
        for (const std::string &name : names) {
            if (!context->global_names->insert(name).second)
                continue;
            struct value_t *value = lookup_global_symbol(name.c_str());
            if (!value)
                continue;
            std::string detail;
            if (!data_capture_supported(value, &detail)) {
                error = std::string(what) + " uses a non-data global: " +
                        name;
                if (!detail.empty())
                    error += std::string("; ") + detail;
                return false;
            }
            thread_transfer_value transfer;
            transfer.kind = thread_transfer_value::Kind::Data;
            transfer.data = std::shared_ptr<struct value_t>(
                dupval(value), value_deleter());
            context->globals->emplace_back(name, std::move(transfer));
        }
    }
    return true;
}


bool note_type(type_map &types, std::vector<type_record> &order,
               const struct struct_def *def, std::string &error,
               type_collect_context *context = nullptr);

bool note_type(type_map &types, std::vector<type_record> &order,
               const struct enum_def *def, std::string &error,
               type_collect_context *context = nullptr);

bool note_type(type_map &types, std::vector<type_record> &order,
               const struct struct_def *def, std::string &error,
               type_collect_context *context) {
    if (!def)
        return true;
    std::string key = type_identity(def->source, def->name);
    if (types.count(key))
        return true;
    type_record record;
    record.structure = def;
    types.emplace(key, record);
    type_record &stored = types[key];
    for (const struct field_def &field : def->fields) {
        if (!field.default_value)
            continue;
        std::shared_ptr<thread_transfer_function> function;
        if (!build_simple_function(field.default_value, "field default",
                                   function, error, context))
            return false;
        stored.field_defaults.emplace(field.name, std::move(function));
    }
    for (const std::string &name : structtype_method_names(def)) {
        ski::intrusive_ptr<function_def> method = structtype_method(def, name);
        if (!method)
            continue;
        std::shared_ptr<thread_transfer_function> function;
        if (!build_simple_function(method, "method", function, error,
                                   context))
            return false;
        stored.methods.emplace_back(name, std::move(function));
    }
    order.push_back(stored);
    return true;
}

bool note_type(type_map &types, std::vector<type_record> &order,
               const struct enum_def *def, std::string &error,
               type_collect_context *context) {
    if (!def)
        return true;
    std::string key = type_identity(def->source, def->name);
    if (types.count(key))
        return true;
    type_record record;
    record.is_enum = true;
    record.enumeration = def;
    types.emplace(key, record);
    type_record &stored = types[key];
    for (const struct variant_def &variant : def->variants) {
        for (const struct field_def &field : variant.fields) {
            if (!field.default_value)
                continue;
            std::shared_ptr<thread_transfer_function> function;
            if (!build_simple_function(field.default_value, "field default",
                                       function, error, context))
                return false;
            stored.field_defaults.emplace(
                variant.name + '\x1f' + field.name, std::move(function));
        }
    }
    for (const std::string &name : structtype_method_names(def)) {
        ski::intrusive_ptr<function_def> method = structtype_method(def, name);
        if (!method)
            continue;
        std::shared_ptr<thread_transfer_function> function;
        if (!build_simple_function(method, "method", function, error,
                                   context))
            return false;
        stored.methods.emplace_back(name, std::move(function));
    }
    order.push_back(stored);
    return true;
}

bool collect_value_types_impl(
    const struct value_t *value, type_map &types,
    std::vector<type_record> &order, int depth, std::string &error,
    type_collect_context *context, std::unordered_set<const void *> &visited) {
    if (!value || depth > kMaxDepth)
        return true;
    const void *payload = value_payload(value);
    if (payload && !visited.insert(payload).second)
        return true;
    switch (value->type) {
        case T_struct: {
            const struct struct_value_t *structure =
                (const struct struct_value_t *)value;
            if (!note_type(types, order, structure->def, error, context))
                return false;
            for (const struct value_t *field : structure->payload->fields) {
                if (!collect_value_types_impl(field, types, order, depth + 1,
                                              error, context, visited))
                    return false;
            }
            break;
        }
        case T_enum: {
            const struct enum_value_t *enumeration =
                (const struct enum_value_t *)value;
            if (!note_type(types, order, enumeration->def, error, context))
                return false;
            for (const struct value_t *field : enumeration->payload->fields) {
                if (!collect_value_types_impl(field, types, order, depth + 1,
                                              error, context, visited))
                    return false;
            }
            break;
        }
        case T_result: {
            const struct result_value_t *result =
                (const struct result_value_t *)value;
            return collect_value_types_impl(
                result->ok ? result->value : result->error, types, order,
                depth + 1, error, context, visited);
        }
        case T_list: {
            const struct list_value_t *list =
                (const struct list_value_t *)value;
            for (const struct value_t *item : list->payload->items) {
                if (!collect_value_types_impl(item, types, order, depth + 1,
                                              error, context, visited))
                    return false;
            }
            break;
        }
        case T_dict: {
            const struct dict_value_t *dict =
                (const struct dict_value_t *)value;
            for (const auto &item : dict->payload->items) {
                if (!collect_value_types_impl(item.first, types, order,
                                              depth + 1, error, context,
                                              visited) ||
                    !collect_value_types_impl(item.second, types, order,
                                              depth + 1, error, context,
                                              visited))
                    return false;
            }
            break;
        }
        case T_deque: {
            const struct deque_value_t *deque =
                (const struct deque_value_t *)value;
            std::vector<struct value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            for (const struct value_t *item : items) {
                if (!collect_value_types_impl(item, types, order, depth + 1,
                                              error, context, visited))
                    return false;
            }
            break;
        }
        case T_set: {
            const struct set_value_t *set = (const struct set_value_t *)value;
            std::vector<struct value_t *> items;
            set_values_in_order(set->payload.get(), items);
            for (const struct value_t *item : items) {
                if (!collect_value_types_impl(item, types, order, depth + 1,
                                              error, context, visited))
                    return false;
            }
            break;
        }
        case T_heap: {
            const struct heap_value_t *heap =
                (const struct heap_value_t *)value;
            if (heap->payload && heap->payload->less &&
                !collect_value_types_impl(heap->payload->less, types, order,
                                          depth + 1, error, context, visited))
                return false;
            if (heap->payload) {
                std::vector<struct value_t *> items;
                heap_items_level_order(heap->payload.get(), items);
                for (const struct value_t *item : items) {
                    if (!collect_value_types_impl(item, types, order,
                                                  depth + 1, error, context,
                                                  visited))
                        return false;
                }
            }
            break;
        }
        default:
            break;
    }
    return true;
}

bool collect_value_types(const struct value_t *value, type_map &types,
                         std::vector<type_record> &order, int depth,
                         std::string &error,
                         type_collect_context *context = nullptr) {
    std::unordered_set<const void *> visited;
    return collect_value_types_impl(value, types, order, depth, error,
                                    context, visited);
}

bool collect_transfer_types_impl(
    const thread_transfer_value &value, type_map &types,
    std::vector<type_record> &order, int depth, std::string &error,
    type_collect_context *context,
    std::unordered_set<const thread_transfer_container *> &containers) {
    if (depth > kMaxDepth)
        return true;
    if (value.kind == thread_transfer_value::Kind::Data) {
        return collect_value_types(value.data.get(), types, order, depth + 1,
                                   error, context);
    }
    if (value.kind == thread_transfer_value::Kind::Namespace) {
        for (const auto &field : value.fields) {
            if (!field.value ||
                !collect_transfer_types_impl(*field.value, types, order,
                                             depth + 1, error, context,
                                             containers))
                return false;
        }
    } else if (value.kind == thread_transfer_value::Kind::Heap) {
        if (value.heap) {
            if (!collect_transfer_types_impl(value.heap->less, types, order,
                                             depth + 1, error, context,
                                             containers))
                return false;
            for (const thread_transfer_heap_node &node : value.heap->nodes) {
                if (!collect_transfer_types_impl(node.value, types, order,
                                                 depth + 1, error, context,
                                                 containers))
                    return false;
            }
        }
    } else if (value.kind == thread_transfer_value::Kind::Container) {
        if (value.container) {
            if (!containers.insert(value.container.get()).second)
                return true;
            for (const thread_transfer_value &item :
                 value.container->items) {
                if (!collect_transfer_types_impl(item, types, order,
                                                 depth + 1, error, context,
                                                 containers))
                    return false;
            }
            for (const auto &entry : value.container->entries) {
                if (!collect_transfer_types_impl(entry.first, types, order,
                                                 depth + 1, error, context,
                                                 containers) ||
                    !collect_transfer_types_impl(entry.second, types, order,
                                                 depth + 1, error, context,
                                                 containers))
                    return false;
            }
        }
    }
    return true;
}

bool collect_transfer_types(const thread_transfer_value &value,
                            type_map &types,
                            std::vector<type_record> &order, int depth,
                            std::string &error,
                            type_collect_context *context = nullptr) {
    std::unordered_set<const thread_transfer_container *> containers;
    return collect_transfer_types_impl(value, types, order, depth, error,
                                       context, containers);
}

static struct_def *lookup_proto_struct(const ski::bc::BytecodeIr &ir,
                                       const std::string &source,
                                       const std::string &name) {
    struct_def *def =
        structtype_find_struct(source.c_str(), name.c_str());
    if (def)
        return def;
    structtype_lookup_result result;
    std::string lookup_error;
    auto status = structtype_lookup_type(source.c_str(), ir.package.c_str(),
                                         name.c_str(), result, lookup_error);
    if (status == STRUCTTYPE_LOOKUP_FOUND &&
        result.kind == STRUCTTYPE_LOOKUP_STRUCT)
        return result.structure;
    return nullptr;
}

static enum_def *lookup_proto_enum(const ski::bc::BytecodeIr &ir,
                                   const std::string &source,
                                   const std::string &name) {
    enum_def *def = structtype_find_enum(source.c_str(), name.c_str());
    if (def)
        return def;
    structtype_lookup_result result;
    std::string lookup_error;
    if (structtype_lookup_type(source.c_str(), ir.package.c_str(),
                               name.c_str(), result, lookup_error) ==
            STRUCTTYPE_LOOKUP_FOUND &&
        result.kind == STRUCTTYPE_LOOKUP_ENUM)
        return result.enumeration;
    return nullptr;
}

bool collect_proto_types(const ski::bc::BytecodeIr &ir, type_map &types,
                         std::vector<type_record> &order, int depth,
                         std::string &error,
                         type_collect_context *context = nullptr) {
    if (depth > kMaxDepth)
        return true;
    for (const ski::bc::Constant &constant : ir.consts) {
        if (constant.kind == ski::bc::ConstantKind::Value) {
            if (!collect_value_types(constant.value.get(), types, order,
                                     depth + 1, error, context))
                return false;
        }
    }
    for (const ski::bc::ConstructDesc &construct : ir.constructs) {
        if (construct.variant.empty()) {
            if (!note_type(types, order,
                           lookup_proto_struct(ir, construct.source,
                                               construct.name),
                           error, context))
                return false;
        } else {
            if (!note_type(types, order,
                           lookup_proto_enum(ir, construct.source,
                                             construct.name),
                           error, context))
                return false;
        }
    }
    for (const ski::bc::FieldOrEnumDesc &field : ir.field_or_enum) {
        if (!note_type(types, order,
                       lookup_proto_struct(ir, field.source, field.base),
                       error, context) ||
            !note_type(types, order,
                       lookup_proto_enum(ir, field.source, field.base),
                       error, context))
            return false;
    }
    for (const ski::bc::PatternDesc &pattern : ir.patterns) {
        if (pattern.literal_value &&
            !collect_value_types(pattern.literal_value.get(), types, order,
                                 depth + 1, error, context))
            return false;
        if (pattern.literal_expr &&
            !collect_proto_types(*pattern.literal_expr, types, order,
                                 depth + 1, error, context))
            return false;
    }
    return true;
}

bool write_type_metadata(
    writer &out, const std::vector<type_record> &types,
    const std::unordered_map<const thread_transfer_function *, uint32_t> &ids,
    std::string &error) {
    (void)error;
    auto function_index =
        [&](const std::shared_ptr<thread_transfer_function> &function) {
            if (!function)
                return UINT32_MAX;
            auto it = ids.find(function.get());
            return it == ids.end() ? UINT32_MAX : it->second;
        };
    out.u32((uint32_t)types.size());
    for (const type_record &record : types) {
        out.u8(record.is_enum ? 1 : 0);
        if (record.is_enum) {
            const struct enum_def *def = record.enumeration;
            out.str(def->source);
            out.str(def->package);
            out.str(def->module);
            out.str(def->name);
            out.u8(def->exported ? 1 : 0);
            out.u32((uint32_t)def->generic_params.size());
            for (const std::string &param : def->generic_params)
                out.str(param);
            out.u32((uint32_t)def->generic_defaults.size());
            for (const std::string &value : def->generic_defaults)
                out.str(value);
            out.u32((uint32_t)def->generic_constraints.size());
            for (const std::string &value : def->generic_constraints)
                out.str(value);
            out.u32((uint32_t)def->variants.size());
            for (const struct variant_def &variant : def->variants) {
                out.str(variant.name);
                out.u32((uint32_t)variant.fields.size());
                for (const struct field_def &field : variant.fields) {
                    out.str(field.name);
                    write_type(out, &field.type);
                    auto it = record.field_defaults.find(
                        variant.name + '\x1f' + field.name);
                    bool has_function = it != record.field_defaults.end();
                    uint8_t flags =
                        (field.has_default ? 1 : 0) |
                        (field.implicit_default ? 2 : 0) |
                        (field.type_omitted ? 4 : 0);
                    out.u8(flags);
                    out.u32(has_function ? function_index(it->second)
                                         : UINT32_MAX);
                }
            }
        } else {
            const struct struct_def *def = record.structure;
            out.str(def->source);
            out.str(def->package);
            out.str(def->module);
            out.str(def->name);
            out.u8(def->exported ? 1 : 0);
            out.u32((uint32_t)def->generic_params.size());
            for (const std::string &param : def->generic_params)
                out.str(param);
            out.u32((uint32_t)def->generic_defaults.size());
            for (const std::string &value : def->generic_defaults)
                out.str(value);
            out.u32((uint32_t)def->generic_constraints.size());
            for (const std::string &value : def->generic_constraints)
                out.str(value);
            out.u32((uint32_t)def->fields.size());
            for (const struct field_def &field : def->fields) {
                out.str(field.name);
                write_type(out, &field.type);
                auto it = record.field_defaults.find(field.name);
                bool has_function = it != record.field_defaults.end();
                uint8_t flags =
                    (field.has_default ? 1 : 0) |
                    (field.implicit_default ? 2 : 0) |
                    (field.type_omitted ? 4 : 0);
                out.u8(flags);
                out.u32(has_function ? function_index(it->second)
                                     : UINT32_MAX);
            }
        }
        out.u32((uint32_t)record.methods.size());
        for (const auto &method : record.methods) {
            out.str(method.first);
            out.u32(function_index(method.second));
        }
    }
    return true;
}

bool read_type_metadata(reader &in,
                        std::vector<struct thread_transfer_type> &types,
                        std::string &error) {
    uint32_t count = 0;
    if (!in.count(count)) {
        error = in.error;
        return false;
    }
    if (count > kMaxTypeRecords) {
        error = "thread payload type table is too large";
        return false;
    }
    types.clear();
    types.reserve(count);
    uint64_t type_entries = 0;
    auto charge_entries = [&](uint32_t amount) {
        type_entries += amount;
        if (type_entries > kMaxTypeEntries) {
            error = "thread payload type table is too large";
            return false;
        }
        return true;
    };
    for (uint32_t i = 0; i < count; ++i) {
        thread_transfer_type type;
        uint8_t is_enum = 0;
        uint8_t exported = 0;
        if (!in.u8(is_enum) || !in.str(type.source) || !in.str(type.package) || !in.str(type.module) || !in.str(type.name) ||
            !in.u8(exported)) {
            error = in.error;
            return false;
        }
        type.is_enum = is_enum != 0;
        type.exported = exported != 0;

        uint32_t param_count = 0;
        if (!in.count(param_count)) {
            error = in.error;
            return false;
        }
        if (!charge_entries(param_count))
            return false;
        type.generic_params.reserve(param_count);
        for (uint32_t p = 0; p < param_count; ++p) {
            std::string param;
            if (!in.str(param)) {
                error = in.error;
                return false;
            }
            type.generic_params.push_back(std::move(param));
        }
        uint32_t default_count = 0;
        if (!in.count(default_count)) {
            error = in.error;
            return false;
        }
        if (!charge_entries(default_count))
            return false;
        type.generic_defaults.reserve(default_count);
        for (uint32_t d = 0; d < default_count; ++d) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            type.generic_defaults.push_back(std::move(value));
        }
        uint32_t constraint_count = 0;
        if (!in.count(constraint_count)) {
            error = in.error;
            return false;
        }
        if (!charge_entries(constraint_count))
            return false;
        type.generic_constraints.reserve(constraint_count);
        for (uint32_t c = 0; c < constraint_count; ++c) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            type.generic_constraints.push_back(std::move(value));
        }

        if (type.is_enum) {
            uint32_t variant_count = 0;
            if (!in.count(variant_count)) {
                error = in.error;
                return false;
            }
            if (!charge_entries(variant_count))
                return false;
            type.variants.reserve(variant_count);
            for (uint32_t v = 0; v < variant_count; ++v) {
                thread_transfer_type_variant stored_variant;
                variant_meta variant;
                if (!in.str(variant.name)) {
                    error = in.error;
                    return false;
                }
                stored_variant.name = variant.name;
                uint32_t field_count = 0;
                if (!in.count(field_count)) {
                    error = in.error;
                    return false;
                }
                if (!charge_entries(field_count))
                    return false;
                variant.fields.reserve(field_count);
                stored_variant.fields.reserve(field_count);
                for (uint32_t f = 0; f < field_count; ++f) {
                    field_meta field;
                    thread_transfer_type_field stored_field;
                    if (!in.str(field.name) ||
                        !read_type_value(in, field.type, error)) {
                        if (error.empty())
                            error = in.error;
                        return false;
                    }
                    uint8_t flags = 0;
                    uint32_t default_index = UINT32_MAX;
                    if (!in.u8(flags) || !in.u32(default_index)) {
                        error = in.error;
                        return false;
                    }
                    stored_field.name = field.name;
                    stored_field.type = field.type;
                    stored_field.has_default = (flags & 1) != 0;
                    stored_field.implicit_default = (flags & 2) != 0;
                    stored_field.type_omitted = (flags & 4) != 0;
                    stored_field.default_index = default_index;
                    variant.fields.push_back(std::move(field));
                    stored_variant.fields.push_back(std::move(stored_field));
                }
                type.variants.push_back(std::move(stored_variant));
            }
        } else {
            uint32_t field_count = 0;
            if (!in.count(field_count)) {
                error = in.error;
                return false;
            }
            if (!charge_entries(field_count))
                return false;
            type.fields.reserve(field_count);
            for (uint32_t f = 0; f < field_count; ++f) {
                field_meta field;
                thread_transfer_type_field stored_field;
                if (!in.str(field.name) ||
                    !read_type_value(in, field.type, error)) {
                    if (error.empty())
                        error = in.error;
                    return false;
                }
                uint8_t flags = 0;
                uint32_t default_index = UINT32_MAX;
                if (!in.u8(flags) || !in.u32(default_index)) {
                    error = in.error;
                    return false;
                }
                stored_field.name = field.name;
                stored_field.type = field.type;
                stored_field.has_default = (flags & 1) != 0;
                stored_field.implicit_default = (flags & 2) != 0;
                stored_field.type_omitted = (flags & 4) != 0;
                stored_field.default_index = default_index;
                type.fields.push_back(std::move(stored_field));
            }
        }

        uint32_t method_count = 0;
        if (!in.count(method_count)) {
            error = in.error;
            return false;
        }
        if (!charge_entries(method_count))
            return false;
        type.methods.reserve(method_count);
        type.method_indices.reserve(method_count);
        for (uint32_t m = 0; m < method_count; ++m) {
            std::string name;
            uint32_t index = UINT32_MAX;
            if (!in.str(name) || !in.u32(index)) {
                error = in.error;
                return false;
            }
            type.methods.emplace_back(std::move(name), nullptr);
            type.method_indices.push_back(index);
        }
        types.push_back(std::move(type));
    }
    return true;
}

std::string thread_type_label(const thread_transfer_type &type) {
    return type.source + "." + type.name;
}

bool check_type_common_metadata(const struct type_def &def,
                                const thread_transfer_type &type,
                                std::string &error) {
    auto fail = [&](const char *what) {
        error = "thread payload type mismatch for " + thread_type_label(type) +
                ": " + what;
        return false;
    };
    if (def.package != type.package)
        return fail("package");
    if (def.module != type.module)
        return fail("module");
    if (def.exported != type.exported)
        return fail("exported");
    if (def.generic_params != type.generic_params)
        return fail("generic parameters");
    if (def.generic_defaults != type.generic_defaults)
        return fail("generic defaults");
    if (def.generic_constraints != type.generic_constraints)
        return fail("generic constraints");
    return true;
}

bool check_struct_metadata(const struct_def &def,
                           const thread_transfer_type &type,
                           std::string &error) {
    if (!check_type_common_metadata(def, type, error))
        return false;
    if (def.fields.size() != type.fields.size()) {
        error = "thread payload struct field count mismatch for " +
                thread_type_label(type);
        return false;
    }
    for (std::size_t i = 0; i < def.fields.size(); ++i) {
        const field_def &existing = def.fields[i];
        const thread_transfer_type_field &incoming = type.fields[i];
        if (existing.name != incoming.name ||
            !type_constraint_equal(&existing.type, &incoming.type) ||
            existing.has_default != incoming.has_default ||
            existing.implicit_default != incoming.implicit_default ||
            existing.type_omitted != incoming.type_omitted) {
            error = "thread payload struct field mismatch for " +
                    thread_type_label(type) + ": " + incoming.name;
            return false;
        }
    }
    return true;
}

bool check_enum_metadata(const enum_def &def,
                         const thread_transfer_type &type,
                         std::string &error) {
    if (!check_type_common_metadata(def, type, error))
        return false;
    if (def.variants.size() != type.variants.size()) {
        error = "thread payload enum variant count mismatch for " +
                thread_type_label(type);
        return false;
    }
    for (std::size_t v = 0; v < def.variants.size(); ++v) {
        const variant_def &existing = def.variants[v];
        const thread_transfer_type_variant &incoming = type.variants[v];
        if (existing.name != incoming.name ||
            existing.fields.size() != incoming.fields.size()) {
            error = "thread payload enum variant mismatch for " +
                    thread_type_label(type) + ": " + incoming.name;
            return false;
        }
        for (std::size_t f = 0; f < existing.fields.size(); ++f) {
            const field_def &existing_field = existing.fields[f];
            const thread_transfer_type_field &incoming_field =
                incoming.fields[f];
            if (existing_field.name != incoming_field.name ||
                !type_constraint_equal(&existing_field.type,
                                       &incoming_field.type) ||
                existing_field.has_default != incoming_field.has_default ||
                existing_field.implicit_default !=
                    incoming_field.implicit_default ||
                existing_field.type_omitted != incoming_field.type_omitted) {
                error = "thread payload enum field mismatch for " +
                        thread_type_label(type) + ": " + incoming.name + "." +
                        incoming_field.name;
                return false;
            }
        }
    }
    return true;
}

/*
 * Publish parsed type records into the process-wide registry.  Existing
 * types must match the transferred metadata exactly; a same-name type with
 * a different layout is rejected instead of silently reused.
 */
bool register_thread_types(const std::vector<thread_transfer_type> &types,
                           std::string &error) {
    /* Validate every collision before publishing anything, so a mismatched
     * type cannot leave earlier declarations behind. */
    for (const thread_transfer_type &type : types) {
        if (type.is_enum) {
            enum_def *existing =
                structtype_find_enum(type.source.c_str(), type.name.c_str());
            if (existing && !check_enum_metadata(*existing, type, error))
                return false;
        } else {
            struct_def *existing = structtype_find_struct(
                type.source.c_str(), type.name.c_str());
            if (existing && !check_struct_metadata(*existing, type, error))
                return false;
        }
    }
    std::vector<struct_def *> declared_structs;
    std::vector<enum_def *> declared_enums;
    auto rollback_declared = [&]() {
        for (auto it = declared_enums.rbegin(); it != declared_enums.rend();
             ++it)
            structtype_rollback_enum(*it);
        for (auto it = declared_structs.rbegin();
             it != declared_structs.rend(); ++it)
            structtype_rollback_struct(*it);
    };
    for (const thread_transfer_type &type : types) {
        if (type.is_enum) {
            enum_def *existing =
                structtype_find_enum(type.source.c_str(), type.name.c_str());
            if (existing) {
                if (!check_enum_metadata(*existing, type, error)) {
                    rollback_declared();
                    return false;
                }
                continue;
            }
            std::vector<variant_meta> variants;
            variants.reserve(type.variants.size());
            for (const thread_transfer_type_variant &variant : type.variants) {
                variant_meta meta;
                meta.name = variant.name;
                meta.fields.reserve(variant.fields.size());
                for (const thread_transfer_type_field &field :
                     variant.fields) {
                    field_meta entry;
                    entry.name = field.name;
                    entry.type = field.type;
                    entry.implicit_default = field.implicit_default;
                    entry.type_omitted = field.type_omitted;
                    meta.fields.push_back(std::move(entry));
                }
                variants.push_back(std::move(meta));
            }
            std::string declare_error;
            if (!declare_enum_meta(
                    type.source.c_str(), type.package.c_str(),
                    type.module.c_str(), type.name.c_str(), type.exported,
                    type.generic_params, type.generic_defaults,
                    type.generic_constraints, variants, nullptr,
                    declare_error)) {
                error = declare_error.empty()
                            ? "cannot register thread payload enum type"
                            : declare_error;
                rollback_declared();
                return false;
            }
            if (enum_def *declared = structtype_find_enum(
                    type.source.c_str(), type.name.c_str()))
                declared_enums.push_back(declared);
        } else {
            struct_def *existing = structtype_find_struct(
                type.source.c_str(), type.name.c_str());
            if (existing) {
                if (!check_struct_metadata(*existing, type, error)) {
                    rollback_declared();
                    return false;
                }
                continue;
            }
            std::vector<field_meta> fields;
            fields.reserve(type.fields.size());
            for (const thread_transfer_type_field &field : type.fields) {
                field_meta entry;
                entry.name = field.name;
                entry.type = field.type;
                entry.implicit_default = field.implicit_default;
                entry.type_omitted = field.type_omitted;
                fields.push_back(std::move(entry));
            }
            std::string declare_error;
            if (!declare_struct_meta(
                    type.source.c_str(), type.package.c_str(),
                    type.module.c_str(), type.name.c_str(), type.exported,
                    type.generic_params, type.generic_defaults,
                    type.generic_constraints, fields, nullptr,
                    declare_error)) {
                error = declare_error.empty()
                            ? "cannot register thread payload struct type"
                            : declare_error;
                rollback_declared();
                return false;
            }
            if (struct_def *declared = structtype_find_struct(
                    type.source.c_str(), type.name.c_str()))
                declared_structs.push_back(declared);
        }
    }
    return true;
}


struct transfer_write_memo {
    std::unordered_map<const thread_transfer_container *, uint32_t> containers;
    std::unordered_set<const thread_transfer_container *> active;
    uint32_t next_container = 0;
};

struct transfer_read_memo {
    std::vector<std::shared_ptr<thread_transfer_container>> containers;
    std::vector<bool> ready;
};

bool write_transfer(
    writer &out, const thread_transfer_value &value,
    const std::unordered_map<const thread_transfer_function *, uint32_t> &ids,
    transfer_write_memo &memo, int depth, std::string &error) {
    if (depth > kMaxDepth) {
        error = "thread payload function nesting is too deep";
        return false;
    }
    switch (value.kind) {
        case thread_transfer_value::Kind::Null:
            out.u8(0);
            return true;
        case thread_transfer_value::Kind::Data:
            out.u8(1);
            return write_value(out, value.data.get(), depth + 1, error);
        case thread_transfer_value::Kind::Namespace:
            out.u8(2);
            out.u32((uint32_t)value.fields.size());
            for (const auto &field : value.fields) {
                if (!field.value) {
                    error = "thread payload namespace field is null";
                    return false;
                }
                out.str(field.name);
                if (!write_transfer(out, *field.value, ids, memo, depth + 1,
                                    error))
                    return false;
            }
            return true;
        case thread_transfer_value::Kind::Function: {
            out.u8(3);
            auto it = ids.find(value.function.get());
            if (it == ids.end()) {
                error = "thread payload refers to an unknown function";
                return false;
            }
            out.u32(it->second);
            return true;
        }
        case thread_transfer_value::Kind::Heap: {
            if (!value.heap) {
                error = "invalid thread payload heap";
                return false;
            }
            out.u8(4);
            if (!write_transfer(out, value.heap->less, ids, memo, depth + 1,
                                error))
                return false;
            out.u32(value.heap->root);
            out.u64(value.heap->size);
            out.u32((uint32_t)value.heap->nodes.size());
            for (const thread_transfer_heap_node &node :
                 value.heap->nodes) {
                if (!write_transfer(out, node.value, ids, memo, depth + 1,
                                    error))
                    return false;
                out.u32(node.rank);
                out.u32(node.left);
                out.u32(node.right);
            }
            return true;
        }
        case thread_transfer_value::Kind::Container: {
            if (!value.container) {
                error = "invalid thread payload container";
                return false;
            }
            const thread_transfer_container *raw = value.container.get();
            if (memo.active.count(raw)) {
                error = "cyclic thread payload container";
                return false;
            }
            auto found = memo.containers.find(raw);
            if (found != memo.containers.end()) {
                out.u8(6);
                out.u32(found->second);
                return true;
            }
            if (memo.next_container == UINT32_MAX) {
                error = "thread payload has too many containers";
                return false;
            }
            const uint32_t index = memo.next_container++;
            memo.containers.emplace(raw, index);
            memo.active.insert(raw);
            out.u8(5);
            out.u8((uint8_t)value.container->kind);
            bool ok = true;
            if (value.container->kind ==
                thread_transfer_container::Kind::Dict) {
                out.u64(value.container->capacity);
                out.u32((uint32_t)value.container->entries.size());
                for (const auto &entry : value.container->entries) {
                    if (!write_transfer(out, entry.first, ids, memo,
                                        depth + 1, error) ||
                        !write_transfer(out, entry.second, ids, memo,
                                        depth + 1, error)) {
                        ok = false;
                        break;
                    }
                }
            } else {
                out.u32((uint32_t)value.container->items.size());
                for (const thread_transfer_value &item :
                     value.container->items) {
                    if (!write_transfer(out, item, ids, memo, depth + 1,
                                        error)) {
                        ok = false;
                        break;
                    }
                }
            }
            memo.active.erase(raw);
            return ok;
        }
    }
    error = "invalid thread payload transfer kind";
    return false;
}

bool read_transfer(
    reader &in,
    const std::vector<std::shared_ptr<thread_transfer_function>> &functions,
    transfer_read_memo &memo, thread_transfer_value &value, int depth,
    std::string &error) {
    if (depth > kMaxDepth) {
        error = "thread payload function nesting is too deep";
        return false;
    }
    uint8_t kind = 0;
    if (!in.u8(kind)) {
        error = in.error;
        return false;
    }
    switch (kind) {
        case 0:
            value = thread_transfer_value();
            return true;
        case 1: {
            value_owner data;
            if (!read_value(in, data, depth + 1, error))
                return false;
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Data;
            value.data = take_owned(data);
            return true;
        }
        case 2: {
            uint32_t count = 0;
            if (!in.count(count)) {
                error = in.error;
                return false;
            }
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Namespace;
            value.fields.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                std::string name;
                if (!in.str(name)) {
                    error = in.error;
                    return false;
                }
                thread_transfer_value field;
                if (!read_transfer(in, functions, memo, field, depth + 1,
                                   error))
                    return false;
                thread_transfer_field item;
                item.name = std::move(name);
                item.value =
                    std::make_shared<thread_transfer_value>(std::move(field));
                value.fields.push_back(std::move(item));
            }
            return true;
        }
        case 3: {
            uint32_t index = 0;
            if (!in.u32(index)) {
                error = in.error;
                return false;
            }
            if (index >= functions.size()) {
                error = "thread payload function index is out of range";
                return false;
            }
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Function;
            value.function = functions[index];
            return true;
        }
        case 4: {
            std::shared_ptr<thread_transfer_heap> heap =
                std::make_shared<thread_transfer_heap>();
            if (!read_transfer(in, functions, memo, heap->less, depth + 1,
                               error))
                return false;
            uint32_t node_count = 0;
            if (!in.u32(heap->root) || !in.u64(heap->size) ||
                !in.count(node_count)) {
                error = in.error;
                return false;
            }
            heap->nodes.resize(node_count);
            for (uint32_t i = 0; i < node_count; ++i) {
                thread_transfer_heap_node &node = heap->nodes[i];
                if (!read_transfer(in, functions, memo, node.value,
                                   depth + 1, error) ||
                    !in.u32(node.rank) || !in.u32(node.left) ||
                    !in.u32(node.right)) {
                    if (error.empty())
                        error = in.error;
                    return false;
                }
                if ((node.left != UINT32_MAX && node.left >= node_count) ||
                    (node.right != UINT32_MAX && node.right >= node_count)) {
                    error = "thread payload heap child index is out of range";
                    return false;
                }
            }
            if (node_count == 0) {
                if (heap->root != UINT32_MAX) {
                    error = "thread payload heap root is out of range";
                    return false;
                }
            } else if (heap->root >= node_count) {
                error = "thread payload heap root is out of range";
                return false;
            }
            if (node_count > 0) {
                std::vector<uint8_t> state(node_count, 0);
                std::vector<std::pair<uint32_t, bool>> stack;
                stack.emplace_back(heap->root, false);
                while (!stack.empty()) {
                    uint32_t index = stack.back().first;
                    bool exiting = stack.back().second;
                    stack.pop_back();
                    if (exiting) {
                        state[index] = 2;
                        continue;
                    }
                    if (state[index] == 1) {
                        error = "thread payload heap contains a cycle";
                        return false;
                    }
                    if (state[index] == 2)
                        continue;
                    state[index] = 1;
                    stack.emplace_back(index, true);
                    const thread_transfer_heap_node &node =
                        heap->nodes[index];
                    if (node.left != UINT32_MAX)
                        stack.emplace_back(node.left, false);
                    if (node.right != UINT32_MAX)
                        stack.emplace_back(node.right, false);
                }
            }
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Heap;
            value.heap = std::move(heap);
            return true;
        }
        case 5: {
            uint8_t raw_kind = 0;
            if (!in.u8(raw_kind)) {
                error = in.error;
                return false;
            }
            if (raw_kind > (uint8_t)thread_transfer_container::Kind::Deque) {
                error = "invalid thread payload container kind";
                return false;
            }
            std::shared_ptr<thread_transfer_container> container =
                std::make_shared<thread_transfer_container>();
            container->kind = (thread_transfer_container::Kind)raw_kind;
            const std::size_t slot = memo.containers.size();
            memo.containers.push_back(container);
            memo.ready.push_back(false);
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Container;
            value.container = container;
            if (container->kind == thread_transfer_container::Kind::Dict) {
                uint64_t capacity = 0;
                uint32_t count = 0;
                if (!in.u64(capacity) || !in.count(count)) {
                    error = in.error;
                    return false;
                }
                container->capacity = capacity;
                container->entries.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    thread_transfer_value key;
                    thread_transfer_value item;
                    if (!read_transfer(in, functions, memo, key, depth + 1,
                                       error) ||
                        !read_transfer(in, functions, memo, item, depth + 1,
                                       error))
                        return false;
                    container->entries.emplace_back(std::move(key),
                                                    std::move(item));
                }
            } else {
                uint32_t count = 0;
                if (!in.count(count)) {
                    error = in.error;
                    return false;
                }
                container->items.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    thread_transfer_value item;
                    if (!read_transfer(in, functions, memo, item, depth + 1,
                                       error))
                        return false;
                    container->items.push_back(std::move(item));
                }
            }
            memo.ready[slot] = true;
            return true;
        }
        case 6: {
            uint32_t index = 0;
            if (!in.u32(index)) {
                error = in.error;
                return false;
            }
            if (index >= memo.containers.size() ||
                !memo.containers[index] || !memo.ready[index]) {
                error = "invalid thread payload container backreference";
                return false;
            }
            value = thread_transfer_value();
            value.kind = thread_transfer_value::Kind::Container;
            value.container = memo.containers[index];
            return true;
        }
        default:
            error = "invalid thread payload transfer tag";
            return false;
    }
}


bool build_decl_function(const std::shared_ptr<function_code> &code,
                         const char *what,
                         std::shared_ptr<thread_transfer_function> &out,
                         std::string &error,
                         type_collect_context *context) {
    if (!code) {
        out.reset();
        return true;
    }
    ski::intrusive_ptr<function_def> def = ski::make_intrusive<function_def>();
    def->code = code;
    return build_simple_function(def, what, out, error, context, true);
}

bool prepare_inline_functions(const ski::bc::BytecodeIr &ir,
                              type_collect_context *context,
                              std::string &error) {
    static SKI_THREAD_LOCAL std::unordered_set<const ski::bc::BytecodeIr *> visiting;
    if (!visiting.insert(&ir).second)
        return true;
    struct visiting_guard {
        std::unordered_set<const ski::bc::BytecodeIr *> &set;
        const ski::bc::BytecodeIr *ir;
        ~visiting_guard() { set.erase(ir); }
    } guard{visiting, &ir};

    auto prepare = [&](const std::shared_ptr<function_code> &code,
                       const char *what) -> bool {
        if (!code || g_inline_function_payloads.count(code.get()))
            return true;
        std::shared_ptr<thread_transfer_function> function;
        if (!build_decl_function(code, what, function, error, context))
            return false;
        g_inline_function_payloads.emplace(code.get(), function);
        if (!prepare_inline_functions(*function->ir, context, error))
            return false;
        for (const ski::bc::BytecodeIrPtr &default_proto : function->defaults) {
            if (default_proto &&
                !prepare_inline_functions(*default_proto, context, error))
                return false;
        }
        if (function->pattern_proto &&
            !prepare_inline_functions(*function->pattern_proto, context,
                                      error))
            return false;
        return true;
    };
    for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields) {
            if (!prepare(field.default_code, "struct field default"))
                return false;
        }
    }
    for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields) {
                if (!prepare(field.default_code, "enum field default"))
                    return false;
            }
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods) {
            if (!prepare(method.code, "proto default method"))
                return false;
        }
    }
    for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods) {
            if (!prepare(method.code, "impl method"))
                return false;
        }
    }
    for (const ski::bc::Constant &constant : ir.consts) {
        if (!prepare(constant.function, "nested function"))
            return false;
    }
    for (const std::shared_ptr<const ski::bc::BytecodeIr> &defer :
         ir.defer_protos) {
        if (defer && !prepare_inline_functions(*defer, context, error))
            return false;
    }
    return true;
}

bool write_default_protos(writer &out,
                          const std::vector<ski::bc::BytecodeIrPtr> &defaults,
                          std::string &error) {
    out.u32((uint32_t)defaults.size());
    for (const ski::bc::BytecodeIrPtr &ir : defaults) {
        out.u8(ir ? 1 : 0);
        if (ir && !write_thread_proto(out, *ir, error))
            return false;
    }
    return true;
}

bool read_default_protos(reader &in,
                         std::vector<ski::bc::BytecodeIrPtr> &defaults,
                         std::string &error) {
    uint32_t count = 0;
    if (!in.count(count)) {
        error = in.error;
        return false;
    }
    defaults.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t present = 0;
        if (!in.u8(present)) {
            error = in.error;
            return false;
        }
        if (!present) {
            defaults.push_back(nullptr);
            continue;
        }
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        if (!read_thread_proto(in, ir, error))
            return false;
        defaults.push_back(std::move(ir));
    }
    return true;
}

bool write_inline_function(writer &out,
                           const std::shared_ptr<function_code> &code,
                           const char *what,
                           type_collect_context *context,
                           std::string &error) {
    out.u8(code ? 1 : 0);
    if (!code)
        return true;
    std::shared_ptr<thread_transfer_function> function;
    auto prepared = g_inline_function_payloads.find(code.get());
    if (prepared != g_inline_function_payloads.end())
        function = prepared->second;
    else if (!build_decl_function(code, what, function, error, context))
        return false;
    if (!write_thread_proto(out, *function->ir, error))
        return false;
    std::unordered_map<const thread_transfer_function *, uint32_t> no_functions;
    transfer_write_memo transfer_memo;
    out.u32((uint32_t)function->captures.size());
    for (const thread_transfer_value &capture : function->captures) {
        if (!write_transfer(out, capture, no_functions, transfer_memo, 0,
                            error))
            return false;
    }
    out.u32((uint32_t)code->upvalue_slots.size());
    for (uint32_t slot : code->upvalue_slots)
        out.u32(slot);
    if (!write_default_protos(out, function->defaults, error))
        return false;
    out.u8(function->pattern_proto ? 1 : 0);
    if (function->pattern_proto &&
        !write_thread_proto(out, *function->pattern_proto, error))
        return false;
    out.u32((uint32_t)function->pattern_roots.size());
    for (uint32_t root : function->pattern_roots)
        out.u32(root);
    return true;
}

bool read_inline_function(reader &in, std::shared_ptr<function_code> &code,
                          std::string &error) {
    uint8_t present = 0;
    if (!in.u8(present)) {
        error = in.error;
        return false;
    }
    if (!present) {
        code.reset();
        return true;
    }
    std::shared_ptr<thread_transfer_function> function =
        std::make_shared<thread_transfer_function>();
    std::shared_ptr<ski::bc::BytecodeIr> ir;
    if (!read_thread_proto(in, ir, error))
        return false;
    function->ir = ir;
    std::vector<std::shared_ptr<thread_transfer_function>> no_functions;
    transfer_read_memo transfer_memo;
    uint32_t capture_count = 0;
    if (!in.count(capture_count)) {
        error = in.error;
        return false;
    }
    function->captures.reserve(capture_count);
    for (uint32_t i = 0; i < capture_count; ++i) {
        thread_transfer_value capture;
        if (!read_transfer(in, no_functions, transfer_memo, capture, 0,
                           error))
            return false;
        function->captures.push_back(std::move(capture));
    }
    uint32_t slot_count = 0;
    if (!in.count(slot_count)) {
        error = in.error;
        return false;
    }
    function->upvalue_slots.reserve(slot_count);
    for (uint32_t i = 0; i < slot_count; ++i) {
        uint32_t slot = UINT32_MAX;
        if (!in.u32(slot)) {
            error = in.error;
            return false;
        }
        function->upvalue_slots.push_back(slot);
    }
    if (!read_default_protos(in, function->defaults, error))
        return false;
    uint8_t has_patterns = 0;
    if (!in.u8(has_patterns)) {
        error = in.error;
        return false;
    }
    if (has_patterns) {
        std::shared_ptr<ski::bc::BytecodeIr> pattern_proto;
        if (!read_thread_proto(in, pattern_proto, error))
            return false;
        function->pattern_proto = std::move(pattern_proto);
    }
    uint32_t root_count = 0;
    if (!in.count(root_count)) {
        error = in.error;
        return false;
    }
    function->pattern_roots.reserve(root_count);
    for (uint32_t i = 0; i < root_count; ++i) {
        uint32_t root = 0;
        if (!in.u32(root)) {
            error = in.error;
            return false;
        }
        function->pattern_roots.push_back(root);
    }
    code = ski_vm_make_transferred_function_code(*function, error);
    return code != nullptr;
}

bool is_declaration_function(const ski::bc::BytecodeIr &ir,
                             const function_code *code) {
    if (!code)
        return false;
    for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields) {
            if (field.default_code.get() == code)
                return true;
        }
    }
    for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields) {
                if (field.default_code.get() == code)
                    return true;
            }
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods) {
            if (method.code.get() == code)
                return true;
        }
    }
    for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods) {
            if (method.code.get() == code)
                return true;
        }
    }
    return false;
}

ski::bc::codec::bytecode_ir_codec_hooks make_proto_hooks() {
    ski::bc::codec::bytecode_ir_codec_hooks hooks;
    hooks.write_value =
        [](writer &out, const struct value_t *value, int depth,
           std::string &error) {
            return write_value(out, value, depth, error);
        };
    hooks.read_value = [](reader &in, value_owner &value, int depth,
                          std::string &error) {
        return read_value(in, value, depth, error);
    };
    hooks.write_type = [](writer &out,
                          const struct type_constraint *type) {
        return write_type(out, type);
    };
    hooks.read_type = [](reader &in, owned_type &type,
                         std::string &error) {
        return read_type_ptr(in, type, error);
    };
    hooks.read_type_value = [](reader &in, struct type_constraint &type,
                               std::string &error) {
        return read_type_value(in, type, error);
    };
    hooks.write_function =
        [](writer &out, const std::shared_ptr<function_code> &code,
           const char *what, std::string &error) {
            return write_inline_function(out, code, what, nullptr, error);
        };
    hooks.read_function =
        [](reader &in, std::shared_ptr<function_code> &code,
           std::string &error) {
            return read_inline_function(in, code, error);
        };
    hooks.is_declaration_function =
        [](const ski::bc::BytecodeIr &ir, const function_code *code) {
            return is_declaration_function(ir, code);
        };
    return hooks;
}

bool write_thread_proto(writer &out, const ski::bc::BytecodeIr &ir,
                 std::string &error) {
    return ski::bc::codec::write_proto(out, ir, make_proto_hooks(),
                                       error);
}

bool read_thread_proto(reader &in, std::shared_ptr<ski::bc::BytecodeIr> &ir,
                std::string &error) {
    return ski::bc::codec::read_proto(in, ir, make_proto_hooks(),
                                      error);
}


void collect_transfer_impl(
    const thread_transfer_value &value,
    std::unordered_map<const thread_transfer_function *, uint32_t> &ids,
    std::vector<std::shared_ptr<thread_transfer_function>> &order,
    std::unordered_set<const thread_transfer_container *> &containers,
    int depth, bool &ok, std::string &error) {
    if (!ok)
        return;
    if (depth > kMaxDepth) {
        error = "thread payload function nesting is too deep";
        ok = false;
        return;
    }
    if (value.kind == thread_transfer_value::Kind::Function) {
        if (!value.function) {
            error = "invalid thread payload function";
            ok = false;
            return;
        }
        if (ids.count(value.function.get()))
            return;
        ids.emplace(value.function.get(), (uint32_t)order.size());
        order.push_back(value.function);
        for (const thread_transfer_value &capture :
             value.function->captures) {
            collect_transfer_impl(capture, ids, order, containers,
                                  depth + 1, ok, error);
            if (!ok)
                return;
        }
    } else if (value.kind == thread_transfer_value::Kind::Namespace) {
        for (const auto &field : value.fields) {
            if (!field.value || !ok)
                return;
            collect_transfer_impl(*field.value, ids, order, containers,
                                  depth + 1, ok, error);
            if (!ok)
                return;
        }
    } else if (value.kind == thread_transfer_value::Kind::Heap) {
        if (!value.heap) {
            error = "invalid thread payload heap";
            ok = false;
            return;
        }
        collect_transfer_impl(value.heap->less, ids, order, containers,
                              depth + 1, ok, error);
        if (!ok)
            return;
        for (const thread_transfer_heap_node &node : value.heap->nodes) {
            collect_transfer_impl(node.value, ids, order, containers,
                                  depth + 1, ok, error);
            if (!ok)
                return;
        }
    } else if (value.kind == thread_transfer_value::Kind::Container) {
        if (!value.container) {
            error = "invalid thread payload container";
            ok = false;
            return;
        }
        if (!containers.insert(value.container.get()).second)
            return;
        for (const thread_transfer_value &item : value.container->items) {
            collect_transfer_impl(item, ids, order, containers, depth + 1,
                                  ok, error);
            if (!ok)
                return;
        }
        for (const auto &entry : value.container->entries) {
            collect_transfer_impl(entry.first, ids, order, containers,
                                  depth + 1, ok, error);
            if (!ok)
                return;
            collect_transfer_impl(entry.second, ids, order, containers,
                                  depth + 1, ok, error);
            if (!ok)
                return;
        }
    }
}

void collect_transfer(
    const thread_transfer_value &value,
    std::unordered_map<const thread_transfer_function *, uint32_t> &ids,
    std::vector<std::shared_ptr<thread_transfer_function>> &order,
    int depth, bool &ok, std::string &error) {
    std::unordered_set<const thread_transfer_container *> containers;
    collect_transfer_impl(value, ids, order, containers, depth, ok, error);
}

bool build_thread_payload_types(
    const std::shared_ptr<thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<thread_transfer_module> &modules,
    std::unordered_map<const thread_transfer_function *, uint32_t> &ids,
    std::vector<std::shared_ptr<thread_transfer_function>> &order,
    std::vector<type_record> &type_order,
    std::vector<std::pair<std::string, thread_transfer_value>> &all_globals,
    std::string &error) {
    thread_transfer_value entry_value;
    entry_value.kind = thread_transfer_value::Kind::Function;
    entry_value.function = entry;
    bool ok = true;
    collect_transfer(entry_value, ids, order, 0, ok, error);
    if (!ok)
        return false;
    for (const auto &item : globals) {
        collect_transfer(item.second, ids, order, 0, ok, error);
        if (!ok)
            return false;
    }
    for (const auto &item : modules) {
        collect_transfer(item.value, ids, order, 0, ok, error);
        if (!ok)
            return false;
    }

    type_map types;
    all_globals = globals;
    std::unordered_set<std::string> global_names;
    for (const auto &item : globals)
        global_names.insert(item.first);
    type_collect_context context{&all_globals, &global_names};

    auto collect_defaults =
        [&](const std::shared_ptr<thread_transfer_function> &function)
        -> bool {
        for (const ski::bc::BytecodeIrPtr &default_proto : function->defaults) {
            if (default_proto &&
                !collect_proto_types(*default_proto, types, type_order, 0,
                                     error, &context))
                return false;
        }
        return true;
    };

    auto collect_all_types = [&]() -> bool {
        for (const auto &function : order) {
            if (!collect_proto_types(*function->ir, types, type_order, 0,
                                     error, &context))
                return false;
            if (!collect_defaults(function))
                return false;
            for (const thread_transfer_value &capture :
                 function->captures) {
                if (!collect_transfer_types(capture, types, type_order, 0,
                                            error, &context))
                    return false;
            }
        }
        for (const auto &entry : g_inline_function_payloads) {
            const std::shared_ptr<thread_transfer_function> &function =
                entry.second;
            if (!function || !function->ir)
                continue;
            if (!collect_proto_types(*function->ir, types, type_order, 0,
                                     error, &context))
                return false;
            if (!collect_defaults(function))
                return false;
            for (const thread_transfer_value &capture : function->captures) {
                if (!collect_transfer_types(capture, types, type_order, 0,
                                            error, &context))
                    return false;
            }
        }
        for (std::size_t i = 0; i < all_globals.size(); ++i) {
            if (!collect_transfer_types(all_globals[i].second, types,
                                        type_order, 0, error, &context))
                return false;
        }
        for (const auto &item : modules) {
            if (!collect_transfer_types(item.value, types, type_order, 0,
                                        error, &context))
                return false;
        }
        for (std::size_t i = 0; i < type_order.size(); ++i) {
            const type_record &record = type_order[i];
            for (const auto &method : record.methods) {
                if (!method.second)
                    continue;
                for (const thread_transfer_value &capture :
                     method.second->captures) {
                    if (!collect_transfer_types(capture, types, type_order, 0,
                                                error, &context))
                        return false;
                }
            }
            for (const auto &field_default : record.field_defaults) {
                if (!field_default.second)
                    continue;
                for (const thread_transfer_value &capture :
                     field_default.second->captures) {
                    if (!collect_transfer_types(capture, types, type_order, 0,
                                                error, &context))
                        return false;
                }
            }
        }
        return true;
    };

    std::size_t last_order = 0;
    std::size_t last_types = 0;
    std::size_t last_globals = 0;
    for (int pass = 0; pass < 8; ++pass) {
        for (const auto &function : order) {
            if (!prepare_inline_functions(*function->ir, &context, error))
                return false;
        }
        std::vector<std::shared_ptr<thread_transfer_function>> inline_functions;
        inline_functions.reserve(g_inline_function_payloads.size());
        for (const auto &entry : g_inline_function_payloads)
            inline_functions.push_back(entry.second);
        for (const auto &function : inline_functions) {
            if (!prepare_inline_functions(*function->ir, &context, error))
                return false;
        }
        if (!collect_all_types())
            return false;
        for (const type_record &record : type_order) {
            thread_transfer_value wrapper;
            wrapper.kind = thread_transfer_value::Kind::Function;
            for (const auto &method : record.methods) {
                wrapper.function = method.second;
                collect_transfer(wrapper, ids, order, 0, ok, error);
                if (!ok)
                    return false;
            }
            for (const auto &field_default : record.field_defaults) {
                wrapper.function = field_default.second;
                collect_transfer(wrapper, ids, order, 0, ok, error);
                if (!ok)
                    return false;
            }
        }
        for (const auto &item : all_globals) {
            collect_transfer(item.second, ids, order, 0, ok, error);
            if (!ok)
                return false;
        }
        if (order.size() == last_order && type_order.size() == last_types &&
            all_globals.size() == last_globals)
            break;
        last_order = order.size();
        last_types = type_order.size();
        last_globals = all_globals.size();
    }
    return true;
}

} // namespace

bool ski_vm_encode_thread_proto_payload(const ski::bc::BytecodeIr &ir,
                                        std::string &bytes,
                                        std::string &error) {
    g_inline_function_payloads.clear();
    struct inline_map_guard {
        ~inline_map_guard() { g_inline_function_payloads.clear(); }
    } guard;
    if (!prepare_inline_functions(ir, nullptr, error))
        return false;
    writer out;
    if (!write_thread_proto(out, ir, error))
        return false;
    bytes = std::move(out.data);
    return true;
}

bool ski_vm_decode_thread_proto_payload(std::string_view bytes,
                                        std::shared_ptr<ski::bc::BytecodeIr> &ir,
                                        std::string &error) {
    reader in(bytes);
    if (!read_thread_proto(in, ir, error))
        return false;
    if (in.pos != in.data.size()) {
        ski::bc::bytecode_requirements requirements;
        ski::bc::compat_result result = ski::bc::compat_result::Ok;
        std::string compat_error;
        if (!ski::bc::parse_compat_extension_block(in.data, in.pos,
                                                   in.data.size(),
                                                   requirements, result,
                                                   compat_error)) {
            if (result == ski::bc::compat_result::TooNew)
                error = compat_error;
            else
                error = "trailing bytes in BytecodeIr payload";
            return false;
        }
        const ski::bc::compat_result requirements_result =
            ski::bc::check_compat_requirements(
                requirements, ski::bc::store::kProtoAbiVersion,
                ski::bc::store::kMinSupportedProtoAbiVersion,
                ski::bc::store::kProtoAbiVersion);
        if (requirements_result == ski::bc::compat_result::TooNew) {
            error = "BytecodeIr payload requires a newer runtime";
            return false;
        }
        if (requirements_result == ski::bc::compat_result::TooOld) {
            error = "BytecodeIr payload ABI is no longer supported";
            return false;
        }
        in.pos = in.data.size();
    }
    return true;
}

#ifndef SKI_NATIVE_AOT_RUNTIME
bool ski_vm_encode_proto_payload(const ski::bc::BytecodeIr &ir,
                                 std::string &bytes, std::string &error) {
    return ski_vm_encode_thread_proto_payload(ir, bytes, error);
}

bool ski_vm_decode_proto_payload(std::string_view bytes,
                                 std::shared_ptr<ski::bc::BytecodeIr> &ir,
                                 std::string &error) {
    return ski_vm_decode_thread_proto_payload(bytes, ir, error);
}
#endif

#ifndef SKI_NATIVE_AOT_RUNTIME
/* SKPR Bytecode Entry Transport payload encoder (STTH format). */
bool ski_vm_serialize_thread_payload(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::string &bytes, std::string &error) {
    if (!ski_vm_skpr_bytecode_entry_allowed()) {
        error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
                "Transport is disabled; build a --level=native image";
        return false;
    }
    if (!entry || !entry->ir) {
        error = "invalid thread payload entry";
        return false;
    }
    g_inline_function_payloads.clear();
    struct inline_map_guard {
        ~inline_map_guard() { g_inline_function_payloads.clear(); }
    } inline_guard;
    std::unordered_map<const thread_transfer_function *, uint32_t> ids;
    std::vector<std::shared_ptr<thread_transfer_function>> order;
    std::vector<type_record> type_order;
    std::vector<std::pair<std::string, thread_transfer_value>> all_globals;
    if (!build_thread_payload_types(entry, globals, modules, ids, order,
                                    type_order, all_globals, error))
        return false;

    writer out;
    transfer_write_memo transfer_memo;
    out.u32(kStthPayloadMagic);
    out.u32(kStthPayloadVersion);
    out.u32(kStthEndianMarker);
    if (!write_type_metadata(out, type_order, ids, error))
        return false;
    out.u32((uint32_t)order.size());

    /* Function metadata first so captures can reference any function. */
    for (const auto &function : order) {
        out.str(function->name);
        if (!write_thread_proto(out, *function->ir, error))
            return false;
    }
    for (const auto &function : order) {
        out.u32((uint32_t)function->captures.size());
        for (const thread_transfer_value &capture : function->captures) {
            if (!write_transfer(out, capture, ids, transfer_memo, 0, error))
                return false;
        }
        if (!write_default_protos(out, function->defaults, error))
            return false;
        out.u8(function->pattern_proto ? 1 : 0);
        if (function->pattern_proto &&
            !write_thread_proto(out, *function->pattern_proto, error))
            return false;
        out.u32((uint32_t)function->pattern_roots.size());
        for (uint32_t root : function->pattern_roots)
            out.u32(root);
    }

    auto entry_it = ids.find(entry.get());
    if (entry_it == ids.end()) {
        error = "thread payload entry is missing";
        return false;
    }
    out.u32(entry_it->second);

    out.u32((uint32_t)all_globals.size());
    for (const auto &item : all_globals) {
        out.str(item.first);
        if (!write_transfer(out, item.second, ids, transfer_memo, 0, error))
            return false;
    }
    out.u32((uint32_t)modules.size());
    for (const auto &item : modules) {
        out.str(item.key);
        out.str(item.path);
        out.str(item.base);
        if (!write_transfer(out, item.value, ids, transfer_memo, 0, error))
            return false;
    }
    bytes = std::move(out.data);
    return true;
}


#else
bool ski_vm_serialize_thread_payload(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::string &bytes, std::string &error) {
    (void)entry;
    (void)globals;
    (void)modules;
    bytes.clear();
    error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
            "Transport is disabled in this runtime; build a --level=native "
            "image";
    return false;
}
#endif

bool ski_vm_prepare_function_defaults(
    const ski::intrusive_ptr<struct function_def> &def,
    std::shared_ptr<struct thread_transfer_function> &payload,
    std::string &error) {
    if (!def || !def->code) {
        error = "function has no function code";
        return false;
    }
    if (!payload)
        payload = std::make_shared<struct thread_transfer_function>();
    return build_function_defaults(
        def, ("captured function " + def->code->name).c_str(),
        payload->defaults, error);
}

bool ski_vm_collect_thread_types(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types, std::string &error) {
    if (!entry || !entry->ir) {
        error = "invalid thread payload entry";
        return false;
    }
    g_inline_function_payloads.clear();
    struct inline_map_guard {
        ~inline_map_guard() { g_inline_function_payloads.clear(); }
    } inline_guard;
    std::unordered_map<const thread_transfer_function *, uint32_t> ids;
    std::vector<std::shared_ptr<thread_transfer_function>> order;
    std::vector<type_record> type_order;
    std::vector<std::pair<std::string, thread_transfer_value>> all_globals;
    if (!build_thread_payload_types(entry, globals, modules, ids, order,
                                    type_order, all_globals, error))
        return false;
    writer out;
    if (!write_type_metadata(out, type_order, ids, error))
        return false;
    reader in(out.data);
    if (!read_type_metadata(in, types, error))
        return false;
    for (thread_transfer_type &type : types) {
        for (thread_transfer_type_field &field : type.fields) {
            if (field.default_index == UINT32_MAX)
                continue;
            if (field.default_index >= order.size()) {
                error = "thread payload field default index is out of range";
                return false;
            }
            field.default_function = order[field.default_index];
        }
        for (thread_transfer_type_variant &variant : type.variants) {
            for (thread_transfer_type_field &field : variant.fields) {
                if (field.default_index == UINT32_MAX)
                    continue;
                if (field.default_index >= order.size()) {
                    error =
                        "thread payload field default index is out of range";
                    return false;
                }
                field.default_function = order[field.default_index];
            }
        }
        if (type.method_indices.size() != type.methods.size()) {
            error = "thread payload method table is inconsistent";
            return false;
        }
        for (std::size_t i = 0; i < type.methods.size(); ++i) {
            uint32_t index = type.method_indices[i];
            if (index >= order.size()) {
                error = "thread payload method index is out of range";
                return false;
            }
            type.methods[i].second = order[index];
        }
    }
    return true;
}

#ifndef SKI_NATIVE_AOT_RUNTIME
/* SKPR Bytecode Entry Transport payload decoder (STTH format). */
bool ski_vm_deserialize_thread_payload(
    const std::string &bytes,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error) {
    if (!ski_vm_skpr_bytecode_entry_allowed()) {
        error = "ipc.native_code_unavailable: SKPR Bytecode Entry "
                "Transport payloads are disabled; use a native --level=native "
                "entry descriptor";
        return false;
    }
    reader in(bytes);
    transfer_read_memo transfer_memo;
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t endian = 0;
    if (!in.u32(magic) || !in.u32(version) || !in.u32(endian)) {
        error = in.error;
        return false;
    }
    if (magic != kStthPayloadMagic) {
        error = "invalid thread payload header";
        return false;
    }
    if (version != kStthPayloadVersion) {
        error = "unsupported thread payload version";
        return false;
    }
    if (endian != kStthEndianMarker) {
        error = "unsupported thread payload byte order";
        return false;
    }
    if (!read_type_metadata(in, types, error))
        return false;
    if (!register_thread_types(types, error))
        return false;

    uint32_t function_count = 0;
    if (!in.count(function_count)) {
        error = in.error;
        return false;
    }
    std::vector<std::shared_ptr<thread_transfer_function>> functions;
    functions.reserve(function_count);
    for (uint32_t i = 0; i < function_count; ++i) {
        std::shared_ptr<thread_transfer_function> function =
            std::make_shared<thread_transfer_function>();
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        if (!in.str(function->name) || !read_thread_proto(in, ir, error)) {
            if (error.empty())
                error = in.error;
            return false;
        }
        function->ir = std::move(ir);
        functions.push_back(std::move(function));
    }
    for (uint32_t i = 0; i < function_count; ++i) {
        uint32_t capture_count = 0;
        if (!in.count(capture_count)) {
            error = in.error;
            return false;
        }
        functions[i]->captures.reserve(capture_count);
        for (uint32_t j = 0; j < capture_count; ++j) {
            thread_transfer_value capture;
            if (!read_transfer(in, functions, transfer_memo, capture, 0, error))
                return false;
            functions[i]->captures.push_back(std::move(capture));
        }
        if (!read_default_protos(in, functions[i]->defaults, error))
            return false;
        uint8_t has_patterns = 0;
        if (!in.u8(has_patterns)) {
            error = in.error;
            return false;
        }
        if (has_patterns) {
            std::shared_ptr<ski::bc::BytecodeIr> pattern_proto;
            if (!read_thread_proto(in, pattern_proto, error))
                return false;
            functions[i]->pattern_proto = std::move(pattern_proto);
        }
        uint32_t root_count = 0;
        if (!in.count(root_count)) {
            error = in.error;
            return false;
        }
        functions[i]->pattern_roots.reserve(root_count);
        for (uint32_t j = 0; j < root_count; ++j) {
            uint32_t root = 0;
            if (!in.u32(root)) {
                error = in.error;
                return false;
            }
            functions[i]->pattern_roots.push_back(root);
        }
    }
    for (thread_transfer_type &type : types) {
        for (thread_transfer_type_field &field : type.fields) {
            if (field.default_index == UINT32_MAX)
                continue;
            if (field.default_index >= functions.size()) {
                error = "thread payload field default index is out of range";
                return false;
            }
            field.default_function = functions[field.default_index];
        }
        for (thread_transfer_type_variant &variant : type.variants) {
            for (thread_transfer_type_field &field : variant.fields) {
                if (field.default_index == UINT32_MAX)
                    continue;
                if (field.default_index >= functions.size()) {
                    error =
                        "thread payload field default index is out of range";
                    return false;
                }
                field.default_function = functions[field.default_index];
            }
        }
        if (type.method_indices.size() != type.methods.size()) {
            error = "thread payload method table is inconsistent";
            return false;
        }
        for (std::size_t i = 0; i < type.methods.size(); ++i) {
            uint32_t index = type.method_indices[i];
            if (index >= functions.size()) {
                error = "thread payload method index is out of range";
                return false;
            }
            type.methods[i].second = functions[index];
        }
    }

    uint32_t entry_index = 0;
    if (!in.u32(entry_index)) {
        error = in.error;
        return false;
    }
    if (entry_index >= functions.size()) {
        error = "thread payload entry index is out of range";
        return false;
    }
    entry = functions[entry_index];

    uint32_t global_count = 0;
    if (!in.count(global_count)) {
        error = in.error;
        return false;
    }
    globals.clear();
    globals.reserve(global_count);
    for (uint32_t i = 0; i < global_count; ++i) {
        std::string name;
        thread_transfer_value value;
        if (!in.str(name) || !read_transfer(in, functions, transfer_memo, value, 0, error)) {
            if (error.empty())
                error = in.error;
            return false;
        }
        globals.emplace_back(std::move(name), std::move(value));
    }

    uint32_t module_count = 0;
    if (!in.count(module_count)) {
        error = in.error;
        return false;
    }
    modules.clear();
    modules.reserve(module_count);
    for (uint32_t i = 0; i < module_count; ++i) {
        thread_transfer_module source;
        if (!in.str(source.key) || !in.str(source.path) ||
            !in.str(source.base) ||
            !read_transfer(in, functions, transfer_memo, source.value, 0, error)) {
            if (error.empty())
                error = in.error;
            return false;
        }
        modules.push_back(std::move(source));
    }
    return true;
}

#else
bool ski_vm_deserialize_thread_payload(
    const std::string &bytes,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error) {
    (void)bytes;
    entry.reset();
    globals.clear();
    modules.clear();
    types.clear();
    error = "ipc.native_code_unavailable: SKPR Bytecode Entry Transport "
            "payloads are disabled in this runtime; use a native "
            "--level=native entry descriptor";
    return false;
}
#endif

namespace {

using ski::ipc::CodeId;
using ski::ipc::CodeRef;
using ski::ipc::EntryDescriptorMessage;
using ski::ipc::ErrorCode;
using ski::ipc::FunctionRef;
using ski::ipc::GlobalBinding;
using ski::ipc::ModuleBinding;
using ski::ipc::ProviderId;
using ski::ipc::ProviderKind;
using ski::ipc::ProviderRef;
using ski::ipc::TypeDesc;
using ski::ipc::TypeDescKind;
using ski::ipc::TypeFieldDesc;
using ski::ipc::TypeMethodDesc;
using ski::ipc::TypeVariantDesc;
using ski::ipc::ValueKind;
using ski::ipc::WireValue;

bool is_zero_provider_id(const ProviderId &id) {
    for (std::uint8_t byte : id.bytes) {
        if (byte != 0)
            return false;
    }
    return true;
}

bool get_current_provider_ref(ProviderRef &out, std::string &error) {
    ski::aot::native_provider *provider = ski::aot::active_native_provider();
    if (!provider) {
        error = "native IPC requires an active native provider";
        return false;
    }
    out = ProviderRef{};
    out.provider_id = provider->provider_id();
    if (is_zero_provider_id(out.provider_id)) {
        error = "active native provider has no provider id";
        return false;
    }
    const ski::bc::store::runtime_profile profile =
        ski::bc::store::current_runtime_profile();
    out.runtime_abi_hash = profile.runtime_abi_hash;
    out.helper_table_version =
        static_cast<std::uint32_t>(kSkiAotHelpersVersion);
    out.platform = profile.platform_key;
    const std::string &path = ski::bc::store::active_image_path();
    if (!path.empty()) {
        out.kind = ProviderKind::File;
        out.path = path;
        std::string image_bytes;
        if (!platform_read_file(path, image_bytes, error))
            return false;
        const std::string digest = ski_sha256_bytes(image_bytes);
        if (digest.size() != out.artifact_sha256.size()) {
            error = "cannot hash native provider artifact";
            return false;
        }
        std::memcpy(out.artifact_sha256.data(), digest.data(),
                    digest.size());
        out.has_artifact_sha256 = true;
    } else {
        out.kind = ProviderKind::EmbeddedSelf;
    }
    return true;
}

bool provider_profile_compatible(const ProviderRef &ref, std::string &error) {
    const ski::bc::store::runtime_profile profile =
        ski::bc::store::current_runtime_profile();
    if (ref.helper_table_version !=
        static_cast<std::uint32_t>(kSkiAotHelpersVersion)) {
        error = "native provider helper table version mismatch";
        return false;
    }
    if (ref.runtime_abi_hash != profile.runtime_abi_hash) {
        error = "native provider runtime ABI mismatch";
        return false;
    }
    if (ref.platform != profile.platform_key) {
        error = "native provider platform mismatch";
        return false;
    }
    return true;
}

bool provider_file_policy_allows(const std::string &path,
                                 std::string &error) {
    const char *allow = std::getenv("SKI_IPC_ALLOW_FILE_PROVIDERS");
    if (allow && *allow && (std::strcmp(allow, "0") == 0 ||
                            std::strcmp(allow, "false") == 0 ||
                            std::strcmp(allow, "off") == 0 ||
                            std::strcmp(allow, "no") == 0)) {
        error = "external native provider files are disabled by policy";
        return false;
    }
    const char *allowed = std::getenv("SKI_IPC_ALLOWED_PROVIDER_PATHS");
    if (allowed && *allowed) {
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        const std::string list(allowed);
        std::size_t start = 0;
        bool matched = false;
        while (start <= list.size()) {
            const std::size_t end = list.find(separator, start);
            const std::string candidate =
                end == std::string::npos
                    ? list.substr(start)
                    : list.substr(start, end - start);
            if (!candidate.empty() && candidate == path) {
                matched = true;
                break;
            }
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
        if (!matched) {
            error = "native provider path is not permitted by policy";
            return false;
        }
    }
    return true;
}

struct NativeProviderSession {
    std::vector<std::unique_ptr<ski::bc::store::application_image>>
        owned_images;
    std::unique_ptr<ski::aot::native_provider> owned_provider;
    bool installed_image = false;
    bool installed_provider = false;
    ski::aot::native_provider *previous_provider = nullptr;
    const ski::bc::store::application_image *previous_image = nullptr;
    std::string previous_image_path;

    ~NativeProviderSession() {
        if (installed_provider) {
            ski::aot::set_active_native_provider(previous_provider);
            installed_provider = false;
        }
        if (installed_image) {
            ski::bc::store::uninstall_active_image();
            if (previous_image)
                ski::bc::store::install_active_image(*previous_image);
            ski::bc::store::set_active_image_path(previous_image_path);
            installed_image = false;
        }
    }

    bool open(const ProviderRef &ref, std::string &error) {
        std::vector<ProviderRef> refs{ref};
        return open_all(refs, error);
    }

    bool open_all(const std::vector<ProviderRef> &refs, std::string &error) {
        if (refs.empty()) {
            error = "native provider list is empty";
            return false;
        }
        previous_provider = ski::aot::active_native_provider();
        previous_image = ski::bc::store::active_image();
        previous_image_path = ski::bc::store::active_image_path();
        auto composite = std::make_unique<ski::aot::native_provider>();
        std::string first_file_path;
        for (const ProviderRef &ref : refs) {
            if (!provider_profile_compatible(ref, error))
                return false;
            switch (ref.kind) {
                case ProviderKind::EmbeddedSelf:
                case ProviderKind::Preloaded: {
                    ski::aot::native_provider *provider = previous_provider;
                    if (!provider) {
                        error = "embedded native provider is not loaded";
                        return false;
                    }
                    if (provider->provider_id() != ref.provider_id) {
                        error = "native provider id mismatch";
                        return false;
                    }
                    if (!previous_image) {
                        error = "native provider has no active image";
                        return false;
                    }
                    composite->add_borrowed_component(provider,
                                                      ref.provider_id);
                    break;
                }
                case ProviderKind::File: {
                    if (ref.path.empty()) {
                        error = "native provider file path is empty";
                        return false;
                    }
                    if (!ref.has_artifact_sha256) {
                        error = "native provider artifact hash is required";
                        return false;
                    }
                    if (!provider_file_policy_allows(ref.path, error))
                        return false;
                    std::string image_bytes;
                    if (!platform_read_file(ref.path, image_bytes, error))
                        return false;
                    {
                        const std::string digest =
                            ski_sha256_bytes(image_bytes);
                        if (digest.size() != ref.artifact_sha256.size() ||
                            std::memcmp(digest.data(),
                                        ref.artifact_sha256.data(),
                                        digest.size()) != 0) {
                            error = "native provider artifact hash mismatch";
                            return false;
                        }
                    }
                    auto image = std::make_unique<
                        ski::bc::store::application_image>();
                    ski::bc::store::artifact_header expected;
                    ski::bc::store::apply_runtime_profile(expected);
                    expected.typecheck_mode =
                        static_cast<std::uint32_t>(ski::typecheck::mode());
                    if (!ski::bc::store::decode_image(image_bytes, expected,
                                                      *image, error))
                        return false;
                    if (image->native_provider.empty()) {
                        error = "application image has no native provider";
                        return false;
                    }
                    auto child =
                        std::make_unique<ski::aot::native_provider>();
                    if (!child->load_from_bytes(image->native_provider,
                                                error))
                        return false;
                    if (child->provider_id() != ref.provider_id) {
                        error = "native provider id mismatch";
                        return false;
                    }
                    if (first_file_path.empty())
                        first_file_path = ref.path;
                    composite->add_owned_component(std::move(child),
                                                   ref.provider_id);
                    owned_images.push_back(std::move(image));
                    break;
                }
                case ProviderKind::InheritedHandle:
                    error = "inherited native provider handles are not "
                            "supported";
                    return false;
            }
        }
        owned_provider = std::move(composite);
        if (!owned_images.empty()) {
            ski::bc::store::install_active_image(*owned_images.front());
            installed_image = true;
            ski::bc::store::set_active_image_path(first_file_path);
        }
        ski::aot::set_active_native_provider(owned_provider.get());
        installed_provider = true;
        return true;
    }
};

/* ------------------------------------------------------------------ */
/* Native entry encoder                                                */
/* ------------------------------------------------------------------ */

struct NativeEncodeContext {
    const std::vector<type_record> *types = nullptr;
    std::unordered_map<const struct_def *, std::uint32_t> struct_indices;
    std::unordered_map<const enum_def *, std::uint32_t> enum_indices;
    ski::aot::native_provider *provider = nullptr;
    std::uint32_t provider_index = 0;
    /* Shared-node memoization keeps DAG captures/payloads linear on the
     * wire instead of expanding them into a tree. */
    std::unordered_map<const void *, std::uint32_t> data_refs;
    std::unordered_map<const thread_transfer_container *, std::uint32_t>
        container_refs;
    std::unordered_set<const void *> active_data_refs;
    std::unordered_set<const thread_transfer_container *> active_containers;
    std::uint32_t next_shared_index = 0;
};

bool encode_native_function_ref(
    const std::shared_ptr<thread_transfer_function> &function,
    FunctionRef &out, NativeEncodeContext &context, int depth,
    std::string &error);
bool encode_native_transfer(const thread_transfer_value &value,
                            WireValue &out, NativeEncodeContext &context,
                            int depth, std::string &error);
bool encode_native_data(const struct value_t *value, WireValue &out,
                        NativeEncodeContext &context, int depth,
                        std::string &error);

bool encode_native_function_ref(
    const std::shared_ptr<thread_transfer_function> &function,
    FunctionRef &out, NativeEncodeContext &context, int depth,
    std::string &error) {
    if (!function || !function->ir) {
        error = "native IPC function has no compiled body";
        return false;
    }
    if (depth > kMaxDepth) {
        error = "native IPC function graph is too deep";
        return false;
    }
    CodeId id;
    if (function->ir->has_native_code_id) {
        id.bytes = function->ir->native_code_id;
    } else {
        ski::ipc::ProtoLayout layout;
        layout.upvalue_slots = function->upvalue_slots;
        const std::size_t param_count =
            function->ir->nparams > 0
                ? static_cast<std::size_t>(function->ir->nparams)
                : 0u;
        layout.default_present.assign(param_count, 0);
        layout.default_ids.resize(param_count);
        for (std::size_t i = 0;
             i < function->defaults.size() && i < param_count; ++i) {
            if (!function->defaults[i])
                continue;
            layout.default_present[i] = 1;
            layout.default_ids[i] =
                ski::ipc::code_id_from_proto(*function->defaults[i]);
        }
        if (function->pattern_proto) {
            layout.has_pattern = true;
            layout.pattern_id =
                ski::ipc::code_id_from_proto(*function->pattern_proto);
            layout.pattern_roots = function->pattern_roots;
        }
        id = ski::ipc::code_id_from_proto(*function->ir, layout);
    }
    if (!context.provider->find_code_at(context.provider_index, id)) {
        error = "function has no native entry in the active provider: " +
                function->name;
        return false;
    }
    out = FunctionRef{};
    out.code.provider_index = context.provider_index;
    out.code.code_id = id;
    out.upvalue_names = function->ir->upvalues;
    out.captures.reserve(function->captures.size());
    for (const thread_transfer_value &capture : function->captures) {
        WireValue wire_capture;
        if (!encode_native_transfer(capture, wire_capture, context, depth + 1,
                                    error))
            return false;
        out.captures.push_back(std::move(wire_capture));
    }
    return true;
}

bool encode_native_data_impl(const struct value_t *value, WireValue &out,
                             NativeEncodeContext &context, int depth,
                             std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC data value is too deep";
        return false;
    }
    out = WireValue{};
    if (!value) {
        out.kind = ValueKind::Null;
        return true;
    }
    switch (value->type) {
        case T_null:
            out.kind = ValueKind::Null;
            return true;
        case T_bool:
            out.kind = ((const bool_value_t *)value)->value
                           ? ValueKind::True
                           : ValueKind::False;
            return true;
        case T_int:
            out.kind = ValueKind::Int;
            out.int_value = ((const int_value_t *)value)->value;
            return true;
        case T_float:
            out.kind = ValueKind::Float;
            out.float_value = ((const float_value_t *)value)->value;
            return true;
        case T_char:
            out.kind = ValueKind::Char;
            out.char_value = ((const char_value_t *)value)->value;
            return true;
        case T_byte:
            out.kind = ValueKind::Byte;
            out.byte_value =
                static_cast<std::uint8_t>(((const byte_value_t *)value)->value);
            return true;
        case T_string:
            out.kind = ValueKind::String;
            out.text = ((const string_value_t *)value)->value;
            return true;
        case T_bytes:
            out.kind = ValueKind::Bytes;
            out.text = ((const bytes_value_t *)value)->value.read();
            return true;
        case T_list: {
            const list_value_t *list = (const list_value_t *)value;
            out.kind = ValueKind::List;
            for (const value_t *item : list->payload->items) {
                WireValue wire_item;
                if (!encode_native_data(item, wire_item, context, depth + 1,
                                        error))
                    return false;
                out.items.push_back(std::move(wire_item));
            }
            return true;
        }
        case T_dict: {
            const dict_value_t *dict = (const dict_value_t *)value;
            out.kind = ValueKind::Dict;
            for (const auto &entry : dict->payload->items) {
                WireValue key;
                WireValue item;
                if (!encode_native_data(entry.first, key, context, depth + 1,
                                        error) ||
                    !encode_native_data(entry.second, item, context,
                                        depth + 1, error))
                    return false;
                out.keys.push_back(std::move(key));
                out.values.push_back(std::move(item));
            }
            return true;
        }
        case T_set: {
            const set_value_t *set = (const set_value_t *)value;
            out.kind = ValueKind::Set;
            std::vector<value_t *> items;
            set_values_in_order(set->payload.get(), items);
            for (value_t *item : items) {
                WireValue wire_item;
                if (!encode_native_data(item, wire_item, context, depth + 1,
                                        error))
                    return false;
                out.items.push_back(std::move(wire_item));
            }
            return true;
        }
        case T_deque: {
            const deque_value_t *deque = (const deque_value_t *)value;
            out.kind = ValueKind::Deque;
            std::vector<value_t *> items;
            deque_items_in_order(deque->payload.get(), items);
            for (value_t *item : items) {
                WireValue wire_item;
                if (!encode_native_data(item, wire_item, context, depth + 1,
                                        error))
                    return false;
                out.items.push_back(std::move(wire_item));
            }
            return true;
        }
        case T_error: {
            const error_value_t *error = (const error_value_t *)value;
            out.kind = ValueKind::Error;
            out.error_kind = error->kind;
            out.error_message = error->message;
            out.error_source = error->source;
            out.error_line = error->line;
            out.error_column = error->column;
            for (const struct error_frame &frame : error->trace) {
                out.error_trace_sources.push_back(frame.source);
                out.error_trace_functions.push_back(frame.function);
                out.error_trace_lines.push_back(frame.line);
                out.error_trace_columns.push_back(frame.column);
            }
            return true;
        }
        case T_result: {
            const result_value_t *result = (const result_value_t *)value;
            out.kind = ValueKind::Result;
            out.result_ok = result->ok;
            WireValue child;
            if (!encode_native_data(result->ok ? result->value : result->error,
                                    child, context, depth + 1, error))
                return false;
            out.items.push_back(std::move(child));
            return true;
        }
        case T_struct: {
            const struct_value_t *structure =
                (const struct_value_t *)value;
            auto found = context.struct_indices.find(structure->def);
            if (found == context.struct_indices.end()) {
                error = "struct type was not collected for native IPC";
                return false;
            }
            out.kind = ValueKind::Struct;
            out.type_index = found->second;
            if (!structure->def ||
                structure->payload->fields.size() !=
                    structure->def->fields.size()) {
                error = "struct value field count does not match type";
                return false;
            }
            for (std::size_t i = 0; i < structure->def->fields.size(); ++i) {
                WireValue field;
                if (!encode_native_data(structure->payload->fields[i], field,
                                        context, depth + 1, error))
                    return false;
                out.field_names.push_back(structure->def->fields[i].name);
                out.items.push_back(std::move(field));
            }
            return true;
        }
        case T_enum: {
            const enum_value_t *enumeration = (const enum_value_t *)value;
            auto found = context.enum_indices.find(enumeration->def);
            if (found == context.enum_indices.end()) {
                error = "enum type was not collected for native IPC";
                return false;
            }
            if (!enumeration->def || enumeration->variant < 0 ||
                (std::size_t)enumeration->variant >=
                    enumeration->def->variants.size()) {
                error = "invalid enum value variant";
                return false;
            }
            const struct variant_def &variant =
                enumeration->def->variants[(std::size_t)enumeration->variant];
            if (enumeration->payload->fields.size() != variant.fields.size()) {
                error = "enum value field count does not match variant";
                return false;
            }
            out.kind = ValueKind::Enum;
            out.type_index = found->second;
            out.variant_index =
                static_cast<std::uint32_t>(enumeration->variant);
            for (std::size_t i = 0; i < variant.fields.size(); ++i) {
                WireValue field;
                if (!encode_native_data(enumeration->payload->fields[i], field,
                                        context, depth + 1, error))
                    return false;
                out.field_names.push_back(variant.fields[i].name);
                out.items.push_back(std::move(field));
            }
            return true;
        }
        default:
            error = std::string("value type is not supported by native IPC: ") +
                    typename_of(value);
            return false;
    }
}

const void *native_data_shared_identity(const struct value_t *value) {
    if (!value)
        return nullptr;
    switch (value->type) {
        case T_list:
        case T_dict:
        case T_set:
        case T_deque:
        case T_struct:
        case T_enum:
            return value_payload(value);
        default:
            return nullptr;
    }
}

bool encode_native_data(const struct value_t *value, WireValue &out,
                        NativeEncodeContext &context, int depth,
                        std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC data value is too deep";
        return false;
    }
    out = WireValue{};
    if (!value) {
        out.kind = ValueKind::Null;
        return true;
    }
    const void *identity = native_data_shared_identity(value);
    if (!identity)
        return encode_native_data_impl(value, out, context, depth, error);
    if (context.active_data_refs.count(identity)) {
        error = "cyclic native IPC data graph";
        return false;
    }
    auto found = context.data_refs.find(identity);
    if (found != context.data_refs.end()) {
        out.kind = ValueKind::SharedRef;
        out.shared_index = found->second;
        return true;
    }
    if (context.next_shared_index == UINT32_MAX) {
        error = "native IPC shared value table is full";
        return false;
    }
    const std::uint32_t index = context.next_shared_index++;
    context.data_refs.emplace(identity, index);
    context.active_data_refs.insert(identity);
    const bool ok =
        encode_native_data_impl(value, out, context, depth, error);
    context.active_data_refs.erase(identity);
    if (!ok)
        return false;
    out.shared_index = index;
    return true;
}

bool encode_native_transfer_impl(const thread_transfer_value &value,
                                 WireValue &out, NativeEncodeContext &context,
                                 int depth, std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC transfer graph is too deep";
        return false;
    }
    out = WireValue{};
    switch (value.kind) {
        case thread_transfer_value::Kind::Null:
            out.kind = ValueKind::Null;
            return true;
        case thread_transfer_value::Kind::Data:
            return encode_native_data(value.data.get(), out, context,
                                      depth + 1, error);
        case thread_transfer_value::Kind::Namespace:
            out.kind = ValueKind::Namespace;
            for (const thread_transfer_field &field : value.fields) {
                if (!field.value) {
                    error = "namespace field has no value";
                    return false;
                }
                WireValue item;
                if (!encode_native_transfer(*field.value, item, context,
                                            depth + 1, error))
                    return false;
                out.field_names.push_back(field.name);
                out.items.push_back(std::move(item));
            }
            return true;
        case thread_transfer_value::Kind::Function:
            out.kind = ValueKind::Function;
            return encode_native_function_ref(value.function, out.function,
                                              context, depth + 1, error);
        case thread_transfer_value::Kind::Container: {
            if (!value.container) {
                error = "invalid container transfer value";
                return false;
            }
            const thread_transfer_container &source = *value.container;
            switch (source.kind) {
                case thread_transfer_container::Kind::List:
                    out.kind = ValueKind::List;
                    for (const thread_transfer_value &item : source.items) {
                        WireValue wire_item;
                        if (!encode_native_transfer(item, wire_item, context,
                                                    depth + 1, error))
                            return false;
                        out.items.push_back(std::move(wire_item));
                    }
                    return true;
                case thread_transfer_container::Kind::Dict:
                    out.kind = ValueKind::Dict;
                    for (const auto &entry : source.entries) {
                        WireValue key;
                        WireValue item;
                        if (!encode_native_transfer(entry.first, key, context,
                                                    depth + 1, error) ||
                            !encode_native_transfer(entry.second, item,
                                                    context, depth + 1, error))
                            return false;
                        out.keys.push_back(std::move(key));
                        out.values.push_back(std::move(item));
                    }
                    return true;
                case thread_transfer_container::Kind::Set:
                    out.kind = ValueKind::Set;
                    for (const thread_transfer_value &item : source.items) {
                        WireValue wire_item;
                        if (!encode_native_transfer(item, wire_item, context,
                                                    depth + 1, error))
                            return false;
                        out.items.push_back(std::move(wire_item));
                    }
                    return true;
                case thread_transfer_container::Kind::Deque:
                    out.kind = ValueKind::Deque;
                    for (const thread_transfer_value &item : source.items) {
                        WireValue wire_item;
                        if (!encode_native_transfer(item, wire_item, context,
                                                    depth + 1, error))
                            return false;
                        out.items.push_back(std::move(wire_item));
                    }
                    return true;
            }
            error = "invalid container kind";
            return false;
        }
        case thread_transfer_value::Kind::Heap:
            error = "heap transfer is not yet supported by native IPC";
            return false;
    }
    error = "invalid transfer value kind";
    return false;
}

bool encode_native_transfer(const thread_transfer_value &value,
                            WireValue &out, NativeEncodeContext &context,
                            int depth, std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC transfer graph is too deep";
        return false;
    }
    out = WireValue{};
    if (value.kind != thread_transfer_value::Kind::Container)
        return encode_native_transfer_impl(value, out, context, depth, error);
    if (!value.container) {
        error = "invalid container transfer value";
        return false;
    }
    const thread_transfer_container *identity = value.container.get();
    if (context.active_containers.count(identity)) {
        error = "cyclic native IPC container graph";
        return false;
    }
    auto found = context.container_refs.find(identity);
    if (found != context.container_refs.end()) {
        out.kind = ValueKind::SharedRef;
        out.shared_index = found->second;
        return true;
    }
    if (context.next_shared_index == UINT32_MAX) {
        error = "native IPC shared value table is full";
        return false;
    }
    const std::uint32_t index = context.next_shared_index++;
    context.container_refs.emplace(identity, index);
    context.active_containers.insert(identity);
    const bool ok =
        encode_native_transfer_impl(value, out, context, depth, error);
    context.active_containers.erase(identity);
    if (!ok)
        return false;
    out.shared_index = index;
    return true;
}

owned_type clone_owned_type(
    const struct type_constraint &source) {
    type_constraint *copy = new_type_constraint(TYPE_ANY);
    *copy = copy_type_constraint(&source);
    return make_owned_type(copy);
}

bool encode_native_type_desc(const type_record &record, TypeDesc &out,
                             NativeEncodeContext &context, std::string &error) {
    TypeDesc inline_desc;
    inline_desc.is_enum = record.is_enum;
    inline_desc.kind = record.is_enum ? TypeDescKind::InlineEnum
                                      : TypeDescKind::InlineStruct;
    bool manifest_candidate = true;
    auto encode_fields = [&](const std::vector<struct field_def> &fields,
                             const std::function<std::string(
                                 const struct field_def &)> &key_fn,
                             std::vector<TypeFieldDesc> &wire_fields) -> bool {
        for (const struct field_def &field : fields) {
            TypeFieldDesc wire;
            wire.name = field.name;
            wire.type = clone_owned_type(field.type);
            wire.has_default = field.has_default;
            wire.implicit_default = field.implicit_default;
            wire.type_omitted = field.type_omitted;
            const std::string key = key_fn(field);
            auto found = record.field_defaults.find(key);
            if (found != record.field_defaults.end()) {
                wire.has_default_function = true;
                if (!encode_native_function_ref(found->second,
                                                wire.default_function,
                                                context, 0, error))
                    return false;
                if (!wire.default_function.captures.empty())
                    manifest_candidate = false;
            }
            wire_fields.push_back(std::move(wire));
        }
        return true;
    };
    if (record.is_enum) {
        const struct enum_def *def = record.enumeration;
        if (!def) {
            error = "native IPC enum record has no definition";
            return false;
        }
        inline_desc.source = def->source;
        inline_desc.package = def->package;
        inline_desc.module = def->module;
        inline_desc.name = def->name;
        inline_desc.exported = def->exported;
        inline_desc.generic_params = def->generic_params;
        inline_desc.generic_defaults = def->generic_defaults;
        inline_desc.generic_constraints = def->generic_constraints;
        for (const struct variant_def &variant : def->variants) {
            TypeVariantDesc wire_variant;
            wire_variant.name = variant.name;
            if (!encode_fields(
                    variant.fields,
                    [&](const struct field_def &field) {
                        return variant.name + '\x1f' + field.name;
                    },
                    wire_variant.fields))
                return false;
            inline_desc.variants.push_back(std::move(wire_variant));
        }
    } else {
        const struct struct_def *def = record.structure;
        if (!def) {
            error = "native IPC struct record has no definition";
            return false;
        }
        inline_desc.source = def->source;
        inline_desc.package = def->package;
        inline_desc.module = def->module;
        inline_desc.name = def->name;
        inline_desc.exported = def->exported;
        inline_desc.generic_params = def->generic_params;
        inline_desc.generic_defaults = def->generic_defaults;
        inline_desc.generic_constraints = def->generic_constraints;
        if (!encode_fields(
                def->fields,
                [](const struct field_def &field) { return field.name; },
                inline_desc.fields))
            return false;
    }
    for (const auto &method : record.methods) {
        TypeMethodDesc wire_method;
        wire_method.name = method.first;
        if (!encode_native_function_ref(method.second, wire_method.function,
                                        context, 0, error))
            return false;
        if (!wire_method.function.captures.empty())
            manifest_candidate = false;
        inline_desc.methods.push_back(std::move(wire_method));
    }

    if (context.provider && manifest_candidate) {
        const CodeId type_id = ski::ipc::type_id_from_desc(inline_desc);
        const std::size_t provider_count =
            context.provider->provider_count();
        for (std::size_t attempt = 0; attempt < provider_count;
             ++attempt) {
            const std::size_t index =
                attempt == 0
                    ? context.provider_index
                    : (context.provider_index + attempt) % provider_count;
            TypeDesc manifest_type;
            if (!context.provider->find_type_at(index, type_id,
                                                manifest_type))
                continue;
            out = TypeDesc{};
            out.kind = TypeDescKind::ProviderType;
            out.type_id = type_id;
            out.provider_type.provider_index =
                static_cast<std::uint32_t>(index);
            out.provider_type.code_id = type_id;
            return true;
        }
    }
    out = std::move(inline_desc);
    return true;
}

/* ------------------------------------------------------------------ */
/* Native entry decoder                                                */
/* ------------------------------------------------------------------ */

struct NativeDecodedShared {
    bool is_container = false;
    std::shared_ptr<thread_transfer_container> container;
    struct value_t *value = nullptr;
};

struct NativeDecodeContext {
    const EntryDescriptorMessage *descriptor = nullptr;
    ski::aot::native_provider *provider = nullptr;
    std::unordered_map<std::uint32_t, NativeDecodedShared> shared_refs;
};

bool decode_native_transfer(const WireValue &value,
                            thread_transfer_value &out,
                            NativeDecodeContext &context, int depth,
                            std::string &error);
bool decode_native_value(const WireValue &value, struct value_t *&out,
                         NativeDecodeContext &context, int depth,
                         std::string &error);

bool resolve_native_function(
    const FunctionRef &ref, std::shared_ptr<thread_transfer_function> &out,
    NativeDecodeContext &context, int depth, std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC function graph is too deep";
        return false;
    }
    if (!context.descriptor ||
        ref.code.provider_index >= context.descriptor->providers.size()) {
        error = "native function references an unknown provider";
        return false;
    }
    const ProviderRef &provider_ref =
        context.descriptor->providers[ref.code.provider_index];
    if (!context.provider ||
        ref.code.provider_index >= context.provider->provider_count() ||
        context.provider->component_provider_id(ref.code.provider_index) !=
            provider_ref.provider_id) {
        error = "native function provider does not match the active provider";
        return false;
    }
    if (!context.provider->find_code_at(ref.code.provider_index,
                                        ref.code.code_id)) {
        error = "native code is missing from the active provider: " +
                ski::ipc::code_id_hex(ref.code.code_id);
        return false;
    }
    ski::aot::native_metadata_function meta;
    if (!context.provider->find_metadata_at(ref.code.provider_index,
                                            ref.code.code_id, meta) ||
        !meta.ir) {
        error = "native function metadata is missing from the provider "
                "manifest: " + ski::ipc::code_id_hex(ref.code.code_id);
        return false;
    }
    if (ref.captures.size() > ref.upvalue_names.size()) {
        error = "native function capture count (" +
                std::to_string(ref.captures.size()) +
                ") exceeds upvalue layout (" +
                std::to_string(ref.upvalue_names.size()) + ") for " +
                meta.name;
        return false;
    }
    ski::bc::BytecodeIrPtr effective_proto = meta.ir;
    if (!effective_proto ||
        effective_proto->upvalues != ref.upvalue_names) {
        auto copy = std::make_shared<ski::bc::BytecodeIr>(*meta.ir);
        copy->upvalues = ref.upvalue_names;
        effective_proto = std::move(copy);
    }
    out = std::make_shared<thread_transfer_function>();
    out->name = meta.name.empty() ? effective_proto->name : meta.name;
    out->ir = std::move(effective_proto);
    out->defaults = std::move(meta.defaults);
    out->pattern_proto = std::move(meta.pattern_proto);
    out->pattern_roots = std::move(meta.pattern_roots);
    out->upvalue_slots = std::move(meta.upvalue_slots);
    out->captures.reserve(ref.captures.size());
    for (const WireValue &capture : ref.captures) {
        thread_transfer_value transfer;
        if (!decode_native_transfer(capture, transfer, context, depth + 1,
                                    error))
            return false;
        out->captures.push_back(std::move(transfer));
    }
    return true;
}
bool decode_native_value_impl(const WireValue &value, struct value_t *&out,
                              NativeDecodeContext &context, int depth,
                              std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC data value is too deep";
        return false;
    }
    out = nullptr;
    switch (value.kind) {
        case ValueKind::Null:
            out = newnull();
            return true;
        case ValueKind::False:
            out = newboolval(false);
            return true;
        case ValueKind::True:
            out = newboolval(true);
            return true;
        case ValueKind::Int:
            out = newintval(value.int_value);
            return true;
        case ValueKind::Float:
            out = newfloatval(value.float_value);
            return true;
        case ValueKind::Char:
            out = newcharval(value.char_value);
            return true;
        case ValueKind::Byte:
            out = newbyteval(value.byte_value);
            return true;
        case ValueKind::String:
            out = newstrval(value.text.data(), value.text.size());
            return true;
        case ValueKind::Bytes:
            out = newbytesval(value.text);
            return true;
        case ValueKind::List: {
            list_value_t *list = newlistval();
            for (const WireValue &item : value.items) {
                value_t *child = nullptr;
                if (!decode_native_value(item, child, context, depth + 1,
                                         error)) {
                    freeval((value_t *)list);
                    return false;
                }
                list->payload->items.push_back(child);
            }
            out = (value_t *)list;
            return true;
        }
        case ValueKind::Dict: {
            if (value.keys.size() != value.values.size()) {
                error = "native dict key/value counts differ";
                return false;
            }
            dict_value_t *dict = newdictval();
            for (std::size_t i = 0; i < value.keys.size(); ++i) {
                value_t *key = nullptr;
                value_t *item = nullptr;
                if (!decode_native_value(value.keys[i], key, context,
                                         depth + 1, error)) {
                    freeval((value_t *)dict);
                    return false;
                }
                if (!decode_native_value(value.values[i], item, context,
                                         depth + 1, error)) {
                    freeval(key);
                    freeval((value_t *)dict);
                    return false;
                }
                dict_append_item(dict, key, item);
            }
            out = (value_t *)dict;
            return true;
        }
        case ValueKind::Set: {
            set_value_t *set = newsetval();
            for (const WireValue &item : value.items) {
                value_t *key = nullptr;
                if (!decode_native_value(item, key, context, depth + 1,
                                         error)) {
                    freeval((value_t *)set);
                    return false;
                }
                bool added = false;
                std::shared_ptr<set_node> root =
                    set_insert(set->payload->root, key, added);
                if (added) {
                    set->payload->root = std::move(root);
                    set->payload->order = deque_push_back_payload(
                        set->payload->order, key);
                    ++set->payload->size;
                }
                freeval(key);
            }
            out = (value_t *)set;
            return true;
        }
        case ValueKind::Deque: {
            deque_value_t *deque = newdequeval();
            for (const WireValue &item : value.items) {
                value_t *child = nullptr;
                if (!decode_native_value(item, child, context, depth + 1,
                                         error)) {
                    freeval((value_t *)deque);
                    return false;
                }
                deque->payload =
                    deque_push_back_payload(deque->payload, child);
                freeval(child);
            }
            out = (value_t *)deque;
            return true;
        }
        case ValueKind::Error: {
            if (value.error_trace_sources.size() !=
                    value.error_trace_functions.size() ||
                value.error_trace_sources.size() !=
                    value.error_trace_lines.size() ||
                value.error_trace_sources.size() !=
                    value.error_trace_columns.size()) {
                error = "native error trace table is inconsistent";
                return false;
            }
            error_value_t *result =
                (error_value_t *)newerrorval(value.error_kind,
                                             value.error_message);
            result->source = value.error_source;
            result->line = static_cast<int>(value.error_line);
            result->column = static_cast<int>(value.error_column);
            for (std::size_t i = 0;
                 i < value.error_trace_sources.size(); ++i) {
                struct error_frame frame;
                frame.source = value.error_trace_sources[i];
                frame.function = value.error_trace_functions[i];
                frame.line = static_cast<int>(value.error_trace_lines[i]);
                frame.column =
                    static_cast<int>(value.error_trace_columns[i]);
                result->trace.push_back(std::move(frame));
            }
            out = (value_t *)result;
            return true;
        }
        case ValueKind::Result: {
            if (value.items.size() != 1) {
                error = "native result value must carry one item";
                return false;
            }
            value_t *child = nullptr;
            if (!decode_native_value(value.items[0], child, context,
                                     depth + 1, error))
                return false;
            out = value.result_ok ? newresultok(child)
                                  : newresulterr(child);
            return true;
        }
        case ValueKind::Struct:
        case ValueKind::Enum: {
            if (!context.descriptor ||
                value.type_index >= context.descriptor->types.size()) {
                error = "native aggregate type index is out of range";
                return false;
            }
            const TypeDesc &type = context.descriptor->types[value.type_index];
            if (value.kind == ValueKind::Struct) {
                if (type.is_enum) {
                    error = "native struct refers to an enum type: " +
                            type.source + "." + type.name;
                    return false;
                }
                struct_def *def = structtype_find_struct(
                    type.source.c_str(), type.name.c_str());
                if (!def) {
                    error = "native struct type is not registered: " +
                            type.source + "." + type.name;
                    return false;
                }
                if (value.items.size() != def->fields.size()) {
                    error = "native struct field count mismatch";
                    return false;
                }
                std::shared_ptr<struct_payload> payload =
                    make_struct_payload();
                payload->fields.reserve(value.items.size());
                for (const WireValue &field : value.items) {
                    value_t *field_value = nullptr;
                    if (!decode_native_value(field, field_value, context,
                                             depth + 1, error))
                        return false;
                    payload->fields.push_back(field_value);
                }
                out = newstructval(def, std::move(payload));
                return true;
            }
            if (!type.is_enum) {
                error = "native enum refers to a struct type: " +
                        type.source + "." + type.name +
                        " index=" + std::to_string(value.type_index) +
                        " kinds=" +
                        std::to_string(static_cast<int>(type.kind));
                return false;
            }
            enum_def *def = structtype_find_enum(
                type.source.c_str(), type.name.c_str());
            if (!def) {
                error = "native enum type is not registered: " + type.source +
                        "." + type.name;
                return false;
            }
            if (value.variant_index >= def->variants.size()) {
                error = "native enum variant index is out of range";
                return false;
            }
            const struct variant_def &variant =
                def->variants[value.variant_index];
            if (value.items.size() != variant.fields.size()) {
                error = "native enum field count mismatch";
                return false;
            }
            std::shared_ptr<struct_payload> payload =
                make_struct_payload();
            payload->fields.reserve(value.items.size());
            for (const WireValue &field : value.items) {
                value_t *field_value = nullptr;
                if (!decode_native_value(field, field_value, context,
                                         depth + 1, error))
                    return false;
                payload->fields.push_back(field_value);
            }
            out = newenumval(def, (int)value.variant_index,
                             std::move(payload));
            return true;
        }
        default:
            error = "native aggregate field contains a non-data value";
            return false;
    }
}

bool decode_native_transfer_impl(const WireValue &value,
                                 thread_transfer_value &out,
                                 NativeDecodeContext &context, int depth,
                                 std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC transfer graph is too deep";
        return false;
    }
    out = thread_transfer_value{};
    switch (value.kind) {
        case ValueKind::Null:
            out.kind = thread_transfer_value::Kind::Null;
            return true;
        case ValueKind::Namespace:
            out.kind = thread_transfer_value::Kind::Namespace;
            if (value.field_names.size() != value.items.size()) {
                error = "native namespace field counts differ";
                return false;
            }
            for (std::size_t i = 0; i < value.items.size(); ++i) {
                thread_transfer_field field;
                field.name = value.field_names[i];
                field.value = std::make_shared<thread_transfer_value>();
                if (!decode_native_transfer(value.items[i], *field.value,
                                            context, depth + 1, error))
                    return false;
                out.fields.push_back(std::move(field));
            }
            return true;
        case ValueKind::Function:
            out.kind = thread_transfer_value::Kind::Function;
            return resolve_native_function(value.function, out.function,
                                           context, depth + 1, error);
        case ValueKind::List:
        case ValueKind::Dict:
        case ValueKind::Set:
        case ValueKind::Deque: {
            auto container = std::make_shared<thread_transfer_container>();
            if (value.kind == ValueKind::List) {
                container->kind = thread_transfer_container::Kind::List;
                for (const WireValue &item : value.items) {
                    thread_transfer_value transfer;
                    if (!decode_native_transfer(item, transfer, context,
                                                depth + 1, error))
                        return false;
                    container->items.push_back(std::move(transfer));
                }
            } else if (value.kind == ValueKind::Dict) {
                if (value.keys.size() != value.values.size()) {
                    error = "native dict key/value counts differ";
                    return false;
                }
                container->kind = thread_transfer_container::Kind::Dict;
                for (std::size_t i = 0; i < value.keys.size(); ++i) {
                    thread_transfer_value key;
                    thread_transfer_value item;
                    if (!decode_native_transfer(value.keys[i], key, context,
                                                depth + 1, error) ||
                        !decode_native_transfer(value.values[i], item,
                                                context, depth + 1, error))
                        return false;
                    container->entries.emplace_back(std::move(key),
                                                    std::move(item));
                }
            } else if (value.kind == ValueKind::Set) {
                container->kind = thread_transfer_container::Kind::Set;
                for (const WireValue &item : value.items) {
                    thread_transfer_value transfer;
                    if (!decode_native_transfer(item, transfer, context,
                                                depth + 1, error))
                        return false;
                    container->items.push_back(std::move(transfer));
                }
            } else {
                container->kind = thread_transfer_container::Kind::Deque;
                for (const WireValue &item : value.items) {
                    thread_transfer_value transfer;
                    if (!decode_native_transfer(item, transfer, context,
                                                depth + 1, error))
                        return false;
                    container->items.push_back(std::move(transfer));
                }
            }
            out.kind = thread_transfer_value::Kind::Container;
            out.container = std::move(container);
            return true;
        }
        case ValueKind::False:
        case ValueKind::True:
        case ValueKind::Int:
        case ValueKind::Float:
        case ValueKind::Char:
        case ValueKind::Byte:
        case ValueKind::String:
        case ValueKind::Bytes:
        case ValueKind::Error:
        case ValueKind::Result:
        case ValueKind::Struct:
        case ValueKind::Enum: {
            value_t *raw = nullptr;
            if (!decode_native_value(value, raw, context, depth + 1, error))
                return false;
            out.kind = thread_transfer_value::Kind::Data;
            out.data = std::shared_ptr<struct value_t>(raw, value_deleter());
            return true;
        }
        case ValueKind::Handle:
            error = "capability handles are not supported in entry payloads";
            return false;
        case ValueKind::SharedRef:
            error = "native shared reference was not resolved";
            return false;
    }
    error = "invalid native wire value kind";
    return false;
}

bool decode_native_value(const WireValue &value, struct value_t *&out,
                         NativeDecodeContext &context, int depth,
                         std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC data value is too deep";
        return false;
    }
    out = nullptr;
    if (value.kind == ValueKind::SharedRef) {
        auto found = context.shared_refs.find(value.shared_index);
        if (found == context.shared_refs.end() ||
            found->second.is_container || !found->second.value) {
            error = "native shared data reference is missing";
            return false;
        }
        out = dupval(found->second.value);
        return true;
    }
    if (value.shared_index != UINT32_MAX &&
        context.shared_refs.count(value.shared_index)) {
        error = "native shared data index is duplicated";
        return false;
    }
    const bool ok =
        decode_native_value_impl(value, out, context, depth, error);
    if (ok && value.shared_index != UINT32_MAX) {
        if (!out) {
            error = "native shared data node is null";
            return false;
        }
        context.shared_refs.emplace(
            value.shared_index,
            NativeDecodedShared{false, nullptr, out});
    }
    return ok;
}

bool decode_native_transfer(const WireValue &value,
                            thread_transfer_value &out,
                            NativeDecodeContext &context, int depth,
                            std::string &error) {
    if (depth > kMaxDepth) {
        error = "native IPC transfer graph is too deep";
        return false;
    }
    out = thread_transfer_value{};
    if (value.kind == ValueKind::SharedRef) {
        auto found = context.shared_refs.find(value.shared_index);
        if (found == context.shared_refs.end() ||
            !found->second.is_container || !found->second.container) {
            error = "native shared container reference is missing";
            return false;
        }
        out.kind = thread_transfer_value::Kind::Container;
        out.container = found->second.container;
        return true;
    }
    const bool shared_container =
        value.kind == ValueKind::List || value.kind == ValueKind::Dict ||
        value.kind == ValueKind::Set || value.kind == ValueKind::Deque;
    if (shared_container && value.shared_index != UINT32_MAX &&
        context.shared_refs.count(value.shared_index)) {
        error = "native shared container index is duplicated";
        return false;
    }
    const bool ok =
        decode_native_transfer_impl(value, out, context, depth, error);
    if (ok && shared_container && value.shared_index != UINT32_MAX) {
        if (!out.container) {
            error = "native shared container node is null";
            return false;
        }
        context.shared_refs.emplace(
            value.shared_index,
            NativeDecodedShared{true, out.container, nullptr});
    }
    return ok;
}

bool resolve_native_type_descriptor(const TypeDesc &wire,
                                    NativeDecodeContext &context,
                                    TypeDesc &out, std::string &error) {
    if (wire.kind == TypeDescKind::InlineStruct ||
        wire.kind == TypeDescKind::InlineEnum) {
        out = wire;
        return true;
    }
    if (wire.kind != TypeDescKind::ProviderType) {
        error = "invalid native type descriptor kind";
        return false;
    }
    if (!context.descriptor) {
        error = "native type descriptor has no entry context";
        return false;
    }
    const std::uint32_t provider_index = wire.provider_type.provider_index;
    if (provider_index >= context.descriptor->providers.size()) {
        error = "native type references an unknown provider";
        return false;
    }
    if (wire.provider_type.code_id != wire.type_id) {
        error = "native provider type reference conflicts with type id: " +
                ski::ipc::code_id_hex(wire.type_id);
        return false;
    }
    const ProviderRef &provider_ref =
        context.descriptor->providers[provider_index];
    if (!context.provider ||
        provider_index >= context.provider->provider_count() ||
        context.provider->component_provider_id(provider_index) !=
            provider_ref.provider_id) {
        error = "native type provider does not match the active provider";
        return false;
    }
    TypeDesc resolved;
    if (!context.provider->find_type_at(provider_index, wire.type_id,
                                        resolved) ||
        resolved.type_id != wire.type_id) {
        error = "native type is missing from the provider manifest: " +
                ski::ipc::code_id_hex(wire.type_id);
        return false;
    }
    if (ski::ipc::type_id_from_desc(resolved) != wire.type_id) {
        error = "native type manifest conflict for type id: " +
                ski::ipc::code_id_hex(wire.type_id);
        return false;
    }
    resolved.kind = resolved.is_enum ? TypeDescKind::InlineEnum
                                     : TypeDescKind::InlineStruct;
    resolved.type_id = wire.type_id;
    resolved.provider_type = CodeRef{};
    out = std::move(resolved);
    return true;
}

bool resolve_native_type_list(const EntryDescriptorMessage &descriptor,
                              NativeDecodeContext &context,
                              std::vector<TypeDesc> &out,
                              std::string &error) {
    out.clear();
    out.reserve(descriptor.types.size());
    for (const TypeDesc &wire_type : descriptor.types) {
        TypeDesc resolved;
        if (!resolve_native_type_descriptor(wire_type, context, resolved,
                                            error))
            return false;
        out.push_back(std::move(resolved));
    }
    return true;
}

bool decode_native_type_shape(const TypeDesc &wire, thread_transfer_type &out,
                              std::string &error) {
    if (wire.kind != TypeDescKind::InlineStruct &&
        wire.kind != TypeDescKind::InlineEnum) {
        error = "provider type references require a full manifest resolver";
        return false;
    }
    out = thread_transfer_type{};
    out.is_enum = wire.is_enum;
    out.source = wire.source;
    out.package = wire.package;
    out.module = wire.module;
    out.name = wire.name;
    out.exported = wire.exported;
    out.generic_params = wire.generic_params;
    out.generic_defaults = wire.generic_defaults;
    out.generic_constraints = wire.generic_constraints;
    for (const TypeFieldDesc &wire_field : wire.fields) {
        thread_transfer_type_field field;
        field.name = wire_field.name;
        if (wire_field.type)
            field.type = copy_type_constraint(wire_field.type.get());
        field.has_default = wire_field.has_default;
        field.implicit_default = wire_field.implicit_default;
        field.type_omitted = wire_field.type_omitted;
        out.fields.push_back(std::move(field));
    }
    for (const TypeVariantDesc &wire_variant : wire.variants) {
        thread_transfer_type_variant variant;
        variant.name = wire_variant.name;
        for (const TypeFieldDesc &wire_field : wire_variant.fields) {
            thread_transfer_type_field field;
            field.name = wire_field.name;
            if (wire_field.type)
                field.type = copy_type_constraint(wire_field.type.get());
            field.has_default = wire_field.has_default;
            field.implicit_default = wire_field.implicit_default;
            field.type_omitted = wire_field.type_omitted;
            variant.fields.push_back(std::move(field));
        }
        out.variants.push_back(std::move(variant));
    }
    for (const TypeMethodDesc &wire_method : wire.methods) {
        out.methods.emplace_back(wire_method.name, nullptr);
        out.method_indices.push_back(UINT32_MAX);
    }
    return true;
}

bool attach_native_type_functions(
    const TypeDesc &wire, thread_transfer_type &out,
    NativeDecodeContext &context, std::string &error) {
    if (out.is_enum) {
        if (out.variants.size() != wire.variants.size()) {
            error = "native enum variant table mismatch";
            return false;
        }
        for (std::size_t v = 0; v < wire.variants.size(); ++v) {
            const TypeVariantDesc &wire_variant = wire.variants[v];
            if (out.variants[v].fields.size() != wire_variant.fields.size()) {
                error = "native enum field table mismatch";
                return false;
            }
            for (std::size_t f = 0; f < wire_variant.fields.size(); ++f) {
                const TypeFieldDesc &wire_field = wire_variant.fields[f];
                if (!wire_field.has_default_function)
                    continue;
                thread_transfer_value transfer;
                transfer.kind = thread_transfer_value::Kind::Function;
                if (!resolve_native_function(wire_field.default_function,
                                             transfer.function, context, 0,
                                             error))
                    return false;
                out.variants[v].fields[f].default_function =
                    transfer.function;
            }
        }
    } else {
        if (out.fields.size() != wire.fields.size()) {
            error = "native struct field table mismatch";
            return false;
        }
        for (std::size_t f = 0; f < wire.fields.size(); ++f) {
            const TypeFieldDesc &wire_field = wire.fields[f];
            if (!wire_field.has_default_function)
                continue;
            thread_transfer_value transfer;
            transfer.kind = thread_transfer_value::Kind::Function;
            if (!resolve_native_function(wire_field.default_function,
                                         transfer.function, context, 0, error))
                return false;
            out.fields[f].default_function = transfer.function;
        }
    }
    if (out.methods.size() != wire.methods.size()) {
        error = "native type method table mismatch";
        return false;
    }
    for (std::size_t m = 0; m < wire.methods.size(); ++m) {
        thread_transfer_value transfer;
        transfer.kind = thread_transfer_value::Kind::Function;
        if (!resolve_native_function(wire.methods[m].function,
                                     transfer.function, context, 0, error))
            return false;
        if (transfer.function)
            transfer.function->is_method_hint = true;
        out.methods[m].second = transfer.function;
    }
    return true;
}

bool decode_native_descriptor_payload(
    const EntryDescriptorMessage &descriptor,
    ski::aot::native_provider *provider,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error) {
    if (descriptor.providers.empty()) {
        error = "native entry descriptor has no provider";
        return false;
    }
    if (!provider) {
        error = "native entry provider is not loaded";
        return false;
    }
    if (descriptor.providers.size() != provider->provider_count()) {
        error = "native entry provider table mismatch";
        return false;
    }
    for (std::size_t i = 0; i < descriptor.providers.size(); ++i) {
        if (provider->component_provider_id(i) !=
            descriptor.providers[i].provider_id) {
            error = "native entry provider mismatch";
            return false;
        }
    }
    if (descriptor.entry.code.provider_index >= descriptor.providers.size()) {
        error = "invalid native entry provider index";
        return false;
    }

    NativeDecodeContext context;
    context.descriptor = &descriptor;
    context.provider = provider;

    std::vector<TypeDesc> resolved_types;
    if (!resolve_native_type_list(descriptor, context, resolved_types,
                                  error))
        return false;
    std::vector<thread_transfer_type> decoded_types;
    decoded_types.reserve(resolved_types.size());
    for (const TypeDesc &wire_type : resolved_types) {
        thread_transfer_type type;
        if (!decode_native_type_shape(wire_type, type, error))
            return false;
        decoded_types.push_back(std::move(type));
    }
    if (!register_thread_types(decoded_types, error))
        return false;
    for (std::size_t i = 0; i < decoded_types.size(); ++i) {
        if (!attach_native_type_functions(resolved_types[i],
                                          decoded_types[i], context, error))
            return false;
    }
    types = std::move(decoded_types);

    if (!resolve_native_function(descriptor.entry, entry, context, 0, error))
        return false;
    globals.clear();
    globals.reserve(descriptor.globals.size());
    for (const GlobalBinding &binding : descriptor.globals) {
        thread_transfer_value value;
        if (!decode_native_transfer(binding.value, value, context, 0, error))
            return false;
        globals.emplace_back(binding.name, std::move(value));
    }
    modules.clear();
    modules.reserve(descriptor.modules.size());
    for (const ModuleBinding &wire_module : descriptor.modules) {
        if (wire_module.export_names.size() != wire_module.exports.size()) {
            error = "native module export table is inconsistent";
            return false;
        }
        thread_transfer_module module;
        module.key = wire_module.key;
        module.path = wire_module.path;
        module.base = wire_module.base;
        module.value.kind = thread_transfer_value::Kind::Namespace;
        for (std::size_t i = 0; i < wire_module.exports.size(); ++i) {
            thread_transfer_field field;
            field.name = wire_module.export_names[i];
            field.value = std::make_shared<thread_transfer_value>();
            if (!decode_native_transfer(wire_module.exports[i], *field.value,
                                        context, 0, error))
                return false;
            module.value.fields.push_back(std::move(field));
        }
        modules.push_back(std::move(module));
    }
    return true;
}

bool encode_native_wire_data(
    const struct value_t *value, ski::aot::native_provider *provider,
    std::uint32_t provider_index, std::uint32_t type_index_base,
    std::vector<TypeDesc> &appended_types, WireValue &out,
    std::string &error) {
    if (!provider) {
        error = "native IPC requires an active native provider";
        return false;
    }
    type_map type_map_value;
    std::vector<type_record> type_order;
    if (!collect_value_types(value, type_map_value, type_order, 0, error))
        return false;
    NativeEncodeContext context;
    context.types = &type_order;
    context.provider = provider;
    context.provider_index = provider_index;
    for (std::uint32_t i = 0; i < type_order.size(); ++i) {
        const std::uint32_t index = type_index_base + i;
        if (type_order[i].is_enum) {
            if (type_order[i].enumeration)
                context.enum_indices.emplace(type_order[i].enumeration,
                                             index);
        } else if (type_order[i].structure) {
            context.struct_indices.emplace(type_order[i].structure, index);
        }
    }
    if (!encode_native_data(value, out, context, 0, error))
        return false;
    for (const type_record &record : type_order) {
        TypeDesc wire;
        if (!encode_native_type_desc(record, wire, context, error))
            return false;
        appended_types.push_back(std::move(wire));
    }
    return true;
}

} // namespace

bool ski_vm_native_ipc_available() {
    ski::aot::native_provider *provider = ski::aot::active_native_provider();
    return provider && !is_zero_provider_id(provider->provider_id());
}

bool ski_vm_skpr_bytecode_entry_allowed() {
#ifdef SKI_NATIVE_AOT_RUNTIME
    return false;
#else
    auto enabled = [](const char *value) {
        return value && *value && std::strcmp(value, "0") != 0 &&
               std::strcmp(value, "false") != 0 &&
               std::strcmp(value, "off") != 0 &&
               std::strcmp(value, "no") != 0;
    };
    auto disabled = [](const char *value) {
        return value && *value &&
               (std::strcmp(value, "0") == 0 ||
                std::strcmp(value, "false") == 0 ||
                std::strcmp(value, "off") == 0 ||
                std::strcmp(value, "no") == 0);
    };
    if (enabled(std::getenv("SKI_IPC_NATIVE_ONLY")) ||
        enabled(std::getenv("SKI_IPC_STRICT_NATIVE")))
        return false;
    /* Canonical switch plus the legacy spelling retained as an alias. */
    if (disabled(std::getenv("SKI_IPC_BYTECODE_FALLBACK")) ||
        disabled(std::getenv("SKI_IPC_PROTO_FALLBACK")))
        return false;
    return true;
#endif
}

bool ski_vm_serialize_thread_payload_native(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::string &bytes, std::string &error) {
    ski::aot::native_provider *provider = ski::aot::active_native_provider();
    if (!provider || is_zero_provider_id(provider->provider_id())) {
        error = "native IPC requires an active native provider";
        return false;
    }
    if (!entry || !entry->ir) {
        error = "invalid native thread payload entry";
        return false;
    }
    ProviderRef provider_ref;
    if (!get_current_provider_ref(provider_ref, error))
        return false;

    g_inline_function_payloads.clear();
    struct inline_map_guard {
        ~inline_map_guard() { g_inline_function_payloads.clear(); }
    } inline_guard;
    std::unordered_map<const thread_transfer_function *, uint32_t> ids;
    std::vector<std::shared_ptr<thread_transfer_function>> order;
    std::vector<type_record> type_order;
    std::vector<std::pair<std::string, thread_transfer_value>> all_globals;
    if (!build_thread_payload_types(entry, globals, modules, ids, order,
                                    type_order, all_globals, error))
        return false;

    NativeEncodeContext context;
    context.types = &type_order;
    context.provider = provider;
    context.provider_index = 0;
    for (std::uint32_t i = 0; i < type_order.size(); ++i) {
        if (type_order[i].is_enum) {
            if (type_order[i].enumeration)
                context.enum_indices.emplace(type_order[i].enumeration, i);
        } else if (type_order[i].structure) {
            context.struct_indices.emplace(type_order[i].structure, i);
        }
    }

    EntryDescriptorMessage descriptor;
    descriptor.providers.push_back(std::move(provider_ref));
    if (!encode_native_function_ref(entry, descriptor.entry, context, 0,
                                    error))
        return false;
    descriptor.types.reserve(type_order.size());
    for (const type_record &record : type_order) {
        TypeDesc wire;
        if (!encode_native_type_desc(record, wire, context, error))
            return false;
        descriptor.types.push_back(std::move(wire));
    }
    for (const auto &item : all_globals) {
        GlobalBinding binding;
        binding.module_scope.clear();
        binding.name = item.first;
        if (!encode_native_transfer(item.second, binding.value, context, 0,
                                    error))
            return false;
        descriptor.globals.push_back(std::move(binding));
    }
    for (const thread_transfer_module &module : modules) {
        if (module.value.kind != thread_transfer_value::Kind::Namespace) {
            error = "module transfer value is not a namespace: " +
                    module.path;
            return false;
        }
        ModuleBinding binding;
        binding.key = module.key;
        binding.path = module.path;
        binding.base = module.base;
        for (const thread_transfer_field &field : module.value.fields) {
            if (!field.value) {
                error = "module namespace field has no value";
                return false;
            }
            WireValue wire;
            if (!encode_native_transfer(*field.value, wire, context, 0,
                                        error))
                return false;
            binding.export_names.push_back(field.name);
            binding.exports.push_back(std::move(wire));
        }
        descriptor.modules.push_back(std::move(binding));
    }
    return ski::ipc::encode_entry_descriptor(0, descriptor, bytes, error);
}

bool ski_vm_prepare_native_entry_provider(
    const std::string &entry_bytes, std::shared_ptr<void> &session,
    std::string &error) {
    EntryDescriptorMessage descriptor;
    if (!ski::ipc::decode_entry_descriptor(entry_bytes, descriptor, error))
        return false;
    if (descriptor.providers.empty()) {
        error = "native entry descriptor has no provider";
        return false;
    }
    auto opened = std::make_shared<NativeProviderSession>();
    if (!opened->open_all(descriptor.providers, error))
        return false;
    session = std::move(opened);
    return true;
}

bool ski_vm_deserialize_thread_payload_native(
    const std::string &bytes,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error) {
    EntryDescriptorMessage descriptor;
    if (!ski::ipc::decode_entry_descriptor(bytes, descriptor, error))
        return false;
    return decode_native_descriptor_payload(
        descriptor, ski::aot::active_native_provider(), entry, globals,
        modules, types, error);
}

native_ipc_thread_env ski_vm_capture_native_ipc_env() {
    native_ipc_thread_env env;
    env.provider = ski::aot::active_native_provider();
    env.image = ski::bc::store::active_image();
    return env;
}

void ski_vm_install_native_ipc_env(const native_ipc_thread_env &env) {
    if (env.image)
        ski::bc::store::install_active_image(
            *static_cast<const ski::bc::store::application_image *>(
                env.image));
    if (env.provider)
        ski::aot::set_active_native_provider(
            static_cast<ski::aot::native_provider *>(env.provider));
}

void ski_vm_clear_native_ipc_env() {
    ski::aot::set_active_native_provider(nullptr);
    ski::bc::store::uninstall_active_image();
}

bool ski_vm_serialize_message_payload(const struct value_t *value,
                                        std::string &bytes,
                                        std::string &error) {
    writer out;
    if (!write_value(out, value, 0, error))
        return false;
    bytes = std::move(out.data);
    return true;
}

bool ski_vm_deserialize_message_payload(const std::string &bytes,
                                          struct value_t *&value,
                                          std::string &error) {
    reader in(bytes);
    value_owner owned;
    if (!read_value(in, owned, 0, error))
        return false;
    value = owned.release();
    return true;
}

bool ski_vm_serialize_message_types(const struct value_t *value,
                                      std::string &bytes,
                                      std::string &error) {
    type_map types;
    std::vector<type_record> order;
    if (!collect_value_types(value, types, order, 0, error))
        return false;
    /*
     * The payload table only publishes type shape.  Methods and field
     * defaults need their function payloads, which the entry blob owns;
     * drop them instead of emitting dangling indices.
     */
    for (type_record &record : order) {
        record.methods.clear();
        record.field_defaults.clear();
    }
    writer out;
    std::unordered_map<const thread_transfer_function *, uint32_t> ids;
    if (!write_type_metadata(out, order, ids, error))
        return false;
    bytes = std::move(out.data);
    return true;
}

bool ski_vm_register_message_types(
    const std::string &bytes,
    std::vector<struct thread_transfer_type> &types, std::string &error) {
    if (bytes.empty())
        return true;
    reader in(bytes);
    if (!read_type_metadata(in, types, error))
        return false;
    return register_thread_types(types, error);
}


bool ski_vm_native_worker_prepare_invoke(
    const std::string &entry_bytes,
    const struct value_t *message_payload,
    std::uint32_t request_id,
    std::string &invoke_frame,
    std::string &error,
    const std::vector<native_ipc_handle_binding> *handles) {
    EntryDescriptorMessage descriptor;
    if (!ski::ipc::decode_entry_descriptor(entry_bytes, descriptor, error))
        return false;
    if (descriptor.providers.empty()) {
        error = "native entry descriptor has no provider";
        return false;
    }
    invoke_frame.clear();
    ski::ipc::InvokeMessage invoke;
    invoke.entry = descriptor.entry.code;
    invoke.entry_upvalue_names = descriptor.entry.upvalue_names;
    invoke.entry_captures = descriptor.entry.captures;
    invoke.types = descriptor.types;
    if (message_payload) {
        ski::ipc::WireValue message_wire;
        std::vector<ski::ipc::TypeDesc> extra_types;
        if (!encode_native_wire_data(
                message_payload, ski::aot::active_native_provider(), 0,
                static_cast<std::uint32_t>(invoke.types.size()), extra_types,
                message_wire, error))
            return false;
        invoke.args.push_back(std::move(message_wire));
        for (ski::ipc::TypeDesc &type : extra_types)
            invoke.types.push_back(std::move(type));
    } else {
        ski::ipc::WireValue null_message;
        null_message.kind = ski::ipc::ValueKind::Null;
        invoke.args.push_back(std::move(null_message));
    }
    invoke.globals = descriptor.globals;
    invoke.modules = descriptor.modules;
    if (handles) {
        invoke.handles.reserve(handles->size());
        invoke.handle_names.reserve(handles->size());
        for (const native_ipc_handle_binding &binding : *handles) {
            invoke.handles.push_back(binding.kind);
            invoke.handle_names.push_back(binding.name);
        }
    }
    return ski::ipc::encode_invoke(request_id, invoke, invoke_frame, error);
}

bool ski_vm_native_worker_prepare_frames(
    const std::string &entry_bytes,
    const struct value_t *message_payload,
    std::uint32_t request_id,
    std::string &hello_frame,
    std::string &invoke_frame,
    std::string &error,
    const std::vector<native_ipc_handle_binding> *handles) {
    EntryDescriptorMessage descriptor;
    if (!ski::ipc::decode_entry_descriptor(entry_bytes, descriptor, error))
        return false;
    if (descriptor.providers.empty()) {
        error = "native entry descriptor has no provider";
        return false;
    }
    hello_frame.clear();
    invoke_frame.clear();
    ski::ipc::HelloMessage hello;
    hello.capabilities = ski::ipc::kCapNativeOnly |
                         ski::ipc::kCapCrc32 |
                         ski::ipc::kCapBodySlicing |
                         ski::ipc::kCapWorkerReuse |
                         ski::ipc::kCapCancel |
                         ski::ipc::kCapHandlePass;
    hello.providers = descriptor.providers;
    if (!ski::ipc::encode_hello(0, hello, hello_frame, error))
        return false;
    return ski_vm_native_worker_prepare_invoke(
        entry_bytes, message_payload, request_id, invoke_frame, error,
        handles);
}

bool ski_vm_native_worker_open_providers(
    const std::vector<ski::ipc::ProviderRef> &providers,
    std::shared_ptr<void> &session, std::string &error) {
    if (providers.empty()) {
        error = "native worker hello has no provider";
        return false;
    }
    auto opened = std::make_shared<NativeProviderSession>();
    if (!opened->open_all(providers, error))
        return false;
    session = std::move(opened);
    return true;
}

bool ski_vm_native_worker_decode_invoke(
    const ski::ipc::EntryDescriptorMessage &descriptor,
    const ski::ipc::WireValue &message_value,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    struct value_t *&message_payload, std::string &error) {
    ski::aot::native_provider *provider = ski::aot::active_native_provider();
    if (!provider) {
        error = "native worker has no active provider";
        return false;
    }
    if (!decode_native_descriptor_payload(descriptor, provider, entry, globals,
                                          modules, types, error))
        return false;
    NativeDecodeContext context;
    context.descriptor = &descriptor;
    context.provider = provider;
    std::vector<TypeDesc> resolved_types;
    if (!resolve_native_type_list(descriptor, context, resolved_types,
                                  error))
        return false;
    EntryDescriptorMessage resolved_descriptor = descriptor;
    resolved_descriptor.types = std::move(resolved_types);
    context.descriptor = &resolved_descriptor;
    return decode_native_value(message_value, message_payload, context, 0,
                               error);
}

bool ski_vm_native_worker_encode_result(
    const struct value_t *value, ski::ipc::WireValue &wire,
    std::vector<ski::ipc::TypeDesc> &types, std::string &error) {
    types.clear();
    wire = ski::ipc::WireValue{};
    return encode_native_wire_data(
        value, ski::aot::active_native_provider(), 0, 0, types, wire, error);
}

bool ski_vm_native_worker_decode_result_frame(
    const std::string &frame, struct value_t *&envelope, std::string &error) {
    ski::ipc::FrameHeader header;
    std::string_view meta;
    std::string_view body;
    if (!ski::ipc::decode_frame(frame, header, meta, body, error))
        return false;
    if (header.type == ski::ipc::FrameType::Error) {
        ski::ipc::ErrorMessage message;
        if (!ski::ipc::decode_error(frame, message, error))
            return false;
        error = message.message.empty() ? "native worker reported an error"
                                        : message.message;
        return false;
    }
    if (header.type != ski::ipc::FrameType::Result) {
        error = "unexpected native worker response frame";
        return false;
    }
    ski::ipc::ResultMessage result;
    if (!ski::ipc::decode_result(frame, result, error))
        return false;
    EntryDescriptorMessage descriptor;
    ski::aot::native_provider *provider =
        ski::aot::active_native_provider();
    if (provider) {
        for (std::size_t i = 0; i < provider->provider_count(); ++i) {
            ProviderRef ref;
            ref.provider_id = provider->component_provider_id(i);
            descriptor.providers.push_back(std::move(ref));
        }
    }
    descriptor.types = std::move(result.types);
    NativeDecodeContext context;
    context.descriptor = &descriptor;
    context.provider = provider;
    std::vector<TypeDesc> resolved_types;
    if (!resolve_native_type_list(descriptor, context, resolved_types,
                                  error))
        return false;
    descriptor.types = std::move(resolved_types);
    return decode_native_value(result.value, envelope, context, 0, error);
}