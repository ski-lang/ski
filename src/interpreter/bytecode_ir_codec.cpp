#include "bytecode_ir_codec.h"

#include "compiler_optimize.h"
#include "verifier.h"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ski {
namespace bc {
namespace codec {

namespace {

using transfer_codec::owned_type;
using transfer_codec::reader;
using transfer_codec::take_owned;
using transfer_codec::value_owner;
using transfer_codec::writer;

constexpr uint32_t kMaxCount = 1000000u;

/* Per-call codec state: host hooks plus the object table that keeps shared
 * BytecodeIr nodes single-instance and makes cycles terminate. */
struct codec_state {
    const bytecode_ir_codec_hooks *hooks = nullptr;
    bool metadata_only = false;
    std::unordered_map<const BytecodeIr *, uint32_t> write_ids;
    uint32_t next_id = 0;
    std::vector<std::shared_ptr<BytecodeIr>> read_objects;
};

thread_local codec_state *g_state = nullptr;

struct codec_scope {
    codec_state state;
    codec_state *saved = nullptr;
    explicit codec_scope(const bytecode_ir_codec_hooks &hooks) : saved(g_state) {
        state.hooks = &hooks;
        g_state = &state;
    }
    ~codec_scope() { g_state = saved; }
};

const bytecode_ir_codec_hooks &active_hooks() { return *g_state->hooks; }

bool write_proto_body(writer &out, const ski::bc::BytecodeIr &proto,
                      std::string &error);
bool read_proto_body(reader &in, const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                     std::string &error);

/* Write one BytecodeIr reference through the object table: a back-reference for
 * an already emitted node, otherwise a new-object marker and its body. */
bool write_proto_ref(writer &out, const ski::bc::BytecodeIr &proto,
                     std::string &error) {
    if (g_state->metadata_only) {
        if (!active_hooks().write_proto_ref) {
            error = "metadata codec requires a BytecodeIr reference hook";
            return false;
        }
        return active_hooks().write_proto_ref(out, proto, error);
    }
    auto found = g_state->write_ids.find(&proto);
    if (found != g_state->write_ids.end()) {
        out.u8(1);
        out.u32(found->second);
        return true;
    }
    g_state->write_ids.emplace(&proto, g_state->next_id++);
    out.u8(0);
    return write_proto_body(out, proto, error);
}

bool read_proto_ref(reader &in, std::shared_ptr<ski::bc::BytecodeIr> &proto,
                    std::string &error) {
    if (g_state->metadata_only) {
        if (!active_hooks().read_proto_ref) {
            error = "metadata codec requires a BytecodeIr reference hook";
            return false;
        }
        return active_hooks().read_proto_ref(in, proto, error);
    }
    uint8_t marker = 0;
    if (!in.u8(marker)) {
        error = in.error;
        return false;
    }
    if (marker == 1) {
        uint32_t id = 0;
        if (!in.u32(id) || id >= g_state->read_objects.size()) {
            error = "invalid BytecodeIr back-reference";
            return false;
        }
        proto = g_state->read_objects[id];
        return true;
    }
    if (marker != 0) {
        error = "invalid BytecodeIr object marker";
        return false;
    }
    auto object = std::make_shared<ski::bc::BytecodeIr>();
    g_state->read_objects.push_back(object);
    if (!read_proto_body(in, object, error))
        return false;
    proto = std::move(object);
    return true;
}

bool write_pattern(writer &out, const ski::bc::PatternDesc &pattern,
                   std::string &error) {
    out.u8((uint8_t)pattern.kind);
    out.str(pattern.name);
    out.str(pattern.source);
    out.str(pattern.type_name);
    out.str(pattern.variant);
    out.u8(pattern.kind == ski::bc::PatternDesc::Kind::Type ? 1 : 0);
    if (pattern.kind == ski::bc::PatternDesc::Kind::Type)
        active_hooks().write_type(out, &pattern.type);
    out.i64((int64_t)pattern.range_start);
    out.i64((int64_t)pattern.range_end);
    out.u8(pattern.literal_value ? 1 : 0);
    if (pattern.literal_value &&
        !active_hooks().write_value(out, pattern.literal_value.get(), 0, error))
        return false;
    out.u8(pattern.literal_expr ? 1 : 0);
    if (pattern.literal_expr) {
        if (!write_proto_ref(out, *pattern.literal_expr, error))
            return false;
    }
    out.u32((uint32_t)pattern.items.size());
    for (uint32_t item : pattern.items)
        out.u32(item);
    out.u32(pattern.child);
    out.u32((uint32_t)pattern.fields.size());
    for (const ski::bc::PatternFieldDesc &field : pattern.fields) {
        out.str(field.key);
        out.str(field.rest_name);
        out.u32(field.pattern);
        out.u8(field.rest ? 1 : 0);
    }
    out.u32((uint32_t)pattern.binding_slots.size());
    for (const ski::bc::PatternSlotDesc &slot : pattern.binding_slots) {
        out.str(slot.name);
        out.u32(slot.slot);
    }
    out.u8(pattern.is_dict ? 1 : 0);
    out.u8(pattern.qualified ? 1 : 0);
    return true;
}

bool read_pattern(reader &in, ski::bc::PatternDesc &pattern,
                  std::string &error) {
    uint8_t kind = 0;
    if (!in.u8(kind) || !in.str(pattern.name) || !in.str(pattern.source) ||
        !in.str(pattern.type_name) || !in.str(pattern.variant)) {
        error = in.error;
        return false;
    }
    pattern.kind = (ski::bc::PatternDesc::Kind)kind;
    uint8_t has_type = 0;
    if (!in.u8(has_type)) {
        error = in.error;
        return false;
    }
    if (has_type) {
        if (!active_hooks().read_type_value(in, pattern.type, error))
            return false;
    } else {
        type_constraint_set_any(&pattern.type);
    }
    int64_t range_start = 0;
    int64_t range_end = 0;
    if (!in.i64(range_start) || !in.i64(range_end)) {
        error = in.error;
        return false;
    }
    pattern.range_start = (long long)range_start;
    pattern.range_end = (long long)range_end;

    uint8_t has_literal = 0;
    if (!in.u8(has_literal)) {
        error = in.error;
        return false;
    }
    if (has_literal) {
        value_owner value;
        if (!active_hooks().read_value(in, value, 0, error))
            return false;
        pattern.literal_value = take_owned(value);
    }
    uint8_t has_expr = 0;
    if (!in.u8(has_expr)) {
        error = in.error;
        return false;
    }
    if (has_expr) {
        std::shared_ptr<ski::bc::BytecodeIr> expr;
        if (!read_proto_ref(in, expr, error))
            return false;
        pattern.literal_expr = std::move(expr);
    }

    uint32_t item_count = 0;
    if (!in.count(item_count)) {
        error = in.error;
        return false;
    }
    pattern.items.reserve(item_count);
    for (uint32_t i = 0; i < item_count; ++i) {
        uint32_t item = 0;
        if (!in.u32(item)) {
            error = in.error;
            return false;
        }
        pattern.items.push_back(item);
    }
    if (!in.u32(pattern.child)) {
        error = in.error;
        return false;
    }
    uint32_t field_count = 0;
    if (!in.count(field_count)) {
        error = in.error;
        return false;
    }
    pattern.fields.reserve(field_count);
    for (uint32_t i = 0; i < field_count; ++i) {
        ski::bc::PatternFieldDesc field;
        uint8_t rest = 0;
        if (!in.str(field.key) || !in.str(field.rest_name) ||
            !in.u32(field.pattern) || !in.u8(rest)) {
            error = in.error;
            return false;
        }
        field.rest = rest != 0;
        pattern.fields.push_back(std::move(field));
    }
    uint32_t slot_count = 0;
    if (!in.count(slot_count)) {
        error = in.error;
        return false;
    }
    pattern.binding_slots.reserve(slot_count);
    for (uint32_t i = 0; i < slot_count; ++i) {
        ski::bc::PatternSlotDesc slot;
        if (!in.str(slot.name) || !in.u32(slot.slot)) {
            error = in.error;
            return false;
        }
        pattern.binding_slots.push_back(std::move(slot));
    }
    uint8_t is_dict = 0;
    if (!in.u8(is_dict)) {
        error = in.error;
        return false;
    }
    pattern.is_dict = is_dict != 0;
    uint8_t qualified = 0;
    if (!in.u8(qualified)) {
        error = in.error;
        return false;
    }
    pattern.qualified = qualified != 0;
    return true;
}

bool write_proto_core(writer &out, const ski::bc::BytecodeIr &proto,
                      std::string &error) {

    out.str(proto.name);
    out.str(proto.package);
    out.u32((uint32_t)proto.def_line);
    out.u32((uint32_t)proto.def_column);
    out.u32(proto.version);

    const uint32_t code_count =
        g_state->metadata_only ? 0u : (uint32_t)proto.code.size();
    out.u32(code_count);
    if (!g_state->metadata_only) {
        for (const ski::bc::Instr &ins : proto.code) {
            out.u8(ins.op);
            out.u8(ins.flags);
            out.u16(ins.a);
            out.u32(ins.b);
        }
    }

    out.u32((uint32_t)proto.consts.size());
    for (const ski::bc::Constant &constant : proto.consts) {
        out.u8((uint8_t)constant.kind);
        switch (constant.kind) {
            case ski::bc::ConstantKind::Value:
                if (!active_hooks().write_value(out, constant.value.get(), 0, error))
                    return false;
                break;
            case ski::bc::ConstantKind::Name:
                out.str(constant.name);
                break;
            case ski::bc::ConstantKind::Type:
                if (!active_hooks().write_type(out, constant.type))
                    return false;
                break;
            case ski::bc::ConstantKind::Function:
                if (active_hooks().is_declaration_function(proto, constant.function.get())) {
                    /* Declaration functions are serialized through the
                     * struct/enum/impl metadata below; keep a placeholder in
                     * the constant table so indices stay stable. */
                    out.u8(0);
                    break;
                }
                if (!active_hooks().write_function(out, constant.function, "nested function", error))
                    return false;
                break;
        }
        if (constant.kind != ski::bc::ConstantKind::Type) {
            if (!active_hooks().write_type(out, constant.type))
                return false;
        }
    }

    const uint32_t loc_count =
        g_state->metadata_only ? 0u : (uint32_t)proto.locs.size();
    out.u32(loc_count);
    if (!g_state->metadata_only) {
        for (const ski::bc::SourceLoc &loc : proto.locs) {
            out.u32((uint32_t)loc.line);
            out.u32((uint32_t)loc.column);
        }
    }

    return true;
}

bool write_proto_meta(writer &out, const ski::bc::BytecodeIr &proto,
                      std::string &error) {
    out.u32((uint32_t)proto.iters.size());
    for (const ski::bc::IterDesc &iter : proto.iters) {
        out.str(iter.key_name);
        out.str(iter.value_name);
        out.u8(iter.two_vars ? 1 : 0);
        out.u32(iter.key_slot);
        out.u32(iter.value_slot);
    }

    out.u32((uint32_t)proto.index_ops.size());
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        out.str(index.base_name);
        out.u32((uint32_t)index.fields.size());
        for (bool field : index.fields)
            out.u8(field ? 1 : 0);
        out.u32((uint32_t)index.slices.size());
        for (bool slice : index.slices)
            out.u8(slice ? 1 : 0);
        out.u8((uint8_t)index.base_kind);
        out.u32(index.base_index);
        out.u32(index.read_cache);
        out.u32(index.const_key);
        out.u16(index.field_hint);
    }

