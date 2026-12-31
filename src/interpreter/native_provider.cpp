#include "native_provider.h"

#include "bytecode_ir_codec.h"
#include "scalar_contract.h"

#include "pattern.h"

#include "frame_values.h"
#include "upvalue_registry.h"
#include "valuetype.h"
#include "value_ops.h"
#include "dict.h"
#include "list_grow.h"
#include "builtin_ids.h"
#include "refvalue.h"
#include "diagnostics.h"

#if defined(__GNUC__) || defined(__clang__)
#define SKI_AOT_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define SKI_AOT_ALWAYS_INLINE inline
#endif

#include "structtype.h"
#include "gc.h"
#include "gc_roots.h"
#include "eval.h"
#include "eval_context.h"
#include "fiber.h"
#include "type_text_parser.h"
#include "typecheck_types.h"
#include "scopestack.h"
#include "control_runtime.h"
#include "vm_eval.h"
#include "value_runtime.h"
#include "sha256.h"
#include "vm.h"
#include "vm_internal.h"
#include "import_runtime.h"
#include "package.h"
#include "../platform/platform.h"
#include "vm_helpers.h"
#include "vm_state.h"
#include "vm_host.h"
#include "vm_config.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "iter.h"
#include "vm_eval.h"


#if defined(__APPLE__) && \
    !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
#include "macho_object_loader.h"
#endif

#if !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <unordered_map>
#include <unordered_set>

#if defined(__linux__) && \
    !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ski {
namespace aot {

namespace {

void semantic_bool(ski::transfer_codec::writer &out, bool value) {
    out.u8(value ? 1 : 0);
}

void semantic_type(ski::transfer_codec::writer &out,
                   const struct type_constraint *type) {
    if (!type) {
        out.u8(0);
        return;
    }
    (void)ski::transfer_codec::write_type(out, type);
}

void semantic_value(ski::transfer_codec::writer &out,
                    const struct value_t *value) {
    out.u8(value ? 1 : 0);
    if (!value)
        return;
    std::string error;
    if (!ski::transfer_codec::write_value(out, value, 0, error)) {
        out.str("!unencodable-value");
        out.str(error);
    }
}

void semantic_type_list(
    ski::transfer_codec::writer &out,
    const std::vector<std::shared_ptr<const struct type_constraint>> &types) {
    out.u32(static_cast<std::uint32_t>(types.size()));
    for (const auto &type : types)
        semantic_type(out, type.get());
}

std::vector<std::uint8_t> semantic_upvalue_use(const ski::bc::BytecodeIr &ir) {
    std::vector<std::uint8_t> used(ir.upvalues.size(), 0);
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        switch (op) {
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue:
            case ski::bc::Op::IncDecUpvalue:
                if (ins.b < used.size())
                    used[ins.b] = 1;
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : ir.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < used.size())
            used[index.base_index] = 1;
    }
    return used;
}

class IrSemanticEncoder {
  public:
    std::string describe(const ski::bc::BytecodeIr &ir,
                         const ski::ipc::IrLayout *layout) {
        ski::transfer_codec::writer out;
        out.str("SKIPROTO");
        out.u32(2u);
        active_irs_.insert(&ir);
        write_ir(out, ir, layout, 0);
        active_irs_.erase(&ir);
        return out.data;
    }

  private:
    std::unordered_set<const function_code *> active_functions_;
    std::unordered_set<const ski::bc::BytecodeIr *> active_irs_;

    void write_layout(ski::transfer_codec::writer &out,
                      const ski::ipc::IrLayout *layout) {
        out.u8(layout ? 1 : 0);
        if (!layout)
            return;
        out.u32(static_cast<std::uint32_t>(layout->upvalue_slots.size()));
        for (std::uint32_t slot : layout->upvalue_slots)
            out.u32(slot);
        out.u32(static_cast<std::uint32_t>(layout->default_present.size()));
        for (std::size_t i = 0; i < layout->default_present.size(); ++i) {
            const bool present = layout->default_present[i] != 0;
            out.u8(present ? 1 : 0);
            if (!present)
                continue;
            ski::ipc::CodeId id;
            if (i < layout->default_ids.size())
                id = layout->default_ids[i];
            out.data.append(reinterpret_cast<const char *>(id.bytes.data()),
                            id.bytes.size());
        }
        semantic_bool(out, layout->has_pattern);
        if (layout->has_pattern) {
            out.data.append(
                reinterpret_cast<const char *>(layout->pattern_id.bytes.data()),
                layout->pattern_id.bytes.size());
        }
        out.u32(static_cast<std::uint32_t>(layout->pattern_roots.size()));
        for (std::uint32_t root : layout->pattern_roots)
            out.u32(root);
    }

    void write_bytecode_ir_node(ski::transfer_codec::writer &out,
                          const ski::bc::BytecodeIr &ir,
                          const ski::ipc::IrLayout *layout, int depth) {
        if (!depth || depth > 64) {
            out.u8(0);
            return;
        }
        if (active_irs_.count(&ir)) {
            out.u8(2);
            return;
        }
        out.u8(1);
        active_irs_.insert(&ir);
        write_ir(out, ir, layout, depth);
        active_irs_.erase(&ir);
    }

    void write_nested_ir(ski::transfer_codec::writer &out,
                            const std::shared_ptr<const ski::bc::BytecodeIr> &ir,
                            int depth) {
        out.u8(ir ? 1 : 0);
        if (ir)
            write_bytecode_ir_node(out, *ir, nullptr, depth + 1);
    }

    void write_function_ref(ski::transfer_codec::writer &out,
                            const std::shared_ptr<function_code> &code,
                            int depth) {
        out.u8(code ? 1 : 0);
        if (!code)
            return;
        if (depth > 64 || active_functions_.count(code.get())) {
            out.u8(2);
            return;
        }
        active_functions_.insert(code.get());
        const ski::bc::BytecodeIrPtr body = ski_vm_cached_code_ir(code);
        if (body) {
            out.u8(1);
            ski::ipc::IrLayout layout;
            capture_function_layout(*code, layout);
            write_bytecode_ir_node(out, *body, &layout, depth + 1);
        } else {
            out.u8(0);
            out.str(code->name);
            out.u32(static_cast<std::uint32_t>(code->nparams));
            out.u32(static_cast<std::uint32_t>(code->required_params));
            semantic_bool(out, code->is_method);
            semantic_bool(out, code->variadic);
            semantic_bool(out, code->is_generator);
            out.u32(static_cast<std::uint32_t>(code->upvalue_slots.size()));
            for (std::uint32_t slot : code->upvalue_slots)
                out.u32(slot);
            ski::ipc::IrLayout layout;
            capture_function_layout(*code, layout);
            write_layout(out, &layout);
        }
        active_functions_.erase(code.get());
    }

    void write_fields(
        ski::transfer_codec::writer &out,
        const std::vector<ski::bc::DeclFieldMeta> &fields, int depth) {
        out.u32(static_cast<std::uint32_t>(fields.size()));
        for (const ski::bc::DeclFieldMeta &field : fields) {
            out.str(field.name);
            semantic_type(out, &field.type);
            semantic_bool(out, field.implicit_default);
            semantic_bool(out, field.type_omitted);
            write_function_ref(out, field.default_code, depth);
        }
    }

    void write_ir(ski::transfer_codec::writer &out,
                     const ski::bc::BytecodeIr &ir,
                     const ski::ipc::IrLayout *layout, int depth) {
        out.str(ir.name);
        out.str(ir.package);
        out.u32(ir.version);
        out.u8(ir.variadic ? 1 : 0);
        out.u8(ir.is_generator ? 1 : 0);
        out.u8(ir.is_method ? 1 : 0);
        out.u8(ir.inout_receiver ? 1 : 0);
        out.u8(ir.suppress_inout_capture ? 1 : 0);
        out.u8(ir.inout_self_unchanged ? 1 : 0);
        out.u8(ir.checks_return_type ? 1 : 0);
        out.u8(ir.param_patterns_bound ? 1 : 0);
        out.u8(ir.has_closures ? 1 : 0);
        out.u8(ir.uses_names ? 1 : 0);
        out.u8(ir.uses_params ? 1 : 0);
        out.u8(ir.uses_defers ? 1 : 0);
        out.u8(ir.uses_slots ? 1 : 0);
        out.u8(ir.uses_handlers ? 1 : 0);
        out.u8(ir.params_direct ? 1 : 0);
        out.u8(ir.slots_direct_safe ? 1 : 0);
        out.u8(ir.may_need_type_env ? 1 : 0);
        out.u8(ir.fast_frame_blocked ? 1 : 0);
        out.u8(ir.uses_block_scope_names ? 1 : 0);
        out.u32(ir.nparams);
        out.u32(ir.required_params);
        out.u32(ir.nlocals);
        out.u32(ir.max_stack);

        out.u32(static_cast<std::uint32_t>(ir.code.size()));
        for (const ski::bc::Instr &ins : ir.code) {
            out.u8(ins.op);
            out.u8(ins.flags);
            out.u16(ins.a);
            out.u32(ins.b);
        }
        out.u32(static_cast<std::uint32_t>(ir.consts.size()));
        for (const ski::bc::Constant &constant : ir.consts) {
            out.u8(static_cast<std::uint8_t>(constant.kind));
            switch (constant.kind) {
                case ski::bc::ConstantKind::Value:
                    semantic_value(out, constant.value.get());
                    break;
                case ski::bc::ConstantKind::Name:
                    out.str(constant.name);
                    break;
                case ski::bc::ConstantKind::Type:
                    semantic_type(out, constant.type);
                    break;
                case ski::bc::ConstantKind::Function:
                    write_function_ref(out, constant.function, depth);
                    break;
            }
            semantic_type(out, constant.type);
        }
        out.u32(static_cast<std::uint32_t>(ir.param_names.size()));
        for (const std::string &name : ir.param_names)
            out.str(name);
        out.u32(static_cast<std::uint32_t>(ir.generic_params.size()));
        for (const std::string &name : ir.generic_params)
            out.str(name);
        out.u32(static_cast<std::uint32_t>(ir.generic_constraints.size()));
        for (const std::string &constraint : ir.generic_constraints)
            out.str(constraint);
        out.u32(static_cast<std::uint32_t>(ir.param_types.size()));
        for (const struct type_constraint &type : ir.param_types)
            semantic_type(out, &type);
        semantic_type(out, &ir.return_type);
        out.u32(static_cast<std::uint32_t>(ir.param_patterns.size()));
        for (std::uint32_t root : ir.param_patterns)
            out.u32(root);
        const std::vector<std::uint8_t> used_upvalues =
            semantic_upvalue_use(ir);
        std::uint32_t used_upvalue_count = 0;
        for (std::uint8_t used : used_upvalues)
            used_upvalue_count += used ? 1u : 0u;
        out.u32(used_upvalue_count);
        for (std::size_t i = 0; i < used_upvalues.size(); ++i) {
            if (!used_upvalues[i])
                continue;
            out.u32(static_cast<std::uint32_t>(i));
            out.str(ir.upvalues[i]);
        }
        out.u32(static_cast<std::uint32_t>(ir.slots.size()));
        for (const ski::bc::SlotDesc &slot : ir.slots) {
            out.str(slot.name);
            semantic_type(out, &slot.type);
            semantic_bool(out, slot.is_const);
        }
        out.u32(static_cast<std::uint32_t>(ir.decls.size()));
        for (const ski::bc::DeclDesc &decl : ir.decls) {
            out.str(decl.name);
            semantic_type(out, &decl.type);
            semantic_bool(out, decl.exported);
            semantic_bool(out, decl.is_const);
        }
        const ski::bc::ScalarPlan &plan = ir.scalar_plan;
        out.u32(plan.version);
        semantic_bool(out, plan.eligible);
        out.u8(static_cast<std::uint8_t>(plan.return_kind));
        out.u32(static_cast<std::uint32_t>(plan.params.size()));
        for (const ski::bc::ScalarParamInfo &param : plan.params) {
            out.u32(param.index);
            out.u8(static_cast<std::uint8_t>(param.kind));
            semantic_bool(out, param.entry_guard_required);
        }
        out.u32(static_cast<std::uint32_t>(plan.slots.size()));
        for (const ski::bc::ScalarSlotInfo &slot : plan.slots) {
            out.u32(slot.index);
            out.u8(static_cast<std::uint8_t>(slot.kind));
            semantic_bool(out, slot.immutable);
        }
        out.u32(static_cast<std::uint32_t>(plan.ops.size()));
        for (const ski::bc::ScalarOpInfo &op : plan.ops) {
            out.u32(op.pc);
            out.u8(static_cast<std::uint8_t>(op.lhs_kind));
            out.u8(static_cast<std::uint8_t>(op.rhs_kind));
            out.u8(static_cast<std::uint8_t>(op.result_kind));
        }
        out.u32(static_cast<std::uint32_t>(ir.imports.size()));
        for (const ski::bc::ImportDesc &import : ir.imports) {
            out.str(import.path);
            out.str(import.alias);
            out.str(import.base);
            out.u32(static_cast<std::uint32_t>(import.selections.size()));
            for (const ski::bc::ImportSelectionDesc &selection :
                 import.selections) {
                out.str(selection.name);
                out.str(selection.alias);
                out.u32(selection.slot);
            }
        }
        out.u32(static_cast<std::uint32_t>(ir.iters.size()));
        for (const ski::bc::IterDesc &iter : ir.iters) {
            out.str(iter.key_name);
            out.str(iter.value_name);
            semantic_bool(out, iter.two_vars);
            out.u32(iter.key_slot);
            out.u32(iter.value_slot);
        }
        out.u32(static_cast<std::uint32_t>(ir.index_ops.size()));
        for (const ski::bc::IndexDesc &index : ir.index_ops) {
            out.str(index.base_name);
            out.u32(static_cast<std::uint32_t>(index.fields.size()));
            for (bool field : index.fields)
                semantic_bool(out, field);
            out.u32(static_cast<std::uint32_t>(index.slices.size()));
            for (bool slice : index.slices)
                semantic_bool(out, slice);
            out.u8(static_cast<std::uint8_t>(index.base_kind));
            out.u32(index.base_index);
            out.u32(index.read_cache);
            out.u32(index.const_key);
        }
        out.u32(
            static_cast<std::uint32_t>(ir.store_back_descs.size()));
        for (const ski::bc::StoreBackDesc &place : ir.store_back_descs) {
            out.u32(place.index_desc);
            out.u32(static_cast<std::uint32_t>(place.index_slots.size()));
            for (std::uint32_t slot : place.index_slots)
                out.u32(slot);
        }
        out.u32(static_cast<std::uint32_t>(ir.constructs.size()));
        for (const ski::bc::ConstructDesc &construct : ir.constructs) {
            out.str(construct.source);
            out.str(construct.name);
            out.str(construct.variant);
            semantic_bool(out, construct.is_ref);
            out.u32(static_cast<std::uint32_t>(construct.fields.size()));
            for (const std::string &field : construct.fields)
                out.str(field);
            out.u32(static_cast<std::uint32_t>(construct.spread.size()));
            for (bool spread : construct.spread)
                semantic_bool(out, spread);
            semantic_type_list(out, construct.type_args);
        }
        out.u32(static_cast<std::uint32_t>(ir.field_or_enum.size()));
        for (const ski::bc::FieldOrEnumDesc &field : ir.field_or_enum) {
            out.str(field.source);
            out.str(field.base);
            out.str(field.field);
        }
        out.u32(static_cast<std::uint32_t>(ir.call_descs.size()));
        for (const ski::bc::CallDesc &call : ir.call_descs) {
            out.u32(static_cast<std::uint32_t>(call.spread.size()));
            for (bool spread : call.spread)
                semantic_bool(out, spread);
            semantic_type_list(out, call.type_args);
            out.str(call.method_name);
            semantic_bool(out, call.method_write_back);
            out.u64(call.static_args);
            semantic_bool(out, call.scalar_direct);
            out.u8(call.scalar_return_kind);
            out.u32(
                static_cast<std::uint32_t>(call.scalar_param_kinds.size()));
            for (std::uint8_t kind : call.scalar_param_kinds)
                out.u8(kind);
        }
        out.u32(static_cast<std::uint32_t>(ir.patterns.size()));
        for (const ski::bc::PatternDesc &pattern : ir.patterns) {
            out.u8(static_cast<std::uint8_t>(pattern.kind));
            out.str(pattern.name);
            out.str(pattern.source);
            out.str(pattern.type_name);
            out.str(pattern.variant);
            semantic_type(out, &pattern.type);
            out.i64(pattern.range_start);
            out.i64(pattern.range_end);
            semantic_value(out, pattern.literal_value.get());
            write_nested_ir(out, pattern.literal_expr, depth);
            out.u32(static_cast<std::uint32_t>(pattern.items.size()));
            for (std::uint32_t item : pattern.items)
                out.u32(item);
            out.u32(pattern.child);
            out.u32(static_cast<std::uint32_t>(pattern.fields.size()));
            for (const ski::bc::PatternFieldDesc &field : pattern.fields) {
                out.str(field.key);
                out.str(field.rest_name);
                out.u32(field.pattern);
                semantic_bool(out, field.rest);
            }
            out.u32(
                static_cast<std::uint32_t>(pattern.binding_slots.size()));
            for (const ski::bc::PatternSlotDesc &slot :
                 pattern.binding_slots) {
                out.str(slot.name);
                out.u32(slot.slot);
            }
            semantic_bool(out, pattern.is_dict);
            semantic_bool(out, pattern.qualified);
        }
        out.u32(static_cast<std::uint32_t>(ir.match_arms.size()));
        for (const auto &arms : ir.match_arms) {
            out.u32(static_cast<std::uint32_t>(arms.size()));
            for (const ski::bc::MatchArmDesc &arm : arms) {
                out.u32(arm.pattern);
                semantic_bool(out, arm.has_guard);
            }
        }
        out.u32(static_cast<std::uint32_t>(ir.struct_decls.size()));
        for (const ski::bc::StructDeclMeta &decl : ir.struct_decls) {
            out.str(decl.source);
            out.str(decl.module);
            out.str(decl.name);
            semantic_bool(out, decl.exported);
            out.u32(static_cast<std::uint32_t>(decl.generic_params.size()));
            for (const std::string &param : decl.generic_params)
                out.str(param);
            out.u32(static_cast<std::uint32_t>(decl.generic_defaults.size()));
            for (const std::string &value : decl.generic_defaults)
                out.str(value);
            out.u32(
                static_cast<std::uint32_t>(decl.generic_constraints.size()));
            for (const std::string &value : decl.generic_constraints)
                out.str(value);
            write_fields(out, decl.fields, depth);
        }
        out.u32(static_cast<std::uint32_t>(ir.enum_decls.size()));
        for (const ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
            out.str(decl.source);
            out.str(decl.module);
            out.str(decl.name);
            semantic_bool(out, decl.exported);
            out.u32(static_cast<std::uint32_t>(decl.generic_params.size()));
            for (const std::string &param : decl.generic_params)
                out.str(param);
            out.u32(static_cast<std::uint32_t>(decl.generic_defaults.size()));
            for (const std::string &value : decl.generic_defaults)
                out.str(value);
            out.u32(
                static_cast<std::uint32_t>(decl.generic_constraints.size()));
            for (const std::string &value : decl.generic_constraints)
                out.str(value);
            out.u32(static_cast<std::uint32_t>(decl.variants.size()));
            for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
                out.str(variant.name);
                write_fields(out, variant.fields, depth);
            }
        }
        out.u32(static_cast<std::uint32_t>(ir.protocol_decls.size()));
        for (const ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
            out.str(decl.source);
            out.str(decl.module);
            out.str(decl.name);
            semantic_bool(out, decl.exported);
            out.u32(static_cast<std::uint32_t>(decl.generic_params.size()));
            for (const std::string &param : decl.generic_params)
                out.str(param);
            out.u32(
                static_cast<std::uint32_t>(decl.generic_constraints.size()));
            for (const std::string &constraint : decl.generic_constraints)
                out.str(constraint);
            out.u32(static_cast<std::uint32_t>(decl.methods.size()));
            for (const ski::bc::ProtocolMethodMeta &method : decl.methods) {
                out.str(method.name);
                out.u32(static_cast<std::uint32_t>(method.params.size()));
                for (const ski::bc::ProtocolParamMeta &param :
                     method.params) {
                    out.str(param.name);
                    semantic_type(out, &param.type);
                    semantic_bool(out, param.variadic);
                    semantic_bool(out, param.has_default);
                    semantic_bool(out, param.inout_receiver);
                }
                semantic_type(out, method.return_type.get());
                write_function_ref(out, method.code, depth);
            }
        }
        out.u32(static_cast<std::uint32_t>(ir.impl_decls.size()));
        for (const ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
            out.str(decl.source);
            out.str(decl.type_name);
            out.str(decl.protocol_name);
            semantic_bool(out, decl.has_protocol);
            out.u32(static_cast<std::uint32_t>(decl.methods.size()));
            for (const ski::bc::DeclMethodMeta &method : decl.methods) {
                out.str(method.name);
                write_function_ref(out, method.code, depth);
            }
        }
        out.u32(static_cast<std::uint32_t>(ir.packages.size()));
        for (const ski::bc::PackageDesc &package : ir.packages) {
            out.str(package.name);
            write_nested_ir(out, package.body, depth);
        }
        out.u32(static_cast<std::uint32_t>(ir.defer_irs.size()));
        for (const auto &defer : ir.defer_irs) {
            out.u8(defer ? 1 : 0);
            if (defer)
                write_bytecode_ir_node(out, *defer, nullptr, depth + 1);
        }
        out.u32(static_cast<std::uint32_t>(ir.defer_captures.size()));
        for (const std::vector<ski::bc::DeferCapture> &captures :
             ir.defer_captures) {
            out.u32(static_cast<std::uint32_t>(captures.size()));
            for (const ski::bc::DeferCapture &capture : captures) {
                out.str(capture.name);
                out.u8(static_cast<std::uint8_t>(capture.kind));
                out.u32(capture.index);
            }
        }
        write_layout(out, layout);
    }
};

} // namespace

namespace {

struct function_identity_cache_data {
    ski::ipc::IrLayout layout;
    bool has_layout = false;
    ski::ipc::CodeId code_id{};
    bool has_code_id = false;
};

function_identity_cache_data *function_cache_data_locked(
    const function_code &code, bool create) {
    if (!code.identity_cache.value && create)
        code.identity_cache.value =
            std::make_shared<function_identity_cache_data>();
    return static_cast<function_identity_cache_data *>(
        code.identity_cache.value.get());
}

void compute_function_layout(const function_code &code,
                             ski::ipc::IrLayout &out) {
    out = ski::ipc::IrLayout{};
    out.upvalue_slots = code.upvalue_slots;
    const std::vector<ski::bc::BytecodeIrPtr> defaults =
        ski_vm_default_irs(&code);
    const std::size_t param_count =
        code.nparams > 0 ? static_cast<std::size_t>(code.nparams) : 0u;
    out.default_present.assign(param_count, 0);
    out.default_ids.resize(param_count);
    for (std::size_t i = 0; i < defaults.size() && i < param_count; ++i) {
        if (!defaults[i])
            continue;
        out.default_present[i] = 1;
        out.default_ids[i] = ski::ipc::code_id_from_ir(*defaults[i]);
    }
    ski::bc::BytecodeIrPtr pattern;
    std::vector<std::uint32_t> roots;
    if (ski_vm_cached_param_pattern_ir(&code, pattern, roots) && pattern) {
        out.has_pattern = true;
        out.pattern_id = ski::ipc::code_id_from_ir(*pattern);
        out.pattern_roots = std::move(roots);
    }
}

void cached_bytecode_ir_identity(const ski::bc::BytecodeIr &ir,
                           std::uint64_t &fingerprint,
                           ski::ipc::CodeId &code_id) {
    ski::bc::BytecodeIrIdentityCache &cache = ir.identity_cache;
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.has_identity) {
            fingerprint = cache.fingerprint;
            code_id.bytes = cache.code_id;
            return;
        }
    }
    const std::string descriptor = bytecode_ir_semantic_descriptor(ir);
    const std::string fp_digest = ski_sha256_bytes(
        std::string("ski-ir-v2") + descriptor);
    std::uint64_t computed_fingerprint = 0;
    for (int i = 0; i < 8; ++i) {
        computed_fingerprint |= static_cast<std::uint64_t>(
                                    static_cast<unsigned char>(
                                        fp_digest[(std::size_t)i]))
                                << (8 * i);
    }
    const std::string cid_digest = ski_sha256_bytes(
        std::string("ski-code-v2") + descriptor);
    std::array<std::uint8_t, 16> computed_code_id{};
    std::memcpy(computed_code_id.data(), cid_digest.data(),
                computed_code_id.size());
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (!cache.has_identity) {
        cache.fingerprint = computed_fingerprint;
        cache.code_id = computed_code_id;
        cache.has_identity = true;
    }
    fingerprint = cache.fingerprint;
    code_id.bytes = cache.code_id;
}

} // namespace

bool capture_function_layout(const function_code &code,
                             ski::ipc::IrLayout &out) {
    ski::ipc::IrLayout computed;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(code.identity_cache.mutex);
            generation = code.identity_cache.generation.load(
                std::memory_order_acquire);
            function_identity_cache_data *data =
                function_cache_data_locked(code, false);
            if (data && data->has_layout) {
                out = data->layout;
                return true;
            }
        }
        compute_function_layout(code, computed);
        std::lock_guard<std::mutex> lock(code.identity_cache.mutex);
        if (code.identity_cache.generation.load(
                std::memory_order_acquire) != generation)
            continue;
        function_identity_cache_data *data =
            function_cache_data_locked(code, true);
        if (!data->has_layout) {
            data->layout = computed;
            data->has_layout = true;
        }
        out = data->layout;
        return true;
    }
    out = std::move(computed);
    return true;
}

bool function_code_identity(const function_code &code,
                            const ski::bc::BytecodeIr &body,
                            ski::ipc::CodeId &out) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        ski::ipc::IrLayout layout;
        capture_function_layout(code, layout);
        std::uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(code.identity_cache.mutex);
            generation = code.identity_cache.generation.load(
                std::memory_order_acquire);
            function_identity_cache_data *data =
                function_cache_data_locked(code, false);
            if (data && data->has_code_id) {
                out = data->code_id;
                return true;
            }
        }
        const ski::ipc::CodeId computed =
            ski::ipc::code_id_from_ir(body, layout);
        std::lock_guard<std::mutex> lock(code.identity_cache.mutex);
        if (code.identity_cache.generation.load(
                std::memory_order_acquire) != generation)
            continue;
        function_identity_cache_data *data =
            function_cache_data_locked(code, true);
        if (!data->has_code_id) {
            data->code_id = computed;
            data->has_code_id = true;
        }
        out = data->code_id;
        return true;
    }
    ski::ipc::IrLayout layout;
    capture_function_layout(code, layout);
    out = ski::ipc::code_id_from_ir(body, layout);
    return true;
}

std::string bytecode_ir_semantic_descriptor(const ski::bc::BytecodeIr &ir,
                                      const ski::ipc::IrLayout *layout) {
    IrSemanticEncoder encoder;
    return encoder.describe(ir, layout);
}

std::uint64_t bytecode_ir_fingerprint(const ski::bc::BytecodeIr &ir) {
    std::uint64_t fingerprint = 0;
    ski::ipc::CodeId code_id;
    cached_bytecode_ir_identity(ir, fingerprint, code_id);
    return fingerprint;
}

ski::ipc::CodeId bytecode_ir_identity_code_id(const ski::bc::BytecodeIr &ir) {
    if (ir.has_native_code_id) {
        ski::ipc::CodeId id;
        id.bytes = ir.native_code_id;
        return id;
    }
    std::uint64_t fingerprint = 0;
    ski::ipc::CodeId code_id;
    cached_bytecode_ir_identity(ir, fingerprint, code_id);
    return code_id;
}

/* Resolve a BytecodeIr against the active provider.  Manifest-backed Protos carry
 * a provider-assigned code id and have no bytecode to hash; ordinary source
 * or image Protos resolve through the normalized semantic fingerprint. */
static const ski_aot_entry *find_bytecode_ir_entry(native_provider *provider,
                                             const ski::bc::BytecodeIr &ir) {
    if (!provider)
        return nullptr;
    if (ir.has_native_code_id) {
        ski::ipc::CodeId id;
        id.bytes = ir.native_code_id;
        return provider->find_code(id);
    }
    return provider->find(bytecode_ir_fingerprint(ir));
}

static struct value_t *try_native_call_def(
    function_def *def, struct value_t *const *args, std::size_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args,
    bool &handled, bool allow_generator);
namespace {

static struct value_t *try_tiny_direct_call(
    function_def *def, struct value_t *const *args, std::size_t argc,
    bool &handled);

struct native_frame;
static const std::string *interned_source_for_code(const function_code *code);
static const std::string *interned_package_for_code(const function_code *code);

static SKI_AOT_ALWAYS_INLINE std::size_t pointer_cache_slot(
    const void *pointer, std::size_t mask) {
    std::uintptr_t x = reinterpret_cast<std::uintptr_t>(pointer);
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ull;
    x ^= x >> 23;
    return static_cast<std::size_t>(x) & mask;
}

SKI_THREAD_LOCAL native_provider *g_active_provider = nullptr;
SKI_THREAD_LOCAL function_def *g_current_def = nullptr;
SKI_THREAD_LOCAL const ski::bc::BytecodeIr *g_current_ir = nullptr;
SKI_THREAD_LOCAL bool g_top_level_call = false;
constinit SKI_THREAD_LOCAL diag_runtime_state *g_hot_diag_state = nullptr;

static SKI_AOT_ALWAYS_INLINE diag_runtime_state *hot_diag_state() {
    diag_runtime_state *hot = g_hot_diag_state;
    if (!hot) {
        hot = diag_current_hot_state();
        g_hot_diag_state = hot;
    }
    return hot;
}

struct aot_native_call_scope {
    const ski::bc::BytecodeIr *saved_ir = nullptr;
    function_def *saved_def = nullptr;
    bool saved_top_level = false;
    const std::string *saved_private_package = nullptr;
    std::string *saved_package_name = nullptr;
    std::string *saved_source_name = nullptr;
    bool changed_package = false;
    bool changed_source = false;

    SKI_AOT_ALWAYS_INLINE aot_native_call_scope(
        const ski::bc::BytecodeIr *ir, function_def *def,
        const function_code *code, const std::string *canonical_package,
        const std::string *canonical_source) {
        saved_ir = g_current_ir;
        saved_def = g_current_def;
        saved_top_level = g_top_level_call;
        saved_private_package = current_private_package;
        g_current_ir = ir;
        g_current_def = def;
        g_top_level_call = false;
        diag_runtime_state &hot = *hot_diag_state();
        const std::string *package =
            code ? &code->package : (ir ? &ir->package : nullptr);
        if (package && !package->empty()) {
            const std::string *canonical =
                canonical_package ? canonical_package : package;
            if (canonical != hot.cached_jit_package_ptr) {
                if (package->size() != hot.package_name.size() ||
                    (package->size() != 0 &&
                     std::memcmp(package->data(), hot.package_name.data(),
                                 package->size()) != 0)) {
                    saved_package_name = new std::string(hot.package_name);
                    changed_package = true;
                    diag_set_package_name(*package);
                }
                hot.cached_jit_package_ptr = canonical;
            }
        }
        if (package)
            current_private_package = package;
        const std::string *source = code ? &code->source : nullptr;
        if (source && !source->empty()) {
            const std::string *canonical =
                canonical_source ? canonical_source : source;
            const std::string *current_source =
                hot.interned_current_source_valid
                    ? hot.interned_current_source
                    : diag_current_interned_source();
            if (canonical != current_source) {
                saved_source_name = new std::string(hot.source_name);
                changed_source = true;
                diag_set_source_name(*source);
                hot.interned_current_source = canonical;
                hot.interned_current_source_valid = true;
            }
        }
    }

    SKI_AOT_ALWAYS_INLINE ~aot_native_call_scope() {
        g_current_ir = saved_ir;
        g_current_def = saved_def;
        g_top_level_call = saved_top_level;
        current_private_package = saved_private_package;
        if (changed_package) {
            diag_set_package_name(*saved_package_name);
            delete saved_package_name;
        }
        if (changed_source) {
            diag_set_source_name(*saved_source_name);
            delete saved_source_name;
        }
    }
};
SKI_THREAD_LOCAL std::vector<native_frame *> g_frame_stack;
std::atomic<std::uint64_t> g_native_calls{0};

struct native_call_cache_entry {
    const function_code *code = nullptr;
    std::uint64_t lifetime_id = 0;
    const native_provider *provider = nullptr;
    const ski::bc::BytecodeIr *ir = nullptr;
    const ski_aot_entry *entry = nullptr;
    const std::string *interned_package = nullptr;
    const std::string *interned_source = nullptr;
};

SKI_THREAD_LOCAL native_call_cache_entry native_call_cache[128];

void clear_native_call_cache() {
    for (native_call_cache_entry &entry : native_call_cache)
        entry = native_call_cache_entry{};
}


void *make_int(long long value) {
    return newintval(value);
}

void *make_char(long long value) {
    return newcharval((unsigned int)value);
}

void *make_byte(long long value) {
    return newbyteval((unsigned int)value);
}

long long int_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_int)
        return 0;
    return ((struct int_value_t *)value)->value;
}

long long value_kind(void *value) {
    if (!value)
        return 0;
    switch (((struct value_t *)value)->type) {
        case T_int: return 1;
        case T_float: return 2;
        case T_bool: return 3;
        case T_char: return 4;
        case T_byte: return 5;
        default: return 0;
    }
}

long long char_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_char)
        return 0;
    return ((struct char_value_t *)value)->value;
}

long long byte_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_byte)
        return 0;
    return ((struct byte_value_t *)value)->value;
}

double float_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_float)
        return 0.0;
    return ((struct float_value_t *)value)->value;
}

long long bool_value(void *value) {
    if (!value || ((struct value_t *)value)->type != T_bool)
        return 0;
    return ((struct bool_value_t *)value)->value ? 1 : 0;
}

void *scalar_int_binary_op(long long op, long long lhs, long long rhs) {
    return ski::scalar::apply_int_binary((char)op, lhs, rhs);
}

void *scalar_float_binary_op(long long op, double lhs, double rhs) {
    return ski::scalar::apply_float_binary((char)op, lhs, rhs);
}

void *scalar_int_unary_op(long long op, long long value) {
    if (op == '-')
        return ski::scalar::apply_int_negate(value);
    yyerror("unsupported unary scalar operator");
    return nullptr;
}

void *scalar_byte_binary_op(long long op, long long lhs, long long rhs) {
    return ski::scalar::apply_byte_binary((char)op, lhs, rhs);
}

void *scalar_byte_mixed_shift_op(long long op, long long lhs, long long rhs,
                                 long long lhs_byte) {
    return ski::scalar::apply_byte_mixed_shift((char)op, lhs, rhs,
                                               lhs_byte != 0);
}

static SKI_VALUE_ALWAYS_INLINE struct value_t *apply_binary_value_fast(
    int op, struct value_t *left, struct value_t *right) {
    if (left && right && left->type == T_int && right->type == T_int) {
        const long long x = ((struct int_value_t *)left)->value;
        const long long y = ((struct int_value_t *)right)->value;
        switch (op) {
            case '+': return new_int_checked((__int128)x + y);
            case '-': return new_int_checked((__int128)x - y);
            case '*': return new_int_checked((__int128)x * y);
            case '/':
                if (y == 0) {
                    yyerror("division by zero");
                    return nullptr;
                }
                return new_int_checked((__int128)x / y);
            case '%':
                if (y == 0) {
                    yyerror("modulo by zero");
                    return nullptr;
                }
                return new_int_checked((__int128)x % y);
            case '&': return newintval(x & y);
            case '|': return newintval(x | y);
            case '^': return newintval(x ^ y);
            case 's':
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                    return nullptr;
                }
                return newintval(
                    (long long)((unsigned long long)x << y));
            case 'r':
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                    return nullptr;
                }
                return newintval(x >> y);
            case 'z':
                if (y < 0 || y >= 64) {
                    yyerror("shift count %lld out of range", y);
                    return nullptr;
                }
                return newintval(
                    (long long)((unsigned long long)x >> y));
            default:
                break;
        }
    }
    return apply_binary_value(op, left, right);
}

void *binary_op(long long op, void *left, void *right) {
    return apply_binary_value_fast((int)op, (struct value_t *)left,
                                   (struct value_t *)right);
}

void release_value(void *value) {
    release_value_fast((struct value_t *)value);
}

void *dup_value(void *value) {
    return dup_value_fast((struct value_t *)value);
}

void *unary_op(long long op, void *value) {
    if (!value)
        return nullptr;
    struct value_t *v = (struct value_t *)value;
    if (op == '-')
        return apply_unary_negate(v);
    if (op == '~') {
        if (v->type == T_int)
            return newintval(~((struct int_value_t *)v)->value);
        if (v->type == T_byte)
            return newbyteval(~((struct byte_value_t *)v)->value & 0xFFu);
    }
    return nullptr;
}

static long long compare_value_pointers(long long op,
                                        const struct value_t *l,
                                        const struct value_t *r) {
    if (!l || !r)
        return -1;
    bool scalar_result = false;
    if (ski::value_compare::try_scalar(l, r, (int)op, scalar_result))
        return scalar_result ? 1 : 0;
    if (l->type == T_string && r->type == T_string) {
        const struct string_value_t *ls =
            (const struct string_value_t *)l;
        const struct string_value_t *rs =
            (const struct string_value_t *)r;
        const char *a = ls->value;
        const char *b = rs->value;
        int cmp;
        if ((op == 3 || op == 4) && ls->storage && rs->storage) {
            if (ls->storage == rs->storage) {
                cmp = 0;
            } else if (ls->storage->data.size() !=
                       rs->storage->data.size()) {
                cmp = ls->storage->data.size() < rs->storage->data.size()
                          ? -1
                          : 1;
            } else if (string_storage_hash(ls->storage.get()) !=
                       string_storage_hash(rs->storage.get())) {
                cmp = 1;
            } else {
                cmp = a == b ? 0 : std::strcmp(a, b);
            }
        } else {
            cmp = a == b ? 0 : std::strcmp(a, b);
        }
        bool out = false;
        if (!ski::value_compare::relation_from_cmp((int)op, cmp, out))
            return -1;
        return out ? 1 : 0;
    }
    struct value_t *result = do_compare(
        (int)op, const_cast<struct value_t *>(l),
        const_cast<struct value_t *>(r));
    if (!result)
        return -1;
    const long long matched = truthy(result) ? 1 : 0;
    freeval(result);
    return matched;
}

long long compare_values(long long op, void *left, void *right) {
    return compare_value_pointers(op, (const struct value_t *)left,
                                  (const struct value_t *)right);
}

void *null_value() {
    return newnull();
}

void *make_builtin(long long functype) {
    return newbuiltinval((int)functype);
}

struct symbol *current_global_symbol(long long slot, const char *name);
struct upvalue_cell *current_upvalue(long long index);

bool index_base_is_const(const ski::bc::IndexDesc &desc) {
    if (!g_current_ir)
        return false;
    switch (desc.base_kind) {
        case ski::bc::IndexBaseKind::Slot:
            return desc.base_index < g_current_ir->slots.size() &&
                   g_current_ir->slots[desc.base_index].is_const;
        case ski::bc::IndexBaseKind::Param:
            return desc.base_index == 0 && g_current_ir->is_method &&
                   !g_current_ir->inout_receiver;
        case ski::bc::IndexBaseKind::Upvalue: {
            struct upvalue_cell *cell = current_upvalue(desc.base_index);
            return cell && cell->is_const;
        }
        case ski::bc::IndexBaseKind::Global: {
            struct symbol *sym = current_global_symbol(
                (long long)desc.base_index, desc.base_name.c_str());
            return sym && sym->is_const;
        }
        case ski::bc::IndexBaseKind::Name:
        default: {
            struct symbol *sym =
                current_global_symbol(-1, desc.base_name.c_str());
            return sym && sym->is_const;
        }
    }
}