    out.u32((uint32_t)proto.store_back_descs.size());
    for (const ski::bc::StoreBackDesc &place : proto.store_back_descs) {
        out.u32(place.index_desc);
        out.u32((uint32_t)place.index_slots.size());
        for (uint32_t slot : place.index_slots)
            out.u32(slot);
    }

    out.u32((uint32_t)proto.imports.size());
    for (const ski::bc::ImportDesc &import : proto.imports) {
        out.str(import.path);
        out.str(import.alias);
        out.str(import.base);
        out.u32((uint32_t)import.selections.size());
        for (const ski::bc::ImportSelectionDesc &sel : import.selections) {
            out.str(sel.name);
            out.str(sel.alias);
            out.u32(sel.slot);
        }
    }

    out.u32((uint32_t)proto.constructs.size());
    for (const ski::bc::ConstructDesc &construct : proto.constructs) {
        out.str(construct.source);
        out.str(construct.name);
        out.str(construct.variant);
        out.u8(construct.is_ref ? 1 : 0);
        out.u32((uint32_t)construct.fields.size());
        for (const std::string &field : construct.fields)
            out.str(field);
        out.u32((uint32_t)construct.spread.size());
        for (bool spread : construct.spread)
            out.u8(spread ? 1 : 0);
        out.u32((uint32_t)construct.type_args.size());
        for (const std::shared_ptr<const struct type_constraint> &arg :
             construct.type_args) {
            if (active_hooks().write_type &&
                !active_hooks().write_type(out, arg.get()))
                return false;
        }
    }
    out.u32((uint32_t)proto.field_or_enum.size());
    for (const ski::bc::FieldOrEnumDesc &field : proto.field_or_enum) {
        out.str(field.source);
        out.str(field.base);
        out.str(field.field);
    }

    out.u32((uint32_t)proto.call_descs.size());
    for (const ski::bc::CallDesc &call : proto.call_descs) {
        out.u32((uint32_t)call.spread.size());
        for (bool spread : call.spread)
            out.u8(spread ? 1 : 0);
        out.u32((uint32_t)call.type_args.size());
        for (const std::shared_ptr<const struct type_constraint> &arg :
             call.type_args)
            active_hooks().write_type(out, arg.get());
        out.str(call.method_name);
        out.u8(call.method_write_back ? 1 : 0);
        out.u64(call.static_args);
        out.u8(call.scalar_direct ? 1 : 0);
        out.u8(call.scalar_return_kind);
        out.u32((uint32_t)call.scalar_param_kinds.size());
        for (uint8_t kind : call.scalar_param_kinds)
            out.u8(kind);
    }

    out.u32((uint32_t)proto.patterns.size());
    for (const ski::bc::PatternDesc &pattern : proto.patterns) {
        if (!write_pattern(out, pattern, error))
            return false;
    }
    out.u32((uint32_t)proto.match_arms.size());
    for (const auto &arms : proto.match_arms) {
        out.u32((uint32_t)arms.size());
        for (const ski::bc::MatchArmDesc &arm : arms) {
            out.u32(arm.pattern);
            out.u8(arm.has_guard ? 1 : 0);
        }
    }

    return true;
}

bool write_proto_symbols(writer &out, const ski::bc::BytecodeIr &proto,
                         std::string &error) {
    (void)error;
    out.u32((uint32_t)proto.param_names.size());
    for (const std::string &name : proto.param_names)
        out.str(name);
    /* Static parameter types are needed to infer generic arguments when a
     * function is loaded from an image. */
    out.u32((uint32_t)proto.param_types.size());
    for (const struct type_constraint &type : proto.param_types) {
        if (!active_hooks().write_type(out, &type))
            return false;
    }
    if (active_hooks().write_type &&
        !active_hooks().write_type(out, &proto.return_type))
        return false;
    out.u32((uint32_t)proto.generic_params.size());
    for (const std::string &name : proto.generic_params)
        out.str(name);
    out.u32((uint32_t)proto.generic_constraints.size());
    for (const std::string &constraint : proto.generic_constraints)
        out.str(constraint);
    out.u32((uint32_t)proto.upvalues.size());
    for (const std::string &name : proto.upvalues)
        out.str(name);

    out.u8(proto.param_patterns_bound ? 1 : 0);
    out.u32((uint32_t)proto.param_patterns.size());
    for (uint32_t root : proto.param_patterns)
        out.u32(root);

    out.u32((uint32_t)proto.slots.size());
    for (const ski::bc::SlotDesc &slot : proto.slots) {
        out.str(slot.name);
        active_hooks().write_type(out, &slot.type);
        out.u8(slot.is_const ? 1 : 0);
    }

    out.u32((uint32_t)proto.decls.size());
    for (const ski::bc::DeclDesc &decl : proto.decls) {
        out.str(decl.name);
        active_hooks().write_type(out, &decl.type);
        out.u8(decl.exported ? 1 : 0);
        out.u8(decl.is_const ? 1 : 0);
    }

    out.u8(proto.uses_names ? 1 : 0);
    out.u8(proto.uses_params ? 1 : 0);
    out.u8(proto.uses_defers ? 1 : 0);
    out.u8(proto.uses_slots ? 1 : 0);
    out.u8(proto.slots_direct_safe ? 1 : 0);
    out.u8(proto.params_direct ? 1 : 0);
    out.u8(proto.has_closures ? 1 : 0);
    out.u8(proto.uses_handlers ? 1 : 0);
    out.u8(proto.variadic ? 1 : 0);
    out.u8(proto.is_generator ? 1 : 0);
    out.u8(proto.is_method ? 1 : 0);
    out.u8(proto.fast_frame_blocked ? 1 : 0);
    out.u8(proto.inout_receiver ? 1 : 0);
    out.u8(proto.suppress_inout_capture ? 1 : 0);
    out.u8(proto.checks_return_type ? 1 : 0);
    out.u8(proto.may_need_type_env ? 1 : 0);
    out.u8(proto.inout_self_unchanged ? 1 : 0);
    out.u8(proto.uses_block_scope_names ? 1 : 0);
    out.u32(proto.nparams);
    out.u32(proto.required_params);
    out.u32(proto.nlocals);
    out.u32(proto.max_stack);

    out.u32((uint32_t)proto.stack_depth.size());
    for (int depth : proto.stack_depth)
        out.u32((uint32_t)depth);

    const ski::bc::ScalarPlan &plan = proto.scalar_plan;
    out.u32(plan.version);
    out.u8(plan.eligible ? 1 : 0);
    out.u8((uint8_t)plan.return_kind);
    out.u32((uint32_t)plan.params.size());
    for (const ski::bc::ScalarParamInfo &param : plan.params) {
        out.u32(param.index);
        out.u8((uint8_t)param.kind);
        out.u8(param.entry_guard_required ? 1 : 0);
    }
    out.u32((uint32_t)plan.slots.size());
    for (const ski::bc::ScalarSlotInfo &slot : plan.slots) {
        out.u32(slot.index);
        out.u8((uint8_t)slot.kind);
        out.u8(slot.immutable ? 1 : 0);
    }
    out.u32((uint32_t)plan.ops.size());
    for (const ski::bc::ScalarOpInfo &op : plan.ops) {
        out.u32(op.pc);
        out.u8((uint8_t)op.lhs_kind);
        out.u8((uint8_t)op.rhs_kind);
        out.u8((uint8_t)op.result_kind);
    }

    return true;
}

bool write_proto_decl_meta(writer &out, const ski::bc::BytecodeIr &proto,
                           std::string &error) {
    out.u32((uint32_t)proto.struct_decls.size());
    for (const ski::bc::StructDeclMeta &decl : proto.struct_decls) {
        out.str(decl.source);
        out.str(decl.module);
        out.str(decl.name);
        out.u8(decl.exported ? 1 : 0);
        out.u32((uint32_t)decl.generic_params.size());
        for (const std::string &param : decl.generic_params)
            out.str(param);
        out.u32((uint32_t)decl.generic_defaults.size());
        for (const std::string &value : decl.generic_defaults)
            out.str(value);
        out.u32((uint32_t)decl.generic_constraints.size());
        for (const std::string &value : decl.generic_constraints)
            out.str(value);
        out.u32((uint32_t)decl.fields.size());
        for (const ski::bc::DeclFieldMeta &field : decl.fields) {
            out.str(field.name);
            if (!active_hooks().write_type(out, &field.type))
                return false;
            out.u8((field.implicit_default ? 1 : 0) |
                   (field.type_omitted ? 2 : 0));
            if (!active_hooks().write_function(out, field.default_code, "struct field default", error))
                return false;
        }
    }
    out.u32((uint32_t)proto.enum_decls.size());
    for (const ski::bc::EnumDeclMeta &decl : proto.enum_decls) {
        out.str(decl.source);
        out.str(decl.module);
        out.str(decl.name);
        out.u8(decl.exported ? 1 : 0);
        out.u32((uint32_t)decl.generic_params.size());
        for (const std::string &param : decl.generic_params)
            out.str(param);
        out.u32((uint32_t)decl.generic_defaults.size());
        for (const std::string &value : decl.generic_defaults)
            out.str(value);
        out.u32((uint32_t)decl.generic_constraints.size());
        for (const std::string &value : decl.generic_constraints)
            out.str(value);
        out.u32((uint32_t)decl.variants.size());
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            out.str(variant.name);
            out.u32((uint32_t)variant.fields.size());
            for (const ski::bc::DeclFieldMeta &field : variant.fields) {
                out.str(field.name);
                if (!active_hooks().write_type(out, &field.type))
                    return false;
                out.u8((field.implicit_default ? 1 : 0) |
                       (field.type_omitted ? 2 : 0));
                if (!active_hooks().write_function(out, field.default_code, "enum field default", error))
                    return false;
            }
        }
    }
    out.u32((uint32_t)proto.protocol_decls.size());
    for (const ski::bc::ProtocolDeclMeta &decl : proto.protocol_decls) {
        out.str(decl.source);
        out.str(decl.module);
        out.str(decl.name);
        out.u8(decl.exported ? 1 : 0);
        out.u32((uint32_t)decl.generic_params.size());
        for (const std::string &param : decl.generic_params)
            out.str(param);
        out.u32((uint32_t)decl.generic_constraints.size());
        for (const std::string &constraint : decl.generic_constraints)
            out.str(constraint);
        out.u32((uint32_t)decl.methods.size());
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods) {
            out.str(method.name);
            out.u32((uint32_t)method.params.size());
            for (const ski::bc::ProtocolParamMeta &param : method.params) {
                out.str(param.name);
                if (!active_hooks().write_type(out, &param.type))
                    return false;
                out.u8(param.variadic ? 1 : 0);
                out.u8(param.has_default ? 1 : 0);
                out.u8(param.inout_receiver ? 1 : 0);
            }
            if (!active_hooks().write_type(out, method.return_type.get()))
                return false;
            if (!active_hooks().write_function(out, method.code, "proto default method", error))
                return false;
        }
    }
    out.u32((uint32_t)proto.impl_decls.size());
    for (const ski::bc::ImplDeclMeta &decl : proto.impl_decls) {
        out.str(decl.source);
        out.str(decl.type_name);
        out.str(decl.protocol_name);
        out.u8(decl.has_protocol ? 1 : 0);
        out.u32((uint32_t)decl.methods.size());
        for (const ski::bc::DeclMethodMeta &method : decl.methods) {
            out.str(method.name);
            if (!active_hooks().write_function(out, method.code, "impl method", error))
                return false;
        }
    }