struct temporary_index_symbol {
    struct symbol sym{};
    struct value_t **storage = nullptr;
    explicit temporary_index_symbol(void *address)
        : storage((struct value_t **)address) {
        sym.val = storage ? *storage : nullptr;
        sym.global_slot = UINT32_MAX;
        type_constraint_set_any(&sym.type);
    }
    ~temporary_index_symbol() {
        if (storage)
            *storage = sym.val;
    }
    bool ready(const ski::bc::IndexDesc &desc, long long desc_index,
               const ski::bc::BytecodeIr *ir) {
        if (!storage || !ir || desc_index < 0 ||
            (std::size_t)desc_index >= ir->index_ops.size() ||
            desc.const_key == UINT32_MAX || desc.fields.size() != 1 ||
            desc.const_key >= ir->consts.size() ||
            ir->consts[desc.const_key].kind !=
                ski::bc::ConstantKind::Value ||
            !ir->consts[desc.const_key].value)
            return false;
        sym.name = const_cast<char *>(desc.base_name.c_str());
        sym.name_len = desc.base_name.size();
        sym.is_const = index_base_is_const(desc);
        return true;
    }
};

void *assign_index_const(long long desc_index, void *slot_address,
                         void *value) {
    if (!g_current_ir) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::IndexDesc &desc =
        g_current_ir->index_ops[(std::size_t)desc_index];
    temporary_index_symbol temp(slot_address);
    if (!temp.ready(desc, desc_index, g_current_ir)) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const struct value_t *key =
        g_current_ir->consts[desc.const_key].value.get();
    return assign_index_const_symbol(
        &temp.sym, desc.base_name.c_str(), key, desc.fields[0],
        !desc.slices.empty() && desc.slices[0], (struct value_t *)value,
        true, nullptr, false);
}

void *compound_index_const(long long desc_index, void *slot_address,
                           long long op, void *value) {
    if (!g_current_ir) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::IndexDesc &desc =
        g_current_ir->index_ops[(std::size_t)desc_index];
    temporary_index_symbol temp(slot_address);
    if (!temp.ready(desc, desc_index, g_current_ir)) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const struct value_t *key =
        g_current_ir->consts[desc.const_key].value.get();
    return compound_index_const_symbol(
        &temp.sym, desc.base_name.c_str(), (int)op, key, desc.fields[0],
        (struct value_t *)value, true, nullptr, nullptr);
}

void *incdec_index_const(long long desc_index, void *slot_address,
                         long long delta, long long prefix) {
    if (!g_current_ir)
        return nullptr;
    const ski::bc::IndexDesc &desc =
        g_current_ir->index_ops[(std::size_t)desc_index];
    temporary_index_symbol temp(slot_address);
    if (!temp.ready(desc, desc_index, g_current_ir))
        return nullptr;
    const struct value_t *key =
        g_current_ir->consts[desc.const_key].value.get();
    return increment_index_const_symbol(
        &temp.sym, desc.base_name.c_str(), (int)delta, prefix != 0, key,
        desc.fields[0], true, nullptr);
}

long long iter_length(void *value, long long two_vars) {
    if (!value)
        return -1;
    struct value_t *v = (struct value_t *)value;
    if (v->type == T_dict)
        return (long long)((struct dict_value_t *)v)->payload->items.size();
    if (two_vars)
        return -1;
    switch (v->type) {
        case T_list:
            return (long long)((struct list_value_t *)v)
                ->payload->items.size();
        case T_string:
            return (long long)string_length((struct string_value_t *)v);
        case T_bytes:
            return (long long)((struct bytes_value_t *)v)->value.size();
        default:
            return -1;
    }
}

void *iter_item(void *value, long long index, long long which,
                long long two_vars) {
    if (!value || index < 0)
        return nullptr;
    struct value_t *v = (struct value_t *)value;
    const std::size_t i = (std::size_t)index;
    if (v->type == T_dict) {
        struct dict_value_t *dict = (struct dict_value_t *)v;
        if (i >= dict->payload->items.size())
            return nullptr;
        if (two_vars)
            return dupval(which == 0
                              ? dict->payload->items[i].first
                              : dict->payload->items[i].second);
        struct list_value_t *pair = newtupleval();
        pair->payload->items.push_back(
            dupval(dict->payload->items[i].first));
        pair->payload->items.push_back(
            dupval(dict->payload->items[i].second));
        return pair;
    }
    if (v->type == T_list) {
        struct list_value_t *list = (struct list_value_t *)v;
        return i < list->payload->items.size()
                   ? dupval(list->payload->items[i])
                   : nullptr;
    }
    if (v->type == T_string) {
        unsigned int codepoint = 0;
        if (!string_codepoint_at((struct string_value_t *)v, i, codepoint))
            return nullptr;
        return newcharval(codepoint);
    }
    if (v->type == T_bytes) {
        struct bytes_value_t *bytes = (struct bytes_value_t *)v;
        return i < bytes->value.size()
                   ? newbyteval((unsigned char)bytes->value[i])
                   : nullptr;
    }
    return nullptr;
}

struct boxed_direct_handle {
    struct value_t *owned = nullptr;
    function_def *def = nullptr;
    bool inline_owned = false;
    struct func_value_t inline_func;

    boxed_direct_handle() = default;
    boxed_direct_handle(const boxed_direct_handle &) = delete;
    boxed_direct_handle &operator=(const boxed_direct_handle &) = delete;
    boxed_direct_handle(boxed_direct_handle &&other) noexcept
        : def(other.def), inline_owned(other.inline_owned) {
        if (inline_owned) {
            inline_func.type = T_func;
            inline_func.def = std::move(other.inline_func.def);
            owned = (struct value_t *)&inline_func;
            other.inline_owned = false;
            other.owned = nullptr;
        } else {
            owned = other.owned;
            other.owned = nullptr;
        }
        other.def = nullptr;
    }
    boxed_direct_handle &operator=(boxed_direct_handle &&other) noexcept {
        if (this != &other) {
            if (owned && !inline_owned)
                freeval(owned);
            inline_func.def = nullptr;
            inline_owned = other.inline_owned;
            def = other.def;
            if (inline_owned) {
                inline_func.type = T_func;
                inline_func.def = std::move(other.inline_func.def);
                owned = (struct value_t *)&inline_func;
                other.inline_owned = false;
                other.owned = nullptr;
            } else {
                owned = other.owned;
                other.owned = nullptr;
            }
            other.def = nullptr;
        }
        return *this;
    }
    ~boxed_direct_handle() {
        if (owned && !inline_owned)
            freeval(owned);
    }
};

struct fast_field_cache_entry {
    const void *def = nullptr;
    long long field = -1;
    long long generation = 0;
    long long serial = 0;
};
static_assert(sizeof(fast_field_cache_entry) == 32,
              "field cache entry layout must match generated code");

struct native_frame {
    ski::frame_values params;
    ski::frame_values slots;
    ski::upvalue_registry upvalues;
    std::vector<std::vector<defer_record>> defer_scopes;
    std::vector<void *> iter_handles;
    std::vector<struct value_t *> operand_roots;
    std::vector<std::size_t> operand_root_marks;
    std::vector<boxed_direct_handle> direct_call_handles;
    struct native_handler {
        long long kind;
        long long scope_depth;
        std::size_t inout_mark;
        bool capture = false;
        eval_capture_snapshot snapshot;
    };
    std::vector<native_handler> handlers;
    bool pushed_function_scope = false;
    bool params_borrowed = false;
    bool roots_registered = false;
    long long scope_depth = 0;
    scope_context *context = nullptr;
};

void visit_native_frame(void *ctx, gc_mark_fn mark, void *mark_ctx) {
    native_frame *frame = (native_frame *)ctx;
    for (struct value_t *value : frame->params) {
        if (value)
            mark(mark_ctx, value);
    }
    for (struct value_t *value : frame->slots) {
        if (value)
            mark(mark_ctx, value);
    }
    for (const ski::intrusive_ptr<struct upvalue_cell> &cell :
         frame->upvalues.cells()) {
        struct value_t *value = upvalue_cell_value(cell.get());
        if (value)
            mark(mark_ctx, value);
    }
    for (const std::vector<defer_record> &scope : frame->defer_scopes) {
        for (const defer_record &record : scope) {
            for (const ski::intrusive_ptr<struct upvalue_cell> &cell :
                 record.upvalues) {
                if (!cell)
                    continue;
                struct value_t *value = upvalue_cell_value(cell.get());
                if (value)
                    mark(mark_ctx, value);
            }
        }
    }
    for (void *handle : frame->iter_handles)
        native_iter_mark_roots(handle, mark, mark_ctx);
    for (const boxed_direct_handle &handle : frame->direct_call_handles) {
        if (handle.owned)
            mark(mark_ctx, handle.owned);
    }
    for (struct value_t *value : frame->operand_roots) {
        if (value)
            mark(mark_ctx, value);
    }
}

void visit_native_frames(void *ctx, gc_mark_fn mark, void *mark_ctx) {
    scope_context *context = (scope_context *)ctx;
    if (!context)
        return;
    for (void *raw : context->native_root_frames) {
        native_frame *frame = (native_frame *)raw;
        if (frame)
            visit_native_frame(frame, mark, mark_ctx);
    }
}

static bool value_needs_gc_root_container(const struct value_t *value);

static SKI_VALUE_ALWAYS_INLINE bool value_needs_gc_root(
    const struct value_t *value) {
    if (!value)
        return false;
    switch (value->type) {
        case T_int:
        case T_float:
        case T_bool:
        case T_char:
        case T_byte:
        case T_string:
        case T_bytes:
        case T_tensor:
        case T_null:
            return false;
        case T_struct:
        case T_enum:
            return value_needs_gc_root_container(value);
        default:
            return true;
    }
}

static bool value_needs_gc_root_container(const struct value_t *value) {
    if (value->type == T_struct) {
        const struct struct_value_t *sv =
            (const struct struct_value_t *)value;
        if (!sv->payload)
            return false;
        for (const struct value_t *field : sv->payload->fields) {
            if (!field)
                continue;
            switch (field->type) {
                case T_int:
                case T_float:
                case T_bool:
                case T_char:
                case T_byte:
                case T_string:
                case T_bytes:
                case T_tensor:
                case T_null:
                    break;
                default:
                    return true;
            }
        }
        return false;
    }
    const struct enum_value_t *ev = (const struct enum_value_t *)value;
    if (!ev->payload)
        return false;
    for (const struct value_t *field : ev->payload->fields) {
        if (!field)
            continue;
        switch (field->type) {
            case T_int:
            case T_float:
            case T_bool:
            case T_char:
            case T_byte:
            case T_string:
            case T_bytes:
            case T_tensor:
            case T_null:
                break;
            default:
                return true;
        }
    }
    return false;
}

static void ensure_frame_roots(native_frame *frame) {
    if (!frame || frame->roots_registered)
        return;
    if (!frame->context)
        frame->context = &active_scope_context();
    scope_context &context = *frame->context;
    bool visitor_ok = context.native_root_visitor_registered &&
                      context.native_root_visitor_mark <
                          context.gc_roots.size();
    if (visitor_ok) {
        const gc_root_frame &entry =
            context.gc_roots[context.native_root_visitor_mark];
        visitor_ok = entry.kind == gc_root_frame::Kind::Visitor &&
                     entry.ctx == &context &&
                     entry.visit == &visit_native_frames;
    }
    if (!visitor_ok) {
        context.native_root_visitor_mark =
            gc_roots_push_visitor_inline(context, &context,
                                         &visit_native_frames);
        context.native_root_visitor_registered = true;
    }
    context.native_root_frames.push_back(frame);
    frame->roots_registered = true;
}

static void frame_note_root_value(native_frame *frame,
                                  const struct value_t *value) {
    if (frame && !frame->roots_registered &&
        value_needs_gc_root(value))
        ensure_frame_roots(frame);
}

long long compare_frame_values(void *frame_ptr, long long left_kind,
                               long long left_index, void *left_const,
                               long long right_kind, long long right_index,
                               void *right_const, long long op) {
    native_frame *frame = (native_frame *)frame_ptr;
    auto resolve = [&](long long kind, long long index, void *constant,
                       const struct value_t *&out) -> bool {
        switch (kind) {
            case 0:
                if (!frame || !g_current_ir || index < 0 ||
                    (std::size_t)index >= g_current_ir->slots.size() ||
                    (std::size_t)index >= frame->slots.size())
                    return false;
                out = frame->slots[(std::size_t)index];
                return true;
            case 1:
                if (!frame || index < 0 ||
                    (std::size_t)index >= frame->params.size())
                    return false;
                out = frame->params[(std::size_t)index];
                return true;
            case 2:
                out = (const struct value_t *)constant;
                return true;
            default:
                return false;
        }
    };
    const struct value_t *lhs = nullptr;
    const struct value_t *rhs = nullptr;
    if (!resolve(left_kind, left_index, left_const, lhs) ||
        !resolve(right_kind, right_index, right_const, rhs))
        return -1;
    return compare_value_pointers(op, lhs, rhs);
}

void *get_index_frame_values(void *frame_ptr, long long base_kind,
                            long long base_index, void *base_const,
                            long long key_kind, long long key_index,
                            void *key_const, long long is_field) {
    native_frame *frame = (native_frame *)frame_ptr;
    auto resolve = [&](long long kind, long long index, void *constant,
                       struct value_t *&out) -> bool {
        switch (kind) {
            case 0:
                if (!frame || !g_current_ir || index < 0 ||
                    (std::size_t)index >= g_current_ir->slots.size() ||
                    (std::size_t)index >= frame->slots.size())
                    return false;
                out = frame->slots[(std::size_t)index];
                return true;
            case 1:
                if (!frame || index < 0 ||
                    (std::size_t)index >= frame->params.size())
                    return false;
                out = frame->params[(std::size_t)index];
                return true;
            case 2:
                out = (struct value_t *)constant;
                return true;
            default:
                return false;
        }
    };
    struct value_t *container = nullptr;
    struct value_t *key = nullptr;
    if (!resolve(base_kind, base_index, base_const, container) ||
        !resolve(key_kind, key_index, key_const, key))
        return nullptr;
    if (!is_field && container && key) {
        if (container->type == T_list && key->type == T_int) {
            long long i = ((struct int_value_t *)key)->value;
            struct list_value_t *lv = (struct list_value_t *)container;
            if (lv->payload) {
                if (i < 0)
                    i += (long long)lv->payload->items.size();
                if (i >= 0 &&
                    (unsigned long long)i < lv->payload->items.size()) {
                    struct value_t *result =
                        dup_value_fast(lv->payload->items[(std::size_t)i]);
                    value_propagate_readonly_fast(container, result);
                    return result;
                }
            }
        } else if (container->type == T_dict && key->type == T_string) {
            struct dict_value_t *dv =
                (struct dict_value_t *)container;
            int found = dict_find_index_string_fast(dv, key);
            if (found >= 0 && dv->payload) {
                struct value_t *result = dup_value_fast(
                    dv->payload->items[(std::size_t)found].second);
                value_propagate_readonly_fast(container, result);
                return result;
            }
        }
    }
    return ski_vm_read_member_value(container, key, is_field != 0);
}

void *binary_frame_values(void *frame_ptr, long long left_kind,
                          long long left_index, void *left_const,
                          long long right_kind, long long right_index,
                          void *right_const, long long op) {
    native_frame *frame = (native_frame *)frame_ptr;
    auto resolve = [&](long long kind, long long index, void *constant,
                       struct value_t *&out) -> bool {
        switch (kind) {
            case 0:
                if (!frame || !g_current_ir || index < 0 ||
                    (std::size_t)index >= g_current_ir->slots.size() ||
                    (std::size_t)index >= frame->slots.size())
                    return false;
                out = frame->slots[(std::size_t)index];
                return true;
            case 1:
                if (!frame || index < 0 ||
                    (std::size_t)index >= frame->params.size())
                    return false;
                out = frame->params[(std::size_t)index];
                return true;
            case 2:
                out = (struct value_t *)constant;
                return true;
            default:
                return false;
        }
    };
    struct value_t *lhs = nullptr;
    struct value_t *rhs = nullptr;
    if (!resolve(left_kind, left_index, left_const, lhs) ||
        !resolve(right_kind, right_index, right_const, rhs))
        return nullptr;
    return apply_binary_value_fast((int)op, lhs, rhs);
}

struct native_frame_pool {
    std::vector<native_frame *> frames;
    ~native_frame_pool() {
        for (native_frame *frame : frames)
            delete frame;
        frames.clear();
    }
    bool empty() const { return frames.empty(); }
    std::size_t size() const { return frames.size(); }
    native_frame *back() { return frames.back(); }
    void pop_back() { frames.pop_back(); }
    void push_back(native_frame *frame) { frames.push_back(frame); }
};

SKI_THREAD_LOCAL native_frame_pool free_native_frames;

bool native_bytecode_ir_needs_scope(const ski::bc::BytecodeIr *ir) {
    if (!ir)
        return true;
    return ir->uses_names || ir->has_closures ||
           ir->uses_handlers || ir->uses_defers ||
           !ir->param_patterns.empty() ||
           !ir->patterns.empty() || !ir->iters.empty() ||
           ir->is_generator;
}

struct aot_fast_frame_state {
    void **params = nullptr;
    void **slots = nullptr;
    void *free_int_head_addr = nullptr;
    void *free_int_count_addr = nullptr;
    void *small_int_values = nullptr;
    void *stats_enabled_addr = nullptr;
    std::uint64_t value_type_offset = 0;
    std::uint64_t int_value_offset = 0;
    std::uint64_t int_interned_offset = 0;
    std::uint64_t int_value_size = 0;
    std::uint64_t int_type_tag = 0;
    std::uint64_t small_int_min = 0;
    std::uint64_t small_int_max = 0;
    std::uint64_t max_free_ints = 0;
    void *interrupt_addr = nullptr;
    void *exec_cancel_addr = nullptr;
    void *exec_init_addr = nullptr;
    void *exec_deadline_addr = nullptr;
    void *gc_pending_addr = nullptr;
    void *gc_scope_budget_addr = nullptr;
    void *gc_cell_alloc_addr = nullptr;
    void *gc_cell_budget_addr = nullptr;
    void *gc_ref_alloc_addr = nullptr;
    void *gc_stress_addr = nullptr;
    std::uint64_t struct_def_offset = 0;
    std::uint64_t struct_payload_raw_offset = 0;
    std::uint64_t payload_fields_offset = 0;
    std::uint64_t field_list_data_offset = 0;
    std::uint64_t field_list_size_offset = 0;
    std::uint64_t struct_type_tag = 0;
    void *struct_generation_addr = nullptr;
    void *field_cache_ptr = nullptr;
    std::uint64_t frame_serial = 0;
    void *poll_countdown_addr = nullptr;
    void *frame_ptr = nullptr;
};

constinit SKI_THREAD_LOCAL std::uint64_t g_aot_poll_countdown = 32;

struct aot_fast_frame_tls {
    aot_fast_frame_state state;
    bool initialized = false;
};

SKI_THREAD_LOCAL aot_fast_frame_tls aot_fast_frame_tls_state;

static void init_fast_frame_state(aot_fast_frame_state &state) {
    {
        state.free_int_head_addr = (void *)&free_int_head;
        state.free_int_count_addr = (void *)&free_int_count;
        state.small_int_values = (void *)g_small_int_values;
        state.stats_enabled_addr = (void *)&ski_value_stats_enabled;
        state.value_type_offset = offsetof(struct value_t, type);
        state.int_value_offset = offsetof(struct int_value_t, value);
        state.int_interned_offset = offsetof(struct int_value_t, interned);
        state.int_value_size = sizeof(struct int_value_t);
        state.int_type_tag = (std::uint64_t)T_int;
        state.small_int_min = (std::uint64_t)(std::int64_t)kSmallIntMin;
        state.small_int_max = (std::uint64_t)(std::int64_t)kSmallIntMax;
        state.max_free_ints = (std::uint64_t)kMaxFreeInts;
        state.interrupt_addr = (void *)&g_interrupted;
        state.exec_cancel_addr = exec_cancel_token_slot_address();
        state.exec_init_addr = (void *)&g_exec_budget_initialized;
        state.exec_deadline_addr = (void *)&g_exec_deadline_ms;
        gc_safepoint_fast_addresses safepoint =
            gc_safepoint_fast_addresses_get();
        state.gc_pending_addr = safepoint.pending_scopes;
        state.gc_scope_budget_addr = safepoint.scope_budget;
        state.gc_cell_alloc_addr = safepoint.cell_allocations;
        state.gc_cell_budget_addr = safepoint.cell_budget;
        state.gc_ref_alloc_addr = safepoint.ref_allocations;
        state.gc_stress_addr = safepoint.stress_mode;
        struct struct_value_t value_probe{};
        struct struct_payload payload_probe;
        state.struct_def_offset = (std::uint64_t)(
            reinterpret_cast<char *>(&value_probe.def) -
            reinterpret_cast<char *>(&value_probe));
        state.struct_payload_raw_offset = (std::uint64_t)(
            reinterpret_cast<char *>(&value_probe.payload_raw) -
            reinterpret_cast<char *>(&value_probe));
        state.payload_fields_offset = (std::uint64_t)(
            reinterpret_cast<char *>(&payload_probe.fields) -
            reinterpret_cast<char *>(&payload_probe));
        std::size_t field_data_off = 0;
        std::size_t field_size_off = 0;
        struct_field_list::layout_offsets(field_data_off, field_size_off);
        state.field_list_data_offset = field_data_off;
        state.field_list_size_offset = field_size_off;
        state.struct_type_tag = (std::uint64_t)T_struct;
        state.struct_generation_addr =
            (void *)&g_structtype_registry_generation;
        state.frame_serial = 1;
        state.poll_countdown_addr = (void *)&g_aot_poll_countdown;
        aot_fast_frame_tls_state.initialized = true;
    }
}

static SKI_AOT_ALWAYS_INLINE void *bind_fast_frame_state(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    aot_fast_frame_state &state = aot_fast_frame_tls_state.state;
    if (!aot_fast_frame_tls_state.initialized)
        init_fast_frame_state(state);
    state.frame_ptr = (void *)frame;
    state.params =
        frame ? (void **)frame->params.data() : nullptr;
    state.slots =
        frame ? (void **)frame->slots.data() : nullptr;
    return &state;
}

void *fast_frame_init(void *pointer) {
    return bind_fast_frame_state(pointer);
}

void *fast_global_cell(long long slot, const char *name, long long length) {
    (void)length;
    if (!name || !*name)
        return nullptr;
    if (g_current_def && g_current_def->code) {
        const function_code *code = g_current_def->code.get();
        for (const std::string &upvalue : code->upvalues) {
            if (upvalue == name)
                return nullptr;
        }
    }
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || sym->is_const || !sym->val ||
        sym->val->type != T_int)
        return nullptr;
    if (sym->type.kind != TYPE_ANY) {
        if (sym->type.kind != TYPE_INT || sym->type.nullable)
            return nullptr;
    }
    return (void *)&sym->val;
}

struct param_borrow_cache_entry {
    const ski::bc::BytecodeIr *ir = nullptr;
    bool borrowable = false;
};

SKI_THREAD_LOCAL param_borrow_cache_entry param_borrow_cache[64];

static bool bytecode_ir_params_borrowable(const ski::bc::BytecodeIr *ir) {
    if (!ir)
        return false;
    const std::size_t slot = pointer_cache_slot(ir, 63u);
    param_borrow_cache_entry &cached = param_borrow_cache[slot];
    if (cached.ir == ir)
        return cached.borrowable;
    bool borrowable =
        ir->nparams > 0 && !ir->variadic && !ir->is_generator &&
        !ir->has_closures && !ir->uses_defers &&
        !ir->inout_receiver && ir->param_patterns.empty();
    if (borrowable) {
        for (const ski::bc::Instr &ins : ir->code) {
            const ski::bc::Op op = (ski::bc::Op)ins.op;
            if (op == ski::bc::Op::StoreParam ||
                op == ski::bc::Op::CompoundParam ||
                op == ski::bc::Op::IncDecParam ||
                op == ski::bc::Op::StoreBack ||
                op == ski::bc::Op::StoreBackPlace ||
                op == ski::bc::Op::StoreResultBackPlace) {
                borrowable = false;
                break;
            }
            if (op == ski::bc::Op::AssignIndex ||
                op == ski::bc::Op::CompoundIndex ||
                op == ski::bc::Op::IncDecIndex) {
                if (ins.b < ir->index_ops.size() &&
                    ir->index_ops[ins.b].base_kind ==
                        ski::bc::IndexBaseKind::Param) {
                    borrowable = false;
                    break;
                }
            }
        }
    }
    cached.ir = ir;
    cached.borrowable = borrowable;
    return borrowable;
}

std::atomic<std::uint64_t> g_aot_provider_generation{1};

struct field_cache_block {
    const ski::bc::BytecodeIr *ir = nullptr;
    fast_field_cache_entry entries[16];
};

struct field_cache_tls_state {
    std::uint64_t provider_generation = 0;
    const ski::bc::BytecodeIr *last_ir = nullptr;
    field_cache_block *last_block = nullptr;
    const ski::bc::BytecodeIr *recent_ir[8] = {};
    field_cache_block *recent_block[8] = {};
    std::vector<std::unique_ptr<field_cache_block>> blocks;
    std::unordered_map<const ski::bc::BytecodeIr *, field_cache_block *> map;
};

SKI_THREAD_LOCAL field_cache_tls_state field_cache_tls;

void *fast_field_cache_init() {
    const std::uint64_t generation =
        g_aot_provider_generation.load(std::memory_order_relaxed);
    if (field_cache_tls.provider_generation != generation) {
        field_cache_tls.provider_generation = generation;
        field_cache_tls.last_ir = nullptr;
        field_cache_tls.last_block = nullptr;
        for (int i = 0; i < 8; ++i) {
            field_cache_tls.recent_ir[i] = nullptr;
            field_cache_tls.recent_block[i] = nullptr;
        }
        field_cache_tls.blocks.clear();
        field_cache_tls.map.clear();
    }
    const ski::bc::BytecodeIr *ir = g_current_ir;
    if (!ir)
        return nullptr;
    if (field_cache_tls.last_ir == ir && field_cache_tls.last_block)
        return (void *)&field_cache_tls.last_block->entries[0];
    for (int i = 0; i < 8; ++i) {
        if (field_cache_tls.recent_ir[i] == ir &&
            field_cache_tls.recent_block[i]) {
            field_cache_tls.last_ir = ir;
            field_cache_tls.last_block = field_cache_tls.recent_block[i];
            return (void *)&field_cache_tls.last_block->entries[0];
        }
    }
    field_cache_block *block = nullptr;
    auto found = field_cache_tls.map.find(ir);
    if (found != field_cache_tls.map.end())
        block = found->second;
    if (!block) {
        auto fresh = std::make_unique<field_cache_block>();
        fresh->ir = ir;
        block = fresh.get();
        field_cache_tls.blocks.push_back(std::move(fresh));
        field_cache_tls.map.emplace(ir, block);
    }
    for (int i = 7; i > 0; --i) {
        field_cache_tls.recent_ir[i] = field_cache_tls.recent_ir[i - 1];
        field_cache_tls.recent_block[i] = field_cache_tls.recent_block[i - 1];
    }
    field_cache_tls.recent_ir[0] = ir;
    field_cache_tls.recent_block[0] = block;
    field_cache_tls.last_ir = ir;
    field_cache_tls.last_block = block;
    return (void *)&block->entries[0];
}

void *frame_new(void **args, long long nparams, long long nslots) {
    native_frame *frame = nullptr;
    if (!free_native_frames.empty()) {
        frame = free_native_frames.back();
        free_native_frames.pop_back();
    } else {
        frame = new native_frame();
    }
    frame->params.resize((std::size_t)(nparams < 0 ? 0 : nparams));
    const bool borrow_params =
        nparams > 0 && bytecode_ir_params_borrowable(g_current_ir);
    frame->params_borrowed = borrow_params;
    bool need_roots = false;
    for (long long i = 0; i < nparams; ++i) {
        struct value_t *value = borrow_params
                                    ? (struct value_t *)args[i]
                                    : dup_value_fast(
                                          (struct value_t *)args[i]);
        frame->params[(std::size_t)i] = value;
        if (!borrow_params && value_needs_gc_root(value))
            need_roots = true;
    }
    frame->slots.resize((std::size_t)(nslots < 0 ? 0 : nslots));
    const bool tracks_defers =
        g_current_ir && g_current_ir->uses_defers;
    if (tracks_defers)
        frame->defer_scopes.emplace_back();
    if (!g_top_level_call &&
        (!g_current_def || native_bytecode_ir_needs_scope(g_current_ir))) {
        std::shared_ptr<scope_t> closure =
            g_current_def ? g_current_def->closure : current_scope();
        pushscope_closure(closure);
        frame->pushed_function_scope = true;
    }
    frame->context = &active_scope_context();
    if (need_roots)
        ensure_frame_roots(frame);
    g_frame_stack.push_back(frame);
    return frame;
}

void *fast_frame_enter(void **args, long long nparams, long long nslots) {
    native_frame *frame = nullptr;
    if (!free_native_frames.empty()) {
        frame = free_native_frames.back();
        free_native_frames.pop_back();
    } else {
        frame = new native_frame();
    }
    frame->params.resize((std::size_t)(nparams < 0 ? 0 : nparams));
    const bool borrow_params =
        nparams > 0 && bytecode_ir_params_borrowable(g_current_ir);
    frame->params_borrowed = borrow_params;
    bool need_roots = false;
    for (long long i = 0; i < nparams; ++i) {
        struct value_t *value =
            borrow_params ? (struct value_t *)args[i]
                          : dup_value_fast((struct value_t *)args[i]);
        frame->params[(std::size_t)i] = value;
        if (!borrow_params && value_needs_gc_root(value))
            need_roots = true;
    }
    frame->slots.resize((std::size_t)(nslots < 0 ? 0 : nslots));
    const ski::bc::BytecodeIr *ir = g_current_ir;
    if (ir && ir->uses_defers)
        frame->defer_scopes.emplace_back();
    if (!g_top_level_call &&
        (!g_current_def || native_bytecode_ir_needs_scope(ir))) {
        std::shared_ptr<scope_t> closure =
            g_current_def ? g_current_def->closure : current_scope();
        pushscope_closure(closure);
        frame->pushed_function_scope = true;
    }
    frame->context = &active_scope_context();
    if (need_roots)
        ensure_frame_roots(frame);
    g_frame_stack.push_back(frame);
    return bind_fast_frame_state(frame);
}

void frame_free(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    if (frame->roots_registered && frame->context) {
        std::vector<void *> &frames =
            frame->context->native_root_frames;
        if (!frames.empty() && frames.back() == frame) {
            frames.pop_back();
        } else {
            for (auto it = frames.begin(); it != frames.end(); ++it) {
                if (*it == frame) {
                    frames.erase(it);
                    break;
                }
            }
        }
    }
    frame->roots_registered = false;
    for (void *handle : frame->iter_handles)
        native_iter_end(handle);
    frame->iter_handles.clear();
    frame->upvalues.close_all();
    if (frame->pushed_function_scope)
        ski_vm_eval_popscope();
    if (!g_frame_stack.empty() && g_frame_stack.back() == frame)
        g_frame_stack.pop_back();
    else
        for (auto it = g_frame_stack.begin(); it != g_frame_stack.end(); ++it)
            if (*it == frame) { g_frame_stack.erase(it); break; }
    if (frame->params_borrowed)
        frame->params.forget_all();
    else
        frame->params.release_all();
    frame->params_borrowed = false;
    frame->slots.release_all();
    frame->defer_scopes.clear();
    frame->operand_roots.clear();
    frame->operand_root_marks.clear();
    frame->direct_call_handles.clear();
    frame->handlers.clear();
    frame->scope_depth = 0;
    frame->pushed_function_scope = false;
    frame->roots_registered = false;
    frame->context = nullptr;
    if (free_native_frames.size() < 256)
        free_native_frames.push_back(frame);
    else
        delete frame;
}

void frame_roots_push(void *pointer, void **values, long long count) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    frame->operand_root_marks.push_back(frame->operand_roots.size());
    if (!values || count <= 0)
        return;
    for (long long i = 0; i < count; ++i) {
        struct value_t *value = (struct value_t *)values[i];
        if (!value_needs_gc_root(value))
            continue;
        if (!frame->roots_registered)
            ensure_frame_roots(frame);
        frame->operand_roots.push_back(value);
    }
}

void frame_roots_pop(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || frame->operand_root_marks.empty())
        return;
    const std::size_t mark = frame->operand_root_marks.back();
    frame->operand_root_marks.pop_back();
    if (mark <= frame->operand_roots.size())
        frame->operand_roots.resize(mark);
}

void *frame_param(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || index < 0 || (std::size_t)index >= frame->params.size())
        return nullptr;
    return frame->params[(std::size_t)index];
}

void frame_set_param(void *pointer, long long index, void *value) {
    native_frame *frame = (native_frame *)pointer;
    if (frame && index >= 0) {
        frame->params.reset((std::size_t)index, (struct value_t *)value);
        frame_note_root_value(frame, (struct value_t *)value);
    }
}

void *frame_slot(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || index < 0 || (std::size_t)index >= frame->slots.size())
        return nullptr;
    return frame->slots[(std::size_t)index];
}

void frame_set_slot(void *pointer, long long index, void *value) {
    native_frame *frame = (native_frame *)pointer;
    if (frame && index >= 0) {
        frame->slots.reset((std::size_t)index, (struct value_t *)value);
        frame_note_root_value(frame, (struct value_t *)value);
    }
}

void *compound_op(long long op, void *old_value, void *rhs,
                  long long binary_assign) {
    if (binary_assign)
        return apply_binary_value((int)op, (struct value_t *)old_value,
                                  (struct value_t *)rhs);
    return apply_compound_value((int)op, (struct value_t *)old_value,
                                (struct value_t *)rhs);
}

void *increment_op(void *value, long long delta) {
    return apply_increment((struct value_t *)value, (int)delta);
}

void *check_result(void *value, void **error_out) {
    if (error_out)
        *error_out = nullptr;
    if (!value)
        return nullptr;
    struct value_t *v = (struct value_t *)value;
    if (v->type != T_result)
        return v;
    struct result_value_t *result = (struct result_value_t *)v;
    if (result->ok) {
        struct value_t *inner = dupval(result->value);
        freeval(v);
        return inner ? inner : newnull();
    }
    if (error_out)
        *error_out = result->error ? dupval(result->error)
                                   : newerrorval("fail", "");
    freeval(v);
    return nullptr;
}

static bool primitive_constraint_matches(const struct type_constraint &type,
                                         const struct value_t *value) {
    if (!value || type.nullable)
        return false;
    switch (type.kind) {
        case TYPE_INT: return value->type == T_int;
        case TYPE_FLOAT: return value->type == T_float;
        case TYPE_BOOL: return value->type == T_bool;
        case TYPE_CHAR: return value->type == T_char;
        case TYPE_BYTE: return value->type == T_byte;
        case TYPE_STRING: return value->type == T_string;
        case TYPE_BYTES: return value->type == T_bytes;
        default: return false;
    }
}

static struct value_t *slot_store_internal(native_frame *frame,
                                           long long index,
                                           struct value_t *value,
                                           bool define, bool exact) {
    if (!frame || !g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->slots.size() ||
        (std::size_t)index >= frame->slots.size()) {
        yyerror("invalid bytecode slot");
        freeval(value);
        return nullptr;
    }
    const ski::bc::SlotDesc &slot =
        g_current_ir->slots[(std::size_t)index];
    if (!define && slot.is_const) {
        yyerror("cannot assign to constant %s", slot.name.c_str());
        freeval(value);
        return nullptr;
    }
    if (!value) {
        yyerror("invalid slot value");
        return nullptr;
    }
    auto needs_readonly_thaw = [](const struct value_t *item) {
        if (!item)
            return false;
        switch (item->type) {
            case T_list:
            case T_dict:
            case T_struct:
            case T_bytes:
            case T_tensor:
            case T_userdata:
                return true;
            default:
                return false;
        }
    };
    struct value_t *old = frame->slots[(std::size_t)index];
    if (exact) {
        value = coerce_store_exact(value);
        if (!value)
            return nullptr;
    } else if (slot.type.kind == TYPE_ANY) {
        const bool plain_scalar =
            !needs_readonly_thaw(value) &&
            (!old || !is_ref_value(old));
        if (!plain_scalar) {
            value = coerce_store_unconstrained(value, old);
            if (!value)
                return nullptr;
        }
    } else if (primitive_constraint_matches(slot.type, value)) {
        if (needs_readonly_thaw(value))
            value_thaw_for_store_fast(value);
    } else {
        value = coerce_store_value(&slot.type, old, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(&slot.type, value)) {
            yyerror("variable %s expects %s, got %s", slot.name.c_str(),
                    type_constraint_name(&slot.type), typename_of(value));
            freeval(value);
            return nullptr;
        }
    }
    if (slot.is_const && needs_readonly_thaw(value))
        value_mark_readonly(value);
    if (old != value)
        release_value_fast(old);
    frame->slots[(std::size_t)index] = value;
    frame_note_root_value(frame, value);
    return value;
}

void *slot_store(void *pointer, long long index, void *input,
                 long long define, long long exact) {
    native_frame *frame = (native_frame *)pointer;
    struct value_t *stored = slot_store_internal(
        frame, index, (struct value_t *)input, define != 0, exact != 0);
    if (!stored)
        return nullptr;
    return define ? newnull() : dupval(stored);
}

static char slot_store_ok_sentinel;

void *slot_store_discard(void *pointer, long long index, void *input,
                         long long define, long long exact) {
    native_frame *frame = (native_frame *)pointer;
    struct value_t *stored = slot_store_internal(
        frame, index, (struct value_t *)input, define != 0, exact != 0);
    return stored ? (void *)&slot_store_ok_sentinel : nullptr;
}

void *binary_slots(void *pointer, long long left_index,
                   long long right_index, long long dest_index,
                   long long op, long long keep_result) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir ||
        left_index < 0 || right_index < 0 || dest_index < 0 ||
        (std::size_t)left_index >= frame->slots.size() ||
        (std::size_t)right_index >= frame->slots.size() ||
        (std::size_t)dest_index >= frame->slots.size()) {
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    struct value_t *left = frame->slots[(std::size_t)left_index];
    struct value_t *right = frame->slots[(std::size_t)right_index];
    struct value_t *computed = apply_binary_value_fast(
        (int)op, left, right);
    if (!computed)
        return nullptr;
    struct value_t *stored = slot_store_internal(
        frame, dest_index, computed, false, false);
    if (!stored)
        return nullptr;
    return keep_result ? dupval(stored)
                       : (void *)&slot_store_ok_sentinel;
}

void *binary_slot_const(void *pointer, long long slot_index, long long op,
                        void *rhs, long long keep_result) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || slot_index < 0 ||
        (std::size_t)slot_index >= frame->slots.size()) {
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    struct value_t *left = frame->slots[(std::size_t)slot_index];
    struct value_t *computed = apply_binary_value_fast(
        (int)op, left, (struct value_t *)rhs);
    if (!computed)
        return nullptr;
    struct value_t *stored = slot_store_internal(
        frame, slot_index, computed, false, false);
    if (!stored)
        return nullptr;
    return keep_result ? dupval(stored)
                       : (void *)&slot_store_ok_sentinel;
}

void *compound_slot(void *pointer, long long slot_index, long long op,
                    void *rhs, long long binary_assign,
                    long long keep_result) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || slot_index < 0 ||
        (std::size_t)slot_index >= frame->slots.size()) {
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    struct value_t *old = frame->slots[(std::size_t)slot_index];
    struct value_t *computed =
        binary_assign ? apply_binary_value_fast((int)op, old,
                                                (struct value_t *)rhs)
                      : apply_compound_value((int)op, old,
                                             (struct value_t *)rhs);
    if (!computed)
        return nullptr;
    struct value_t *stored = slot_store_internal(
        frame, slot_index, computed, false, false);
    if (!stored)
        return nullptr;
    return keep_result ? dupval(stored)
                       : (void *)&slot_store_ok_sentinel;
}

void *incdec_slot(void *pointer, long long slot_index, long long delta,
                  long long prefix, long long keep_result) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || slot_index < 0 ||
        (std::size_t)slot_index >= frame->slots.size()) {
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    struct value_t *old = frame->slots[(std::size_t)slot_index];
    if (!old) {
        yyerror("invalid slot value");
        return nullptr;
    }
    struct value_t *old_copy =
        (!prefix && keep_result) ? dupval(old) : nullptr;
    struct value_t *updated = apply_increment(old, (int)delta);
    if (!updated) {
        freeval(old_copy);
        return nullptr;
    }
    struct value_t *stored = slot_store_internal(
        frame, slot_index, updated, false, false);
    if (!stored) {
        freeval(old_copy);
        return nullptr;
    }
    if (!keep_result)
        return (void *)&slot_store_ok_sentinel;
    return prefix ? dupval(stored) : old_copy;
}

void *param_store(void *pointer, long long index, void *input,
                  long long exact) {
    native_frame *frame = (native_frame *)pointer;
    struct value_t *value = (struct value_t *)input;
    if (!frame || !g_current_ir || index < 0 ||
        (std::size_t)index >= frame->params.size()) {
        yyerror("invalid bytecode parameter slot");
        freeval(value);
        return nullptr;
    }
    if (index == 0 && g_current_ir->is_method &&
        !g_current_ir->inout_receiver) {
        yyerror("cannot assign to constant self");
        freeval(value);
        return nullptr;
    }
    if (!value) {
        yyerror("invalid parameter value");
        return nullptr;
    }
    struct value_t *old = frame->params[(std::size_t)index];
    const struct type_constraint *type =
        (std::size_t)index < g_current_ir->param_types.size()
            ? &g_current_ir->param_types[(std::size_t)index]
            : nullptr;
    if (exact) {
        value = coerce_store_exact(value);
        if (!value)
            return nullptr;
    } else if (!type || type->kind == TYPE_ANY) {
        value = coerce_store_unconstrained(value, old);
        if (!value)
            return nullptr;
    } else {
        value = coerce_store_value(type, old, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(type, value)) {
            yyerror("parameter %s expects %s, got %s",
                    index < (long long)g_current_ir->param_names.size()
                        ? g_current_ir->param_names[(std::size_t)index]
                              .c_str()
                        : "?",
                    type_constraint_name(type), typename_of(value));
            freeval(value);
            return nullptr;
        }
    }
    frame->params.reset((std::size_t)index, value);
    frame_note_root_value(frame, value);
    return dupval(value);
}

void frame_clear_slot(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || index < 0 ||
        (std::size_t)index >= frame->slots.size())
        return;
    if (!frame->upvalues.cells().empty())
        frame->upvalues.close_at(&frame->slots[(std::size_t)index]);
    frame->slots.release_at((std::size_t)index);
}

void *frame_param_address(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || index < 0 || (std::size_t)index >= frame->params.size())
        return nullptr;
    return &frame->params[(std::size_t)index];
}

void *frame_slot_address(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || index < 0 || (std::size_t)index >= frame->slots.size())
        return nullptr;
    return &frame->slots[(std::size_t)index];
}

void *call_method_value_impl(void *receiver, void *name, void **args,
                             long long argc, bool write_back);
void *take_failure_value();

void *call_spread_method(void *receiver, void *name, void **items,
                         long long count, const unsigned char *spread_flags,
                         long long write_back, void **error_out) {
    if (error_out)
        *error_out = nullptr;
    if (!receiver || !name) {
        if (error_out)
            *error_out = newerrorval("runtime", "method receiver is null");
        return nullptr;
    }
    std::vector<struct value_t *> args;
    args.reserve((std::size_t)count);
    for (long long i = 0; i < count; ++i) {
        struct value_t *item = (struct value_t *)items[i];
        if (spread_flags && spread_flags[i]) {
            if (!item || item->type != T_list) {
                yyerror("spread expects a list, got %s", typename_of(item));
                for (struct value_t *arg : args)
                    freeval(arg);
                if (error_out)
                    *error_out = take_failure_value();
                return nullptr;
            }
            struct list_value_t *list = (struct list_value_t *)item;
            for (struct value_t *element : list->payload->items)
                args.push_back(dupval(element));
        } else {
            args.push_back(dupval(item));
        }
    }
    struct value_t *result = nullptr;
    try {
        result = (struct value_t *)call_method_value_impl(
            receiver, name,
            args.empty() ? nullptr
                         : reinterpret_cast<void **>(args.data()),
            (long long)args.size(), write_back != 0);
    } catch (ski::vm::vm_unwind &unwind) {
        for (struct value_t *arg : args)
            freeval(arg);
        if (unwind.kind != UnwindKind::Fail)
            throw;
        if (error_out) {
            *error_out = unwind.value;
            unwind.value = nullptr;
            return nullptr;
        }
        throw;
    } catch (...) {
        for (struct value_t *arg : args)
            freeval(arg);
        throw;
    }
    for (struct value_t *arg : args)
        freeval(arg);
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        struct value_t *error = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        freeval(result);
        if (error_out) {
            *error_out = error;
        } else {
            eval_raise(error);
        }
        return nullptr;
    }
    if (!result) {
        struct value_t *error =
            (struct value_t *)take_failure_value();
        if (error_out) {
            *error_out = error;
        } else {
            eval_raise(error);
        }
        return nullptr;
    }
    return result;
}

void *call_spread_ex(void *callee, void **items, long long count,
                     const unsigned char *spread_flags, long long flags,
                     long long desc_index, void **error_out) {
    if (error_out)
        *error_out = nullptr;
    if (!callee) {
        if (error_out)
            *error_out = newerrorval("runtime", "callable is null");
        return nullptr;
    }
    std::vector<struct value_t *> args;
    args.reserve((std::size_t)count);
    for (long long i = 0; i < count; ++i) {
        struct value_t *item = (struct value_t *)items[i];
        if (spread_flags && spread_flags[i]) {
            if (!item || item->type != T_list) {
                yyerror("spread expects a list, got %s", typename_of(item));
                for (struct value_t *arg : args)
                    freeval(arg);
                if (error_out)
                    *error_out = take_failure_value();
                return nullptr;
            }
            struct list_value_t *list = (struct list_value_t *)item;
            for (struct value_t *element : list->payload->items)
                args.push_back(dupval(element));
        } else {
            args.push_back(dupval(item));
        }
    }
    std::vector<std::shared_ptr<const struct type_constraint>> type_args;
    if (g_current_ir && desc_index >= 0 &&
        (std::size_t)desc_index < g_current_ir->call_descs.size())
        type_args =
            g_current_ir->call_descs[(std::size_t)desc_index].type_args;
    struct value_t *call_callee = (struct value_t *)callee;
    struct value_t *duplicated = nullptr;
    if (!type_args.empty() &&
        (call_callee->type == T_func || call_callee->type == T_method)) {
        duplicated = dupval(call_callee);
        if (duplicated->type == T_func)
            ((struct func_value_t *)duplicated)->type_args = type_args;
        else
            ((struct method_value_t *)duplicated)->type_args = type_args;
        call_callee = duplicated;
    }
    struct value_t *result = nullptr;
    try {
        if ((flags & 4) != 0) {
            if (!ski_vm_host().fn_ski_vm_call_value_args_raw) {
                for (struct value_t *arg : args)
                    freeval(arg);
                yyerror("raw async call is not available");
                freeval(duplicated);
                if (error_out)
                    *error_out = take_failure_value();
                return nullptr;
            }
            result = ski_vm_host().fn_ski_vm_call_value_args_raw(
                call_callee, std::move(args));
        } else if ((flags & 1) != 0) {
            result = ski::vm::fiber_launch_host(
                call_callee, std::move(args), (flags & 2) != 0, type_args);
        } else {
            result = call_value_args(call_callee, std::move(args));
        }
    } catch (ski::vm::vm_unwind &unwind) {
        freeval(duplicated);
        if (unwind.kind != UnwindKind::Fail)
            throw;
        if (error_out) {
            *error_out = unwind.value;
            unwind.value = nullptr;
            return nullptr;
        }
        throw;
    }
    freeval(duplicated);
    if (!result) {
        struct value_t *error =
            (struct value_t *)take_failure_value();
        if (error_out) {
            *error_out = error;
        } else {
            eval_raise(error);
        }
        return nullptr;
    }
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        struct value_t *error = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        freeval(result);
        if (error_out) {
            *error_out = error;
        } else {
            eval_raise(error);
        }
        return nullptr;
    }
    return result;
}

void *call_spread(void *callee, void **items, long long count,
                  const unsigned char *spread_flags) {
    std::vector<struct value_t *> args;
    args.reserve((std::size_t)count);
    for (long long i = 0; i < count; ++i) {
        struct value_t *item = (struct value_t *)items[i];
        if (spread_flags && spread_flags[i]) {
            if (!item || item->type != T_list) {
                yyerror("spread expects a list, got %s", typename_of(item));
                for (struct value_t *arg : args)
                    freeval(arg);
                return nullptr;
            }
            struct list_value_t *list = (struct list_value_t *)item;
            for (struct value_t *element : list->payload->items)
                args.push_back(dupval(element));
        } else {
            args.push_back(dupval(item));
        }
    }
    return call_value_args((struct value_t *)callee, std::move(args));
}

void iter_fail() {
    yyerror("cannot iterate this value in native code");
    std::abort();
}

void run_native_defer_scope(native_frame *frame,
                            std::vector<defer_record> &records) {
    if (records.empty())
        return;
    std::vector<defer_record> defers = std::move(records);
    records.clear();

    /* A defer runs while the generator may be closing; do not let the
     * pending control state abort the deferred expression. */
    eval_context &context = active_eval_context();
    const eval_control_kind saved_control = context.control;
    struct value_t *saved_value = context.control_value;
    context.control = EVAL_CONTROL_NONE;
    context.control_value = nullptr;

    scope_context &scopes = active_scope_context();
    const std::shared_ptr<scope_t> saved_scope = scopes.current;
    for (std::size_t i = defers.size(); i > 0; --i) {
        ski::intrusive_ptr<function_def> def = ski::make_intrusive<function_def>();
        def->upvalues = std::move(defers[i - 1].upvalues);
        if (!defers[i - 1].ir)
            continue;
        /* Locals travel as captured upvalues; free function names still
         * resolve through the defining function's closure (for example a
         * module-private helper called from a deferred expression). */
        std::shared_ptr<scope_t> defer_scope =
            g_current_def ? g_current_def->closure : nullptr;
        if (!defer_scope)
            defer_scope = active_scope_context().global_scope;
        scopes.current = defer_scope ? defer_scope : saved_scope;
        def->closure = scopes.current;
        struct value_t *result = nullptr;
        native_provider *provider = active_native_provider();
        const ski_aot_entry *entry =
            find_bytecode_ir_entry(provider, *defers[i - 1].ir);
        if (entry && entry->entry) {
            using entry_type =
                struct value_t *(*)(void *, struct value_t **);
            native_call_scope scope(defers[i - 1].ir.get(), def.get());
            result = ((entry_type)entry->entry)(provider->helpers(),
                                                nullptr);
#ifdef SKI_NATIVE_AOT_RUNTIME
        } else {
            eval_raise(newerrorval(
                "runtime",
                "native-AOT runtime cannot execute a non-native defer body"));
        }
#else
        } else if (!ski::vm::aot_strict_vm_fallback(*defers[i - 1].ir)) {
            result = ski_vm_execute_ir(*defers[i - 1].ir, def);
        }
#endif
        scopes.current = saved_scope;
        freeval(result);
    }

    const eval_control_kind defer_control = context.control;
    struct value_t *defer_value = context.control_value;
    if (saved_control == EVAL_CONTROL_CLOSE &&
        defer_control == EVAL_CONTROL_FAIL) {
        /* A failing defer during close replaces the internal close signal so
         * the generator caller observes the error. */
        freeval(saved_value);
        context.control = defer_control;
        context.control_value = defer_value;
    } else if (saved_control != EVAL_CONTROL_NONE) {
        freeval(defer_value);
        context.control = saved_control;
        context.control_value = saved_value;
    } else if (defer_control != EVAL_CONTROL_NONE) {
        context.control = defer_control;
        context.control_value = defer_value;
    }
    (void)frame;
}

void push_scope(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (frame) {
        if (g_current_ir && g_current_ir->uses_defers)
            frame->defer_scopes.emplace_back();
        ++frame->scope_depth;
    }
    ski_vm_eval_pushscope();
}

void pop_scope(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || frame->scope_depth <= 0)
        return;
    if (!frame->defer_scopes.empty()) {
        /* Move the records out first: running them can re-enter this frame
         * and mutate defer_scopes. */
        std::vector<defer_record> records =
            std::move(frame->defer_scopes.back());
        frame->defer_scopes.pop_back();
        run_native_defer_scope(frame, records);
    }
    --frame->scope_depth;
    ski_vm_eval_popscope();
}

const char *name_text(void *value);

static void *finish_checked_native_result(struct value_t *result,
                                          void **error_out) {
    /* Some callees report a failure through the eval control state
     * instead of a null result (for example a failing defer during
     * generator.close). */
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        struct value_t *error = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        if (error_out) {
            *error_out = error;
            freeval(result);
            return nullptr;
        }
        eval_raise(error);
        freeval(result);
        return nullptr;
    }
    if (!result) {
        struct value_t *error = (struct value_t *)take_failure_value();
        if (error_out) {
            *error_out = error;
            return nullptr;
        }
        eval_raise(error);
        return nullptr;
    }
    return result;
}

void *call_value_checked(void *callee, void **args, long long argc,
                         void **error_out, long long line = 0,
                         long long column = 0) {
    if (error_out)
        *error_out = nullptr;
    struct value_t *result = nullptr;
    auto finish_result = [&]() -> void * {
        return finish_checked_native_result(result, error_out);
    };
    if (callee && ((struct value_t *)callee)->type == T_func &&
        active_native_provider()) {
        struct func_value_t *function = (struct func_value_t *)callee;
        if (function->def && function->def->code &&
            function->def->code->generic_params.empty() &&
            !function->def->code->variadic &&
            !function->def->code->is_generator) {
            bool tiny_handled = false;
            struct value_t *tiny = try_tiny_direct_call(
                function->def.get(), (struct value_t *const *)args,
                (std::size_t)argc, tiny_handled);
            if (tiny_handled) {
                note_native_call();
                result = tiny;
                return finish_result();
            }
            if (line > 0) {
                g_error_line = (int)line;
                g_error_column = (int)column;
            }
            bool handled = false;
            try {
                result = try_native_call_def(
                    function->def.get(),
                    (struct value_t *const *)args, (std::size_t)argc,
                    nullptr, handled, false);
            } catch (ski::vm::vm_unwind &unwind) {
                if (unwind.kind != UnwindKind::Fail)
                    throw;
                if (error_out) {
                    *error_out = unwind.value;
                    unwind.value = nullptr;
                    return nullptr;
                }
                throw;
            }
            if (handled)
                return finish_result();
            result = nullptr;
        }
    }
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    std::vector<struct value_t *> owned;
    owned.reserve((std::size_t)argc);
    for (long long i = 0; i < argc; ++i)
        owned.push_back(dupval((struct value_t *)args[i]));
    try {
        result = call_value_args((struct value_t *)callee, std::move(owned));
    } catch (ski::vm::vm_unwind &unwind) {
        if (unwind.kind != UnwindKind::Fail)
            throw;
        if (error_out) {
            *error_out = unwind.value;
            unwind.value = nullptr;
            return nullptr;
        }
        throw;
    }
    return finish_result();
}

/* Call with launch / awaited / raw-async flags, mirroring the VM's Call. */
void *call_value_launch(void *callee, void **args, long long argc,
                        long long flags) {
    std::vector<struct value_t *> owned;
    owned.reserve((std::size_t)argc);
    for (long long i = 0; i < argc; ++i)
        owned.push_back(dupval((struct value_t *)args[i]));
    if ((flags & 4) != 0) {
        if (!ski_vm_host().fn_ski_vm_call_value_args_raw) {
            for (struct value_t *arg : owned)
                freeval(arg);
            yyerror("raw async call is not available");
            return nullptr;
        }
        return ski_vm_host().fn_ski_vm_call_value_args_raw(
            (struct value_t *)callee, std::move(owned));
    }
    return ski::vm::fiber_launch_host(
        (struct value_t *)callee, std::move(owned), (flags & 2) != 0, {});
}

void pop_all_scopes(void *pointer);
void defer_run_all(void *pointer);

/* The native frame cannot be unwound by a C++ exception (the generated code
 * has no landing pads), so tear it down here and publish the control state
 * that the VM or generator fiber already understands. */
void rethrow_unwind(void *pointer, void *error, long long kind) {
    native_frame *frame = (native_frame *)pointer;
    static SKI_THREAD_LOCAL native_frame *unwinding = nullptr;
    /* A failing defer can re-enter this cleanup for the same frame; the
     * outermost call owns the frame teardown. */
    if (frame && unwinding != frame) {
        unwinding = frame;
        pop_all_scopes(frame);
        defer_run_all(frame);
        frame_free(frame);
        unwinding = nullptr;
    }
    if (kind == 1) {
        set_eval_control(EVAL_CONTROL_RECOVER, (struct value_t *)error);
        return;
    }
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        /* Keep the first failure while the error is already unwinding. */
        freeval((struct value_t *)error);
        return;
    }
    eval_raise((struct value_t *)error);
}


void *fiber_yield(void *value) {
    struct value_t *result = fiber_yield_value((struct value_t *)value);
    return result ? result : newnull();
}

void *index_write(long long mode, long long desc_index, void *slot_address,
                  void **indices, long long count, long long op,
                  long long delta, long long prefix, void *value) {
    if (!g_current_ir || !slot_address || desc_index < 0 ||
        (std::size_t)desc_index >= g_current_ir->index_ops.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::IndexDesc &desc =
        g_current_ir->index_ops[(std::size_t)desc_index];
    if (count <= 0 || (std::size_t)count != desc.fields.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    std::vector<struct value_t *> owned;
    owned.reserve((std::size_t)count);
    for (long long i = 0; i < count; ++i)
        owned.push_back(dupval((struct value_t *)indices[i]));
    struct value_t **storage = (struct value_t **)slot_address;
    struct symbol sym{};
    sym.name = const_cast<char *>(desc.base_name.c_str());
    sym.name_len = desc.base_name.size();
    sym.val = *storage;
    sym.global_slot = UINT32_MAX;
    sym.is_const = index_base_is_const(desc);
    type_constraint_set_any(&sym.type);
    struct value_t *result = nullptr;
    if (mode == 0) {
        if (count == 1) {
            result = assign_single_index_symbol(
                &sym, desc.base_name.c_str(), owned[0], desc.fields[0],
                !desc.slices.empty() && desc.slices[0],
                (struct value_t *)value, true, false);
        } else {
            result = assign_index_symbol(&sym, desc.base_name.c_str(), owned,
                                         desc.fields, desc.slices,
                                         (struct value_t *)value);
        }
    } else if (mode == 1) {
        if (count == 1) {
            result = compound_single_index_symbol(
                &sym, desc.base_name.c_str(), (int)op, owned[0],
                desc.fields[0], (struct value_t *)value, nullptr);
        } else {
            result = ski_vm_compound_index_symbol(
                &sym, desc.base_name.c_str(), (int)op, owned, desc.fields,
                (struct value_t *)value);
        }
    } else {
        if (count == 1) {
            result = increment_single_index_symbol(
                &sym, desc.base_name.c_str(), (int)delta, prefix != 0,
                owned[0], desc.fields[0]);
        } else {
            result = ski_vm_increment_index_symbol(
                &sym, desc.base_name.c_str(), (int)delta, prefix != 0,
                owned, desc.fields);
        }
    }
    *storage = sym.val;
    return result;
}

void *export_name(void *name_value) {
    const char *name = name_text(name_value);
    if (!name || !*name)
        return nullptr;
    std::shared_ptr<scope_t> scope = current_scope();
    struct symbol *sym = scope ? scope->syms.find(name) : nullptr;
    const bool type_registered = structtype_register_reexport(
        diag_current_package_name().c_str(),
        diag_current_source_name().c_str(), name);
    if ((!sym || !sym->val) && !type_registered) {
        yyerror("export %s: unknown name", name);
        return nullptr;
    }
    if (sym)
        sym->exported = true;
    return newnull();
}

void *bind_type_args(void *value, long long desc_index) {
    if (!value || !g_current_ir || desc_index < 0 ||
        (std::size_t)desc_index >= g_current_ir->call_descs.size())
        return value;
    const std::vector<std::shared_ptr<const struct type_constraint>>
        &args = g_current_ir->call_descs[(std::size_t)desc_index]
                     .type_args;
    if (!args.empty()) {
        if (((struct value_t *)value)->type == T_func)
            ((struct func_value_t *)value)->type_args = args;
        else if (((struct value_t *)value)->type == T_method)
            ((struct method_value_t *)value)->type_args = args;
    }
    return value;
}

void *list_append_self(void *callee, void *list, void **args,
                       long long argc) {
    struct value_t *callable = (struct value_t *)callee;
    struct value_t *container = (struct value_t *)list;
    if (callable && callable->type == T_builtin &&
        ((struct builtin_value_t *)callable)->functype == B_list_append &&
        container && container->type == T_list &&
        list_grow_append(container, (struct value_t **)args, argc)) {
        freeval(callable);
        struct value_t *result = dupval(container);
        freeval(container);
        return result;
    }
    std::vector<struct value_t *> call_args;
    call_args.reserve((std::size_t)argc + 1);
    call_args.push_back(container);
    for (long long i = 0; i < argc; ++i)
        call_args.push_back(((struct value_t **)args)[i]);
    struct value_t *result =
        call_value_args(callable, std::move(call_args));
    freeval(callable);
    return result;
}

long long fiber_yield_control() {
    return active_eval_context().control == EVAL_CONTROL_NONE ? 0 : 1;
}

void *make_control(long long kind, void *label) {
    const char *text = name_text(label);
    return kind == 0 ? newbreak(text) : newcontinue(text);
}

void *make_closure(void *pointer, long long index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->consts.size())
        return nullptr;
    const ski::bc::Constant &constant =
        g_current_ir->consts[(std::size_t)index];
    if (constant.kind != ski::bc::ConstantKind::Function ||
        !constant.function)
        return nullptr;
    const std::shared_ptr<function_code> code = constant.function;
    std::shared_ptr<scope_t> closure = current_scope();
    if (closure && closure->is_global)
        closure.reset();
    ski::intrusive_ptr<function_def> def = ski::make_intrusive<function_def>();
    def->code = code;
    def->closure = closure;
    type_env_capture(def.get());
    def->upvalues.reserve(code->upvalues.size());
    for (std::size_t i = 0; i < code->upvalues.size(); ++i) {
        const std::uint32_t slot =
            i < code->upvalue_slots.size() ? code->upvalue_slots[i]
                                           : UINT32_MAX;
        const std::string &name = code->upvalues[i];
        struct value_t **storage = nullptr;
        const struct type_constraint *type = nullptr;
        bool is_const = false;
        if (slot != UINT32_MAX && slot < frame->slots.size()) {
            storage = &frame->slots[slot];
            if (slot < g_current_ir->slots.size()) {
                type = &g_current_ir->slots[slot].type;
                is_const = g_current_ir->slots[slot].is_const;
            }
        }
        if (!storage) {
            for (std::size_t j = 0;
                 j < g_current_ir->param_names.size() &&
                 j < frame->params.size();
                 ++j) {
                if (g_current_ir->param_names[j] == name) {
                    storage = &frame->params[j];
                    if (j < g_current_ir->param_types.size())
                        type = &g_current_ir->param_types[j];
                    break;
                }
            }
        }
        if (!storage) {
            for (std::size_t j = 0; j < g_current_ir->slots.size() &&
                                    j < frame->slots.size();
                 ++j) {
                if (g_current_ir->slots[j].name == name) {
                    storage = &frame->slots[j];
                    type = &g_current_ir->slots[j].type;
                    break;
                }
            }
        }
        if (!storage && g_current_def) {
            for (std::size_t j = 0;
                 j < g_current_ir->upvalues.size() &&
                 j < g_current_def->upvalues.size();
                 ++j) {
                if (g_current_ir->upvalues[j] == name &&
                    g_current_def->upvalues[j]) {
                    def->upvalues.push_back(g_current_def->upvalues[j]);
                    storage = nullptr;
                    break;
                }
            }
            if (def->upvalues.size() > i)
                continue;
        }
        if (!storage) {
            struct symbol *sym = lookupsym(name.c_str());
            scope_context &scopes = active_scope_context();
            const bool is_global =
                !sym || (scopes.global_scope &&
                         scopes.global_scope->syms.find(name.c_str()) == sym);
            if (sym && !is_global) {
                storage = &sym->val;
                type = &sym->type;
                is_const = sym->is_const;
            }
        }
        if (!storage) {
            /* Declared locals are added to every nested function's capture
             * list even when unused.  Keep a detached cell so unused
             * captures do not reject an otherwise valid closure. */
            ski::intrusive_ptr<struct upvalue_cell> cell =
                ski::make_intrusive<struct upvalue_cell>();
            cell->name = name;
            cell->owner = &active_scope_context();
            def->upvalues.push_back(std::move(cell));
            continue;
        }
        def->upvalues.push_back(frame->upvalues.open(
            storage, type, name, is_const));
    }
    struct func_value_t *function = (struct func_value_t *)newfuncval(
        code, nullptr, def->upvalues, {});
    function->def = def;
    return function;
}

void *declare_struct(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->struct_decls.size())
        return nullptr;
    const ski::bc::StructDeclMeta &meta =
        g_current_ir->struct_decls[(std::size_t)index];
    std::vector<struct field_meta> fields;
    fields.reserve(meta.fields.size());
    for (const ski::bc::DeclFieldMeta &field : meta.fields) {
        struct field_meta item;
        item.name = field.name;
        item.type = field.type;
        item.default_code = field.default_code;
        item.implicit_default = field.implicit_default;
        item.type_omitted = field.type_omitted;
        fields.push_back(std::move(item));
    }
    std::string error;
    if (!declare_struct_meta(
            meta.source.c_str(), diag_current_package_name().c_str(),
            meta.module.c_str(), meta.name.c_str(), meta.exported,
            meta.generic_params, meta.generic_defaults,
            meta.generic_constraints, fields, current_scope(), error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return newnull();
}

ski::intrusive_ptr<struct upvalue_cell> capture_upvalue(
    const std::string &name) {
    native_frame *frame =
        g_frame_stack.empty() ? nullptr : g_frame_stack.back();
    if (!frame)
        return nullptr;
    for (std::size_t i = 0; i < g_current_ir->param_names.size(); ++i) {
        if (g_current_ir->param_names[i] == name)
            return frame->upvalues.open(&frame->params[i], nullptr, name,
                                       false);
    }
    for (std::size_t i = 0; i < g_current_ir->slots.size(); ++i) {
        if (g_current_ir->slots[i].name == name) {
            return frame->upvalues.open(
                &frame->slots[i], &g_current_ir->slots[i].type, name,
                g_current_ir->slots[i].is_const);
        }
    }
    if (g_current_def) {
        for (const ski::intrusive_ptr<struct upvalue_cell> &cell :
             g_current_def->upvalues) {
            if (cell && cell->name == name)
                return cell;
        }
    }
    return nullptr;
}

void *declare_enum(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->enum_decls.size())
        return nullptr;
    const ski::bc::EnumDeclMeta &meta =
        g_current_ir->enum_decls[(std::size_t)index];
    std::vector<struct variant_meta> variants;
    variants.reserve(meta.variants.size());
    for (const ski::bc::EnumVariantMeta &variant : meta.variants) {
        struct variant_meta declared;
        declared.name = variant.name;
        for (const ski::bc::DeclFieldMeta &field : variant.fields) {
            struct field_meta item;
            item.name = field.name;
            item.type = field.type;
            item.default_code = field.default_code;
            item.implicit_default = field.implicit_default;
            item.type_omitted = field.type_omitted;
            declared.fields.push_back(std::move(item));
        }
        variants.push_back(std::move(declared));
    }
    std::shared_ptr<scope_t> closure = current_scope();
    if (closure && closure->is_global)
        closure.reset();
    std::string error;
    if (!declare_enum_meta(
            meta.source.c_str(), diag_current_package_name().c_str(),
            meta.module.c_str(), meta.name.c_str(), meta.exported,
            meta.generic_params, meta.generic_defaults,
            meta.generic_constraints, variants, closure, error)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return newnull();
}

void *declare_protocol(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->protocol_decls.size())
        return nullptr;
    const ski::bc::ProtocolDeclMeta &meta =
        g_current_ir->protocol_decls[(std::size_t)index];
    std::vector<struct protocol_method_meta> methods;
    methods.reserve(meta.methods.size());
    for (const ski::bc::ProtocolMethodMeta &method : meta.methods) {
        struct protocol_method_meta item;
        item.name = method.name;
        item.return_type = method.return_type;
        item.code = method.code;
        for (const ski::bc::ProtocolParamMeta &param : method.params) {
            struct protocol_param_meta parameter;
            parameter.name = param.name;
            parameter.type = param.type;
            parameter.variadic = param.variadic;
            parameter.has_default = param.has_default;
            parameter.inout_receiver = param.inout_receiver;
            item.params.push_back(std::move(parameter));
        }
        methods.push_back(std::move(item));
    }
    std::shared_ptr<scope_t> closure = current_scope();
    if (closure && closure->is_global)
        closure.reset();
    std::string error;
    if (!declare_protocol_meta(
            meta.source.c_str(), diag_current_package_name().c_str(),
            meta.module.c_str(), meta.name.c_str(), meta.exported, methods,
            meta.generic_params, meta.generic_constraints, closure, error,
            &capture_upvalue)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return newnull();
}

void *declare_impl(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->impl_decls.size())
        return nullptr;
    const ski::bc::ImplDeclMeta &meta =
        g_current_ir->impl_decls[(std::size_t)index];
    std::vector<std::pair<std::string, std::shared_ptr<function_code>>>
        methods;
    methods.reserve(meta.methods.size());
    for (const ski::bc::DeclMethodMeta &method : meta.methods)
        methods.emplace_back(method.name, method.code);
    std::shared_ptr<scope_t> closure = current_scope();
    if (closure && closure->is_global)
        closure.reset();
    std::string error;
    if (!declare_impl_meta(
            meta.source.c_str(), diag_current_package_name().c_str(),
            meta.type_name.c_str(), methods, closure, error,
            &capture_upvalue)) {
        yyerror("%s", error.c_str());
        return nullptr;
    }
    return newnull();
}

struct construct_fast_cache_entry {
    const ski::bc::BytecodeIr *ir = nullptr;
    const ski::bc::ConstructDesc *desc = nullptr;
    const char *source_data = nullptr;
    const char *name_data = nullptr;
    std::uint64_t registry_generation = 0;
    struct_def *def = nullptr;
    std::vector<std::uint8_t> field_kinds;
};

SKI_THREAD_LOCAL construct_fast_cache_entry construct_fast_cache[128];

static std::uint8_t construct_field_kind(
    const struct type_constraint &type) {
    if (type.nullable)
        return 0;
    switch (type.kind) {
        case TYPE_INT: return 1;
        case TYPE_FLOAT: return 2;
        case TYPE_BOOL: return 3;
        case TYPE_CHAR: return 4;
        case TYPE_BYTE: return 5;
        case TYPE_STRING: return 6;
        default: return 0;
    }
}

static SKI_VALUE_ALWAYS_INLINE std::uint8_t construct_value_kind(
    const struct value_t *value) {
    if (!value)
        return 0;
    switch (value->type) {
        case T_int: return 1;
        case T_float: return 2;
        case T_bool: return 3;
        case T_char: return 4;
        case T_byte: return 5;
        case T_string: return 6;
        default: return 0;
    }
}

static struct_def *resolve_construct_struct(const char *source,
                                            const char *name) {
    if (!name)
        return nullptr;
    const std::string &current_source = diag_current_source_name();
    const std::string &package = diag_current_package_name();
    const char *importers[] = {source ? source : "", current_source.c_str(),
                               package.c_str()};
    structtype_lookup_result result;
    std::string error;
    for (const char *importer : importers) {
        if (!importer || !*importer)
            continue;
        if (structtype_lookup_type(importer, package.c_str(), name, result,
                                   error) == STRUCTTYPE_LOOKUP_FOUND &&
            result.kind == STRUCTTYPE_LOOKUP_STRUCT)
            return result.structure;
    }
    return nullptr;
}

static bool construct_fast_eligible(const ski::bc::ConstructDesc &desc,
                                    const struct_def *def,
                                    long long count,
                                    std::vector<std::uint8_t> &kinds) {
    if (!def || desc.is_ref || !desc.type_args.empty() ||
        count != static_cast<long long>(desc.fields.size()) ||
        desc.fields.size() != def->fields.size() ||
        !def->generic_params.empty())
        return false;
    kinds.clear();
    kinds.reserve(desc.fields.size());
    for (std::size_t i = 0; i < desc.fields.size(); ++i) {
        const std::uint8_t kind = construct_field_kind(def->fields[i].type);
        if ((i < desc.spread.size() && desc.spread[i]) ||
            desc.fields[i] != def->fields[i].name || kind == 0)
            return false;
        kinds.push_back(kind);
    }
    return true;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void refresh_construct_fast_cache(
    const ski::bc::BytecodeIr *ir, const ski::bc::ConstructDesc &desc,
    long long count, construct_fast_cache_entry &cached) {
    cached.ir = ir;
    cached.desc = &desc;
    cached.source_data = desc.source.c_str();
    cached.name_data = desc.name.c_str();
    cached.registry_generation = structtype_registry_generation();
    cached.def = nullptr;
    cached.field_kinds.clear();
    struct_def *def =
        resolve_construct_struct(desc.source.c_str(), desc.name.c_str());
    if (construct_fast_eligible(desc, def, count, cached.field_kinds))
        cached.def = def;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void *new_construct_slow(const ski::bc::ConstructDesc &desc,
                                void **items, long long count,
                                long long is_enum) {
    const std::vector<std::shared_ptr<const struct type_constraint>>
        type_args = runtime_resolve_type_args(desc.type_args);
    struct value_t *result = nullptr;
    if (is_enum) {
        result = ski_vm_host().fn_build_enum_value_fields(
            desc.source.c_str(), desc.name.c_str(), desc.variant.c_str(),
            desc.fields, (struct value_t **)items, desc.spread, type_args);
    } else {
        result = ski_vm_host().fn_build_struct_value_fields(
            desc.source.c_str(), desc.name.c_str(), desc.fields,
            (struct value_t **)items, desc.spread, desc.is_ref, type_args);
    }
    if (result)
        attach_type_instance(result, type_args);
    (void)count;
    return result;
}

static void *new_construct_impl(long long index, void **items,
                                long long count, long long is_enum,
                                long long line, long long column,
                                bool checked) {
    const ski::bc::BytecodeIr *ir = g_current_ir;
    if (!ir || index < 0 ||
        (std::size_t)index >= ir->constructs.size())
        return nullptr;
    const ski::bc::ConstructDesc &desc =
        ir->constructs[(std::size_t)index];
    if (!is_enum && items) {
        const std::size_t slot =
            (((reinterpret_cast<std::uintptr_t>(ir) >> 4) *
                  0x9E3779B97F4A7C15ull) ^
             ((reinterpret_cast<std::uintptr_t>(&desc) >> 4) *
                  0xBF58476D1CE4E5B9ull) ^
             static_cast<std::size_t>(index)) &
            127u;
        construct_fast_cache_entry &cached = construct_fast_cache[slot];
        const std::uint64_t generation = structtype_registry_generation();
        const bool hit =
            cached.ir == ir && cached.desc == &desc &&
            cached.registry_generation == generation;
        if (!hit)
            refresh_construct_fast_cache(ir, desc, count, cached);
        if (cached.def &&
            static_cast<std::size_t>(count) == cached.field_kinds.size()) {
            const std::size_t field_count =
                static_cast<std::size_t>(count);
            const std::uint8_t *kinds = cached.field_kinds.data();
            bool matches = true;
            for (std::size_t i = 0; i < field_count; ++i) {
                if (construct_value_kind((struct value_t *)items[i]) !=
                    kinds[i]) {
                    matches = false;
                    break;
                }
            }
            if (matches) {
                std::shared_ptr<struct_payload> payload =
                    make_struct_payload();
                payload->fields.assign_taken(
                    reinterpret_cast<struct value_t **>(items),
                    field_count);
                for (std::size_t i = 0; i < field_count; ++i)
                    items[i] = nullptr;
                return newstructval(cached.def, std::move(payload));
            }
        }
    }
    if (checked && line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    return new_construct_slow(desc, items, count, is_enum);
}

void *new_construct(long long index, void **items, long long count,
                    long long is_enum) {
    return new_construct_impl(index, items, count, is_enum, 0, 0, false);
}

void *new_construct_checked(long long index, void **items, long long count,
                            long long is_enum, long long line,
                            long long column) {
    return new_construct_impl(index, items, count, is_enum, line, column,
                              true);
}

void handler_push_flags(void *pointer, long long kind, long long flags) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    ensure_frame_roots(frame);
    native_frame::native_handler handler;
    handler.kind = kind;
    handler.scope_depth = frame->scope_depth;
    handler.inout_mark = active_scope_context().inout_results.size();
    handler.capture = kind == 0 && (flags & 1) != 0;
    if (handler.capture)
        eval_capture_begin(handler.snapshot);
    frame->handlers.push_back(std::move(handler));
}

void handler_push(void *pointer, long long kind) {
    handler_push_flags(pointer, kind, 0);
}

void finish_handler_capture(native_frame::native_handler &handler) {
    if (!handler.capture)
        return;
    handler.capture = false;
    eval_capture_result result = eval_capture_end(handler.snapshot);
    freeval(result.error);
}

void handler_pop(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (frame && !frame->handlers.empty()) {
        finish_handler_capture(frame->handlers.back());
        frame->handlers.pop_back();
    }
}

void handler_clear(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    for (native_frame::native_handler &handler : frame->handlers)
        finish_handler_capture(handler);
    frame->handlers.clear();
}

void handler_fail(void *pointer, long long kind) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    while (!frame->handlers.empty() &&
           frame->handlers.back().kind != kind) {
        finish_handler_capture(frame->handlers.back());
        frame->handlers.pop_back();
    }
    if (frame->handlers.empty())
        return;
    finish_handler_capture(frame->handlers.back());
    const native_frame::native_handler handler =
        std::move(frame->handlers.back());
    frame->handlers.pop_back();
    scope_context &scopes = active_scope_context();
    if (scopes.inout_results.size() > handler.inout_mark)
        scopes.inout_results.resize(handler.inout_mark);
    while (frame->scope_depth > handler.scope_depth)
        pop_scope(frame);
}

void *take_failure_value() {
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        struct value_t *error = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        return error ? error : newerrorval("fail", "");
    }
    if (context.control == EVAL_CONTROL_RECOVER) {
        struct value_t *value = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        return value ? value : newnull();
    }
    if (context.has_captured_error) {
        const std::string message =
            context.captured_error.empty() ? std::string("runtime error")
                                           : context.captured_error;
        return eval_build_error(message, context.captured_source,
                                context.captured_line,
                                context.captured_column,
                                context.captured_trace);
    }
    return newerrorval("runtime", "runtime error");
}

struct upvalue_cell *current_upvalue(long long index);
struct symbol *current_global_symbol(long long slot, const char *name);

SKI_THREAD_LOCAL std::vector<struct value_t **> g_inout_targets;

struct inout_place_entry {
    struct value_t **base = nullptr;
    long long desc_index = 0;
};
SKI_THREAD_LOCAL std::vector<inout_place_entry> g_inout_places;

void set_inout_target(void *address) {
    g_inout_targets.push_back((struct value_t **)address);
}

void clear_inout_target() {
    if (!g_inout_targets.empty())
        g_inout_targets.pop_back();
}

void set_inout_place(void *address, long long desc_index) {
    g_inout_places.push_back(
        {(struct value_t **)address, desc_index});
}

void clear_inout_place() {
    if (!g_inout_places.empty())
        g_inout_places.pop_back();
}

void inout_publish(void *value) {
    if (!value)
        return;
    /*
     * A callee that was entered with a caller-owned token publishes into it:
     * the token is the cross-frame carrier, so decorator wrapper chains and
     * the following StoreBack see the same value the VM would produce.
     */
    if (g_current_def && g_current_def->out_token) {
        inout_token_store_owned(g_current_def->out_token,
                                (struct value_t *)value);
        return;
    }
    if (!g_inout_places.empty()) {
        const inout_place_entry place = g_inout_places.back();
        if (!place.base || !g_current_ir || place.desc_index < 0 ||
            (std::size_t)place.desc_index >=
                g_current_ir->index_ops.size()) {
            freeval((struct value_t *)value);
            return;
        }
        const ski::bc::IndexDesc &desc =
            g_current_ir->index_ops[(std::size_t)place.desc_index];
        if (desc.const_key == UINT32_MAX || desc.fields.size() != 1 ||
            desc.const_key >= g_current_ir->consts.size() ||
            g_current_ir->consts[desc.const_key].kind !=
                ski::bc::ConstantKind::Value ||
            !g_current_ir->consts[desc.const_key].value) {
            freeval((struct value_t *)value);
            return;
        }
        struct symbol sym{};
        sym.name = const_cast<char *>(desc.base_name.c_str());
        sym.name_len = desc.base_name.size();
        sym.val = *place.base;
        sym.global_slot = UINT32_MAX;
        type_constraint_set_any(&sym.type);
        const struct value_t *key =
            g_current_ir->consts[desc.const_key].value.get();
        struct value_t *result = assign_index_const_symbol(
            &sym, desc.base_name.c_str(), key, desc.fields[0],
            !desc.slices.empty() && desc.slices[0],
            (struct value_t *)value, true, nullptr, false);
        *place.base = sym.val;
        freeval(result);
        return;
    }
    if (g_inout_targets.empty() || !g_inout_targets.back()) {
        freeval((struct value_t *)value);
        return;
    }
    struct value_t **slot = g_inout_targets.back();
    freeval(*slot);
    *slot = (struct value_t *)value;
}

void *global_address(long long slot, void *name_value) {
    struct symbol *sym =
        current_global_symbol(slot, name_text(name_value));
    return sym ? &sym->val : nullptr;
}

void *upvalue_address(long long index) {
    struct upvalue_cell *cell = current_upvalue(index);
    if (!cell)
        return nullptr;
    return cell->slot ? (void *)cell->slot : (void *)&cell->value;
}

void *inout_take() {
    return inout_take_for_store_back();
}

void inout_store(void *pointer, long long kind, long long slot,
                 long long index, void *value) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !value)
        return;
    switch (kind) {
        case 0:
            frame->slots.reset((std::size_t)index,
                               (struct value_t *)value);
            frame_note_root_value(frame, (struct value_t *)value);
            break;
        case 1:
            frame->params.reset((std::size_t)index,
                                (struct value_t *)value);
            frame_note_root_value(frame, (struct value_t *)value);
            break;
        case 2: {
            struct upvalue_cell *cell = current_upvalue(index);
            if (cell) {
                struct value_t *stored =
                    upvalue_store(cell, (struct value_t *)value);
                freeval(stored);
            } else {
                freeval((struct value_t *)value);
            }
            break;
        }
        default: {
            if (!g_current_ir ||
                (std::size_t)index >= g_current_ir->consts.size()) {
                freeval((struct value_t *)value);
                break;
            }
            const std::string &name =
                g_current_ir->consts[(std::size_t)index].name;
            struct symbol *sym =
                current_global_symbol(slot, name.c_str());
            if (!sym) {
                freeval((struct value_t *)value);
                break;
            }
            struct value_t *stored = ski_vm_assign_symbol_direct(
                sym, (struct value_t *)value);
            freeval(stored);
            break;
        }
    }
}