    return true;
}

bool write_proto_defers(writer &out, const ski::bc::BytecodeIr &proto,
                        std::string &error) {
    out.u32((uint32_t)proto.defer_protos.size());
    for (const std::shared_ptr<const ski::bc::BytecodeIr> &defer :
         proto.defer_protos) {
        out.u8(defer ? 1 : 0);
        if (defer && !write_proto_ref(out, *defer, error))
            return false;
    }
    out.u32((uint32_t)proto.defer_captures.size());
    for (const std::vector<ski::bc::DeferCapture> &captures :
         proto.defer_captures) {
        out.u32((uint32_t)captures.size());
        for (const ski::bc::DeferCapture &capture : captures) {
            out.str(capture.name);
            out.u8((uint8_t)capture.kind);
            out.u32(capture.index);
        }
    }
    return true;
}

bool write_proto_packages(writer &out, const ski::bc::BytecodeIr &proto,
                          std::string &error) {
    out.u32((uint32_t)proto.packages.size());
    for (const ski::bc::PackageDesc &package : proto.packages) {
        out.str(package.name);
        out.u8(package.body ? 1 : 0);
        if (package.body && !write_proto_ref(out, *package.body, error))
            return false;
    }
    return true;
}

bool write_proto_body(writer &out, const ski::bc::BytecodeIr &proto,
                 std::string &error) {
    return write_proto_core(out, proto, error) &&
           write_proto_meta(out, proto, error) &&
           write_proto_packages(out, proto, error) &&
           write_proto_symbols(out, proto, error) &&
           write_proto_decl_meta(out, proto, error) &&
           write_proto_defers(out, proto, error);
}

bool read_proto_core(reader &in,
                     const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                     std::string &error) {

    if (!in.str(proto->name) || !in.str(proto->package))
        return false;
    uint32_t line = 0;
    uint32_t column = 0;
    if (!in.u32(line) || !in.u32(column) || !in.u32(proto->version)) {
        error = in.error;
        return false;
    }
    proto->def_line = (int)(int32_t)line;
    proto->def_column = (int)(int32_t)column;

    uint32_t code_count = 0;
    if (!in.count(code_count)) {
        error = in.error;
        return false;
    }
    proto->code.reserve(code_count);
    for (uint32_t i = 0; i < code_count; ++i) {
        ski::bc::Instr ins;
        if (!in.u8(ins.op) || !in.u8(ins.flags) || !in.u16(ins.a) ||
            !in.u32(ins.b)) {
            error = in.error;
            return false;
        }
        proto->code.push_back(ins);
    }
    uint32_t const_count = 0;
    if (!in.count(const_count)) {
        error = in.error;
        return false;
    }
    proto->consts.reserve(const_count);
    for (uint32_t i = 0; i < const_count; ++i) {
        uint8_t kind = 0;
        if (!in.u8(kind)) {
            error = in.error;
            return false;
        }
        ski::bc::Constant constant;
        constant.kind = (ski::bc::ConstantKind)kind;
        switch (constant.kind) {
            case ski::bc::ConstantKind::Value: {
                value_owner value;
                if (!active_hooks().read_value(in, value, 0, error))
                    return false;
                constant.value = take_owned(value);
                break;
            }
            case ski::bc::ConstantKind::Name:
                if (!in.str(constant.name))
                    return false;
                break;
            case ski::bc::ConstantKind::Type: {
                owned_type type;
                if (!active_hooks().read_type(in, type, error))
                    return false;
                constant.type_storage = type;
                constant.type = type.get();
                break;
            }
            case ski::bc::ConstantKind::Function:
                if (!active_hooks().read_function(in, constant.function, error))
                    return false;
                break;
        }
        if (constant.kind != ski::bc::ConstantKind::Type) {
            owned_type type;
            if (!active_hooks().read_type(in, type, error))
                return false;
            if (type) {
                constant.type_storage = type;
                constant.type = type.get();
            }
        }
        proto->consts.push_back(std::move(constant));
    }

    uint32_t loc_count = 0;
    if (!in.count(loc_count)) {
        error = in.error;
        return false;
    }
    proto->locs.reserve(loc_count);
    for (uint32_t i = 0; i < loc_count; ++i) {
        uint32_t line = 0;
        uint32_t column = 0;
        if (!in.u32(line) || !in.u32(column)) {
            error = in.error;
            return false;
        }
        proto->locs.push_back({(int)(int32_t)line, (int)(int32_t)column});
    }

    return true;
}

bool read_proto_meta(reader &in,
                     const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                     std::string &error) {
    uint32_t iter_count = 0;
    if (!in.count(iter_count)) {
        error = in.error;
        return false;
    }
    proto->iters.reserve(iter_count);
    for (uint32_t i = 0; i < iter_count; ++i) {
        ski::bc::IterDesc iter;
        uint8_t two = 0;
        if (!in.str(iter.key_name) || !in.str(iter.value_name) ||
            !in.u8(two) || !in.u32(iter.key_slot) ||
            !in.u32(iter.value_slot)) {
            error = in.error;
            return false;
        }
        iter.two_vars = two != 0;
        proto->iters.push_back(std::move(iter));
    }

    uint32_t index_count = 0;
    if (!in.count(index_count)) {
        error = in.error;
        return false;
    }
    proto->index_ops.reserve(index_count);
    for (uint32_t i = 0; i < index_count; ++i) {
        ski::bc::IndexDesc index;
        uint32_t field_count = 0;
        uint8_t kind = 0;
        if (!in.str(index.base_name) || !in.count(field_count)) {
            error = in.error;
            return false;
        }
        index.fields.reserve(field_count);
        for (uint32_t j = 0; j < field_count; ++j) {
            uint8_t field = 0;
            if (!in.u8(field)) {
                error = in.error;
                return false;
            }
            index.fields.push_back(field != 0);
        }
        uint32_t slice_count = 0;
        if (!in.count(slice_count)) {
            error = in.error;
            return false;
        }
        index.slices.reserve(slice_count);
        for (uint32_t j = 0; j < slice_count; ++j) {
            uint8_t slice = 0;
            if (!in.u8(slice)) {
                error = in.error;
                return false;
            }
            index.slices.push_back(slice != 0);
        }
        uint16_t field_hint = 0;
        if (!in.u8(kind) || !in.u32(index.base_index) ||
            !in.u32(index.read_cache) || !in.u32(index.const_key) ||
            !in.u16(field_hint)) {
            error = in.error;
            return false;
        }
        index.base_kind = (ski::bc::IndexBaseKind)kind;
        index.field_hint = field_hint;
        proto->index_ops.push_back(std::move(index));
    }

    uint32_t store_back_count = 0;
    if (!in.count(store_back_count)) {
        error = in.error;
        return false;
    }
    proto->store_back_descs.reserve(store_back_count);
    for (uint32_t i = 0; i < store_back_count; ++i) {
        ski::bc::StoreBackDesc place;
        uint32_t slot_count = 0;
        if (!in.u32(place.index_desc) || !in.count(slot_count)) {
            error = in.error;
            return false;
        }
        place.index_slots.reserve(slot_count);
        for (uint32_t j = 0; j < slot_count; ++j) {
            uint32_t slot = 0;
            if (!in.u32(slot)) {
                error = in.error;
                return false;
            }
            place.index_slots.push_back(slot);
        }
        proto->store_back_descs.push_back(std::move(place));
    }

    /*
     * Index-read caches are rebuilt from the deserialized code and
     * descriptors; the payload never carries the mutable caches themselves.
     */
    uint32_t index_cache_slots = 0;
    for (const ski::bc::Instr &ins : proto->code) {
        const ski::bc::Op op = (ski::bc::Op)ins.op;
        uint32_t slot = UINT32_MAX;
        if (op == ski::bc::Op::GetIndexCached) {
            slot = ins.b;
        } else if (op == ski::bc::Op::GetIndexBaseCached) {
            if (ins.b >= proto->index_ops.size()) {
                error = "thread payload index descriptor is invalid";
                return false;
            }
            slot = proto->index_ops[ins.b].read_cache;
            if (slot == UINT32_MAX)
                continue;
        } else {
            continue;
        }
        if (slot >= kMaxCount) {
            error = "thread payload index cache is too large";
            return false;
        }
        index_cache_slots = std::max(index_cache_slots, slot + 1);
    }
    proto->index_read_ic.assign(index_cache_slots, {});

    return true;
}