void store_back_checked(void *pointer, long long kind, long long slot,
                        long long index, long long line, long long column) {
    scope_context &context = active_scope_context();
    if (!context.pending_tiny_self && context.inout_results.empty())
        return;
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    struct value_t *value = inout_take_for_store_back();
    if (!value)
        return;
    inout_store(pointer, kind, slot, index, value);
}

void bind_name(void *name_value, void *value) {
    const char *name = name_text(name_value);
    if (!name || !*name) {
        freeval((struct value_t *)value);
        return;
    }
    struct symbol *sym = newsym(name);
    sym->val = (struct value_t *)value;
    savesym(sym);
}

void runtime_fail(void *message) {
    const char *text = name_text(message);
    yyerror("%s", text && *text ? text : "native runtime error");
    std::abort();
}

void pop_all_scopes(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    while (frame && frame->scope_depth > 0)
        pop_scope(frame);
}

void defer_push(void *pointer, long long ir_index) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || ir_index < 0 ||
        (std::size_t)ir_index >= g_current_ir->defer_irs.size() ||
        frame->defer_scopes.empty())
        return;
    ensure_frame_roots(frame);
    defer_record record;
    record.ir = g_current_ir->defer_irs[(std::size_t)ir_index];
    if ((std::size_t)ir_index < g_current_ir->defer_captures.size()) {
        for (const ski::bc::DeferCapture &capture :
             g_current_ir->defer_captures[(std::size_t)ir_index]) {
            ski::intrusive_ptr<struct upvalue_cell> cell;
            if (capture.kind == ski::bc::DeferCaptureKind::Slot) {
                if (capture.index < frame->slots.size()) {
                    const struct type_constraint *type =
                        capture.index < g_current_ir->slots.size()
                            ? &g_current_ir->slots[capture.index].type
                            : nullptr;
                    cell = frame->upvalues.open(
                        &frame->slots[capture.index], type, capture.name,
                        capture.index < g_current_ir->slots.size() &&
                            g_current_ir->slots[capture.index].is_const);
                }
            } else if (capture.kind == ski::bc::DeferCaptureKind::Param) {
                if (capture.index < frame->params.size())
                    cell = frame->upvalues.open(
                        &frame->params[capture.index], nullptr,
                        capture.name, false);
            } else if (capture.kind == ski::bc::DeferCaptureKind::Upvalue) {
                if (g_current_def &&
                    capture.index < g_current_def->upvalues.size())
                    cell = g_current_def->upvalues[capture.index];
            }
            if (cell)
                record.upvalues.push_back(std::move(cell));
        }
    }
    frame->defer_scopes.back().push_back(std::move(record));
}

void defer_run_all(void *pointer) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame)
        return;
    while (!frame->defer_scopes.empty()) {
        std::vector<defer_record> records =
            std::move(frame->defer_scopes.back());
        frame->defer_scopes.pop_back();
        run_native_defer_scope(frame, records);
    }
}

static bool try_bind_simple_match_pattern(native_frame *frame,
                                          const ski::bc::BytecodeIr &ir,
                                          std::uint32_t index,
                                          struct value_t *subject,
                                          bool binding_const) {
    simple_param_pattern_plan plan;
    if (!plan_simple_param_pattern(ir, index, frame->slots.size(), plan))
        return false;
    if (plan.kind == simple_param_pattern_plan::Kind::List) {
        if (!subject || subject->type != T_list)
            return false;
        auto *list = (struct list_value_t *)subject;
        if (!list->payload || list->payload.use_count() != 1 ||
            list->payload->items.size() != plan.slot_indices.size())
            return false;
        for (size_t i = 0; i < plan.slot_indices.size(); ++i) {
            value_t *bound = list->payload->items[i];
            list->payload->items[i] = nullptr;
            if (bound) {
                if (binding_const)
                    value_mark_readonly(bound);
                else
                    value_thaw_for_store(bound);
            }
            frame->slots.reset((std::uint32_t)plan.slot_indices[i], bound);
            frame_note_root_value(frame, bound);
        }
        return true;
    }
    if (plan.kind == simple_param_pattern_plan::Kind::Dict) {
        if (!subject || subject->type != T_dict)
            return false;
        auto *dict = (struct dict_value_t *)subject;
        if (!dict->payload || dict->payload.use_count() != 1)
            return false;
        const ski::bc::PatternDesc &pattern = ir.patterns[index];
        const size_t count = pattern.fields.size();
        int found_inline[8];
        std::vector<int> found_heap;
        int *found = found_inline;
        if (count > 8) {
            found_heap.resize(count);
            found = found_heap.data();
        }
        for (size_t i = 0; i < count; ++i) {
            int pos = ski::vm::pattern_dict_string_key_index(
                dict, pattern.fields[i].key.c_str());
            if (pos < 0)
                return false;
            for (size_t j = 0; j < i; ++j) {
                if (found[j] == pos)
                    return false;
            }
            found[i] = pos;
        }
        for (size_t i = 0; i < count; ++i) {
            value_t *bound =
                dict->payload->items[(size_t)found[i]].second;
            dict->payload->items[(size_t)found[i]].second = nullptr;
            if (bound) {
                if (binding_const)
                    value_mark_readonly(bound);
                else
                    value_thaw_for_store(bound);
            }
            frame->slots.reset((std::uint32_t)plan.slot_indices[i], bound);
            frame_note_root_value(frame, bound);
        }
        return true;
    }
    return false;
}

long long match_pattern(void *pointer, long long index, void *subject,
                        long long mode, long long binding_const) {
    native_frame *frame = (native_frame *)pointer;
    if (!frame || !g_current_ir || !subject || index < 0 ||
        (std::size_t)index >= g_current_ir->patterns.size())
        return 0;
    if (mode == 1 &&
        try_bind_simple_match_pattern(frame, *g_current_ir,
                                      (std::uint32_t)index,
                                      (struct value_t *)subject,
                                      binding_const != 0))
        return 1;
    std::vector<struct pattern_binding> bindings;
#ifdef SKI_NATIVE_AOT_RUNTIME
    const bool matched = match_pattern_ir_native(
        *g_current_ir, (std::uint32_t)index, (struct value_t *)subject,
        bindings);
#else
    const bool matched = ski_vm_match_pattern_ir(
        *g_current_ir, (std::uint32_t)index, (struct value_t *)subject,
        bindings);
#endif
    if (!matched) {
        free_pattern_bindings(bindings);
        if (mode == 1)
            yyerror("destructuring pattern did not match %s",
                    typename_of((struct value_t *)subject));
        return 0;
    }
    const ski::bc::PatternDesc &pattern =
        g_current_ir->patterns[(std::size_t)index];
    for (struct pattern_binding &binding : bindings) {
        if (!binding.value)
            continue;
        if (mode == 0 || binding_const)
            value_mark_readonly(binding.value);
        else
            value_thaw_for_store(binding.value);
        std::uint32_t slot = UINT32_MAX;
        for (const ski::bc::PatternSlotDesc &item :
             pattern.binding_slots) {
            if (item.name == binding.name) {
                slot = item.slot;
                break;
            }
        }
        if (slot < frame->slots.size()) {
            frame->slots.reset(slot, binding.value);
            frame_note_root_value(frame, binding.value);
            binding.value = nullptr;
        } else {
            struct symbol *sym = newsym(binding.name);
            sym->val = binding.value;
            sym->is_const = mode == 0 || binding_const != 0;
            binding.value = nullptr;
            savesym(sym);
        }
    }
    free_pattern_bindings(bindings);
    return 1;
}

void param_pattern_fail() {
    yyerror("function parameter does not match its pattern");
    eval_raise(newerrorval("type",
                           "function parameter does not match its pattern"));
}

long long case_match(void *subject, void *values) {
    if (!subject || !values || ((struct value_t *)values)->type != T_list)
        return 0;
    struct list_value_t *list = (struct list_value_t *)values;
    for (struct value_t *item : list->payload->items) {
        if (value_equals((struct value_t *)subject, item))
            return 1;
    }
    return 0;
}

void *make_float(double value) {
    return newfloatval(value);
}

void *make_bool(long long value) {
    return newboolval(value != 0);
}

long long truthy_value(void *value) {
    return value && truthy((struct value_t *)value) ? 1 : 0;
}

void *call_value(void *callee, void **args, long long argc) {
    std::vector<struct value_t *> owned;
    owned.reserve((std::size_t)argc);
    for (long long i = 0; i < argc; ++i)
        owned.push_back(dupval((struct value_t *)args[i]));
    return call_value_args((struct value_t *)callee, std::move(owned));
}

void *get_index(void *container, void *key, long long is_field,
                long long line, long long column) {
    struct value_t *container_value = (struct value_t *)container;
    struct value_t *key_value = (struct value_t *)key;
    if (!is_field && container_value && key_value) {
        if (container_value->type == T_list &&
            key_value->type == T_int) {
            long long i = ((struct int_value_t *)key_value)->value;
            struct list_value_t *lv =
                (struct list_value_t *)container_value;
            if (lv->payload) {
                if (i < 0)
                    i += (long long)lv->payload->items.size();
                if (i >= 0 &&
                    (unsigned long long)i < lv->payload->items.size()) {
                    struct value_t *result = dup_value_fast(
                        lv->payload->items[(std::size_t)i]);
                    value_propagate_readonly_fast(container_value,
                                                  result);
                    return result;
                }
            }
        } else if (container_value->type == T_dict &&
                   key_value->type == T_string) {
            struct dict_value_t *dv =
                (struct dict_value_t *)container_value;
            int found = dict_find_index_string_fast(dv, key_value);
            if (found >= 0 && dv->payload) {
                struct value_t *result = dup_value_fast(
                    dv->payload->items[(std::size_t)found].second);
                value_propagate_readonly_fast(container_value, result);
                return result;
            }
        } else if (container_value->type == T_dict &&
                   key_value->type == T_int) {
            struct dict_value_t *dv =
                (struct dict_value_t *)container_value;
            int found = dict_find_index(dv, key_value);
            if (found >= 0 && dv->payload) {
                struct value_t *result = dup_value_fast(
                    dv->payload->items[(std::size_t)found].second);
                value_propagate_readonly_fast(container_value, result);
                return result;
            }
        }
    }
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    return ski_vm_read_member_value(container_value, key_value,
                                    is_field != 0);
}

void *new_list(void **items, long long count, long long tuple) {
    struct list_value_t *list =
        tuple ? (struct list_value_t *)newtupleval()
              : (struct list_value_t *)newlistval();
    for (long long i = 0; i < count; ++i) {
        struct value_t *item = (struct value_t *)items[i];
        value_thaw_for_store(item);
        list->payload->items.push_back(item);
    }
    return list;
}

struct literal_string_cache_entry {
    const char *data = nullptr;
    std::size_t length = 0;
    struct value_t *value = nullptr;
};

constexpr std::size_t kLiteralStringCacheSize = 512;

struct literal_string_cache {
    literal_string_cache_entry entries[kLiteralStringCacheSize];
    ~literal_string_cache() {
        for (literal_string_cache_entry &entry : entries) {
            if (entry.value)
                freeval(entry.value);
        }
    }
};

SKI_THREAD_LOCAL literal_string_cache g_literal_string_cache;

std::size_t literal_string_cache_slot(const char *data, std::size_t length) {
    std::uintptr_t bits = reinterpret_cast<std::uintptr_t>(data);
    bits ^= bits >> 7;
    bits ^= bits >> 17;
    bits ^= length * 0x9e3779b97f4a7c15ULL;
    return (std::size_t)bits & (kLiteralStringCacheSize - 1);
}

void *make_string(const char *data, long long length) {
    const std::size_t len = (std::size_t)(length > 0 ? length : 0);
    if (!data)
        return newstrval(data, len);
    literal_string_cache_entry &entry =
        g_literal_string_cache.entries[literal_string_cache_slot(data, len)];
    if (entry.value && entry.data == data && entry.length == len)
        return dupval(entry.value);
    struct value_t *value = newstrval(data, len);
    if (entry.value)
        freeval(entry.value);
    entry.data = data;
    entry.length = len;
    entry.value = value;
    return dupval(value);
}

void clear_literal_string_cache_impl() {
    for (literal_string_cache_entry &entry :
         g_literal_string_cache.entries) {
        if (!entry.value)
            continue;
        freeval(entry.value);
        entry = literal_string_cache_entry{};
    }
}

void *make_bytes(const char *data, long long length) {
    return newbytesval(std::string(data ? data : "", (std::size_t)length));
}

struct upvalue_cell *current_upvalue(long long index) {
    function_def *def = g_current_def;
    if (!def || index < 0 || (std::size_t)index >= def->upvalues.size())
        return nullptr;
    return def->upvalues[(std::size_t)index].get();
}

void *load_upvalue(long long index) {
    struct upvalue_cell *cell = current_upvalue(index);
    if (!cell)
        return nullptr;
    struct value_t *value = upvalue_cell_value(cell);
    return value ? dupval(value) : nullptr;
}

void *store_upvalue(long long index, void *value) {
    return upvalue_store(current_upvalue(index),
                         (struct value_t *)value);
}

void *compound_upvalue(long long index, long long op, void *value) {
    return upvalue_compound(current_upvalue(index), (int)op,
                            (struct value_t *)value);
}

void *incdec_upvalue(long long index, long long delta, long long prefix) {
    return upvalue_incdec(current_upvalue(index), (int)delta,
                          prefix != 0);
}

const char *name_text(void *value) {
    if (!value || ((struct value_t *)value)->type != T_string)
        return "";
    return ((struct string_value_t *)value)->value;
}

struct symbol *current_global_symbol(long long slot, const char *name) {
    scope_context &scope = active_scope_context();
    if (slot >= 0 && (std::size_t)slot < scope.global_slots.size()) {
        struct symbol *sym = scope.global_slots[(std::size_t)slot];
        if (sym && sym->name && name && std::strcmp(sym->name, name) == 0)
            return sym;
    }
    scope_t *current = g_current_def ? g_current_def->closure.get() : nullptr;
    if (!current)
        current = scope.global_scope.get();
    for (; current; current = current->parent.get()) {
        if (struct symbol *sym = current->syms.find(name))
            return sym;
    }
    return lookupsym(name);
}

void *load_global_name(long long slot, const char *name) {
    if (name && *name && g_current_def && g_current_def->code) {
        const function_code *code = g_current_def->code.get();
        for (std::size_t i = 0;
             i < code->upvalues.size() &&
             i < g_current_def->upvalues.size();
             ++i) {
            if (code->upvalues[i] != name ||
                !g_current_def->upvalues[i])
                continue;
            const ski::intrusive_ptr<upvalue_cell> &cell =
                g_current_def->upvalues[i];
            value_t *value = cell->slot ? *cell->slot : cell->value;
            if (value)
                return dupval(value);
        }
    }
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || !sym->val)
        return nullptr;
    return dupval(sym->val);
}

void *load_global(long long slot, void *name_value) {
    return load_global_name(slot, name_text(name_value));
}

void *load_global_named(long long slot, const char *data, long long length) {
    (void)length;
    return load_global_name(slot, data ? data : "");
}

struct borrow_global_cache_entry {
    const void *name = nullptr;
    long long slot = 0;
    const void *closure = nullptr;
    const void *owner = nullptr;
    std::uint64_t generation = 0;
    struct symbol *sym = nullptr;
};

SKI_THREAD_LOCAL borrow_global_cache_entry borrow_global_cache[32];

static struct value_t *borrow_global_name(long long slot,
                                           const char *name) {
    const function_code *code =
        g_current_def && g_current_def->code
            ? g_current_def->code.get()
            : nullptr;
    if (name && *name && code && !code->upvalues.empty()) {
        for (std::size_t i = 0;
             i < code->upvalues.size() &&
             i < g_current_def->upvalues.size();
             ++i) {
            if (code->upvalues[i] != name ||
                !g_current_def->upvalues[i])
                continue;
            const ski::intrusive_ptr<upvalue_cell> &cell =
                g_current_def->upvalues[i];
            struct value_t *value =
                cell->slot ? *cell->slot : cell->value;
            if (value)
                return value;
        }
    }
    if (name && *name && (!code || code->upvalues.empty())) {
        scope_context &scope = active_scope_context();
        struct scope_t *closure =
            g_current_def ? g_current_def->closure.get() : nullptr;
        const void *owner = scope.global_scope_raw;
        const std::size_t index =
            (((reinterpret_cast<std::uintptr_t>(name) >> 4) ^
              static_cast<std::size_t>(slot)) *
             0x9E3779B97F4A7C15ull) &
            31u;
        borrow_global_cache_entry &cached = borrow_global_cache[index];
        if (cached.name == name && cached.slot == slot &&
            cached.closure == closure && cached.owner == owner &&
            cached.generation == scope.global_generation &&
            cached.sym) {
            struct symbol *sym = cached.sym;
            return (!sym->is_uninitialized && sym->val) ? sym->val
                                                         : nullptr;
        }
        struct symbol *sym = current_global_symbol(slot, name);
        if (!sym || sym->is_uninitialized || !sym->val)
            return nullptr;
        cached.name = name;
        cached.slot = slot;
        cached.closure = closure;
        cached.owner = owner;
        cached.generation = scope.global_generation;
        cached.sym = sym;
        return sym->val;
    }
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || !sym->val)
        return nullptr;
    return sym->val;
}

struct boxed_direct_elig_cache_entry {
    const function_code *callee = nullptr;
    const function_code *root = nullptr;
    std::uint64_t callee_lifetime = 0;
    std::uint64_t root_lifetime = 0;
    long long argc = 0;
    bool eligible = false;
};

SKI_THREAD_LOCAL boxed_direct_elig_cache_entry boxed_direct_elig_cache[16];

static bool boxed_direct_eligible(function_code *code, function_code *root,
                                  long long argc) {
    if (!code || !root)
        return false;
    const std::size_t slot =
        (((reinterpret_cast<std::uintptr_t>(code) >> 4) ^
          (reinterpret_cast<std::uintptr_t>(root) >> 4) ^
          static_cast<std::size_t>(argc)) *
         0x9E3779B97F4A7C15ull) &
        15u;
    boxed_direct_elig_cache_entry &cached = boxed_direct_elig_cache[slot];
    if (cached.callee == code && cached.root == root &&
        cached.callee_lifetime == code->lifetime_id &&
        cached.root_lifetime == root->lifetime_id &&
        cached.argc == argc)
        return cached.eligible;
    bool eligible = !code->variadic && !code->is_generator &&
                    !code->is_method && code->generic_params.empty() &&
                    code->nparams == code->required_params &&
                    (long long)code->nparams == argc &&
                    code->package == root->package &&
                    interned_source_for_code(code) ==
                        interned_source_for_code(root);
    cached.callee = code;
    cached.root = root;
    cached.callee_lifetime = code->lifetime_id;
    cached.root_lifetime = root->lifetime_id;
    cached.argc = argc;
    cached.eligible = eligible;
    return eligible;
}

enum class tiny_direct_kind : std::uint8_t {
    None = 0,
    ReturnParam = 1,
    ReturnConst = 2,
    ParamBinary = 3,
    ParamUpvalueBinary = 4,
    ParamConstBinary = 5,
    ParamConstCmp = 6,
};

struct tiny_direct_info {
    static constexpr std::size_t kMaxParams = 8;
    const function_code *code = nullptr;
    std::uint64_t lifetime_id = 0;
    tiny_direct_kind kind = tiny_direct_kind::None;
    std::uint8_t return_mode = 0;
    std::uint8_t return_val_type = 0;
    std::uint8_t lhs_param = 0;
    std::uint8_t rhs_param = 0;
    std::uint8_t upvalue = 0;
    std::uint8_t param_count = 0;
    char op = 0;
    long long const_int = 0;
    bool param_left = true;
    const struct value_t *constant = nullptr;
    std::uint8_t param_tags[kMaxParams] = {};
};

static bool tiny_param_type_tag(const struct type_constraint *type,
                                std::uint8_t &tag) {
    tag = 0;
    if (!type || type->kind == TYPE_ANY)
        return true;
    if (type->nullable)
        return false;
    switch (type->kind) {
        case TYPE_INT: tag = T_int; return true;
        case TYPE_FLOAT: tag = T_float; return true;
        case TYPE_BOOL: tag = T_bool; return true;
        case TYPE_STRING: tag = T_string; return true;
        case TYPE_CHAR: tag = T_char; return true;
        case TYPE_BYTE: tag = T_byte; return true;
        case TYPE_BYTES: tag = T_bytes; return true;
        case TYPE_TENSOR: tag = T_tensor; return true;
        case TYPE_LIST: tag = T_list; return true;
        case TYPE_DICT: tag = T_dict; return true;
        case TYPE_SET: tag = T_set; return true;
        case TYPE_DEQUE: tag = T_deque; return true;
        case TYPE_HEAP: tag = T_heap; return true;
        case TYPE_FUNCTION: tag = T_func; return true;
        case TYPE_BUILTIN: tag = T_builtin; return true;
        case TYPE_RESULT: tag = T_result; return true;
        case TYPE_ERROR: tag = T_error; return true;
        case TYPE_NULL: tag = T_null; return true;
        case TYPE_USERDATA: tag = T_userdata; return true;
        default: return false;
    }
}

SKI_THREAD_LOCAL tiny_direct_info tiny_direct_cache[128];

static uint8_t tiny_direct_return_mode(const function_code *code,
                                       uint8_t &val_type) {
    val_type = 0;
    if (!code)
        return 0;
    const std::shared_ptr<const struct type_constraint> &ret =
        code->ret_type;
    if (!ret)
        return 1;
    if (ret->nullable)
        return 0;
    switch (ret->kind) {
        case TYPE_INT: val_type = T_int; return 2;
        case TYPE_FLOAT: val_type = T_float; return 2;
        case TYPE_BOOL: val_type = T_bool; return 2;
        case TYPE_STRING: val_type = T_string; return 2;
        case TYPE_CHAR: val_type = T_char; return 2;
        case TYPE_BYTE: val_type = T_byte; return 2;
        case TYPE_NULL: val_type = T_null; return 2;
        default: return 0;
    }
}

static bool tiny_direct_return_ok(const tiny_direct_info &info,
                                  const struct value_t *value) {
    if (!value)
        return false;
    if (info.return_mode == 1) {
        switch (value->type) {
            case T_int:
            case T_float:
            case T_bool:
            case T_string:
            case T_char:
            case T_byte:
            case T_null:
                return true;
            default:
                return false;
        }
    }
    if (info.return_mode == 2)
        return value->type == info.return_val_type;
    return false;
}

static const tiny_direct_info &
lookup_tiny_direct_info_slow(const function_code *code) {
    static const tiny_direct_info empty{};
    if (!code)
        return empty;
    const std::size_t slot = pointer_cache_slot(code, 127u);
    tiny_direct_info &cached = tiny_direct_cache[slot];
    cached = tiny_direct_info{};
    cached.code = code;
    cached.lifetime_id = code->lifetime_id;
    if (code->variadic || code->is_generator || code->is_method ||
        !code->generic_params.empty() || code->required_params != code->nparams)
        return cached;
    const ski::bc::BytecodeIr *body = ski_vm_cached_code_ir_raw(code);
    if (!body)
        return cached;
    const ski::bc::BytecodeIr &ir = *body;
    if (ir.is_method || ir.inout_receiver || ir.variadic ||
        ir.is_generator || ir.has_closures || ir.uses_defers ||
        ir.uses_handlers || ir.uses_names ||
        !ir.generic_params.empty() || !ir.param_patterns.empty() ||
        ir.required_params != ir.nparams)
        return cached;
    const auto &ops = ir.code;
    auto op_at = [&](std::size_t i) {
        return static_cast<ski::bc::Op>(ops[i].op);
    };
    uint8_t return_type = 0;
    cached.return_mode =
        tiny_direct_return_mode(code, return_type);
    cached.return_val_type = return_type;
    if (cached.return_mode == 0)
        return cached;
    if ((std::size_t)code->nparams > tiny_direct_info::kMaxParams)
        return cached;
    cached.param_count = (std::uint8_t)code->nparams;
    {
        struct symlist *param = code->sl;
        for (std::size_t i = 0; i < (std::size_t)code->nparams; ++i) {
            const struct type_constraint *type = param ? param->type : nullptr;
            if (!tiny_param_type_tag(type, cached.param_tags[i]))
                return cached;
            if (param)
                param = param->next;
        }
    }
    if (ops.size() == 2 &&
        op_at(0) == ski::bc::Op::LoadParam &&
        op_at(1) == ski::bc::Op::Return) {
        if (ops[0].b >= ir.nparams)
            return cached;
        cached.kind = tiny_direct_kind::ReturnParam;
        cached.lhs_param = static_cast<std::uint8_t>(ops[0].b);
        return cached;
    }
    if (ops.size() == 2 &&
        op_at(0) == ski::bc::Op::LoadConst &&
        op_at(1) == ski::bc::Op::Return) {
        if (ops[0].b >= ir.consts.size())
            return cached;
        const ski::bc::Constant &constant = ir.consts[ops[0].b];
        if (constant.kind != ski::bc::ConstantKind::Value ||
            !constant.value)
            return cached;
        cached.kind = tiny_direct_kind::ReturnConst;
        cached.constant = constant.value.get();
        return cached;
    }
    if (ops.size() == 4 &&
        op_at(0) == ski::bc::Op::LoadParam &&
        op_at(1) == ski::bc::Op::LoadParam &&
        op_at(3) == ski::bc::Op::Return) {
        const ski::bc::Op bop = op_at(2);
        char op = 0;
        if (bop == ski::bc::Op::Add) op = '+';
        else if (bop == ski::bc::Op::Sub) op = '-';
        else if (bop == ski::bc::Op::Mul) op = '*';
        if (!op || ops[0].b >= ir.nparams ||
            ops[1].b >= ir.nparams || ops[0].b > 255 ||
            ops[1].b > 255)
            return cached;
        cached.kind = tiny_direct_kind::ParamBinary;
        cached.lhs_param = static_cast<std::uint8_t>(ops[0].b);
        cached.rhs_param = static_cast<std::uint8_t>(ops[1].b);
        cached.op = op;
        return cached;
    }
    if (ops.size() == 4 && op_at(3) == ski::bc::Op::Return) {
        int param_pos = -1;
        int const_pos = -1;
        if (op_at(0) == ski::bc::Op::LoadParam && op_at(1) == ski::bc::Op::LoadConst) {
            param_pos = 0; const_pos = 1;
        } else if (op_at(0) == ski::bc::Op::LoadConst && op_at(1) == ski::bc::Op::LoadParam) {
            param_pos = 1; const_pos = 0;
        }
        if (param_pos >= 0) {
            const ski::bc::Op bop = op_at(2);
            char op = 0;
            if (bop == ski::bc::Op::Add) op = '+';
            else if (bop == ski::bc::Op::Sub) op = '-';
            else if (bop == ski::bc::Op::Mul) op = '*';
            else if (bop == ski::bc::Op::BitAnd) op = '&';
            else if (bop == ski::bc::Op::BitOr) op = '|';
            else if (bop == ski::bc::Op::BitXor) op = '^';
            else if (bop == ski::bc::Op::Shl) op = 's';
            else if (bop == ski::bc::Op::Shr) op = 'r';
            else if (bop == ski::bc::Op::Ushr) op = 'z';
            const ski::bc::Instr &pins = ops[(std::size_t)param_pos];
            const ski::bc::Instr &cins = ops[(std::size_t)const_pos];
            if (op && pins.b < ir.nparams && cins.b < ir.consts.size()) {
                const ski::bc::Constant &c = ir.consts[cins.b];
                if (c.kind == ski::bc::ConstantKind::Value && c.value &&
                    c.value->type == T_int) {
                    cached.kind = tiny_direct_kind::ParamConstBinary;
                    cached.lhs_param = static_cast<std::uint8_t>(pins.b);
                    cached.const_int = ((struct int_value_t *)c.value.get())->value;
                    cached.param_left = (param_pos == 0);
                    cached.op = op;
                    return cached;
                }
            }
            char cmp = 0;
            if (bop == ski::bc::Op::CmpEq) cmp = '=';
            else if (bop == ski::bc::Op::CmpNe) cmp = '!';
            else if (bop == ski::bc::Op::CmpLt) cmp = '<';
            else if (bop == ski::bc::Op::CmpLe) cmp = 'l';
            else if (bop == ski::bc::Op::CmpGt) cmp = '>';
            else if (bop == ski::bc::Op::CmpGe) cmp = 'g';
            if (cmp && pins.b < ir.nparams && cins.b < ir.consts.size()) {
                const ski::bc::Constant &c = ir.consts[cins.b];
                if (c.kind == ski::bc::ConstantKind::Value && c.value &&
                    c.value->type == T_int) {
                    cached.kind = tiny_direct_kind::ParamConstCmp;
                    cached.lhs_param = static_cast<std::uint8_t>(pins.b);
                    cached.const_int = ((struct int_value_t *)c.value.get())->value;
                    cached.param_left = (param_pos == 0);
                    cached.op = cmp;
                    return cached;
                }
            }
        }
    }
    if (ops.size() == 4 && op_at(3) == ski::bc::Op::Return) {
        int param_pos = -1;
        int up_pos = -1;
        if (op_at(0) == ski::bc::Op::LoadParam &&
            op_at(1) == ski::bc::Op::LoadUpvalue) {
            param_pos = 0;
            up_pos = 1;
        } else if (op_at(0) == ski::bc::Op::LoadUpvalue &&
                   op_at(1) == ski::bc::Op::LoadParam) {
            param_pos = 1;
            up_pos = 0;
        }
        if (param_pos >= 0) {
            const ski::bc::Op bop = op_at(2);
            char op = 0;
            if (bop == ski::bc::Op::Add) op = '+';
            else if (bop == ski::bc::Op::Sub) op = '-';
            else if (bop == ski::bc::Op::Mul) op = '*';
            if (op) {
                const ski::bc::Instr &pins = ops[(std::size_t)param_pos];
                const ski::bc::Instr &uins = ops[(std::size_t)up_pos];
                if (pins.b < ir.nparams && uins.b <= 255) {
                    cached.kind = tiny_direct_kind::ParamUpvalueBinary;
                    cached.lhs_param = static_cast<std::uint8_t>(pins.b);
                    cached.upvalue = static_cast<std::uint8_t>(uins.b);
                    cached.op = op;
                    return cached;
                }
            }
        }
    }
    return cached;
}

static SKI_AOT_ALWAYS_INLINE const tiny_direct_info &
lookup_tiny_direct_info(const function_code *code) {
    static const tiny_direct_info empty{};
    if (!code)
        return empty;
    const std::size_t slot = pointer_cache_slot(code, 127u);
    tiny_direct_info &cached = tiny_direct_cache[slot];
    if (cached.code == code && cached.lifetime_id == code->lifetime_id)
        return cached;
    return lookup_tiny_direct_info_slow(code);
}

static struct value_t *try_tiny_direct_call(
    function_def *def, struct value_t *const *args, std::size_t argc,
    bool &handled) {
    handled = false;
    if (!def || !def->code || (int)argc != def->code->nparams ||
        def->code->nparams != def->code->required_params)
        return nullptr;
    const tiny_direct_info &info = lookup_tiny_direct_info(def->code.get());
    if (info.kind == tiny_direct_kind::None)
        return nullptr;
    for (std::size_t i = 0; i < info.param_count; ++i) {
        const std::uint8_t tag = info.param_tags[i];
        if (tag != 0 &&
            (!args[i] || ((const struct value_t *)args[i])->type !=
                             (enum val_type)tag))
            return nullptr;
    }
    if (info.kind == tiny_direct_kind::ReturnParam) {
        if (info.lhs_param >= argc)
            return nullptr;
        struct value_t *value = args[info.lhs_param];
        if (!tiny_direct_return_ok(info, value))
            return nullptr;
        struct value_t *result = dupval(value);
        if (!result)
            return nullptr;
        handled = true;
        return result;
    }
    if (info.kind == tiny_direct_kind::ReturnConst) {
        struct value_t *result = dupval(
            const_cast<struct value_t *>(info.constant));
        if (!result || !tiny_direct_return_ok(info, result)) {
            if (result)
                freeval(result);
            return nullptr;
        }
        handled = true;
        return result;
    }
    long long a = 0;
    long long b = 0;
    if (info.kind == tiny_direct_kind::ParamBinary) {
        if (info.lhs_param >= argc || info.rhs_param >= argc)
            return nullptr;
        struct value_t *left = args[info.lhs_param];
        struct value_t *right = args[info.rhs_param];
        if (!left || !right || left->type != T_int || right->type != T_int)
            return nullptr;
        a = ((const struct int_value_t *)left)->value;
        b = ((const struct int_value_t *)right)->value;
    } else if (info.kind == tiny_direct_kind::ParamUpvalueBinary) {
        if (info.lhs_param >= argc || info.upvalue >= def->upvalues.size())
            return nullptr;
        struct value_t *param = args[info.lhs_param];
        if (!param || param->type != T_int)
            return nullptr;
        upvalue_cell *cell = def->upvalues[info.upvalue].get();
        if (!cell)
            return nullptr;
        struct value_t *up = cell->slot ? *cell->slot : cell->value;
        if (!up || up->type != T_int)
            return nullptr;
        a = ((const struct int_value_t *)param)->value;
        b = ((const struct int_value_t *)up)->value;
    } else if (info.kind == tiny_direct_kind::ParamConstBinary) {
        if (info.lhs_param >= argc)
            return nullptr;
        struct value_t *param = args[info.lhs_param];
        if (!param || param->type != T_int)
            return nullptr;
        const long long pv = ((const struct int_value_t *)param)->value;
        if (info.param_left) { a = pv; b = info.const_int; }
        else { a = info.const_int; b = pv; }
    } else if (info.kind == tiny_direct_kind::ParamConstCmp) {
        if (info.lhs_param >= argc)
            return nullptr;
        struct value_t *param = args[info.lhs_param];
        if (!param || param->type != T_int)
            return nullptr;
        const long long pv = ((const struct int_value_t *)param)->value;
        const long long lhs = info.param_left ? pv : info.const_int;
        const long long rhs = info.param_left ? info.const_int : pv;
        bool ok = false;
        switch (info.op) {
            case '=': ok = lhs == rhs; break;
            case '!': ok = lhs != rhs; break;
            case '<': ok = lhs < rhs; break;
            case 'l': ok = lhs <= rhs; break;
            case '>': ok = lhs > rhs; break;
            case 'g': ok = lhs >= rhs; break;
            default: return nullptr;
        }
        struct value_t *result = newboolval(ok);
        if (!result || !tiny_direct_return_ok(info, result)) {
            if (result) freeval(result);
            return nullptr;
        }
        handled = true;
        return result;
    } else {
        return nullptr;
    }
    long long result_i = 0;
    if (info.op == '+') {
        __int128 computed = (__int128)a + b;
        if (computed < (__int128)std::numeric_limits<long long>::min() ||
            computed > (__int128)std::numeric_limits<long long>::max())
            return nullptr;
        result_i = (long long)computed;
    } else if (info.op == '-') {
        __int128 computed = (__int128)a - b;
        if (computed < (__int128)std::numeric_limits<long long>::min() ||
            computed > (__int128)std::numeric_limits<long long>::max())
            return nullptr;
        result_i = (long long)computed;
    } else if (info.op == '*') {
        __int128 computed = (__int128)a * b;
        if (computed < (__int128)std::numeric_limits<long long>::min() ||
            computed > (__int128)std::numeric_limits<long long>::max())
            return nullptr;
        result_i = (long long)computed;
    } else if (info.op == '&') {
        result_i = a & b;
    } else if (info.op == '|') {
        result_i = a | b;
    } else if (info.op == '^') {
        result_i = a ^ b;
    } else if (info.op == 's' || info.op == 'r' || info.op == 'z') {
        if (b < 0 || b > 63)
            return nullptr;
        if (info.op == 's') result_i = (long long)((unsigned long long)a << (unsigned)b);
        else if (info.op == 'r') result_i = a >> b;
        else result_i = (long long)((unsigned long long)a >> (unsigned)b);
    } else {
        return nullptr;
    }
    struct value_t *result = newintval_fast(result_i);
    if (!result || !tiny_direct_return_ok(info, result)) {
        if (result)
            freeval(result);
        return nullptr;
    }
    handled = true;
    return result;
}

static void push_boxed_direct_handle(native_frame *frame,
                                     struct value_t *callee,
                                     long long argc) {
    if (!frame)
        return;
    boxed_direct_handle handle;
    bool direct = false;
    struct func_value_t *fn = nullptr;
    if (callee && callee->type == T_func) {
        fn = (struct func_value_t *)callee;
        if (fn->def && fn->def->code && fn->type_args.empty()) {
            function_code *code = fn->def->code.get();
            function_code *root =
                g_current_def && g_current_def->code
                    ? g_current_def->code.get()
                    : nullptr;
            if (boxed_direct_eligible(code, root, argc)) {
                handle.def = fn->def.get();
                direct = true;
            }
        }
    }
    if (direct && !ski_value_stats_enabled) {
        handle.inline_owned = true;
        handle.inline_func.type = T_func;
        handle.inline_func.def = fn->def;
        handle.owned = (struct value_t *)&handle.inline_func;
    } else {
        handle.owned = callee ? dupval(callee) : nullptr;
    }
    frame->direct_call_handles.push_back(std::move(handle));
    frame_note_root_value(frame, callee);
}

void boxed_direct_prepare(void *frame_ptr, long long slot,
                          const char *name, long long length,
                          long long argc) {
    native_frame *frame = (native_frame *)frame_ptr;
    if (!frame)
        return;
    struct value_t *callee =
        borrow_global_name(slot, name ? name : "");
    push_boxed_direct_handle(frame, callee, argc);
    (void)length;
}

void boxed_direct_prepare_frame(void *frame_ptr, long long kind,
                                long long index, long long argc) {
    native_frame *frame = (native_frame *)frame_ptr;
    if (!frame)
        return;
    struct value_t *callee = nullptr;
    if (index >= 0) {
        if (kind == 0 && (std::size_t)index < frame->slots.size())
            callee = frame->slots[(std::size_t)index];
        else if (kind == 1 && (std::size_t)index < frame->params.size())
            callee = frame->params[(std::size_t)index];
    }
    push_boxed_direct_handle(frame, callee, argc);
}

static void *boxed_direct_call_impl(void *frame_ptr, void **args,
                                    long long argc, void **error_out) {
    if (error_out)
        *error_out = nullptr;
    native_frame *frame = (native_frame *)frame_ptr;
    if (!frame || frame->direct_call_handles.empty())
        return call_value_checked(nullptr, args, argc, error_out);
    const std::size_t index = frame->direct_call_handles.size() - 1;
    struct boxed_direct_handle_pop {
        native_frame *frame = nullptr;
        std::size_t index = 0;
        ~boxed_direct_handle_pop() {
            if (frame && frame->direct_call_handles.size() > index)
                frame->direct_call_handles.resize(index);
        }
    } pop_guard{frame, index};
    function_def *def = frame->direct_call_handles[index].def;
    struct value_t *callee = frame->direct_call_handles[index].owned;
    if (def) {
        if (def->code && (int)argc == def->code->nparams &&
            def->code->nparams == def->code->required_params &&
            lookup_tiny_direct_info(def->code.get()).kind !=
                tiny_direct_kind::None) {
            bool tiny_handled = false;
            struct value_t *tiny = try_tiny_direct_call(
                def, (struct value_t *const *)args, (std::size_t)argc,
                tiny_handled);
            if (tiny_handled) {
                note_native_call();
                return tiny;
            }
        }
        bool handled = false;
        struct value_t *result = nullptr;
        try {
            result = try_native_call_def(
                def, (struct value_t *const *)args,
                (std::size_t)argc, nullptr, handled, false);
        } catch (ski::vm::vm_unwind &unwind) {
            if (unwind.kind != UnwindKind::Fail)
                throw;
            if (error_out) {
                *error_out = unwind.value;
                unwind.value = nullptr;
                return nullptr;
            }
            throw;
        }
        if (handled)
            return finish_checked_native_result(result, error_out);
    }
    return call_value_checked((void *)callee, args, argc, error_out);
}

void *boxed_direct_call_handle(void *frame_ptr, void **args,
                               long long argc, void **error_out) {
    return boxed_direct_call_impl(frame_ptr, args, argc, error_out);
}

void *boxed_direct_call_handle0(void *frame_ptr, void **error_out) {
    return boxed_direct_call_impl(frame_ptr, nullptr, 0, error_out);
}

void *boxed_direct_call_handle1(void *frame_ptr, void *arg0,
                                void **error_out) {
    struct value_t *args[1] = {(struct value_t *)arg0};
    return boxed_direct_call_impl(frame_ptr, (void **)args, 1, error_out);
}

void *boxed_direct_call_handle2(void *frame_ptr, void *arg0, void *arg1,
                                void **error_out) {
    struct value_t *args[2] = {(struct value_t *)arg0,
                               (struct value_t *)arg1};
    return boxed_direct_call_impl(frame_ptr, (void **)args, 2, error_out);
}

void *boxed_direct_call_handle3(void *frame_ptr, void *arg0, void *arg1,
                                void *arg2, void **error_out) {
    struct value_t *args[3] = {(struct value_t *)arg0,
                               (struct value_t *)arg1,
                               (struct value_t *)arg2};
    return boxed_direct_call_impl(frame_ptr, (void **)args, 3, error_out);
}

void *borrow_global_named(long long slot, const char *data,
                           long long length) {
    (void)length;
    return borrow_global_name(slot, data ? data : "");
}

static void *borrowed_call_impl(void *callee, void **args, long long argc,
                                void **error_out, long long line,
                                long long column) {
    if (error_out)
        *error_out = nullptr;
    if (callee && ((struct value_t *)callee)->type == T_func &&
        active_native_provider()) {
        struct func_value_t *fn = (struct func_value_t *)callee;
        if (fn->def && fn->def->code && fn->type_args.empty()) {
            const function_code *tiny_code = fn->def->code.get();
            if ((int)argc == tiny_code->nparams &&
                tiny_code->nparams == tiny_code->required_params &&
                lookup_tiny_direct_info(tiny_code).kind !=
                    tiny_direct_kind::None) {
                bool tiny_handled = false;
                struct value_t *tiny = try_tiny_direct_call(
                    fn->def.get(), (struct value_t *const *)args,
                    (std::size_t)argc, tiny_handled);
                if (tiny_handled) {
                    note_native_call();
                    return tiny;
                }
            }
            if (line > 0) {
                g_error_line = (int)line;
                g_error_column = (int)column;
            }
            bool handled = false;
            struct value_t *result = nullptr;
            try {
                result = try_native_call_def(
                    fn->def.get(), (struct value_t *const *)args,
                    (std::size_t)argc, nullptr, handled, false);
            } catch (ski::vm::vm_unwind &unwind) {
                if (unwind.kind != UnwindKind::Fail)
                    throw;
                if (error_out) {
                    *error_out = unwind.value;
                    unwind.value = nullptr;
                    return nullptr;
                }
                throw;
            }
            if (handled)
                return finish_checked_native_result(result, error_out);
        }
    }
    return call_value_checked(callee, args, argc, error_out, line, column);
}

void *borrowed_call_handle(void *callee, void **args, long long argc,
                           void **error_out, long long line,
                           long long column) {
    return borrowed_call_impl(callee, args, argc, error_out, line, column);
}

void *borrowed_call_handle0(void *callee, void **error_out, long long line,
                            long long column) {
    return borrowed_call_impl(callee, nullptr, 0, error_out, line, column);
}

void *borrowed_call_handle1(void *callee, void *arg0, void **error_out,
                            long long line, long long column) {
    struct value_t *args[1] = {(struct value_t *)arg0};
    return borrowed_call_impl(callee, (void **)args, 1, error_out, line,
                              column);
}

void *borrowed_call_handle2(void *callee, void *arg0, void *arg1,
                            void **error_out, long long line,
                            long long column) {
    struct value_t *args[2] = {(struct value_t *)arg0,
                               (struct value_t *)arg1};
    return borrowed_call_impl(callee, (void **)args, 2, error_out, line,
                              column);
}

void *borrowed_call_handle3(void *callee, void *arg0, void *arg1,
                            void *arg2, void **error_out, long long line,
                            long long column) {
    struct value_t *args[3] = {(struct value_t *)arg0,
                               (struct value_t *)arg1,
                               (struct value_t *)arg2};
    return borrowed_call_impl(callee, (void **)args, 3, error_out, line,
                              column);
}

long long scalar_self_guard_op(long long slot, const char *name,
                               long long length) {
    (void)length;
    if (!name || !*name || !g_current_def || !g_current_def->code)
        return 0;
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || !sym->val ||
        sym->val->type != T_func)
        return 0;
    struct func_value_t *fn = (struct func_value_t *)sym->val;
    if (!fn->def || !fn->def->code)
        return 0;
    return fn->def->code.get() == g_current_def->code.get() ? 1 : 0;
}

static bool scalar_direct_kind_valid(std::uint8_t raw) {
    return raw >= 1 && raw <= 5;
}

static bool scalar_ir_matches_signature(
    const ski::bc::BytecodeIr &ir, std::uint64_t packed,
    std::uint8_t &return_kind, std::vector<std::uint8_t> &param_kinds) {
    if (!ski::scalar::unpack_scalar_direct_signature(
            packed, return_kind, param_kinds))
        return false;
    if (!scalar_direct_kind_valid(return_kind))
        return false;
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != ir.code.size() ||
        ir.stack_depth.size() < ir.code.size() ||
        plan.params.size() != ir.nparams ||
        plan.slots.size() != ir.slots.size() ||
        plan.return_kind == ski::bc::ScalarKind::None ||
        static_cast<std::uint8_t>(plan.return_kind) != return_kind ||
        plan.params.size() != param_kinds.size())
        return false;
    for (std::size_t i = 0; i < param_kinds.size(); ++i) {
        if (!scalar_direct_kind_valid(param_kinds[i]) ||
            static_cast<std::uint8_t>(plan.params[i].kind) !=
                param_kinds[i])
            return false;
    }
    return true;
}

static ski::intrusive_ptr<function_def> resolve_scalar_direct_def(
    long long slot, const char *name, long long length) {
    (void)length;
    if (!name || !*name || !g_current_def || !g_current_def->code)
        return nullptr;
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || !sym->val ||
        sym->val->type != T_func)
        return nullptr;
    struct func_value_t *fn = (struct func_value_t *)sym->val;
    if (!fn->def || !fn->def->code)
        return nullptr;
    return fn->def;
}

static bool validate_scalar_direct_graph(
    struct function_def *root_def, struct function_def *def,
    const ski::bc::BytecodeIr &ir, std::uint64_t signature,
    std::unordered_set<const ski::bc::BytecodeIr *> &visited,
    native_provider *provider, bool &cross_module) {
    if (!root_def || !root_def->code || !def || !def->code || !provider)
        return false;
    std::uint8_t return_kind = 0;
    std::vector<std::uint8_t> param_kinds;
    if (!scalar_ir_matches_signature(ir, signature, return_kind,
                                        param_kinds))
        return false;
    function_code *code = def->code.get();
    function_code *root_code = root_def->code.get();
    if (!code || code->variadic || code->is_generator || code->is_method ||
        !code->generic_params.empty())
        return false;
    if (def->closure != root_def->closure ||
        code->package != root_code->package ||
        code->source != root_code->source) {
        cross_module = true;
        return false;
    }
    const ski_aot_entry *entry = find_bytecode_ir_entry(provider, ir);
    if (!entry || !entry->scalar_abi)
        return false;
    if (!visited.insert(&ir).second)
        return true;
    std::vector<std::uint32_t> direct_loads;
    std::vector<std::pair<std::uint32_t, const ski::bc::CallDesc *>>
        direct_calls;
    for (std::size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::LoadGlobal ||
            op == ski::bc::Op::LoadName) {
            const bool self_load =
                (ins.flags &
                 ski::bc::kInstrFlagScalarSelfCall) != 0;
            const bool direct_load =
                (ins.flags &
                 ski::bc::kInstrFlagScalarDirectCall) != 0;
            if (!self_load && !direct_load)
                continue;
            if (self_load == direct_load ||
                ins.b >= ir.consts.size())
                return false;
            const char *name = ir.consts[ins.b].name.c_str();
            if (direct_load) {
                direct_loads.push_back(static_cast<std::uint32_t>(pc));
                continue;
            }
            const long long slot =
                op == ski::bc::Op::LoadGlobal
                    ? static_cast<long long>(ins.a)
                    : -1LL;
            ski::intrusive_ptr<function_def> bound =
                resolve_scalar_direct_def(slot, name, 0);
            if (!bound || bound->code.get() != def->code.get())
                return false;
            if (bound->closure != root_def->closure ||
                bound->code->package != root_code->package ||
                bound->code->source != root_code->source) {
                cross_module = true;
                return false;
            }
            continue;
        }
        if (op != ski::bc::Op::Call && op != ski::bc::Op::TailCall)
            continue;
        const bool self_call =
            (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
        const bool direct_call =
            (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
        if (!self_call && !direct_call)
            continue;
        if (self_call == direct_call)
            return false;
        if (!direct_call)
            continue;
        if (ins.a >= ir.call_descs.size() || direct_loads.empty())
            return false;
        const ski::bc::CallDesc *desc = &ir.call_descs[ins.a];
        if (!desc->scalar_direct)
            return false;
        const std::uint32_t load_pc = direct_loads.back();
        direct_loads.pop_back();
        direct_calls.emplace_back(load_pc, desc);
    }
    if (!direct_loads.empty())
        return false;
    for (const auto &site : direct_calls) {
        const std::uint32_t load_pc = site.first;
        const ski::bc::CallDesc *desc = site.second;
        if (load_pc >= ir.code.size())
            return false;
        const ski::bc::Instr &load_ins = ir.code[load_pc];
        const ski::bc::Op load_op = static_cast<ski::bc::Op>(load_ins.op);
        if ((load_op != ski::bc::Op::LoadGlobal &&
             load_op != ski::bc::Op::LoadName) ||
            load_ins.b >= ir.consts.size())
            return false;
        const long long slot =
            load_op == ski::bc::Op::LoadGlobal
                ? static_cast<long long>(load_ins.a)
                : -1LL;
        const char *name = ir.consts[load_ins.b].name.c_str();
        ski::intrusive_ptr<function_def> target =
            resolve_scalar_direct_def(slot, name, 0);
        if (!target)
            return false;
        const std::uint64_t target_sig =
            ski::scalar::pack_scalar_direct_signature(
                desc->scalar_return_kind, desc->scalar_param_kinds);
        if (target_sig == 0)
            return false;
        ski::bc::BytecodeIrPtr target_ir =
            ski_vm_cached_function_body(target);
        if (!target_ir)
            return false;
        if (!validate_scalar_direct_graph(root_def, target.get(),
                                          *target_ir, target_sig,
                                          visited, provider, cross_module))
            return false;
    }
    return true;
}

void *scalar_direct_resolve_op(long long slot, const char *name,
                               long long length, long long signature) {
    using Channel = ski::scalar::ScalarGuardChannel;
    ski::intrusive_ptr<function_def> target =
        resolve_scalar_direct_def(slot, name, length);
    if (!target || !g_current_def || !g_current_def->code) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            false);
        return nullptr;
    }
    function_code *code = target->code.get();
    function_code *root_code = g_current_def->code.get();
    if (!code || code->variadic || code->is_generator || code->is_method ||
        !code->generic_params.empty()) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            false);
        return nullptr;
    }
    if (target->closure != g_current_def->closure ||
        code->package != root_code->package ||
        code->source != root_code->source) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            true);
        return nullptr;
    }
    ski::bc::BytecodeIrPtr ir = ski_vm_cached_function_body(target);
    if (!ir) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            false);
        return nullptr;
    }
    std::uint8_t return_kind = 0;
    std::vector<std::uint8_t> param_kinds;
    if (!scalar_ir_matches_signature(*ir,
                                        static_cast<std::uint64_t>(signature),
                                        return_kind, param_kinds)) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            false);
        return nullptr;
    }
    native_provider *provider = active_native_provider();
    if (!provider) {
        ski::scalar::scalar_stats_note_guard(Channel::AotResolve, false,
                                            false);
        return nullptr;
    }
    const ski_aot_entry *entry = find_bytecode_ir_entry(provider, *ir);
    const bool ok = entry && entry->scalar_abi;
    ski::scalar::scalar_stats_note_guard(Channel::AotResolve, ok, false);
    return ok ? entry->scalar_abi : nullptr;
}

long long scalar_direct_guard_op(long long slot, const char *name,
                                 long long length, long long signature) {
    using Channel = ski::scalar::ScalarGuardChannel;
    ski::intrusive_ptr<function_def> target =
        resolve_scalar_direct_def(slot, name, length);
    if (!target || !g_current_def || !g_current_def->code) {
        ski::scalar::scalar_stats_note_guard(Channel::AotGuard, false,
                                            false);
        return 0;
    }
    native_provider *provider = active_native_provider();
    if (!provider) {
        ski::scalar::scalar_stats_note_guard(Channel::AotGuard, false,
                                            false);
        return 0;
    }
    ski::bc::BytecodeIrPtr ir = ski_vm_cached_function_body(target);
    if (!ir) {
        ski::scalar::scalar_stats_note_guard(Channel::AotGuard, false,
                                            false);
        return 0;
    }
    std::unordered_set<const ski::bc::BytecodeIr *> visited;
    bool cross_module = false;
    const bool ok = validate_scalar_direct_graph(
        g_current_def, target.get(), *ir,
        static_cast<std::uint64_t>(signature), visited, provider,
        cross_module);
    ski::scalar::scalar_stats_note_guard(Channel::AotGuard, ok,
                                        cross_module);
    return ok ? 1 : 0;
}

struct scalar_tail_state {
    void *entry = nullptr;
    std::uint64_t args[16] = {};
    long long argc = 0;
    bool pending = false;
};

SKI_THREAD_LOCAL scalar_tail_state g_scalar_tail;

void scalar_tail_request_op(void *entry, void *raw_args, long long argc) {
    if (!entry || argc < 0 || argc > 16 ||
        (argc > 0 && !raw_args)) {
        g_scalar_tail.pending = false;
        return;
    }
    const std::uint64_t *args =
        static_cast<const std::uint64_t *>(raw_args);
    for (long long i = 0; i < argc; ++i)
        g_scalar_tail.args[i] = args[i];
    g_scalar_tail.entry = entry;
    g_scalar_tail.argc = argc;
    g_scalar_tail.pending = true;
}

void *scalar_tail_take_entry_op() {
    if (!g_scalar_tail.pending)
        return nullptr;
    g_scalar_tail.pending = false;
    return g_scalar_tail.entry;
}

void *scalar_tail_args_op() {
    return g_scalar_tail.args;
}

long long scalar_direct_call_enter_op(long long slot, const char *name,
                                       long long length, long long line,
                                       long long column) {
    ski::intrusive_ptr<function_def> target =
        resolve_scalar_direct_def(slot, name, length);
    if (!target || !target->code)
        return 0;
    if (diag_call_depth() >= 64)
        return 0;
    function_code *code = target->code.get();
    const std::string *caller_source =
        diag_intern_source(diag_current_source_name());
    int frame_line = static_cast<int>(line);
    int frame_column = static_cast<int>(column);
    if (frame_line <= 0) {
        frame_line = g_error_line > 0 ? g_error_line : code->def_line;
        frame_column = g_error_line > 0 ? g_error_column
                                        : code->def_column;
    }
    const char *frame_name =
        code->name.empty() ? "<anonymous>" : code->name.c_str();
    diag_push_call(frame_name, caller_source, frame_line,
                   frame_column);
    return static_cast<long long>(diag_call_depth());
}

long long scalar_call_enter_op(long long line, long long column) {
    if (!g_current_def || !g_current_def->code)
        return 0;
    if (diag_call_depth() >= 64)
        return 0;
    function_code *code = g_current_def->code.get();
    const std::string *caller_source =
        diag_intern_source(diag_current_source_name());
    int frame_line = static_cast<int>(line);
    int frame_column = static_cast<int>(column);
    if (frame_line <= 0) {
        frame_line = g_error_line > 0 ? g_error_line : code->def_line;
        frame_column = g_error_line > 0 ? g_error_column
                                        : code->def_column;
    }
    const char *frame_name =
        code->name.empty() ? "<anonymous>" : code->name.c_str();
    diag_push_call(frame_name, caller_source, frame_line,
                   frame_column);
    return static_cast<long long>(diag_call_depth());
}

long long scalar_diag_base_op() {
    return static_cast<long long>(diag_call_depth()) + 1;
}

void scalar_call_leave_op(long long token) {
    if (token <= 0)
        return;
    while (diag_call_depth() > 0 &&
           static_cast<long long>(diag_call_depth()) >= token)
        diag_pop_call();
}

long long scalar_index_global_op(long long base_slot,
                                 const char *base_name, long long key_kind,
                                 long long key_bits, const char *key_string,
                                 long long key_len, long long out_kind,
                                 void *out_bits) {
    if (!out_bits || out_kind < 1 || out_kind > 5)
        return 0;
    std::uint64_t bits = 0;
    if (!ski::scalar::read_global_const_index(
            base_slot, base_name, static_cast<std::uint8_t>(key_kind),
            static_cast<std::uint64_t>(key_bits), key_string,
            static_cast<std::size_t>(key_len),
            static_cast<std::uint8_t>(out_kind), bits))
        return 0;
    *reinterpret_cast<std::uint64_t *>(out_bits) = bits;
    return 1;
}

long long scalar_receiver_field_op(void *receiver, long long field_index,
                                   const char *name, long long name_len,
                                   long long kind, void *out_bits) {
    (void)name_len;
    if (!out_bits || field_index < 0 || kind < 1 || kind > 5)
        return 0;
    std::uint64_t bits = 0;
    if (!ski::scalar::read_struct_field_bits(
            (const struct value_t *)receiver,
            static_cast<std::uint32_t>(field_index), name,
            static_cast<std::uint8_t>(kind), bits))
        return 0;
    *reinterpret_cast<std::uint64_t *>(out_bits) = bits;
    return 1;
}

void *store_global_name(long long slot, const char *name, void *value) {
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym) {
        yyerror("symbol not found %s", name ? name : "");
        freeval((struct value_t *)value);
        return nullptr;
    }
    return ski_vm_assign_symbol_direct(sym, (struct value_t *)value);
}

void *compound_global_named(long long slot, const char *data,
                            long long length, long long op, void *value) {
    (void)length;
    const char *name = data ? data : "";
    const bool discard = (op & 0x100) != 0;
    const int real_op = (int)(op & 0xff);
    struct symbol *sym = current_global_symbol(slot, name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        freeval((struct value_t *)value);
        return nullptr;
    }
    return discard
               ? compound_symbol_direct_consumed(sym, real_op,
                                                 (struct value_t *)value)
               : compound_symbol_direct(sym, real_op,
                                        (struct value_t *)value);
}

void *store_global(long long slot, void *name_value, void *value) {
    return store_global_name(slot, name_text(name_value), value);
}

void *store_global_named(long long slot, const char *data, long long length,
                         void *value) {
    (void)length;
    return store_global_name(slot, data ? data : "", value);
}

struct field_index_cache_entry {
    const void *owner = nullptr;
    const char *data = nullptr;
    long long length = 0;
    std::uint64_t registry_generation = 0;
    int field = -1;
};

SKI_THREAD_LOCAL field_index_cache_entry field_index_cache[64];

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void *get_field_named_slow(void *container, const char *data,
                                  long long length) {
    if (!container || !data || length <= 0)
        return nullptr;
    const std::string_view view(data, static_cast<std::size_t>(length));
    struct value_t *value = (struct value_t *)container;
    auto private_denied = [&](const std::string &package) -> bool {
        if (data[0] != '_')
            return false;
        const std::string name(data, static_cast<std::size_t>(length));
        if (private_member_access_allowed(name.c_str(), package.c_str()))
            return false;
        yyerror("private member %s", name.c_str());
        return true;
    };
    if (value->type == T_struct) {
        struct struct_value_t *sv = (struct struct_value_t *)value;
        if (sv->def) {
            if (private_denied(sv->def->package))
                return nullptr;
            const std::uint64_t generation =
                structtype_registry_generation();
            const std::size_t slot =
                ((reinterpret_cast<std::uintptr_t>(sv->def) >> 4) ^
                 (reinterpret_cast<std::uintptr_t>(data) >> 4)) & 63u;
            field_index_cache_entry &cached = field_index_cache[slot];
            int field;
            if (cached.owner == sv->def && cached.data == data &&
                cached.length == length &&
                cached.registry_generation == generation) {
                field = cached.field;
            } else {
                field = structtype_field_index(sv->def, view);
                cached.owner = sv->def;
                cached.data = data;
                cached.length = length;
                cached.registry_generation = generation;
                cached.field = field;
            }
            if (field >= 0 && sv->payload &&
                (std::size_t)field < sv->payload->fields.size()) {
                struct value_t *result = dup_value_fast(
                    sv->payload->fields[(std::size_t)field]);
                value_propagate_readonly_fast(value, result);
                return result;
            }
        }
    } else if (value->type == T_enum) {
        struct enum_value_t *ev = (struct enum_value_t *)value;
        if (ev->def && ev->variant >= 0 &&
            (std::size_t)ev->variant < ev->def->variants.size()) {
            const variant_def &variant =
                ev->def->variants[(std::size_t)ev->variant];
            if (private_denied(ev->def->package))
                return nullptr;
            const std::uint64_t generation =
                structtype_registry_generation();
            const std::size_t slot =
                ((reinterpret_cast<std::uintptr_t>(&variant) >> 4) ^
                 (reinterpret_cast<std::uintptr_t>(data) >> 4)) & 63u;
            field_index_cache_entry &cached = field_index_cache[slot];
            int field;
            if (cached.owner == &variant && cached.data == data &&
                cached.length == length &&
                cached.registry_generation == generation) {
                field = cached.field;
            } else {
                field = structtype_variant_field_index(&variant, view);
                cached.owner = &variant;
                cached.data = data;
                cached.length = length;
                cached.registry_generation = generation;
                cached.field = field;
            }
            if (field >= 0 && ev->payload &&
                (std::size_t)field < ev->payload->fields.size()) {
                struct value_t *result = dup_value_fast(
                    ev->payload->fields[(std::size_t)field]);
                value_propagate_readonly_fast(value, result);
                return result;
            }
        }
    }
    struct string_value_t probe{};
    probe.type = T_string;
    probe.value = const_cast<char *>(data);
    return ski_vm_read_member_value(value, (struct value_t *)&probe, true);
}

void *get_field_named(void *container, const char *data, long long length) {
    if (!container || !data || length <= 0)
        return nullptr;
    struct value_t *value = (struct value_t *)container;
    if (value->type == T_struct && data[0] != '_') {
        struct struct_value_t *sv = (struct struct_value_t *)value;
        if (sv->def) {
            const std::uint64_t generation =
                structtype_registry_generation();
            const std::size_t slot =
                ((reinterpret_cast<std::uintptr_t>(sv->def) >> 4) ^
                 (reinterpret_cast<std::uintptr_t>(data) >> 4)) & 63u;
            field_index_cache_entry &cached = field_index_cache[slot];
            int field;
            if (cached.owner == sv->def && cached.data == data &&
                cached.length == length &&
                cached.registry_generation == generation) {
                field = cached.field;
            } else {
                field = structtype_field_index(
                    sv->def, std::string_view(
                                data, static_cast<std::size_t>(length)));
                cached.owner = sv->def;
                cached.data = data;
                cached.length = length;
                cached.registry_generation = generation;
                cached.field = field;
            }
            if (field >= 0 && sv->payload &&
                (std::size_t)field < sv->payload->fields.size()) {
                struct value_t *result = dup_value_fast(
                    sv->payload->fields[(std::size_t)field]);
                value_propagate_readonly_fast(value, result);
                return result;
            }
        }
    }
    return get_field_named_slow(container, data, length);
}

struct field_hint_cache_entry {
    const void *def = nullptr;
    const char *data = nullptr;
    long long length = 0;
    long long hint = 0;
    std::uint64_t registry_generation = 0;
    std::size_t field = 0;
};

SKI_THREAD_LOCAL field_hint_cache_entry field_hint_cache[128];

static SKI_VALUE_ALWAYS_INLINE bool get_field_hint_fast(
    struct value_t *value, long long hint, const char *data,
    long long length, struct value_t *&out) {
    if (!value || value->type != T_struct || hint <= 0 || !data ||
        length <= 0 || data[0] == '_')
        return false;
    struct struct_value_t *sv = (struct struct_value_t *)value;
    if (!sv->def || !sv->payload)
        return false;
    const std::uint64_t generation = structtype_registry_generation();
    const std::size_t slot =
        ((reinterpret_cast<std::uintptr_t>(sv->def) >> 4) ^
         (reinterpret_cast<std::uintptr_t>(data) >> 4) ^
         static_cast<std::size_t>(hint)) & 127u;
    field_hint_cache_entry &cached = field_hint_cache[slot];
    const std::size_t wanted = static_cast<std::size_t>(hint - 1);
    std::size_t field;
    if (cached.def == sv->def && cached.data == data &&
        cached.length == length && cached.hint == hint &&
        cached.registry_generation == generation) {
        field = cached.field;
    } else {
        if (wanted >= sv->def->fields.size())
            return false;
        const std::string &field_name = sv->def->fields[wanted].name;
        if (field_name.size() != static_cast<std::size_t>(length) ||
            std::memcmp(field_name.data(), data,
                        static_cast<std::size_t>(length)) != 0)
            return false;
        cached.def = sv->def;
        cached.data = data;
        cached.length = length;
        cached.hint = hint;
        cached.registry_generation = generation;
        cached.field = wanted;
        field = wanted;
    }
    if (field >= sv->payload->fields.size())
        return false;
    struct value_t *result =
        dup_value_fast(sv->payload->fields[field]);
    value_propagate_readonly_fast(value, result);
    out = result;
    return true;
}

void *get_field_hint(void *container, long long hint, const char *data,
                     long long length) {
    struct value_t *result = nullptr;
    if (get_field_hint_fast((struct value_t *)container, hint, data, length,
                            result))
        return result;
    return get_field_named(container, data, length);
}

void *get_field_frame_hint(void *frame_ptr, long long kind, long long index,
                           void *constant, long long hint, const char *data,
                           long long length) {
    native_frame *frame = (native_frame *)frame_ptr;
    struct value_t *container = nullptr;
    switch (kind) {
        case 0:
            if (frame && index >= 0 &&
                (std::size_t)index < frame->slots.size())
                container = frame->slots[(std::size_t)index];
            break;
        case 1:
            if (frame && index >= 0 &&
                (std::size_t)index < frame->params.size())
                container = frame->params[(std::size_t)index];
            break;
        case 2:
            container = (struct value_t *)constant;
            break;
        default:
            break;
    }
    struct value_t *result = nullptr;
    if (get_field_hint_fast(container, hint, data, length, result))
        return result;
    return get_field_named(container, data, length);
}

void set_location_helper(long long line, long long column);

void *get_field_frame_hint_cached(void *frame_ptr, long long kind,
                                   long long index, void *constant,
                                   long long hint, const char *data,
                                   long long length, void *cache_ptr,
                                   long long serial, long long line,
                                   long long column) {
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    native_frame *frame = (native_frame *)frame_ptr;
    struct value_t *container = nullptr;
    switch (kind) {
        case 0:
            if (frame && index >= 0 &&
                (std::size_t)index < frame->slots.size())
                container = frame->slots[(std::size_t)index];
            break;
        case 1:
            if (frame && index >= 0 &&
                (std::size_t)index < frame->params.size())
                container = frame->params[(std::size_t)index];
            break;
        case 2:
            container = (struct value_t *)constant;
            break;
        default:
            break;
    }
    struct value_t *result = nullptr;
    if (get_field_hint_fast(container, hint, data, length, result)) {
        if (cache_ptr && container && container->type == T_struct &&
            hint > 0) {
            struct struct_value_t *sv =
                (struct struct_value_t *)container;
            if (sv->def) {
                fast_field_cache_entry *entry =
                    (fast_field_cache_entry *)cache_ptr;
                entry->def = sv->def;
                entry->field = hint - 1;
                entry->generation =
                    structtype_registry_generation();
                entry->serial = serial;
            }
        }
        return result;
    }
    return get_field_named(container, data, length);
}

void *get_field_or_enum(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->field_or_enum.size())
        return nullptr;
    const ski::bc::FieldOrEnumDesc &desc =
        g_current_ir->field_or_enum[(std::size_t)index];
    struct symbol *base = lookupsym(desc.base.c_str());
    if (base && base->val) {
        struct string_value_t probe{};
        probe.type = T_string;
        probe.value = const_cast<char *>(desc.field.c_str());
        return ski_vm_read_member_value(base->val,
                                        (struct value_t *)&probe, true);
    }
    structtype_lookup_result lookup;
    std::string error;
    const structtype_lookup_status status =
        structtype_lookup_type_fallback(
            desc.source.c_str(), diag_current_source_name().c_str(),
            diag_current_package_name().c_str(), desc.base.c_str(), lookup,
            error);
    if (status == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.kind == STRUCTTYPE_LOOKUP_ENUM) {
        std::vector<std::pair<std::string, struct value_t *>> fields;
        std::vector<bool> spread;
        const std::vector<std::shared_ptr<const struct type_constraint>>
            type_args;
        return ski_vm_host().fn_build_enum_value(
            lookup.enumeration->source.c_str(),
            lookup.enumeration->name.c_str(), desc.field.c_str(), fields,
            spread, type_args);
    }
    if (status == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.kind == STRUCTTYPE_LOOKUP_STRUCT && desc.field == "new") {
        struct value_t *constructor =
            structtype_constructor_value(lookup.structure);
        if (!constructor)
            yyerror("type %s has no constructor", desc.base.c_str());
        return constructor;
    }
    if (status == STRUCTTYPE_LOOKUP_AMBIGUOUS ||
        status == STRUCTTYPE_LOOKUP_NOT_VISIBLE ||
        status == STRUCTTYPE_LOOKUP_ERROR) {
        yyerror("%s", error.c_str());
    } else {
        yyerror("symbol not found %s", desc.base.c_str());
    }
    return nullptr;
}

struct direct_method_cache_entry {
    const type_def *owner = nullptr;
    int variant = -1;
    std::string name;
    std::uint64_t registry_generation = 0;
    std::uint64_t method_generation = 0;
    bool has_field = false;
    function_def *method = nullptr;
};

SKI_THREAD_LOCAL std::vector<direct_method_cache_entry> direct_method_cache;

static bool aot_method_is_constructor(const function_def *method) {
    return !method || !method->code || !method->code->sl ||
           !method->code->sl->sym || !method->code->sl->sym->name ||
           std::strcmp(method->code->sl->sym->name, "self") != 0;
}

function_def *resolve_direct_struct_method(const type_def *owner,
                                           int variant,
                                           std::string_view name,
                                           bool &has_field) {
    const std::uint64_t registry_generation =
        structtype_registry_generation();
    const std::uint64_t method_generation =
        structtype_method_generation();
    for (auto it = direct_method_cache.rbegin();
         it != direct_method_cache.rend(); ++it) {
        if (it->owner == owner && it->variant == variant &&
            it->registry_generation == registry_generation &&
            it->method_generation == method_generation &&
            it->name.size() == name.size() &&
            std::memcmp(it->name.data(), name.data(), name.size()) == 0) {
            has_field = it->has_field;
            return it->method;
        }
    }
    direct_method_cache_entry entry;
    entry.owner = owner;
    entry.variant = variant;
    entry.name.assign(name.data(), name.size());
    entry.registry_generation = registry_generation;
    entry.method_generation = method_generation;
    if (variant < 0) {
        entry.has_field = structtype_field_index(
                              static_cast<const struct_def *>(owner),
                              name) >= 0;
    } else {
        const enum_def *enumeration = static_cast<const enum_def *>(owner);
        if (enumeration &&
            (std::size_t)variant < enumeration->variants.size()) {
            entry.has_field = structtype_variant_field_index(
                                  &enumeration->variants[(std::size_t)variant],
                                  name) >= 0;
        }
    }
    if (!entry.has_field) {
        ski::intrusive_ptr<function_def> resolved =
            structtype_method(owner, std::string(name));
        entry.method = resolved.get();
    }
    has_field = entry.has_field;
    function_def *result = entry.method;
    if (direct_method_cache.size() >= 16)
        direct_method_cache.erase(direct_method_cache.begin());
    direct_method_cache.push_back(std::move(entry));
    return result;
}

struct method_fast_cache_entry {
    const type_def *owner = nullptr;
    int variant = -1;
    const char *name_data = nullptr;
    std::size_t name_length = 0;
    std::string name;
    std::uint64_t registry_generation = 0;
    std::uint64_t method_generation = 0;
    function_def *method = nullptr;
    std::uint8_t tiny_kind = 0;
    std::uint8_t tiny_param = 0;
    char tiny_op = 0;
    int tiny_field = -1;
    std::uint8_t tiny_return_mode = 0;
    std::uint8_t tiny_return_val_type = 0;
    std::uint8_t tiny_op_count = 0;
    struct tiny_program_op {
        std::uint8_t kind = 0;
        std::uint8_t index = 0;
        long long imm = 0;
    } tiny_ops[24];
};

SKI_THREAD_LOCAL method_fast_cache_entry method_fast_cache[64];

static const char *tiny_method_field_name(const ski::bc::BytecodeIr &ir,
                                          const ski::bc::IndexDesc &desc) {
    if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
        desc.base_index != 0 || desc.fields.size() != 1 ||
        !desc.fields[0] ||
        (!desc.slices.empty() && desc.slices[0]) ||
        desc.const_key == UINT32_MAX ||
        desc.const_key >= ir.consts.size())
        return nullptr;
    const ski::bc::Constant &constant = ir.consts[desc.const_key];
    if (constant.kind != ski::bc::ConstantKind::Value ||
        !constant.value || constant.value->type != T_string)
        return nullptr;
    const char *name =
        ((const struct string_value_t *)constant.value.get())->value;
    return name && name[0] != '_' ? name : nullptr;
}