bool read_proto_symbols(reader &in,
                        const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                        std::string &error) {
    uint32_t import_count = 0;
    if (!in.count(import_count)) {
        error = in.error;
        return false;
    }
    proto->imports.reserve(import_count);
    for (uint32_t i = 0; i < import_count; ++i) {
        ski::bc::ImportDesc import;
        if (!in.str(import.path) || !in.str(import.alias) ||
            !in.str(import.base)) {
            error = in.error;
            return false;
        }
        uint32_t selection_count = 0;
        if (!in.count(selection_count)) {
            error = in.error;
            return false;
        }
        import.selections.reserve(selection_count);
        for (uint32_t j = 0; j < selection_count; ++j) {
            ski::bc::ImportSelectionDesc sel;
            if (!in.str(sel.name) || !in.str(sel.alias) || !in.u32(sel.slot)) {
                error = in.error;
                return false;
            }
            import.selections.push_back(std::move(sel));
        }
        proto->imports.push_back(std::move(import));
    }

    uint32_t construct_count = 0;
    if (!in.count(construct_count)) {
        error = in.error;
        return false;
    }
    proto->constructs.reserve(construct_count);
    for (uint32_t i = 0; i < construct_count; ++i) {
        ski::bc::ConstructDesc construct;
        uint32_t field_count = 0;
        uint32_t spread_count = 0;
        uint32_t type_arg_count = 0;
        uint8_t is_ref = 0;
        if (!in.str(construct.source) || !in.str(construct.name) ||
            !in.str(construct.variant) || !in.u8(is_ref) ||
            !in.count(field_count)) {
            error = in.error;
            return false;
        }
        construct.is_ref = is_ref != 0;
        construct.fields.reserve(field_count);
        for (uint32_t j = 0; j < field_count; ++j) {
            std::string field;
            if (!in.str(field)) {
                error = in.error;
                return false;
            }
            construct.fields.push_back(std::move(field));
        }
        if (!in.count(spread_count)) {
            error = in.error;
            return false;
        }
        construct.spread.reserve(spread_count);
        for (uint32_t j = 0; j < spread_count; ++j) {
            uint8_t spread = 0;
            if (!in.u8(spread)) {
                error = in.error;
                return false;
            }
            construct.spread.push_back(spread != 0);
        }
        if (!in.count(type_arg_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < type_arg_count; ++j) {
            owned_type arg;
            if (active_hooks().read_type) {
                if (!active_hooks().read_type(in, arg, error))
                    return false;
            } else {
                error = "constructor type arguments need a type hook";
                return false;
            }
            if (!arg) {
                error = "invalid constructor type argument";
                return false;
            }
            construct.type_args.push_back(
                std::shared_ptr<const struct type_constraint>(
                    std::move(arg)));
        }
        proto->constructs.push_back(std::move(construct));
    }
    uint32_t field_or_enum_count = 0;
    if (!in.count(field_or_enum_count)) {
        error = in.error;
        return false;
    }
    proto->field_or_enum.reserve(field_or_enum_count);
    for (uint32_t i = 0; i < field_or_enum_count; ++i) {
        ski::bc::FieldOrEnumDesc field;
        if (!in.str(field.source) || !in.str(field.base) ||
            !in.str(field.field)) {
            error = in.error;
            return false;
        }
        proto->field_or_enum.push_back(std::move(field));
    }

    uint32_t call_count = 0;
    if (!in.count(call_count)) {
        error = in.error;
        return false;
    }
    proto->call_descs.reserve(call_count);
    for (uint32_t i = 0; i < call_count; ++i) {
        uint32_t spread_count = 0;
        if (!in.count(spread_count)) {
            error = in.error;
            return false;
        }
        ski::bc::CallDesc call;
        call.spread.reserve(spread_count);
        for (uint32_t j = 0; j < spread_count; ++j) {
            uint8_t spread = 0;
            if (!in.u8(spread)) {
                error = in.error;
                return false;
            }
            call.spread.push_back(spread != 0);
        }
        uint32_t type_arg_count = 0;
        if (!in.count(type_arg_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < type_arg_count; ++j) {
            owned_type arg;
            if (!active_hooks().read_type(in, arg, error))
                return false;
            if (!arg) {
                error = "invalid call-site type argument";
                return false;
            }
            call.type_args.push_back(
                std::shared_ptr<const struct type_constraint>(
                    std::move(arg)));
        }
        uint8_t method_write_back = 0;
        uint8_t scalar_direct = 0;
        uint8_t scalar_return_kind = 0;
        uint32_t scalar_param_count = 0;
        if (!in.str(call.method_name) ||
            !in.u8(method_write_back) ||
            !in.u64(call.static_args) ||
            !in.u8(scalar_direct) ||
            !in.u8(scalar_return_kind) ||
            !in.count(scalar_param_count)) {
            error = in.error;
            return false;
        }
        call.method_write_back = method_write_back != 0;
        call.scalar_direct = scalar_direct != 0;
        call.scalar_return_kind = scalar_return_kind;
        call.scalar_param_kinds.reserve(scalar_param_count);
        for (uint32_t j = 0; j < scalar_param_count; ++j) {
            uint8_t kind = 0;
            if (!in.u8(kind)) {
                error = in.error;
                return false;
            }
            call.scalar_param_kinds.push_back(kind);
        }
        proto->call_descs.push_back(std::move(call));
    }

    uint32_t pattern_count = 0;
    if (!in.count(pattern_count)) {
        error = in.error;
        return false;
    }
    proto->patterns.reserve(pattern_count);
    for (uint32_t i = 0; i < pattern_count; ++i) {
        ski::bc::PatternDesc pattern;
        if (!read_pattern(in, pattern, error))
            return false;
        proto->patterns.push_back(std::move(pattern));
    }

    uint32_t match_count = 0;
    if (!in.count(match_count)) {
        error = in.error;
        return false;
    }
    proto->match_arms.reserve(match_count);
    for (uint32_t i = 0; i < match_count; ++i) {
        uint32_t arm_count = 0;
        if (!in.count(arm_count)) {
            error = in.error;
            return false;
        }
        std::vector<ski::bc::MatchArmDesc> arms;
        arms.reserve(arm_count);
        for (uint32_t j = 0; j < arm_count; ++j) {
            ski::bc::MatchArmDesc arm;
            uint8_t guard = 0;
            if (!in.u32(arm.pattern) || !in.u8(guard)) {
                error = in.error;
                return false;
            }
            arm.has_guard = guard != 0;
            arms.push_back(arm);
        }
        proto->match_arms.push_back(std::move(arms));
    }

    return true;
}

bool read_proto_decl_meta(reader &in,
                          const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                          std::string &error) {
    uint32_t param_count = 0;
    if (!in.count(param_count)) {
        error = in.error;
        return false;
    }
    proto->param_names.reserve(param_count);
    for (uint32_t i = 0; i < param_count; ++i) {
        std::string name;
        if (!in.str(name)) {
            error = in.error;
            return false;
        }
        proto->param_names.push_back(std::move(name));
    }

    uint32_t param_type_count = 0;
    if (!in.count(param_type_count)) {
        error = in.error;
        return false;
    }
    proto->param_types.resize(param_type_count);
    for (uint32_t i = 0; i < param_type_count; ++i) {
        if (!active_hooks().read_type_value(in, proto->param_types[i],
                                            error))
            return false;
    }
    if (active_hooks().read_type_value &&
        !active_hooks().read_type_value(in, proto->return_type, error))
        return false;

    uint32_t generic_param_count = 0;
    if (!in.count(generic_param_count)) {
        error = in.error;
        return false;
    }
    proto->generic_params.reserve(generic_param_count);
    for (uint32_t i = 0; i < generic_param_count; ++i) {
        std::string name;
        if (!in.str(name)) {
            error = in.error;
            return false;
        }
        proto->generic_params.push_back(std::move(name));
    }

    uint32_t generic_constraint_count = 0;
    if (!in.count(generic_constraint_count)) {
        error = in.error;
        return false;
    }
    proto->generic_constraints.reserve(generic_constraint_count);
    for (uint32_t i = 0; i < generic_constraint_count; ++i) {
        std::string constraint;
        if (!in.str(constraint)) {
            error = in.error;
            return false;
        }
        proto->generic_constraints.push_back(std::move(constraint));
    }

    uint32_t upvalue_count = 0;
    if (!in.count(upvalue_count)) {
        error = in.error;
        return false;
    }
    proto->upvalues.reserve(upvalue_count);
    for (uint32_t i = 0; i < upvalue_count; ++i) {
        std::string name;
        if (!in.str(name)) {
            error = in.error;
            return false;
        }
        proto->upvalues.push_back(std::move(name));
    }

    uint8_t param_patterns_bound = 0;
    uint32_t param_pattern_count = 0;
    if (!in.u8(param_patterns_bound) || !in.count(param_pattern_count)) {
        error = in.error;
        return false;
    }
    proto->param_patterns_bound = param_patterns_bound != 0;
    proto->param_patterns.reserve(param_pattern_count);
    for (uint32_t i = 0; i < param_pattern_count; ++i) {
        uint32_t root = 0;
        if (!in.u32(root)) {
            error = in.error;
            return false;
        }
        proto->param_patterns.push_back(root);
    }

    uint32_t slot_count = 0;
    if (!in.count(slot_count)) {
        error = in.error;
        return false;
    }
    proto->slots.reserve(slot_count);
    for (uint32_t i = 0; i < slot_count; ++i) {
        ski::bc::SlotDesc slot;
        uint8_t is_const = 0;
        if (!in.str(slot.name) || !active_hooks().read_type_value(in, slot.type, error) ||
            !in.u8(is_const)) {
            error = error.empty() ? in.error : error;
            return false;
        }
        slot.is_const = is_const != 0;
        proto->slots.push_back(std::move(slot));
    }

    uint32_t decl_count = 0;
    if (!in.count(decl_count)) {
        error = in.error;
        return false;
    }
    proto->decls.reserve(decl_count);
    for (uint32_t i = 0; i < decl_count; ++i) {
        ski::bc::DeclDesc decl;
        uint8_t exported = 0;
        uint8_t is_const = 0;
        if (!in.str(decl.name) || !active_hooks().read_type_value(in, decl.type, error) ||
            !in.u8(exported) || !in.u8(is_const)) {
            error = error.empty() ? in.error : error;
            return false;
        }
        decl.exported = exported != 0;
        decl.is_const = is_const != 0;
        proto->decls.push_back(std::move(decl));
    }

    uint8_t flags[16] = {0};
    for (uint8_t &flag : flags) {
        if (!in.u8(flag)) {
            error = in.error;
            return false;
        }
    }
    uint8_t inout_self_unchanged = 0;
    if (!in.u8(inout_self_unchanged)) {
        error = in.error;
        return false;
    }
    uint8_t uses_block_scope_names = 0;
    if (!in.u8(uses_block_scope_names)) {
        error = in.error;
        return false;
    }
    proto->uses_names = flags[0] != 0;
    proto->uses_params = flags[1] != 0;
    proto->uses_defers = flags[2] != 0;
    proto->uses_slots = flags[3] != 0;
    proto->slots_direct_safe = flags[4] != 0;
    proto->params_direct = flags[5] != 0;
    proto->has_closures = flags[6] != 0;
    proto->uses_handlers = flags[7] != 0;
    proto->variadic = flags[8] != 0;
    proto->is_generator = flags[9] != 0;
    proto->is_method = flags[10] != 0;
    proto->fast_frame_blocked = flags[11] != 0;
    proto->inout_receiver = flags[12] != 0;
    proto->suppress_inout_capture = flags[13] != 0;
    proto->checks_return_type = flags[14] != 0;
    proto->may_need_type_env = flags[15] != 0;
    proto->inout_self_unchanged = inout_self_unchanged != 0;
    proto->uses_block_scope_names = uses_block_scope_names != 0;

    if (!in.u32(proto->nparams) || !in.u32(proto->required_params) ||
        !in.u32(proto->nlocals) || !in.u32(proto->max_stack)) {
        error = in.error;
        return false;
    }

    uint32_t depth_count = 0;
    if (!in.count(depth_count)) {
        error = in.error;
        return false;
    }
    proto->stack_depth.reserve(depth_count);
    for (uint32_t i = 0; i < depth_count; ++i) {
        uint32_t depth = 0;
        if (!in.u32(depth)) {
            error = in.error;
            return false;
        }
        proto->stack_depth.push_back((int)(int32_t)depth);
    }

    ski::bc::ScalarPlan &plan = proto->scalar_plan;
    uint8_t eligible = 0;
    uint8_t return_kind = 0;
    if (!in.u32(plan.version) || !in.u8(eligible) ||
        !in.u8(return_kind) ||
        plan.version != 1 || eligible > 1 || return_kind > 5) {
        error = in.error.empty() ? "invalid scalar plan" : in.error;
        return false;
    }
    plan.eligible = eligible != 0;
    plan.return_kind = (ski::bc::ScalarKind)return_kind;
    uint32_t scalar_param_count = 0;
    if (!in.count(scalar_param_count)) {
        error = in.error;
        return false;
    }
    plan.params.reserve(scalar_param_count);
    for (uint32_t i = 0; i < scalar_param_count; ++i) {
        ski::bc::ScalarParamInfo param;
        uint8_t kind = 0;
        uint8_t guard = 0;
        if (!in.u32(param.index) || !in.u8(kind) || !in.u8(guard) ||
            kind > 5 || guard > 1) {
            error = in.error.empty() ? "invalid scalar plan parameter"
                                     : in.error;
            return false;
        }
        param.kind = (ski::bc::ScalarKind)kind;
        param.entry_guard_required = guard != 0;
        plan.params.push_back(param);
    }
    uint32_t scalar_slot_count = 0;
    if (!in.count(scalar_slot_count)) {
        error = in.error;
        return false;
    }
    plan.slots.reserve(scalar_slot_count);
    for (uint32_t i = 0; i < scalar_slot_count; ++i) {
        ski::bc::ScalarSlotInfo slot;
        uint8_t kind = 0;
        uint8_t immutable = 0;
        if (!in.u32(slot.index) || !in.u8(kind) || !in.u8(immutable) ||
            kind > 5 || immutable > 1) {
            error = in.error.empty() ? "invalid scalar plan slot" : in.error;
            return false;
        }
        slot.kind = (ski::bc::ScalarKind)kind;
        slot.immutable = immutable != 0;
        plan.slots.push_back(slot);
    }
    uint32_t op_count = 0;
    if (!in.count(op_count)) {
        error = in.error;
        return false;
    }
    plan.ops.reserve(op_count);
    for (uint32_t i = 0; i < op_count; ++i) {
        ski::bc::ScalarOpInfo op;
        uint8_t lhs = 0;
        uint8_t rhs = 0;
        uint8_t result = 0;
        if (!in.u32(op.pc) || !in.u8(lhs) || !in.u8(rhs) ||
            !in.u8(result) || lhs > 5 || rhs > 5 || result > 5) {
            error = in.error.empty() ? "invalid scalar plan op" : in.error;
            return false;
        }
        op.lhs_kind = (ski::bc::ScalarKind)lhs;
        op.rhs_kind = (ski::bc::ScalarKind)rhs;
        op.result_kind = (ski::bc::ScalarKind)result;
        plan.ops.push_back(op);
    }

    return true;
}

bool read_proto_defers(reader &in,
                       const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                       std::string &error) {
    uint32_t struct_count = 0;
    if (!in.count(struct_count)) {
        error = in.error;
        return false;
    }
    proto->struct_decls.reserve(struct_count);
    for (uint32_t i = 0; i < struct_count; ++i) {
        ski::bc::StructDeclMeta decl;
        uint8_t exported = 0;
        uint32_t field_count = 0;
        uint32_t generic_param_count = 0;
        uint32_t generic_default_count = 0;
        uint32_t generic_constraint_count = 0;
        if (!in.str(decl.source) || !in.str(decl.module) || !in.str(decl.name) ||
            !in.u8(exported) || !in.count(generic_param_count)) {
            error = in.error;
            return false;
        }
        decl.exported = exported != 0;
        for (uint32_t j = 0; j < generic_param_count; ++j) {
            std::string param;
            if (!in.str(param)) {
                error = in.error;
                return false;
            }
            decl.generic_params.push_back(std::move(param));
        }
        if (!in.count(generic_default_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < generic_default_count; ++j) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            decl.generic_defaults.push_back(std::move(value));
        }
        if (!in.count(generic_constraint_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < generic_constraint_count; ++j) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            decl.generic_constraints.push_back(std::move(value));
        }
        if (!in.count(field_count)) {
            error = in.error;
            return false;
        }
        decl.fields.reserve(field_count);
        for (uint32_t j = 0; j < field_count; ++j) {
            ski::bc::DeclFieldMeta field;
            uint8_t flags = 0;
            if (!in.str(field.name) ||
                !active_hooks().read_type_value(in, field.type, error) ||
                !in.u8(flags) ||
                !active_hooks().read_function(in, field.default_code, error))
                return false;
            field.implicit_default = (flags & 1) != 0;
            field.type_omitted = (flags & 2) != 0;
            decl.fields.push_back(std::move(field));
        }
        proto->struct_decls.push_back(std::move(decl));
    }
    uint32_t enum_count = 0;
    if (!in.count(enum_count)) {
        error = in.error;
        return false;
    }
    proto->enum_decls.reserve(enum_count);
    for (uint32_t i = 0; i < enum_count; ++i) {
        ski::bc::EnumDeclMeta decl;
        uint8_t exported = 0;
        uint32_t variant_count = 0;
        uint32_t generic_param_count = 0;
        uint32_t generic_default_count = 0;
        uint32_t generic_constraint_count = 0;
        if (!in.str(decl.source) || !in.str(decl.module) || !in.str(decl.name) ||
            !in.u8(exported) || !in.count(generic_param_count)) {
            error = in.error;
            return false;
        }
        decl.exported = exported != 0;
        for (uint32_t j = 0; j < generic_param_count; ++j) {
            std::string param;
            if (!in.str(param)) {
                error = in.error;
                return false;
            }
            decl.generic_params.push_back(std::move(param));
        }
        if (!in.count(generic_default_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < generic_default_count; ++j) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            decl.generic_defaults.push_back(std::move(value));
        }
        if (!in.count(generic_constraint_count)) {
            error = in.error;
            return false;
        }
        for (uint32_t j = 0; j < generic_constraint_count; ++j) {
            std::string value;
            if (!in.str(value)) {
                error = in.error;
                return false;
            }
            decl.generic_constraints.push_back(std::move(value));
        }
        if (!in.count(variant_count)) {
            error = in.error;
            return false;
        }
        decl.variants.reserve(variant_count);
        for (uint32_t j = 0; j < variant_count; ++j) {
            ski::bc::EnumVariantMeta variant;
            uint32_t field_count = 0;
            if (!in.str(variant.name) || !in.count(field_count)) {
                error = in.error;
                return false;
            }
            variant.fields.reserve(field_count);
            for (uint32_t k = 0; k < field_count; ++k) {
                ski::bc::DeclFieldMeta field;
                uint8_t flags = 0;
                if (!in.str(field.name) ||
                    !active_hooks().read_type_value(in, field.type, error) ||
                    !in.u8(flags) ||
                    !active_hooks().read_function(in, field.default_code, error))
                    return false;
                field.implicit_default = (flags & 1) != 0;
                field.type_omitted = (flags & 2) != 0;
                variant.fields.push_back(std::move(field));
            }
            decl.variants.push_back(std::move(variant));
        }
        proto->enum_decls.push_back(std::move(decl));
    }
    uint32_t protocol_count = 0;
    if (!in.count(protocol_count)) {
        error = in.error;
        return false;
    }
    proto->protocol_decls.reserve(protocol_count);
    for (uint32_t i = 0; i < protocol_count; ++i) {
        ski::bc::ProtocolDeclMeta decl;
        uint8_t exported = 0;
        uint32_t method_count = 0;
        uint32_t protocol_param_count = 0;
        uint32_t protocol_constraint_count = 0;
        if (!in.str(decl.source) || !in.str(decl.module) ||
            !in.str(decl.name) || !in.u8(exported) ||
            !in.count(protocol_param_count)) {
            error = in.error;
            return false;
        }
        decl.exported = exported != 0;
        decl.generic_params.reserve(protocol_param_count);
        for (uint32_t j = 0; j < protocol_param_count; ++j) {
            std::string param;
            if (!in.str(param)) {
                error = in.error;
                return false;
            }
            decl.generic_params.push_back(std::move(param));
        }
        if (!in.count(protocol_constraint_count)) {
            error = in.error;
            return false;
        }
        decl.generic_constraints.reserve(protocol_constraint_count);
        for (uint32_t j = 0; j < protocol_constraint_count; ++j) {
            std::string constraint;
            if (!in.str(constraint)) {
                error = in.error;
                return false;
            }
            decl.generic_constraints.push_back(std::move(constraint));
        }
        if (!in.count(method_count)) {
            error = in.error;
            return false;
        }
        decl.methods.reserve(method_count);
        for (uint32_t j = 0; j < method_count; ++j) {
            ski::bc::ProtocolMethodMeta method;
            uint32_t param_count = 0;
            if (!in.str(method.name) || !in.count(param_count)) {
                error = in.error;
                return false;
            }
            method.params.reserve(param_count);
            for (uint32_t k = 0; k < param_count; ++k) {
                ski::bc::ProtocolParamMeta param;
                uint8_t variadic = 0;
                uint8_t has_default = 0;
                uint8_t inout_receiver = 0;
                if (!in.str(param.name) ||
                    !active_hooks().read_type_value(in, param.type, error) ||
                    !in.u8(variadic) || !in.u8(has_default) ||
                    !in.u8(inout_receiver)) {
                    error = in.error;
                    return false;
                }
                param.variadic = variadic != 0;
                param.has_default = has_default != 0;
                param.inout_receiver = inout_receiver != 0;
                method.params.push_back(std::move(param));
            }
            owned_type return_type;
            if (!active_hooks().read_type(in, return_type, error))
                return false;
            method.return_type = std::move(return_type);
            if (!active_hooks().read_function(in, method.code, error))
                return false;
            decl.methods.push_back(std::move(method));
        }
        proto->protocol_decls.push_back(std::move(decl));
    }
    uint32_t impl_count = 0;
    if (!in.count(impl_count)) {
        error = in.error;
        return false;
    }
    proto->impl_decls.reserve(impl_count);
    for (uint32_t i = 0; i < impl_count; ++i) {
        ski::bc::ImplDeclMeta decl;
        uint8_t has_protocol = 0;
        uint32_t method_count = 0;
        if (!in.str(decl.source) || !in.str(decl.type_name) ||
            !in.str(decl.protocol_name) || !in.u8(has_protocol) ||
            !in.count(method_count)) {
            error = in.error;
            return false;
        }
        decl.has_protocol = has_protocol != 0;
        decl.methods.reserve(method_count);
        for (uint32_t j = 0; j < method_count; ++j) {
            ski::bc::DeclMethodMeta method;
            if (!in.str(method.name) ||
                !active_hooks().read_function(in, method.code, error))
                return false;
            decl.methods.push_back(std::move(method));
        }
        proto->impl_decls.push_back(std::move(decl));
    }

    uint32_t defer_count = 0;
    if (!in.count(defer_count)) {
        error = in.error;
        return false;
    }
    proto->defer_protos.reserve(defer_count);
    for (uint32_t i = 0; i < defer_count; ++i) {
        uint8_t present = 0;
        if (!in.u8(present)) {
            error = in.error;
            return false;
        }
        if (!present) {
            proto->defer_protos.push_back(nullptr);
            continue;
        }
        std::shared_ptr<ski::bc::BytecodeIr> defer;
        if (!read_proto_ref(in, defer, error))
            return false;
        proto->defer_protos.push_back(std::move(defer));
    }
    uint32_t defer_capture_count = 0;
    if (!in.count(defer_capture_count)) {
        error = in.error;
        return false;
    }
    proto->defer_captures.reserve(defer_capture_count);
    for (uint32_t i = 0; i < defer_capture_count; ++i) {
        uint32_t capture_count = 0;
        if (!in.count(capture_count)) {
            error = in.error;
            return false;
        }
        std::vector<ski::bc::DeferCapture> captures;
        captures.reserve(capture_count);
        for (uint32_t j = 0; j < capture_count; ++j) {
            ski::bc::DeferCapture capture;
            uint8_t kind = 0;
            if (!in.str(capture.name) || !in.u8(kind) ||
                !in.u32(capture.index)) {
                error = in.error;
                return false;
            }
            capture.kind = (ski::bc::DeferCaptureKind)kind;
            captures.push_back(std::move(capture));
        }
        proto->defer_captures.push_back(std::move(captures));
    }

    if (proto->locs.size() != proto->code.size()) {
        error = "thread payload location table does not match bytecode";
        return false;
    }
    if (g_state->metadata_only)
        return true;
    std::string verify_error;
    if (!ski::bc::verify(*proto, verify_error)) {
        error = "invalid thread payload bytecode: " + verify_error;
        return false;
    }
    return true;
}

bool read_proto_packages(reader &in, ski::bc::BytecodeIr &proto,
                         std::string &error) {
    uint32_t count = 0;
    if (!in.count(count)) {
        error = in.error;
        return false;
    }
    proto.packages.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        ski::bc::PackageDesc package;
        uint8_t has_body = 0;
        if (!in.str(package.name) || !in.u8(has_body)) {
            error = in.error;
            return false;
        }
        if (has_body) {
            std::shared_ptr<ski::bc::BytecodeIr> body;
            if (!read_proto_ref(in, body, error))
                return false;
            package.body = std::move(body);
        }
        proto.packages.push_back(std::move(package));
    }
    return true;
}

bool read_proto_body(reader &in,
                     const std::shared_ptr<ski::bc::BytecodeIr> &proto,
                     std::string &error) {
    if (!(read_proto_core(in, proto, error) &&
          read_proto_meta(in, proto, error) &&
          read_proto_symbols(in, proto, error) &&
          /* The reader's meta/symbols split spans the writer's meta
           * section, so packages follow symbols to keep the byte order
           * identical. */
          read_proto_packages(in, *proto, error) &&
          read_proto_decl_meta(in, proto, error) &&
          read_proto_defers(in, proto, error)))
        return false;
    proto->returns_exact = bytecode_ir_returns_exact(*proto);
    return true;
}


} // namespace