static uint8_t tiny_method_return_mode(const function_code *code,
                                       uint8_t &val_type) {
    val_type = 0;
    if (!code)
        return 0;
    const std::shared_ptr<const struct type_constraint> &ret =
        code->ret_type;
    if (!ret)
        return 1;
    if (ret->nullable)
        return 0;
    switch (ret->kind) {
        case TYPE_INT: val_type = T_int; return 2;
        case TYPE_FLOAT: val_type = T_float; return 2;
        case TYPE_BOOL: val_type = T_bool; return 2;
        case TYPE_STRING: val_type = T_string; return 2;
        case TYPE_CHAR: val_type = T_char; return 2;
        case TYPE_BYTE: val_type = T_byte; return 2;
        case TYPE_NULL: val_type = T_null; return 2;
        default: return 0;
    }
}

static void classify_tiny_method(method_fast_cache_entry &cache,
                                 function_def *method,
                                 const type_def *owner) {
    cache.tiny_kind = 0;
    cache.tiny_param = 0;
    cache.tiny_op = 0;
    cache.tiny_field = -1;
    cache.tiny_return_mode = 0;
    cache.tiny_return_val_type = 0;
    cache.tiny_op_count = 0;
    if (!method || !method->code || !owner)
        return;
    ski::bc::BytecodeIrPtr body = ski_vm_cached_code_ir(method->code);
    if (!body)
        return;

    const ski::bc::BytecodeIr &ir = *body;
    if (ir.inout_receiver || ir.variadic ||
        ir.is_generator || ir.suppress_inout_capture ||
        (method->code->sl && method->code->sl->inout_receiver) ||
        ir.required_params != ir.nparams || ir.has_closures ||
        ir.uses_defers || ir.uses_handlers || ir.uses_names ||
        !ir.generic_params.empty() || !ir.upvalues.empty() ||
        !ir.param_patterns.empty())
        return;
    const auto &code = ir.code;
    auto op_at = [&](std::size_t index) {
        return static_cast<ski::bc::Op>(code[index].op);
    };
    uint8_t kind = 0;
    uint8_t param = 0;
    char op = 0;
    const char *field_name = nullptr;
    if (code.size() == 2 &&
        op_at(0) == ski::bc::Op::GetIndexBaseCached &&
        op_at(1) == ski::bc::Op::Return) {
        if (code[0].b >= ir.index_ops.size())
            return;
        field_name = tiny_method_field_name(
            ir, ir.index_ops[code[0].b]);
        if (!field_name || ir.nparams != 1)
            return;
        kind = 1;
    } else if (code.size() == 4 &&
               op_at(0) == ski::bc::Op::GetIndexBaseCached &&
               op_at(1) == ski::bc::Op::LoadParam &&
               op_at(2) == ski::bc::Op::Add &&
               op_at(3) == ski::bc::Op::Return) {
        param = static_cast<uint8_t>(code[1].b);
        if (param == 0 || param >= ir.nparams ||
            code[0].b >= ir.index_ops.size() || ir.nparams != 2)
            return;
        field_name = tiny_method_field_name(
            ir, ir.index_ops[code[0].b]);
        if (!field_name)
            return;
        kind = 2;
        op = '+';
    } else {
        /* Fall back to a tiny straight-line int expression program. */
        const struct_def *sdef = static_cast<const struct_def *>(owner);
        if (code.empty() || code.size() > 24)
            return;
        int sp = 0;
        uint8_t count = 0;
        bool program_ok = true;
        for (std::size_t pc = 0; pc < code.size(); ++pc) {
            const ski::bc::Instr &ins = code[pc];
            const ski::bc::Op cop = (ski::bc::Op)ins.op;
            method_fast_cache_entry::tiny_program_op step;
            if (count >= 24) {
                program_ok = false;
                break;
            }
            if (cop == ski::bc::Op::LoadConst) {
                if (ins.b >= ir.consts.size()) {
                    program_ok = false;
                    break;
                }
                const ski::bc::Constant &constant = ir.consts[ins.b];
                if (constant.kind != ski::bc::ConstantKind::Value ||
                    !constant.value || constant.value->type != T_int) {
                    program_ok = false;
                    break;
                }
                step.kind = 1;
                step.imm = ((const struct int_value_t *)
                                constant.value.get())->value;
                ++sp;
            } else if (cop == ski::bc::Op::LoadParam) {
                if (ins.b == 0 || ins.b >= ir.nparams) {
                    program_ok = false;
                    break;
                }
                step.kind = 2;
                step.index = static_cast<std::uint8_t>(ins.b);
                ++sp;
            } else if (cop == ski::bc::Op::GetIndexBaseCached) {
                if (ins.b >= ir.index_ops.size()) {
                    program_ok = false;
                    break;
                }
                const char *fname = tiny_method_field_name(
                    ir, ir.index_ops[ins.b]);
                if (!fname) {
                    program_ok = false;
                    break;
                }
                const int fidx = structtype_field_index(sdef, fname);
                if (fidx < 0 || fidx > 255 ||
                    (std::size_t)fidx >= sdef->fields.size()) {
                    program_ok = false;
                    break;
                }
                step.kind = 3;
                step.index = static_cast<std::uint8_t>(fidx);
                ++sp;
            } else if (cop == ski::bc::Op::Add ||
                       cop == ski::bc::Op::Sub ||
                       cop == ski::bc::Op::Mul ||
                       cop == ski::bc::Op::BitAnd ||
                       cop == ski::bc::Op::BitOr ||
                       cop == ski::bc::Op::BitXor) {
                if (sp < 2) {
                    program_ok = false;
                    break;
                }
                --sp;
                step.kind = cop == ski::bc::Op::Add ? 4
                            : cop == ski::bc::Op::Sub ? 5
                            : cop == ski::bc::Op::Mul ? 6
                            : cop == ski::bc::Op::BitAnd ? 7
                            : cop == ski::bc::Op::BitOr ? 8
                                                     : 9;
            } else if (cop == ski::bc::Op::Return) {
                if (pc + 1 != code.size() || sp < 1) {
                    program_ok = false;
                    break;
                }
                step.kind = 10;
                cache.tiny_ops[count++] = step;
                sp = 0;
                break;
            } else {
                program_ok = false;
                break;
            }
            if (sp > 16) {
                program_ok = false;
                break;
            }
            cache.tiny_ops[count++] = step;
        }
        if (!program_ok || sp != 0 || count == 0 ||
            cache.tiny_ops[count - 1].kind != 10) {
            cache.tiny_op_count = 0;
            return;
        }
        cache.tiny_op_count = count;
        cache.tiny_kind = 6;
        uint8_t return_type = 0;
        cache.tiny_return_mode =
            tiny_method_return_mode(method->code.get(), return_type);
        cache.tiny_return_val_type = return_type;
        return;
    }
    const struct_def *sdef = static_cast<const struct_def *>(owner);
    const int field = structtype_field_index(sdef, field_name);
    if (field < 0 || (std::size_t)field >= sdef->fields.size())
        return;
    cache.tiny_kind = kind;
    cache.tiny_param = param;
    cache.tiny_op = op;
    cache.tiny_field = field;
    uint8_t return_type = 0;
    cache.tiny_return_mode =
        tiny_method_return_mode(method->code.get(), return_type);
    cache.tiny_return_val_type = return_type;
}

static bool tiny_scalar_method_value(const struct value_t *value) {
    if (!value)
        return false;
    switch (value->type) {
        case T_int:
        case T_float:
        case T_bool:
        case T_string:
        case T_char:
        case T_byte:
        case T_null:
            return true;
        default:
            return false;
    }
}

static bool tiny_method_return_ok(const method_fast_cache_entry &cache,
                                  const struct value_t *value) {
    if (!value)
        return false;
    if (cache.tiny_return_mode == 1)
        return tiny_scalar_method_value(value);
    if (cache.tiny_return_mode == 2)
        return value->type == cache.tiny_return_val_type;
    return false;
}

static bool eval_tiny_method_program(const method_fast_cache_entry &cache,
                                     const struct struct_value_t *sv,
                                     struct value_t *const *args,
                                     std::size_t argc,
                                     struct value_t *&out) {
    if (!sv || !sv->payload || cache.tiny_kind != 6)
        return false;
    long long stack[16];
    int sp = 0;
    for (std::uint8_t i = 0; i < cache.tiny_op_count; ++i) {
        const auto &step = cache.tiny_ops[i];
        if (step.kind == 1) {
            if (sp >= 16)
                return false;
            stack[sp++] = step.imm;
        } else if (step.kind == 2) {
            if (sp >= 16 || step.index == 0 || step.index > argc)
                return false;
            struct value_t *arg = args
                                      ? (struct value_t *)args[step.index - 1]
                                      : nullptr;
            if (!arg || arg->type != T_int)
                return false;
            stack[sp++] = ((const struct int_value_t *)arg)->value;
        } else if (step.kind == 3) {
            if (sp >= 16 ||
                (std::size_t)step.index >= sv->payload->fields.size())
                return false;
            struct value_t *field =
                sv->payload->fields[(std::size_t)step.index];
            if (!field || field->type != T_int)
                return false;
            stack[sp++] = ((const struct int_value_t *)field)->value;
        } else if (step.kind >= 4 && step.kind <= 9) {
            if (sp < 2)
                return false;
            const long long right = stack[--sp];
            const long long left = stack[sp - 1];
            long long result = 0;
            if (step.kind == 4) {
                const __int128 v = (__int128)left + right;
                if (v < std::numeric_limits<long long>::min() ||
                    v > std::numeric_limits<long long>::max())
                    return false;
                result = (long long)v;
            } else if (step.kind == 5) {
                const __int128 v = (__int128)left - right;
                if (v < std::numeric_limits<long long>::min() ||
                    v > std::numeric_limits<long long>::max())
                    return false;
                result = (long long)v;
            } else if (step.kind == 6) {
                const __int128 v = (__int128)left * right;
                if (v < std::numeric_limits<long long>::min() ||
                    v > std::numeric_limits<long long>::max())
                    return false;
                result = (long long)v;
            } else if (step.kind == 7) {
                result = left & right;
            } else if (step.kind == 8) {
                result = left | right;
            } else {
                result = left ^ right;
            }
            stack[sp - 1] = result;
        } else if (step.kind == 10) {
            if (sp != 1)
                return false;
            struct value_t *candidate = newintval_fast(stack[0]);
            if (!candidate)
                return false;
            if (!tiny_method_return_ok(cache, candidate)) {
                freeval(candidate);
                return false;
            }
            out = candidate;
            return true;
        } else {
            return false;
        }
    }
    return false;
}

method_fast_cache_entry *lookup_method_fast_cache_entry(
    const type_def *owner, int variant, const char *name,
    std::size_t length) {
    if (!owner || !name || !*name || name[0] == '_')
        return nullptr;
    const std::size_t slot =
        ((reinterpret_cast<std::uintptr_t>(owner) >> 4) ^
         (reinterpret_cast<std::uintptr_t>(name) >> 4)) &
        63u;
    method_fast_cache_entry &cached = method_fast_cache[slot];
    if (cached.owner == owner && cached.variant == variant &&
        cached.name_data == name && cached.name_length == length &&
        cached.registry_generation ==
            structtype_registry_generation() &&
        cached.method_generation == structtype_method_generation() &&
        cached.method && cached.name.size() == length &&
        (cached.name_data == name ||
         std::memcmp(cached.name.data(), name, length) == 0)) {
        return &cached;
    }
    return nullptr;
}

void store_method_fast_cache(const type_def *owner, int variant,
                             const char *name, std::size_t length,
                             function_def *method) {
    if (!owner || !name || !*name || name[0] == '_' || !method)
        return;
    const std::size_t slot =
        ((reinterpret_cast<std::uintptr_t>(owner) >> 4) ^
         (reinterpret_cast<std::uintptr_t>(name) >> 4)) &
        63u;
    method_fast_cache_entry &cached = method_fast_cache[slot];
    cached.owner = owner;
    cached.variant = variant;
    cached.name_data = name;
    cached.name_length = length;
    cached.name.assign(name, length);
    cached.registry_generation = structtype_registry_generation();
    cached.method_generation = structtype_method_generation();
    cached.method = method;
    classify_tiny_method(cached, method, owner);
}

static bool try_tiny_method_cached_entry(
    void *receiver, const char *method_name, std::size_t method_length,
    void **args, long long argc, bool write_back, struct value_t *&out) {
    (void)write_back;
    if (!receiver || !method_name)
        return false;
    struct value_t *receiver_value = (struct value_t *)receiver;
    if (receiver_value->type != T_struct)
        return false;
    struct struct_value_t *sv = (struct struct_value_t *)receiver_value;
    const struct_def *owner = sv->def;
    if (!owner)
        return false;
    method_fast_cache_entry *entry = lookup_method_fast_cache_entry(
        owner, -1, method_name, method_length);
    if (!entry || entry->tiny_kind == 0 || !entry->method ||
        !entry->method->code)
        return false;
    if (entry->method->code->nparams != (int)argc + 1 ||
        entry->method->code->required_params != entry->method->code->nparams)
        return false;
    const int field = entry->tiny_field;
    if (!sv->payload || field < 0 ||
        (std::size_t)field >= sv->payload->fields.size())
        return false;
    struct value_t *field_value = sv->payload->fields[(std::size_t)field];
    if (entry->tiny_kind == 1) {
        if (!tiny_scalar_method_value(field_value) ||
            !tiny_method_return_ok(*entry, field_value))
            return false;
        struct value_t *result = dupval(field_value);
        if (!result)
            return false;
        out = result;
        return true;
    }
    if (entry->tiny_kind == 6) {
        if (eval_tiny_method_program(
                *entry, sv, (struct value_t *const *)args,
                (std::size_t)argc, out))
            return true;
        return false;
    }
    if (entry->tiny_kind == 2 && argc == 1 && entry->tiny_op == '+' &&
        entry->tiny_param == 1) {
        struct value_t *arg = args ? (struct value_t *)args[0] : nullptr;
        if (!field_value || field_value->type != T_int || !arg ||
            arg->type != T_int)
            return false;
        const __int128 sum =
            (__int128)((const int_value_t *)field_value)->value +
            ((const int_value_t *)arg)->value;
        if (sum < std::numeric_limits<long long>::min() ||
            sum > std::numeric_limits<long long>::max())
            return false;
        struct value_t *candidate = newintval_fast((long long)sum);
        if (!candidate)
            return false;
        if (!tiny_method_return_ok(*entry, candidate)) {
            freeval(candidate);
            return false;
        }
        out = candidate;
        return true;
    }
    return false;
}

void *call_method_value_impl_named(void *receiver, const char *method_name,
                                   std::size_t method_length, void **args,
                                   long long argc, bool write_back) {
    if (!receiver || !method_name)
        return nullptr;
    const std::string_view method_view(method_name, method_length);
    struct value_t *receiver_value = (struct value_t *)receiver;
    const type_def *receiver_owner = nullptr;
    int receiver_variant = -1;
    if (receiver_value->type == T_struct) {
        receiver_owner =
            ((struct struct_value_t *)receiver_value)->def;
    } else if (receiver_value->type == T_enum) {
        struct enum_value_t *ev =
            (struct enum_value_t *)receiver_value;
        receiver_owner = ev->def;
        receiver_variant = ev->variant;
    }
    method_fast_cache_entry *fast_entry = lookup_method_fast_cache_entry(
        receiver_owner, receiver_variant, method_name, method_length);
    function_def *fast_method = fast_entry ? fast_entry->method : nullptr;
    /*
     * `&self` methods cannot be turned into a bound method value, so resolve
     * them before the generic member read, exactly like the VM's CallMethod.
     * Only a call followed by StoreBack may acquire a token; otherwise the
     * published token would be consumed by an unrelated later call.
     */
    ski::intrusive_ptr<function_def> inout_method;
    if (!fast_method && write_back && method_name && *method_name &&
        receiver_owner &&
        private_member_access_allowed(method_name,
                                      receiver_owner->package.c_str())) {
        bool has_field = false;
        function_def *method = resolve_direct_struct_method(
            receiver_owner, receiver_variant, method_view, has_field);
        if (method && !aot_method_is_constructor(method) &&
            structtype_method_self_is_inout(method))
            inout_method =
                ski::intrusive_ptr<function_def>::retain(method);
    }
    if (inout_method) {
        /*
         * Mirror the VM's write-back protocol: a value receiver's `&self`
         * call gets a caller-owned token that the following StoreBack
         * consumes.  A wrapper body manages its own token.
         */
        ski::intrusive_ptr<function_def> call_def = inout_method;
        if (!is_ref_value(receiver_value) &&
            !call_def->code->suppress_inout_capture) {
            call_def = ski::make_intrusive<function_def>(*call_def);
            call_def->out_token = inout_token_make(true);
        }
        struct func_value_t function;
        function.type = T_func;
        function.def = call_def;
        std::vector<struct value_t *> call_args;
        call_args.reserve((std::size_t)argc + 1);
        call_args.push_back(dupval(receiver_value));
        for (long long i = 0; i < argc; ++i)
            call_args.push_back(dupval((struct value_t *)args[i]));
        return call_value_args((struct value_t *)&function,
                               std::move(call_args));
    }
    /*
     * Direct struct / enum method dispatch avoids constructing a bound
     * method value and re-reading the receiver member for the common case.
     */
    if (!fast_method && method_name && *method_name && receiver_owner &&
        private_member_access_allowed(method_name,
                                      receiver_owner->package.c_str())) {
        bool has_field = false;
        function_def *method = resolve_direct_struct_method(
            receiver_owner, receiver_variant, method_view, has_field);
        if (!has_field && method &&
            !aot_method_is_constructor(method) &&
            !structtype_method_self_is_inout(method)) {
            store_method_fast_cache(receiver_owner, receiver_variant,
                                    method_name, method_length, method);
            fast_method = method;
        }
    }
    if (fast_method) {
        if (fast_entry && fast_entry->tiny_kind != 0 &&
            receiver_value->type == T_struct &&
            fast_method->code &&
            fast_method->code->nparams == (int)argc + 1 &&
            fast_method->code->required_params ==
                fast_method->code->nparams) {
            const auto kind = fast_entry->tiny_kind;
            bool tiny_ok = false;
            struct value_t *tiny_result = nullptr;
            if (kind == 6) {
                struct struct_value_t *sv =
                    (struct struct_value_t *)receiver_value;
                if (sv->def == receiver_owner &&
                    eval_tiny_method_program(
                        *fast_entry, sv,
                        (struct value_t *const *)args,
                        (std::size_t)argc, tiny_result)) {
                    tiny_ok = true;
                }
            } else if (kind <= 2) {
                struct struct_value_t *sv =
                    (struct struct_value_t *)receiver_value;
                const int field = fast_entry->tiny_field;
                if (sv->def == receiver_owner && sv->payload &&
                    field >= 0 &&
                    (std::size_t)field < sv->payload->fields.size()) {
                    struct value_t *field_value =
                        sv->payload->fields[(std::size_t)field];
                    if (kind == 1) {
                        if (tiny_scalar_method_value(field_value) &&
                            tiny_method_return_ok(*fast_entry,
                                                  field_value)) {
                            tiny_result = dupval(field_value);
                            tiny_ok = tiny_result != nullptr;
                        }
                    } else if (kind == 2 && argc == 1 &&
                               fast_entry->tiny_op == '+' &&
                               fast_entry->tiny_param == 1) {
                        struct value_t *arg = (struct value_t *)args[0];
                        if (field_value && field_value->type == T_int &&
                            arg && arg->type == T_int) {
                            const __int128 sum =
                                (__int128)((const int_value_t *)field_value)
                                    ->value +
                                ((const int_value_t *)arg)->value;
                            if (sum >= std::numeric_limits<long long>::min() &&
                                sum <= std::numeric_limits<long long>::max()) {
                                struct value_t *candidate =
                                    newintval_fast((long long)sum);
                                if (candidate &&
                                    tiny_method_return_ok(*fast_entry,
                                                          candidate)) {
                                    tiny_result = candidate;
                                    tiny_ok = true;
                                } else if (candidate) {
                                    freeval(candidate);
                                }
                            }
                        }
                    }
                }
            }
            if (tiny_ok)
                return tiny_result;
        }
        ski::intrusive_ptr<function_def> method_ref =
            ski::intrusive_ptr<function_def>::retain(fast_method);
        struct value_t *inline_call_args[8];
        std::vector<struct value_t *> heap_call_args;
        const std::size_t total = (std::size_t)argc + 1;
        struct value_t **call_args = inline_call_args;
        if (total > 8) {
            heap_call_args.resize(total);
            call_args = heap_call_args.data();
        }
        call_args[0] = receiver_value;
        for (long long i = 0; i < argc; ++i)
            call_args[(std::size_t)i + 1] =
                (struct value_t *)args[i];
        bool handled = false;
        struct value_t *native_result = try_native_call_def(
            fast_method, call_args, total, nullptr, handled, false);
        if (handled)
            return native_result;
        struct func_value_t function;
        function.type = T_func;
        function.def = method_ref;
        std::vector<struct value_t *> owned_args;
        owned_args.reserve(total);
        owned_args.push_back(dupval(receiver_value));
        for (long long i = 0; i < argc; ++i)
            owned_args.push_back(dupval((struct value_t *)args[i]));
        return call_value_args((struct value_t *)&function,
                               std::move(owned_args));
    }
    /*
     * Builtin container methods are not fields: mirror the VM's CallMethod
     * fallbacks for `iter`, `length` and `size` before the member read.
     */
    if (method_name && argc == 0 &&
        (std::strcmp(method_name, "iter") == 0 ||
         std::strcmp(method_name, "length") == 0 ||
         std::strcmp(method_name, "size") == 0)) {
        int builtin_id = std::strcmp(method_name, "iter") == 0
                             ? builtin_iter_method_id(receiver_value)
                             : builtin_length_method_id(receiver_value);
        if (builtin_id < 0 &&
            std::strcmp(method_name, "iter") != 0 &&
            (receiver_value->type == T_int ||
             receiver_value->type == T_float ||
             receiver_value->type == T_bool ||
             receiver_value->type == T_null))
            builtin_id = B_len;
        if (builtin_id >= 0) {
            struct value_t *builtin = newbuiltinval(builtin_id);
            std::vector<struct value_t *> call_args;
            call_args.push_back(dupval(receiver_value));
            struct value_t *result =
                call_value_args(builtin, std::move(call_args));
            freeval(builtin);
            return result;
        }
    }
    struct string_value_t method_key{};
    method_key.type = T_string;
    method_key.value = const_cast<char *>(method_name);
    struct value_t *callee = ski_vm_read_member_value(
        receiver_value, (struct value_t *)&method_key, true);
    if (!callee)
        return nullptr;
    if (callee->type == T_builtin) {
        /* Builtins only inspect their arguments.  Passing the native stack
         * values directly avoids an extra value wrapper, which matters for
         * in-place operations whose copy-on-write check counts references. */
        struct builtin_value_t *builtin =
            (struct builtin_value_t *)callee;
        struct ski_context *ctx = ski_context_current();
        if (!ctx || !ctx->call_builtin) {
            yyerror("runtime is not initialized");
            freeval(callee);
            return nullptr;
        }
        std::vector<struct value_t *> call_args;
        struct value_t *bound_receiver = nullptr;
        call_args.reserve((std::size_t)argc + (builtin->receiver ? 1 : 0));
        if (builtin->receiver) {
            bound_receiver = dupval(builtin->receiver);
            call_args.push_back(bound_receiver);
        }
        for (long long i = 0; i < argc; ++i)
            call_args.push_back((struct value_t *)args[i]);
        struct value_t *result = nullptr;
        try {
            result = ctx->call_builtin(builtin->functype, call_args);
        } catch (...) {
            freeval(bound_receiver);
            freeval(callee);
            throw;
        }
        freeval(bound_receiver);
        freeval(callee);
        return result;
    }
    std::vector<struct value_t *> owned;
    owned.reserve((std::size_t)argc);
    for (long long i = 0; i < argc; ++i)
        owned.push_back(dupval((struct value_t *)args[i]));
    struct value_t *result =
        call_value_args(callee, std::move(owned));
    freeval(callee);
    return result;
}

void *call_method_value_impl(void *receiver, void *name, void **args,
                             long long argc, bool write_back) {
    if (!receiver || !name)
        return nullptr;
    const char *method_name = name_text(name);
    return call_method_value_impl_named(receiver, method_name,
                                        std::strlen(method_name), args, argc,
                                        write_back);
}

void *call_method_value(void *receiver, void *name, void **args,
                        long long argc) {
    return call_method_value_impl(receiver, name, args, argc, false);
}

void *normalize_error_value(void *value, long long kind) {
    struct value_t *error = normalize_error(
        (struct value_t *)value, kind == 1 ? "recover" : "fail");
    if (kind == 0)
        eval_annotate_error(error);
    return error;
}

void set_location_helper(long long line, long long column) {
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
}

long long native_gc_safepoint() {
    if (runtime_interrupted())
        return 1;
    if (exec_budget_fail())
        return 1;
    gc_safepoint(active_scope_context(), true);
    return 0;
}

void *iter_begin_tracked(void *input, long long two_vars) {
    void *handle = native_iter_begin(input, two_vars);
    if (handle && !g_frame_stack.empty()) {
        ensure_frame_roots(g_frame_stack.back());
        g_frame_stack.back()->iter_handles.push_back(handle);
    }
    return handle;
}

void iter_end_tracked(void *handle) {
    if (!handle)
        return;
    for (auto frame = g_frame_stack.rbegin(); frame != g_frame_stack.rend();
         ++frame) {
        std::vector<void *> &handles = (*frame)->iter_handles;
        auto found = std::find(handles.begin(), handles.end(), handle);
        if (found != handles.end()) {
            handles.erase(found);
            break;
        }
    }
    native_iter_end(handle);
}

void *call_method_value_wb(void *receiver, void *name, void **args,
                           long long argc) {
    return call_method_value_impl(receiver, name, args, argc, true);
}

void *call_method_value_checked_named_impl(
    void *receiver, const char *method_name, std::size_t method_length,
    void **args, long long argc, long long write_back, void **error_out,
    long long line, long long column) {
    if (error_out)
        *error_out = nullptr;
    {
        struct value_t *tiny = nullptr;
        if (try_tiny_method_cached_entry(receiver, method_name,
                                         method_length, args, argc,
                                         write_back != 0, tiny))
            return tiny;
    }
    if (line > 0) {
        g_error_line = (int)line;
        g_error_column = (int)column;
    }
    struct value_t *result = nullptr;
    try {
        result = (struct value_t *)call_method_value_impl_named(
            receiver, method_name, method_length, args, argc,
            write_back != 0);
    } catch (ski::vm::vm_unwind &unwind) {
        if (unwind.kind != UnwindKind::Fail)
            throw;
        if (error_out) {
            *error_out = unwind.value;
            unwind.value = nullptr;
            return nullptr;
        }
        throw;
    }
    eval_context &context = active_eval_context();
    if (context.control == EVAL_CONTROL_FAIL) {
        struct value_t *error = context.control_value;
        context.control_value = nullptr;
        context.control = EVAL_CONTROL_NONE;
        if (error_out) {
            *error_out = error;
            freeval(result);
            return nullptr;
        }
        eval_raise(error);
        freeval(result);
        return nullptr;
    }
    if (!result) {
        struct value_t *error =
            (struct value_t *)take_failure_value();
        if (error_out) {
            *error_out = error;
            return nullptr;
        }
        eval_raise(error);
        return nullptr;
    }
    return result;
}

void *call_method_value_checked(void *receiver, void *name, void **args,
                                long long argc, long long write_back,
                                void **error_out) {
    const char *method_name = name ? name_text(name) : nullptr;
    return call_method_value_checked_named_impl(
        receiver, method_name, method_name ? std::strlen(method_name) : 0,
        args, argc, write_back, error_out, 0, 0);
}

void *call_method_value_checked_named(void *receiver, const char *data,
                                      long long length, void **args,
                                      long long argc, long long write_back,
                                      void **error_out, long long line,
                                      long long column) {
    return call_method_value_checked_named_impl(
        receiver, data, length > 0 ? (std::size_t)length : 0, args, argc,
        write_back, error_out, line, column);
}

void *store_back_place(long long desc_index, void *slot_address,
                       void *value) {
    if (!value)
        return nullptr;
    if (!g_current_ir || !slot_address || desc_index < 0 ||
        (std::size_t)desc_index >= g_current_ir->store_back_descs.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::StoreBackDesc &store =
        g_current_ir->store_back_descs[(std::size_t)desc_index];
    if (!store.index_slots.empty() ||
        store.index_desc >= g_current_ir->index_ops.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::IndexDesc &index =
        g_current_ir->index_ops[store.index_desc];
    if (index.const_key == UINT32_MAX || index.fields.size() != 1 ||
        index.const_key >= g_current_ir->consts.size() ||
        g_current_ir->consts[index.const_key].kind !=
            ski::bc::ConstantKind::Value ||
        !g_current_ir->consts[index.const_key].value) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    struct value_t **storage = (struct value_t **)slot_address;
    struct symbol sym{};
    sym.name = const_cast<char *>(index.base_name.c_str());
    sym.name_len = index.base_name.size();
    sym.val = *storage;
    sym.global_slot = UINT32_MAX;
    type_constraint_set_any(&sym.type);
    const struct value_t *key =
        g_current_ir->consts[index.const_key].value.get();
    struct value_t *result = assign_index_const_symbol(
        &sym, index.base_name.c_str(), key, index.fields[0],
        !index.slices.empty() && index.slices[0], (struct value_t *)value,
        true, nullptr, false);
    *storage = sym.val;
    freeval(result);
    return newnull();
}

void *store_back_place_global(long long desc_index, long long slot,
                              void *name_value, void *value) {
    if (!value)
        return nullptr;
    if (!g_current_ir || desc_index < 0 ||
        (std::size_t)desc_index >= g_current_ir->store_back_descs.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::StoreBackDesc &store =
        g_current_ir->store_back_descs[(std::size_t)desc_index];
    if (!store.index_slots.empty() ||
        store.index_desc >= g_current_ir->index_ops.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::IndexDesc &index =
        g_current_ir->index_ops[store.index_desc];
    if (index.const_key == UINT32_MAX || index.fields.size() != 1 ||
        index.const_key >= g_current_ir->consts.size() ||
        g_current_ir->consts[index.const_key].kind !=
            ski::bc::ConstantKind::Value ||
        !g_current_ir->consts[index.const_key].value) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    struct symbol *sym =
        current_global_symbol(slot, name_text(name_value));
    if (!sym) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const struct value_t *key =
        g_current_ir->consts[index.const_key].value.get();
    struct value_t *result = assign_index_const_symbol(
        sym, index.base_name.c_str(), key, index.fields[0],
        !index.slices.empty() && index.slices[0], (struct value_t *)value,
        true, nullptr, false);
    freeval(result);
    return newnull();
}

void *import_module(long long index, long long slot) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->imports.size())
        return nullptr;
    const ski::bc::ImportDesc &desc =
        g_current_ir->imports[(std::size_t)index];
    ski::import_runtime::request request;
    request.path = desc.path;
    request.base = desc.base;
    request.alias = desc.alias;
    for (const ski::bc::ImportSelectionDesc &selection :
         desc.selections) {
        ski::import_runtime::selection item;
        item.name = selection.name;
        item.alias = selection.alias;
        item.slot = selection.slot == UINT32_MAX
                        ? -1
                        : (std::int32_t)selection.slot;
        request.selections.push_back(std::move(item));
    }
    ski::import_runtime::result resolved;
    if (!ski::import_runtime::prepare(request, package_import, resolved))
        return nullptr;
    struct value_t *import_namespace = resolved.ns;
    native_frame *frame = g_frame_stack.empty()
                              ? nullptr
                              : g_frame_stack.back();
    if (!frame) {
        ski::import_runtime::release(resolved);
        return nullptr;
    }
    if (!resolved.bindings.empty()) {
        for (ski::import_runtime::binding &bound : resolved.bindings) {
            if (bound.slot >= 0 &&
                (std::size_t)bound.slot < frame->slots.size()) {
                frame->slots.reset((std::size_t)bound.slot, bound.value);
                frame_note_root_value(frame, bound.value);
                bound.value = nullptr;
            } else if (isrepeated(bound.name.c_str())) {
                yyerror("import name already exists: %s",
                        bound.name.c_str());
                freeval(bound.value);
                bound.value = nullptr;
                ski::import_runtime::release(resolved);
                return nullptr;
            } else if (!bound.type_only) {
                struct symbol *sym = newsym(bound.name.c_str());
                sym->val = bound.value;
                bound.value = nullptr;
                savesym(sym);
            } else {
                freeval(bound.value);
                bound.value = nullptr;
            }
        }
        ski::import_runtime::register_selection_aliases(resolved);
        ski::import_runtime::release(resolved);
        return newnull();
    }
    const char *name = resolved.package_binding.c_str();
    if (slot != UINT32_MAX && (std::size_t)slot < frame->slots.size()) {
        frame->slots.reset((std::size_t)slot, resolved.ns);
        frame_note_root_value(frame, resolved.ns);
        resolved.ns = nullptr;
    } else if (isrepeated(name)) {
        struct symbol *existing = lookupsym(name);
        const bool same_namespace =
            existing && existing->val && resolved.ns &&
            existing->val->type == T_dict &&
            resolved.ns->type == T_dict &&
            ((struct dict_value_t *)existing->val)->payload ==
                ((struct dict_value_t *)resolved.ns)->payload;
        if (!same_namespace) {
            yyerror("import name already exists: %s", name);
            ski::import_runtime::release(resolved);
            return nullptr;
        }
    } else {
        struct symbol *sym = newsym(name);
        sym->val = resolved.ns;
        resolved.ns = nullptr;
        savesym(sym);
    }
    ski::import_runtime::register_package_alias(request, resolved,
                                                import_namespace);
    ski::import_runtime::release(resolved);
    return newnull();
}

void *declare_package(long long index) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->packages.size())
        return nullptr;
    const ski::bc::PackageDesc &desc =
        g_current_ir->packages[(std::size_t)index];
    if (!desc.body)
        return nullptr;
    if (package_is_loading())
        ski_vm_eval_pushscope();
    else
        ski_vm_eval_push_isolated_scope();
    const std::string saved_package = diag_current_package_name();
    const std::string package_name =
        (saved_package.empty() || saved_package == "main")
            ? desc.name
            : saved_package;
    diag_set_package_name(package_name);
    bool native_handled = false;
    struct value_t *body_ret =
        execute_native_ir(*desc.body, nullptr, 0, true, native_handled);
    if (!native_handled) {
#ifdef SKI_NATIVE_AOT_RUNTIME
        yyerror("native-AOT runtime cannot execute a non-native package body");
        ski_vm_eval_popscope();
        diag_set_package_name(saved_package);
        return nullptr;
#else
        body_ret = ski_vm_execute_ir(*desc.body);
#endif
    }
    const bool invalid_control =
        body_ret && (body_ret->type == T_return ||
                     body_ret->type == T_break ||
                     body_ret->type == T_continue);
    if (invalid_control)
        yyerror("invalid control flow in package %s", desc.name.c_str());
    std::string error;
    struct value_t *ns = package_build_namespace(current_scope().get(), error);
    ski_vm_eval_popscope();
    diag_set_package_name(saved_package);
    freeval(body_ret);
    if (!ns) {
        yyerror("package %s: %s", desc.name.c_str(),
                error.empty() ? "cannot build namespace" : error.c_str());
        return nullptr;
    }
    const bool published = package_publish(desc.name.c_str(), ns, error);
    if (!published) {
        yyerror("package %s: %s", desc.name.c_str(), error.c_str());
        freeval(ns);
        return nullptr;
    }
    return newnull();
}

void bind_func(void *name_value, void *value, long long exported) {
    const char *name = name_text(name_value);
    if (!name || !*name) {
        freeval((struct value_t *)value);
        return;
    }
    if (isrepeated(name)) {
        yyerror("symbol repeated %s", name);
        freeval((struct value_t *)value);
        return;
    }
    struct symbol *sym = newsym(name);
    sym->val = (struct value_t *)value;
    sym->exported = exported != 0;
    savesym(sym);
}

long long check_redefine_name(const char *name) {
    if (isrepeated(name)) {
        yyerror("symbol repeated %s", name ? name : "");
        return 1;
    }
    return 0;
}

long long check_redefine(void *name_value) {
    return check_redefine_name(name_text(name_value));
}

long long check_redefine_named(const char *data, long long length) {
    (void)length;
    return check_redefine_name(data ? data : "");
}

void *define_decl(long long index, void *value, long long has_value,
                  long long exact) {
    if (!g_current_ir || index < 0 ||
        (std::size_t)index >= g_current_ir->decls.size()) {
        freeval((struct value_t *)value);
        return nullptr;
    }
    const ski::bc::DeclDesc &def =
        g_current_ir->decls[(std::size_t)index];
    struct value_t *stored =
        has_value ? (struct value_t *)value
                  : ski_vm_default_value_for_type(&def.type);
    if (!stored) {
        yyerror("variable %s of type %s requires an initializer",
                def.name.c_str(), type_constraint_name(&def.type));
        return nullptr;
    }
    if (isrepeated(def.name.c_str())) {
        yyerror("symbol repeated %s", def.name.c_str());
        freeval(stored);
        return nullptr;
    }
    if (exact) {
        stored = coerce_store_exact(stored);
        if (!stored)
            return nullptr;
    } else if (def.type.kind == TYPE_ANY) {
        stored = coerce_store_unconstrained(stored, NULL);
        if (!stored)
            return nullptr;
    } else {
        if (!validate_type_constraint(&def.type)) {
            freeval(stored);
            return nullptr;
        }
        stored = coerce_store_value(&def.type, NULL, stored);
        if (!stored)
            return nullptr;
        if (!type_constraint_matches(&def.type, stored)) {
            yyerror("variable %s expects %s, got %s", def.name.c_str(),
                    type_constraint_name(&def.type), typename_of(stored));
            freeval(stored);
            return nullptr;
        }
    }
    if (def.is_const)
        value_mark_readonly(stored);
    struct symbol *sym = newsym(def.name.c_str());
    sym->val = stored;
    type_constraint_assign(&sym->type, &def.type);
    if (def.type.kind == TYPE_ANY)
        type_constraint_set_from_ref(&sym->type, stored);
    sym->exported = def.exported;
    sym->is_const = def.is_const;
    savesym(sym);
    return newnull();
}


long long is_type(long long index, void *value) {
    if (!g_current_ir || index < 0 || !value ||
        (std::size_t)index >= g_current_ir->consts.size())
        return 0;
    const struct type_constraint *type =
        g_current_ir->consts[(std::size_t)index].type;
    if (!type)
        return 0;
    struct type_constraint resolved;
    const struct type_constraint *effective =
        runtime_resolve_constraint(type, resolved);
    return type_constraint_matches(effective, (struct value_t *)value, true)
               ? 1
               : 0;
}

void *new_dict(void **items, long long count) {
    struct dict_value_t *dict = newdictval();
    for (long long i = 0; i < count; ++i) {
        struct value_t *key = (struct value_t *)items[i * 2];
        struct value_t *value = (struct value_t *)items[i * 2 + 1];
        if (!dict_key_allowed(key)) {
            yyerror("%s, got %s", dict_key_error(), typename_of(key));
            freeval(key);
            freeval(value);
            for (long long j = i + 1; j < count; ++j) {
                freeval((struct value_t *)items[j * 2]);
                freeval((struct value_t *)items[j * 2 + 1]);
            }
            freeval((struct value_t *)dict);
            return nullptr;
        }
        value_thaw_for_store(key);
        value_thaw_for_store(value);
        const int found = dict_find_index(dict, key);
        if (found >= 0) {
            freeval(dict->payload->items[(std::size_t)found].second);
            dict->payload->items[(std::size_t)found].second = value;
            freeval(key);
        } else {
            dict_append_item_unversioned(dict, key, value);
        }
    }
    if (count)
        dict->payload->items.touch();
    return dict;
}

void initialize_helpers(ski_aot_helpers &helpers) {
    helpers.version = kSkiAotHelpersVersion;
    helpers.make_int = &make_int;
    helpers.int_value = &int_value;
    helpers.binary_op = &binary_op;
    helpers.release_value = &release_value;
    helpers.dup_value = &dup_value;
    helpers.unary_op = &unary_op;
    helpers.compare_values = &compare_values;
    helpers.null_value = &null_value;
    helpers.make_float = &make_float;
    helpers.make_bool = &make_bool;
    helpers.truthy = &truthy_value;
    helpers.call_value = &call_value;
    helpers.get_index = &get_index;
    helpers.new_list = &new_list;
    helpers.new_dict = &new_dict;
    helpers.make_string = &make_string;
    helpers.load_upvalue = &load_upvalue;
    helpers.store_upvalue = &store_upvalue;
    helpers.compound_upvalue = &compound_upvalue;
    helpers.incdec_upvalue = &incdec_upvalue;
    helpers.is_type = &is_type;
    helpers.load_global = &load_global;
    helpers.store_global = &store_global;
    helpers.define_decl = &define_decl;
    helpers.make_builtin = &make_builtin;
    helpers.case_match = &case_match;
    helpers.assign_index_const = &assign_index_const;
    helpers.push_scope = &push_scope;
    helpers.pop_scope = &pop_scope;
    helpers.iter_length = &iter_length;
    helpers.iter_item = &iter_item;
    helpers.iter_fail = &iter_fail;
    helpers.call_spread = &call_spread;
    helpers.frame_new = &frame_new;
    helpers.frame_free = &frame_free;
    helpers.frame_param = &frame_param;
    helpers.frame_set_param = &frame_set_param;
    helpers.frame_slot = &frame_slot;
    helpers.frame_set_slot = &frame_set_slot;
    helpers.frame_clear_slot = &frame_clear_slot;
    helpers.frame_param_address = &frame_param_address;
    helpers.frame_slot_address = &frame_slot_address;
    helpers.defer_push = &defer_push;
    helpers.defer_run_all = &defer_run_all;
    helpers.match_pattern = &match_pattern;
    helpers.pop_all_scopes = &pop_all_scopes;
    helpers.runtime_fail = &runtime_fail;
    helpers.bind_name = &bind_name;
    helpers.handler_push = &handler_push;
    helpers.handler_pop = &handler_pop;
    helpers.handler_clear = &handler_clear;
    helpers.handler_fail = &handler_fail;
    helpers.call_value_checked = &call_value_checked;
    helpers.rethrow_unwind = &rethrow_unwind;
    helpers.make_closure = &make_closure;
    helpers.make_control = &make_control;
    helpers.fiber_yield = &fiber_yield;
    helpers.fiber_yield_control = &fiber_yield_control;
    helpers.list_append_self = &list_append_self;
    helpers.bind_type_args = &bind_type_args;
    helpers.index_write = &index_write;
    helpers.call_spread_method = &call_spread_method;
    helpers.export_name = &export_name;
    helpers.set_inout_target = &set_inout_target;
    helpers.clear_inout_target = &clear_inout_target;
    helpers.global_address = &global_address;
    helpers.upvalue_address = &upvalue_address;
    helpers.set_inout_place = &set_inout_place;
    helpers.clear_inout_place = &clear_inout_place;
    helpers.compound_index_const = &compound_index_const;
    helpers.incdec_index_const = &incdec_index_const;
    helpers.inout_publish = &inout_publish;
    helpers.inout_take = &inout_take;
    helpers.inout_store = &inout_store;
    helpers.declare_struct = &declare_struct;
    helpers.new_construct = &new_construct;
    helpers.declare_enum = &declare_enum;
    helpers.declare_protocol = &declare_protocol;
    helpers.declare_impl = &declare_impl;
    helpers.check_redefine = &check_redefine;
    helpers.bind_func = &bind_func;
    helpers.declare_package = &declare_package;
    helpers.import_module = &import_module;
    helpers.get_field_or_enum = &get_field_or_enum;
    helpers.call_method_value = &call_method_value;
    helpers.call_method_value_wb = &call_method_value_wb;
    helpers.call_value_launch = &call_value_launch;
    helpers.normalize_error_value = &normalize_error_value;
    helpers.param_pattern_fail = &param_pattern_fail;
    helpers.make_char = &make_char;
    helpers.make_byte = &make_byte;
    helpers.call_method_value_checked = &call_method_value_checked;
    helpers.iter_begin = &iter_begin_tracked;
    helpers.iter_next = &native_iter_next;
    helpers.iter_end = &iter_end_tracked;
    helpers.handler_push_flags = &handler_push_flags;
    helpers.take_failure_value = &take_failure_value;
    helpers.call_spread_ex = &call_spread_ex;
    helpers.slot_store = &slot_store;
    helpers.param_store = &param_store;
    helpers.compound_op = &compound_op;
    helpers.increment_op = &increment_op;
    helpers.check_result = &check_result;
    helpers.set_location = &set_location_helper;
    helpers.gc_safepoint = &native_gc_safepoint;
    helpers.frame_roots_push = &frame_roots_push;
    helpers.frame_roots_pop = &frame_roots_pop;
    helpers.make_bytes = &make_bytes;
    helpers.store_back_place = &store_back_place;
    helpers.store_back_place_global = &store_back_place_global;
    helpers.value_kind = &value_kind;
    helpers.float_value = &float_value;
    helpers.bool_value = &bool_value;
    helpers.scalar_int_binary = &scalar_int_binary_op;
    helpers.scalar_float_binary = &scalar_float_binary_op;
    helpers.scalar_int_unary = &scalar_int_unary_op;
    helpers.char_value = &char_value;
    helpers.byte_value = &byte_value;
    helpers.scalar_byte_binary = &scalar_byte_binary_op;
    helpers.scalar_byte_mixed_shift = &scalar_byte_mixed_shift_op;
    helpers.scalar_self_guard = &scalar_self_guard_op;
    helpers.scalar_call_enter = &scalar_call_enter_op;
    helpers.scalar_call_leave = &scalar_call_leave_op;
    helpers.scalar_diag_base = &scalar_diag_base_op;
    helpers.scalar_index_global = &scalar_index_global_op;
    helpers.scalar_receiver_field = &scalar_receiver_field_op;
    helpers.scalar_direct_resolve = &scalar_direct_resolve_op;
    helpers.scalar_direct_guard = &scalar_direct_guard_op;
    helpers.scalar_direct_call_enter = &scalar_direct_call_enter_op;
    helpers.scalar_tail_request = &scalar_tail_request_op;
    helpers.scalar_tail_take_entry = &scalar_tail_take_entry_op;
    helpers.scalar_tail_args = &scalar_tail_args_op;
    helpers.load_global_named = &load_global_named;
    helpers.store_global_named = &store_global_named;
    helpers.check_redefine_named = &check_redefine_named;
    helpers.get_field_named = &get_field_named;
    helpers.call_method_value_checked_named =
        &call_method_value_checked_named;
    helpers.binary_slots = &binary_slots;
    helpers.binary_slot_const = &binary_slot_const;
    helpers.compound_slot = &compound_slot;
    helpers.incdec_slot = &incdec_slot;
    helpers.slot_store_discard = &slot_store_discard;
    helpers.compare_frame_values = &compare_frame_values;
    helpers.get_index_frame_values = &get_index_frame_values;
    helpers.binary_frame_values = &binary_frame_values;
    helpers.boxed_direct_prepare = &boxed_direct_prepare;
    helpers.boxed_direct_call_handle = &boxed_direct_call_handle;
    helpers.boxed_direct_prepare_frame = &boxed_direct_prepare_frame;
    helpers.get_field_hint = &get_field_hint;
    helpers.get_field_frame_hint = &get_field_frame_hint;
    helpers.boxed_direct_call_handle0 = &boxed_direct_call_handle0;
    helpers.boxed_direct_call_handle1 = &boxed_direct_call_handle1;
    helpers.boxed_direct_call_handle2 = &boxed_direct_call_handle2;
    helpers.boxed_direct_call_handle3 = &boxed_direct_call_handle3;
    helpers.fast_frame_init = &fast_frame_init;
    helpers.fast_global_cell = &fast_global_cell;
    helpers.borrow_global_named = &borrow_global_named;
    helpers.borrowed_call_handle0 = &borrowed_call_handle0;
    helpers.borrowed_call_handle1 = &borrowed_call_handle1;
    helpers.borrowed_call_handle2 = &borrowed_call_handle2;
    helpers.borrowed_call_handle3 = &borrowed_call_handle3;
    helpers.borrowed_call_handle = &borrowed_call_handle;
    helpers.get_field_frame_hint_cached = &get_field_frame_hint_cached;
    helpers.fast_field_cache_init = &fast_field_cache_init;
    helpers.store_back_checked = &store_back_checked;
    helpers.new_construct_checked = &new_construct_checked;
    helpers.compound_global_named = &compound_global_named;
    helpers.fast_frame_enter = &fast_frame_enter;
}


#if defined(__linux__) && \
    !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
struct elf_loaded_object {
    void *mapping = nullptr;
    std::size_t mapping_size = 0;
    std::unordered_map<std::string, void *> symbols;
};

bool is_elf_relocatable(const std::string &bytes) {
    if (bytes.size() < sizeof(Elf64_Ehdr))
        return false;
    Elf64_Ehdr header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    return std::memcmp(header.e_ident, ELFMAG, SELFMAG) == 0 &&
           header.e_ident[EI_CLASS] == ELFCLASS64 &&
           header.e_ident[EI_DATA] == ELFDATA2LSB &&
           header.e_type == ET_REL;
}

bool elf_range_ok(std::size_t total, std::uint64_t offset,
                  std::uint64_t size) {
    return offset <= total && size <= total - offset;
}

bool load_elf_relocatable(const std::string &bytes, elf_loaded_object &out,
                          std::string &error) {
    Elf64_Ehdr header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.e_machine != EM_X86_64) {
        error = "native provider object has unsupported ELF machine";
        return false;
    }
    if (header.e_shoff == 0 || header.e_shnum == 0 ||
        header.e_shentsize != sizeof(Elf64_Shdr) ||
        header.e_shstrndx >= header.e_shnum ||
        !elf_range_ok(bytes.size(), header.e_shoff,
                      (std::uint64_t)header.e_shnum * sizeof(Elf64_Shdr))) {
        error = "native provider object has an invalid ELF section table";
        return false;
    }
    const std::size_t section_count = header.e_shnum;
    std::vector<Elf64_Shdr> sections(section_count);
    std::memcpy(sections.data(), bytes.data() + header.e_shoff,
                section_count * sizeof(Elf64_Shdr));

    std::vector<std::uint64_t> section_offset(section_count, 0);
    std::uint64_t cursor = 0;
    for (std::size_t i = 1; i < section_count; ++i) {
        const Elf64_Shdr &section = sections[i];
        if ((section.sh_flags & SHF_ALLOC) == 0 ||
            section.sh_type == SHT_NULL)
            continue;
        std::uint64_t alignment = section.sh_addralign ? section.sh_addralign : 1;
        if ((alignment & (alignment - 1)) != 0) {
            error = "native provider object has an invalid section alignment";
            return false;
        }
        if (cursor > std::numeric_limits<std::uint64_t>::max() - alignment) {
            error = "native provider object is too large";
            return false;
        }
        cursor = (cursor + alignment - 1) & ~(alignment - 1);
        if (cursor > std::numeric_limits<std::uint64_t>::max() - section.sh_size) {
            error = "native provider object is too large";
            return false;
        }
        section_offset[i] = cursor;
        cursor += section.sh_size;
    }
    if (cursor == 0) {
        error = "native provider object has no allocated sections";
        return false;
    }
    if (cursor > std::numeric_limits<std::size_t>::max()) {
        error = "native provider object is too large";
        return false;
    }
    void *mapping = mmap(nullptr, (std::size_t)cursor,
                         PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
        error = std::string("cannot map native provider object: ") +
                std::strerror(errno);
        return false;
    }
    auto drop_mapping = [&]() {
        munmap(mapping, (std::size_t)cursor);
        mapping = nullptr;
    };

    std::vector<unsigned char *> section_base(section_count, nullptr);
    for (std::size_t i = 1; i < section_count; ++i) {
        const Elf64_Shdr &section = sections[i];
        if ((section.sh_flags & SHF_ALLOC) == 0 ||
            section.sh_type == SHT_NULL)
            continue;
        unsigned char *base =
            static_cast<unsigned char *>(mapping) + section_offset[i];
        section_base[i] = base;
        if (section.sh_type == SHT_NOBITS) {
            std::memset(base, 0, (std::size_t)section.sh_size);
            continue;
        }
        if (!elf_range_ok(bytes.size(), section.sh_offset,
                          section.sh_size)) {
            drop_mapping();
            error = "native provider object section is truncated";
            return false;
        }
        if (section.sh_size != 0)
            std::memcpy(base, bytes.data() + section.sh_offset,
                        (std::size_t)section.sh_size);
    }

    std::size_t symtab_index = 0;
    bool found_symtab = false;
    for (std::size_t i = 1; i < section_count; ++i) {
        if (sections[i].sh_type == SHT_SYMTAB) {
            symtab_index = i;
            found_symtab = true;
            break;
        }
    }
    if (!found_symtab) {
        drop_mapping();
        error = "native provider object has no symbol table";
        return false;
    }
    const Elf64_Shdr &symtab_sh = sections[symtab_index];
    if (symtab_sh.sh_entsize != sizeof(Elf64_Sym) ||
        symtab_sh.sh_size % sizeof(Elf64_Sym) != 0 ||
        !elf_range_ok(bytes.size(), symtab_sh.sh_offset,
                      symtab_sh.sh_size)) {
        drop_mapping();
        error = "native provider object has an invalid symbol table";
        return false;
    }
    if (symtab_sh.sh_link >= section_count) {
        drop_mapping();
        error = "native provider object has an invalid string table";
        return false;
    }
    const Elf64_Shdr &strtab_sh = sections[symtab_sh.sh_link];
    if (!elf_range_ok(bytes.size(), strtab_sh.sh_offset,
                      strtab_sh.sh_size)) {
        drop_mapping();
        error = "native provider object has an invalid string table";
        return false;
    }
    const char *strtab = bytes.data() + strtab_sh.sh_offset;
    const std::size_t strtab_size = (std::size_t)strtab_sh.sh_size;
    const std::size_t symbol_count =
        (std::size_t)(symtab_sh.sh_size / sizeof(Elf64_Sym));
    std::vector<Elf64_Sym> symbols(symbol_count);
    std::memcpy(symbols.data(), bytes.data() + symtab_sh.sh_offset,
                (std::size_t)symtab_sh.sh_size);
    std::vector<std::uintptr_t> symbol_address(symbol_count, 0);
    std::unordered_map<std::string, void *> exported;
    for (std::size_t i = 0; i < symbol_count; ++i) {
        const Elf64_Sym &symbol = symbols[i];
        std::string name;
        if (symbol.st_name != 0) {
            if (symbol.st_name >= strtab_size) {
                drop_mapping();
                error = "native provider object has an invalid symbol name";
                return false;
            }
            const char *begin = strtab + symbol.st_name;
            if (std::memchr(begin, '\0', strtab_size - symbol.st_name) == nullptr) {
                drop_mapping();
                error = "native provider object has an invalid symbol name";
                return false;
            }
            name = begin;
        }
        std::uintptr_t address = 0;
        if (symbol.st_shndx == SHN_UNDEF) {
            if ((ELF64_ST_BIND(symbol.st_info) != STB_WEAK) && !name.empty()) {
                void *resolved = dlsym(RTLD_DEFAULT, name.c_str());
                if (!resolved) {
                    drop_mapping();
                    error = "native provider object references undefined symbol " +
                            name;
                    return false;
                }
                address = (std::uintptr_t)resolved;
            }
        } else if (symbol.st_shndx == SHN_ABS) {
            address = (std::uintptr_t)symbol.st_value;
        } else if (symbol.st_shndx == SHN_COMMON) {
            drop_mapping();
            error = "native provider object uses common symbols";
            return false;
        } else if (symbol.st_shndx < section_count &&
                   section_base[symbol.st_shndx]) {
            address = (std::uintptr_t)section_base[symbol.st_shndx] +
                      (std::uintptr_t)symbol.st_value;
        } else {
            drop_mapping();
            error = "native provider object has an invalid symbol section";
            return false;
        }
        symbol_address[i] = address;
        if (!name.empty() && address != 0 &&
            (ELF64_ST_BIND(symbol.st_info) == STB_GLOBAL ||
             ELF64_ST_BIND(symbol.st_info) == STB_WEAK)) {
            exported[name] = (void *)address;
        }
    }

    auto relocate = [&](unsigned char *target, std::uint64_t target_size,
                        const Elf64_Rela &entry,
                        std::uintptr_t symbol,
                        std::string &reloc_error) -> bool {
        const std::uint64_t offset = entry.r_offset;
        const std::uint32_t type = ELF64_R_TYPE(entry.r_info);
        const std::int64_t addend = entry.r_addend;
        auto fits = [&](std::uint64_t width) {
            return offset <= target_size &&
                   width <= target_size - offset;
        };
        unsigned char *place = target + offset;
        const std::uintptr_t place_address = (std::uintptr_t)place;
        switch (type) {
            case R_X86_64_NONE:
                return true;
            case R_X86_64_64: {
                if (!fits(8))
                    return false;
                const std::uint64_t value = (std::uint64_t)((std::int64_t)symbol + addend);
                std::memcpy(place, &value, 8);
                return true;
            }
            case R_X86_64_PC32:
            case R_X86_64_PLT32: {
                if (!fits(4))
                    return false;
                const std::int64_t delta =
                    (std::int64_t)symbol + addend - (std::int64_t)place_address;
                if (delta < std::numeric_limits<std::int32_t>::min() ||
                    delta > std::numeric_limits<std::int32_t>::max())
                    return false;
                const std::int32_t value = (std::int32_t)delta;
                std::memcpy(place, &value, 4);
                return true;
            }
            case R_X86_64_32:
            case R_X86_64_32S: {
                if (!fits(4))
                    return false;
                const std::uint64_t value =
                    (std::uint64_t)((std::int64_t)symbol + addend);
                if (type == R_X86_64_32 && value > std::numeric_limits<std::uint32_t>::max())
                    return false;
                if (type == R_X86_64_32S &&
                    ((std::int64_t)value < std::numeric_limits<std::int32_t>::min() ||
                     (std::int64_t)value > std::numeric_limits<std::int32_t>::max()))
                    return false;
                const std::uint32_t stored = (std::uint32_t)value;
                std::memcpy(place, &stored, 4);
                return true;
            }
            case R_X86_64_PC64: {
                if (!fits(8))
                    return false;
                const std::int64_t delta =
                    (std::int64_t)symbol + addend - (std::int64_t)place_address;
                std::memcpy(place, &delta, 8);
                return true;
            }
            default:
                reloc_error = "unsupported native provider relocation type " +
                              std::to_string(type);
                return false;
        }
    };

    for (std::size_t i = 1; i < section_count; ++i) {
        const Elf64_Shdr &rela_sh = sections[i];
        if (rela_sh.sh_type != SHT_RELA)
            continue;
        if (rela_sh.sh_info >= section_count ||
            !section_base[rela_sh.sh_info])
            continue;
        if (rela_sh.sh_entsize != sizeof(Elf64_Rela) ||
            rela_sh.sh_size % sizeof(Elf64_Rela) != 0 ||
            !elf_range_ok(bytes.size(), rela_sh.sh_offset,
                          rela_sh.sh_size)) {
            drop_mapping();
            error = "native provider object has an invalid relocation table";
            return false;
        }
        const std::size_t rela_count =
            (std::size_t)(rela_sh.sh_size / sizeof(Elf64_Rela));
        std::vector<Elf64_Rela> relocations(rela_count);
        std::memcpy(relocations.data(), bytes.data() + rela_sh.sh_offset,
                    (std::size_t)rela_sh.sh_size);
        const Elf64_Shdr &target_sh = sections[rela_sh.sh_info];
        for (const Elf64_Rela &entry : relocations) {
            const std::size_t symbol_index = (std::size_t)ELF64_R_SYM(entry.r_info);
            if (symbol_index >= symbol_address.size()) {
                drop_mapping();
                error = "native provider object has an invalid relocation symbol";
                return false;
            }
            std::string reloc_error;
            if (!relocate(section_base[rela_sh.sh_info], target_sh.sh_size,
                          entry, symbol_address[symbol_index], reloc_error)) {
                drop_mapping();
                error = reloc_error.empty()
                            ? "native provider object relocation is out of range"
                            : reloc_error;
                return false;
            }
        }
    }

    out.mapping = mapping;
    out.mapping_size = (std::size_t)cursor;
    out.symbols = std::move(exported);
    return true;
}
#endif

} // namespace

native_provider::~native_provider() {
    unload();
}

#if !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
bool native_provider::load(const std::string &path, std::string &error) {
    unload();
    error.clear();
    {
        std::ifstream input(path, std::ios::binary);
        if (input) {
            std::string bytes((std::istreambuf_iterator<char>(input)),
                              std::istreambuf_iterator<char>());
            provider_id_ = ski::ipc::provider_id_from_bytes(bytes);
        }
    }
#ifdef _WIN32
    handle_ = (void *)LoadLibraryA(path.c_str());
    if (!handle_) {
        error = "cannot load native provider: " + path;
        return false;
    }
#else
    handle_ = dlopen(path.c_str(), RTLD_NOW);
    if (!handle_) {
        const char *message = dlerror();
        error = message ? message : "cannot load native provider";
        return false;
    }
#endif
    initialize_helpers(helpers_);

    entries_ = nullptr;
    if (void *symbol = lookup(kSkiAotEntryTableSymbol)) {
        const auto *table = (const ski_aot_entry_table *)symbol;
        if (table->version != kSkiAotEntryTableVersion ||
            table->count > 1000000 ||
            (table->count != 0 && !table->entries)) {
            unload();
            error = "native provider entry table is invalid";
            return false;
        }
        entries_ = table;
    }
    if (!load_manifest_metadata(error))
        return false;
    return true;
}

bool native_provider::load_from_bytes(const std::string &bytes,
                                      std::string &error) {
    error.clear();
    unload();
    provider_id_ = ski::ipc::provider_id_from_bytes(bytes);
#if defined(__linux__)
    if (is_elf_relocatable(bytes)) {
        elf_loaded_object object;
        if (!load_elf_relocatable(bytes, object, error))
            return false;
        object_mapping_ = object.mapping;
        object_mapping_size_ = object.mapping_size;
        object_symbols_ = std::move(object.symbols);
        initialize_helpers(helpers_);
        entries_ = nullptr;
        if (void *symbol = lookup(kSkiAotEntryTableSymbol)) {
            const auto *table = (const ski_aot_entry_table *)symbol;
            if (table->version != kSkiAotEntryTableVersion ||
                table->count > 1000000 ||
                (table->count != 0 && !table->entries)) {
                unload();
                error = "native provider entry table is invalid";
                return false;
            }
            entries_ = table;
        }
        if (!load_manifest_metadata(error))
            return false;
        return true;
    }
#elif defined(__APPLE__)
    if (macho_detail::is_macho_relocatable(bytes)) {
        macho_detail::macho_loaded_object object;
        if (!macho_detail::load_macho_relocatable(bytes, object, error))
            return false;
        object_mapping_ = object.mapping;
        object_mapping_size_ = object.mapping_size;
        object_symbols_ = std::move(object.symbols);
        initialize_helpers(helpers_);
        entries_ = nullptr;
        if (void *symbol = lookup(kSkiAotEntryTableSymbol)) {
            const auto *table = (const ski_aot_entry_table *)symbol;
            if (table->version != kSkiAotEntryTableVersion ||
                table->count > 1000000 ||
                (table->count != 0 && !table->entries)) {
                unload();
                error = "native provider entry table is invalid";
                return false;
            }
            entries_ = table;
        }
        if (!load_manifest_metadata(error))
            return false;
        return true;
    }
#endif
    static std::atomic<std::uint64_t> counter{0};
    std::random_device random;
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() /
        ("ski-native-" + std::to_string(counter.fetch_add(1)) + "-" +
         std::to_string(std::chrono::steady_clock::now()
                            .time_since_epoch()
                            .count()) +
         "-" + std::to_string(random()));
    std::error_code ec;
    std::filesystem::remove_all(directory, ec);
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        error = "cannot create the native provider directory";
        return false;
    }
#if defined(_WIN32)
    const bool is_pe = bytes.size() >= 2 &&
                       static_cast<unsigned char>(bytes[0]) == 'M' &&
                       static_cast<unsigned char>(bytes[1]) == 'Z';
    const std::filesystem::path object = directory / "provider.o";
    const std::filesystem::path file = directory / "provider.dll";
#elif defined(__APPLE__)
    const std::filesystem::path file = directory / "provider.dylib";
#else
    const std::filesystem::path file = directory / "provider.so";
#endif
#if defined(_WIN32)
    {
        const std::filesystem::path &out_path = is_pe ? file : object;
        std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write the native provider";
            std::filesystem::remove_all(directory, ec);
            return false;
        }
        out.write(bytes.data(), (std::streamsize)bytes.size());
    }
    if (!is_pe) {
        // AOT image bytes are a relocatable COFF object; link to a DLL for LoadLibrary.
        const std::string cmd =
            std::string("gcc -shared -o \"") + file.string() + "\" \"" +
            object.string() + "\"";
        int status = -1;
        if (!platform_run_command_status(cmd, {}, status) || status != 0) {
            error = "cannot link native provider object";
            std::filesystem::remove_all(directory, ec);
            return false;
        }
    }
#else
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write the native provider";
            std::filesystem::remove_all(directory, ec);
            return false;
        }
        out.write(bytes.data(), (std::streamsize)bytes.size());
    }
#endif
    if (!load(file.string(), error)) {
        std::filesystem::remove_all(directory, ec);
        return false;
    }
    temporary_root_ = directory.string();
    return true;
}
#else
bool native_provider::load(const std::string &, std::string &error) {
    error = "dynamic native provider loading is unavailable in the "
            "native-AOT runtime";
    return false;
}

bool native_provider::load_from_bytes(const std::string &, std::string &error) {
    error = "dynamic native provider loading is unavailable in the "
            "native-AOT runtime";
    return false;
}
#endif

bool native_provider::attach_static(const ski_aot_entry_table *entries,
                                    const ski_aot_manifest *manifest,
                                    std::string &error) {
    unload();
    error.clear();
    if (!entries || entries->version != kSkiAotEntryTableVersion ||
        entries->count > 1000000 ||
        (entries->count != 0 && !entries->entries)) {
        error = "native provider entry table is invalid";
        return false;
    }
    if (!manifest || manifest->version != kSkiAotManifestVersion ||
        manifest->size == 0 || manifest->size > 64u * 1024u * 1024u ||
        !manifest->data) {
        error = "native provider manifest is invalid";
        return false;
    }
    initialize_helpers(helpers_);
    entries_ = entries;
    if (!load_manifest_bytes(
            std::string_view(reinterpret_cast<const char *>(manifest->data),
                             static_cast<std::size_t>(manifest->size)),
            error)) {
        unload();
        return false;
    }
    return true;
}

static std::string provider_metadata_key(const void *bytes) {
    return std::string(static_cast<const char *>(bytes), 16);
}

static std::string provider_metadata_key(const ski::ipc::CodeId &id) {
    return provider_metadata_key(id.bytes.data());
}

void native_provider::clear_manifest_metadata() {
    metadata_functions_.clear();
    metadata_irs_.clear();
    types_.clear();
}

bool native_provider::find_metadata(const ski::ipc::CodeId &code_id,
                                    native_metadata_function &out) const {
    auto found = metadata_functions_.find(provider_metadata_key(code_id));
    if (found != metadata_functions_.end()) {
        out = found->second;
        return true;
    }
    for (const bundle_component &component : components_) {
        if (component.provider &&
            component.provider->find_metadata(code_id, out))
            return true;
    }
    return false;
}

bool native_provider::find_type(const ski::ipc::CodeId &type_id,
                                ski::ipc::TypeDesc &out) const {
    auto found = types_.find(provider_metadata_key(type_id));
    if (found != types_.end()) {
        out = found->second;
        return true;
    }
    for (const bundle_component &component : components_) {
        if (component.provider &&
            component.provider->find_type(type_id, out))
            return true;
    }
    return false;
}

bool native_provider::load_manifest_metadata(std::string &error) {
    manifest_.clear();
    clear_manifest_metadata();
    void *symbol = lookup(kSkiAotManifestSymbol);
    if (!symbol)
        return true;
    const auto *manifest = (const ski_aot_manifest *)symbol;
    if (manifest->version != kSkiAotManifestVersion ||
        manifest->size == 0 || manifest->size > 64u * 1024u * 1024u ||
        !manifest->data) {
        error = "native provider manifest is invalid";
        return false;
    }
    return load_manifest_bytes(
        std::string_view(reinterpret_cast<const char *>(manifest->data),
                         static_cast<std::size_t>(manifest->size)),
        error);
}