bool write_proto(writer &out, const BytecodeIr &proto,
                 const bytecode_ir_codec_hooks &hooks, std::string &error) {
    codec_scope scope(hooks);
    /* The root is object 0 so a nested node can point back to it. */
    g_state->write_ids.emplace(&proto, g_state->next_id++);
    return write_proto_body(out, proto, error);
}

bool read_proto(reader &in, std::shared_ptr<BytecodeIr> &proto,
                const bytecode_ir_codec_hooks &hooks, std::string &error) {
    codec_scope scope(hooks);
    proto = std::make_shared<BytecodeIr>();
    g_state->read_objects.push_back(proto);
    return read_proto_body(in, proto, error);
}

bool write_bytecode_ir_metadata(writer &out, const BytecodeIr &proto,
                          const bytecode_ir_codec_hooks &hooks,
                          std::string &error) {
    codec_scope scope(hooks);
    g_state->metadata_only = true;
    return write_proto_body(out, proto, error);
}

bool read_bytecode_ir_metadata(reader &in, std::shared_ptr<BytecodeIr> &proto,
                         const bytecode_ir_codec_hooks &hooks,
                         std::string &error) {
    codec_scope scope(hooks);
    g_state->metadata_only = true;
    proto = std::make_shared<BytecodeIr>();
    g_state->read_objects.push_back(proto);
    if (!read_proto_body(in, proto, error))
        return false;
    proto->returns_exact = false;
    return true;
}

} // namespace codec
} // namespace bc
} // namespace ski