bool native_provider::load_manifest_bytes(std::string_view raw,
                                          std::string &error) {
    manifest_.clear();
    clear_manifest_metadata();
    std::string bytes(raw);
    if (bytes.size() < 20 || bytes.compare(0, 4, "SKAM") != 0) {
        error = "native provider manifest has invalid magic";
        return false;
    }
    transfer_codec::reader in(std::string_view(bytes).substr(4));
    std::uint32_t version = 0;
    std::uint32_t helper_version = 0;
    std::uint32_t table_version = 0;
    std::uint32_t count = 0;
    if (!in.u32(version) || !in.u32(helper_version) ||
        !in.u32(table_version) || !in.u32(count)) {
        error = "native provider manifest is truncated";
        return false;
    }
    if (version != 4u || helper_version != kSkiAotHelpersVersion ||
        table_version != kSkiAotEntryTableVersion) {
        error = "native provider manifest version mismatch";
        return false;
    }
    if (!entries_ || count != entries_->count) {
        error = "native provider manifest entry count mismatch";
        return false;
    }
    std::unordered_set<std::string> entry_keys;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::array<std::uint8_t, 16> code_id{};
        std::uint64_t hash = 0;
        if (!in.need(code_id.size())) {
            error = "native provider manifest is truncated";
            return false;
        }
        std::memcpy(code_id.data(), in.data.data() + in.pos,
                    code_id.size());
        in.pos += code_id.size();
        if (!in.u64(hash)) {
            error = "native provider manifest is truncated";
            return false;
        }
        std::string name;
        if (!in.str(name)) {
            error = "native provider manifest is truncated";
            return false;
        }
        std::uint64_t low = 0;
        std::uint64_t high = 0;
        for (int byte = 0; byte < 8; ++byte) {
            low |= static_cast<std::uint64_t>(code_id[(size_t)byte])
                   << (8 * byte);
            high |= static_cast<std::uint64_t>(code_id[8 + (size_t)byte])
                    << (8 * byte);
        }
        const ski_aot_entry &entry = entries_->entries[i];
        if (entry.code_id_low != low || entry.code_id_high != high ||
            entry.bytecode_ir_hash != hash) {
            error = "native provider manifest entry mismatch";
            return false;
        }
        if (entry.name && name != entry.name) {
            error = "native provider manifest name mismatch";
            return false;
        }
        entry_keys.insert(provider_metadata_key(code_id.data()));
    }

    std::uint32_t metadata_count = 0;
    if (!in.u32(metadata_count)) {
        error = "native provider manifest is truncated";
        return false;
    }
    if (metadata_count > 1000000u) {
        error = "native provider manifest metadata table is too large";
        return false;
    }
    struct raw_metadata {
        std::string key;
        ski::ipc::CodeId id;
        std::string_view blob;
    };
    std::vector<raw_metadata> raw_records;
    raw_records.reserve(metadata_count);
    std::unordered_map<std::string, std::shared_ptr<ski::bc::BytecodeIr>> irs;
    for (std::uint32_t i = 0; i < metadata_count; ++i) {
        ski::ipc::CodeId id;
        if (!in.need(id.bytes.size())) {
            error = "native provider manifest is truncated";
            return false;
        }
        std::memcpy(id.bytes.data(), in.data.data() + in.pos,
                    id.bytes.size());
        in.pos += id.bytes.size();
        std::uint32_t blob_size = 0;
        if (!in.u32(blob_size) || !in.need(blob_size)) {
            error = "native provider manifest metadata is truncated";
            return false;
        }
        const std::string key = provider_metadata_key(id);
        if (irs.count(key)) {
            error = "native provider manifest has duplicate metadata";
            return false;
        }
        auto placeholder = std::make_shared<ski::bc::BytecodeIr>();
        placeholder->native_code_id = id.bytes;
        placeholder->has_native_code_id = true;
        irs.emplace(key, std::move(placeholder));
        raw_metadata record;
        record.key = key;
        record.id = id;
        record.blob = std::string_view(in.data.data() + in.pos, blob_size);
        in.pos += blob_size;
        raw_records.push_back(std::move(record));
    }
    for (const std::string &key : entry_keys) {
        if (!irs.count(key)) {
            error = "native provider manifest entry has no metadata";
            return false;
        }
    }

    std::unordered_map<const function_code *, ski::ipc::CodeId> pending;
    for (const raw_metadata &record : raw_records) {
        ski::bc::codec::bytecode_ir_codec_hooks hooks;
        hooks.read_value =
            [](transfer_codec::reader &reader_value,
               transfer_codec::value_owner &value, int depth,
               std::string &hook_error) {
                return transfer_codec::read_value(reader_value, value, depth,
                                                  hook_error);
            };
        hooks.read_type =
            [](transfer_codec::reader &reader_value,
               transfer_codec::owned_type &type,
               std::string &hook_error) {
                return transfer_codec::read_type_ptr(reader_value, type,
                                                     hook_error);
            };
        hooks.read_type_value =
            [](transfer_codec::reader &reader_value,
               struct type_constraint &type, std::string &hook_error) {
                return transfer_codec::read_type_value(reader_value, type,
                                                       hook_error);
            };
        hooks.read_function =
            [&](transfer_codec::reader &reader_value,
                std::shared_ptr<function_code> &code,
                std::string &hook_error) {
                std::uint8_t marker = 0;
                if (!reader_value.u8(marker)) {
                    hook_error = reader_value.error;
                    return false;
                }
                if (marker == 0) {
                    code.reset();
                    return true;
                }
                if (marker != 1 || !reader_value.need(16)) {
                    hook_error = "invalid manifest function reference";
                    return false;
                }
                ski::ipc::CodeId id;
                std::memcpy(id.bytes.data(),
                            reader_value.data.data() + reader_value.pos, 16);
                reader_value.pos += 16;
                std::shared_ptr<function_code> placeholder(
                    new function_code(), free_function_code);
                pending.emplace(placeholder.get(), id);
                code = std::move(placeholder);
                return true;
            };
        hooks.read_ir_ref =
            [&](transfer_codec::reader &reader_value,
                std::shared_ptr<ski::bc::BytecodeIr> &ir,
                std::string &hook_error) {
                if (!reader_value.need(16)) {
                    hook_error = "truncated manifest BytecodeIr reference";
                    return false;
                }
                ski::ipc::CodeId id;
                std::memcpy(id.bytes.data(),
                            reader_value.data.data() + reader_value.pos, 16);
                reader_value.pos += 16;
                auto found = irs.find(provider_metadata_key(id));
                if (found == irs.end()) {
                    hook_error = "manifest BytecodeIr reference is missing: " +
                                 ski::ipc::code_id_hex(id);
                    return false;
                }
                ir = found->second;
                return true;
            };
        hooks.is_declaration_function =
            [](const ski::bc::BytecodeIr &, const function_code *) {
                return false;
            };
        transfer_codec::reader blob(record.blob);
        std::shared_ptr<ski::bc::BytecodeIr> parsed;
        if (!ski::bc::codec::read_bytecode_ir_metadata(blob, parsed, hooks,
                                                 error))
            return false;
        if (blob.pos != blob.data.size()) {
            error = "native provider manifest BytecodeIr metadata has trailing bytes";
            return false;
        }
        auto target = irs.find(record.key);
        const std::array<std::uint8_t, 16> identity = target->second->native_code_id;
        *target->second = std::move(*parsed);
        target->second->native_code_id = identity;
        target->second->has_native_code_id = true;
    }

    struct raw_function_meta {
        std::vector<std::uint32_t> upvalue_slots;
        std::vector<std::uint8_t> default_present;
        std::vector<ski::ipc::CodeId> default_ids;
        bool has_pattern = false;
        ski::ipc::CodeId pattern_id;
        std::vector<std::uint32_t> pattern_roots;
        std::vector<std::uint8_t> upvalue_used;
        std::vector<std::string> global_names;
    };
    std::unordered_map<std::string, raw_function_meta> raw_functions;
    std::uint32_t function_count = 0;
    if (!in.u32(function_count) || function_count > 1000000u) {
        error = "native provider manifest function table is invalid";
        return false;
    }
    for (std::uint32_t i = 0; i < function_count; ++i) {
        if (!in.need(16)) {
            error = "native provider manifest function table is truncated";
            return false;
        }
        const std::string key = provider_metadata_key(in.data.data() + in.pos);
        in.pos += 16;
        raw_function_meta meta;
        std::uint32_t slot_count = 0;
        if (!in.u32(slot_count) || slot_count > 1024u) {
            error = "native provider manifest upvalue table is invalid";
            return false;
        }
        meta.upvalue_slots.reserve(slot_count);
        for (std::uint32_t j = 0; j < slot_count; ++j) {
            std::uint32_t slot = 0;
            if (!in.u32(slot)) {
                error = "native provider manifest upvalue table is truncated";
                return false;
            }
            meta.upvalue_slots.push_back(slot);
        }
        std::uint32_t default_count = 0;
        if (!in.u32(default_count) || default_count > 1024u) {
            error = "native provider manifest default table is invalid";
            return false;
        }
        meta.default_present.reserve(default_count);
        meta.default_ids.reserve(default_count);
        for (std::uint32_t j = 0; j < default_count; ++j) {
            std::uint8_t present = 0;
            if (!in.u8(present) || present > 1) {
                error = "native provider manifest default table is invalid";
                return false;
            }
            meta.default_present.push_back(present);
            ski::ipc::CodeId id;
            if (present) {
                if (!in.need(16)) {
                    error = "native provider manifest default id is truncated";
                    return false;
                }
                std::memcpy(id.bytes.data(), in.data.data() + in.pos, 16);
                in.pos += 16;
            }
            meta.default_ids.push_back(id);
        }
        std::uint8_t has_pattern = 0;
        if (!in.u8(has_pattern) || has_pattern > 1) {
            error = "native provider manifest pattern flag is invalid";
            return false;
        }
        meta.has_pattern = has_pattern != 0;
        if (meta.has_pattern) {
            if (!in.need(16)) {
                error = "native provider manifest pattern id is truncated";
                return false;
            }
            std::memcpy(meta.pattern_id.bytes.data(),
                        in.data.data() + in.pos, 16);
            in.pos += 16;
        }
        std::uint32_t root_count = 0;
        if (!in.u32(root_count) || root_count > 1024u) {
            error = "native provider manifest pattern table is invalid";
            return false;
        }
        for (std::uint32_t j = 0; j < root_count; ++j) {
            std::uint32_t root = 0;
            if (!in.u32(root)) {
                error = "native provider manifest pattern table is truncated";
                return false;
            }
            meta.pattern_roots.push_back(root);
        }
        std::uint32_t used_count = 0;
        if (!in.u32(used_count) || used_count > 1024u) {
            error = "native provider manifest upvalue use table is invalid";
            return false;
        }
        meta.upvalue_used.reserve(used_count);
        for (std::uint32_t j = 0; j < used_count; ++j) {
            std::uint8_t used = 0;
            if (!in.u8(used) || used > 1) {
                error = "native provider manifest upvalue use byte is invalid";
                return false;
            }
            meta.upvalue_used.push_back(used);
        }
        std::uint32_t global_count = 0;
        if (!in.u32(global_count) || global_count > 1024u) {
            error = "native provider manifest global use table is invalid";
            return false;
        }
        meta.global_names.reserve(global_count);
        for (std::uint32_t j = 0; j < global_count; ++j) {
            std::string name;
            if (!in.str(name)) {
                error = "native provider manifest global name is truncated";
                return false;
            }
            meta.global_names.push_back(std::move(name));
        }
        raw_functions.emplace(key, std::move(meta));
    }

    std::uint32_t type_count = 0;
    if (!in.u32(type_count) || type_count > 1000000u) {
        error = "native provider manifest type table is invalid";
        return false;
    }
    std::vector<ski::ipc::TypeDesc> parsed_types;
    parsed_types.reserve(type_count);
    auto read_type_fields =
        [&](std::vector<ski::ipc::TypeFieldDesc> &fields) -> bool {
        std::uint32_t field_count = 0;
        if (!in.u32(field_count) || field_count > 1000000u) {
            error = "native provider manifest type field table is invalid";
            return false;
        }
        fields.reserve(field_count);
        for (std::uint32_t i = 0; i < field_count; ++i) {
            ski::ipc::TypeFieldDesc field;
            if (!in.str(field.name)) {
                error = "native provider manifest type field is truncated";
                return false;
            }
            std::string type_error;
            if (!transfer_codec::read_type_ptr(in, field.type,
                                               type_error)) {
                error = "native provider manifest type field type is invalid: " +
                        (type_error.empty() ? in.error : type_error);
                return false;
            }
            std::uint8_t flags = 0;
            if (!in.u8(flags) || (flags & ~0x0Fu) != 0) {
                error = "native provider manifest type field flags are invalid";
                return false;
            }
            field.has_default = (flags & (1u << 0)) != 0;
            field.implicit_default = (flags & (1u << 1)) != 0;
            field.type_omitted = (flags & (1u << 2)) != 0;
            field.has_default_function = (flags & (1u << 3)) != 0;
            if (field.has_default_function) {
                if (!in.need(16)) {
                    error = "native provider manifest type field default is truncated";
                    return false;
                }
                std::memcpy(
                    field.default_function.code.code_id.bytes.data(),
                    in.data.data() + in.pos, 16);
                in.pos += 16;
            }
            fields.push_back(std::move(field));
        }
        return true;
    };
    for (std::uint32_t i = 0; i < type_count; ++i) {
        ski::ipc::TypeDesc type;
        if (!in.need(16)) {
            error = "native provider manifest type table is truncated";
            return false;
        }
        std::memcpy(type.type_id.bytes.data(), in.data.data() + in.pos, 16);
        in.pos += 16;
        std::uint8_t is_enum = 0;
        std::uint8_t exported = 0;
        if (!in.u8(is_enum) || is_enum > 1 ||
            !in.str(type.source) || !in.str(type.package) ||
            !in.str(type.module) || !in.str(type.name) ||
            !in.u8(exported) || exported > 1) {
            error = "native provider manifest type descriptor is invalid";
            return false;
        }
        type.is_enum = is_enum != 0;
        type.kind = type.is_enum
                        ? ski::ipc::TypeDescKind::InlineEnum
                        : ski::ipc::TypeDescKind::InlineStruct;
        type.exported = exported != 0;
        for (std::vector<std::string> *list :
             {&type.generic_params, &type.generic_defaults,
              &type.generic_constraints}) {
            std::uint32_t item_count = 0;
            if (!in.u32(item_count) || item_count > 1024u) {
                error = "native provider manifest type generic table is invalid";
                return false;
            }
            list->reserve(item_count);
            for (std::uint32_t j = 0; j < item_count; ++j) {
                std::string value;
                if (!in.str(value)) {
                    error = "native provider manifest type generic string is truncated";
                    return false;
                }
                list->push_back(std::move(value));
            }
        }
        if (!read_type_fields(type.fields))
            return false;
        std::uint32_t variant_count = 0;
        if (!in.u32(variant_count) || variant_count > 1000000u) {
            error = "native provider manifest type variant table is invalid";
            return false;
        }
        type.variants.reserve(variant_count);
        for (std::uint32_t v = 0; v < variant_count; ++v) {
            ski::ipc::TypeVariantDesc variant;
            if (!in.str(variant.name) ||
                !read_type_fields(variant.fields)) {
                if (error.empty())
                    error = "native provider manifest type variant is truncated";
                return false;
            }
            type.variants.push_back(std::move(variant));
        }
        std::uint32_t method_count = 0;
        if (!in.u32(method_count) || method_count > 1000000u) {
            error = "native provider manifest type method table is invalid";
            return false;
        }
        type.methods.reserve(method_count);
        for (std::uint32_t m = 0; m < method_count; ++m) {
            ski::ipc::TypeMethodDesc method;
            if (!in.str(method.name) || !in.need(16)) {
                error = "native provider manifest type method is truncated";
                return false;
            }
            std::memcpy(method.function.code.code_id.bytes.data(),
                        in.data.data() + in.pos, 16);
            in.pos += 16;
            type.methods.push_back(std::move(method));
        }
        parsed_types.push_back(std::move(type));
    }
    if (in.pos != std::string_view(bytes).size() - 4) {
        error = "native provider manifest has trailing bytes";
        return false;
    }

    metadata_irs_ = std::move(irs);
    metadata_functions_.reserve(metadata_irs_.size());
    for (const auto &item : metadata_irs_) {
        native_metadata_function meta;
        meta.name = item.second->name;
        meta.ir = item.second;
        item.second->native_metadata_present = true;
        auto found_meta = raw_functions.find(item.first);
        if (found_meta != raw_functions.end()) {
            const raw_function_meta &raw = found_meta->second;
            item.second->native_upvalue_used = raw.upvalue_used;
            item.second->native_global_names = raw.global_names;
            meta.upvalue_slots = raw.upvalue_slots;
            meta.defaults.reserve(raw.default_present.size());
            for (std::size_t i = 0; i < raw.default_present.size(); ++i) {
                if (!raw.default_present[i]) {
                    meta.defaults.push_back(nullptr);
                    continue;
                }
                auto ir = metadata_irs_.find(
                    provider_metadata_key(raw.default_ids[i]));
                if (ir == metadata_irs_.end()) {
                    error = "native provider manifest default metadata is missing";
                    clear_manifest_metadata();
                    return false;
                }
                meta.defaults.push_back(ir->second);
            }
            if (raw.has_pattern) {
                auto pattern = metadata_irs_.find(
                    provider_metadata_key(raw.pattern_id));
                if (pattern == metadata_irs_.end()) {
                    error = "native provider manifest pattern metadata is missing";
                    clear_manifest_metadata();
                    return false;
                }
                meta.pattern_ir = pattern->second;
                meta.pattern_roots = raw.pattern_roots;
            }
        }
        metadata_functions_.emplace(item.first, std::move(meta));
    }

    std::unordered_set<std::string> seen_type_ids;
    auto bind_type_function = [&](ski::ipc::FunctionRef &ref,
                                  const char *what) -> bool {
        const std::string key = provider_metadata_key(ref.code.code_id);
        auto found = metadata_functions_.find(key);
        if (found == metadata_functions_.end()) {
            error = std::string("native provider manifest type ") + what +
                    " metadata is missing: " +
                    ski::ipc::code_id_hex(ref.code.code_id);
            return false;
        }
        if (!find_code(ref.code.code_id)) {
            error = std::string("native provider manifest type ") + what +
                    " entry is missing: " +
                    ski::ipc::code_id_hex(ref.code.code_id);
            return false;
        }
        ref.code.provider_index = 0;
        ref.captures.clear();
        ref.upvalue_names.clear();
        if (found->second.ir)
            ref.upvalue_names = found->second.ir->upvalues;
        return true;
    };
    for (ski::ipc::TypeDesc &type : parsed_types) {
        const std::string key = provider_metadata_key(type.type_id);
        if (!seen_type_ids.insert(key).second) {
            error = "native provider manifest has duplicate type id: " +
                    ski::ipc::code_id_hex(type.type_id);
            clear_manifest_metadata();
            return false;
        }
        for (ski::ipc::TypeFieldDesc &field : type.fields) {
            if (field.has_default_function &&
                !bind_type_function(field.default_function,
                                    "field default")) {
                clear_manifest_metadata();
                return false;
            }
        }
        for (ski::ipc::TypeVariantDesc &variant : type.variants) {
            for (ski::ipc::TypeFieldDesc &field : variant.fields) {
                if (field.has_default_function &&
                    !bind_type_function(field.default_function,
                                        "variant field default")) {
                    clear_manifest_metadata();
                    return false;
                }
            }
        }
        for (ski::ipc::TypeMethodDesc &method : type.methods) {
            if (!bind_type_function(method.function, "method")) {
                clear_manifest_metadata();
                return false;
            }
        }
        const ski::ipc::CodeId expected = ski::ipc::type_id_from_desc(type);
        if (expected != type.type_id) {
            error = "native provider manifest type id mismatch: " +
                    ski::ipc::code_id_hex(type.type_id);
            clear_manifest_metadata();
            return false;
        }
        types_.emplace(key, std::move(type));
    }

    std::unordered_map<std::string, std::shared_ptr<function_code>> resolved;
    auto resolve_code =
        [&](const ski::ipc::CodeId &id,
            std::shared_ptr<function_code> &out) -> bool {
            const std::string key = provider_metadata_key(id);
            auto cached = resolved.find(key);
            if (cached != resolved.end()) {
                out = cached->second;
                return true;
            }
            auto found = metadata_functions_.find(key);
            if (found == metadata_functions_.end()) {
                error = "native provider manifest function metadata is missing: " +
                        ski::ipc::code_id_hex(id);
                return false;
            }
            const native_metadata_function &meta = found->second;
            thread_transfer_function payload;
            payload.name = meta.ir ? meta.ir->name : meta.name;
            payload.ir = meta.ir;
            payload.defaults = meta.defaults;
            payload.pattern_ir = meta.pattern_ir;
            payload.pattern_roots = meta.pattern_roots;
            payload.upvalue_slots = meta.upvalue_slots;
            std::string resolve_error;
            std::shared_ptr<function_code> code =
                ski_vm_make_transferred_function_code(payload, resolve_error);
            if (!code) {
                error = "cannot materialize native function metadata: " +
                        resolve_error;
                return false;
            }
            resolved.emplace(key, code);
            out = std::move(code);
            return true;
        };
    auto replace_code = [&](std::shared_ptr<function_code> &slot) -> bool {
        if (!slot)
            return true;
        auto found = pending.find(slot.get());
        if (found == pending.end())
            return true;
        std::shared_ptr<function_code> code;
        if (!resolve_code(found->second, code))
            return false;
        slot = std::move(code);
        return true;
    };
    for (auto &item : metadata_irs_) {
        ski::bc::BytecodeIr &ir = *item.second;
        for (ski::bc::Constant &constant : ir.consts) {
            if (constant.kind == ski::bc::ConstantKind::Function &&
                !replace_code(constant.function))
                return false;
        }
        for (ski::bc::StructDeclMeta &decl : ir.struct_decls) {
            for (ski::bc::DeclFieldMeta &field : decl.fields) {
                if (!replace_code(field.default_code))
                    return false;
            }
        }
        for (ski::bc::EnumDeclMeta &decl : ir.enum_decls) {
            for (ski::bc::EnumVariantMeta &variant : decl.variants) {
                for (ski::bc::DeclFieldMeta &field : variant.fields) {
                    if (!replace_code(field.default_code))
                        return false;
                }
            }
        }
        for (ski::bc::ProtocolDeclMeta &decl : ir.protocol_decls) {
            for (ski::bc::ProtocolMethodMeta &method : decl.methods) {
                if (!replace_code(method.code))
                    return false;
            }
        }
        for (ski::bc::ImplDeclMeta &decl : ir.impl_decls) {
            for (ski::bc::DeclMethodMeta &method : decl.methods) {
                if (!replace_code(method.code))
                    return false;
            }
        }
    }

    manifest_ = std::move(bytes);
    provider_id_ = ski::ipc::provider_id_from_bytes(manifest_);
    return true;
}

void native_provider::unload() {
#if !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
    if (handle_) {
#ifdef _WIN32
        FreeLibrary((HMODULE)handle_);
#else
        dlclose(handle_);
#endif
        handle_ = nullptr;
    }
#if defined(__linux__) || defined(__APPLE__)
    if (object_mapping_) {
        munmap(object_mapping_, object_mapping_size_);
        object_mapping_ = nullptr;
        object_mapping_size_ = 0;
    }
#endif
    object_symbols_.clear();
#endif
    components_.clear();
    helpers_ = ski_aot_helpers{};
    entries_ = nullptr;
    provider_id_ = ski::ipc::ProviderId{};
    manifest_.clear();
    clear_manifest_metadata();
#if !(defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED))
    if (!temporary_root_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(temporary_root_, ec);
        temporary_root_.clear();
    }
#endif
}

void native_provider::add_borrowed_component(native_provider *provider,
                                            const ski::ipc::ProviderId &id) {
    if (!provider)
        return;
    if (components_.empty()) {
        if (helpers_.version == 0)
            helpers_ = *provider->helpers();
        provider_id_ = id;
    }
    bundle_component component;
    component.provider = provider;
    component.id = id;
    components_.push_back(std::move(component));
}

void native_provider::add_owned_component(
    std::unique_ptr<native_provider> provider,
    const ski::ipc::ProviderId &id) {
    if (!provider)
        return;
    native_provider *raw = provider.get();
    if (components_.empty()) {
        if (helpers_.version == 0)
            helpers_ = *provider->helpers();
        provider_id_ = id;
    }
    bundle_component component;
    component.provider = raw;
    component.owned = std::move(provider);
    component.id = id;
    components_.push_back(std::move(component));
}

std::size_t native_provider::provider_count() const {
    return components_.empty() ? 1u : components_.size();
}

const ski::ipc::ProviderId &native_provider::component_provider_id(
    std::size_t index) const {
    static const ski::ipc::ProviderId zero{};
    if (components_.empty())
        return index == 0 ? provider_id_ : zero;
    if (index >= components_.size())
        return zero;
    return components_[index].id;
}

const ski_aot_entry *native_provider::find_code_at(
    std::size_t index, const ski::ipc::CodeId &code_id) const {
    if (components_.empty())
        return index == 0 ? find_code(code_id) : nullptr;
    if (index >= components_.size() || !components_[index].provider)
        return nullptr;
    native_provider *child = components_[index].provider;
    return child->components_.empty()
               ? child->find_code(code_id)
               : child->find_code_at(0, code_id);
}

bool native_provider::find_metadata_at(
    std::size_t index, const ski::ipc::CodeId &code_id,
    native_metadata_function &out) const {
    if (components_.empty())
        return index == 0 && find_metadata(code_id, out);
    if (index >= components_.size() || !components_[index].provider)
        return false;
    return components_[index].provider->find_metadata(code_id, out);
}

bool native_provider::find_type_at(
    std::size_t index, const ski::ipc::CodeId &type_id,
    ski::ipc::TypeDesc &out) const {
    if (components_.empty())
        return index == 0 && find_type(type_id, out);
    if (index >= components_.size() || !components_[index].provider)
        return false;
    return components_[index].provider->find_type(type_id, out);
}

const ski_aot_entry *native_provider::find(
    std::uint64_t bytecode_ir_hash) const {
    if (!entries_ && components_.empty())
        return nullptr;
    if (entries_) {
        for (std::uint64_t i = 0; i < entries_->count; ++i) {
            const ski_aot_entry &entry = entries_->entries[i];
            if (entry.bytecode_ir_hash == bytecode_ir_hash && entry.entry)
                return &entry;
        }
    }
    for (const bundle_component &component : components_) {
        if (component.provider) {
            if (const ski_aot_entry *entry =
                    component.provider->find(bytecode_ir_hash))
                return entry;
        }
    }
    return nullptr;
}

const ski_aot_entry *native_provider::find_code(
    const ski::ipc::CodeId &code_id) const {
    if (!entries_ && !components_.empty()) {
        for (const bundle_component &component : components_) {
            if (!component.provider)
                continue;
            if (const ski_aot_entry *entry =
                    component.provider->find_code(code_id))
                return entry;
        }
        return nullptr;
    }
    if (!entries_)
        return nullptr;
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    for (int byte = 0; byte < 8; ++byte) {
        low |= static_cast<std::uint64_t>(code_id.bytes[(size_t)byte])
               << (8 * byte);
        high |= static_cast<std::uint64_t>(code_id.bytes[8 + (size_t)byte])
                << (8 * byte);
    }
    for (std::uint64_t i = 0; i < entries_->count; ++i) {
        const ski_aot_entry &entry = entries_->entries[i];
        if (entry.entry && entry.code_id_low == low &&
            entry.code_id_high == high)
            return &entry;
    }
    return nullptr;
}

void *native_provider::lookup(const std::string &name) const {
#if defined(SKI_NATIVE_AOT_RUNTIME) && defined(SKI_ENGINE_EMBEDDED)
    (void)name;
    return nullptr;
#else
    if (handle_) {
#ifdef _WIN32
        return (void *)GetProcAddress((HMODULE)handle_, name.c_str());
#else
        return dlsym(handle_, name.c_str());
#endif
    }
    auto found = object_symbols_.find(name);
    return found == object_symbols_.end() ? nullptr : found->second;
#endif
}

static struct value_t *try_native_call_def(
    function_def *def, struct value_t *const *args, std::size_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args,
    bool &handled, bool allow_generator) {
    handled = false;
    native_provider *provider = active_native_provider();
    if (!provider || !def || !def->code)
        return nullptr;
    function_code *code = def->code.get();
    if (code->is_generator && !allow_generator)
        return nullptr;
    if (code->variadic) {
        /* The rest parameter is filled from the trailing arguments below;
         * fixed parameters with defaults still take the VM path. */
        if ((int)argc < (int)code->nparams)
            return nullptr;
    } else if ((int)argc != code->nparams) {
        return nullptr;
    }
    std::vector<std::shared_ptr<const struct type_constraint>> inferred;
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *effective_type_args = type_args;
    if (!code->generic_params.empty() &&
        (!type_args || type_args->size() < code->generic_params.size())) {
        ski::typecheck::TypeBindings bindings;
        int index = 0;
        for (struct symlist *sl = code->sl;
             sl && index < code->nparams && (std::size_t)index < argc;
             sl = sl->next, ++index) {
            if (!sl->type)
                continue;
            const ski::typecheck::TypeNode *actual =
                ski::typecheck::detail::value_static_type(args[index]);
            const ski::typecheck::TypeNode *pattern =
                ski::typecheck::type_from_constraint(sl->type);
            if (actual && pattern)
                ski::typecheck::detail::bind_type(actual, pattern, bindings);
        }
        inferred.reserve(code->generic_params.size());
        for (const std::string &name : code->generic_params) {
            auto found = bindings.find(name);
            const ski::typecheck::TypeNode *node =
                found == bindings.end() ? ski::typecheck::type_any()
                                        : found->second;
            struct type_constraint *raw =
                ski::typecheck::type_constraint_from_node(node);
            if (!raw)
                raw = new_type_constraint(TYPE_ANY);
            inferred.push_back(std::shared_ptr<const struct type_constraint>(
                raw, [](const struct type_constraint *item) {
                    free_type_constraint(
                        const_cast<struct type_constraint *>(item));
                }));
        }
        effective_type_args = &inferred;
    }
    const std::size_t cache_slot = pointer_cache_slot(code, 127u);
    native_call_cache_entry &cached = native_call_cache[cache_slot];
    const ski::bc::BytecodeIr *ir = nullptr;
    const ski_aot_entry *entry = nullptr;
    const std::string *canonical_package = nullptr;
    const std::string *canonical_source = nullptr;
    if (cached.code == code && cached.lifetime_id == code->lifetime_id &&
        cached.provider == provider) {
        ir = cached.ir;
        entry = cached.entry;
        canonical_package = cached.interned_package;
        canonical_source = cached.interned_source;
    } else {
        ir = ski_vm_cached_code_ir_raw(code);
        if (!ir)
            return nullptr;
        entry = find_bytecode_ir_entry(provider, *ir);
        if (!entry || !entry->entry)
            return nullptr;
        canonical_package =
            code->package.empty() ? nullptr
                                  : interned_package_for_code(code);
        canonical_source =
            code->source.empty() ? nullptr : interned_source_for_code(code);
        cached.code = code;
        cached.lifetime_id = code->lifetime_id;
        cached.provider = provider;
        cached.ir = ir;
        cached.entry = entry;
        cached.interned_package = canonical_package;
        cached.interned_source = canonical_source;
    }
    if (ir->inout_receiver && g_inout_targets.empty() &&
        g_inout_places.empty() && !def->out_token &&
        !(argc > 0 && args[0] && is_ref_like_value(args[0])))
        return nullptr;
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    entry_type native = (entry_type)entry->entry;
    static const bool aot_debug_enabled = [] {
        const char *value = std::getenv("SKI_AOT_DEBUG");
        return value && *value;
    }();
    if (aot_debug_enabled)
        std::fprintf(stderr, "[aot] native %s\n",
                     entry->name ? entry->name : "?");

    note_native_call();
    handled = true;
    aot_native_call_scope scope(ir, def, code, canonical_package,
                                canonical_source);
    diag_runtime_state *hot_diag = hot_diag_state();
    if (!hot_diag->interned_current_source_valid) {
        hot_diag->interned_current_source = diag_intern_source(
            hot_diag->source_name);
        hot_diag->interned_current_source_valid = true;
    }
    const std::string *caller_source = hot_diag->interned_current_source;
    int frame_line = g_error_line;
    int frame_column = g_error_column;
    if (frame_line <= 0 && code->def_line > 0) {
        frame_line = code->def_line;
        frame_column = code->def_column;
    }
    const char *frame_name =
        code->name.empty() ? "<anonymous>" : code->name.c_str();
    struct native_diag_frame {
        bool pushed = false;
        diag_call_stack *stack = nullptr;
        ~native_diag_frame() {
            if (pushed)
                stack->pop_back_inline();
        }
    } diag_frame;
    diag_frame.stack = &hot_diag->call_stack;
    if (diag_frame.stack->size() < 64) {
        diag_frame.stack->push_back_inline(
            {frame_name, caller_source, frame_line, frame_column});
        diag_frame.pushed = true;
    }
    struct type_env_fast_guard {
        bool active = false;
        ~type_env_fast_guard() {
            if (active)
                type_env_pop();
        }
    } type_env;
    if (!code->generic_params.empty() || code->is_method ||
        !def->type_env.empty() ||
        !active_eval_context().type_envs.empty()) {
        type_env.active = type_env_push(
            code->is_method && argc > 0 ? args[0] : nullptr, code,
            effective_type_args && !effective_type_args->empty()
                ? effective_type_args
                : nullptr,
            &def->type_env);
    }
    auto simple_param_matches = [](const struct type_constraint *type,
                                   const struct value_t *value) {
        if (!type)
            return true;
        if (type->nullable || !value)
            return false;
        switch (type->kind) {
            case TYPE_ANY: return true;
            case TYPE_INT: return value->type == T_int;
            case TYPE_FLOAT: return value->type == T_float;
            case TYPE_BOOL: return value->type == T_bool;
            case TYPE_CHAR: return value->type == T_char;
            case TYPE_BYTE: return value->type == T_byte;
            case TYPE_STRING: return value->type == T_string;
            case TYPE_BYTES: return value->type == T_bytes;
            case TYPE_LIST: return value->type == T_list;
            case TYPE_DICT: return value->type == T_dict;
            case TYPE_SET: return value->type == T_set;
            case TYPE_DEQUE: return value->type == T_deque;
            case TYPE_HEAP: return value->type == T_heap;
            case TYPE_TENSOR: return value->type == T_tensor;
            case TYPE_FUNCTION: return value->type == T_func;
            case TYPE_BUILTIN: return value->type == T_builtin;
            case TYPE_RESULT: return value->type == T_result;
            case TYPE_ERROR: return value->type == T_error;
            case TYPE_NULL: return value->type == T_null;
            case TYPE_NUMBER:
                return value->type == T_int || value->type == T_float;
            case TYPE_CALLABLE:
                return value->type == T_func || value->type == T_builtin ||
                       value->type == T_method || value->type == T_native;
            case TYPE_USERDATA: return value->type == T_userdata;
            case TYPE_NAMED: {
                if (type->detail || !type->name)
                    return false;
                const char *source = type->source ? type->source : "";
                if (value->type == T_struct) {
                    const struct struct_value_t *sv =
                        (const struct struct_value_t *)value;
                    if (!sv->def)
                        return false;
                    const char *def_source = sv->def->source.c_str();
                    const char *def_name = sv->def->name.c_str();
                    return (def_source == source ||
                            std::strcmp(def_source, source) == 0) &&
                           (def_name == type->name ||
                            std::strcmp(def_name, type->name) == 0);
                }
                if (value->type == T_enum) {
                    const struct enum_value_t *ev =
                        (const struct enum_value_t *)value;
                    if (!ev->def)
                        return false;
                    const char *def_source = ev->def->source.c_str();
                    const char *def_name = ev->def->name.c_str();
                    return (def_source == source ||
                            std::strcmp(def_source, source) == 0) &&
                           (def_name == type->name ||
                            std::strcmp(def_name, type->name) == 0);
                }
                return false;
            }
            default: return false;
        }
    };
    const std::size_t fixed = (std::size_t)code->nparams;
    bool pass_borrowed = !code->variadic && code->generic_params.empty() &&
                         (!type_args || type_args->empty()) &&
                         !ir->inout_receiver;
    if (pass_borrowed) {
        struct param_borrow_fast_entry {
            const function_code *code = nullptr;
            std::uint64_t lifetime_id = 0;
            bool shape_ok = false;
            std::uint8_t count = 0;
            const struct type_constraint *types[8] = {};
        };
        SKI_THREAD_LOCAL param_borrow_fast_entry cache[128];
        const std::size_t cslot = pointer_cache_slot(code, 127u);
        param_borrow_fast_entry &ce = cache[cslot];
        if (!(ce.code == code && ce.lifetime_id == code->lifetime_id)) {
            ce = param_borrow_fast_entry{};
            ce.code = code;
            ce.lifetime_id = code->lifetime_id;
            ce.count = (std::uint8_t)(fixed < 8 ? fixed : 255);
            ce.shape_ok = fixed < 8;
            if (ce.shape_ok) {
                struct symlist *p = code->sl;
                for (std::size_t i = 0; i < fixed && p; ++i, p = p->next)
                    ce.types[i] = p->type;
            }
        }
        if (ce.shape_ok && ce.count == fixed && argc == fixed) {
            for (std::size_t i = 0; i < fixed; ++i) {
                struct value_t *arg = args[i];
                if (!arg ||
                    (value_may_be_readonly(arg) && value_is_readonly(arg)) ||
                    (ce.types[i] &&
                     !simple_param_matches(ce.types[i], arg))) {
                    pass_borrowed = false;
                    break;
                }
            }
        } else {
            struct symlist *check_param = code->sl;
            for (std::size_t i = 0; i < fixed && i < argc; ++i) {
                struct value_t *arg = args[i];
                if (!arg ||
                    (value_may_be_readonly(arg) && value_is_readonly(arg)) ||
                    (check_param && check_param->type &&
                     !simple_param_matches(check_param->type, arg))) {
                    pass_borrowed = false;
                    break;
                }
                if (check_param)
                    check_param = check_param->next;
            }
        }
    }
    if (pass_borrowed) {
        struct value_t *result = native(
            provider->helpers(),
            const_cast<struct value_t **>(args));
        if (result && code->ret_type)
            result = coerce_return_value(code->ret_type.get(), result);
        return result;
    }
    constexpr std::size_t kInlineCallArgs = 8;
    struct value_t *inline_call_args[kInlineCallArgs];
    std::vector<struct value_t *> heap_call_args;
    std::size_t call_argc = 0;
    auto append_call_arg = [&](struct value_t *value) {
        if (call_argc < kInlineCallArgs) {
            inline_call_args[call_argc] = value;
        } else {
            if (heap_call_args.empty())
                heap_call_args.assign(inline_call_args,
                                      inline_call_args + kInlineCallArgs);
            heap_call_args.push_back(value);
        }
        ++call_argc;
    };
    auto current_call_args = [&]() -> struct value_t ** {
        return heap_call_args.empty() ? inline_call_args
                                      : heap_call_args.data();
    };
    struct symlist *sl = code->sl;
    bool coercion_failed = false;
    for (std::size_t i = 0; i < fixed && i < argc; ++i) {
        struct value_t *value = dupval(args[i]);
        if (sl) {
            if (sl->type) {
                value = coerce_store_value(sl->type, NULL, value);
                if (!value) {
                    coercion_failed = true;
                    break;
                }
                if (!type_constraint_matches(sl->type, value)) {
                    yyerror("function %s argument %zu (%s) expects %s, got %s",
                            frame_name, i + 1,
                            sl->sym && sl->sym->name ? sl->sym->name : "?",
                            type_constraint_name(sl->type),
                            typename_of(value));
                    freeval(value);
                    coercion_failed = true;
                    break;
                }
            }
            sl = sl->next;
        }
        append_call_arg(value);
    }
    if (!coercion_failed && code->variadic) {
        struct list_value_t *rest = newlistval();
        struct symlist *rest_param = sl;
        for (std::size_t i = fixed; i < argc; ++i) {
            struct value_t *value = dupval(args[i]);
            if (rest_param && rest_param->type) {
                value = coerce_store_value(rest_param->type, NULL, value);
                if (!value) {
                    coercion_failed = true;
                    break;
                }
                if (!type_constraint_matches(rest_param->type, value)) {
                    yyerror("function %s rest argument %d expects %s, got %s",
                            frame_name, (int)(i - fixed + 1),
                            type_constraint_name(rest_param->type),
                            typename_of(value));
                    freeval(value);
                    coercion_failed = true;
                    break;
                }
            }
            rest->payload->items.push_back(value);
        }
        if (coercion_failed) {
            freeval((struct value_t *)rest);
        } else {
            append_call_arg((struct value_t *)rest);
        }
    }
    if (coercion_failed) {
        struct value_t **failed_args = current_call_args();
        for (std::size_t i = 0; i < call_argc; ++i)
            freeval(failed_args[i]);
        handled = true;
        return nullptr;
    }
    args = current_call_args();
    argc = call_argc;
    struct value_t *result = native(provider->helpers(),
                                   const_cast<struct value_t **>(args));
    for (std::size_t i = 0; i < call_argc; ++i)
        freeval(args[i]);
    if (result && code->ret_type)
        result = coerce_return_value(code->ret_type.get(), result);
    return result;
}

struct value_t *try_native_call(
    struct value_t *callee, struct value_t *const *args, std::size_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args,
    bool &handled, bool allow_generator) {
    handled = false;
    if (!callee || callee->type != T_func)
        return nullptr;
    struct func_value_t *function = (struct func_value_t *)callee;
    if (!function->def || !function->def->code)
        return nullptr;
    return try_native_call_def(function->def.get(), args, argc, type_args,
                               handled, allow_generator);
}

struct value_t *execute_native_ir(const ski::bc::BytecodeIr &ir,
                                     struct value_t **args,
                                     std::size_t argc, bool top_level,
                                     bool &handled) {
    handled = false;
    (void)argc;
    native_provider *provider = active_native_provider();
    if (!provider)
        return nullptr;
    const ski_aot_entry *entry = find_bytecode_ir_entry(provider, ir);
    if (!entry || !entry->entry)
        return nullptr;
    native_call_scope scope(&ir, nullptr, top_level);
    using entry_type = struct value_t *(*)(void *, struct value_t **);
    handled = true;
    return ((entry_type)entry->entry)(provider->helpers(), args);
}

void set_active_native_provider(native_provider *provider) {
    g_active_provider = provider;
    clear_literal_string_cache_impl();
    clear_native_call_cache();
    for (field_index_cache_entry &entry : field_index_cache)
        entry = field_index_cache_entry{};
    for (construct_fast_cache_entry &entry : construct_fast_cache)
        entry = construct_fast_cache_entry{};
    for (field_hint_cache_entry &entry : field_hint_cache)
        entry = field_hint_cache_entry{};
    for (boxed_direct_elig_cache_entry &entry :
         boxed_direct_elig_cache)
        entry = boxed_direct_elig_cache_entry{};
    for (param_borrow_cache_entry &entry : param_borrow_cache)
        entry = param_borrow_cache_entry{};
    for (method_fast_cache_entry &entry : method_fast_cache)
        entry = method_fast_cache_entry{};
    direct_method_cache.clear();
    g_aot_provider_generation.fetch_add(1, std::memory_order_relaxed);
    ski::vm::aot_provider_note_active(provider != nullptr);
}

native_provider *active_native_provider() {
    return g_active_provider;
}

void note_native_call() {
    g_native_calls.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t native_call_count() {
    return g_native_calls.load(std::memory_order_relaxed);
}

namespace {

struct code_source_intern_cache_entry {
    const function_code *code = nullptr;
    std::uint64_t lifetime_id = 0;
    const std::string *interned = nullptr;
};

SKI_THREAD_LOCAL code_source_intern_cache_entry code_source_intern_cache[256];

static const std::string *interned_source_for_code_slow(
    const function_code *code) {
    const std::size_t slot = pointer_cache_slot(code, 255u);
    code_source_intern_cache_entry &cached = code_source_intern_cache[slot];
    const std::string *interned = diag_intern_source(code->source);
    cached.code = code;
    cached.lifetime_id = code->lifetime_id;
    cached.interned = interned;
    return interned;
}

static SKI_AOT_ALWAYS_INLINE const std::string *interned_source_for_code(
    const function_code *code) {
    if (!code)
        return nullptr;
    const std::size_t slot = pointer_cache_slot(code, 255u);
    code_source_intern_cache_entry &cached = code_source_intern_cache[slot];
    if (cached.code == code && cached.lifetime_id == code->lifetime_id &&
        cached.interned)
        return cached.interned;
    return interned_source_for_code_slow(code);
}

struct package_intern_cache_entry {
    const function_code *code = nullptr;
    std::uint64_t lifetime_id = 0;
    const std::string *interned = nullptr;
};

SKI_THREAD_LOCAL package_intern_cache_entry package_intern_cache[256];
SKI_THREAD_LOCAL std::deque<std::string> interned_package_names;
SKI_THREAD_LOCAL std::unordered_map<std::string, const std::string *>
    interned_package_map;

static const std::string *interned_package_for_code_slow(
    const function_code *code) {
    const std::string &package = code->package;
    auto found = interned_package_map.find(package);
    const std::string *interned = nullptr;
    if (found != interned_package_map.end()) {
        interned = found->second;
    } else {
        interned_package_names.push_back(package);
        interned = &interned_package_names.back();
        interned_package_map.emplace(package, interned);
    }
    const std::size_t slot = pointer_cache_slot(code, 255u);
    package_intern_cache_entry &cached = package_intern_cache[slot];
    cached.code = code;
    cached.lifetime_id = code->lifetime_id;
    cached.interned = interned;
    return interned;
}

static SKI_AOT_ALWAYS_INLINE const std::string *interned_package_for_code(
    const function_code *code) {
    if (!code)
        return nullptr;
    const std::size_t slot = pointer_cache_slot(code, 255u);
    package_intern_cache_entry &cached = package_intern_cache[slot];
    if (cached.code == code && cached.lifetime_id == code->lifetime_id &&
        cached.interned)
        return cached.interned;
    return interned_package_for_code_slow(code);
}

} // namespace

void clear_literal_string_cache() { clear_literal_string_cache_impl(); }

native_call_scope::native_call_scope(const ski::bc::BytecodeIr *ir,
                                     function_def *def, bool top_level)
    : saved_ir_(g_current_ir), saved_def_(g_current_def),
      saved_private_package_(current_private_package) {
    g_current_ir = ir;
    g_current_def = def;
    saved_top_level_ = g_top_level_call;
    g_top_level_call = top_level;
    const std::string *package = nullptr;
    const std::string *source = nullptr;
    if (def && def->code) {
        package = &def->code->package;
        source = &def->code->source;
    } else if (ir) {
        package = &ir->package;
    }
    diag_runtime_state &hot = *hot_diag_state();
    const function_code *code = def && def->code ? def->code.get() : nullptr;
    if (package && !package->empty()) {
        const std::string *canonical =
            code ? interned_package_for_code(code) : package;
        if (canonical != hot.cached_jit_package_ptr) {
            const std::string &current_package = hot.package_name;
            if (package->size() != current_package.size() ||
                (package->size() != 0 &&
                 std::memcmp(package->data(), current_package.data(),
                             package->size()) != 0)) {
                saved_package_name_ = new std::string(current_package);
                changed_package_ = true;
                diag_set_package_name(*package);
            }
            hot.cached_jit_package_ptr = canonical;
        }
    }
    if (package)
        current_private_package = package;
    if (source && !source->empty()) {
        bool same_source = false;
        if (code) {
            const std::string *code_source =
                interned_source_for_code(code);
            const std::string *current_source =
                hot.interned_current_source_valid
                    ? hot.interned_current_source
                    : diag_current_interned_source();
            same_source = code_source == current_source;
        } else {
            same_source =
                source->size() == hot.source_name.size() &&
                (source->size() == 0 ||
                 std::memcmp(source->data(), hot.source_name.data(),
                             source->size()) == 0);
        }
        if (!same_source) {
            saved_source_name_ = new std::string(hot.source_name);
            changed_source_ = true;
            diag_set_source_name(*source);
        }
    }
}

native_call_scope::~native_call_scope() {
    g_current_ir = saved_ir_;
    g_current_def = saved_def_;
    g_top_level_call = saved_top_level_;
    current_private_package = saved_private_package_;
    if (changed_package_) {
        diag_set_package_name(*saved_package_name_);
        delete saved_package_name_;
    }
    if (changed_source_) {
        diag_set_source_name(*saved_source_name_);
        delete saved_source_name_;
    }
}

void native_thread_state_swap(native_thread_state &state) {
    std::vector<void *> frames;
    frames.reserve(g_frame_stack.size());
    for (native_frame *frame : g_frame_stack)
        frames.push_back(frame);
    g_frame_stack.clear();
    for (void *frame : state.frames)
        g_frame_stack.push_back((native_frame *)frame);
    state.frames = std::move(frames);

    void *def = g_current_def;
    g_current_def = (function_def *)state.def;
    state.def = def;

    const void *ir = g_current_ir;
    g_current_ir = (const ski::bc::BytecodeIr *)state.ir;
    state.ir = ir;

    const std::string *private_package = current_private_package;
    current_private_package = state.private_package;
    state.private_package = private_package;

    std::string package_name = diag_current_package_name();
    diag_set_package_name(state.package_name);
    state.package_name = std::move(package_name);

    std::string source_name = diag_current_source_name();
    diag_set_source_name(state.source_name);
    state.source_name = std::move(source_name);

    const bool top = g_top_level_call;
    g_top_level_call = state.top_level;
    state.top_level = top;
}

} // namespace aot
} // namespace ski
