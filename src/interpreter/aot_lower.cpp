#include "aot_lower.h"

#include "aot_scalar_lower.h"
#include "ipc_native_protocol.h"
#include "native_provider.h"
#include "bytecode_ir_codec.h"
#include "static_type.h"
#include "structeval.h"
#include "thread_transfer_codec.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ski {
namespace aot {

namespace {

bool fail(std::string &error, const char *message) {
    error = message;
    return false;
}

/* One entry of the lowered operand stack.  `owned` values must be released
 * by the generated code; borrowed values belong to the caller. */
struct stack_item {
    std::string reg;
    bool owned = false;
    int direct_callee_site = -1;
    int fused_method_site = -1;
    bool gc_safe = false;
    bool release_noop = false;
};

const char *binary_char(ski::bc::Op op) {
    switch (op) {
        case ski::bc::Op::Add: return "+";
        case ski::bc::Op::Sub: return "-";
        case ski::bc::Op::Mul: return "*";
        case ski::bc::Op::Div: return "/";
        case ski::bc::Op::Mod: return "%";
        case ski::bc::Op::BitAnd: return "&";
        case ski::bc::Op::BitOr: return "|";
        case ski::bc::Op::BitXor: return "^";
        case ski::bc::Op::Shl: return "s";
        case ski::bc::Op::Shr: return "r";
        case ski::bc::Op::Ushr: return "z";
        case ski::bc::Op::ListConcatSelf:
        case ski::bc::Op::StringAppendSelf: return "+";
        default: return nullptr;
    }
}

std::string llvm_string_literal(const std::string &text) {
    std::string out;
    for (unsigned char c : text) {
        if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
            out.push_back((char)c);
        } else {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\%02X", c);
            out += buffer;
        }
    }
    return out;
}

const char *slot_binary_char(std::uint8_t opcode) {
    switch ((ski::bc::Op)opcode) {
        case ski::bc::Op::Add: return "+";
        case ski::bc::Op::Sub: return "-";
        case ski::bc::Op::Mul: return "*";
        case ski::bc::Op::Div: return "/";
        case ski::bc::Op::Mod: return "%";
        case ski::bc::Op::BitAnd: return "&";
        case ski::bc::Op::BitOr: return "|";
        case ski::bc::Op::BitXor: return "^";
        case ski::bc::Op::Shl: return "s";
        case ski::bc::Op::Shr: return "r";
        case ski::bc::Op::Ushr: return "z";
        case ski::bc::Op::ListConcatSelf:
        case ski::bc::Op::StringAppendSelf: return "+";
        default: return nullptr;
    }
}

bool is_branch(ski::bc::Op op) {
    return op == ski::bc::Op::CmpJump ||
           op == ski::bc::Op::JumpIfFalse ||
           op == ski::bc::Op::JumpIfTrue;
}

bool op_requires_location(ski::bc::Op op) {
    switch (op) {
        case ski::bc::Op::Nop:
        case ski::bc::Op::LoadNull:
        case ski::bc::Op::LoadConst:
        case ski::bc::Op::LoadParam:
        case ski::bc::Op::LoadSlot:
        case ski::bc::Op::ClearSlot:
        case ski::bc::Op::LoadUpvalue:
        case ski::bc::Op::Pop:
        case ski::bc::Op::Dup:
        case ski::bc::Op::Swap:
        case ski::bc::Op::EnterHandlerBody:
        case ski::bc::Op::LeaveHandlerBody:
            return false;
        default:
            return true;
    }
}

} // namespace

namespace {

bool lower_function_generic(const ski::bc::BytecodeIr &bytecode_ir,
                            const std::string &symbol,
                            std::string &function_out, std::string &error) {
    function_out.clear();
    error.clear();
    /* Every branch target, plus the fall-through edge of a conditional. */
    std::unordered_set<std::uint32_t> targets;
    for (std::size_t pc = 0; pc < bytecode_ir.code.size(); ++pc) {
        const ski::bc::Op op = (ski::bc::Op)bytecode_ir.code[pc].op;
        if (is_branch(op)) {
            targets.insert(bytecode_ir.code[pc].b);
            targets.insert((std::uint32_t)pc + 1);
        } else if (op == ski::bc::Op::Jump) {
            targets.insert(bytecode_ir.code[pc].b);
        } else if (op == ski::bc::Op::IterNext) {
            targets.insert(bytecode_ir.code[pc].b);
            targets.insert((std::uint32_t)pc + 1);
        } else if (op == ski::bc::Op::PushFailHandler ||
                   op == ski::bc::Op::PushRecoverHandler) {
            targets.insert(bytecode_ir.code[pc].b);
        }
    }

    /* The VM exposes a variadic function's rest parameter as one more
     * parameter than the fixed list recorded in the BytecodeIr. */
    const std::size_t nparams =
        (std::size_t)bytecode_ir.nparams + (bytecode_ir.variadic ? 1 : 0);
    const std::size_t slot_count =
        bytecode_ir.slots.size() > (std::size_t)bytecode_ir.nlocals
            ? bytecode_ir.slots.size()
            : (std::size_t)bytecode_ir.nlocals;
    bool fast_globals_ok =
        !bytecode_ir.is_method && !bytecode_ir.inout_receiver &&
        !bytecode_ir.has_closures && !bytecode_ir.uses_defers &&
        !bytecode_ir.uses_handlers && !bytecode_ir.is_generator && !bytecode_ir.variadic &&
        bytecode_ir.upvalues.empty() && bytecode_ir.param_patterns.empty() &&
        bytecode_ir.patterns.empty();
    if (fast_globals_ok) {
        for (const ski::bc::Instr &ins : bytecode_ir.code) {
            switch ((ski::bc::Op)ins.op) {
                case ski::bc::Op::Call:
                case ski::bc::Op::TailCall:
                case ski::bc::Op::CallSpread:
                case ski::bc::Op::CallMethod:
                case ski::bc::Op::Import:
                case ski::bc::Op::DeclarePackage:
                case ski::bc::Op::DeclareStruct:
                case ski::bc::Op::DeclareEnum:
                case ski::bc::Op::DeclareProtocol:
                case ski::bc::Op::DeclareImpl:
                case ski::bc::Op::DefineName:
                case ski::bc::Op::BindName:
                case ski::bc::Op::BindFunc:
                case ski::bc::Op::CheckRedefine:
                case ski::bc::Op::ExportName:
                case ski::bc::Op::DeferPush:
                case ski::bc::Op::Yield:
                    fast_globals_ok = false;
                    break;
                default:
                    break;
            }
            if (!fast_globals_ok)
                break;
        }
    }
    bool has_safepoint_site = false;
    for (std::size_t spc = 0; spc < bytecode_ir.code.size(); ++spc) {
        const ski::bc::Op sop = (ski::bc::Op)bytecode_ir.code[spc].op;
        if (sop == ski::bc::Op::IterNext) {
            has_safepoint_site = true;
            break;
        }
        if ((is_branch(sop) || sop == ski::bc::Op::Jump) &&
            bytecode_ir.code[spc].b <= spc) {
            has_safepoint_site = true;
            break;
        }
    }
    bool has_field_sites = false;
    for (const ski::bc::Instr &ins : bytecode_ir.code) {
        const ski::bc::Op fop = (ski::bc::Op)ins.op;
        if (fop == ski::bc::Op::GetFieldName ||
            fop == ski::bc::Op::GetIndexBaseCached) {
            has_field_sites = true;
            break;
        }
    }
    const std::size_t root_capacity =
        (std::size_t)bytecode_ir.max_stack * 2 + 64;
    std::string prologue;
    prologue += "  %ret_slot = alloca ptr\n";
    prologue += "  store ptr null, ptr %ret_slot\n";
    prologue += "  %error_slot = alloca ptr\n";
    prologue += "  %root_buffer = alloca [" +
                std::to_string(root_capacity) + " x ptr]\n";
    std::string hoisted_allocas;
    auto hoisted_alloc = [&](const std::string &name,
                             const std::string &element_type,
                             std::size_t count) {
        hoisted_allocas += "  " + name + " = alloca [" +
                           std::to_string(count) + " x " + element_type +
                           "]\n";
        return name;
    };
    const std::string fast_ctx_type =
        "{ ptr, ptr, ptr, ptr, ptr, ptr, i64, i64, i64, i64, i64, i64, "
        "i64, i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, "
        "i64, i64, i64, i64, i64, i64, ptr, ptr, i64, ptr, ptr }";
    auto emit_fast_field_load = [&](int index, const std::string &reg,
                                    const char *type) {
        if (index == 0) {
            prologue += "  " + reg + " = load " + type + ", ptr %fast_ctx\n";
            return;
        }
        const std::string ptr_name =
            "%fast_ctx_p" + std::to_string(index);
        prologue += "  " + ptr_name + " = getelementptr " +
                    fast_ctx_type + ", ptr %fast_ctx, i32 0, i32 " +
                    std::to_string(index) + "\n";
        prologue += "  " + reg + " = load " + type + ", ptr " + ptr_name +
                    "\n";
    };
    prologue += "  %fast_ctx = call ptr %fast_frame_enter(ptr %args, i64 " +
                std::to_string(nparams) + ", i64 " +
                std::to_string(slot_count) + ")\n";
    emit_fast_field_load(34, "%frame", "ptr");
    emit_fast_field_load(0, "%fast_params", "ptr");
    emit_fast_field_load(1, "%fast_slots", "ptr");
    emit_fast_field_load(2, "%fast_free_head_addr", "ptr");
    emit_fast_field_load(3, "%fast_free_count_addr", "ptr");
    emit_fast_field_load(4, "%fast_small_ints", "ptr");
    emit_fast_field_load(5, "%fast_stats_addr", "ptr");
    emit_fast_field_load(6, "%fast_type_off", "i64");
    emit_fast_field_load(7, "%fast_int_val_off", "i64");
    emit_fast_field_load(8, "%fast_int_interned_off", "i64");
    emit_fast_field_load(9, "%fast_int_size", "i64");
    emit_fast_field_load(10, "%fast_int_tag", "i64");
    emit_fast_field_load(11, "%fast_small_min", "i64");
    emit_fast_field_load(12, "%fast_small_max", "i64");
    emit_fast_field_load(13, "%fast_max_free", "i64");
    if (has_safepoint_site) {
        emit_fast_field_load(14, "%fast_interrupt_addr", "ptr");
        emit_fast_field_load(15, "%fast_cancel_addr", "ptr");
        emit_fast_field_load(16, "%fast_exec_init_addr", "ptr");
        emit_fast_field_load(17, "%fast_exec_deadline_addr", "ptr");
        emit_fast_field_load(18, "%fast_gc_pending_addr", "ptr");
        emit_fast_field_load(19, "%fast_gc_scope_budget_addr", "ptr");
        emit_fast_field_load(20, "%fast_gc_cell_alloc_addr", "ptr");
        emit_fast_field_load(21, "%fast_gc_cell_budget_addr", "ptr");
        emit_fast_field_load(22, "%fast_gc_ref_alloc_addr", "ptr");
        emit_fast_field_load(23, "%fast_gc_stress_addr", "ptr");
        emit_fast_field_load(33, "%fast_poll_addr", "ptr");
    }
    if (has_field_sites) {
        emit_fast_field_load(24, "%fast_struct_def_off", "i64");
        emit_fast_field_load(25, "%fast_struct_payload_off", "i64");
        emit_fast_field_load(26, "%fast_payload_fields_off", "i64");
        emit_fast_field_load(27, "%fast_field_data_off", "i64");
        emit_fast_field_load(28, "%fast_field_size_off", "i64");
        emit_fast_field_load(29, "%fast_struct_type_tag", "i64");
        emit_fast_field_load(30, "%fast_struct_gen_addr", "ptr");
        prologue += "  %fast_field_cache = call ptr %fast_field_cache_init()\n";
        emit_fast_field_load(32, "%fast_frame_serial", "i64");
        prologue += "  %fast_struct_tag_i32 = trunc i64 %fast_struct_type_tag to i32\n";
    }
    prologue += "  %fast_int_tag_i32 = trunc i64 %fast_int_tag to i32\n";
    prologue += "  %fast_stats_byte = load i8, ptr %fast_stats_addr\n";
    prologue += "  %fast_stats_on = icmp ne i8 %fast_stats_byte, 0\n";

    const std::size_t iter_count = bytecode_ir.iters.size();
    /* Slot-backed frames do not need runtime block scopes unless names,
     * defers, handlers, patterns, or iterators can observe them. */
    const bool elide_block_scopes =
        fast_globals_ok ||
        (!bytecode_ir.uses_block_scope_names && !bytecode_ir.uses_defers &&
         !bytecode_ir.uses_handlers && bytecode_ir.param_patterns.empty() &&
         bytecode_ir.patterns.empty() && bytecode_ir.iters.empty());
    std::string globals;
    int string_id = 0;
    auto intern_string = [&](const std::string &text) {
        const std::string name =
            "@" + symbol + "_str" + std::to_string(string_id++);
        globals += name + " = private unnamed_addr constant [" +
                   std::to_string(text.size() + 1) + " x i8] c\"" +
                   llvm_string_literal(text) + "\\00\"\n";
        return name;
    };

    if (iter_count > 0) {
        const std::string count = std::to_string(iter_count);
        prologue += "  %iter_values = alloca [" + count + " x ptr]\n";
        prologue += "  %iter_handles = alloca [" + count + " x ptr]\n";
        for (std::size_t i = 0; i < iter_count; ++i) {
            const std::string index = std::to_string(i);
            prologue += "  %iter_value_slot" + index +
                        " = getelementptr [" + count + " x ptr], ptr "
                        "%iter_values, i64 0, i64 " + index + "\n";
            prologue += "  store ptr null, ptr %iter_value_slot" + index +
                        "\n";
            prologue += "  %iter_handle_slot" + index +
                        " = getelementptr [" + count + " x ptr], ptr "
                        "%iter_handles, i64 0, i64 " + index + "\n";
            prologue += "  store ptr null, ptr %iter_handle_slot" + index +
                        "\n";
            prologue += "  %iter_key_slot" + index + " = alloca ptr\n";
            prologue += "  store ptr null, ptr %iter_key_slot" + index +
                        "\n";
            prologue += "  %iter_item_slot" + index + " = alloca ptr\n";
            prologue += "  store ptr null, ptr %iter_item_slot" + index +
                        "\n";
        }
    }

    std::string body;
    std::vector<stack_item> stack;
    int next = 0;
    auto emit_root_push_regs =
        [&](const std::vector<std::string> &regs) -> bool {
        std::vector<std::string> live;
        live.reserve(regs.size());
        for (const std::string &reg : regs) {
            if (!reg.empty() && reg != "null")
                live.push_back(reg);
        }
        if (live.empty())
            return false;
        if (live.size() > root_capacity) {
            /* The operand-stack estimate should cover all live values; keep
             * a defensive cap so malformed Protos still produce valid IR. */
            live.resize(root_capacity);
        }
        const std::string id = std::to_string(next++);
        for (std::size_t i = 0; i < live.size(); ++i) {
            const std::string slot =
                "%root_slot" + id + "_" + std::to_string(i);
            body += "  " + slot + " = getelementptr [" +
                    std::to_string(root_capacity) + " x ptr], ptr "
                    "%root_buffer, i64 0, i64 " + std::to_string(i) + "\n";
            body += "  store ptr " + live[i] + ", ptr " + slot + "\n";
        }
        body += "  call void %frame_roots_push(ptr %frame, ptr "
                "%root_buffer, i64 " + std::to_string(live.size()) + ")\n";
        return true;
    };
    auto emit_root_push = [&](const std::vector<std::string> &extra) -> bool {
        std::vector<std::string> regs;
        regs.reserve(stack.size() + extra.size());
        for (const stack_item &item : stack)
            regs.push_back(item.reg);
        regs.insert(regs.end(), extra.begin(), extra.end());
        return emit_root_push_regs(regs);
    };
    auto emit_root_pop = [&](bool pushed) {
        if (pushed)
            body += "  call void %frame_roots_pop(ptr %frame)\n";
    };
    auto constraint_gc_safe = [](const struct type_constraint &type) {
        switch (type.kind) {
            case TYPE_INT:
            case TYPE_FLOAT:
            case TYPE_BOOL:
            case TYPE_CHAR:
            case TYPE_BYTE:
            case TYPE_STRING:
            case TYPE_BYTES:
            case TYPE_TENSOR:
            case TYPE_NULL:
                return true;
            default:
                return false;
        }
    };
    auto constant_gc_safe = [](const ski::bc::Constant &constant) {
        if (constant.kind != ski::bc::ConstantKind::Value ||
            !constant.value)
            return true;
        switch (constant.value->type) {
            case T_int:
            case T_float:
            case T_bool:
            case T_char:
            case T_byte:
            case T_string:
            case T_bytes:
            case T_tensor:
            case T_null:
                return true;
            default:
                return false;
        }
    };
    auto emit_root_push_filtered =
        [&](const std::vector<const stack_item *> &extra_items,
            const std::vector<std::string> &extra_regs = {}) -> bool {
        std::vector<std::string> regs;
        for (const stack_item &item : stack) {
            if (!item.gc_safe && !item.reg.empty() && item.reg != "null")
                regs.push_back(item.reg);
        }
        for (const stack_item *item : extra_items) {
            if (item && !item->gc_safe && !item->reg.empty() &&
                item->reg != "null")
                regs.push_back(item->reg);
        }
        for (const std::string &reg : extra_regs) {
            if (!reg.empty() && reg != "null")
                regs.push_back(reg);
        }
        if (regs.empty())
            return false;
        return emit_root_push_regs(regs);
    };
    auto materialize_constant = [&](std::uint32_t index,
                                    std::string &reg) -> bool {
        if (index >= bytecode_ir.consts.size())
            return false;
        const ski::bc::Constant &constant = bytecode_ir.consts[index];
        if (constant.kind != ski::bc::ConstantKind::Value ||
            !constant.value)
            return false;
        const struct value_t *value = constant.value.get();
        reg = "%v" + std::to_string(next++);
        switch (value->type) {
            case T_int:
                body += "  " + reg + " = call ptr %make_int(i64 " +
                        std::to_string(
                            ((struct int_value_t *)value)->value) +
                        ")\n";
                return true;
            case T_float: {
                char buffer[64];
                std::snprintf(buffer, sizeof(buffer), "%.17g",
                              ((struct float_value_t *)value)->value);
                std::string literal = buffer;
                const std::size_t exponent = literal.find_first_of("eE");
                const std::size_t dot = literal.find('.');
                if (dot == std::string::npos ||
                    (exponent != std::string::npos && dot > exponent)) {
                    if (exponent == std::string::npos)
                        literal += ".0";
                    else
                        literal.insert(exponent, ".0");
                }
                body += "  " + reg + " = call ptr %make_float(double " +
                        literal + ")\n";
                return true;
            }
            case T_bool:
                body += "  " + reg + " = call ptr %make_bool(i64 " +
                        std::to_string(
                            ((struct bool_value_t *)value)->value ? 1 : 0) +
                        ")\n";
                return true;
            case T_null:
                body += "  " + reg + " = call ptr %null_value()\n";
                return true;
            case T_builtin:
                body += "  " + reg + " = call ptr %make_builtin(i64 " +
                        std::to_string(
                            ((struct builtin_value_t *)value)->functype) +
                        ")\n";
                return true;
            case T_char:
                body += "  " + reg + " = call ptr %make_char(i64 " +
                        std::to_string(
                            ((struct char_value_t *)value)->value) +
                        ")\n";
                return true;
            case T_byte:
                body += "  " + reg + " = call ptr %make_byte(i64 " +
                        std::to_string(
                            ((struct byte_value_t *)value)->value) +
                        ")\n";
                return true;
            case T_string: {
                const char *text =
                    ((struct string_value_t *)value)->value;
                const std::string data = text ? text : "";
                const std::string global = intern_string(data);
                body += "  " + reg + " = call ptr %make_string(ptr " +
                        global + ", i64 " + std::to_string(data.size()) +
                        ")\n";
                return true;
            }
            case T_bytes: {
                const std::string data =
                    ((const struct bytes_value_t *)value)->value.read();
                const std::string global = intern_string(data);
                body += "  " + reg + " = call ptr %make_bytes(ptr " +
                        global + ", i64 " + std::to_string(data.size()) +
                        ")\n";
                return true;
            }
            default:
                return false;
        }
    };
    std::unordered_map<std::uint32_t, std::string> cached_constants;
    std::vector<std::string> cached_constant_regs;
    auto constant_is_singleton = [](const ski::bc::Constant &constant) {
        if (constant.kind != ski::bc::ConstantKind::Value ||
            !constant.value)
            return true;
        const struct value_t *value = constant.value.get();
        switch (value->type) {
            case T_bool:
            case T_null:
            case T_byte:
                return true;
            case T_char:
                return ((struct char_value_t *)value)->value < 256;
            case T_int: {
                const long long n = ((struct int_value_t *)value)->value;
                return n >= kSmallIntMin && n <= kSmallIntMax;
            }
            default:
                return false;
        }
    };
    /* Materialize immutable value constants once per function; they stay
     * borrowed on the operand stack and are released at cleanup. */
    {
        std::vector<std::uint32_t> used_constants;
        for (const ski::bc::Instr &instruction : bytecode_ir.code) {
            const ski::bc::Op op = (ski::bc::Op)instruction.op;
            if (op != ski::bc::Op::LoadConst &&
                op != ski::bc::Op::BinarySlotConst)
                continue;
            if (instruction.b < bytecode_ir.consts.size() &&
                bytecode_ir.consts[instruction.b].kind ==
                    ski::bc::ConstantKind::Value &&
                bytecode_ir.consts[instruction.b].value)
                used_constants.push_back(instruction.b);
        }
        for (const ski::bc::IndexDesc &desc : bytecode_ir.index_ops) {
            if (desc.const_key >= bytecode_ir.consts.size() ||
                bytecode_ir.consts[desc.const_key].kind !=
                    ski::bc::ConstantKind::Value ||
                !bytecode_ir.consts[desc.const_key].value)
                continue;
            const struct value_t *value =
                bytecode_ir.consts[desc.const_key].value.get();
            if (!desc.fields.empty() && desc.fields[0] &&
                value->type == T_string)
                continue; /* emitted as a raw-name field access */
            used_constants.push_back(desc.const_key);
        }
        std::sort(used_constants.begin(), used_constants.end());
        used_constants.erase(
            std::unique(used_constants.begin(), used_constants.end()),
            used_constants.end());
        for (std::uint32_t index : used_constants) {
            std::string reg;
            if (!materialize_constant(index, reg))
                continue;
            cached_constants.emplace(index, reg);
            cached_constant_regs.push_back(reg);
        }
    }

    struct fast_global_site {
        std::string cell;
        std::string literal;
        long long length = 0;
        long long slot = 0;
    };
    std::unordered_map<std::string, fast_global_site> fast_global_sites;
    auto fast_global_key = [](long long slot, const std::string &name) {
        return std::to_string(slot) + "\x1f" + name;
    };

    struct fused_operand_desc {
        int kind = 0; /* 0 slot, 1 param, 2 const */
        std::uint32_t index = 0;
    };
    auto fused_operand_gc_safe = [&](const fused_operand_desc &operand) {
        if (operand.kind == 2) {
            if (operand.index >= bytecode_ir.consts.size())
                return false;
            return constant_gc_safe(bytecode_ir.consts[operand.index]);
        }
        if (operand.kind == 0) {
            if (operand.index >= bytecode_ir.slots.size())
                return false;
            return constraint_gc_safe(bytecode_ir.slots[operand.index].type);
        }
        if (operand.kind == 1) {
            if (operand.index >= bytecode_ir.param_types.size())
                return false;
            return constraint_gc_safe(bytecode_ir.param_types[operand.index]);
        }
        return false;
    };
    struct fused_compare_desc {
        fused_operand_desc lhs;
        fused_operand_desc rhs;
        int compare_op = 0;
        bool is_jump = false;
        bool jump_true = false;
        bool safe_no_error = false;
        std::uint32_t compare_pc = 0;
        std::uint32_t target_pc = 0;
    };
    struct fused_index_desc {
        fused_operand_desc base;
        fused_operand_desc key;
        std::uint32_t index_pc = 0;
        bool is_field = false;
    };
    struct fused_binary_desc {
        fused_operand_desc lhs;
        fused_operand_desc rhs;
        int op_char = 0;
        std::uint32_t binary_pc = 0;
    };
    struct fused_field_desc {
        fused_operand_desc base;
        std::uint32_t field_pc = 0;
        std::uint32_t name_index = 0;
        long long hint = 0;
    };
    std::unordered_map<std::uint32_t, fused_compare_desc> fused_compares;
    std::unordered_map<std::uint32_t, fused_index_desc> fused_indexes;
    std::unordered_map<std::uint32_t, fused_binary_desc> fused_binaries;
    std::unordered_map<std::uint32_t, fused_field_desc> fused_fields;
    {
        auto fusable_load = [&](const ski::bc::Instr &ins,
                                fused_operand_desc &out) -> bool {
            switch ((ski::bc::Op)ins.op) {
                case ski::bc::Op::LoadSlot:
                    if (slot_count == 0 || ins.b >= slot_count)
                        return false;
                    out = {0, ins.b};
                    return true;
                case ski::bc::Op::LoadParam:
                    if (ins.b >= nparams)
                        return false;
                    out = {1, ins.b};
                    return true;
                case ski::bc::Op::LoadConst:
                    if (cached_constants.find(ins.b) ==
                        cached_constants.end())
                        return false;
                    out = {2, ins.b};
                    return true;
                default:
                    return false;
            }
        };
        auto compare_op_for = [](ski::bc::Op op, int &out) -> bool {
            switch (op) {
                case ski::bc::Op::CmpEq: out = 4; return true;
                case ski::bc::Op::CmpNe: out = 3; return true;
                case ski::bc::Op::CmpLt: out = 2; return true;
                case ski::bc::Op::CmpLe: out = 6; return true;
                case ski::bc::Op::CmpGt: out = 1; return true;
                case ski::bc::Op::CmpGe: out = 5; return true;
                default: return false;
            }
        };
        auto operand_kind = [&](const fused_operand_desc &operand) -> int {
            int kind = 0;
            if (operand.kind == 2) {
                if (operand.index >= bytecode_ir.consts.size())
                    return 0;
                const struct value_t *value =
                    bytecode_ir.consts[operand.index].value.get();
                if (!value)
                    return 0;
                switch (value->type) {
                    case T_int: return 1;
                    case T_float: return 2;
                    case T_byte: return 3;
                    case T_char: return 4;
                    case T_string: return 5;
                    default: return 0;
                }
            }
            if (operand.kind == 0) {
                if (operand.index >= bytecode_ir.slots.size())
                    return 0;
                const struct type_constraint &type =
                    bytecode_ir.slots[operand.index].type;
                if (type.nullable)
                    return 0;
                switch (type.kind) {
                    case TYPE_INT: return 1;
                    case TYPE_FLOAT: return 2;
                    case TYPE_BYTE: return 3;
                    case TYPE_CHAR: return 4;
                    case TYPE_STRING: return 5;
                    default: return 0;
                }
            }
            return kind;
        };
        for (std::size_t pc = 0; pc + 2 < bytecode_ir.code.size(); ++pc) {
            fused_operand_desc lhs;
            fused_operand_desc rhs;
            if (!fusable_load(bytecode_ir.code[pc], lhs) ||
                !fusable_load(bytecode_ir.code[pc + 1], rhs))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const ski::bc::Instr &cmp = bytecode_ir.code[pc + 2];
            const ski::bc::Op cmp_op = (ski::bc::Op)cmp.op;
            fused_compare_desc desc;
            if (cmp_op == ski::bc::Op::CmpJump) {
                desc.compare_op = cmp.flags & 0x7f;
                if (desc.compare_op < 1 || desc.compare_op > 6)
                    continue;
                desc.is_jump = true;
                desc.jump_true = (cmp.flags & 0x80) != 0;
                desc.target_pc = cmp.b;
            } else if (!compare_op_for(cmp_op, desc.compare_op)) {
                continue;
            }
            desc.lhs = lhs;
            desc.rhs = rhs;
            desc.compare_pc = (std::uint32_t)(pc + 2);
            const int left_kind = operand_kind(lhs);
            desc.safe_no_error =
                left_kind != 0 && left_kind == operand_kind(rhs);
            fused_compares.emplace((std::uint32_t)pc, desc);
        }
        for (std::size_t pc = 0; pc + 2 < bytecode_ir.code.size(); ++pc) {
            fused_operand_desc base;
            fused_operand_desc key;
            if (!fusable_load(bytecode_ir.code[pc], base) ||
                !fusable_load(bytecode_ir.code[pc + 1], key))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const ski::bc::Op index_op =
                (ski::bc::Op)bytecode_ir.code[pc + 2].op;
            bool is_field = false;
            if (index_op == ski::bc::Op::GetField) {
                is_field = true;
            } else if (index_op != ski::bc::Op::GetIndex &&
                       index_op != ski::bc::Op::GetIndexCached) {
                continue;
            }
            fused_index_desc desc;
            desc.base = base;
            desc.key = key;
            desc.index_pc = (std::uint32_t)(pc + 2);
            desc.is_field = is_field;
            fused_indexes.emplace((std::uint32_t)pc, desc);
        }
        for (std::size_t pc = 0; pc + 2 < bytecode_ir.code.size(); ++pc) {
            fused_operand_desc lhs;
            fused_operand_desc rhs;
            if (!fusable_load(bytecode_ir.code[pc], lhs) ||
                !fusable_load(bytecode_ir.code[pc + 1], rhs))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const char *op_char =
                binary_char((ski::bc::Op)bytecode_ir.code[pc + 2].op);
            if (!op_char)
                continue;
            fused_binary_desc desc;
            desc.lhs = lhs;
            desc.rhs = rhs;
            desc.op_char = (int)(unsigned char)*op_char;
            desc.binary_pc = (std::uint32_t)(pc + 2);
            fused_binaries.emplace((std::uint32_t)pc, desc);
        }
        for (std::size_t pc = 0; pc + 1 < bytecode_ir.code.size(); ++pc) {
            if (targets.count((std::uint32_t)(pc + 1)))
                continue;
            const ski::bc::Instr &field_ins = bytecode_ir.code[pc + 1];
            if ((ski::bc::Op)field_ins.op != ski::bc::Op::GetFieldName)
                continue;
            if (field_ins.b >= bytecode_ir.consts.size() ||
                bytecode_ir.consts[field_ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                continue;
            fused_operand_desc base;
            if (!fusable_load(bytecode_ir.code[pc], base))
                continue;
            fused_field_desc desc;
            desc.base = base;
            desc.field_pc = (std::uint32_t)(pc + 1);
            desc.name_index = field_ins.b;
            desc.hint = (long long)field_ins.a;
            fused_fields.emplace((std::uint32_t)pc, desc);
        }
    }

    if (fast_globals_ok) {
        for (const ski::bc::Instr &ins : bytecode_ir.code) {
            const ski::bc::Op op = (ski::bc::Op)ins.op;
            if (op != ski::bc::Op::LoadName &&
                op != ski::bc::Op::LoadGlobal &&
                op != ski::bc::Op::StoreName &&
                op != ski::bc::Op::StoreGlobal &&
                op != ski::bc::Op::CompoundName &&
                op != ski::bc::Op::CompoundGlobal &&
                op != ski::bc::Op::IncDecName &&
                op != ski::bc::Op::IncDecGlobal)
                continue;
            if (ins.b >= bytecode_ir.consts.size() ||
                bytecode_ir.consts[ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                continue;
            const std::string &name = bytecode_ir.consts[ins.b].name;
            const std::string key =
                fast_global_key((long long)ins.a, name);
            if (fast_global_sites.count(key))
                continue;
            fast_global_site site;
            site.length = (long long)name.size();
            site.slot = (long long)ins.a;
            site.literal = intern_string(name);
            const std::string cell =
                "%fast_gcell" + std::to_string(fast_global_sites.size());
            prologue += "  " + cell + " = call ptr %fast_global_cell(i64 " +
                        std::to_string(site.slot) + ", ptr " +
                        site.literal + ", i64 " +
                        std::to_string(site.length) + ")\n";
            site.cell = cell;
            fast_global_sites.emplace(key, std::move(site));
        }
    }

    struct boxed_direct_site {
        std::uint32_t load_pc = 0;
        std::uint32_t call_pc = 0;
        long long slot = 0;
        std::uint32_t name_index = 0;
        std::uint32_t argc = 0;
        bool frame_load = false;
        int frame_kind = 0;
        std::uint32_t frame_index = 0;
        bool stable_borrow = false;
    };
    std::vector<boxed_direct_site> boxed_direct_sites;
    std::unordered_map<std::uint32_t, std::uint32_t> boxed_direct_by_load;
    std::unordered_map<std::uint32_t, std::uint32_t> boxed_direct_by_call;
    const bool has_stack_depth =
        bytecode_ir.stack_depth.size() >= bytecode_ir.code.size();
    auto boxed_direct_stack_ok =
        [&](std::uint32_t load_pc, std::uint32_t call_pc,
            std::uint32_t argc) -> bool {
        if (!has_stack_depth || load_pc >= bytecode_ir.code.size() ||
            call_pc >= bytecode_ir.code.size())
            return false;
        const int base = bytecode_ir.stack_depth[load_pc];
        if (base < 0 ||
            bytecode_ir.stack_depth[call_pc] !=
                base + 1 + (int)argc)
            return false;
        for (std::uint32_t j = load_pc + 1; j < call_pc; ++j) {
            const ski::bc::Op jop =
                (ski::bc::Op)bytecode_ir.code[j].op;
            if (jop == ski::bc::Op::Pop || jop == ski::bc::Op::Dup ||
                jop == ski::bc::Op::Swap)
                return false;
            if (bytecode_ir.stack_depth[j] < base + 1 ||
                bytecode_ir.stack_depth[j + 1] < base + 2)
                return false;
        }
        return true;
    };
    auto boxed_direct_callee_stable = [&](std::uint32_t load_pc,
                                           std::uint32_t call_pc) {
        if (call_pc <= load_pc || call_pc > bytecode_ir.code.size())
            return false;
        for (std::uint32_t j = load_pc + 1; j < call_pc; ++j) {
            if (targets.count(j))
                return false;
            switch ((ski::bc::Op)bytecode_ir.code[j].op) {
                case ski::bc::Op::LoadSlot:
                case ski::bc::Op::LoadParam:
                case ski::bc::Op::LoadConst:
                case ski::bc::Op::LoadNull:
                case ski::bc::Op::Add:
                case ski::bc::Op::Sub:
                case ski::bc::Op::Mul:
                case ski::bc::Op::Div:
                case ski::bc::Op::Mod:
                case ski::bc::Op::BitAnd:
                case ski::bc::Op::BitOr:
                case ski::bc::Op::BitXor:
                case ski::bc::Op::Shl:
                case ski::bc::Op::Shr:
                case ski::bc::Op::Ushr:
                case ski::bc::Op::Neg:
                case ski::bc::Op::Not:
                case ski::bc::Op::CmpEq:
                case ski::bc::Op::CmpNe:
                case ski::bc::Op::CmpLt:
                case ski::bc::Op::CmpLe:
                case ski::bc::Op::CmpGt:
                case ski::bc::Op::CmpGe:
                case ski::bc::Op::GetIndexBaseCached:
                case ski::bc::Op::GetIndexCached:
                case ski::bc::Op::GetField:
                case ski::bc::Op::GetFieldName:
                    break;
                default:
                    return false;
            }
        }
        return true;
    };
    if (has_stack_depth) {
        std::vector<std::uint32_t> pending_loads;
        for (std::size_t pc = 0; pc < bytecode_ir.code.size(); ++pc) {
            const ski::bc::Instr &ins = bytecode_ir.code[pc];
            const ski::bc::Op op = (ski::bc::Op)ins.op;
            if ((op == ski::bc::Op::LoadGlobal ||
                 op == ski::bc::Op::LoadName) &&
                (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0) {
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0 &&
                    ins.b < bytecode_ir.consts.size())
                    pending_loads.push_back((std::uint32_t)pc);
                continue;
            }
            if (op != ski::bc::Op::Call &&
                op != ski::bc::Op::TailCall)
                continue;
            if ((ins.flags & ski::bc::kInstrFlagScalarDirectCall) == 0)
                continue;
            if (pending_loads.empty())
                continue;
            const std::uint32_t load_pc = pending_loads.back();
            pending_loads.pop_back();
            if (op != ski::bc::Op::Call)
                continue;
            if (ins.a >= bytecode_ir.call_descs.size() ||
                !bytecode_ir.call_descs[ins.a].scalar_direct)
                continue;
            if ((ins.flags & (1u | 4u | 8u)) != 0)
                continue;
            if (targets.count((std::uint32_t)pc))
                continue;
            const ski::bc::Instr &load_ins = bytecode_ir.code[load_pc];
            const ski::bc::Op load_op =
                (ski::bc::Op)load_ins.op;
            if ((load_op != ski::bc::Op::LoadGlobal &&
                 load_op != ski::bc::Op::LoadName) ||
                load_ins.b >= bytecode_ir.consts.size() ||
                bytecode_ir.consts[load_ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                continue;
            bool safe = true;
            for (std::size_t j = load_pc + 1; j < pc; ++j) {
                if (targets.count((std::uint32_t)j)) {
                    safe = false;
                    break;
                }
                switch ((ski::bc::Op)bytecode_ir.code[j].op) {
                    case ski::bc::Op::Jump:
                    case ski::bc::Op::CmpJump:
                    case ski::bc::Op::JumpIfFalse:
                    case ski::bc::Op::JumpIfTrue:
                    case ski::bc::Op::Return:
                    case ski::bc::Op::TailCall:
                    case ski::bc::Op::Yield:
                    case ski::bc::Op::Fail:
                    case ski::bc::Op::Pass:
                    case ski::bc::Op::Recover:
                    case ski::bc::Op::PushFailHandler:
                    case ski::bc::Op::PushRecoverHandler:
                    case ski::bc::Op::PopHandler:
                    case ski::bc::Op::PopHandlers:
                    case ski::bc::Op::EnterHandlerBody:
                    case ski::bc::Op::LeaveHandlerBody:
                    case ski::bc::Op::ControlBreak:
                    case ski::bc::Op::ControlContinue:
                    case ski::bc::Op::RuntimeError:
                    case ski::bc::Op::PushScope:
                    case ski::bc::Op::PopScope:
                    case ski::bc::Op::DeferPush:
                    case ski::bc::Op::IterNew:
                    case ski::bc::Op::IterNext:
                    case ski::bc::Op::IterEnd:
                    case ski::bc::Op::SwitchCheck:
                    case ski::bc::Op::CaseMatch:
                    case ski::bc::Op::MatchBegin:
                    case ski::bc::Op::MatchTest:
                    case ski::bc::Op::MatchBind:
                    case ski::bc::Op::Pop:
                    case ski::bc::Op::Dup:
                    case ski::bc::Op::Swap:
                        safe = false;
                        break;
                    default:
                        break;
                }
                if (!safe)
                    break;
            }
            if (!safe ||
                !boxed_direct_stack_ok(load_pc, (std::uint32_t)pc,
                                       ins.b))
                continue;
            boxed_direct_site site;
            site.load_pc = load_pc;
            site.call_pc = (std::uint32_t)pc;
            site.slot = load_op == ski::bc::Op::LoadGlobal
                            ? (long long)load_ins.a
                            : -1LL;
            site.name_index = load_ins.b;
            site.argc = ins.b;
            site.stable_borrow = boxed_direct_callee_stable(
                load_pc, (std::uint32_t)pc);
            const std::uint32_t site_index =
                (std::uint32_t)boxed_direct_sites.size();
            boxed_direct_sites.push_back(site);
            boxed_direct_by_load.emplace(load_pc, site_index);
            boxed_direct_by_call.emplace((std::uint32_t)pc, site_index);
        }
    }

    if (has_stack_depth) {
        for (std::size_t load_pc = 0; load_pc < bytecode_ir.code.size();
             ++load_pc) {
            if (boxed_direct_by_load.count((std::uint32_t)load_pc))
                continue;
            const ski::bc::Instr &load_ins = bytecode_ir.code[load_pc];
            const ski::bc::Op load_op =
                (ski::bc::Op)load_ins.op;
            if (load_op != ski::bc::Op::LoadSlot &&
                load_op != ski::bc::Op::LoadParam)
                continue;
            const int base_depth = bytecode_ir.stack_depth[load_pc];
            if (base_depth < 0)
                continue;
            for (std::size_t pc = load_pc + 1;
                 pc < bytecode_ir.code.size(); ++pc) {
                const int height = bytecode_ir.stack_depth[pc];
                if (height < 0)
                    break;
                if (targets.count((std::uint32_t)pc))
                    break;
                const ski::bc::Instr &ins = bytecode_ir.code[pc];
                const ski::bc::Op op = (ski::bc::Op)ins.op;
                switch (op) {
                    case ski::bc::Op::Jump:
                    case ski::bc::Op::CmpJump:
                    case ski::bc::Op::JumpIfFalse:
                    case ski::bc::Op::JumpIfTrue:
                    case ski::bc::Op::Return:
                    case ski::bc::Op::TailCall:
                    case ski::bc::Op::Yield:
                    case ski::bc::Op::Fail:
                    case ski::bc::Op::Pass:
                    case ski::bc::Op::Recover:
                    case ski::bc::Op::PushFailHandler:
                    case ski::bc::Op::PushRecoverHandler:
                    case ski::bc::Op::PopHandler:
                    case ski::bc::Op::PopHandlers:
                    case ski::bc::Op::EnterHandlerBody:
                    case ski::bc::Op::LeaveHandlerBody:
                    case ski::bc::Op::ControlBreak:
                    case ski::bc::Op::ControlContinue:
                    case ski::bc::Op::RuntimeError:
                    case ski::bc::Op::PushScope:
                    case ski::bc::Op::PopScope:
                    case ski::bc::Op::DeferPush:
                    case ski::bc::Op::IterNew:
                    case ski::bc::Op::IterNext:
                    case ski::bc::Op::IterEnd:
                    case ski::bc::Op::SwitchCheck:
                    case ski::bc::Op::CaseMatch:
                    case ski::bc::Op::MatchBegin:
                    case ski::bc::Op::MatchTest:
                    case ski::bc::Op::MatchBind:
                    case ski::bc::Op::Pop:
                    case ski::bc::Op::Dup:
                    case ski::bc::Op::Swap:
                        goto frame_site_next_load;
                    default:
                        break;
                }
                if (height < base_depth + 1)
                    break;
                if (op == ski::bc::Op::Call) {
                    const std::uint32_t argc = ins.b;
                    if ((ins.flags & (1u | 2u | 4u | 8u)) == 0 &&
                        boxed_direct_stack_ok(
                            (std::uint32_t)load_pc,
                            (std::uint32_t)pc, argc) &&
                        !boxed_direct_by_call.count(
                            (std::uint32_t)pc)) {
                        if ((load_op == ski::bc::Op::LoadSlot &&
                             load_ins.b >= slot_count) ||
                            (load_op == ski::bc::Op::LoadParam &&
                             load_ins.b >= nparams))
                            break;
                        boxed_direct_site site;
                        site.load_pc = (std::uint32_t)load_pc;
                        site.call_pc = (std::uint32_t)pc;
                        site.argc = argc;
                        site.frame_load = true;
                        site.frame_kind =
                            load_op == ski::bc::Op::LoadSlot ? 0 : 1;
                        site.frame_index = load_ins.b;
                        site.stable_borrow = boxed_direct_callee_stable(
                            (std::uint32_t)load_pc, (std::uint32_t)pc);
                        const std::uint32_t site_index =
                            (std::uint32_t)boxed_direct_sites.size();
                        boxed_direct_sites.push_back(site);
                        boxed_direct_by_load.emplace(
                            (std::uint32_t)load_pc, site_index);
                        boxed_direct_by_call.emplace(
                            (std::uint32_t)pc, site_index);
                        break;
                    }
                }
                if (pc + 1 >= bytecode_ir.code.size() ||
                    bytecode_ir.stack_depth[pc + 1] < base_depth + 2)
                    break;
            }
        frame_site_next_load:;
        }
    }

    struct fused_method_site {
        std::uint32_t load_pc = 0;
        std::uint32_t call_pc = 0;
        long long slot = 0;
        std::uint32_t argc = 0;
    };
    std::vector<fused_method_site> fused_method_sites;
    std::unordered_map<std::uint32_t, std::uint32_t> fused_method_by_load;
    std::unordered_map<std::uint32_t, std::uint32_t> fused_method_by_call;
    if (has_stack_depth) {
        for (std::size_t pc = 0; pc < bytecode_ir.code.size(); ++pc) {
            const ski::bc::Instr &load = bytecode_ir.code[pc];
            if ((ski::bc::Op)load.op != ski::bc::Op::LoadSlot ||
                load.flags != 0 || load.b >= slot_count)
                continue;
            const int depth = bytecode_ir.stack_depth[pc];
            if (depth < 0)
                continue;
            std::uint32_t argc = 0;
            bool found = false;
            fused_method_site site;
            for (std::size_t q = pc + 1; q < bytecode_ir.code.size(); ++q) {
                if (targets.count((std::uint32_t)q))
                    break;
                if (bytecode_ir.stack_depth.size() <= q ||
                    bytecode_ir.stack_depth[q] < 0)
                    break;
                const ski::bc::Instr &ins = bytecode_ir.code[q];
                const ski::bc::Op qop = (ski::bc::Op)ins.op;
                if (qop == ski::bc::Op::CallMethod) {
                    if (bytecode_ir.stack_depth[q] != depth + 1 + (int)argc ||
                        ins.a != argc || (ins.flags & ~1u) != 0 ||
                        ins.b >= bytecode_ir.consts.size() ||
                        bytecode_ir.consts[ins.b].kind !=
                            ski::bc::ConstantKind::Name)
                        break;
                    if (q + 1 < bytecode_ir.code.size() &&
                        q + 1 < bytecode_ir.stack_depth.size() &&
                        bytecode_ir.stack_depth[q + 1] != depth + 1)
                        break;
                    site.load_pc = (std::uint32_t)pc;
                    site.call_pc = (std::uint32_t)q;
                    site.slot = (long long)load.b;
                    site.argc = argc;
                    found = true;
                    break;
                }
                if (qop != ski::bc::Op::LoadSlot &&
                    qop != ski::bc::Op::LoadParam &&
                    qop != ski::bc::Op::LoadConst &&
                    qop != ski::bc::Op::LoadNull)
                    break;
                if (bytecode_ir.stack_depth[q] != depth + 1 + (int)argc)
                    break;
                ++argc;
            }
            if (!found)
                continue;
            const std::uint32_t index =
                (std::uint32_t)fused_method_sites.size();
            fused_method_sites.push_back(site);
            fused_method_by_load.emplace(site.load_pc, index);
            fused_method_by_call.emplace(site.call_pc, index);
        }
    }
    std::unordered_set<std::uint32_t> borrowed_arg_loads;
    if (has_stack_depth &&
        !bytecode_ir.has_closures && !bytecode_ir.uses_defers && !bytecode_ir.inout_receiver) {
        auto pure_between = [&](ski::bc::Op bop) {
            switch (bop) {
                case ski::bc::Op::LoadSlot:
                case ski::bc::Op::LoadParam:
                case ski::bc::Op::LoadConst:
                case ski::bc::Op::LoadNull:
                case ski::bc::Op::Add:
                case ski::bc::Op::Sub:
                case ski::bc::Op::Mul:
                case ski::bc::Op::Div:
                case ski::bc::Op::Mod:
                case ski::bc::Op::BitAnd:
                case ski::bc::Op::BitOr:
                case ski::bc::Op::BitXor:
                case ski::bc::Op::Shl:
                case ski::bc::Op::Shr:
                case ski::bc::Op::Ushr:
                case ski::bc::Op::Neg:
                case ski::bc::Op::Not:
                case ski::bc::Op::CmpEq:
                case ski::bc::Op::CmpNe:
                case ski::bc::Op::CmpLt:
                case ski::bc::Op::CmpLe:
                case ski::bc::Op::CmpGt:
                case ski::bc::Op::CmpGe:
                case ski::bc::Op::GetIndexBaseCached:
                case ski::bc::Op::GetFieldName:
                    return true;
                default:
                    return false;
            }
        };
        for (std::size_t pc = 0; pc < bytecode_ir.code.size(); ++pc) {
            const ski::bc::Instr &load = bytecode_ir.code[pc];
            const ski::bc::Op lop = (ski::bc::Op)load.op;
            if (lop != ski::bc::Op::LoadSlot &&
                lop != ski::bc::Op::LoadParam)
                continue;
            const int depth_before = bytecode_ir.stack_depth[pc];
            if (depth_before < 0)
                continue;
            const int depth = depth_before + 1;
            bool marked = false;
            for (std::size_t q = pc + 1; q < bytecode_ir.code.size(); ++q) {
                if (targets.count((std::uint32_t)q))
                    break;
                if (q >= bytecode_ir.stack_depth.size() ||
                    bytecode_ir.stack_depth[q] < depth)
                    break;
                const ski::bc::Instr &ins = bytecode_ir.code[q];
                const ski::bc::Op qop = (ski::bc::Op)ins.op;
                if (qop == ski::bc::Op::Call) {
                    const int argc = (int)ins.b;
                    const int callee_index =
                        bytecode_ir.stack_depth[q] - argc - 1;
                    if (depth - 1 >= callee_index + 1 &&
                        depth - 1 < bytecode_ir.stack_depth[q] &&
                        q + 1 < bytecode_ir.stack_depth.size() &&
                        bytecode_ir.stack_depth[q + 1] < depth &&
                        (ins.flags & (1u | 2u | 4u | 8u)) == 0) {
                        borrowed_arg_loads.insert((std::uint32_t)pc);
                        marked = true;
                    }
                    break;
                }
                if (!pure_between(qop))
                    break;
                if (q + 1 >= bytecode_ir.stack_depth.size() ||
                    bytecode_ir.stack_depth[q + 1] < depth)
                    break;
                (void)marked;
            }
        }
    }
    auto index_base_address =
        [&](const ski::bc::IndexDesc &desc,
            std::string &address) -> bool {
        switch (desc.base_kind) {
            case ski::bc::IndexBaseKind::Param:
                if (desc.base_index >= nparams)
                    return fail(error, "index base out of range");
                address = "%v" + std::to_string(next++);
                body += "  " + address +
                        " = call ptr %frame_param_address(ptr %frame, i64 " +
                        std::to_string(desc.base_index) + ")\n";
                return true;
            case ski::bc::IndexBaseKind::Slot:
                if (slot_count == 0 || desc.base_index >= slot_count)
                    return fail(error, "index base out of range");
                address = "%v" + std::to_string(next++);
                body += "  " + address +
                        " = call ptr %frame_slot_address(ptr %frame, i64 " +
                        std::to_string(desc.base_index) + ")\n";
                return true;
            case ski::bc::IndexBaseKind::Upvalue:
                address = "%v" + std::to_string(next++);
                body += "  " + address +
                        " = call ptr %upvalue_address(i64 " +
                        std::to_string(desc.base_index) + ")\n";
                return true;
            case ski::bc::IndexBaseKind::Global:
            case ski::bc::IndexBaseKind::Name: {
                const std::string &name = desc.base_name;
                const std::string global = intern_string(name);
                const std::string name_reg = "%v" + std::to_string(next++);
                body += "  " + name_reg +
                        " = call ptr %make_string(ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ")\n";
                address = "%v" + std::to_string(next++);
                const std::string slot =
                    desc.base_kind == ski::bc::IndexBaseKind::Global
                        ? std::to_string(desc.base_index)
                        : std::string("-1");
                body += "  " + address +
                        " = call ptr %global_address(i64 " + slot +
                        ", ptr " + name_reg + ")\n";
                body += "  call void %release_value(ptr " + name_reg +
                        ")\n";
                return true;
            }
            default:
                return fail(error, "invalid index base");
        }
    };
    bool reachable = true;
    struct incoming_item {
        std::string block;
        stack_item item;
    };
    std::unordered_map<std::uint32_t,
                       std::vector<std::vector<incoming_item>>>
        incoming;
    struct native_handler_state {
        std::vector<stack_item> stack;
        std::uint32_t target = 0;
        long long kind = 0;
    };
    std::vector<native_handler_state> handler_states;
    std::string current_block = "entry";
    auto record_edge = [&](std::uint32_t target,
                           const std::vector<stack_item> &state) -> bool {
        auto inserted = incoming.try_emplace(target);
        std::vector<std::vector<incoming_item>> &positions =
            inserted.first->second;
        /* A recorded edge may legitimately carry an empty stack; the map
         * entry itself marks that the target was seen. */
        if (inserted.second)
            positions.resize(state.size());
        else if (positions.size() != state.size())
            return false;
        for (std::size_t i = 0; i < state.size(); ++i) {
            std::vector<incoming_item> &entries = positions[i];
            if (!entries.empty() && entries.back().block == current_block)
                entries.back().item = state[i];
            else
                entries.push_back({current_block, state[i]});
        }
        return true;
    };
    std::unordered_map<std::uint32_t, std::vector<native_handler_state>>
        handler_merges;
    auto same_handlers = [](const std::vector<native_handler_state> &a,
                            const std::vector<native_handler_state> &b) {
        if (a.size() != b.size())
            return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i].kind != b[i].kind || a[i].target != b[i].target ||
                a[i].stack.size() != b[i].stack.size())
                return false;
            for (std::size_t j = 0; j < a[i].stack.size(); ++j) {
                if (a[i].stack[j].reg != b[i].stack[j].reg ||
                    a[i].stack[j].owned != b[i].stack[j].owned)
                    return false;
            }
        }
        return true;
    };
    auto record_state = [&](std::uint32_t target,
                            const std::vector<stack_item> &state) -> bool {
        if (!record_edge(target, state))
            return false;
        auto found = handler_merges.find(target);
        if (found == handler_merges.end()) {
            handler_merges.emplace(target, handler_states);
            return true;
        }
        return same_handlers(found->second, handler_states);
    };
    auto branch_to_handler_value = [&](long long kind,
                                       stack_item error_value) -> bool {
        if (!error_value.owned) {
            const std::string copy = "%v" + std::to_string(next++);
            body += "  " + copy + " = call ptr %dup_value(ptr " +
                    error_value.reg + ")\n";
            error_value.reg = copy;
            error_value.owned = true;
        }
        std::size_t index = handler_states.size();
        while (index > 0 && handler_states[index - 1].kind != kind)
            --index;
        if (index == 0) {
            (void)emit_root_push({error_value.reg});
            body += "  call void %rethrow_unwind(ptr %frame, ptr " +
                    error_value.reg + ", i64 " + std::to_string(kind) +
                    ")\n";
            for (const std::string &ccr : cached_constant_regs)
                body += "  call void %release_value(ptr " + ccr + ")\n";
            body += "  ret ptr null\n";
            reachable = false;
            return true;
        }
        const native_handler_state handler = handler_states[index - 1];
        handler_states.resize(index - 1);
        if (kind == 0) {
            /* fail/pass operands become error values; a recover value is an
             * ordinary result and is passed through unchanged. */
            const std::string normalized = "%v" + std::to_string(next++);
            body += "  " + normalized +
                    " = call ptr %normalize_error_value(ptr " +
                    error_value.reg + ", i64 0)\n";
            error_value.reg = normalized;
        }
        std::vector<stack_item> edge = handler.stack;
        edge.push_back(error_value);
        if (!record_state(handler.target, edge))
            return false;
        std::vector<std::string> roots{error_value.reg};
        for (const stack_item &item : handler.stack)
            roots.push_back(item.reg);
        const bool rooted = emit_root_push(roots);
        /* Operands/temporaries pushed after this handler was installed are
         * abandoned when control transfers to the handler target.  Release
         * owned entries above the saved handler stack so error paths do not
         * leak them. */
        if (stack.size() > handler.stack.size()) {
            for (std::size_t i = handler.stack.size(); i < stack.size(); ++i) {
                if (stack[i].owned) {
                    body += "  call void %release_value(ptr " +
                            stack[i].reg + ")\n";
                }
            }
        }
        body += "  call void %handler_fail(ptr %frame, i64 " +
                std::to_string(kind) + ")\n";
        emit_root_pop(rooted);
        body += "  br label %L" + std::to_string(handler.target) + "\n";
        reachable = false;
        return true;
    };
    auto branch_to_handler = [&](long long kind) -> bool {
        if (stack.empty())
            return false;
        const stack_item item = stack.back();
        stack.pop_back();
        return branch_to_handler_value(kind, item);
    };
    auto emit_value_failure_check = [&](const std::string &reg) -> bool {
        const std::string id = std::to_string(next++);
        const std::string failed = "%failchk" + id;
        body += "  " + failed + " = icmp eq ptr " + reg + ", null\n";
        body += "  br i1 " + failed + ", label %Lfailchk" + id +
                ", label %Lokchk" + id + "\n";
        body += "Lfailchk" + id + ":\n";
        current_block = "Lfailchk" + id;
        const std::string err = "%v" + std::to_string(next++);
        body += "  " + err + " = call ptr %failure_value()\n";
        const std::vector<native_handler_state> saved_handlers =
            handler_states;
        bool has_handler = false;
        for (const native_handler_state &state : handler_states) {
            if (state.kind == 0) {
                has_handler = true;
                break;
            }
        }
        if (has_handler) {
            if (!branch_to_handler_value(0, {err, true}))
                return false;
        } else {
            (void)emit_root_push({err});
            body += "  call void %rethrow_unwind(ptr %frame, ptr " + err +
                    ", i64 0)\n";
            for (const std::string &ccr : cached_constant_regs)
                body += "  call void %release_value(ptr " + ccr + ")\n";
            body += "  ret ptr null\n";
            reachable = false;
        }
        handler_states = saved_handlers;
        body += "Lokchk" + id + ":\n";
        current_block = "Lokchk" + id;
        reachable = true;
        return true;
    };
    int emitted_loc_line = -1;
    int emitted_loc_column = -1;
    int lazy_loc_line = 0;
    int lazy_loc_column = 0;
    auto emit_lazy_location = [&]() {
        if (lazy_loc_line > 0) {
            body += "  call void %set_location(i64 " +
                    std::to_string(lazy_loc_line) + ", i64 " +
                    std::to_string(lazy_loc_column) + ")\n";
        }
    };
    auto emit_safepoint = [&]() -> bool {
        const std::string id = std::to_string(next++);
        const std::string status = "%sf" + id;
        const std::string failed = "%sf_fail" + id;
        const std::string fail_block = "Lsf_fail" + id;
        const std::string ok_block = "Lsf_ok" + id;
        if (has_safepoint_site) {
            const std::string full_block = "Lsf_full" + id;
            const std::string poll = "%sf_poll" + id;
            const std::string poll_dec = "%sf_pdec" + id;
            const std::string poll_due = "%sf_pdue" + id;
            body += "  " + poll + " = load i64, ptr %fast_poll_addr\n";
            body += "  " + poll_dec + " = sub i64 " + poll + ", 1\n";
            body += "  store i64 " + poll_dec + ", ptr %fast_poll_addr\n";
            body += "  " + poll_due + " = icmp eq i64 " + poll_dec +
                    ", 0\n";
            body += "  br i1 " + poll_due + ", label %" + full_block +
                    ", label %" + ok_block + "\n";
            body += full_block + ":\n";
            body += "  store i64 32, ptr %fast_poll_addr\n";
            const std::string intr = "%sf_intr" + id;
            const std::string intr_due = "%sf_intrd" + id;
            const std::string tok = "%sf_tok" + id;
            const std::string tok_due = "%sf_tokd" + id;
            const std::string einit = "%sf_einit" + id;
            const std::string emissing = "%sf_emiss" + id;
            const std::string edead = "%sf_edead" + id;
            const std::string eactive = "%sf_eact" + id;
            const std::string edue = "%sf_edue" + id;
            const std::string pending = "%sf_pend" + id;
            const std::string sbudget = "%sf_sbud" + id;
            const std::string sdue = "%sf_sdue" + id;
            const std::string calloc = "%sf_call" + id;
            const std::string cbudget = "%sf_cbud" + id;
            const std::string cdue = "%sf_cdue" + id;
            const std::string rall = "%sf_ra" + id;
            const std::string rdue = "%sf_rdue" + id;
            const std::string stress = "%sf_str" + id;
            const std::string stress_due = "%sf_strd" + id;
            const std::string due1 = "%sf_d1" + id;
            const std::string due2 = "%sf_d2" + id;
            const std::string due3 = "%sf_d3" + id;
            const std::string due4 = "%sf_d4" + id;
            const std::string due5 = "%sf_d5" + id;
            const std::string due = "%sf_due" + id;
            const std::string slow_block = "Lsf_slow" + id;
            body += "  " + intr + " = load i32, ptr %fast_interrupt_addr\n";
            body += "  " + intr_due + " = icmp ne i32 " + intr + ", 0\n";
            body += "  " + tok + " = load ptr, ptr %fast_cancel_addr\n";
            body += "  " + tok_due + " = icmp ne ptr " + tok + ", null\n";
            body += "  " + einit + " = load i8, ptr %fast_exec_init_addr\n";
            body += "  " + emissing + " = icmp eq i8 " + einit + ", 0\n";
            body += "  " + edead + " = load i64, ptr %fast_exec_deadline_addr\n";
            body += "  " + eactive + " = icmp ne i64 " + edead + ", 0\n";
            body += "  " + edue + " = or i1 " + emissing + ", " + eactive +
                    "\n";
            body += "  " + pending + " = load i64, ptr %fast_gc_pending_addr\n";
            body += "  " + sbudget +
                    " = load i64, ptr %fast_gc_scope_budget_addr\n";
            body += "  " + sdue + " = icmp uge i64 " + pending + ", " +
                    sbudget + "\n";
            body += "  " + calloc +
                    " = load i64, ptr %fast_gc_cell_alloc_addr\n";
            body += "  " + cbudget +
                    " = load i64, ptr %fast_gc_cell_budget_addr\n";
            body += "  " + cdue + " = icmp uge i64 " + calloc + ", " +
                    cbudget + "\n";
            body += "  " + rall + " = load i64, ptr %fast_gc_ref_alloc_addr\n";
            body += "  " + rdue + " = icmp uge i64 " + rall + ", 256\n";
            body += "  " + stress + " = load i32, ptr %fast_gc_stress_addr\n";
            body += "  " + stress_due + " = icmp ne i32 " + stress + ", 0\n";
            body += "  " + due1 + " = or i1 " + intr_due + ", " + tok_due +
                    "\n";
            body += "  " + due2 + " = or i1 " + due1 + ", " + edue + "\n";
            body += "  " + due3 + " = or i1 " + due2 + ", " + sdue + "\n";
            body += "  " + due4 + " = or i1 " + due3 + ", " + cdue + "\n";
            body += "  " + due5 + " = or i1 " + due4 + ", " + rdue + "\n";
            body += "  " + due + " = or i1 " + due5 + ", " + stress_due +
                    "\n";
            body += "  br i1 " + due + ", label %" + slow_block +
                    ", label %" + ok_block + "\n";
            body += slow_block + ":\n";
            emit_lazy_location();
            body += "  " + status + " = call i64 %gc_safepoint()\n";
            body += "  " + failed + " = icmp ne i64 " + status + ", 0\n";
            body += "  br i1 " + failed + ", label %" + fail_block +
                    ", label %" + ok_block + "\n";
        } else {
            emit_lazy_location();
            body += "  " + status + " = call i64 %gc_safepoint()\n";
            body += "  " + failed + " = icmp ne i64 " + status + ", 0\n";
            body += "  br i1 " + failed + ", label %" + fail_block +
                    ", label %" + ok_block + "\n";
        }
        body += fail_block + ":\n";
        current_block = fail_block;
        const std::string err = "%v" + std::to_string(next++);
        body += "  " + err + " = call ptr %failure_value()\n";
        const std::vector<native_handler_state> saved_handlers =
            handler_states;
        bool has_handler = false;
        for (const native_handler_state &state : handler_states) {
            if (state.kind == 0) {
                has_handler = true;
                break;
            }
        }
        if (has_handler) {
            if (!branch_to_handler_value(0, {err, true}))
                return fail(error, "safepoint handler merge failed");
        } else {
            (void)emit_root_push({err});
            body += "  call void %rethrow_unwind(ptr %frame, ptr " + err +
                    ", i64 0)\n";
            for (const std::string &ccr : cached_constant_regs)
                body += "  call void %release_value(ptr " + ccr + ")\n";
            body += "  ret ptr null\n";
            reachable = false;
        }
        handler_states = saved_handlers;
        body += ok_block + ":\n";
        current_block = ok_block;
        reachable = true;
        return true;
    };
    /* Entry parameter patterns bind into frame slots before the body runs. */
    if (bytecode_ir.param_patterns_bound && !bytecode_ir.param_patterns.empty()) {
        for (std::size_t i = 0; i < bytecode_ir.param_patterns.size(); ++i) {
            const std::uint32_t root = bytecode_ir.param_patterns[i];
            if (root == UINT32_MAX)
                continue;
            if (i >= nparams)
                return fail(error, "parameter pattern index out of range");
            const std::string subject = "%v" + std::to_string(next++);
            body += "  " + subject +
                    " = call ptr %frame_param(ptr %frame, i64 " +
                    std::to_string(i) + ")\n";
            const std::string matched = "%v" + std::to_string(next++);
            body += "  " + matched +
                    " = call i64 %match_pattern(ptr %frame, i64 " +
                    std::to_string(root) + ", ptr " + subject +
                    ", i64 1, i64 0)\n";
            const std::string id = std::to_string(next++);
            const std::string ok = "%pat_ok" + id;
            body += "  " + ok + " = icmp ne i64 " + matched + ", 0\n";
            body += "  br i1 " + ok + ", label %Lpat_ok" + id +
                    ", label %Lpat_bad" + id + "\n";
            body += "Lpat_bad" + id +
                    ":\n  call void %param_pattern_fail()\n"
                    "  store ptr null, ptr %ret_slot\n"
                    "  br label %cleanup\n";
            body += "Lpat_ok" + id + ":\n";
            current_block = "Lpat_ok" + id;
        }
    }

    std::size_t skip_until_pc = 0;
    std::unordered_set<std::uint32_t> suppressed_pops;
    auto discard_pop_pc = [&](std::size_t pc) -> std::size_t {
        std::size_t next_pc = pc + 1;
        while (next_pc < bytecode_ir.code.size() &&
               !targets.count(static_cast<std::uint32_t>(next_pc)) &&
               static_cast<ski::bc::Op>(bytecode_ir.code[next_pc].op) ==
                   ski::bc::Op::PopScope) {
            ++next_pc;
        }
        if (next_pc >= bytecode_ir.code.size() ||
            targets.count(static_cast<std::uint32_t>(next_pc)) ||
            static_cast<ski::bc::Op>(bytecode_ir.code[next_pc].op) !=
                ski::bc::Op::Pop) {
            return SIZE_MAX;
        }
        return next_pc;
    };
    auto can_discard_result = [&](std::size_t pc) {
        return discard_pop_pc(pc) != SIZE_MAX;
    };
    auto mark_result_discarded = [&](std::size_t pc) {
        const std::size_t next_pc = discard_pop_pc(pc);
        if (next_pc == SIZE_MAX)
            return false;
        suppressed_pops.insert(static_cast<std::uint32_t>(next_pc));
        return true;
    };
    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
    auto fast_ptr_temp = [&](const char *tag) -> std::string {
        const std::string name =
            "%fast_" + std::string(tag) + std::to_string(next++);
        hoisted_alloc(name, "ptr", 1);
        return name;
    };
    auto fast_i64_temp = [&](const char *tag) -> std::string {
        const std::string name =
            "%fast_" + std::string(tag) + std::to_string(next++);
        hoisted_alloc(name, "i64", 1);
        return name;
    };
    auto fast_type_check_int = [&](const std::string &value) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string taddr = "%fast_ta" + id;
        const std::string tval = "%fast_tv" + id;
        const std::string is_int = "%fast_ti" + id;
        body += "  " + taddr + " = getelementptr i8, ptr " + value +
                ", i64 %fast_type_off\n";
        body += "  " + tval + " = load i32, ptr " + taddr + "\n";
        body += "  " + is_int + " = icmp eq i32 " + tval +
                ", %fast_int_tag_i32\n";
        return is_int;
    };
    auto fast_unbox_int = [&](const std::string &value) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string vaddr = "%fast_ua" + id;
        const std::string vreg = "%fast_uv" + id;
        body += "  " + vaddr + " = getelementptr i8, ptr " + value +
                ", i64 %fast_int_val_off\n";
        body += "  " + vreg + " = load i64, ptr " + vaddr + "\n";
        return vreg;
    };
    auto fast_box_int = [&](const std::string &value,
                            bool check_stats) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("box");
        const std::string lfast = "Lfast_box_fast" + id;
        const std::string lslow = "Lfast_box_slow" + id;
        const std::string lsmall = "Lfast_box_small" + id;
        const std::string lsmall_ok = "Lfast_box_smallok" + id;
        const std::string lpool = "Lfast_box_pool" + id;
        const std::string lpool_ok = "Lfast_box_poolok" + id;
        const std::string ldone = "Lfast_box_done" + id;
        if (check_stats) {
            body += "  br i1 %fast_stats_on, label %" + lslow +
                    ", label %" + lfast + "\n";
        } else {
            body += "  br label %" + lfast + "\n";
        }
        body += lfast + ":\n";
        current_block = lfast;
        const std::string lo = "%fast_lo" + id;
        const std::string hi = "%fast_hi" + id;
        const std::string in_small = "%fast_is" + id;
        body += "  " + lo + " = icmp sge i64 " + value +
                ", %fast_small_min\n";
        body += "  " + hi + " = icmp sle i64 " + value +
                ", %fast_small_max\n";
        body += "  " + in_small + " = and i1 " + lo + ", " + hi + "\n";
        body += "  br i1 " + in_small + ", label %" + lsmall +
                ", label %" + lpool + "\n";
        body += lsmall + ":\n";
        const std::string small_ok = "%fast_so" + id;
        body += "  " + small_ok + " = icmp ne ptr %fast_small_ints, null\n";
        body += "  br i1 " + small_ok + ", label %" + lsmall_ok +
                ", label %" + lslow + "\n";
        body += lsmall_ok + ":\n";
        const std::string idx = "%fast_si" + id;
        const std::string off = "%fast_soff" + id;
        const std::string sp = "%fast_sp" + id;
        body += "  " + idx + " = sub i64 " + value +
                ", %fast_small_min\n";
        body += "  " + off + " = mul i64 " + idx + ", %fast_int_size\n";
        body += "  " + sp + " = getelementptr i8, ptr %fast_small_ints, i64 " +
                off + "\n";
        body += "  store ptr " + sp + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lpool + ":\n";
        const std::string head = "%fast_ph" + id;
        const std::string has_head = "%fast_pn" + id;
        body += "  " + head + " = load ptr, ptr %fast_free_head_addr\n";
        body += "  " + has_head + " = icmp ne ptr " + head + ", null\n";
        body += "  br i1 " + has_head + ", label %" + lpool_ok +
                ", label %" + lslow + "\n";
        body += lpool_ok + ":\n";
        const std::string next_addr = "%fast_pna" + id;
        const std::string next_val = "%fast_pnv" + id;
        const std::string next_ptr = "%fast_pnp" + id;
        const std::string cnt = "%fast_pc" + id;
        const std::string cnt_dec = "%fast_pcd" + id;
        body += "  " + next_addr + " = getelementptr i8, ptr " + head +
                ", i64 %fast_int_val_off\n";
        body += "  " + next_val + " = load i64, ptr " + next_addr + "\n";
        body += "  " + next_ptr + " = inttoptr i64 " + next_val +
                " to ptr\n";
        body += "  store ptr " + next_ptr + ", ptr %fast_free_head_addr\n";
        body += "  " + cnt + " = load i64, ptr %fast_free_count_addr\n";
        body += "  " + cnt_dec + " = sub i64 " + cnt + ", 1\n";
        body += "  store i64 " + cnt_dec + ", ptr %fast_free_count_addr\n";
        body += "  store i64 " + value + ", ptr " + next_addr + "\n";
        body += "  store ptr " + head + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        const std::string sp_slow = "%fast_slow_box" + id;
        body += "  " + sp_slow + " = call ptr %make_int(i64 " + value +
                ")\n";
        body += "  store ptr " + sp_slow + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_box" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_release_known_int = [&](const std::string &value) {
        const std::string id = std::to_string(next++);
        const std::string lfast = "Lfast_rel_fast" + id;
        const std::string lslow = "Lfast_rel_slow" + id;
        const std::string lfree = "Lfast_rel_free" + id;
        const std::string lpush = "Lfast_rel_push" + id;
        const std::string ldone = "Lfast_rel_done" + id;
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string iaddr = "%fast_ri" + id;
        const std::string ival = "%fast_riv" + id;
        const std::string interned = "%fast_rin" + id;
        body += "  " + iaddr + " = getelementptr i8, ptr " + value +
                ", i64 %fast_int_interned_off\n";
        body += "  " + ival + " = load i8, ptr " + iaddr + "\n";
        body += "  " + interned + " = icmp ne i8 " + ival + ", 0\n";
        body += "  br i1 " + interned + ", label %" + ldone +
                ", label %" + lfree + "\n";
        body += lfree + ":\n";
        const std::string cnt = "%fast_rc" + id;
        const std::string can = "%fast_rk" + id;
        body += "  " + cnt + " = load i64, ptr %fast_free_count_addr\n";
        body += "  " + can + " = icmp ult i64 " + cnt +
                ", %fast_max_free\n";
        body += "  br i1 " + can + ", label %" + lpush +
                ", label %" + lslow + "\n";
        body += lpush + ":\n";
        const std::string head = "%fast_rh" + id;
        const std::string head_i = "%fast_rhi" + id;
        const std::string vaddr = "%fast_rva" + id;
        const std::string cnt_inc = "%fast_rci" + id;
        body += "  " + head + " = load ptr, ptr %fast_free_head_addr\n";
        body += "  " + head_i + " = ptrtoint ptr " + head + " to i64\n";
        body += "  " + vaddr + " = getelementptr i8, ptr " + value +
                ", i64 %fast_int_val_off\n";
        body += "  store i64 " + head_i + ", ptr " + vaddr + "\n";
        body += "  store ptr " + value + ", ptr %fast_free_head_addr\n";
        body += "  " + cnt_inc + " = add i64 " + cnt + ", 1\n";
        body += "  store i64 " + cnt_inc + ", ptr %fast_free_count_addr\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        body += "  call void %release_value(ptr " + value + ")\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
    };
    auto fast_release_value_generic = [&](const std::string &value) {
        const std::string id = std::to_string(next++);
        const std::string ltype = "Lfast_relv_type" + id;
        const std::string lstat = "Lfast_relv_stat" + id;
        const std::string lfast = "Lfast_relv_fast" + id;
        const std::string lslow = "Lfast_relv_slow" + id;
        const std::string ldone = "Lfast_relv_done" + id;
        const std::string nonnull = "%fast_rvn" + id;
        body += "  " + nonnull + " = icmp ne ptr " + value + ", null\n";
        body += "  br i1 " + nonnull + ", label %" + ltype +
                ", label %" + ldone + "\n";
        body += ltype + ":\n";
        const std::string is_int = fast_type_check_int(value);
        body += "  br i1 " + is_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        fast_release_known_int(value);
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        body += "  call void %release_value(ptr " + value + ")\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
    };
    auto fast_int_arith_checked = [&](char op,
                                      const std::string &lv,
                                      const std::string &rv,
                                      const std::string &slow_label)
        -> std::string {
        const std::string id = std::to_string(next++);
        std::string result;
        if (op == '+' || op == '-' || op == '*') {
            const std::string pair = "%fast_ap" + id;
            const std::string ov = "%fast_aov" + id;
            const char *intrinsic =
                op == '+' ? "@llvm.sadd.with.overflow.i64"
                : op == '-' ? "@llvm.ssub.with.overflow.i64"
                            : "@llvm.smul.with.overflow.i64";
            body += "  " + pair + " = call { i64, i1 } " +
                    std::string(intrinsic) + "(i64 " + lv + ", i64 " + rv +
                    ")\n";
            result = "%fast_av" + id;
            body += "  " + result + " = extractvalue { i64, i1 } " + pair +
                    ", 0\n";
            body += "  " + ov + " = extractvalue { i64, i1 } " + pair +
                    ", 1\n";
            const std::string ok = "Lfast_arith_ok" + id;
            body += "  br i1 " + ov + ", label %" + slow_label +
                    ", label %" + ok + "\n";
            body += ok + ":\n";
            current_block = ok;
        } else if (op == '&' || op == '|' || op == '^') {
            const char *inst =
                op == '&' ? "and" : (op == '|' ? "or" : "xor");
            result = "%fast_av" + id;
            body += "  " + result + " = " + inst + " i64 " + lv + ", " + rv +
                    "\n";
        } else if (op == 's' || op == 'r' || op == 'z') {
            const std::string shok = "Lfast_arith_sh_ok" + id;
            const std::string neg = "%fast_shneg" + id;
            const std::string big = "%fast_shbig" + id;
            const std::string bad = "%fast_shbad" + id;
            body += "  " + neg + " = icmp slt i64 " + rv + ", 0\n";
            body += "  " + big + " = icmp sgt i64 " + rv + ", 63\n";
            body += "  " + bad + " = or i1 " + neg + ", " + big + "\n";
            body += "  br i1 " + bad + ", label %" + slow_label + ", label %" + shok + "\n";
            body += shok + ":\n";
            current_block = shok;
            const char *inst = op == 's' ? "shl" : (op == 'r' ? "ashr" : "lshr");
            result = "%fast_av" + id;
            body += "  " + result + " = " + inst + " i64 " + lv + ", " + rv +
                    "\n";
        } else {
            body += "  br label %" + slow_label + "\n";
            result = "0";
        }
        return result;
    };
    auto fast_slot_int_ok = [&](long long index, bool define) -> bool {
        if (index < 0 || (std::size_t)index >= bytecode_ir.slots.size())
            return false;
        const ski::bc::SlotDesc &slot = bytecode_ir.slots[(std::size_t)index];
        if (!define && slot.is_const)
            return false;
        if (slot.type.kind == TYPE_ANY)
            return true;
        return slot.type.kind == TYPE_INT && !slot.type.nullable;
    };
    auto fast_binary_int = [&](char op,
                               const std::string &left,
                               const std::string &right,
                               bool consume_left,
                               bool consume_right,
                               const std::function<std::string()> &emit_slow)
        -> std::string {
        if (op != '+' && op != '-' && op != '*' && op != '&' &&
            op != '|' && op != '^' && op != 's' && op != 'r' && op != 'z') {
            emit_lazy_location();
            return emit_slow();
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("bin");
        const std::string lcheck = "Lfast_bin_check" + id;
        const std::string lstat = "Lfast_bin_stat" + id;
        const std::string lfast = "Lfast_bin_fast" + id;
        const std::string lbox = "Lfast_bin_box" + id;
        const std::string lreuse_left = "Lfast_bin_reuse_l" + id;
        const std::string lreuse_left_do = "Lfast_bin_reuse_l_do" + id;
        const std::string lreuse_right = "Lfast_bin_reuse_r" + id;
        const std::string lreuse_right_do = "Lfast_bin_reuse_r_do" + id;
        const std::string lalloc = "Lfast_bin_alloc" + id;
        const std::string lslow = "Lfast_bin_slow" + id;
        const std::string ldone = "Lfast_bin_done" + id;
        const std::string ln = "%fast_bln" + id;
        const std::string rn = "%fast_brn" + id;
        const std::string both = "%fast_bbn" + id;
        const bool same_reg = (left == right);
        bool do_consume_left = consume_left;
        bool do_consume_right = consume_right;
        bool allow_reuse_left = consume_left && !same_reg;
        bool allow_reuse_right = consume_right && !same_reg;
        if (same_reg && do_consume_left && do_consume_right)
            do_consume_right = false;
        body += "  " + ln + " = icmp ne ptr " + left + ", null\n";
        body += "  " + rn + " = icmp ne ptr " + right + ", null\n";
        body += "  " + both + " = and i1 " + ln + ", " + rn + "\n";
        body += "  br i1 " + both + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string lt = fast_type_check_int(left);
        const std::string rt = fast_type_check_int(right);
        const std::string both_int = "%fast_bbi" + id;
        body += "  " + both_int + " = and i1 " + lt + ", " + rt + "\n";
        body += "  br i1 " + both_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string lv = fast_unbox_int(left);
        const std::string rv = fast_unbox_int(right);
        std::string result_value;
        if (op == '+' || op == '-' || op == '*') {
            const std::string pair = "%fast_bp" + id;
            const std::string ov = "%fast_bov" + id;
            const char *intrinsic = op == '+' ? "@llvm.sadd.with.overflow.i64"
                                    : op == '-' ? "@llvm.ssub.with.overflow.i64"
                                                : "@llvm.smul.with.overflow.i64";
            body += "  " + pair + " = call { i64, i1 } " +
                    std::string(intrinsic) + "(i64 " + lv + ", i64 " + rv +
                    ")\n";
            result_value = "%fast_bv" + id;
            body += "  " + result_value + " = extractvalue { i64, i1 } " +
                    pair + ", 0\n";
            body += "  " + ov + " = extractvalue { i64, i1 } " + pair +
                    ", 1\n";
            body += "  br i1 " + ov + ", label %" + lslow +
                    ", label %" + lbox + "\n";
        } else if (op == '&' || op == '|' || op == '^') {
            const char *inst = op == '&' ? "and" : (op == '|' ? "or" : "xor");
            result_value = "%fast_bv" + id;
            body += "  " + result_value + " = " + inst + " i64 " + lv +
                    ", " + rv + "\n";
            body += "  br label %" + lbox + "\n";
        } else if (op == 's' || op == 'r' || op == 'z') {
            const std::string shok = "Lfast_sh_ok" + id;
            const std::string neg = "%fast_shneg" + id;
            const std::string big = "%fast_shbig" + id;
            const std::string bad = "%fast_shbad" + id;
            body += "  " + neg + " = icmp slt i64 " + rv + ", 0\n";
            body += "  " + big + " = icmp sgt i64 " + rv + ", 63\n";
            body += "  " + bad + " = or i1 " + neg + ", " + big + "\n";
            body += "  br i1 " + bad + ", label %" + lslow + ", label %" + shok + "\n";
            body += shok + ":\n";
            const char *inst = op == 's' ? "shl" : (op == 'r' ? "ashr" : "lshr");
            result_value = "%fast_bv" + id;
            body += "  " + result_value + " = " + inst + " i64 " + lv +
                    ", " + rv + "\n";
            body += "  br label %" + lbox + "\n";
        } else {
            body += "  br label %" + lslow + "\n";
            result_value = "null";
        }
        body += lbox + ":\n";
        if (allow_reuse_left) {
            const std::string li = "%fast_bli" + id;
            body += "  " + li + " = getelementptr i8, ptr " + left +
                    ", i64 %fast_int_interned_off\n";
            const std::string liv = "%fast_bliv" + id;
            body += "  " + liv + " = load i8, ptr " + li + "\n";
            const std::string lin = "%fast_blin" + id;
            body += "  " + lin + " = icmp eq i8 " + liv + ", 0\n";
            body += "  br i1 " + lin + ", label %" + lreuse_left_do +
                    ", label %" + (allow_reuse_right ? lreuse_right : lalloc) + "\n";
            body += lreuse_left_do + ":\n";
            {
                const std::string addr = "%fast_baddr_l" + id;
                body += "  " + addr + " = getelementptr i8, ptr " + left +
                        ", i64 %fast_int_val_off\n";
                body += "  store i64 " + result_value + ", ptr " + addr + "\n";
            }
            body += "  store ptr " + left + ", ptr " + res_slot + "\n";
            if (do_consume_right)
                fast_release_value_generic(right);
            body += "  br label %" + ldone + "\n";
        } else if (allow_reuse_right) {
            body += "  br label %" + lreuse_right + "\n";
        } else {
            body += "  br label %" + lalloc + "\n";
        }
        if (allow_reuse_right) {
            body += lreuse_right + ":\n";
            const std::string ri = "%fast_bri" + id;
            body += "  " + ri + " = getelementptr i8, ptr " + right +
                    ", i64 %fast_int_interned_off\n";
            const std::string riv = "%fast_briv" + id;
            body += "  " + riv + " = load i8, ptr " + ri + "\n";
            const std::string rin = "%fast_brin" + id;
            body += "  " + rin + " = icmp eq i8 " + riv + ", 0\n";
            body += "  br i1 " + rin + ", label %" + lreuse_right_do +
                    ", label %" + lalloc + "\n";
            body += lreuse_right_do + ":\n";
            {
                const std::string addr = "%fast_baddr_r" + id;
                body += "  " + addr + " = getelementptr i8, ptr " + right +
                        ", i64 %fast_int_val_off\n";
                body += "  store i64 " + result_value + ", ptr " + addr + "\n";
            }
            body += "  store ptr " + right + ", ptr " + res_slot + "\n";
            if (do_consume_left)
                fast_release_value_generic(left);
            body += "  br label %" + ldone + "\n";
        }
        body += lalloc + ":\n";
        const std::string boxed = fast_box_int(result_value, false);
        body += "  store ptr " + boxed + ", ptr " + res_slot + "\n";
        if (do_consume_left)
            fast_release_value_generic(left);
        if (do_consume_right)
            fast_release_value_generic(right);
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = emit_slow();
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        if (do_consume_left)
            fast_release_value_generic(left);
        if (do_consume_right)
            fast_release_value_generic(right);
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_bin_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_compare_int = [&](int compare_op,
                                const std::string &left,
                                const std::string &right,
                                const std::function<std::string()> &emit_slow)
        -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_i64_temp("cmp");
        const std::string lcheck = "Lfast_cmp_check" + id;
        const std::string lstat = "Lfast_cmp_stat" + id;
        const std::string lfast = "Lfast_cmp_fast" + id;
        const std::string lslow = "Lfast_cmp_slow" + id;
        const std::string ldone = "Lfast_cmp_done" + id;
        const std::string ln = "%fast_cln" + id;
        const std::string rn = "%fast_crn" + id;
        const std::string both = "%fast_cbn" + id;
        body += "  " + ln + " = icmp ne ptr " + left + ", null\n";
        body += "  " + rn + " = icmp ne ptr " + right + ", null\n";
        body += "  " + both + " = and i1 " + ln + ", " + rn + "\n";
        body += "  br i1 " + both + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string lt = fast_type_check_int(left);
        const std::string rt = fast_type_check_int(right);
        const std::string both_int = "%fast_cbi" + id;
        body += "  " + both_int + " = and i1 " + lt + ", " + rt + "\n";
        body += "  br i1 " + both_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string lv = fast_unbox_int(left);
        const std::string rv = fast_unbox_int(right);
        const char *pred = "eq";
        switch (compare_op) {
            case 1: pred = "sgt"; break;
            case 2: pred = "slt"; break;
            case 3: pred = "ne"; break;
            case 4: pred = "eq"; break;
            case 5: pred = "sge"; break;
            case 6: pred = "sle"; break;
            default: pred = "eq"; break;
        }
        const std::string bit = "%fast_cbit" + id;
        const std::string wide = "%fast_cw" + id;
        body += "  " + bit + " = icmp " + std::string(pred) + " i64 " +
                lv + ", " + rv + "\n";
        body += "  " + wide + " = zext i1 " + bit + " to i64\n";
        body += "  store i64 " + wide + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = emit_slow();
        body += "  store i64 " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_cmp_out" + id;
        body += "  " + out + " = load i64, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_operand_ptr = [&](const fused_operand_desc &operand,
                                const std::string &const_reg) -> std::string {
        if (operand.kind == 2)
            return const_reg;
        const std::string id = std::to_string(next++);
        const std::string addr = "%fast_opa" + id;
        const std::string value = "%fast_opv" + id;
        const std::string base =
            operand.kind == 0 ? "%fast_slots" : "%fast_params";
        body += "  " + addr + " = getelementptr ptr, ptr " + base +
                ", i64 " + std::to_string(operand.index) + "\n";
        body += "  " + value + " = load ptr, ptr " + addr + "\n";
        return value;
    };
    auto fast_load_frame_value = [&](const std::string &base,
                                     long long index) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("load");
        const std::string addr = "%fast_la" + id;
        const std::string raw = "%fast_lr" + id;
        const std::string lcheck = "Lfast_load_check" + id;
        const std::string lstat = "Lfast_load_stat" + id;
        const std::string lfast = "Lfast_load_fast" + id;
        const std::string lslow = "Lfast_load_slow" + id;
        const std::string ldone = "Lfast_load_done" + id;
        body += "  " + addr + " = getelementptr ptr, ptr " + base +
                ", i64 " + std::to_string(index) + "\n";
        body += "  " + raw + " = load ptr, ptr " + addr + "\n";
        const std::string nonnull = "%fast_ln" + id;
        body += "  " + nonnull + " = icmp ne ptr " + raw + ", null\n";
        body += "  br i1 " + nonnull + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string is_int = fast_type_check_int(raw);
        body += "  br i1 " + is_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string iv = fast_unbox_int(raw);
        const std::string copy = fast_box_int(iv, false);
        body += "  store ptr " + copy + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        const std::string slow_reg = "%fast_ls" + id;
        body += "  " + slow_reg + " = call ptr %dup_value(ptr " + raw +
                ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_lv" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_global_load_value = [&](const fast_global_site &site)
        -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("gload");
        const std::string lcell = "Lfast_gl_cell" + id;
        const std::string lval = "Lfast_gl_val" + id;
        const std::string lstat = "Lfast_gl_stat" + id;
        const std::string lfast = "Lfast_gl_fast" + id;
        const std::string lslow = "Lfast_gl_slow" + id;
        const std::string ldone = "Lfast_gl_done" + id;
        const std::string cell = site.cell;
        const std::string nonnull_cell = "%fast_glc" + id;
        body += "  " + nonnull_cell + " = icmp ne ptr " + cell + ", null\n";
        body += "  br i1 " + nonnull_cell + ", label %" + lcell +
                ", label %" + lslow + "\n";
        body += lcell + ":\n";
        const std::string value = "%fast_glv" + id;
        body += "  " + value + " = load ptr, ptr " + cell + "\n";
        const std::string nonnull_val = "%fast_gln" + id;
        body += "  " + nonnull_val + " = icmp ne ptr " + value + ", null\n";
        body += "  br i1 " + nonnull_val + ", label %" + lval +
                ", label %" + lslow + "\n";
        body += lval + ":\n";
        const std::string is_int = fast_type_check_int(value);
        body += "  br i1 " + is_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string iv = fast_unbox_int(value);
        const std::string copy = fast_box_int(iv, false);
        body += "  store ptr " + copy + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = "%fast_gls" + id;
        body += "  " + slow_reg + " = call ptr %load_global_named(i64 " +
                std::to_string(site.slot) + ", ptr " + site.literal +
                ", i64 " + std::to_string(site.length) + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_gl_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_global_store_value = [&](const fast_global_site &site,
                                       const std::string &value,
                                       bool discard) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("gstore");
        const std::string lcell = "Lfast_gs_cell" + id;
        const std::string lval = "Lfast_gs_val" + id;
        const std::string lold = "Lfast_gs_old" + id;
        const std::string lstat = "Lfast_gs_stat" + id;
        const std::string lfast = "Lfast_gs_fast" + id;
        const std::string lsame = "Lfast_gs_same" + id;
        const std::string lrelease = "Lfast_gs_release" + id;
        const std::string lstore = "Lfast_gs_store" + id;
        const std::string lslow = "Lfast_gs_slow" + id;
        const std::string ldone = "Lfast_gs_done" + id;
        const std::string cell = site.cell;
        const std::string cell_ok = "%fast_gsc" + id;
        body += "  " + cell_ok + " = icmp ne ptr " + cell + ", null\n";
        body += "  br i1 " + cell_ok + ", label %" + lcell +
                ", label %" + lslow + "\n";
        body += lcell + ":\n";
        const std::string val_ok = "%fast_gsv" + id;
        body += "  " + val_ok + " = icmp ne ptr " + value + ", null\n";
        body += "  br i1 " + val_ok + ", label %" + lval +
                ", label %" + lslow + "\n";
        body += lval + ":\n";
        const std::string val_int = fast_type_check_int(value);
        body += "  br i1 " + val_int + ", label %" + lold +
                ", label %" + lslow + "\n";
        body += lold + ":\n";
        const std::string old = "%fast_gso" + id;
        const std::string old_nonnull = "%fast_gson" + id;
        const std::string lold_int = "Lfast_gs_oldint" + id;
        body += "  " + old + " = load ptr, ptr " + cell + "\n";
        body += "  " + old_nonnull + " = icmp ne ptr " + old + ", null\n";
        body += "  br i1 " + old_nonnull + ", label %" + lold_int +
                ", label %" + lstat + "\n";
        body += lold_int + ":\n";
        const std::string old_int = fast_type_check_int(old);
        body += "  br i1 " + old_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string same = "%fast_gss" + id;
        body += "  " + same + " = icmp eq ptr " + old + ", " + value + "\n";
        body += "  br i1 " + same + ", label %" + lstore +
                ", label %" + lrelease + "\n";
        body += lrelease + ":\n";
        body += "  br i1 " + old_nonnull + ", label %" +
                ("Lfast_gs_rel_do" + id) + ", label %" + lstore + "\n";
        body += "Lfast_gs_rel_do" + id + ":\n";
        fast_release_known_int(old);
        body += "  br label %" + lstore + "\n";
        body += lstore + ":\n";
        body += "  store ptr " + value + ", ptr " + cell + "\n";
        if (discard) {
            body += "  store ptr " + value + ", ptr " + res_slot + "\n";
        } else {
            const std::string iv = fast_unbox_int(value);
            const std::string copy = fast_box_int(iv, false);
            body += "  store ptr " + copy + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = "%fast_gsslow" + id;
        body += "  " + slow_reg + " = call ptr %store_global_named(i64 " +
                std::to_string(site.slot) + ", ptr " + site.literal +
                ", i64 " + std::to_string(site.length) + ", ptr " +
                value + ")\n";
        if (discard) {
            const std::string slow_ok = "%fast_gs_ok" + id;
            const std::string ldiscard = "Lfast_gs_discard" + id;
            const std::string lfail = "Lfast_gs_discard_fail" + id;
            body += "  " + slow_ok + " = icmp ne ptr " + slow_reg +
                    ", null\n";
            body += "  br i1 " + slow_ok + ", label %" + ldiscard +
                    ", label %" + lfail + "\n";
            body += ldiscard + ":\n";
            body += "  call void %release_value(ptr " + slow_reg + ")\n";
            const std::string sentinel = "%fast_gs_sentinel" + id;
            body += "  " + sentinel + " = call ptr %null_value()\n";
            body += "  store ptr " + sentinel + ", ptr " + res_slot + "\n";
            body += "  br label %" + ldone + "\n";
            body += lfail + ":\n";
            body += "  store ptr null, ptr " + res_slot + "\n";
            body += "  br label %" + ldone + "\n";
        } else {
            body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
            body += "  br label %" + ldone + "\n";
        }
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_gs_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_store_slot = [&](long long index,
                               const std::string &value,
                               bool define,
                               bool exact,
                               bool discard) -> std::string {
        if (!fast_slot_int_ok(index, define)) {
            emit_lazy_location();
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg + " = call ptr %" +
                    (discard ? "slot_store_discard" : "slot_store") +
                    "(ptr %frame, i64 " + std::to_string(index) + ", ptr " +
                    value + ", i64 " + (define ? "1" : "0") + ", i64 " +
                    (exact ? "1" : "0") + ")\n";
            return reg;
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("sstore");
        const std::string slot_addr = "%fast_ssa" + id;
        const std::string old = "%fast_sso" + id;
        const std::string lval = "Lfast_ss_val" + id;
        const std::string lold = "Lfast_ss_old" + id;
        const std::string lold_int = "Lfast_ss_oldint" + id;
        const std::string lstat = "Lfast_ss_stat" + id;
        const std::string lfast = "Lfast_ss_fast" + id;
        const std::string lsame = "Lfast_ss_same" + id;
        const std::string lrel = "Lfast_ss_rel" + id;
        const std::string lstore = "Lfast_ss_store" + id;
        const std::string lslow = "Lfast_ss_slow" + id;
        const std::string ldone = "Lfast_ss_done" + id;
        body += "  " + slot_addr + " = getelementptr ptr, ptr %fast_slots, i64 " +
                std::to_string(index) + "\n";
        body += "  " + old + " = load ptr, ptr " + slot_addr + "\n";
        const std::string vnon = "%fast_ssn" + id;
        body += "  " + vnon + " = icmp ne ptr " + value + ", null\n";
        body += "  br i1 " + vnon + ", label %" + lval +
                ", label %" + lslow + "\n";
        body += lval + ":\n";
        const std::string vint = fast_type_check_int(value);
        body += "  br i1 " + vint + ", label %" + lold +
                ", label %" + lslow + "\n";
        body += lold + ":\n";
        const std::string old_non = "%fast_sso_n" + id;
        body += "  " + old_non + " = icmp ne ptr " + old + ", null\n";
        body += "  br i1 " + old_non + ", label %" + lold_int +
                ", label %" + lstat + "\n";
        body += lold_int + ":\n";
        const std::string old_int = fast_type_check_int(old);
        body += "  br i1 " + old_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string same = "%fast_ss_samev" + id;
        body += "  " + same + " = icmp eq ptr " + old + ", " + value + "\n";
        body += "  br i1 " + same + ", label %" + lstore +
                ", label %" + lrel + "\n";
        body += lrel + ":\n";
        body += "  br i1 " + old_non + ", label %" +
                ("Lfast_ss_reldo" + id) + ", label %" + lstore + "\n";
        body += "Lfast_ss_reldo" + id + ":\n";
        fast_release_known_int(old);
        body += "  br label %" + lstore + "\n";
        body += lstore + ":\n";
        body += "  store ptr " + value + ", ptr " + slot_addr + "\n";
        if (discard) {
            body += "  store ptr " + value + ", ptr " + res_slot + "\n";
        } else if (define) {
            const std::string nul = "%fast_ss_null" + id;
            body += "  " + nul + " = call ptr %null_value()\n";
            body += "  store ptr " + nul + ", ptr " + res_slot + "\n";
        } else {
            const std::string iv = fast_unbox_int(value);
            const std::string copy = fast_box_int(iv, false);
            body += "  store ptr " + copy + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = "%fast_ss_slowr" + id;
        body += "  " + slow_reg + " = call ptr %" +
                (discard ? "slot_store_discard" : "slot_store") +
                "(ptr %frame, i64 " + std::to_string(index) + ", ptr " +
                value + ", i64 " + (define ? "1" : "0") + ", i64 " +
                (exact ? "1" : "0") + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_ss_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_is_simple_int_op = [](int op) {
        const char c = (char)op;
        return c == '+' || c == '-' || c == '*' || c == '&' || c == '|' ||
               c == '^' || c == 's' || c == 'r' || c == 'z';
    };
    auto fast_global_compound_value = [&](const fast_global_site &site,
                                          const std::string &rhs,
                                          int source_op,
                                          bool binary_assign,
                                          bool discard) -> std::string {
        const int full_op =
            source_op |
            (binary_assign ? (int)ski::bc::kInstrFlagBinaryAssign : 0) |
            (discard ? 0x100 : 0);
        if (!fast_is_simple_int_op(source_op)) {
            emit_lazy_location();
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg +
                    " = call ptr %compound_global_named(i64 " +
                    std::to_string(site.slot) + ", ptr " + site.literal +
                    ", i64 " + std::to_string(site.length) + ", i64 " +
                    std::to_string(full_op) + ", ptr " + rhs + ")\n";
            return reg;
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("gcompound");
        const std::string computed_slot = fast_ptr_temp("gcompval");
        const std::string cell = site.cell;
        const std::string lcell = "Lfast_gc_cell" + id;
        const std::string lcheck = "Lfast_gc_chk" + id;
        const std::string lstat = "Lfast_gc_stat" + id;
        const std::string lfast = "Lfast_gc_fast" + id;
        const std::string ltry_rhs = "Lfast_gc_tryrhs" + id;
        const std::string lreuse_old = "Lfast_gc_reuseold" + id;
        const std::string lreuse_rhs = "Lfast_gc_reuserhs" + id;
        const std::string lalloc_new = "Lfast_gc_alloc" + id;
        const std::string lcheck_rhs_free = "Lfast_gc_chkrhs" + id;
        const std::string lfree_rhs = "Lfast_gc_freerhs" + id;
        const std::string lhave = "Lfast_gc_have" + id;
        const std::string lresult = "Lfast_gc_result" + id;
        const std::string lslow = "Lfast_gc_slow" + id;
        const std::string ldone = "Lfast_gc_done" + id;
        const std::string cell_ok = "%fast_gcc" + id;
        body += "  " + cell_ok + " = icmp ne ptr " + cell + ", null\n";
        body += "  br i1 " + cell_ok + ", label %" + lcell +
                ", label %" + lslow + "\n";
        body += lcell + ":\n";
        const std::string old = "%fast_gco" + id;
        const std::string rnon = "%fast_gcrn" + id;
        const std::string onon = "%fast_gcon" + id;
        const std::string both = "%fast_gcb" + id;
        body += "  " + old + " = load ptr, ptr " + cell + "\n";
        body += "  " + rnon + " = icmp ne ptr " + rhs + ", null\n";
        body += "  " + onon + " = icmp ne ptr " + old + ", null\n";
        body += "  " + both + " = and i1 " + rnon + ", " + onon + "\n";
        body += "  br i1 " + both + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string rt = fast_type_check_int(rhs);
        const std::string ot = fast_type_check_int(old);
        const std::string both_int = "%fast_gcbi" + id;
        body += "  " + both_int + " = and i1 " + rt + ", " + ot + "\n";
        body += "  br i1 " + both_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string old_i = fast_unbox_int(old);
        const std::string rhs_i = fast_unbox_int(rhs);
        const std::string new_i = fast_int_arith_checked(
            (char)source_op, old_i, rhs_i, lslow);
        const std::string old_iaddr = "%fast_gcoia" + id;
        const std::string old_ibyte = "%fast_gcoib" + id;
        const std::string old_interned = "%fast_gcoin" + id;
        body += "  " + old_iaddr + " = getelementptr i8, ptr " + old +
                ", i64 %fast_int_interned_off\n";
        body += "  " + old_ibyte + " = load i8, ptr " + old_iaddr + "\n";
        body += "  " + old_interned + " = icmp ne i8 " + old_ibyte +
                ", 0\n";
        body += "  br i1 " + old_interned + ", label %" + ltry_rhs +
                ", label %" + lreuse_old + "\n";
        body += lreuse_old + ":\n";
        const std::string old_vaddr = "%fast_gcova" + id;
        body += "  " + old_vaddr + " = getelementptr i8, ptr " + old +
                ", i64 %fast_int_val_off\n";
        body += "  store i64 " + new_i + ", ptr " + old_vaddr + "\n";
        body += "  store ptr " + old + ", ptr " + computed_slot + "\n";
        const std::string rhs_same = "%fast_gcrs" + id;
        body += "  " + rhs_same + " = icmp eq ptr " + rhs + ", " + old +
                "\n";
        body += "  br i1 " + rhs_same + ", label %" + lhave +
                ", label %" + lcheck_rhs_free + "\n";
        body += lcheck_rhs_free + ":\n";
        const std::string rhs_iaddr = "%fast_gcria" + id;
        const std::string rhs_ibyte = "%fast_gcrib" + id;
        const std::string rhs_interned = "%fast_gcrin" + id;
        body += "  " + rhs_iaddr + " = getelementptr i8, ptr " + rhs +
                ", i64 %fast_int_interned_off\n";
        body += "  " + rhs_ibyte + " = load i8, ptr " + rhs_iaddr + "\n";
        body += "  " + rhs_interned + " = icmp ne i8 " + rhs_ibyte +
                ", 0\n";
        body += "  br i1 " + rhs_interned + ", label %" + lhave +
                ", label %" + lfree_rhs + "\n";
        body += lfree_rhs + ":\n";
        fast_release_known_int(rhs);
        body += "  br label %" + lhave + "\n";
        body += ltry_rhs + ":\n";
        const std::string try_iaddr = "%fast_gctia" + id;
        const std::string try_ibyte = "%fast_gctib" + id;
        const std::string try_interned = "%fast_gctin" + id;
        body += "  " + try_iaddr + " = getelementptr i8, ptr " + rhs +
                ", i64 %fast_int_interned_off\n";
        body += "  " + try_ibyte + " = load i8, ptr " + try_iaddr + "\n";
        body += "  " + try_interned + " = icmp ne i8 " + try_ibyte +
                ", 0\n";
        body += "  br i1 " + try_interned + ", label %" + lalloc_new +
                ", label %" + lreuse_rhs + "\n";
        body += lreuse_rhs + ":\n";
        const std::string rhs_vaddr = "%fast_gcrva" + id;
        body += "  " + rhs_vaddr + " = getelementptr i8, ptr " + rhs +
                ", i64 %fast_int_val_off\n";
        body += "  store i64 " + new_i + ", ptr " + rhs_vaddr + "\n";
        body += "  store ptr " + rhs + ", ptr " + cell + "\n";
        body += "  store ptr " + rhs + ", ptr " + computed_slot + "\n";
        body += "  br label %" + lhave + "\n";
        body += lalloc_new + ":\n";
        const std::string boxed = fast_box_int(new_i, false);
        body += "  store ptr " + boxed + ", ptr " + cell + "\n";
        body += "  store ptr " + boxed + ", ptr " + computed_slot + "\n";
        body += "  br label %" + lhave + "\n";
        body += lhave + ":\n";
        current_block = lhave;
        const std::string computed = "%fast_gccv" + id;
        body += "  " + computed + " = load ptr, ptr " + computed_slot +
                "\n";
        body += "  br label %" + lresult + "\n";
        body += lresult + ":\n";
        if (discard) {
            body += "  store ptr " + computed + ", ptr " + res_slot + "\n";
        } else {
            const std::string dup = fast_box_int(new_i, false);
            body += "  store ptr " + dup + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        current_block = lslow;
        emit_lazy_location();
        const std::string slow_reg = "%fast_gcsr" + id;
        body += "  " + slow_reg +
                " = call ptr %compound_global_named(i64 " +
                std::to_string(site.slot) + ", ptr " + site.literal +
                ", i64 " + std::to_string(site.length) + ", i64 " +
                std::to_string(full_op) + ", ptr " + rhs + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_gc_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_global_incdec_value = [&](const fast_global_site &site,
                                        long long delta,
                                        bool prefix) -> std::string {
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("gincdec");
        const std::string cell = site.cell;
        const std::string lcell = "Lfast_gi_cell" + id;
        const std::string lcheck = "Lfast_gi_chk" + id;
        const std::string lstat = "Lfast_gi_stat" + id;
        const std::string lfast = "Lfast_gi_fast" + id;
        const std::string lrel = "Lfast_gi_rel" + id;
        const std::string lstore = "Lfast_gi_store" + id;
        const std::string lslow = "Lfast_gi_slow" + id;
        const std::string ldone = "Lfast_gi_done" + id;
        const std::string cell_ok = "%fast_gic" + id;
        body += "  " + cell_ok + " = icmp ne ptr " + cell + ", null\n";
        body += "  br i1 " + cell_ok + ", label %" + lcell +
                ", label %" + lslow + "\n";
        body += lcell + ":\n";
        const std::string old = "%fast_gio" + id;
        const std::string nonnull = "%fast_gin" + id;
        body += "  " + old + " = load ptr, ptr " + cell + "\n";
        body += "  " + nonnull + " = icmp ne ptr " + old + ", null\n";
        body += "  br i1 " + nonnull + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string is_int = fast_type_check_int(old);
        body += "  br i1 " + is_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string old_i = fast_unbox_int(old);
        const std::string new_i = fast_int_arith_checked(
            '+', old_i, std::to_string(delta), lslow);
        const std::string computed = fast_box_int(new_i, false);
        const std::string result =
            prefix ? fast_box_int(new_i, false) : fast_box_int(old_i, false);
        const std::string same = "%fast_gisame" + id;
        body += "  " + same + " = icmp eq ptr " + old + ", " + computed +
                "\n";
        body += "  br i1 " + same + ", label %" + lstore +
                ", label %" + lrel + "\n";
        body += lrel + ":\n";
        fast_release_known_int(old);
        body += "  br label %" + lstore + "\n";
        body += lstore + ":\n";
        body += "  store ptr " + computed + ", ptr " + cell + "\n";
        body += "  store ptr " + result + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_old = "%fast_giso" + id;
        body += "  " + slow_old + " = call ptr %load_global_named(i64 " +
                std::to_string(site.slot) + ", ptr " + site.literal +
                ", i64 " + std::to_string(site.length) + ")\n";
        const std::string one = "%fast_gione" + id;
        body += "  " + one + " = call ptr %make_int(i64 " +
                std::to_string(delta) + ")\n";
        const std::string updated = "%fast_giu" + id;
        body += "  " + updated + " = call ptr %binary_op(i64 43, ptr " +
                slow_old + ", ptr " + one + ")\n";
        body += "  call void %release_value(ptr " + one + ")\n";
        std::string pushed;
        if (!prefix) {
            pushed = "%fast_gip" + id;
            body += "  " + pushed + " = call ptr %dup_value(ptr " +
                    slow_old + ")\n";
        }
        body += "  call void %release_value(ptr " + slow_old + ")\n";
        const std::string stored = "%fast_gist" + id;
        body += "  " + stored + " = call ptr %store_global_named(i64 " +
                std::to_string(site.slot) + ", ptr " + site.literal +
                ", i64 " + std::to_string(site.length) + ", ptr " +
                updated + ")\n";
        if (prefix) {
            body += "  store ptr " + stored + ", ptr " + res_slot + "\n";
        } else {
            body += "  call void %release_value(ptr " + stored + ")\n";
            body += "  store ptr " + pushed + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_gi_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_compound_slot = [&](long long index,
                                  const std::string &rhs,
                                  int source_op,
                                  bool binary_assign,
                                  bool keep_result,
                                  bool discard) -> std::string {
        if (!fast_slot_int_ok(index, false) ||
            !fast_is_simple_int_op(source_op)) {
            emit_lazy_location();
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg + " = call ptr %compound_slot(ptr %frame, i64 " +
                    std::to_string(index) + ", i64 " +
                    std::to_string(source_op) + ", ptr " + rhs + ", i64 " +
                    (binary_assign ? "1" : "0") + ", i64 " +
                    (keep_result ? "1" : "0") + ")\n";
            return reg;
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("cslot");
        const std::string slot_addr = "%fast_csa" + id;
        const std::string old = "%fast_cso" + id;
        const std::string lval = "Lfast_cs_val" + id;
        const std::string lold = "Lfast_cs_old" + id;
        const std::string lstat = "Lfast_cs_stat" + id;
        const std::string lfast = "Lfast_cs_fast" + id;
        const std::string lreuse = "Lfast_cs_reuse" + id;
        const std::string lalloc = "Lfast_cs_alloc" + id;
        const std::string lhave = "Lfast_cs_have" + id;
        const std::string lslow = "Lfast_cs_slow" + id;
        const std::string ldone = "Lfast_cs_done" + id;
        body += "  " + slot_addr + " = getelementptr ptr, ptr %fast_slots, i64 " +
                std::to_string(index) + "\n";
        body += "  " + old + " = load ptr, ptr " + slot_addr + "\n";
        const std::string rnon = "%fast_csrn" + id;
        const std::string onon = "%fast_cson" + id;
        const std::string both = "%fast_csb" + id;
        body += "  " + rnon + " = icmp ne ptr " + rhs + ", null\n";
        body += "  " + onon + " = icmp ne ptr " + old + ", null\n";
        body += "  " + both + " = and i1 " + rnon + ", " + onon + "\n";
        body += "  br i1 " + both + ", label %" + lval +
                ", label %" + lslow + "\n";
        body += lval + ":\n";
        const std::string rt = fast_type_check_int(rhs);
        const std::string ot = fast_type_check_int(old);
        const std::string both_int = "%fast_csbi" + id;
        body += "  " + both_int + " = and i1 " + rt + ", " + ot + "\n";
        body += "  br i1 " + both_int + ", label %" + lold +
                ", label %" + lslow + "\n";
        body += lold + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lstat + "\n";
        body += lstat + ":\n";
        body += "  br label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string old_i = fast_unbox_int(old);
        const std::string rhs_i = fast_unbox_int(rhs);
        const std::string new_i =
            fast_int_arith_checked((char)source_op, old_i, rhs_i, lslow);
        const std::string iaddr = "%fast_csia" + id;
        const std::string ibyte = "%fast_csib" + id;
        const std::string interned = "%fast_csin" + id;
        body += "  " + iaddr + " = getelementptr i8, ptr " + old +
                ", i64 %fast_int_interned_off\n";
        body += "  " + ibyte + " = load i8, ptr " + iaddr + "\n";
        body += "  " + interned + " = icmp ne i8 " + ibyte + ", 0\n";
        body += "  br i1 " + interned + ", label %" + lalloc +
                ", label %" + lreuse + "\n";
        body += lreuse + ":\n";
        const std::string vaddr = "%fast_csva" + id;
        body += "  " + vaddr + " = getelementptr i8, ptr " + old +
                ", i64 %fast_int_val_off\n";
        body += "  store i64 " + new_i + ", ptr " + vaddr + "\n";
        body += "  store ptr " + old + ", ptr " + res_slot + "\n";
        body += "  br label %" + lhave + "\n";
        body += lalloc + ":\n";
        const std::string allocated = fast_box_int(new_i, false);
        body += "  store ptr " + allocated + ", ptr " + slot_addr + "\n";
        body += "  store ptr " + allocated + ", ptr " + res_slot + "\n";
        body += "  br label %" + lhave + "\n";
        body += lhave + ":\n";
        current_block = lhave;
        if (keep_result && !discard) {
            const std::string dup = fast_box_int(new_i, false);
            body += "  store ptr " + dup + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        current_block = lslow;
        emit_lazy_location();
        const std::string slow_reg = "%fast_cs_slowr" + id;
        body += "  " + slow_reg +
                " = call ptr %compound_slot(ptr %frame, i64 " +
                std::to_string(index) + ", i64 " +
                std::to_string(source_op) + ", ptr " + rhs + ", i64 " +
                (binary_assign ? "1" : "0") + ", i64 " +
                (keep_result ? "1" : "0") + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_cs_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto fast_incdec_slot = [&](long long index, long long delta,
                                bool prefix, bool keep_result,
                                bool discard) -> std::string {
        if (!fast_slot_int_ok(index, false)) {
            emit_lazy_location();
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg + " = call ptr %incdec_slot(ptr %frame, i64 " +
                    std::to_string(index) + ", i64 " +
                    std::to_string(delta) + ", i64 " +
                    (prefix ? "1" : "0") + ", i64 " +
                    (keep_result ? "1" : "0") + ")\n";
            return reg;
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("islot");
        const std::string slot_addr = "%fast_isa" + id;
        const std::string old = "%fast_iso" + id;
        const std::string lcheck = "Lfast_is_chk" + id;
        const std::string lstat = "Lfast_is_stat" + id;
        const std::string lfast = "Lfast_is_fast" + id;
        const std::string lrel = "Lfast_is_rel" + id;
        const std::string lstore = "Lfast_is_store" + id;
        const std::string lslow = "Lfast_is_slow" + id;
        const std::string ldone = "Lfast_is_done" + id;
        body += "  " + slot_addr + " = getelementptr ptr, ptr %fast_slots, i64 " +
                std::to_string(index) + "\n";
        body += "  " + old + " = load ptr, ptr " + slot_addr + "\n";
        const std::string nonnull = "%fast_isn" + id;
        body += "  " + nonnull + " = icmp ne ptr " + old + ", null\n";
        body += "  br i1 " + nonnull + ", label %" + lcheck +
                ", label %" + lslow + "\n";
        body += lcheck + ":\n";
        const std::string is_int = fast_type_check_int(old);
        body += "  br i1 " + is_int + ", label %" + lstat +
                ", label %" + lslow + "\n";
        body += lstat + ":\n";
        body += "  br i1 %fast_stats_on, label %" + lslow +
                ", label %" + lfast + "\n";
        body += lfast + ":\n";
        const std::string old_i = fast_unbox_int(old);
        const std::string new_i = fast_int_arith_checked(
            '+', old_i, std::to_string(delta), lslow);
        const std::string computed = fast_box_int(new_i, false);
        const std::string same = "%fast_issame" + id;
        body += "  " + same + " = icmp eq ptr " + old + ", " + computed +
                "\n";
        body += "  br i1 " + same + ", label %" + lstore +
                ", label %" + lrel + "\n";
        body += lrel + ":\n";
        fast_release_known_int(old);
        body += "  br label %" + lstore + "\n";
        body += lstore + ":\n";
        body += "  store ptr " + computed + ", ptr " + slot_addr + "\n";
        if (discard || !keep_result) {
            body += "  store ptr " + computed + ", ptr " + res_slot + "\n";
        } else if (prefix) {
            const std::string dup = fast_box_int(new_i, false);
            body += "  store ptr " + dup + ", ptr " + res_slot + "\n";
        } else {
            const std::string old_copy = fast_box_int(old_i, false);
            body += "  store ptr " + old_copy + ", ptr " + res_slot + "\n";
        }
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        emit_lazy_location();
        const std::string slow_reg = "%fast_is_slowr" + id;
        body += "  " + slow_reg +
                " = call ptr %incdec_slot(ptr %frame, i64 " +
                std::to_string(index) + ", i64 " +
                std::to_string(delta) + ", i64 " +
                (prefix ? "1" : "0") + ", i64 " +
                (keep_result ? "1" : "0") + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fast_is_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    int field_site_count = 0;
    auto emit_cached_field_read =
        [&](const fused_operand_desc &base_operand,
            const std::string &base_const, long long hint,
            const std::string &name_global, long long name_len,
            long long loc_line, long long loc_col) -> std::string {
        const int site = field_site_count++;
        if (site >= 16 || hint <= 0) {
            const std::string reg = "%v" + std::to_string(next++);
            auto operand_parts = [&](long long &kind, long long &index,
                                     std::string &constant_out) {
                kind = base_operand.kind;
                index = base_operand.kind == 2
                            ? 0
                            : (long long)base_operand.index;
                constant_out = base_operand.kind == 2
                                   ? base_const
                                   : std::string("null");
            };
            long long base_kind = 0;
            long long base_index = 0;
            std::string constant_out;
            operand_parts(base_kind, base_index, constant_out);
            body += "  " + reg +
                    " = call ptr %get_field_frame_hint_cached(ptr %frame, i64 " +
                    std::to_string(base_kind) + ", i64 " +
                    std::to_string(base_index) + ", ptr " + constant_out +
                    ", i64 " + std::to_string(hint) + ", ptr " +
                    name_global + ", i64 " + std::to_string(name_len) +
                    ", ptr null, i64 %fast_frame_serial, i64 " +
                    std::to_string(loc_line) + ", i64 " +
                    std::to_string(loc_col) + ")\n";
            return reg;
        }
        const std::string id = std::to_string(next++);
        const std::string res_slot = fast_ptr_temp("field");
        const std::string container = fast_operand_ptr(base_operand,
                                                       base_const);
        const std::string ltype = "Lfield_type" + id;
        const std::string lptr = "Lfield_ptr" + id;
        const std::string lcache = "Lfield_cache" + id;
        const std::string lfield = "Lfield_field" + id;
        const std::string lload = "Lfield_load" + id;
        const std::string lvalcheck = "Lfield_valchk" + id;
        const std::string ldup = "Lfield_dup" + id;
        const std::string lslow = "Lfield_slow" + id;
        const std::string ldone = "Lfield_done" + id;
        const std::string entry = "%v" + std::to_string(next++);
        body += "  " + entry +
                " = getelementptr i8, ptr %fast_field_cache, i64 " +
                std::to_string(site * 32) + "\n";
        const std::string cnon = "%fc_non" + id;
        body += "  " + cnon + " = icmp ne ptr " + container + ", null\n";
        body += "  br i1 " + cnon + ", label %" + ltype + ", label %" +
                lslow + "\n";
        body += ltype + ":\n";
        const std::string taddr = "%fc_ta" + id;
        const std::string tval = "%fc_tv" + id;
        const std::string isstruct = "%fc_is" + id;
        body += "  " + taddr + " = getelementptr i8, ptr " + container +
                ", i64 %fast_type_off\n";
        body += "  " + tval + " = load i32, ptr " + taddr + "\n";
        body += "  " + isstruct + " = icmp eq i32 " + tval +
                ", %fast_struct_tag_i32\n";
        body += "  br i1 " + isstruct + ", label %" + lptr + ", label %" +
                lslow + "\n";
        body += lptr + ":\n";
        const std::string def_addr = "%fc_da" + id;
        const std::string def_reg = "%fc_def" + id;
        const std::string pay_addr = "%fc_pa" + id;
        const std::string pay_reg = "%fc_pay" + id;
        const std::string dnon = "%fc_dn" + id;
        const std::string pnon = "%fc_pn" + id;
        const std::string bn = "%fc_bn" + id;
        body += "  " + def_addr + " = getelementptr i8, ptr " + container +
                ", i64 %fast_struct_def_off\n";
        body += "  " + def_reg + " = load ptr, ptr " + def_addr + "\n";
        body += "  " + pay_addr + " = getelementptr i8, ptr " + container +
                ", i64 %fast_struct_payload_off\n";
        body += "  " + pay_reg + " = load ptr, ptr " + pay_addr + "\n";
        body += "  " + dnon + " = icmp ne ptr " + def_reg + ", null\n";
        body += "  " + pnon + " = icmp ne ptr " + pay_reg + ", null\n";
        body += "  " + bn + " = and i1 " + dnon + ", " + pnon + "\n";
        body += "  br i1 " + bn + ", label %" + lcache + ", label %" +
                lslow + "\n";
        body += lcache + ":\n";
        const std::string cdef = "%fc_cd" + id;
        const std::string defok = "%fc_dok" + id;
        const std::string cser = "%fc_cs" + id;
        const std::string serok = "%fc_sok" + id;
        const std::string cgen = "%fc_cg" + id;
        const std::string gen = "%fc_g" + id;
        const std::string genok = "%fc_gok" + id;
        const std::string ok1 = "%fc_ok1" + id;
        const std::string ok2 = "%fc_ok2" + id;
        body += "  " + cdef + " = load ptr, ptr " + entry + "\n";
        body += "  " + defok + " = icmp eq ptr " + def_reg + ", " + cdef +
                "\n";
        body += "  " + cser + " = getelementptr i8, ptr " + entry +
                ", i64 24\n";
        const std::string cserv = "%fc_csv" + id;
        body += "  " + cserv + " = load i64, ptr " + cser + "\n";
        body += "  " + serok + " = icmp eq i64 " + cserv +
                ", %fast_frame_serial\n";
        body += "  " + cgen + " = getelementptr i8, ptr " + entry +
                ", i64 16\n";
        body += "  " + cgen + "_v = load i64, ptr " + cgen + "\n";
        body += "  " + gen + " = load i64, ptr %fast_struct_gen_addr\n";
        body += "  " + genok + " = icmp eq i64 " + gen + ", " + cgen +
                "_v\n";
        body += "  " + ok1 + " = and i1 " + defok + ", " + serok + "\n";
        body += "  " + ok2 + " = and i1 " + ok1 + ", " + genok + "\n";
        body += "  br i1 " + ok2 + ", label %" + lfield + ", label %" +
                lslow + "\n";
        body += lfield + ":\n";
        const std::string cfield_addr = "%fc_fa" + id;
        const std::string cfield = "%fc_fi" + id;
        const std::string fields_ptr = "%fc_fp" + id;
        const std::string size_addr = "%fc_sa" + id;
        const std::string fsize = "%fc_fs" + id;
        const std::string fnonneg = "%fc_fnn" + id;
        const std::string finrange = "%fc_fir" + id;
        const std::string kok = "%fc_kok" + id;
        body += "  " + cfield_addr + " = getelementptr i8, ptr " + entry +
                ", i64 8\n";
        body += "  " + cfield + " = load i64, ptr " + cfield_addr + "\n";
        body += "  " + fields_ptr + " = getelementptr i8, ptr " + pay_reg +
                ", i64 %fast_payload_fields_off\n";
        body += "  " + size_addr + " = getelementptr i8, ptr " + fields_ptr +
                ", i64 %fast_field_size_off\n";
        body += "  " + fsize + " = load i64, ptr " + size_addr + "\n";
        body += "  " + fnonneg + " = icmp sge i64 " + cfield + ", 0\n";
        body += "  " + finrange + " = icmp ult i64 " + cfield + ", " +
                fsize + "\n";
        body += "  " + kok + " = and i1 " + fnonneg + ", " + finrange +
                "\n";
        body += "  br i1 " + kok + ", label %" + lload + ", label %" +
                lslow + "\n";
        body += lload + ":\n";
        const std::string data_addr = "%fc_dta" + id;
        const std::string data_ptr = "%fc_dtp" + id;
        const std::string elem_addr = "%fc_ea" + id;
        const std::string fval = "%fc_fv" + id;
        const std::string vnon = "%fc_vn" + id;
        body += "  " + data_addr + " = getelementptr i8, ptr " + fields_ptr +
                ", i64 %fast_field_data_off\n";
        body += "  " + data_ptr + " = load ptr, ptr " + data_addr + "\n";
        body += "  " + elem_addr + " = getelementptr ptr, ptr " + data_ptr +
                ", i64 " + cfield + "\n";
        body += "  " + fval + " = load ptr, ptr " + elem_addr + "\n";
        body += "  " + vnon + " = icmp ne ptr " + fval + ", null\n";
        body += "  br i1 " + vnon + ", label %" + lvalcheck +
                ", label %" + lslow + "\n";
        body += lvalcheck + ":\n";
        const std::string isint = fast_type_check_int(fval);
        body += "  br i1 " + isint + ", label %" + ldup + ", label %" +
                lslow + "\n";
        body += ldup + ":\n";
        const std::string iv = fast_unbox_int(fval);
        const std::string copy = fast_box_int(iv, false);
        body += "  store ptr " + copy + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += lslow + ":\n";
        long long base_kind = base_operand.kind;
        long long base_index = base_operand.kind == 2
                                   ? 0
                                   : (long long)base_operand.index;
        std::string constant_out =
            base_operand.kind == 2 ? base_const : std::string("null");
        const std::string slow_reg = "%fc_slow" + id;
        body += "  " + slow_reg +
                " = call ptr %get_field_frame_hint_cached(ptr %frame, i64 " +
                std::to_string(base_kind) + ", i64 " +
                std::to_string(base_index) + ", ptr " + constant_out +
                ", i64 " + std::to_string(hint) + ", ptr " + name_global +
                ", i64 " + std::to_string(name_len) + ", ptr " + entry +
                ", i64 %fast_frame_serial, i64 " +
                std::to_string(loc_line) + ", i64 " +
                std::to_string(loc_col) + ")\n";
        body += "  store ptr " + slow_reg + ", ptr " + res_slot + "\n";
        body += "  br label %" + ldone + "\n";
        body += ldone + ":\n";
        current_block = ldone;
        const std::string out = "%fc_out" + id;
        body += "  " + out + " = load ptr, ptr " + res_slot + "\n";
        return out;
    };
    auto emit_aot_0 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::Nop:
                break;
            case ski::bc::Op::LoadParam: {
                if (instruction.b >= nparams)
                    { fail(error, "parameter index out of range"); return -1; }
                if (borrowed_arg_loads.count((std::uint32_t)pc)) {
                    const std::string addr = "%v" + std::to_string(next++);
                    body += "  " + addr +
                            " = getelementptr ptr, ptr %fast_params, i64 " +
                            std::to_string(instruction.b) + "\n";
                    const std::string raw = "%v" + std::to_string(next++);
                    body += "  " + raw + " = load ptr, ptr " + addr + "\n";
                    stack_item item;
                    item.reg = raw;
                    item.owned = false;
                    item.gc_safe = true;
                    stack.push_back(std::move(item));
                    break;
                }
                const std::string value = fast_load_frame_value(
                    "%fast_params", instruction.b);
                {
                    stack_item item;
                    item.reg = value;
                    item.owned = true;
                    item.gc_safe =
                        instruction.b < bytecode_ir.param_types.size() &&
                        constraint_gc_safe(
                            bytecode_ir.param_types[instruction.b]);
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::StoreParam: {
                if (instruction.b >= nparams)
                    { fail(error, "parameter index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "store-param on an empty stack"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                std::string stored = value.reg;
                if (!value.owned) {
                    stored = "%v" + std::to_string(next++);
                    body += "  " + stored + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %param_store(ptr %frame, "
                        "i64 " + std::to_string(instruction.b) + ", ptr " +
                        stored + ", i64 " +
                        ((instruction.flags & ski::bc::kInstrFlagStoreExact)
                             ? "1"
                             : "0") +
                        ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::LoadConst: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "constant index out of range"); return -1; }
                const ski::bc::Constant &constant =
                    bytecode_ir.consts[instruction.b];
                /* Peephole: LoadConst(int) + StoreSlot/DefineSlot(discard) */
                if (pc + 1 < bytecode_ir.code.size() &&
                    !targets.count((std::uint32_t)(pc + 1)) &&
                    constant.kind == ski::bc::ConstantKind::Value &&
                    constant.value && constant.value->type == T_int) {
                    const ski::bc::Instr &next_ins = bytecode_ir.code[pc + 1];
                    const ski::bc::Op next_op = (ski::bc::Op)next_ins.op;
                    const bool is_store =
                        next_op == ski::bc::Op::StoreSlot ||
                        next_op == ski::bc::Op::DefineSlot;
                    if (is_store && next_ins.b < slot_count &&
                        fast_slot_int_ok(next_ins.b,
                                         next_op == ski::bc::Op::DefineSlot) &&
                        can_discard_result(pc + 1)) {
                        (void)mark_result_discarded(pc + 1);
                        const long long iv =
                            ((struct int_value_t *)constant.value.get())->value;
                        const std::string reg = "%v" + std::to_string(next++);
                        body += "  " + reg + " = call ptr %make_int(i64 " +
                                std::to_string(iv) + ")\n";
                        const std::string stored = fast_store_slot(
                            (long long)next_ins.b, reg,
                            next_op == ski::bc::Op::DefineSlot,
                            (next_ins.flags & ski::bc::kInstrFlagStoreExact) != 0,
                            true);
                        if (!emit_value_failure_check(stored))
                            { fail(error, "inconsistent state at a handler merge"); return -1; }
                        skip_until_pc = pc + 2;
                        break;
                    }
                }
                auto cached = cached_constants.find(instruction.b);
                if (cached != cached_constants.end()) {
                    const bool singleton = constant_is_singleton(constant);
                    stack_item item;
                    item.reg = cached->second;
                    item.owned = singleton;
                    item.release_noop = singleton;
                    item.gc_safe = constant_gc_safe(constant);
                    stack.push_back(std::move(item));
                    break;
                }
                std::string reg;
                if (constant.kind == ski::bc::ConstantKind::Value &&
                    constant.value) {
                    if (!materialize_constant(instruction.b, reg))
                        { fail(error,
                                    "cannot materialize constant value"); return -1; }
                } else {
                    /* The VM treats non-value or null constants as null. */
                    reg = "%v" + std::to_string(next++);
                    body += "  " + reg +
                            " = call ptr %null_value()\n";
                }
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.release_noop = constant_is_singleton(constant);
                    item.gc_safe = constant_gc_safe(constant);
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::LoadNull: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %null_value()\n";
                stack_item item;
                item.reg = reg;
                item.owned = true;
                item.gc_safe = true;
                item.release_noop = true;
                stack.push_back(std::move(item));
                break;
            }
            case ski::bc::Op::Dup: {
                if (stack.empty())
                    { fail(error, "dup on an empty stack"); return -1; }
                if (stack.back().release_noop) {
                    stack_item item;
                    item.reg = stack.back().reg;
                    item.owned = true;
                    item.gc_safe = stack.back().gc_safe;
                    item.release_noop = true;
                    stack.push_back(std::move(item));
                    break;
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %dup_value(ptr " +
                        stack.back().reg + ")\n";
                stack_item item;
                item.reg = reg;
                item.owned = true;
                item.gc_safe = stack.back().gc_safe;
                stack.push_back(std::move(item));
                break;
            }
            case ski::bc::Op::Swap: {
                if (stack.size() < 2)
                    { fail(error, "swap on a short stack"); return -1; }
                std::swap(stack[stack.size() - 1], stack[stack.size() - 2]);
                break;
            }
            case ski::bc::Op::Pop: {
                /* Scope markers are not modelled; an empty pop is a no-op. */
                if (stack.empty())
                    break;
                if (stack.back().owned)
                    body += "  call void %release_value(ptr " +
                            stack.back().reg + ")\n";
                stack.pop_back();
                break;
            }
            case ski::bc::Op::Neg: {
                if (stack.empty())
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item operand = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %unary_op(i64 45, ptr " +
                        operand.reg + ")\n";
                if (operand.owned)
                    body += "  call void %release_value(ptr " +
                            operand.reg + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = operand.gc_safe;
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::BitNot: {
                if (stack.empty())
                    { fail(error, "stack underflow"); return -1; }
                const stack_item operand = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %unary_op(i64 126, ptr " +
                        operand.reg + ")\n";
                if (operand.owned)
                    body += "  call void %release_value(ptr " +
                            operand.reg + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = operand.gc_safe;
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::Add:
            case ski::bc::Op::Sub:
            case ski::bc::Op::Mul:
            case ski::bc::Op::Div:
            case ski::bc::Op::Mod:
            case ski::bc::Op::BitAnd:
            case ski::bc::Op::BitOr:
            case ski::bc::Op::BitXor:
            case ski::bc::Op::Shl:
            case ski::bc::Op::Shr:
            case ski::bc::Op::Ushr:
            case ski::bc::Op::ListConcatSelf:
            case ski::bc::Op::StringAppendSelf: {
                if (stack.size() < 2)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                const char source_op = *binary_char(op);
                const bool consume_left = lhs.owned && !lhs.release_noop;
                const bool consume_right = rhs.owned && !rhs.release_noop;
                const std::string reg = fast_binary_int(
                    source_op, lhs.reg, rhs.reg,
                    consume_left, consume_right,
                    [&]() -> std::string {
                        const std::string slow = "%v" + std::to_string(next++);
                        body += "  " + slow + " = call ptr %binary_op(i64 " +
                                std::to_string((int)source_op) + ", ptr " +
                                lhs.reg + ", ptr " + rhs.reg + ")\n";
                        return slow;
                    });
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = lhs.gc_safe && rhs.gc_safe;
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::CmpJump: {
                if (stack.size() < 2)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                const int compare_op = instruction.flags & 0x7f;
                const std::string cmp = fast_compare_int(
                    compare_op, lhs.reg, rhs.reg,
                    [&]() -> std::string {
                        const std::string slow =
                            "%v" + std::to_string(next++);
                        body += "  " + slow +
                                " = call i64 %compare_values(i64 " +
                                std::to_string(compare_op) + ", ptr " +
                                lhs.reg + ", ptr " + rhs.reg + ")\n";
                        return slow;
                    });
                if (rhs.owned && !rhs.release_noop)
                    fast_release_value_generic(rhs.reg);
                if (lhs.owned && !lhs.release_noop)
                    fast_release_value_generic(lhs.reg);
                if (!record_state(instruction.b, stack) ||
                    !record_state((std::uint32_t)pc + 1, stack))
                    { fail(error,
                                "inconsistent stack at a branch merge"); return -1; }
                if (instruction.b <= pc && stack.empty() &&
                    handler_states.empty()) {
                    if (!emit_safepoint())
                        return -1;
                }

                const bool jump_true = (instruction.flags & 0x80) != 0;
                const std::string cond = "%cond" + std::to_string(next++);
                body += "  " + cond + " = icmp " +
                        (jump_true ? "ne" : "eq") + " i64 " + cmp + ", 0\n";
                body += "  br i1 " + cond + ", label %L" +
                        std::to_string(instruction.b) + ", label %L" +
                        std::to_string(pc + 1) + "\n";
                reachable = false;
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_1 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue: {
                if (stack.empty())
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item condition = stack.back();
                stack.pop_back();
                const std::string truth = "%truth" + std::to_string(next++);
                body += "  " + truth + " = call i64 %truthy(ptr " +
                        condition.reg + ")\n";
                if (condition.owned)
                    body += "  call void %release_value(ptr " +
                            condition.reg + ")\n";
                if (!record_state(instruction.b, stack) ||
                    !record_state((std::uint32_t)pc + 1, stack))
                    { fail(error,
                                "inconsistent stack at a branch merge"); return -1; }
                if (instruction.b <= pc && stack.empty() &&
                    handler_states.empty()) {
                    if (!emit_safepoint())
                        return -1;
                }

                const std::string cond = "%cond" + std::to_string(next++);
                body += "  " + cond + " = icmp " +
                        (op == ski::bc::Op::JumpIfTrue ? "ne" : "eq") +
                        " i64 " + truth + ", 0\n";
                body += "  br i1 " + cond + ", label %L" +
                        std::to_string(instruction.b) + ", label %L" +
                        std::to_string(pc + 1) + "\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::Jump: {
                if (!record_state(instruction.b, stack))
                    { fail(error, "inconsistent state at a branch merge"); return -1; }
                if (instruction.b <= pc && stack.empty() &&
                    handler_states.empty()) {
                    if (!emit_safepoint())
                        return -1;
                }
                body += "  br label %L" + std::to_string(instruction.b) +
                        "\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::PushScope:
                if (!elide_block_scopes)
                    body += "  call void %push_scope(ptr %frame)\n";
                break;
            case ski::bc::Op::PopScope: {
                if (!elide_block_scopes) {
                    const bool rooted = emit_root_push({});
                    body += "  call void %pop_scope(ptr %frame)\n";
                    emit_root_pop(rooted);
                }
                break;
            }
            case ski::bc::Op::DeferPush:
                body += "  call void %defer_push(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ")\n";
                break;
            case ski::bc::Op::Return: {
                if (stack.empty())
                    { fail(error, "return without a value"); return -1; }
                const stack_item top = stack.back();
                if (top.owned) {
                    body += "  store ptr " + top.reg +
                            ", ptr %ret_slot\n";
                } else {
                    const std::string reg = "%d" + std::to_string(next++);
                    body += "  " + reg + " = call ptr %dup_value(ptr " +
                            top.reg + ")\n";
                    body += "  store ptr " + reg + ", ptr %ret_slot\n";
                }
                body += "  br label %cleanup\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::LoadSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                auto fused_method = fused_method_by_load.find(
                    (std::uint32_t)pc);
                if (fused_method != fused_method_by_load.end()) {
                    const std::string addr =
                        "%v" + std::to_string(next++);
                    body += "  " + addr +
                            " = getelementptr ptr, ptr %fast_slots, i64 " +
                            std::to_string(instruction.b) + "\n";
                    const std::string raw =
                        "%v" + std::to_string(next++);
                    body += "  " + raw + " = load ptr, ptr " + addr + "\n";
                    stack_item item;
                    item.reg = raw;
                    item.owned = false;
                    item.fused_method_site =
                        (int)fused_method->second;
                    item.gc_safe = true;
                    stack.push_back(item);
                    break;
                }
                if (borrowed_arg_loads.count((std::uint32_t)pc)) {
                    const std::string addr = "%v" + std::to_string(next++);
                    body += "  " + addr +
                            " = getelementptr ptr, ptr %fast_slots, i64 " +
                            std::to_string(instruction.b) + "\n";
                    const std::string raw = "%v" + std::to_string(next++);
                    body += "  " + raw + " = load ptr, ptr " + addr + "\n";
                    stack_item item;
                    item.reg = raw;
                    item.owned = false;
                    item.gc_safe = true;
                    stack.push_back(std::move(item));
                    break;
                }
                if (pc + 1 < bytecode_ir.code.size() &&
                    !targets.count((std::uint32_t)(pc + 1))) {
                    const ski::bc::Instr &next_ins = bytecode_ir.code[pc + 1];
                    const ski::bc::Op next_op = (ski::bc::Op)next_ins.op;
                    const bool is_store =
                        next_op == ski::bc::Op::StoreSlot ||
                        next_op == ski::bc::Op::DefineSlot;
                    if (is_store &&
                        next_ins.b != instruction.b &&
                        fast_slot_int_ok(instruction.b, false) &&
                        fast_slot_int_ok(next_ins.b,
                                         next_op == ski::bc::Op::DefineSlot) &&
                        can_discard_result(pc + 1)) {
                        (void)mark_result_discarded(pc + 1);
                        // Int fast copy: src slot -> dst slot, result discarded.
                        const std::string id = std::to_string(next++);
                        const std::string src_addr = "%v" + std::to_string(next++);
                        body += "  " + src_addr +
                                " = getelementptr ptr, ptr %fast_slots, i64 " +
                                std::to_string(instruction.b) + "\n";
                        const std::string src = "%v" + std::to_string(next++);
                        body += "  " + src + " = load ptr, ptr " + src_addr + "\n";
                        const std::string dst_addr = "%v" + std::to_string(next++);
                        body += "  " + dst_addr +
                                " = getelementptr ptr, ptr %fast_slots, i64 " +
                                std::to_string(next_ins.b) + "\n";
                        const std::string dst_old = "%v" + std::to_string(next++);
                        body += "  " + dst_old + " = load ptr, ptr " + dst_addr + "\n";
                        const std::string lstore = "Lsc_store" + id;
                        const std::string lslow = "Lsc_slow" + id;
                        const std::string ldone = "Lsc_done" + id;
                        const std::string snonnull = "%sc_sn" + id;
                        body += "  " + snonnull + " = icmp ne ptr " + src + ", null\n";
                        body += "  br i1 " + snonnull + ", label %Lsc_int" + id + ", label %" + lslow + "\n";
                        body += "Lsc_int" + id + ":\n";
                        const std::string sint = fast_type_check_int(src);
                        body += "  br i1 " + sint + ", label %Lsc_old" + id + ", label %" + lslow + "\n";
                        body += "Lsc_old" + id + ":\n";
                        const std::string oldnonnull = "%sc_on" + id;
                        body += "  " + oldnonnull + " = icmp ne ptr " + dst_old + ", null\n";
                        body += "  br i1 " + oldnonnull + ", label %Lsc_oldi" + id + ", label %" + lstore + "\n";
                        body += "Lsc_oldi" + id + ":\n";
                        const std::string oint = fast_type_check_int(dst_old);
                        body += "  br i1 " + oint + ", label %Lsc_relchk" + id + ", label %" + lslow + "\n";
                        body += "Lsc_relchk" + id + ":\n";
                        body += "  br i1 %fast_stats_on, label %" + lslow + ", label %Lsc_fast" + id + "\n";
                        body += "Lsc_fast" + id + ":\n";
                        const std::string same = "%sc_same" + id;
                        body += "  " + same + " = icmp eq ptr " + dst_old + ", " + src + "\n";
                        body += "  br i1 " + same + ", label %" + ldone + ", label %Lsc_do" + id + "\n";
                        body += "Lsc_do" + id + ":\n";
                        const std::string oiaddr = "%sc_oia" + id;
                        body += "  " + oiaddr + " = getelementptr i8, ptr " + dst_old + ", i64 %fast_int_interned_off\n";
                        const std::string oiv = "%sc_oiv" + id;
                        body += "  " + oiv + " = load i8, ptr " + oiaddr + "\n";
                        const std::string ointern = "%sc_oin" + id;
                        body += "  " + ointern + " = icmp eq i8 " + oiv + ", 0\n";
                        body += "  br i1 " + ointern + ", label %Lsc_rel" + id + ", label %" + lstore + "\n";
                        body += "Lsc_rel" + id + ":\n";
                        fast_release_known_int(dst_old);
                        body += "  br label %" + lstore + "\n";
                        body += lstore + ":\n";
                        const std::string sv = fast_unbox_int(src);
                        const std::string boxed = fast_box_int(sv, false);
                        body += "  store ptr " + boxed + ", ptr " + dst_addr + "\n";
                        body += "  br label %" + ldone + "\n";
                        body += lslow + ":\n";
                        emit_lazy_location();
                        const std::string dup = "%v" + std::to_string(next++);
                        body += "  " + dup + " = call ptr %dup_value(ptr " + src + ")\n";
                        const std::string st = "%v" + std::to_string(next++);
                        body += "  " + st + " = call ptr %slot_store_discard(ptr %frame, i64 " +
                                std::to_string(next_ins.b) +
                                ", ptr " + dup + ", i64 " +
                                (next_op == ski::bc::Op::DefineSlot ? "1" : "0") +
                                ", i64 " +
                                ((next_ins.flags & ski::bc::kInstrFlagStoreExact) ? "1" : "0") +
                                ")\n";
                        const std::string ok = "%v" + std::to_string(next++);
                        body += "  " + ok + " = icmp eq ptr " + st + ", null\n";
                        const std::string lfail = "Lsc_fail" + id;
                        body += "  br i1 " + ok + ", label %" + lfail + ", label %" + ldone + "\n";
                        body += lfail + ":\n";
                        body += "  br label %" + ldone + "\n";
                        body += ldone + ":\n";
                        current_block = ldone;
                        skip_until_pc = pc + 2;
                        break;
                    }
                }
                const std::string reg = fast_load_frame_value(
                    "%fast_slots", instruction.b);
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe =
                        instruction.b < bytecode_ir.slots.size() &&
                        constraint_gc_safe(
                            bytecode_ir.slots[instruction.b].type);
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::DefineSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "store-slot on an empty stack"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                std::string stored = value.reg;
                if (!value.owned) {
                    stored = "%v" + std::to_string(next++);
                    body += "  " + stored + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                }
                const bool discard = mark_result_discarded(pc);
                const std::string reg = fast_store_slot(
                    (long long)instruction.b, stored,
                    op == ski::bc::Op::DefineSlot,
                    (instruction.flags & ski::bc::kInstrFlagStoreExact) != 0,
                    discard);
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::ClearSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                if (!bytecode_ir.has_closures && !bytecode_ir.uses_defers) {
                    const std::string addr = "%v" + std::to_string(next++);
                    body += "  " + addr +
                            " = getelementptr ptr, ptr %fast_slots, i64 " +
                            std::to_string(instruction.b) + "\n";
                    const std::string old = "%v" + std::to_string(next++);
                    body += "  " + old + " = load ptr, ptr " + addr + "\n";
                    body += "  store ptr null, ptr " + addr + "\n";
                    fast_release_value_generic(old);
                    break;
                }
                body += "  call void %frame_clear_slot(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ")\n";
                break;
            }
            case ski::bc::Op::Not: {
                if (stack.empty())
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item operand = stack.back();
                stack.pop_back();
                const std::string truth = "%truth" + std::to_string(next++);
                body += "  " + truth + " = call i64 %truthy(ptr " +
                        operand.reg + ")\n";
                if (operand.owned)
                    body += "  call void %release_value(ptr " +
                            operand.reg + ")\n";
                const std::string bit = "%not" + std::to_string(next++);
                body += "  " + bit + " = icmp eq i64 " + truth + ", 0\n";
                const std::string wide = "%noti" + std::to_string(next++);
                body += "  " + wide + " = zext i1 " + bit + " to i64\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " + wide +
                        ")\n";
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = true;
                    item.release_noop = true;
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe: {
                if (stack.size() < 2)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item rhs = stack.back();
                stack.pop_back();
                const stack_item lhs = stack.back();
                stack.pop_back();
                /* compare_values returns 1 when the requested relation holds,
                 * so only `!=` inverts the final truth value. */
                int compare_op = 4;
                const char *predicate = "ne";
                switch (op) {
                    case ski::bc::Op::CmpEq:
                        compare_op = 4; predicate = "ne"; break;
                    case ski::bc::Op::CmpNe:
                        compare_op = 3; predicate = "ne"; break;
                    case ski::bc::Op::CmpLt:
                        compare_op = 2; predicate = "ne"; break;
                    case ski::bc::Op::CmpLe:
                        compare_op = 6; predicate = "ne"; break;
                    case ski::bc::Op::CmpGt:
                        compare_op = 1; predicate = "ne"; break;
                    default:
                        compare_op = 5; predicate = "ne"; break;
                }
                const std::string cmp = fast_compare_int(
                    compare_op, lhs.reg, rhs.reg,
                    [&]() -> std::string {
                        const std::string slow =
                            "%v" + std::to_string(next++);
                        body += "  " + slow +
                                " = call i64 %compare_values(i64 " +
                                std::to_string(compare_op) + ", ptr " +
                                lhs.reg + ", ptr " + rhs.reg + ")\n";
                        return slow;
                    });
                if (rhs.owned && !rhs.release_noop)
                    fast_release_value_generic(rhs.reg);
                if (lhs.owned && !lhs.release_noop)
                    fast_release_value_generic(lhs.reg);
                const std::string bit = "%cmpb" + std::to_string(next++);
                body += "  " + bit + " = icmp " + predicate + " i64 " + cmp +
                        ", 0\n";
                const std::string wide = "%cmpi" + std::to_string(next++);
                body += "  " + wide + " = zext i1 " + bit + " to i64\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " + wide +
                        ")\n";
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = true;
                    item.release_noop = true;
                    stack.push_back(std::move(item));
                }
                break;
            }
            case ski::bc::Op::Call:
            case ski::bc::Op::TailCall: {
                const std::size_t argc = instruction.b;
                if (stack.size() < argc + 1)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                std::vector<stack_item> call_args(argc);
                for (std::size_t i = argc; i > 0; --i) {
                    call_args[i - 1] = stack.back();
                    stack.pop_back();
                }
                stack_item callee = stack.back();
                stack.pop_back();
                if ((instruction.flags & 8) != 0) {
                    if (!callee.owned) {
                        const std::string copy =
                            "%v" + std::to_string(next++);
                        body += "  " + copy +
                                " = call ptr %dup_value(ptr " + callee.reg +
                                ")\n";
                        callee.reg = copy;
                        callee.owned = true;
                    }
                    const std::string bound =
                        "%v" + std::to_string(next++);
                    body += "  " + bound +
                            " = call ptr %bind_type_args(ptr " + callee.reg +
                            ", i64 " + std::to_string(instruction.a) + ")\n";
                    callee.reg = bound;
                }
                const auto direct_call_it =
                    boxed_direct_by_call.find((std::uint32_t)pc);
                const bool boxed_direct_call =
                    direct_call_it != boxed_direct_by_call.end() &&
                    callee.direct_callee_site ==
                        (int)direct_call_it->second;
                if (direct_call_it != boxed_direct_by_call.end() &&
                    !boxed_direct_call) {
                    fail(error,
                         "boxed direct callee stack state mismatch");
                    return -1;
                }
                const boxed_direct_site *direct_site =
                    boxed_direct_call
                        ? &boxed_direct_sites[direct_call_it->second]
                        : nullptr;
                const bool borrowed_direct_call =
                    boxed_direct_call && direct_site &&
                    direct_site->stable_borrow;
                const bool direct_arity_fast =
                    boxed_direct_call && argc <= 3;
                std::string array = "null";
                if (argc > 0 && !direct_arity_fast) {
                    const std::string id = std::to_string(next++);
                    array = "%call_args" + id;
                    hoisted_alloc(array, "ptr", argc);
                    for (std::size_t i = 0; i < argc; ++i) {
                        const std::string slot =
                            "%call_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(argc) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + call_args[i].reg +
                                ", ptr " + slot + "\n";
                    }
                }
                std::vector<const stack_item *> call_root_items;
                call_root_items.reserve(argc + 1);
                if (!boxed_direct_call)
                    call_root_items.push_back(&callee);
                for (const stack_item &item : call_args)
                    call_root_items.push_back(&item);
                if ((instruction.flags & (1 | 4)) != 0) {
                    const std::string reg = "%v" + std::to_string(next++);
                    const bool rooted =
                        emit_root_push_filtered(call_root_items);
                    body += "  " + reg +
                            " = call ptr %call_value_launch(ptr " +
                            callee.reg + ", ptr " + array + ", i64 " +
                            std::to_string(argc) + ", i64 " +
                            std::to_string(instruction.flags) + ")\n";
                    emit_root_pop(rooted);
                    if (callee.owned)
                        body += "  call void %release_value(ptr " +
                                callee.reg + ")\n";
                    for (const stack_item &item : call_args) {
                        if (item.owned)
                            body += "  call void %release_value(ptr " +
                                    item.reg + ")\n";
                    }
                    stack.push_back({reg, true});
                    break;
                }
                const std::string reg = "%v" + std::to_string(next++);
                const bool rooted =
                    emit_root_push_filtered(call_root_items);
                if (borrowed_direct_call && argc == 0) {
                    body += "  " + reg +
                            " = call ptr %borrowed_call_handle0(ptr " + callee.reg +
                            ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                } else if (borrowed_direct_call && argc == 1) {
                    body += "  " + reg +
                            " = call ptr %borrowed_call_handle1(ptr " + callee.reg +
                            ", ptr " + call_args[0].reg + ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                } else if (borrowed_direct_call && argc == 2) {
                    body += "  " + reg +
                            " = call ptr %borrowed_call_handle2(ptr " + callee.reg +
                            ", ptr " + call_args[0].reg + ", ptr " +
                            call_args[1].reg + ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                } else if (borrowed_direct_call && argc == 3) {
                    body += "  " + reg +
                            " = call ptr %borrowed_call_handle3(ptr " + callee.reg +
                            ", ptr " + call_args[0].reg + ", ptr " +
                            call_args[1].reg + ", ptr " + call_args[2].reg +
                            ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                } else if (borrowed_direct_call) {
                    body += "  " + reg +
                            " = call ptr %borrowed_call_handle(ptr " + callee.reg +
                            ", ptr " + array + ", i64 " +
                            std::to_string(argc) + ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                } else if (boxed_direct_call && argc == 0) {
                    body += "  " + reg +
                            " = call ptr %boxed_direct_call_handle0(ptr %frame, ptr %error_slot)\n";
                } else if (boxed_direct_call && argc == 1) {
                    body += "  " + reg +
                            " = call ptr %boxed_direct_call_handle1(ptr %frame, ptr " +
                            call_args[0].reg + ", ptr %error_slot)\n";
                } else if (boxed_direct_call && argc == 2) {
                    body += "  " + reg +
                            " = call ptr %boxed_direct_call_handle2(ptr %frame, ptr " +
                            call_args[0].reg + ", ptr " +
                            call_args[1].reg + ", ptr %error_slot)\n";
                } else if (boxed_direct_call && argc == 3) {
                    body += "  " + reg +
                            " = call ptr %boxed_direct_call_handle3(ptr %frame, ptr " +
                            call_args[0].reg + ", ptr " +
                            call_args[1].reg + ", ptr " +
                            call_args[2].reg + ", ptr %error_slot)\n";
                } else if (boxed_direct_call) {
                    body += "  " + reg +
                            " = call ptr %boxed_direct_call_handle(ptr %frame, ptr " +
                            array + ", i64 " + std::to_string(argc) +
                            ", ptr %error_slot)\n";
                } else {
                    body += "  " + reg +
                            " = call ptr %call_value_checked(ptr " + callee.reg +
                            ", ptr " + array + ", i64 " + std::to_string(argc) +
                            ", ptr %error_slot, i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                }
                emit_root_pop(rooted);
                if (!boxed_direct_call && callee.owned)
                    body += "  call void %release_value(ptr " + callee.reg +
                            ")\n";
                for (const stack_item &item : call_args) {
                    if (item.owned)
                        body += "  call void %release_value(ptr " +
                                item.reg + ")\n";
                }
                const std::string id = std::to_string(next++);
                const std::string err = "%v" + std::to_string(next++);
                body += "  " + err + " = load ptr, ptr %error_slot\n";
                const std::string failed = "%v" + std::to_string(next++);
                body += "  " + failed + " = icmp eq ptr " + reg + ", null\n";
                body += "  br i1 " + failed + ", label %Lcall_fail" + id +
                        ", label %Lcall_ok" + id + "\n";
                body += "Lcall_fail" + id + ":\n";
                current_block = "Lcall_fail" + id;
                const std::vector<native_handler_state> saved_handlers =
                    handler_states;
                bool has_handler = false;
                for (const native_handler_state &state : handler_states) {
                    if (state.kind == 0) {
                        has_handler = true;
                        break;
                    }
                }
                if (has_handler) {
                    if (!branch_to_handler_value(0, {err, true}))
                        { fail(error,
                                    "inconsistent state at a handler "
                                    "merge"); return -1; }
                } else {
                    (void)emit_root_push({err});
                    body += "  call void %rethrow_unwind(ptr %frame, ptr " +
                            err + ", i64 0)\n";
                    /* rethrow_unwind tears the frame down and returns; leave
                     * the generated function instead of falling into UB. */
                    for (const std::string &ccr : cached_constant_regs)
                        body += "  call void %release_value(ptr " + ccr + ")\n";
                    body += "  ret ptr null\n";
                }
                handler_states = saved_handlers;
                body += "Lcall_ok" + id + ":\n";
                current_block = "Lcall_ok" + id;
                reachable = true;
                stack.push_back({reg, true});
                if (op == ski::bc::Op::TailCall) {
                    const stack_item top = stack.back();
                    stack.pop_back();
                    body += "  store ptr " + top.reg +
                            ", ptr %ret_slot\n";
                    body += "  br label %cleanup\n";
                        reachable = false;
                }
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_2 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::NewList: {
                const std::size_t count = instruction.b;
                if (stack.size() < count)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                std::vector<stack_item> items(count);
                for (std::size_t i = count; i > 0; --i) {
                    items[i - 1] = stack.back();
                    stack.pop_back();
                }
                std::string array = "null";
                if (count > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%list_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        std::string value = items[i].reg;
                        if (!items[i].owned) {
                            value = "%list_item" + id + "_" +
                                    std::to_string(i);
                            body += "  " + value +
                                    " = call ptr %dup_value(ptr " +
                                    items[i].reg + ")\n";
                        }
                        const std::string slot =
                            "%list_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + value + ", ptr " + slot +
                                "\n";
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %new_list(ptr " + array +
                        ", i64 " + std::to_string(count) + ", i64 " +
                        ((instruction.flags & 1) ? "1" : "0") + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::NewDict: {
                const std::size_t count = instruction.b;
                const std::size_t entry_count = count * 2;
                if (stack.size() < entry_count)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                std::vector<stack_item> items(entry_count);
                for (std::size_t i = entry_count; i > 0; --i) {
                    items[i - 1] = stack.back();
                    stack.pop_back();
                }
                std::string array = "null";
                if (entry_count > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%dict_items" + id;
                    hoisted_alloc(array, "ptr", entry_count);
                    for (std::size_t i = 0; i < entry_count; ++i) {
                        std::string value = items[i].reg;
                        if (!items[i].owned) {
                            value = "%dict_item" + id + "_" +
                                    std::to_string(i);
                            body += "  " + value +
                                    " = call ptr %dup_value(ptr " +
                                    items[i].reg + ")\n";
                        }
                        const std::string slot =
                            "%dict_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(entry_count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + value + ", ptr " + slot +
                                "\n";
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %new_dict(ptr " + array +
                        ", i64 " + std::to_string(count) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::LoadName:
            case ski::bc::Op::LoadGlobal: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                const std::string &name = bytecode_ir.consts[instruction.b].name;
                auto fast_site = fast_global_sites.find(
                    fast_global_key((long long)instruction.a, name));
                if (fast_site != fast_global_sites.end()) {
                    const std::string reg =
                        fast_global_load_value(fast_site->second);
                    stack.push_back({reg, true});
                    break;
                }
                const std::string global = intern_string(name);
                emit_lazy_location();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %load_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::StoreName:
            case ski::bc::Op::StoreGlobal: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "store-global on an empty stack"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                auto fast_site = fast_global_sites.find(
                    fast_global_key((long long)instruction.a, name));
                const bool discard = mark_result_discarded(pc);
                std::string reg;
                if (fast_site != fast_global_sites.end()) {
                    reg = fast_global_store_value(
                        fast_site->second, value.reg, discard);
                } else {
                    const std::string global = intern_string(name);
                    emit_lazy_location();
                    const std::string call_reg =
                        "%v" + std::to_string(next++);
                    body += "  " + call_reg +
                            " = call ptr %store_global_named(i64 " +
                            std::to_string(instruction.a) + ", ptr " +
                            global + ", i64 " +
                            std::to_string(name.size()) + ", ptr " +
                            value.reg + ")\n";
                    if (!discard) {
                        reg = call_reg;
                    } else {
                        const std::string ok = "%v" + std::to_string(next++);
                        const std::string lrel = "Lgs_discard" +
                                                std::to_string(next++);
                        const std::string lfail = "Lgs_discard_fail" +
                                                  std::to_string(next++);
                        const std::string ldone = "Lgs_discard_done" +
                                                  std::to_string(next++);
                        body += "  " + ok + " = icmp ne ptr " + call_reg +
                                ", null\n";
                        body += "  br i1 " + ok + ", label %" + lrel +
                                ", label %" + lfail + "\n";
                        body += lrel + ":\n";
                        body += "  call void %release_value(ptr " +
                                call_reg + ")\n";
                        const std::string sentinel =
                            "%v" + std::to_string(next++);
                        body += "  " + sentinel +
                                " = call ptr %null_value()\n";
                        body += "  br label %" + ldone + "\n";
                        body += lfail + ":\n";
                        body += "  br label %" + ldone + "\n";
                        body += ldone + ":\n";
                        reg = "%v" + std::to_string(next++);
                        body += "  " + reg + " = phi ptr [ " + sentinel +
                                ", %" + lrel + " ], [ null, %" + lfail +
                                " ]\n";
                    }
                }
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::CompoundGlobal: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "compound-global on an empty stack"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const int source_op =
                    (int)(instruction.flags &
                          ~ski::bc::kInstrFlagBinaryAssign);
                const bool binary_assign =
                    (instruction.flags &
                     ski::bc::kInstrFlagBinaryAssign) != 0;
                const bool discard = mark_result_discarded(pc);
                auto fast_site = fast_global_sites.find(
                    fast_global_key((long long)instruction.a, name));
                const std::string reg =
                    fast_site != fast_global_sites.end()
                        ? fast_global_compound_value(
                              fast_site->second, value.reg, source_op,
                              binary_assign, discard)
                        : [&]() -> std::string {
                              emit_lazy_location();
                              const std::string global = intern_string(name);
                              const std::string r = "%v" +
                                                    std::to_string(next++);
                              const int full_op =
                                  instruction.flags |
                                  (discard ? 0x100 : 0);
                              body += "  " + r +
                                      " = call ptr %compound_global_named(i64 " +
                                      std::to_string(instruction.a) +
                                      ", ptr " + global + ", i64 " +
                                      std::to_string(name.size()) + ", i64 " +
                                      std::to_string(full_op) + ", ptr " +
                                      value.reg + ")\n";
                              return r;
                          }();
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::IncDecName:
            case ski::bc::Op::IncDecGlobal: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const bool prefix = (instruction.flags & 1) != 0;
                auto fast_site = fast_global_sites.find(
                    fast_global_key((long long)instruction.a, name));
                if (fast_site != fast_global_sites.end()) {
                    const std::string reg = fast_global_incdec_value(
                        fast_site->second, instruction.a ? 1LL : -1LL,
                        prefix);
                    stack.push_back({reg, true});
                    break;
                }
                const std::string global = intern_string(name);
                emit_lazy_location();
                const std::string old = "%v" + std::to_string(next++);
                body += "  " + old + " = call ptr %load_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ")\n";
                const std::string one = "%v" + std::to_string(next++);
                body += "  " + one + " = call ptr %make_int(i64 " +
                        (instruction.a ? "1" : "-1") + ")\n";
                const std::string updated = "%v" + std::to_string(next++);
                body += "  " + updated +
                        " = call ptr %binary_op(i64 43, ptr " + old +
                        ", ptr " + one + ")\n";
                body += "  call void %release_value(ptr " + one + ")\n";
                std::string pushed;
                if (!prefix) {
                    pushed = "%v" + std::to_string(next++);
                    body += "  " + pushed + " = call ptr %dup_value(ptr " +
                            old + ")\n";
                }
                body += "  call void %release_value(ptr " + old + ")\n";
                const std::string stored = "%v" + std::to_string(next++);
                body += "  " + stored + " = call ptr %store_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ", ptr " +
                        updated + ")\n";
                if (prefix) {
                    stack.push_back({stored, true});
                } else {
                    body += "  call void %release_value(ptr " + stored +
                            ")\n";
                    stack.push_back({pushed, true});
                }
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_3 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::DefineName: {
                if (instruction.b >= bytecode_ir.decls.size())
                    { fail(error, "declaration index out of range"); return -1; }
                std::string value = "null";
                bool has_value = false;
                if (instruction.flags & 1) {
                    if (stack.empty())
                        { fail(error, "stack underflow at DEFINE_NAME"); return -1; }
                    stack_item item = stack.back();
                    stack.pop_back();
                    value = item.reg;
                    has_value = true;
                    if (!item.owned) {
                        const std::string copy = "%v" + std::to_string(next++);
                        body += "  " + copy + " = call ptr %dup_value(ptr " +
                                item.reg + ")\n";
                        value = copy;
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %define_decl(i64 " +
                        std::to_string(instruction.b) + ", ptr " + value +
                        ", i64 " + (has_value ? "1" : "0") + ", i64 " +
                        ((instruction.flags & ski::bc::kInstrFlagStoreExact)
                             ? "1"
                             : "0") +
                        ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CheckRedefine: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "redefine name index out of range"); return -1; }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string repeated = "%v" + std::to_string(next++);
                body += "  " + repeated +
                        " = call i64 %check_redefine_named(ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ")\n";
                const std::string id = std::to_string(next++);
                const std::string bad = "%redefine" + id;
                body += "  " + bad + " = icmp ne i64 " + repeated + ", 0\n";
                body += "  br i1 " + bad + ", label %Lredefine_bad" + id +
                        ", label %Lredefine_ok" + id + "\n";
                body += "Lredefine_bad" + id + ":\n  unreachable\n";
                body += "Lredefine_ok" + id + ":\n";
                current_block = "Lredefine_ok" + id;
                break;
            }
            case ski::bc::Op::AssignIndex: {
                if (instruction.b >= bytecode_ir.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    bytecode_ir.index_ops[instruction.b];
                if (desc.const_key == UINT32_MAX ||
                    desc.fields.size() != 1) {
                    const std::size_t count = desc.fields.size();
                    if (count == 0 || stack.size() < count + 1)
                        { fail(error,
                                    "stack underflow at ASSIGN_INDEX"); return -1; }
                    std::vector<stack_item> indices(count);
                    for (std::size_t i = count; i > 0; --i) {
                        indices[i - 1] = stack.back();
                        stack.pop_back();
                    }
                    stack_item value = stack.back();
                    stack.pop_back();
                    if (!value.owned) {
                        const std::string copy =
                            "%v" + std::to_string(next++);
                        body += "  " + copy +
                                " = call ptr %dup_value(ptr " + value.reg +
                                ")\n";
                        value.reg = copy;
                    }
                    std::string address;
                    if (!index_base_address(desc, address))
                        return false;
                    const std::string id = std::to_string(next++);
                    const std::string array = "%index_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        const std::string slot =
                            "%index_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + indices[i].reg +
                                ", ptr " + slot + "\n";
                    }
                    const std::string reg = "%v" + std::to_string(next++);
                    body += "  " + reg +
                            " = call ptr %index_write(i64 0, i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            address + ", ptr " + array + ", i64 " +
                            std::to_string(count) + ", i64 0, i64 0, i64 0, "
                            "ptr " + value.reg + ")\n";
                    for (const stack_item &item : indices) {
                        if (item.owned)
                            body += "  call void %release_value(ptr " +
                                    item.reg + ")\n";
                    }
                    if (!emit_value_failure_check(reg))
                        { fail(error,
                                    "inconsistent state at a handler "
                                    "merge"); return -1; }
                    stack.push_back({reg, true});
                    break;
                }
                if (stack.empty())
                    { fail(error, "stack underflow at ASSIGN_INDEX"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                std::string address;
                if (!index_base_address(desc, address))
                    return false;
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg +
                        " = call ptr %assign_index_const(i64 " +
                        std::to_string(instruction.b) + ", ptr " + address +
                        ", ptr " + value.reg + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CompoundIndex:
            case ski::bc::Op::IncDecIndex: {
                if (instruction.b >= bytecode_ir.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    bytecode_ir.index_ops[instruction.b];
                if (desc.const_key == UINT32_MAX ||
                    desc.fields.size() != 1) {
                    const std::size_t count = desc.fields.size();
                    if (count == 0 || stack.size() < count)
                        { fail(error,
                                    "stack underflow at an index update"); return -1; }
                    std::vector<stack_item> indices(count);
                    for (std::size_t i = count; i > 0; --i) {
                        indices[i - 1] = stack.back();
                        stack.pop_back();
                    }
                    std::string value_reg = "null";
                    if (op == ski::bc::Op::CompoundIndex) {
                        if (stack.empty())
                            { fail(error,
                                        "stack underflow at COMPOUND_INDEX"); return -1; }
                        stack_item value = stack.back();
                        stack.pop_back();
                        if (!value.owned) {
                            const std::string copy =
                                "%v" + std::to_string(next++);
                            body += "  " + copy +
                                    " = call ptr %dup_value(ptr " +
                                    value.reg + ")\n";
                            value.reg = copy;
                        }
                        value_reg = value.reg;
                    }
                    std::string address;
                    if (!index_base_address(desc, address))
                        return false;
                    const std::string id = std::to_string(next++);
                    const std::string array = "%update_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        const std::string slot =
                            "%update_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + indices[i].reg +
                                ", ptr " + slot + "\n";
                    }
                    const std::string reg = "%v" + std::to_string(next++);
                    const long long mode =
                        op == ski::bc::Op::CompoundIndex ? 1 : 2;
                    const long long source_op =
                        (long long)(instruction.flags &
                                    ~ski::bc::kInstrFlagBinaryAssign);
                    body += "  " + reg +
                            " = call ptr %index_write(i64 " +
                            std::to_string(mode) + ", i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            address + ", ptr " + array + ", i64 " +
                            std::to_string(count) + ", i64 " +
                            std::to_string(source_op) + ", i64 " +
                            (instruction.a ? "1" : "-1") + ", i64 " +
                            ((instruction.flags & 1) ? "1" : "0") +
                            ", ptr " + value_reg + ")\n";
                    for (const stack_item &item : indices) {
                        if (item.owned)
                            body += "  call void %release_value(ptr " +
                                    item.reg + ")\n";
                    }
                    if (!emit_value_failure_check(reg))
                        { fail(error,
                                    "inconsistent state at a handler "
                                    "merge"); return -1; }
                    stack.push_back({reg, true});
                    break;
                }
                std::string address;
                if (!index_base_address(desc, address))
                    return false;
                const std::string reg = "%v" + std::to_string(next++);
                if (op == ski::bc::Op::CompoundIndex) {
                    if (stack.empty())
                        { fail(error, "stack underflow at COMPOUND_INDEX"); return -1; }
                    stack_item value = stack.back();
                    stack.pop_back();
                    if (!value.owned) {
                        const std::string copy = "%v" + std::to_string(next++);
                        body += "  " + copy +
                                " = call ptr %dup_value(ptr " + value.reg +
                                ")\n";
                        value.reg = copy;
                    }
                    const int source_op =
                        (int)(instruction.flags &
                              ~ski::bc::kInstrFlagBinaryAssign);
                    body += "  " + reg +
                            " = call ptr %compound_index_const(i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            address + ", i64 " + std::to_string(source_op) +
                            ", ptr " + value.reg + ")\n";
                } else {
                    body += "  " + reg +
                            " = call ptr %incdec_index_const(i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            address + ", i64 " +
                            (instruction.a ? "1" : "-1") + ", i64 " +
                            ((instruction.flags & 1) ? "1" : "0") + ")\n";
                }
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_4 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::StoreBack:
            case ski::bc::Op::StoreResultBack: {
                if (op == ski::bc::Op::StoreBack) {
                    body += "  call void %store_back_checked(ptr %frame, i64 " +
                            std::to_string(instruction.flags) + ", i64 " +
                            std::to_string(instruction.a) + ", i64 " +
                            std::to_string(instruction.b) + ", i64 " +
                            std::to_string(loc.line) + ", i64 " +
                            std::to_string(loc.column) + ")\n";
                    break;
                }
                if (stack.empty())
                    { fail(error, "stack underflow at STORE_RESULT_BACK"); return -1; }
                std::string self_reg = "%v" + std::to_string(next++);
                body += self_reg + " = call ptr %dup_value(ptr " +
                        stack.back().reg + ")\n";
                body += "  call void %inout_store(ptr %frame, i64 " +
                        std::to_string(instruction.flags) + ", i64 " +
                        std::to_string(instruction.a) + ", i64 " +
                        std::to_string(instruction.b) + ", ptr " + self_reg +
                        ")\n";
                break;
            }
            case ski::bc::Op::Import: {
                const std::string reg = "%v" + std::to_string(next++);
                const bool rooted = emit_root_push({});
                body += "  " + reg + " = call ptr %import_module(i64 " +
                        std::to_string(instruction.a) + ", i64 " +
                        std::to_string(instruction.b) + ")\n";
                emit_root_pop(rooted);
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::DeclarePackage: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg +
                        " = call ptr %declare_package(i64 " +
                        std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::DeclareEnum:
            case ski::bc::Op::DeclareProtocol:
            case ski::bc::Op::DeclareImpl: {
                const char *helper =
                    op == ski::bc::Op::DeclareEnum
                        ? "declare_enum"
                        : (op == ski::bc::Op::DeclareProtocol
                               ? "declare_protocol"
                               : "declare_impl");
                const std::string reg = "%v" + std::to_string(next++);
                body += std::string("  ") + reg + " = call ptr %" + helper +
                        "(i64 " + std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::DeclareStruct: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg +
                        " = call ptr %declare_struct(i64 " +
                        std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum: {
                if (instruction.b >= bytecode_ir.constructs.size())
                    { fail(error, "constructor descriptor out of range"); return -1; }
                const ski::bc::ConstructDesc &desc =
                    bytecode_ir.constructs[instruction.b];
                const std::size_t count = desc.fields.size();
                if (stack.size() < count)
                    { fail(error, "stack underflow at a constructor"); return -1; }
                std::vector<stack_item> items(count);
                for (std::size_t i = count; i > 0; --i) {
                    items[i - 1] = stack.back();
                    stack.pop_back();
                }
                std::string array = "null";
                std::vector<std::string> roots;
                if (count > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%construct_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        std::string value = items[i].reg;
                        if (!items[i].owned) {
                            value = "%construct_item" + id + "_" +
                                    std::to_string(i);
                            body += "  " + value +
                                    " = call ptr %dup_value(ptr " +
                                    items[i].reg + ")\n";
                        }
                        if (!items[i].gc_safe)
                            roots.push_back(value);
                        const std::string slot =
                            "%construct_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + value + ", ptr " + slot +
                                "\n";
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                const bool rooted = emit_root_push_filtered({}, roots);
                body += "  " + reg +
                        " = call ptr %new_construct_checked(i64 " +
                        std::to_string(instruction.b) + ", ptr " + array +
                        ", i64 " + std::to_string(count) + ", i64 " +
                        (op == ski::bc::Op::NewEnum ? "1" : "0") +
                        ", i64 " + std::to_string(loc.line) + ", i64 " +
                        std::to_string(loc.column) + ")\n";
                emit_root_pop(rooted);
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CallMethod: {
                const std::size_t argc = instruction.a;
                if (stack.size() < argc + 1)
                    { fail(error, "stack underflow at CALL_METHOD"); return -1; }
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "method name index out of range"); return -1; }
                std::vector<stack_item> call_args(argc);
                for (std::size_t i = argc; i > 0; --i) {
                    call_args[i - 1] = stack.back();
                    stack.pop_back();
                }
                const stack_item receiver = stack.back();
                stack.pop_back();
                std::string array = "null";
                if (argc > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%method_args" + id;
                    hoisted_alloc(array, "ptr", argc);
                    for (std::size_t i = 0; i < argc; ++i) {
                        const std::string slot =
                            "%method_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(argc) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + call_args[i].reg +
                                ", ptr " + slot + "\n";
                    }
                }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const bool write_back =
                    pc + 1 < bytecode_ir.code.size() &&
                    ((ski::bc::Op)bytecode_ir.code[pc + 1].op ==
                         ski::bc::Op::StoreBack ||
                     (ski::bc::Op)bytecode_ir.code[pc + 1].op ==
                         ski::bc::Op::StoreBackPlace);
                const auto fused_call_it =
                    fused_method_by_call.find((std::uint32_t)pc);
                bool fused_borrowed_receiver = false;
                if (fused_call_it != fused_method_by_call.end()) {
                    const fused_method_site &site =
                        fused_method_sites[fused_call_it->second];
                    fused_borrowed_receiver =
                        receiver.fused_method_site ==
                            (int)fused_call_it->second &&
                        site.argc == argc;
                }
                const std::string reg = "%v" + std::to_string(next++);
                std::vector<const stack_item *> method_root_items;
                method_root_items.reserve(argc + 1);
                if (!fused_borrowed_receiver)
                    method_root_items.push_back(&receiver);
                for (const stack_item &item : call_args)
                    method_root_items.push_back(&item);
                const bool rooted =
                    emit_root_push_filtered(method_root_items);
                body += "  " + reg +
                        " = call ptr %call_method_value_checked_named(ptr " +
                        receiver.reg + ", ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ", ptr " + array +
                        ", i64 " + std::to_string(argc) + ", i64 " +
                        (write_back ? "1" : "0") + ", ptr %error_slot, i64 " +
                        std::to_string(loc.line) + ", i64 " +
                        std::to_string(loc.column) + ")\n";
                emit_root_pop(rooted);
                if (receiver.owned)
                    body += "  call void %release_value(ptr " +
                            receiver.reg + ")\n";
                for (const stack_item &item : call_args) {
                    if (item.owned)
                        body += "  call void %release_value(ptr " +
                                item.reg + ")\n";
                }
                const std::string id = std::to_string(next++);
                const std::string err = "%v" + std::to_string(next++);
                body += "  " + err + " = load ptr, ptr %error_slot\n";
                const std::string failed = "%v" + std::to_string(next++);
                body += "  " + failed + " = icmp eq ptr " + reg + ", null\n";
                body += "  br i1 " + failed + ", label %Lmethod_fail" + id +
                        ", label %Lmethod_ok" + id + "\n";
                body += "Lmethod_fail" + id + ":\n";
                current_block = "Lmethod_fail" + id;
                const std::vector<native_handler_state> saved_handlers =
                    handler_states;
                bool has_handler = false;
                for (const native_handler_state &state : handler_states) {
                    if (state.kind == 0) {
                        has_handler = true;
                        break;
                    }
                }
                if (has_handler) {
                    if (!branch_to_handler_value(0, {err, true}))
                        { fail(error,
                                    "inconsistent state at a handler "
                                    "merge"); return -1; }
                } else {
                    (void)emit_root_push({err});
                    body += "  call void %rethrow_unwind(ptr %frame, ptr " +
                            err + ", i64 0)\n";
                    for (const std::string &ccr : cached_constant_regs)
                        body += "  call void %release_value(ptr " + ccr + ")\n";
                    body += "  ret ptr null\n";
                }
                handler_states = saved_handlers;
                body += "Lmethod_ok" + id + ":\n";
                current_block = "Lmethod_ok" + id;
                reachable = true;
                stack.push_back({reg, true});
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_5 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::GetFieldOrEnum: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg +
                        " = call ptr %get_field_or_enum(i64 " +
                        std::to_string(instruction.b) + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::StoreBackPlace:
            case ski::bc::Op::StoreResultBackPlace: {
                if (instruction.b >= bytecode_ir.store_back_descs.size())
                    { fail(error, "store-back descriptor out of range"); return -1; }
                const ski::bc::StoreBackDesc &store =
                    bytecode_ir.store_back_descs[instruction.b];
                if (store.index_desc >= bytecode_ir.index_ops.size())
                    { fail(error, "store-back index out of range"); return -1; }
                const ski::bc::IndexDesc &index =
                    bytecode_ir.index_ops[store.index_desc];
                std::string self_reg;
                if (op == ski::bc::Op::StoreResultBackPlace) {
                    if (stack.empty())
                        { fail(error, "stack underflow at "
                                           "STORE_RESULT_BACK_PLACE"); return -1; }
                    self_reg = "%v" + std::to_string(next++);
                    body += self_reg + " = call ptr %dup_value(ptr " +
                            stack.back().reg + ")\n";
                } else {
                    self_reg = "%v" + std::to_string(next++);
                    body += self_reg + " = call ptr %inout_take()\n";
                }
                std::string address;
                if (!index_base_address(index, address))
                    return false;
                const bool const_single =
                    store.index_slots.empty() &&
                    index.const_key != UINT32_MAX &&
                    index.fields.size() == 1;
                if (const_single) {
                    const std::string stored = "%v" + std::to_string(next++);
                    body += "  " + stored +
                            " = call ptr %store_back_place(i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            address + ", ptr " + self_reg + ")\n";
                    body += "  call void %release_value(ptr " + stored +
                            ")\n";
                } else {
                    const std::size_t count = store.index_slots.size();
                    if (count == 0)
                        { fail(error,
                                    "store-back-place missing index values"); return -1; }
                    const std::string id = std::to_string(next++);
                    const std::string have = "%store_have" + id;
                    const std::string skip = "Lstore_skip" + id;
                    const std::string do_store = "Lstore_do" + id;
                    body += "  " + have + " = icmp ne ptr " + self_reg +
                            ", null\n";
                    body += "  br i1 " + have + ", label %" + do_store +
                            ", label %" + skip + "\n";
                    body += do_store + ":\n";
                    current_block = do_store;
                    const std::string array = "%store_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        const std::string item =
                            "%store_item" + id + "_" + std::to_string(i);
                        body += "  " + item +
                                " = call ptr %frame_slot(ptr %frame, i64 " +
                                std::to_string(store.index_slots[i]) + ")\n";
                        const std::string slot =
                            "%store_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + item + ", ptr " + slot +
                                "\n";
                    }
                    const std::string stored = "%v" + std::to_string(next++);
                    body += "  " + stored + " = call ptr %index_write(i64 0, "
                            "i64 " + std::to_string(store.index_desc) +
                            ", ptr " + address + ", ptr " + array + ", i64 " +
                            std::to_string(count) + ", i64 0, i64 0, i64 0, "
                            "ptr " + self_reg + ")\n";
                    body += "  call void %release_value(ptr " + stored +
                            ")\n";
                    body += "  br label %" + skip + "\n";
                    body += skip + ":\n";
                    current_block = skip;
                    reachable = true;
                }
                break;
            }
            case ski::bc::Op::IterNew: {
                const std::uint32_t desc_index = instruction.a;
                if (desc_index >= iter_count)
                    { fail(error, "iterator descriptor out of range"); return -1; }
                const ski::bc::IterDesc &desc = bytecode_ir.iters[desc_index];
                if (desc.two_vars && desc.key_name == desc.value_name) {
                    const std::string message =
                        "loop variable repeated: " + desc.key_name;
                    const std::string global = intern_string(message);
                    const std::string reg = "%v" + std::to_string(next++);
                    body += "  " + reg +
                            " = call ptr %make_string(ptr " + global +
                            ", i64 " + std::to_string(message.size()) +
                            ")\n";
                    body += "  call void %runtime_fail(ptr " + reg + ")\n";
                    body += "  unreachable\n";
                    reachable = false;
                    break;
                }
                if (stack.empty())
                    { fail(error, "stack underflow at ITER_NEW"); return -1; }
                stack_item iterable = stack.back();
                stack.pop_back();
                if (!iterable.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            iterable.reg + ")\n";
                    iterable.reg = copy;
                }
                const std::string index = std::to_string(desc_index);
                body += "  store ptr " + iterable.reg +
                        ", ptr %iter_value_slot" + index + "\n";
                const std::string handle = "%v" + std::to_string(next++);
                const bool rooted = emit_root_push({iterable.reg});
                body += "  " + handle + " = call ptr %iter_begin(ptr " +
                        iterable.reg + ", i64 " +
                        (desc.two_vars ? "1" : "0") + ")\n";
                emit_root_pop(rooted);
                body += "  store ptr " + handle + ", ptr %iter_handle_slot" +
                        index + "\n";
                const std::string id = std::to_string(next++);
                const std::string bad = "%iter_bad" + id;
                body += "  " + bad + " = icmp eq ptr " + handle + ", null\n";
                body += "  br i1 " + bad + ", label %Liter_bad" + id +
                        ", label %Liter_ok" + id + "\n";
                body += "Liter_bad" + id +
                        ":\n  call void %iter_fail()\n  unreachable\n";
                current_block = "Liter_bad" + id;
                body += "Liter_ok" + id + ":\n";
                current_block = "Liter_ok" + id;
                reachable = true;
                break;
            }
            case ski::bc::Op::IterNext: {
                const std::uint32_t desc_index = instruction.a;
                if (desc_index >= iter_count)
                    { fail(error, "iterator descriptor out of range"); return -1; }
                const ski::bc::IterDesc &desc = bytecode_ir.iters[desc_index];
                const std::string index = std::to_string(desc_index);
                const std::string handle = "%v" + std::to_string(next++);
                body += "  " + handle + " = load ptr, ptr %iter_handle_slot" +
                        index + "\n";
                if (stack.empty() && handler_states.empty()) {
                    if (!emit_safepoint())
                        return -1;
                }
                const std::string id = std::to_string(next++);
                const std::string status = "%iter_status" + id;
                const bool rooted = emit_root_push({});
                body += "  " + status + " = call i64 %iter_next(ptr " +
                        handle + ", ptr %iter_key_slot" + index +
                        ", ptr %iter_item_slot" + index + ")\n";
                emit_root_pop(rooted);
                const std::string more = "%v" + std::to_string(next++);
                body += "  " + more + " = icmp eq i64 " + status + ", 0\n";
                body += "  br i1 " + more + ", label %L" +
                        std::to_string(instruction.b) +
                        ", label %Liter_body" + id + "\n";
                body += "Liter_body" + id + ":\n";
                current_block = "Liter_body" + id;
                const std::string key = "%v" + std::to_string(next++);
                body += "  " + key + " = load ptr, ptr %iter_key_slot" +
                        index + "\n";
                auto bind = [&](std::uint32_t slot,
                                const std::string &value) {
                    if (slot < slot_count) {
                        body += "  call void %frame_set_slot(ptr %frame, "
                                "i64 " + std::to_string(slot) + ", ptr " +
                                value + ")\n";
                    } else {
                        body += "  call void %release_value(ptr " + value +
                                ")\n";
                    }
                };
                bind(desc.key_slot, key);
                if (desc.two_vars) {
                    const std::string second = "%v" + std::to_string(next++);
                    body += "  " + second +
                            " = load ptr, ptr %iter_item_slot" + index +
                            "\n";
                    /* A missing value slot (such as the repeated-name
                     * loop rejected in IterNew) drops the value like the VM. */
                    bind(desc.value_slot, second);
                }
                body += "  br label %L" + std::to_string(pc + 1) + "\n";
                if (!record_state((std::uint32_t)pc + 1, stack))
                    { fail(error,
                                "inconsistent stack at an iterator merge"); return -1; }
                reachable = false;
                break;
            }
            case ski::bc::Op::IterEnd: {
                const std::uint32_t desc_index = instruction.a;
                if (desc_index >= iter_count)
                    { fail(error, "iterator descriptor out of range"); return -1; }
                const std::string index = std::to_string(desc_index);
                const std::string handle = "%v" + std::to_string(next++);
                body += "  " + handle + " = load ptr, ptr %iter_handle_slot" +
                        index + "\n";
                const bool rooted = emit_root_push({});
                body += "  call void %iter_end(ptr " + handle + ")\n";
                emit_root_pop(rooted);
                body += "  store ptr null, ptr %iter_handle_slot" + index +
                        "\n";
                const std::string iterable = "%v" + std::to_string(next++);
                body += "  " + iterable + " = load ptr, ptr %iter_value_slot" +
                        index + "\n";
                body += "  call void %release_value(ptr " + iterable + ")\n";
                body += "  store ptr null, ptr %iter_value_slot" + index +
                        "\n";
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_6 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::CallSpread: {
                if (instruction.b >= bytecode_ir.call_descs.size())
                    { fail(error, "call descriptor out of range"); return -1; }
                const ski::bc::CallDesc &desc =
                    bytecode_ir.call_descs[instruction.b];
                const std::size_t count = desc.spread.size();
                if (stack.size() < count + 1)
                    { fail(error, "stack underflow at CALL_SPREAD"); return -1; }
                std::vector<stack_item> items(count);
                for (std::size_t i = count; i > 0; --i) {
                    items[i - 1] = stack.back();
                    stack.pop_back();
                }
                const stack_item callee = stack.back();
                stack.pop_back();
                std::string array = "null";
                std::string spread_flags = "null";
                if (count > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%spread_items" + id;
                    hoisted_alloc(array, "ptr", count);
                    spread_flags = "%spread_flags" + id;
                    hoisted_alloc(spread_flags, "i8", count);
                    for (std::size_t i = 0; i < count; ++i) {
                        const std::string slot =
                            "%spread_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(count) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + items[i].reg + ", ptr " +
                                slot + "\n";
                        const std::string flag =
                            "%spread_flag" + id + "_" + std::to_string(i);
                        body += "  " + flag + " = getelementptr [" +
                                std::to_string(count) + " x i8], ptr " +
                                spread_flags + ", i64 0, i64 " +
                                std::to_string(i) + "\n";
                        body += "  store i8 " +
                                std::string(desc.spread[i] ? "1" : "0") +
                                ", ptr " + flag + "\n";
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                if (!desc.method_name.empty()) {
                    const std::string &method = desc.method_name;
                    const std::string global = intern_string(method);
                    const std::string name_reg = "%v" + std::to_string(next++);
                    body += "  " + name_reg +
                            " = call ptr %make_string(ptr " + global +
                            ", i64 " + std::to_string(method.size()) + ")\n";
                    std::vector<std::string> spread_roots{callee.reg,
                                                          name_reg};
                    for (const stack_item &item : items)
                        spread_roots.push_back(item.reg);
                    const bool rooted = emit_root_push(spread_roots);
                    body += "  " + reg +
                            " = call ptr %call_spread_method(ptr " +
                            callee.reg + ", ptr " + name_reg + ", ptr " +
                            array + ", i64 " + std::to_string(count) +
                            ", ptr " + spread_flags + ", i64 " +
                            (desc.method_write_back ? "1" : "0") +
                            ", ptr %error_slot)\n";
                    emit_root_pop(rooted);
                    body += "  call void %release_value(ptr " + name_reg +
                            ")\n";
                } else {
                    std::vector<std::string> spread_roots{callee.reg};
                    for (const stack_item &item : items)
                        spread_roots.push_back(item.reg);
                    const bool rooted = emit_root_push(spread_roots);
                    body += "  " + reg +
                            " = call ptr %call_spread_ex(ptr " +
                            callee.reg + ", ptr " + array + ", i64 " +
                            std::to_string(count) + ", ptr " +
                            spread_flags + ", i64 " +
                            std::to_string(instruction.flags) + ", i64 " +
                            std::to_string(instruction.b) +
                            ", ptr %error_slot)\n";
                    emit_root_pop(rooted);
                }
                if (callee.owned)
                    body += "  call void %release_value(ptr " + callee.reg +
                            ")\n";
                for (const stack_item &item : items) {
                    if (item.owned)
                        body += "  call void %release_value(ptr " +
                                item.reg + ")\n";
                }
                const std::string id = std::to_string(next++);
                const std::string err = "%v" + std::to_string(next++);
                body += "  " + err + " = load ptr, ptr %error_slot\n";
                const std::string failed =
                    "%v" + std::to_string(next++);
                body += "  " + failed + " = icmp eq ptr " + reg +
                        ", null\n";
                body += "  br i1 " + failed + ", label %Lspread_fail" +
                        id + ", label %Lspread_ok" + id + "\n";
                body += "Lspread_fail" + id + ":\n";
                current_block = "Lspread_fail" + id;
                const std::vector<native_handler_state> saved_handlers =
                    handler_states;
                bool has_handler = false;
                for (const native_handler_state &state : handler_states) {
                    if (state.kind == 0) {
                        has_handler = true;
                        break;
                    }
                }
                if (has_handler) {
                    if (!branch_to_handler_value(0, {err, true}))
                        { fail(error,
                                    "inconsistent state at a handler "
                                    "merge"); return -1; }
                } else {
                    (void)emit_root_push({err});
                    body += "  call void %rethrow_unwind(ptr %frame, "
                            "ptr " + err + ", i64 0)\n";
                    for (const std::string &ccr : cached_constant_regs)
                        body += "  call void %release_value(ptr " + ccr + ")\n";
                    body += "  ret ptr null\n";
                }
                handler_states = saved_handlers;
                body += "Lspread_ok" + id + ":\n";
                current_block = "Lspread_ok" + id;
                reachable = true;
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::MatchBegin:
                /* The subject stays on the stack for the test opcodes. */
                break;
            case ski::bc::Op::MatchTest: {
                if (stack.empty())
                    { fail(error, "stack underflow at MATCH_TEST"); return -1; }
                const stack_item subject = stack.back();
                stack.pop_back();
                const std::string matched = "%v" + std::to_string(next++);
                body += "  " + matched +
                        " = call i64 %match_pattern(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ", ptr " +
                        subject.reg + ", i64 0, i64 0)\n";
                if (subject.owned)
                    body += "  call void %release_value(ptr " +
                            subject.reg + ")\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " +
                        matched + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::MatchBind: {
                if (stack.empty())
                    { fail(error, "stack underflow at MATCH_BIND"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                const std::string matched = "%v" + std::to_string(next++);
                body += "  " + matched +
                        " = call i64 %match_pattern(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ", ptr " +
                        value.reg + ", i64 1, i64 " +
                        ((instruction.flags & 1) ? "1" : "0") + ")\n";
                if (value.owned)
                    body += "  call void %release_value(ptr " + value.reg +
                            ")\n";
                const std::string id = std::to_string(next++);
                const std::string ok = "%match_ok" + id;
                body += "  " + ok + " = icmp ne i64 " + matched + ", 0\n";
                body += "  br i1 " + ok + ", label %Lmatch_ok" + id +
                        ", label %Lmatch_bad" + id + "\n";
                body += "Lmatch_bad" + id + ":\n";
                for (const std::string &ccr : cached_constant_regs)
                    body += "  call void %release_value(ptr " + ccr + ")\n";
                body += "  ret ptr null\n";
                body += "Lmatch_ok" + id + ":\n";
                current_block = "Lmatch_ok" + id;
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %null_value()\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::SwitchCheck:
                /* The subject is validated by CaseMatch. */
                break;
            case ski::bc::Op::CaseMatch: {
                if (stack.empty())
                    { fail(error, "stack underflow"); return -1; }
                stack_item values = stack.back();
                stack.pop_back();
                if (stack.empty())
                    { fail(error, "stack underflow"); return -1; }
                const std::string subject = stack.back().reg;
                const std::string matched = "%v" + std::to_string(next++);
                body += "  " + matched +
                        " = call i64 %case_match(ptr " + subject + ", ptr " +
                        values.reg + ")\n";
                if (values.owned)
                    body += "  call void %release_value(ptr " + values.reg +
                            ")\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " + matched +
                        ")\n";
                stack.push_back({reg, true});
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_7 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::IsType:
            case ski::bc::Op::CheckType: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "type constant index out of range"); return -1; }
                const ski::bc::Constant &constant =
                    bytecode_ir.consts[instruction.b];
                if (constant.kind != ski::bc::ConstantKind::Type ||
                    !constant.type)
                    { fail(error, "invalid bytecode type constant"); return -1; }
                std::string value;
                bool value_owned = false;
                if (op == ski::bc::Op::IsType) {
                    if (stack.empty())
                        { fail(error, "stack underflow"); return -1; }
                    value = stack.back().reg;
                    value_owned = stack.back().owned;
                    stack.pop_back();
                } else {
                    if (stack.empty())
                        { fail(error, "stack underflow"); return -1; }
                    value = stack.back().reg;
                }
                const std::string matched = "%v" + std::to_string(next++);
                body += "  " + matched + " = call i64 %is_type(i64 " +
                        std::to_string(instruction.b) + ", ptr " + value +
                        ")\n";
                if (op == ski::bc::Op::IsType) {
                    if (value_owned)
                        body += "  call void %release_value(ptr " + value +
                                ")\n";
                    const std::string reg = "%v" + std::to_string(next++);
                    body += "  " + reg +
                            " = call ptr %make_bool(i64 " + matched + ")\n";
                    stack.push_back({reg, true});
                } else {
                    const std::string id = std::to_string(next++);
                    const std::string ok = "%type_ok" + id;
                    body += "  " + ok + " = icmp ne i64 " + matched +
                            ", 0\n";
                    body += "  br i1 " + ok + ", label %Ltype_ok" + id +
                            ", label %Ltype_bad" + id + "\n";
                    body += "Ltype_bad" + id + ":\n  unreachable\n";
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    current_block = "Ltype_bad" + id;
                    body += "Ltype_ok" + id + ":\n";
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                    current_block = "Ltype_ok" + id;
                }
                break;
            }
            case ski::bc::Op::GetIndexBaseCached: {
                if (instruction.b >= bytecode_ir.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    bytecode_ir.index_ops[instruction.b];
                if (desc.fields.size() != 1)
                    { fail(error, "index descriptor shape"); return -1; }
                if (desc.fields[0] &&
                    (desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                     desc.base_kind == ski::bc::IndexBaseKind::Param) &&
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < bytecode_ir.consts.size() &&
                    bytecode_ir.consts[desc.const_key].kind ==
                        ski::bc::ConstantKind::Value &&
                    bytecode_ir.consts[desc.const_key].value &&
                    bytecode_ir.consts[desc.const_key].value->type == T_string) {
                    if (desc.base_kind == ski::bc::IndexBaseKind::Param) {
                        if (desc.base_index >= nparams)
                            { fail(error, "index base out of range"); return -1; }
                    } else if (slot_count == 0 ||
                               desc.base_index >= slot_count) {
                        fail(error, "index base out of range");
                        return -1;
                    }
                    const char *text =
                        ((const struct string_value_t *)
                             bytecode_ir.consts[desc.const_key].value.get())
                            ->value;
                    const std::string data = text ? text : "";
                    const std::string global = intern_string(data);
                    fused_operand_desc base_operand;
                    base_operand.kind =
                        desc.base_kind == ski::bc::IndexBaseKind::Slot ? 0
                                                                        : 1;
                    base_operand.index = desc.base_index;
                    const std::string reg = emit_cached_field_read(
                        base_operand, "null", desc.field_hint, global,
                        (long long)data.size(), loc.line, loc.column);
                    emit_lazy_location();
                    if (!emit_value_failure_check(reg))
                        { fail(error,
                                    "inconsistent state at a handler merge"); return -1; }
                    stack.push_back({reg, true});
                    break;
                }
                std::string base;
                bool base_owned = false;
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Param:
                        if (desc.base_index >= nparams)
                            { fail(error, "index base out of range"); return -1; }
                        base = "%v" + std::to_string(next++);
                        body += "  " + base +
                                " = call ptr %frame_param(ptr %frame, i64 " +
                                std::to_string(desc.base_index) + ")\n";
                        break;
                    case ski::bc::IndexBaseKind::Slot:
                        if (slot_count == 0 || desc.base_index >= slot_count)
                            { fail(error, "index base out of range"); return -1; }
                        base = "%v" + std::to_string(next++);
                        body += "  " + base +
                                " = call ptr %frame_slot(ptr %frame, i64 " +
                                std::to_string(desc.base_index) + ")\n";
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        base = "%v" + std::to_string(next++);
                        body += "  " + base +
                                " = call ptr %load_upvalue(i64 " +
                                std::to_string(desc.base_index) + ")\n";
                        base_owned = true;
                        break;
                    case ski::bc::IndexBaseKind::Global:
                    case ski::bc::IndexBaseKind::Name: {
                        const std::string &name = desc.base_name;
                        const std::string global = intern_string(name);
                        base = "%v" + std::to_string(next++);
                        body += base +
                                " = call ptr %load_global_named(i64 " +
                                (desc.base_kind ==
                                         ski::bc::IndexBaseKind::Global
                                     ? std::to_string(desc.base_index)
                                     : std::string("-1")) +
                                ", ptr " + global + ", i64 " +
                                std::to_string(name.size()) + ")\n";
                        base_owned = true;
                        break;
                    }
                    default:
                        { fail(error, "invalid index base"); return -1; }
                }
                if (desc.const_key != UINT32_MAX && desc.fields[0] &&
                    desc.const_key < bytecode_ir.consts.size() &&
                    bytecode_ir.consts[desc.const_key].kind ==
                        ski::bc::ConstantKind::Value &&
                    bytecode_ir.consts[desc.const_key].value &&
                    bytecode_ir.consts[desc.const_key].value->type == T_string) {
                    const char *text =
                        ((const struct string_value_t *)
                             bytecode_ir.consts[desc.const_key].value.get())
                            ->value;
                    const std::string data = text ? text : "";
                    const std::string global = intern_string(data);
                    const std::string reg = "%v" + std::to_string(next++);
                    const bool frame_base =
                        desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                        desc.base_kind == ski::bc::IndexBaseKind::Param;
                    if (frame_base) {
                        body += "  " + reg +
                                " = call ptr %get_field_frame_hint(ptr %frame, i64 " +
                                (desc.base_kind ==
                                         ski::bc::IndexBaseKind::Slot
                                     ? "0"
                                     : "1") +
                                ", i64 " +
                                std::to_string(desc.base_index) +
                                ", ptr null, i64 " +
                                std::to_string(
                                    (long long)desc.field_hint) +
                                ", ptr " + global + ", i64 " +
                                std::to_string(data.size()) + ")\n";
                    } else if (desc.field_hint > 0) {
                        body += "  " + reg +
                                " = call ptr %get_field_hint(ptr " + base +
                                ", i64 " +
                                std::to_string(
                                    (long long)desc.field_hint) +
                                ", ptr " + global + ", i64 " +
                                std::to_string(data.size()) + ")\n";
                    } else {
                        body += "  " + reg +
                                " = call ptr %get_field_named(ptr " + base +
                                ", ptr " + global + ", i64 " +
                                std::to_string(data.size()) + ")\n";
                    }
                    if (base_owned)
                        body += "  call void %release_value(ptr " + base +
                                ")\n";
                    if (!emit_value_failure_check(reg))
                        { fail(error,
                                    "inconsistent state at a handler merge"); return -1; }
                    stack.push_back({reg, true});
                    break;
                }
                std::string key;
                bool key_owned = false;
                if (desc.const_key != UINT32_MAX) {
                    auto cached = cached_constants.find(desc.const_key);
                    if (cached != cached_constants.end()) {
                        key = cached->second;
                    } else {
                        if (!materialize_constant(desc.const_key, key))
                            { fail(error, "invalid bytecode constant"); return -1; }
                        key_owned = true;
                    }
                } else {
                    if (stack.empty())
                        { fail(error, "stack underflow at "
                                           "GET_INDEX_BASE_CACHED"); return -1; }
                    key = stack.back().reg;
                    key_owned = stack.back().owned;
                    stack.pop_back();
                }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %get_index(ptr " + base +
                        ", ptr " + key + ", i64 " +
                        (desc.fields[0] ? "1" : "0") + ", i64 " +
                        std::to_string(loc.line) + ", i64 " +
                        std::to_string(loc.column) + ")\n";
                if (key_owned)
                    body += "  call void %release_value(ptr " + key + ")\n";
                if (base_owned)
                    body += "  call void %release_value(ptr " + base +
                            ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CompoundParam: {
                if (instruction.b >= nparams)
                    { fail(error, "parameter index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "compound-param on an empty stack"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                const std::string index = std::to_string(instruction.b);
                const std::string old = "%v" + std::to_string(next++);
                body += "  " + old +
                        " = call ptr %frame_param(ptr %frame, i64 " + index +
                        ")\n";
                const int source_op =
                    (int)(instruction.flags &
                          ~ski::bc::kInstrFlagBinaryAssign);
                const std::string computed = "%v" + std::to_string(next++);
                body += "  " + computed + " = call ptr %compound_op(i64 " +
                        std::to_string(source_op) + ", ptr " + old + ", ptr " +
                        value.reg + ", i64 " +
                        ((instruction.flags &
                          ski::bc::kInstrFlagBinaryAssign)
                             ? "1"
                             : "0") +
                        ")\n";
                if (value.owned)
                    body += "  call void %release_value(ptr " + value.reg +
                            ")\n";
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %param_store(ptr %frame, i64 " + index +
                        ", ptr " + computed + ", i64 0)\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({assigned, true});
                break;
            }
            case ski::bc::Op::IncDecSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                const bool prefix = (instruction.flags & 1) != 0;
                const bool discard = mark_result_discarded(pc);
                const std::string assigned = fast_incdec_slot(
                    (long long)instruction.b,
                    instruction.a ? 1LL : -1LL, prefix, !discard, discard);
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({assigned, true});
                break;
            }
            case ski::bc::Op::IncDecParam: {
                if (instruction.b >= nparams)
                    { fail(error, "index out of range"); return -1; }
                const std::string index = std::to_string(instruction.b);
                const bool prefix = (instruction.flags & 1) != 0;
                const std::string old = "%v" + std::to_string(next++);
                body += "  " + old +
                        " = call ptr %frame_param(ptr %frame, i64 " + index +
                        ")\n";
                const std::string old_copy = "%v" + std::to_string(next++);
                if (!prefix)
                    body += "  " + old_copy +
                            " = call ptr %dup_value(ptr " + old + ")\n";
                const std::string updated = "%v" + std::to_string(next++);
                body += "  " + updated +
                        " = call ptr %increment_op(ptr " + old + ", i64 " +
                        (instruction.a ? "1" : "-1") + ")\n";
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %param_store(ptr %frame, i64 " + index +
                        ", ptr " + updated + ", i64 0)\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (prefix) {
                    stack.push_back({assigned, true});
                } else {
                    body += "  call void %release_value(ptr " + assigned +
                            ")\n";
                    stack.push_back({old_copy, true});
                }
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_8 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::BinarySlots: {
                const std::uint16_t left_index = instruction.a;
                const std::uint16_t right_index =
                    (std::uint16_t)(instruction.b & 0xffffu);
                const std::uint16_t dest_index =
                    (std::uint16_t)(instruction.b >> 16);
                if (slot_count == 0 || left_index >= slot_count ||
                    right_index >= slot_count || dest_index >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                const char *source = slot_binary_char(instruction.flags);
                if (!source)
                    { fail(error, "invalid binary slot operator"); return -1; }
                const bool discard = mark_result_discarded(pc);
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %binary_slots(ptr %frame, i64 " +
                        std::to_string(left_index) + ", i64 " +
                        std::to_string(right_index) + ", i64 " +
                        std::to_string(dest_index) + ", i64 " +
                        std::to_string((int)*source) + ", i64 " +
                        (discard ? "0" : "1") + ")\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({assigned, true});
                break;
            }
            case ski::bc::Op::BinarySlotConst: {
                if (slot_count == 0 || instruction.a >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                const char *source = slot_binary_char(instruction.flags);
                if (!source)
                    { fail(error, "invalid binary slot operator"); return -1; }
                std::string right;
                bool right_borrowed = false;
                auto cached = cached_constants.find(instruction.b);
                if (cached != cached_constants.end()) {
                    right = cached->second;
                    right_borrowed = true;
                } else {
                    if (!materialize_constant(instruction.b, right))
                        { fail(error, "invalid bytecode constant"); return -1; }
                    right_borrowed =
                        instruction.b < bytecode_ir.consts.size() &&
                        constant_is_singleton(bytecode_ir.consts[instruction.b]);
                }
                const bool discard = mark_result_discarded(pc);
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %binary_slot_const(ptr %frame, i64 " +
                        std::to_string(instruction.a) + ", i64 " +
                        std::to_string((int)*source) + ", ptr " + right +
                        ", i64 " + (discard ? "0" : "1") + ")\n";
                if (!right_borrowed)
                    body += "  call void %release_value(ptr " + right +
                            ")\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({assigned, true});
                break;
            }
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue: {
                if (stack.empty())
                    { fail(error, "upvalue store on an empty stack"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                    value.owned = true;
                }
                const std::string reg = "%v" + std::to_string(next++);
                if (op == ski::bc::Op::StoreUpvalue) {
                    body += "  " + reg + " = call ptr %store_upvalue(i64 " +
                            std::to_string(instruction.b) + ", ptr " +
                            value.reg + ")\n";
                } else {
                    const int source_op =
                        (int)(instruction.flags &
                              ~ski::bc::kInstrFlagBinaryAssign);
                    body += "  " + reg +
                            " = call ptr %compound_upvalue(i64 " +
                            std::to_string(instruction.b) + ", i64 " +
                            std::to_string(source_op) + ", ptr " +
                            value.reg + ")\n";
                }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::IncDecUpvalue: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %incdec_upvalue(i64 " +
                        std::to_string(instruction.b) + ", i64 " +
                        (instruction.a ? "1" : "-1") + ", i64 " +
                        ((instruction.flags & 1) ? "1" : "0") + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::GetFieldName: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "field name index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item container = stack.back();
                stack.pop_back();
                const std::string &name = bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string reg = "%v" + std::to_string(next++);
                if (instruction.a > 0) {
                    body += "  " + reg +
                            " = call ptr %get_field_hint(ptr " +
                            container.reg + ", i64 " +
                            std::to_string(instruction.a) + ", ptr " +
                            global + ", i64 " +
                            std::to_string(name.size()) + ")\n";
                } else {
                    body += "  " + reg +
                            " = call ptr %get_field_named(ptr " +
                            container.reg + ", ptr " + global + ", i64 " +
                            std::to_string(name.size()) + ")\n";
                }
                if (container.owned)
                    body += "  call void %release_value(ptr " +
                            container.reg + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::LoadUpvalue: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %load_upvalue(i64 " +
                        std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CompoundSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "compound-slot on an empty stack"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                const int source_op =
                    (int)(instruction.flags &
                          ~ski::bc::kInstrFlagBinaryAssign);
                const bool discard = mark_result_discarded(pc);
                const std::string assigned = fast_compound_slot(
                    (long long)instruction.b, value.reg, source_op,
                    (instruction.flags & ski::bc::kInstrFlagBinaryAssign) != 0,
                    !discard, discard);
                if (value.owned && !value.release_noop)
                    fast_release_value_generic(value.reg);
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (!discard)
                    stack.push_back({assigned, true});
                break;
            }
            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetField:
            case ski::bc::Op::GetIndexCached: {
                if (stack.size() < 2)
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item key = stack.back();
                stack.pop_back();
                const stack_item container = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %get_index(ptr " +
                        container.reg + ", ptr " + key.reg + ", i64 " +
                        (op == ski::bc::Op::GetField ? "1" : "0") +
                        ", i64 " + std::to_string(loc.line) + ", i64 " +
                        std::to_string(loc.column) + ")\n";
                if (key.owned)
                    body += "  call void %release_value(ptr " + key.reg +
                            ")\n";
                if (container.owned)
                    body += "  call void %release_value(ptr " +
                            container.reg + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler: {
                handler_states.push_back(
                    {stack, (std::uint32_t)instruction.b,
                     op == ski::bc::Op::PushFailHandler ? 0 : 1});
                body += "  call void %handler_push_flags(ptr %frame, i64 " +
                        std::to_string(op == ski::bc::Op::PushFailHandler
                                           ? 0
                                           : 1) +
                        ", i64 " + std::to_string(instruction.flags) + ")\n";
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_9 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::PopHandler:
                if (!handler_states.empty())
                    handler_states.pop_back();
                body += "  call void %handler_pop(ptr %frame)\n";
                break;
            case ski::bc::Op::PopHandlers:
                handler_states.clear();
                body += "  call void %handler_clear(ptr %frame)\n";
                break;
            case ski::bc::Op::EnterHandlerBody:
            case ski::bc::Op::LeaveHandlerBody:
                break;
            case ski::bc::Op::CheckResult: {
                if (stack.empty())
                    { fail(error, "stack underflow at CHECK_RESULT"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy =
                        "%v" + std::to_string(next++);
                    body += "  " + copy +
                            " = call ptr %dup_value(ptr " + value.reg + ")\n";
                    value.reg = copy;
                    value.owned = true;
                }
                body += "  store ptr null, ptr %error_slot\n";
                const std::string result = "%v" + std::to_string(next++);
                body += "  " + result +
                        " = call ptr %check_result(ptr " + value.reg +
                        ", ptr %error_slot)\n";
                const std::string err =
                    "%v" + std::to_string(next++);
                body += "  " + err + " = load ptr, ptr %error_slot\n";
                const std::string failed =
                    "%v" + std::to_string(next++);
                body += "  " + failed + " = icmp ne ptr " + err +
                        ", null\n";
                const std::string err_id = std::to_string(next++);
                body += "  br i1 " + failed + ", label %Lcheck_fail" +
                        err_id + ", label %Lcheck_ok" + err_id + "\n";
                body += "Lcheck_fail" + err_id + ":\n";
                current_block = "Lcheck_fail" + err_id;
                const std::vector<native_handler_state> saved_handlers =
                    handler_states;
                bool has_handler = false;
                for (const native_handler_state &state : handler_states) {
                    if (state.kind == 0) {
                        has_handler = true;
                        break;
                    }
                }
                if (has_handler) {
                    if (!branch_to_handler_value(0, {err, true}))
                        { fail(error,
                                    "inconsistent state at a handler merge"); return -1; }
                } else {
                    (void)emit_root_push({err});
                    body += "  call void %rethrow_unwind(ptr %frame, ptr " +
                            err + ", i64 0)\n";
                    for (const std::string &ccr : cached_constant_regs)
                        body += "  call void %release_value(ptr " + ccr + ")\n";
                    body += "  ret ptr null\n";
                    reachable = false;
                }
                handler_states = saved_handlers;
                body += "Lcheck_ok" + err_id + ":\n";
                current_block = "Lcheck_ok" + err_id;
                reachable = true;
                stack.push_back({result, true});
                break;
            }
            case ski::bc::Op::Fail:
                if (!branch_to_handler(0))
                    { fail(error, "fail without a native handler"); return -1; }
                break;
            case ski::bc::Op::Pass:
                if (!branch_to_handler(0))
                    { fail(error, "pass without an outer fail handler"); return -1; }
                break;
            case ski::bc::Op::Recover:
                if (!branch_to_handler(1))
                    { fail(error,
                                "recover without a native recover handler"); return -1; }
                break;
            case ski::bc::Op::Closure: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "closure constant out of range"); return -1; }
                const ski::bc::Constant &constant =
                    bytecode_ir.consts[instruction.b];
                if (constant.kind != ski::bc::ConstantKind::Function ||
                    !constant.function)
                    { fail(error, "invalid closure constant"); return -1; }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg +
                        " = call ptr %make_closure(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::BindFunc: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "bound function name out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "stack underflow at BIND_FUNC"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string name_reg = "%v" + std::to_string(next++);
                body += "  " + name_reg +
                        " = call ptr %make_string(ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ")\n";
                body += "  call void %bind_func(ptr " + name_reg + ", ptr " +
                        value.reg + ", i64 " +
                        ((instruction.flags & 1) ? "1" : "0") + ")\n";
                body += "  call void %release_value(ptr " + name_reg +
                        ")\n";
                const std::string null_reg = "%v" + std::to_string(next++);
                body += "  " + null_reg + " = call ptr %null_value()\n";
                stack.push_back({null_reg, true});
                break;
            }
            case ski::bc::Op::BindTypeArgs: {
                if (stack.empty())
                    { fail(error, "stack underflow at BIND_TYPE_ARGS"); return -1; }
                const stack_item value = stack.back();
                stack.pop_back();
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %bind_type_args(ptr " +
                        value.reg + ", i64 " +
                        std::to_string(instruction.b) + ")\n";
                stack.push_back({reg, value.owned});
                break;
            }
            case ski::bc::Op::ListAppendSelf: {
                const std::size_t argc = instruction.a;
                if (stack.size() < argc + 2)
                    { fail(error, "stack underflow at LIST_APPEND_SELF"); return -1; }
                std::vector<stack_item> call_args(argc);
                for (std::size_t i = argc; i > 0; --i) {
                    call_args[i - 1] = stack.back();
                    stack.pop_back();
                }
                const stack_item list = stack.back();
                stack.pop_back();
                const stack_item callee = stack.back();
                stack.pop_back();
                /* The helper consumes its callee, receiver and arguments.
                 * Borrowed stack values must be duplicated first. */
                auto own = [&](stack_item item) -> stack_item {
                    if (!item.owned) {
                        const std::string copy =
                            "%v" + std::to_string(next++);
                        body += "  " + copy +
                                " = call ptr %dup_value(ptr " + item.reg +
                                ")\n";
                        item.reg = copy;
                        item.owned = true;
                    }
                    return item;
                };
                const stack_item owned_callee = own(callee);
                const stack_item owned_list = own(list);
                std::string array = "null";
                if (argc > 0) {
                    const std::string id = std::to_string(next++);
                    array = "%append_args" + id;
                    hoisted_alloc(array, "ptr", argc);
                    for (std::size_t i = 0; i < argc; ++i) {
                        const stack_item owned_arg = own(call_args[i]);
                        const std::string slot =
                            "%append_slot" + id + "_" + std::to_string(i);
                        body += "  " + slot + " = getelementptr [" +
                                std::to_string(argc) + " x ptr], ptr " +
                                array + ", i64 0, i64 " + std::to_string(i) +
                                "\n";
                        body += "  store ptr " + owned_arg.reg +
                                ", ptr " + slot + "\n";
                    }
                }
                const std::string reg = "%v" + std::to_string(next++);
                std::vector<std::string> append_roots{owned_callee.reg,
                                                      owned_list.reg};
                for (const stack_item &item : call_args)
                    append_roots.push_back(item.reg);
                const bool rooted = emit_root_push(append_roots);
                body += "  " + reg +
                        " = call ptr %list_append_self(ptr " +
                        owned_callee.reg + ", ptr " + owned_list.reg +
                        ", ptr " + array + ", i64 " +
                        std::to_string(argc) + ")\n";
                emit_root_pop(rooted);
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::BindName: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "binding name index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, "stack underflow at BIND_NAME"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                /* A slot binding also lives in the frame slot: later reads
                 * use LOAD_SLOT rather than the name. */
                if (instruction.a != UINT16_MAX &&
                    instruction.a < slot_count) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    body += "  call void %frame_set_slot(ptr %frame, i64 " +
                            std::to_string(instruction.a) + ", ptr " + copy +
                            ")\n";
                }
                const std::string global = intern_string(name);
                const std::string name_reg = "%v" + std::to_string(next++);
                body += "  " + name_reg +
                        " = call ptr %make_string(ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ")\n";
                body += "  call void %bind_name(ptr " + name_reg + ", ptr " +
                        value.reg + ")\n";
                body += "  call void %release_value(ptr " + name_reg +
                        ")\n";
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_aot_10 = [&](std::size_t pc,
                          const ski::bc::Instr &instruction,
                          ski::bc::Op op,
                          const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)instruction; (void)op; (void)loc;
        switch (op) {
            case ski::bc::Op::ControlBreak:
            case ski::bc::Op::ControlContinue: {
                std::string label_reg;
                if (instruction.b != UINT32_MAX &&
                    instruction.b < bytecode_ir.consts.size()) {
                    const std::string &label =
                        bytecode_ir.consts[instruction.b].name;
                    const std::string global = intern_string(label);
                    label_reg = "%v" + std::to_string(next++);
                    body += "  " + label_reg +
                            " = call ptr %make_string(ptr " + global +
                            ", i64 " + std::to_string(label.size()) + ")\n";
                } else {
                    label_reg = "%v" + std::to_string(next++);
                    body += "  " + label_reg +
                            " = call ptr %null_value()\n";
                }
                const std::string control = "%v" + std::to_string(next++);
                body += "  " + control + " = call ptr %make_control(i64 " +
                        (op == ski::bc::Op::ControlBreak ? "0" : "1") +
                        ", ptr " + label_reg + ")\n";
                body += "  call void %release_value(ptr " + label_reg +
                        ")\n";
                body += "  store ptr " + control + ", ptr %ret_slot\n";
                body += "  br label %cleanup\n";
                reachable = false;
                break;
            }
            case ski::bc::Op::Yield: {
                if (stack.empty())
                    { fail(error, "stack underflow at YIELD"); return -1; }
                stack_item value = stack.back();
                stack.pop_back();
                if (!value.owned) {
                    const std::string copy = "%v" + std::to_string(next++);
                    body += "  " + copy + " = call ptr %dup_value(ptr " +
                            value.reg + ")\n";
                    value.reg = copy;
                }
                const std::string reg = "%v" + std::to_string(next++);
                const bool rooted = emit_root_push({value.reg});
                body += "  " + reg + " = call ptr %fiber_yield(ptr " +
                        value.reg + ")\n";
                emit_root_pop(rooted);
                const std::string control =
                    "%v" + std::to_string(next++);
                body += "  " + control +
                        " = call i64 %fiber_yield_control()\n";
                const std::string id = std::to_string(next++);
                const std::string stop = "%yield_stop" + id;
                body += "  " + stop + " = icmp ne i64 " + control +
                        ", 0\n";
                body += "  br i1 " + stop + ", label %Lyield_stop" + id +
                        ", label %Lyield_ok" + id + "\n";
                body += "Lyield_stop" + id + ":\n";
                for (const stack_item &item : stack) {
                    if (item.owned)
                        body += "  call void %release_value(ptr " +
                                item.reg + ")\n";
                }
                stack.clear();
                body += "  store ptr null, ptr %ret_slot\n";
                body += "  br label %cleanup\n";
                body += "Lyield_ok" + id + ":\n";
                current_block = "Lyield_ok" + id;
                reachable = true;
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::ExportName: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "export name index out of range"); return -1; }
                const std::string &name =
                    bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string name_reg = "%v" + std::to_string(next++);
                body += "  " + name_reg +
                        " = call ptr %make_string(ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ")\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %export_name(ptr " +
                        name_reg + ")\n";
                body += "  call void %release_value(ptr " + name_reg +
                        ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::RuntimeError: {
                if (instruction.b >= bytecode_ir.consts.size())
                    { fail(error, "runtime error message out of range"); return -1; }
                const std::string &message =
                    bytecode_ir.consts[instruction.b].name;
                const std::string global = intern_string(message);
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_string(ptr " +
                        global + ", i64 " + std::to_string(message.size()) +
                        ")\n";
                body += "  call void %runtime_fail(ptr " + reg + ")\n";
                body += "  unreachable\n";
                reachable = false;
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    /* Map each bytecode opcode to its bounded lowering chunk. */
    auto aot_emit_group = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::Nop:
                return 0;
            case ski::bc::Op::LoadParam:
                return 0;
            case ski::bc::Op::StoreParam:
                return 0;
            case ski::bc::Op::LoadConst:
                return 0;
            case ski::bc::Op::LoadNull:
                return 0;
            case ski::bc::Op::Dup:
                return 0;
            case ski::bc::Op::Swap:
                return 0;
            case ski::bc::Op::Pop:
                return 0;
            case ski::bc::Op::Neg:
                return 0;
            case ski::bc::Op::BitNot:
                return 0;
            case ski::bc::Op::Add:
                return 0;
            case ski::bc::Op::Sub:
                return 0;
            case ski::bc::Op::Mul:
                return 0;
            case ski::bc::Op::Div:
                return 0;
            case ski::bc::Op::Mod:
                return 0;
            case ski::bc::Op::BitAnd:
                return 0;
            case ski::bc::Op::BitOr:
                return 0;
            case ski::bc::Op::BitXor:
                return 0;
            case ski::bc::Op::Shl:
                return 0;
            case ski::bc::Op::Shr:
                return 0;
            case ski::bc::Op::Ushr:
                return 0;
            case ski::bc::Op::ListConcatSelf:
                return 0;
            case ski::bc::Op::StringAppendSelf:
                return 0;
            case ski::bc::Op::CmpJump:
                return 0;
            case ski::bc::Op::JumpIfFalse:
                return 1;
            case ski::bc::Op::JumpIfTrue:
                return 1;
            case ski::bc::Op::Jump:
                return 1;
            case ski::bc::Op::PushScope:
                return 1;
            case ski::bc::Op::PopScope:
                return 1;
            case ski::bc::Op::DeferPush:
                return 1;
            case ski::bc::Op::Return:
                return 1;
            case ski::bc::Op::LoadSlot:
                return 1;
            case ski::bc::Op::StoreSlot:
                return 1;
            case ski::bc::Op::DefineSlot:
                return 1;
            case ski::bc::Op::ClearSlot:
                return 1;
            case ski::bc::Op::Not:
                return 1;
            case ski::bc::Op::CmpEq:
                return 1;
            case ski::bc::Op::CmpNe:
                return 1;
            case ski::bc::Op::CmpLt:
                return 1;
            case ski::bc::Op::CmpLe:
                return 1;
            case ski::bc::Op::CmpGt:
                return 1;
            case ski::bc::Op::CmpGe:
                return 1;
            case ski::bc::Op::Call:
                return 1;
            case ski::bc::Op::TailCall:
                return 1;
            case ski::bc::Op::NewList:
                return 2;
            case ski::bc::Op::NewDict:
                return 2;
            case ski::bc::Op::LoadName:
                return 2;
            case ski::bc::Op::LoadGlobal:
                return 2;
            case ski::bc::Op::StoreName:
                return 2;
            case ski::bc::Op::StoreGlobal:
                return 2;
            case ski::bc::Op::CompoundName:
                return 2;
            case ski::bc::Op::CompoundGlobal:
                return 2;
            case ski::bc::Op::IncDecName:
                return 2;
            case ski::bc::Op::IncDecGlobal:
                return 2;
            case ski::bc::Op::DefineName:
                return 3;
            case ski::bc::Op::CheckRedefine:
                return 3;
            case ski::bc::Op::AssignIndex:
                return 3;
            case ski::bc::Op::CompoundIndex:
                return 3;
            case ski::bc::Op::IncDecIndex:
                return 3;
            case ski::bc::Op::StoreBack:
                return 4;
            case ski::bc::Op::StoreResultBack:
                return 4;
            case ski::bc::Op::Import:
                return 4;
            case ski::bc::Op::DeclarePackage:
                return 4;
            case ski::bc::Op::DeclareEnum:
                return 4;
            case ski::bc::Op::DeclareProtocol:
                return 4;
            case ski::bc::Op::DeclareImpl:
                return 4;
            case ski::bc::Op::DeclareStruct:
                return 4;
            case ski::bc::Op::NewStruct:
                return 4;
            case ski::bc::Op::NewEnum:
                return 4;
            case ski::bc::Op::CallMethod:
                return 4;
            case ski::bc::Op::GetFieldOrEnum:
                return 5;
            case ski::bc::Op::StoreBackPlace:
                return 5;
            case ski::bc::Op::StoreResultBackPlace:
                return 5;
            case ski::bc::Op::IterNew:
                return 5;
            case ski::bc::Op::IterNext:
                return 5;
            case ski::bc::Op::IterEnd:
                return 5;
            case ski::bc::Op::CallSpread:
                return 6;
            case ski::bc::Op::MatchBegin:
                return 6;
            case ski::bc::Op::MatchTest:
                return 6;
            case ski::bc::Op::MatchBind:
                return 6;
            case ski::bc::Op::SwitchCheck:
                return 6;
            case ski::bc::Op::CaseMatch:
                return 6;
            case ski::bc::Op::IsType:
                return 7;
            case ski::bc::Op::CheckType:
                return 7;
            case ski::bc::Op::GetIndexBaseCached:
                return 7;
            case ski::bc::Op::CompoundParam:
                return 7;
            case ski::bc::Op::IncDecSlot:
                return 7;
            case ski::bc::Op::IncDecParam:
                return 7;
            case ski::bc::Op::BinarySlots:
                return 8;
            case ski::bc::Op::BinarySlotConst:
                return 8;
            case ski::bc::Op::StoreUpvalue:
                return 8;
            case ski::bc::Op::CompoundUpvalue:
                return 8;
            case ski::bc::Op::IncDecUpvalue:
                return 8;
            case ski::bc::Op::GetFieldName:
                return 8;
            case ski::bc::Op::LoadUpvalue:
                return 8;
            case ski::bc::Op::CompoundSlot:
                return 8;
            case ski::bc::Op::GetIndex:
                return 8;
            case ski::bc::Op::GetField:
                return 8;
            case ski::bc::Op::GetIndexCached:
                return 8;
            case ski::bc::Op::PushFailHandler:
                return 8;
            case ski::bc::Op::PushRecoverHandler:
                return 8;
            case ski::bc::Op::PopHandler:
                return 9;
            case ski::bc::Op::PopHandlers:
                return 9;
            case ski::bc::Op::EnterHandlerBody:
                return 9;
            case ski::bc::Op::LeaveHandlerBody:
                return 9;
            case ski::bc::Op::CheckResult:
                return 9;
            case ski::bc::Op::Fail:
                return 9;
            case ski::bc::Op::Pass:
                return 9;
            case ski::bc::Op::Recover:
                return 9;
            case ski::bc::Op::Closure:
                return 9;
            case ski::bc::Op::BindFunc:
                return 9;
            case ski::bc::Op::BindTypeArgs:
                return 9;
            case ski::bc::Op::ListAppendSelf:
                return 9;
            case ski::bc::Op::BindName:
                return 9;
            case ski::bc::Op::ControlBreak:
                return 10;
            case ski::bc::Op::ControlContinue:
                return 10;
            case ski::bc::Op::Yield:
                return 10;
            case ski::bc::Op::ExportName:
                return 10;
            case ski::bc::Op::RuntimeError:
                return 10;

            default:
                return -1;
        }
    };

    for (std::size_t pc = 0; pc < bytecode_ir.code.size(); ++pc) {
        if (pc < skip_until_pc)
            continue;
        if (suppressed_pops.count(static_cast<std::uint32_t>(pc)))
            continue;
        const ski::bc::Instr &instruction = bytecode_ir.code[pc];
        const bool is_target = targets.count((std::uint32_t)pc) != 0;
        if (is_target) {
            emitted_loc_line = -1;
            emitted_loc_column = -1;
            /* A label starts a new block, so the previous one must be
             * terminated even when control simply falls through. */
            if (reachable) {
                if (!record_state((std::uint32_t)pc, stack))
                    return fail(error,
                                "inconsistent stack at a branch merge");
                body += "  br label %L" + std::to_string(pc) + "\n";
            }
            body += "L" + std::to_string(pc) + ":\n";
            current_block = "L" + std::to_string(pc);
            auto found = incoming.find((std::uint32_t)pc);
            if (found == incoming.end()) {
                stack.clear();
            } else {
                std::vector<stack_item> merged;
                merged.reserve(found->second.size());
                for (const std::vector<incoming_item> &entries :
                     found->second) {
                    if (entries.empty()) {
                        merged.push_back({"null", false});
                        continue;
                    }
                    bool same = true;
                    bool all_owned = true;
                    for (const incoming_item &entry : entries) {
                        if (entry.item.reg != entries.front().item.reg)
                            same = false;
                        if (!entry.item.owned)
                            all_owned = false;
                    }
                    if (same) {
                        merged.push_back(
                            {entries.front().item.reg, all_owned});
                        continue;
                    }
                    const std::string phi = "%phi" + std::to_string(next++);
                    body += "  " + phi + " = phi ptr ";
                    for (std::size_t k = 0; k < entries.size(); ++k) {
                        if (k)
                            body += ", ";
                        body += "[ " + entries[k].item.reg + ", %" +
                                entries[k].block + " ]";
                    }
                    body += "\n";
                    merged.push_back({phi, all_owned});
                }
                stack = std::move(merged);
            }
            auto handlers = handler_merges.find((std::uint32_t)pc);
            handler_states =
                handlers == handler_merges.end()
                    ? std::vector<native_handler_state>()
                    : handlers->second;
            reachable = true;
        } else if (!reachable) {
            continue;
        }
        auto fused_it = fused_compares.find((std::uint32_t)pc);
        if (fused_it != fused_compares.end()) {
            const fused_compare_desc &desc = fused_it->second;
            const ski::bc::SourceLoc cmp_loc =
                desc.compare_pc < bytecode_ir.locs.size()
                    ? bytecode_ir.locs[desc.compare_pc]
                    : ski::bc::SourceLoc{};
            lazy_loc_line = cmp_loc.line;
            lazy_loc_column = cmp_loc.column;
            emitted_loc_line = -1;
            emitted_loc_column = -1;
            auto operand_parts = [&](const fused_operand_desc &operand,
                                     long long &kind, long long &index,
                                     std::string &const_reg) {
                kind = operand.kind;
                index = operand.kind == 2 ? 0
                                          : (long long)operand.index;
                const_reg = "null";
                if (operand.kind == 2) {
                    auto found = cached_constants.find(operand.index);
                    if (found != cached_constants.end())
                        const_reg = found->second;
                }
            };
            long long left_kind = 0;
            long long left_index = 0;
            long long right_kind = 0;
            long long right_index = 0;
            std::string left_const;
            std::string right_const;
            operand_parts(desc.lhs, left_kind, left_index, left_const);
            operand_parts(desc.rhs, right_kind, right_index, right_const);
            const std::string left_ptr =
                fast_operand_ptr(desc.lhs, left_const);
            const std::string right_ptr =
                fast_operand_ptr(desc.rhs, right_const);
            const std::string cmp = fast_compare_int(
                desc.compare_op, left_ptr, right_ptr, [&]() -> std::string {
                    const std::string slow = "%v" + std::to_string(next++);
                    body += "  " + slow +
                            " = call i64 %compare_frame_values(ptr %frame, i64 " +
                            std::to_string(left_kind) + ", i64 " +
                            std::to_string(left_index) + ", ptr " + left_const +
                            ", i64 " + std::to_string(right_kind) + ", i64 " +
                            std::to_string(right_index) + ", ptr " + right_const +
                            ", i64 " + std::to_string(desc.compare_op) + ")\n";
                    return slow;
                });
            if (desc.is_jump) {
                if (!record_state(desc.target_pc, stack) ||
                    !record_state(desc.compare_pc + 1, stack))
                    return fail(error,
                                "inconsistent stack at a branch merge");
                if (desc.target_pc <= desc.compare_pc && stack.empty() &&
                    handler_states.empty()) {
                    if (!emit_safepoint())
                        return false;
                }
                const std::string cond = "%cond" + std::to_string(next++);
                body += "  " + cond + " = icmp " +
                        (desc.jump_true ? "ne" : "eq") + " i64 " + cmp +
                        ", 0\n";
                body += "  br i1 " + cond + ", label %L" +
                        std::to_string(desc.target_pc) + ", label %L" +
                        std::to_string(desc.compare_pc + 1) + "\n";
                reachable = false;
            } else {
                const std::string bit = "%cmpb" + std::to_string(next++);
                body += "  " + bit + " = icmp ne i64 " + cmp + ", 0\n";
                const std::string wide = "%cmpi" + std::to_string(next++);
                body += "  " + wide + " = zext i1 " + bit + " to i64\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " +
                        wide + ")\n";
                {
                    stack_item item;
                    item.reg = reg;
                    item.owned = true;
                    item.gc_safe = true;
                    item.release_noop = true;
                    stack.push_back(std::move(item));
                }
            }
            skip_until_pc = pc + 3;
            continue;
        }
        auto field_it = fused_fields.find((std::uint32_t)pc);
        if (field_it != fused_fields.end()) {
            const fused_field_desc &desc = field_it->second;
            const ski::bc::SourceLoc field_loc =
                desc.field_pc < bytecode_ir.locs.size()
                    ? bytecode_ir.locs[desc.field_pc]
                    : ski::bc::SourceLoc{};
            std::string base_const = "null";
            if (desc.base.kind == 2) {
                auto found = cached_constants.find(desc.base.index);
                if (found != cached_constants.end())
                    base_const = found->second;
            }
            const std::string &name =
                bytecode_ir.consts[desc.name_index].name;
            const std::string global = intern_string(name);
            const std::string reg = emit_cached_field_read(
                desc.base, base_const, desc.hint, global,
                (long long)name.size(), field_loc.line,
                field_loc.column);
            emitted_loc_line = -1;
            emitted_loc_column = -1;
            stack.push_back({reg, true});
            skip_until_pc = pc + 2;
            continue;
        }
        auto index_it = fused_indexes.find((std::uint32_t)pc);
        if (index_it != fused_indexes.end()) {
            const fused_index_desc &desc = index_it->second;
            const ski::bc::SourceLoc index_loc =
                desc.index_pc < bytecode_ir.locs.size()
                    ? bytecode_ir.locs[desc.index_pc]
                    : ski::bc::SourceLoc{};
            if (index_loc.line > 0 &&
                (index_loc.line != emitted_loc_line ||
                 index_loc.column != emitted_loc_column)) {
                body += "  call void %set_location(i64 " +
                        std::to_string(index_loc.line) + ", i64 " +
                        std::to_string(index_loc.column) + ")\n";
                emitted_loc_line = index_loc.line;
                emitted_loc_column = index_loc.column;
            }
            auto operand_parts = [&](const fused_operand_desc &operand,
                                     long long &kind, long long &index,
                                     std::string &const_reg) {
                kind = operand.kind;
                index = operand.kind == 2 ? 0
                                          : (long long)operand.index;
                const_reg = "null";
                if (operand.kind == 2) {
                    auto found = cached_constants.find(operand.index);
                    if (found != cached_constants.end())
                        const_reg = found->second;
                }
            };
            long long base_kind = 0;
            long long base_index = 0;
            long long key_kind = 0;
            long long key_index = 0;
            std::string base_const;
            std::string key_const;
            operand_parts(desc.base, base_kind, base_index, base_const);
            operand_parts(desc.key, key_kind, key_index, key_const);
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg +
                    " = call ptr %get_index_frame_values(ptr %frame, i64 " +
                    std::to_string(base_kind) + ", i64 " +
                    std::to_string(base_index) + ", ptr " + base_const +
                    ", i64 " + std::to_string(key_kind) + ", i64 " +
                    std::to_string(key_index) + ", ptr " + key_const +
                    ", i64 " + (desc.is_field ? "1" : "0") + ")\n";
            if (!emit_value_failure_check(reg))
                return fail(error,
                            "inconsistent state at a handler merge");
            stack.push_back({reg, true});
            skip_until_pc = pc + 3;
            continue;
        }
        auto binary_it = fused_binaries.find((std::uint32_t)pc);
        if (binary_it != fused_binaries.end()) {
            const fused_binary_desc &desc = binary_it->second;
            const ski::bc::SourceLoc binary_loc =
                desc.binary_pc < bytecode_ir.locs.size()
                    ? bytecode_ir.locs[desc.binary_pc]
                    : ski::bc::SourceLoc{};
            lazy_loc_line = binary_loc.line;
            lazy_loc_column = binary_loc.column;
            emitted_loc_line = -1;
            emitted_loc_column = -1;
            auto operand_parts = [&](const fused_operand_desc &operand,
                                     long long &kind, long long &index,
                                     std::string &const_reg) {
                kind = operand.kind;
                index = operand.kind == 2 ? 0
                                          : (long long)operand.index;
                const_reg = "null";
                if (operand.kind == 2) {
                    auto found = cached_constants.find(operand.index);
                    if (found != cached_constants.end())
                        const_reg = found->second;
                }
            };
            long long left_kind = 0;
            long long left_index = 0;
            long long right_kind = 0;
            long long right_index = 0;
            std::string left_const;
            std::string right_const;
            operand_parts(desc.lhs, left_kind, left_index, left_const);
            operand_parts(desc.rhs, right_kind, right_index, right_const);
            const std::string left_ptr =
                fast_operand_ptr(desc.lhs, left_const);
            const std::string right_ptr =
                fast_operand_ptr(desc.rhs, right_const);
            const std::string reg = fast_binary_int(
                (char)desc.op_char, left_ptr, right_ptr,
                false, false,
                [&]() -> std::string {
                    const std::string slow = "%v" + std::to_string(next++);
                    body += "  " + slow +
                            " = call ptr %binary_frame_values(ptr %frame, i64 " +
                            std::to_string(left_kind) + ", i64 " +
                            std::to_string(left_index) + ", ptr " + left_const +
                            ", i64 " + std::to_string(right_kind) + ", i64 " +
                            std::to_string(right_index) + ", ptr " + right_const +
                            ", i64 " + std::to_string(desc.op_char) + ")\n";
                    return slow;
                });
            if (!emit_value_failure_check(reg))
                return fail(error,
                            "inconsistent state at a handler merge");
            {
                stack_item item;
                item.reg = reg;
                item.owned = true;
                item.gc_safe =
                    fused_operand_gc_safe(desc.lhs) &&
                    fused_operand_gc_safe(desc.rhs);
                stack.push_back(std::move(item));
            }
            skip_until_pc = pc + 3;
            continue;
        }
        const ski::bc::Op op = (ski::bc::Op)instruction.op;
        const ski::bc::SourceLoc loc =
            pc < bytecode_ir.locs.size() ? bytecode_ir.locs[pc]
                                   : ski::bc::SourceLoc{};
        lazy_loc_line = loc.line;
        lazy_loc_column = loc.column;
        bool lazy_location_op = false;
        switch (op) {
            case ski::bc::Op::LoadName:
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::IncDecName:
            case ski::bc::Op::IncDecGlobal:
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::DefineSlot:
            case ski::bc::Op::CompoundSlot:
            case ski::bc::Op::IncDecSlot:
            case ski::bc::Op::CallMethod:
            case ski::bc::Op::StoreBack:
            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetIndexCached:
            case ski::bc::Op::GetField:
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe:
                lazy_location_op = true;
                break;
            case ski::bc::Op::Call: {
                lazy_location_op = false;
                auto direct_it =
                    boxed_direct_by_call.find((std::uint32_t)pc);
                if (direct_it == boxed_direct_by_call.end()) {
                    lazy_location_op = true;
                } else if (direct_it->second < boxed_direct_sites.size() &&
                           boxed_direct_sites[direct_it->second]
                               .stable_borrow) {
                    lazy_location_op = true;
                }
                break;
            }
            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum:
                lazy_location_op = true;
                break;
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
                lazy_location_op = elide_block_scopes;
                break;
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::CmpJump:
                lazy_location_op = true;
                break;
            case ski::bc::Op::GetIndexBaseCached: {
                lazy_location_op = false;
                const std::uint32_t b = instruction.b;
                if (b < bytecode_ir.index_ops.size()) {
                    const ski::bc::IndexDesc &d = bytecode_ir.index_ops[b];
                    const bool string_field =
                        d.fields.size() == 1 && d.fields[0] &&
                        d.const_key != UINT32_MAX &&
                        d.const_key < bytecode_ir.consts.size() &&
                        bytecode_ir.consts[d.const_key].kind ==
                            ski::bc::ConstantKind::Value &&
                        bytecode_ir.consts[d.const_key].value &&
                        bytecode_ir.consts[d.const_key].value->type == T_string;
                    if (!string_field)
                        lazy_location_op = true;
                    else if (d.base_kind == ski::bc::IndexBaseKind::Slot ||
                             d.base_kind == ski::bc::IndexBaseKind::Param)
                        lazy_location_op = true;
                }
                break;
            }
            default:
                lazy_location_op = binary_char(op) != nullptr;
                break;
        }
        if (lazy_location_op) {
            emitted_loc_line = -1;
            emitted_loc_column = -1;
        } else if (op_requires_location(op) && loc.line > 0 &&
                   (loc.line != emitted_loc_line ||
                    loc.column != emitted_loc_column)) {
            body += "  call void %set_location(i64 " +
                    std::to_string(loc.line) + ", i64 " +
                    std::to_string(loc.column) + ")\n";
            emitted_loc_line = loc.line;
            emitted_loc_column = loc.column;
        }
        auto direct_load_it =
            boxed_direct_by_load.find((std::uint32_t)pc);
        if (direct_load_it != boxed_direct_by_load.end()) {
            const boxed_direct_site &site =
                boxed_direct_sites[direct_load_it->second];
            std::string callee_reg = "null";
            if (site.stable_borrow) {
                if (site.frame_load) {
                    const std::string base =
                        site.frame_kind == 0 ? "%fast_slots"
                                             : "%fast_params";
                    const std::string addr =
                        "%v" + std::to_string(next++);
                    body += "  " + addr +
                            " = getelementptr ptr, ptr " + base + ", i64 " +
                            std::to_string(site.frame_index) + "\n";
                    callee_reg = "%v" + std::to_string(next++);
                    body += "  " + callee_reg + " = load ptr, ptr " + addr +
                            "\n";
                } else {
                    const std::string &name =
                        bytecode_ir.consts[site.name_index].name;
                    const std::string global = intern_string(name);
                    callee_reg = "%v" + std::to_string(next++);
                    body += "  " + callee_reg +
                            " = call ptr %borrow_global_named(i64 " +
                            std::to_string(site.slot) + ", ptr " + global +
                            ", i64 " + std::to_string(name.size()) + ")\n";
                }
            } else if (site.frame_load) {
                body += "  call void %boxed_direct_prepare_frame(ptr %frame, i64 " +
                        std::to_string(site.frame_kind) + ", i64 " +
                        std::to_string(site.frame_index) + ", i64 " +
                        std::to_string(site.argc) + ")\n";
            } else {
                const std::string &name =
                    bytecode_ir.consts[site.name_index].name;
                const std::string global = intern_string(name);
                body += "  call void %boxed_direct_prepare(ptr %frame, i64 " +
                        std::to_string(site.slot) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ", i64 " +
                        std::to_string(site.argc) + ")\n";
            }
            stack_item callee_item;
            callee_item.reg = callee_reg;
            callee_item.owned = false;
            callee_item.direct_callee_site =
                (int)direct_load_it->second;
            stack.push_back(callee_item);
            continue;
        }
        switch (aot_emit_group(op)) {
            case 0: {
                const int emit_result =
                    emit_aot_0(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 1: {
                const int emit_result =
                    emit_aot_1(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 2: {
                const int emit_result =
                    emit_aot_2(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 3: {
                const int emit_result =
                    emit_aot_3(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 4: {
                const int emit_result =
                    emit_aot_4(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 5: {
                const int emit_result =
                    emit_aot_5(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 6: {
                const int emit_result =
                    emit_aot_6(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 7: {
                const int emit_result =
                    emit_aot_7(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 8: {
                const int emit_result =
                    emit_aot_8(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 9: {
                const int emit_result =
                    emit_aot_9(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            case 10: {
                const int emit_result =
                    emit_aot_10(pc, instruction, op, loc);
                if (emit_result < 0)
                    return false;
                break;
            }
            default:
 {
                const std::string message =
                    std::string("unknown opcode in the AOT lowering: ") +
                    ski::bc::op_name(op);
                return fail(error, message.c_str());
            }
                }

    }
    const std::uint32_t end_pc = (std::uint32_t)bytecode_ir.code.size();
    const bool end_is_target = targets.count(end_pc) != 0;
    if (reachable && !end_is_target) {
        /* Falling off the end returns the top of the operand stack, like the
         * VM's finish(); the remaining stack is released. */
        std::string implicit;
        if (!stack.empty()) {
            const stack_item top = stack.back();
            stack.pop_back();
            for (const stack_item &rest : stack) {
                if (rest.owned)
                    body += "  call void %release_value(ptr " + rest.reg +
                            ")\n";
            }
            if (top.owned) {
                implicit = top.reg;
            } else {
                implicit = "%v" + std::to_string(next++);
                body += "  " + implicit + " = call ptr %dup_value(ptr " +
                        top.reg + ")\n";
            }
        } else {
            implicit = "%v" + std::to_string(next++);
            body += "  " + implicit + " = call ptr %null_value()\n";
        }
        body += "  store ptr " + implicit + ", ptr %ret_slot\n";
        body += "  br label %cleanup\n";
    }
    /* A branch may target the end of the BytecodeIr.  Merge those edges like any
     * other label and return the top of the merged stack. */
    if (end_is_target) {
        if (reachable) {
            if (!record_state(end_pc, stack))
                return fail(error,
                            "inconsistent stack at a branch merge");
            body += "  br label %L" + std::to_string(end_pc) + "\n";
        }
        body += "L" + std::to_string(end_pc) + ":\n";
        current_block = "L" + std::to_string(end_pc);
        std::vector<stack_item> merged;
        auto found = incoming.find(end_pc);
        if (found != incoming.end()) {
            merged.reserve(found->second.size());
            for (const std::vector<incoming_item> &entries :
                 found->second) {
                if (entries.empty()) {
                    merged.push_back({"null", false});
                    continue;
                }
                bool same = true;
                bool all_owned = true;
                for (const incoming_item &entry : entries) {
                    if (entry.item.reg != entries.front().item.reg)
                        same = false;
                    if (!entry.item.owned)
                        all_owned = false;
                }
                if (same) {
                    merged.push_back({entries.front().item.reg, all_owned});
                    continue;
                }
                const std::string phi = "%phi_end" +
                                        std::to_string(next++);
                body += "  " + phi + " = phi ptr ";
                for (std::size_t k = 0; k < entries.size(); ++k) {
                    if (k)
                        body += ", ";
                    body += "[ " + entries[k].item.reg + ", %" +
                            entries[k].block + " ]";
                }
                body += "\n";
                merged.push_back({phi, all_owned});
            }
        }
        std::string implicit;
        if (!merged.empty()) {
            const stack_item top = merged.back();
            merged.pop_back();
            for (const stack_item &rest : merged) {
                if (rest.owned)
                    body += "  call void %release_value(ptr " + rest.reg +
                            ")\n";
            }
            if (top.owned) {
                implicit = top.reg;
            } else {
                implicit = "%v" + std::to_string(next++);
                body += "  " + implicit + " = call ptr %dup_value(ptr " +
                        top.reg + ")\n";
            }
        } else {
            implicit = "%v" + std::to_string(next++);
            body += "  " + implicit + " = call ptr %null_value()\n";
        }
        body += "  store ptr " + implicit + ", ptr %ret_slot\n";
        body += "  br label %cleanup\n";
    }
    body += "cleanup:\n";
    body += "  %return_value = load ptr, ptr %ret_slot\n";
    const bool needs_scope_cleanup =
        bytecode_ir.uses_names || bytecode_ir.has_closures || bytecode_ir.uses_handlers ||
        bytecode_ir.uses_defers || !bytecode_ir.param_patterns.empty() ||
        !bytecode_ir.patterns.empty() || !bytecode_ir.iters.empty() ||
        bytecode_ir.is_generator || iter_count > 0;
    const bool needs_inout_cleanup =
        bytecode_ir.inout_receiver && !bytecode_ir.suppress_inout_capture &&
        nparams > 0;
    const bool cleanup_rooted =
        (needs_scope_cleanup || needs_inout_cleanup)
            ? emit_root_push_regs({"%return_value"})
            : false;
    for (std::size_t i = 0; i < iter_count; ++i) {
        const std::string index = std::to_string(i);
        body += "  %iter_handle_clean" + index + " = load ptr, ptr "
                "%iter_handle_slot" + index + "\n";
        body += "  call void %iter_end(ptr %iter_handle_clean" + index +
                ")\n";
        body += "  store ptr null, ptr %iter_handle_slot" + index + "\n";
        body += "  %iter_clean" + index + " = load ptr, ptr "
                "%iter_value_slot" + index + "\n";
        body += "  call void %release_value(ptr %iter_clean" + index + ")\n";
    }
    if (needs_inout_cleanup) {
        body += "  %inout_self = call ptr %frame_param(ptr %frame, i64 0)\n";
        body += "  %inout_copy = call ptr %dup_value(ptr %inout_self)\n";
        body += "  call void %inout_publish(ptr %inout_copy)\n";
    }
    if (needs_scope_cleanup) {
        body += "  call void %pop_all_scopes(ptr %frame)\n";
        body += "  call void %defer_run_all(ptr %frame)\n";
    }
    emit_root_pop(cleanup_rooted);
    for (const std::string &reg : cached_constant_regs)
        body += "  call void %release_value(ptr " + reg + ")\n";
    body += "  call void %frame_free(ptr %frame)\n";
    body += "  ret ptr %return_value\n";

    struct helper_field {
        const char *name;
        int index;
    };
    /* Keep the order in sync with ski_aot_helpers. */
    const helper_field fields[] = {
        {"make_int", 1},      {"binary_op", 3},
        {"release_value", 4}, {"dup_value", 5},
        {"unary_op", 6},      {"compare_values", 7},
        {"null_value", 8},    {"make_float", 9},
        {"make_bool", 10},    {"truthy", 11},
        {"call_value", 12},   {"get_index", 13},
        {"new_list", 14},     {"new_dict", 15},
        {"make_string", 16},  {"load_upvalue", 17},
        {"store_upvalue", 18}, {"compound_upvalue", 19},
        {"incdec_upvalue", 20}, {"is_type", 21},
        {"load_global", 22},  {"store_global", 23},
        {"define_decl", 24},  {"make_builtin", 25},
        {"case_match", 26},  {"assign_index_const", 27},
        {"push_scope", 28},  {"pop_scope", 29},
        {"iter_length", 30}, {"iter_item", 31},
        {"iter_fail", 32},   {"call_spread", 33},
        {"frame_new", 34},   {"frame_free", 35},
        {"frame_param", 36}, {"frame_set_param", 37},
        {"frame_slot", 38},  {"frame_set_slot", 39},
        {"frame_clear_slot", 40}, {"frame_param_address", 41},
        {"frame_slot_address", 42}, {"defer_push", 43},
        {"defer_run_all", 44}, {"match_pattern", 45},
        {"pop_all_scopes", 46}, {"runtime_fail", 47},
        {"bind_name", 48},   {"handler_push", 49},
        {"handler_pop", 50}, {"handler_clear", 51},
        {"handler_fail", 52}, {"call_value_checked", 53},
        {"rethrow_unwind", 54}, {"make_closure", 55},
        {"make_control", 56}, {"compound_index_const", 57},
        {"incdec_index_const", 58}, {"inout_publish", 59},
        {"inout_take", 60}, {"inout_store", 61},
        {"declare_struct", 62}, {"new_construct", 63},
        {"declare_enum", 64}, {"declare_protocol", 65},
        {"declare_impl", 66}, {"check_redefine", 67},
        {"bind_func", 68},   {"declare_package", 69},
        {"import_module", 70}, {"get_field_or_enum", 71},
        {"call_method_value", 72}, {"store_back_place", 73},
        {"store_back_place_global", 74}, {"fiber_yield", 75},
        {"fiber_yield_control", 76}, {"list_append_self", 77},
        {"bind_type_args", 78}, {"index_write", 79},
        {"call_spread_method", 80}, {"export_name", 81},
        {"set_inout_target", 82}, {"clear_inout_target", 83},
        {"global_address", 84}, {"upvalue_address", 85},
        {"set_inout_place", 86}, {"clear_inout_place", 87},
        {"call_method_value_wb", 88}, {"call_value_launch", 89},
        {"normalize_error_value", 90}, {"param_pattern_fail", 91},
        {"make_char", 92}, {"make_byte", 93},
        {"call_method_value_checked", 94}, {"iter_begin", 95},
        {"iter_next", 96}, {"iter_end", 97},
        {"handler_push_flags", 98}, {"failure_value", 99},
        {"call_spread_ex", 100}, {"slot_store", 101},
        {"param_store", 102}, {"compound_op", 103},
        {"increment_op", 104}, {"check_result", 105},
        {"set_location", 106}, {"gc_safepoint", 107},
        {"frame_roots_push", 108}, {"frame_roots_pop", 109},
        {"make_bytes", 110},
        {"load_global_named", 130}, {"store_global_named", 131},
        {"check_redefine_named", 132}, {"get_field_named", 133},
        {"call_method_value_checked_named", 134},
        {"binary_slots", 135}, {"binary_slot_const", 136},
        {"compound_slot", 137}, {"incdec_slot", 138},
        {"slot_store_discard", 139},
        {"compare_frame_values", 140},
        {"get_index_frame_values", 141},
        {"binary_frame_values", 142},
        {"boxed_direct_prepare", 143},
        {"boxed_direct_call_handle", 144},
        {"boxed_direct_prepare_frame", 145},
        {"get_field_hint", 146},
        {"get_field_frame_hint", 147},
        {"boxed_direct_call_handle0", 148},
        {"boxed_direct_call_handle1", 149},
        {"boxed_direct_call_handle2", 150},
        {"boxed_direct_call_handle3", 151},
        {"fast_frame_init", 152},
        {"fast_global_cell", 153},
        {"borrow_global_named", 154},
        {"borrowed_call_handle0", 155},
        {"borrowed_call_handle1", 156},
        {"borrowed_call_handle2", 157},
        {"borrowed_call_handle3", 158},
        {"borrowed_call_handle", 159},
        {"get_field_frame_hint_cached", 160},
        {"fast_field_cache_init", 161},
        {"store_back_checked", 162},
        {"new_construct_checked", 163},
        {"compound_global_named", 164},
        {"fast_frame_enter", 165},
    };
    function_out = globals;
    function_out += "define ptr @" + symbol + "(ptr %table, ptr %args) {\n";
    function_out += "entry:\n";
    int helper_fields = 0;
    for (const helper_field &field : fields) {
        if (field.index > helper_fields)
            helper_fields = field.index;
    }
    std::string helper_type = "{ i64";
    for (int i = 0; i < helper_fields; ++i)
        helper_type += ", ptr";
    helper_type += " }";
    for (const helper_field &field : fields) {
        const std::string name = field.name;
        function_out += "  %" + name + "_slot = getelementptr " + helper_type +
                        ", ptr %table, i32 0, i32 " +
                        std::to_string(field.index) + "\n";
        function_out += "  %" + name + " = load ptr, ptr %" + name +
                        "_slot\n";
    }
    function_out += hoisted_allocas;
    function_out += prologue;
    function_out += body;
    function_out += "}\n";
    return true;
}

bool scalar_fastpath_env_enabled(const char *name) {
    const char *value = std::getenv(name);
    if (!value || !*value)
        return true;
    return std::strcmp(value, "0") != 0 &&
           std::strcmp(value, "false") != 0 &&
           std::strcmp(value, "off") != 0 &&
           std::strcmp(value, "no") != 0;
}

bool aot_scalar_fastpath_enabled() {
    return scalar_fastpath_env_enabled("SKI_SCALAR_FASTPATH") &&
           scalar_fastpath_env_enabled("SKI_AOT_SCALAR_FASTPATH");
}

bool lower_function(const ski::bc::BytecodeIr &bytecode_ir, const std::string &symbol,
                    std::string &function_out, std::string &error,
                    std::string *scalar_abi_symbol = nullptr) {
    if (scalar_abi_symbol)
        scalar_abi_symbol->clear();
    if (aot_scalar_fastpath_enabled() && bytecode_ir.scalar_plan.eligible) {
        std::string scalar;
        const std::string generic_symbol = symbol + "_generic";
        if (lower_scalar_function(bytecode_ir, symbol, generic_symbol, scalar)) {
            std::string generic;
            std::string generic_error;
            if (!lower_function_generic(bytecode_ir, generic_symbol, generic,
                                        generic_error)) {
                error = generic_error;
                return false;
            }
            function_out = generic + scalar;
            if (scalar_abi_symbol)
                *scalar_abi_symbol = symbol + "_scalar_abi";
            return true;
        }
    }
    return lower_function_generic(bytecode_ir, symbol, function_out, error);
}

} // namespace

bool lower_bytecode_ir_to_llvm(const ski::bc::BytecodeIr &input,
                               std::string &out_ir,
                               std::string &error) {
    std::string function;
    if (!lower_function(input, "native_entry", function, error))
        return false;
    out_ir = "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n";
    out_ir += "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n";
    out_ir += "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n";
    out_ir += function;
    return true;
}

namespace {

std::string metadata_key(const std::array<std::uint8_t, 16> &id) {
    return std::string(reinterpret_cast<const char *>(id.data()), id.size());
}

std::string metadata_key(const ski::ipc::CodeId &id) {
    return metadata_key(id.bytes);
}

std::vector<std::uint8_t> bytecode_ir_upvalue_use(const ski::bc::BytecodeIr &bytecode_ir) {
    std::vector<std::uint8_t> used(bytecode_ir.upvalues.size(), 0);
    std::unordered_map<std::string, std::size_t> by_name;
    for (std::size_t i = 0; i < bytecode_ir.upvalues.size(); ++i)
        by_name.emplace(bytecode_ir.upvalues[i], i);
    auto note_name = [&](const std::string &name) {
        auto it = by_name.find(name);
        if (it != by_name.end())
            used[it->second] = 1;
    };
    for (const ski::bc::Instr &ins : bytecode_ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        switch (op) {
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue:
            case ski::bc::Op::IncDecUpvalue:
                if (ins.b < used.size())
                    used[ins.b] = 1;
                break;
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < bytecode_ir.consts.size() &&
                    bytecode_ir.consts[ins.b].kind ==
                        ski::bc::ConstantKind::Name)
                    note_name(bytecode_ir.consts[ins.b].name);
                break;
            default:
                break;
        }
    }
    for (const ski::bc::Constant &constant : bytecode_ir.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        std::vector<std::string> nested;
        ski_vm_collect_nested_upvalue_names(constant.function, nested);
        for (const std::string &name : nested)
            note_name(name);
    }
    for (const ski::bc::IndexDesc &index : bytecode_ir.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < used.size())
            used[index.base_index] = 1;
        else if (index.base_kind == ski::bc::IndexBaseKind::Name)
            note_name(index.base_name);
    }
    return used;
}

std::vector<std::string> bytecode_ir_global_use(const ski::bc::BytecodeIr &bytecode_ir) {
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    auto is_upvalue = [&](const std::string &name) {
        for (const std::string &upvalue : bytecode_ir.upvalues)
            if (upvalue == name)
                return true;
        return false;
    };
    auto note = [&](const std::string &name) {
        if (name.empty() || name == "std" || is_upvalue(name))
            return;
        if (seen.insert(name).second)
            names.push_back(name);
    };
    for (const ski::bc::Instr &ins : bytecode_ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        switch (op) {
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::IncDecGlobal:
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
                if (ins.b < bytecode_ir.consts.size() &&
                    bytecode_ir.consts[ins.b].kind ==
                        ski::bc::ConstantKind::Name)
                    note(bytecode_ir.consts[ins.b].name);
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : bytecode_ir.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Global)
            note(index.base_name);
    }
    return names;
}

} // namespace

const native_module_builder::function_identity &
native_module_builder::ensure_function_identity(const function_code &code,
                                                const ski::bc::BytecodeIr *body) {
    const std::uint64_t generation = code.identity_cache.generation.load(
        std::memory_order_acquire);
    auto found = function_identities_.find(&code);
    if (found != function_identities_.end() &&
        found->second.generation == generation &&
        (!body || found->second.has_code_id))
        return found->second;
    function_identity entry;
    if (found != function_identities_.end())
        entry = found->second;
    capture_function_layout(code, entry.layout);
    if (body) {
        ski::ipc::CodeId id;
        if (function_code_identity(code, *body, id))
            entry.code_id = id;
        else
            entry.code_id = ski::ipc::code_id_from_proto(*body, entry.layout);
        entry.has_code_id = true;
    }
    entry.generation = generation;
    auto inserted =
        function_identities_.insert_or_assign(&code, std::move(entry));
    return inserted.first->second;
}

void native_module_builder::note_function_code(
    const std::shared_ptr<function_code> &code) {
    if (!code)
        return;
    const ski::bc::BytecodeIrPtr body = ski_vm_cached_code_proto(code);
    if (!body)
        return;
    const function_identity &identity =
        ensure_function_identity(*code, body.get());
    const ski::ipc::ProtoLayout &layout = identity.layout;
    const ski::ipc::CodeId &id = identity.code_id;
    collect_metadata(*body, &id);
    function_meta meta;
    meta.upvalue_slots = layout.upvalue_slots;
    meta.upvalue_used = bytecode_ir_upvalue_use(*body);
    meta.global_names = bytecode_ir_global_use(*body);
    const std::vector<ski::bc::BytecodeIrPtr> defaults =
        ski_vm_default_protos(code.get());
    meta.default_present = layout.default_present;
    meta.default_ids.assign(layout.default_ids.size(), {});
    for (std::size_t i = 0; i < defaults.size(); ++i) {
        if (!defaults[i])
            continue;
        collect_metadata(*defaults[i]);
        if (i < layout.default_ids.size())
            meta.default_ids[i] = layout.default_ids[i].bytes;
    }
    ski::bc::BytecodeIrPtr pattern;
    std::vector<std::uint32_t> roots;
    if (ski_vm_cached_param_pattern_proto(code.get(), pattern, roots)) {
        if (pattern) {
            collect_metadata(*pattern);
            meta.has_pattern = true;
            meta.pattern_id = layout.pattern_id.bytes;
            meta.pattern_roots = layout.pattern_roots;
        }
    }
    function_meta_[metadata_key(id)] = std::move(meta);
}

void native_module_builder::collect_metadata(
    const ski::bc::BytecodeIr &bytecode_ir, const ski::ipc::CodeId *identity) {
    const ski::ipc::CodeId id =
        identity ? *identity : ski::ipc::code_id_from_proto(bytecode_ir);
    const std::string key = metadata_key(id);
    if (!metadata_protos_.count(key)) {
        metadata_protos_[key] = std::make_shared<ski::bc::BytecodeIr>(bytecode_ir);
    }
    if (!scanned_metadata_.insert(key).second)
        return;
    for (const ski::bc::PatternDesc &pattern : bytecode_ir.patterns) {
        if (pattern.literal_expr)
            collect_metadata(*pattern.literal_expr);
    }
    for (const std::shared_ptr<const ski::bc::BytecodeIr> &defer :
         bytecode_ir.defer_protos) {
        if (defer)
            collect_metadata(*defer);
    }
    for (const ski::bc::PackageDesc &package : bytecode_ir.packages) {
        if (package.body)
            collect_metadata(*package.body);
    }
    for (const ski::bc::Constant &constant : bytecode_ir.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function)
            note_function_code(constant.function);
    }
    for (const ski::bc::StructDeclMeta &decl : bytecode_ir.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields)
            note_function_code(field.default_code);
    }
    for (const ski::bc::EnumDeclMeta &decl : bytecode_ir.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields)
                note_function_code(field.default_code);
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : bytecode_ir.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods)
            note_function_code(method.code);
    }
    for (const ski::bc::ImplDeclMeta &decl : bytecode_ir.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods)
            note_function_code(method.code);
    }
}

bool native_module_builder::add(const ski::bc::BytecodeIr &bytecode_ir,
                                std::uint64_t &hash, std::string &error) {
    return add_impl(bytecode_ir, nullptr, nullptr, hash, error);
}

bool native_module_builder::add_function(const function_code &code,
                                         const ski::bc::BytecodeIr &bytecode_ir,
                                         std::uint64_t &hash,
                                         std::string &error) {
    const function_identity &identity =
        ensure_function_identity(code, &bytecode_ir);
    return add_impl(bytecode_ir, &identity.layout, &identity.code_id, hash,
                    error);
}

bool native_module_builder::add_impl(
    const ski::bc::BytecodeIr &bytecode_ir, const ski::ipc::ProtoLayout *layout,
    const ski::ipc::CodeId *identity_override, std::uint64_t &hash,
    std::string &error) {
    hash = bytecode_ir_fingerprint(bytecode_ir);
    const ski::ipc::CodeId identity =
        identity_override
            ? *identity_override
            : (layout ? ski::ipc::code_id_from_proto(bytecode_ir, *layout)
                      : ski::ipc::code_id_from_proto(bytecode_ir));
    collect_metadata(bytecode_ir, &identity);
    for (const entry &existing : entries_) {
        if (existing.code_id == identity.bytes)
            return true;
    }
    entry item;
    item.hash = hash;
    item.code_id = identity.bytes;
    item.symbol = "ski_native_" + std::to_string(entries_.size());
    item.name = bytecode_ir.name.empty() ? item.symbol : bytecode_ir.name;
    std::string function;
    if (!lower_function(bytecode_ir, item.symbol, function, error,
                        &item.scalar_abi))
        return false;
    functions_ += function;
    functions_ += '\n';
    entries_.push_back(std::move(item));
    return true;
}

std::string native_module_builder::text() {
    std::vector<std::pair<std::string, std::string>> metadata_blobs;
    metadata_blobs.reserve(metadata_protos_.size());
    ski::bc::codec::bytecode_ir_codec_hooks hooks;
    hooks.write_value =
        [](ski::transfer_codec::writer &out, const struct value_t *value,
           int depth, std::string &error) {
            return ski::transfer_codec::write_value(out, value, depth, error);
        };
    hooks.write_type =
        [](ski::transfer_codec::writer &out,
           const struct type_constraint *type) {
            return ski::transfer_codec::write_type(out, type);
        };
    hooks.write_function =
        [this](ski::transfer_codec::writer &out,
               const std::shared_ptr<function_code> &code, const char *,
               std::string &error) {
            if (!code) {
                out.u8(0);
                return true;
            }
            const ski::bc::BytecodeIrPtr body = ski_vm_cached_code_proto(code);
            if (!body) {
                out.u8(0);
                return true;
            }
            const function_identity &identity =
                ensure_function_identity(*code, body.get());
            const ski::ipc::CodeId &id = identity.code_id;
            out.u8(1);
            out.data.append(
                reinterpret_cast<const char *>(id.bytes.data()),
                id.bytes.size());
            (void)error;
            return true;
        };
    hooks.is_declaration_function =
        [](const ski::bc::BytecodeIr &, const function_code *) { return false; };
    hooks.write_proto_ref =
        [](ski::transfer_codec::writer &out, const ski::bc::BytecodeIr &bytecode_ir,
           std::string &) {
            const ski::ipc::CodeId id = ski::ipc::code_id_from_proto(bytecode_ir);
            out.data.append(
                reinterpret_cast<const char *>(id.bytes.data()),
                id.bytes.size());
            return true;
        };
    for (const auto &item : metadata_protos_) {
        ski::transfer_codec::writer blob;
        std::string error;
        if (!ski::bc::codec::write_bytecode_ir_metadata(blob, *item.second,
                                                  hooks, error))
            return std::string();
        metadata_blobs.emplace_back(item.first, std::move(blob.data));
    }

    std::map<std::string, ski::ipc::TypeDesc> manifest_types;
    auto manifest_type_key = [](const std::string &source,
                                const std::string &name) {
        return source + '\x1f' + name;
    };
    auto function_code_id = [this](const std::shared_ptr<function_code> &code,
                                   ski::ipc::CodeId &id) {
        if (!code)
            return false;
        const ski::bc::BytecodeIrPtr body = ski_vm_cached_code_proto(code);
        if (!body)
            return false;
        id = ensure_function_identity(*code, body.get()).code_id;
        return true;
    };
    auto make_manifest_field =
        [&](const ski::bc::DeclFieldMeta &field) {
            ski::ipc::TypeFieldDesc wire;
            wire.name = field.name;
            type_constraint *copy = new_type_constraint(TYPE_ANY);
            *copy = copy_type_constraint(&field.type);
            wire.type = ski::transfer_codec::make_owned_type(copy);
            wire.implicit_default = field.implicit_default;
            wire.type_omitted = field.type_omitted;
            wire.has_default =
                field.default_code != nullptr ||
                (field.implicit_default &&
                 type_constraint_has_default(&field.type));
            ski::ipc::CodeId default_id;
            if (function_code_id(field.default_code, default_id)) {
                wire.has_default_function = true;
                wire.default_function.code.code_id = default_id;
            }
            return wire;
        };
    for (const auto &item : metadata_protos_) {
        const ski::bc::BytecodeIr &bytecode_ir = *item.second;
        for (const ski::bc::StructDeclMeta &decl : bytecode_ir.struct_decls) {
            const std::string key =
                manifest_type_key(decl.source, decl.name);
            if (manifest_types.count(key))
                continue;
            ski::ipc::TypeDesc type;
            type.kind = ski::ipc::TypeDescKind::InlineStruct;
            type.is_enum = false;
            type.source = decl.source;
            type.package = bytecode_ir.package;
            type.module = decl.module;
            type.name = decl.name;
            type.exported = decl.exported;
            type.generic_params = decl.generic_params;
            type.generic_defaults = decl.generic_defaults;
            type.generic_constraints = decl.generic_constraints;
            for (const ski::bc::DeclFieldMeta &field : decl.fields)
                type.fields.push_back(make_manifest_field(field));
            manifest_types.emplace(key, std::move(type));
        }
        for (const ski::bc::EnumDeclMeta &decl : bytecode_ir.enum_decls) {
            const std::string key =
                manifest_type_key(decl.source, decl.name);
            if (manifest_types.count(key))
                continue;
            ski::ipc::TypeDesc type;
            type.kind = ski::ipc::TypeDescKind::InlineEnum;
            type.is_enum = true;
            type.source = decl.source;
            type.package = bytecode_ir.package;
            type.module = decl.module;
            type.name = decl.name;
            type.exported = decl.exported;
            type.generic_params = decl.generic_params;
            type.generic_defaults = decl.generic_defaults;
            type.generic_constraints = decl.generic_constraints;
            for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
                ski::ipc::TypeVariantDesc wire_variant;
                wire_variant.name = variant.name;
                for (const ski::bc::DeclFieldMeta &field : variant.fields)
                    wire_variant.fields.push_back(
                        make_manifest_field(field));
                type.variants.push_back(std::move(wire_variant));
            }
            manifest_types.emplace(key, std::move(type));
        }
    }
    for (const auto &item : metadata_protos_) {
        const ski::bc::BytecodeIr &bytecode_ir = *item.second;
        for (const ski::bc::ImplDeclMeta &decl : bytecode_ir.impl_decls) {
            ski::ipc::TypeDesc *target = nullptr;
            auto exact = manifest_types.find(
                manifest_type_key(decl.source, decl.type_name));
            if (exact != manifest_types.end()) {
                target = &exact->second;
            } else {
                for (auto &candidate : manifest_types) {
                    if (candidate.second.package == bytecode_ir.package &&
                        candidate.second.name == decl.type_name) {
                        if (target) {
                            target = nullptr;
                            break;
                        }
                        target = &candidate.second;
                    }
                }
            }
            if (!target)
                continue;
            for (const ski::bc::DeclMethodMeta &method : decl.methods) {
                ski::ipc::CodeId code_id;
                if (!function_code_id(method.code, code_id))
                    continue;
                bool replaced = false;
                for (ski::ipc::TypeMethodDesc &existing :
                     target->methods) {
                    if (existing.name != method.name)
                        continue;
                    existing.function.code.code_id = code_id;
                    existing.function.code.provider_index = 0;
                    replaced = true;
                    break;
                }
                if (replaced)
                    continue;
                ski::ipc::TypeMethodDesc wire;
                wire.name = method.name;
                wire.function.code.code_id = code_id;
                target->methods.push_back(std::move(wire));
            }
        }
    }
    for (auto &item : manifest_types)
        item.second.type_id = ski::ipc::type_id_from_desc(item.second);

    ski::transfer_codec::writer manifest;
    manifest.data.append("SKAM", 4);
    manifest.u32(4u); /* manifest version */
    manifest.u32(static_cast<std::uint32_t>(kSkiAotHelpersVersion));
    manifest.u32(static_cast<std::uint32_t>(kSkiAotEntryTableVersion));
    manifest.u32(static_cast<std::uint32_t>(entries_.size()));
    for (const entry &item : entries_) {
        manifest.data.append(
            reinterpret_cast<const char *>(item.code_id.data()),
            item.code_id.size());
        manifest.u64(item.hash);
        manifest.str(item.name);
    }
    manifest.u32(static_cast<std::uint32_t>(metadata_blobs.size()));
    for (const auto &item : metadata_blobs) {
        manifest.data.append(item.first.data(), item.first.size());
        manifest.u32(static_cast<std::uint32_t>(item.second.size()));
        manifest.data.append(item.second);
    }
    manifest.u32(static_cast<std::uint32_t>(function_meta_.size()));
    for (const auto &item : function_meta_) {
        manifest.data.append(item.first.data(), item.first.size());
        manifest.u32(
            static_cast<std::uint32_t>(item.second.upvalue_slots.size()));
        for (std::uint32_t slot : item.second.upvalue_slots)
            manifest.u32(slot);
        manifest.u32(
            static_cast<std::uint32_t>(item.second.default_present.size()));
        for (std::size_t i = 0; i < item.second.default_present.size(); ++i) {
            manifest.u8(item.second.default_present[i]);
            if (item.second.default_present[i])
                manifest.data.append(
                    reinterpret_cast<const char *>(
                        item.second.default_ids[i].data()),
                    item.second.default_ids[i].size());
        }
        manifest.u8(item.second.has_pattern ? 1 : 0);
        if (item.second.has_pattern)
            manifest.data.append(
                reinterpret_cast<const char *>(
                    item.second.pattern_id.data()),
                item.second.pattern_id.size());
        manifest.u32(
            static_cast<std::uint32_t>(item.second.pattern_roots.size()));
        for (std::uint32_t root : item.second.pattern_roots)
            manifest.u32(root);
        manifest.u32(
            static_cast<std::uint32_t>(item.second.upvalue_used.size()));
        for (std::uint8_t used : item.second.upvalue_used)
            manifest.u8(used);
        manifest.u32(
            static_cast<std::uint32_t>(item.second.global_names.size()));
        for (const std::string &name : item.second.global_names)
            manifest.str(name);
    }
    manifest.u32(static_cast<std::uint32_t>(manifest_types.size()));
    for (const auto &item : manifest_types) {
        const ski::ipc::TypeDesc &type = item.second;
        manifest.data.append(
            reinterpret_cast<const char *>(type.type_id.bytes.data()),
            type.type_id.bytes.size());
        manifest.u8(type.is_enum ? 1 : 0);
        manifest.str(type.source);
        manifest.str(type.package);
        manifest.str(type.module);
        manifest.str(type.name);
        manifest.u8(type.exported ? 1 : 0);
        for (const std::vector<std::string> *list :
             {&type.generic_params, &type.generic_defaults,
              &type.generic_constraints}) {
            manifest.u32(static_cast<std::uint32_t>(list->size()));
            for (const std::string &value : *list)
                manifest.str(value);
        }
        auto write_fields =
            [&](const std::vector<ski::ipc::TypeFieldDesc> &fields) {
                manifest.u32(
                    static_cast<std::uint32_t>(fields.size()));
                for (const ski::ipc::TypeFieldDesc &field : fields) {
                    manifest.str(field.name);
                    ski::transfer_codec::write_type(manifest,
                                                    field.type.get());
                    std::uint8_t flags = 0;
                    if (field.has_default)
                        flags |= 1u << 0;
                    if (field.implicit_default)
                        flags |= 1u << 1;
                    if (field.type_omitted)
                        flags |= 1u << 2;
                    if (field.has_default_function)
                        flags |= 1u << 3;
                    manifest.u8(flags);
                    if (field.has_default_function) {
                        const auto &id =
                            field.default_function.code.code_id;
                        manifest.data.append(
                            reinterpret_cast<const char *>(
                                id.bytes.data()),
                            id.bytes.size());
                    }
                }
            };
        write_fields(type.fields);
        manifest.u32(
            static_cast<std::uint32_t>(type.variants.size()));
        for (const ski::ipc::TypeVariantDesc &variant :
             type.variants) {
            manifest.str(variant.name);
            write_fields(variant.fields);
        }
        std::vector<const ski::ipc::TypeMethodDesc *> methods;
        methods.reserve(type.methods.size());
        for (const ski::ipc::TypeMethodDesc &method : type.methods)
            methods.push_back(&method);
        std::sort(methods.begin(), methods.end(),
                  [](const ski::ipc::TypeMethodDesc *left,
                     const ski::ipc::TypeMethodDesc *right) {
                      return left->name < right->name;
                  });
        manifest.u32(static_cast<std::uint32_t>(methods.size()));
        for (const ski::ipc::TypeMethodDesc *method : methods) {
            manifest.str(method->name);
            const auto &id = method->function.code.code_id;
            manifest.data.append(
                reinterpret_cast<const char *>(id.bytes.data()),
                id.bytes.size());
        }
    }

    std::string llvm_ir;
    llvm_ir += "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n";
    llvm_ir += "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n";
    llvm_ir += "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n";
    llvm_ir += "%aot_entry = type { i64, ptr, ptr, ptr, i64, i64 }\n";
    llvm_ir += "%aot_table = type { i64, i64, ptr }\n";
    llvm_ir += "%aot_manifest = type { i64, ptr, i64 }\n";
    if (!manifest.data.empty()) {
        llvm_ir += "@ski_aot_manifest_data = private constant [" +
              std::to_string(manifest.data.size()) + " x i8] c\"" +
              llvm_string_literal(manifest.data) + "\"\n";
    }
    llvm_ir += "@ski_aot_manifest = global %aot_manifest { i64 1, ptr ";
    llvm_ir += manifest.data.empty() ? "null" : "@ski_aot_manifest_data";
    llvm_ir += ", i64 " + std::to_string(manifest.data.size()) + " }\n";
    llvm_ir += functions_;
    if (entries_.empty()) {
        llvm_ir += "@ski_aot_entry_table = global %aot_table "
              "{ i64 3, i64 0, ptr null }\n";
        return llvm_ir;
    }
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        llvm_ir += "@ski_native_" + std::to_string(i) +
              "_name = private unnamed_addr constant [" +
              std::to_string(entries_[i].name.size() + 1) + " x i8] c\"" +
              llvm_string_literal(entries_[i].name) + "\\00\"\n";
    }
    llvm_ir += "@ski_native_entries = global [" +
          std::to_string(entries_.size()) + " x %aot_entry] [";
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        std::uint64_t low = 0;
        std::uint64_t high = 0;
        for (int byte = 0; byte < 8; ++byte) {
            low |= static_cast<std::uint64_t>(entries_[i].code_id[(size_t)byte])
                   << (8 * byte);
            high |= static_cast<std::uint64_t>(
                        entries_[i].code_id[8 + (size_t)byte])
                    << (8 * byte);
        }
        llvm_ir += std::string(i == 0 ? "" : ", ") + "%aot_entry { i64 " +
              std::to_string(entries_[i].hash) + ", ptr @ski_native_" +
              std::to_string(i) + "_name, ptr @" + entries_[i].symbol +
              ", ptr ";
        if (entries_[i].scalar_abi.empty())
            llvm_ir += "null";
        else
            llvm_ir += "@" + entries_[i].scalar_abi;
        llvm_ir += ", i64 " + std::to_string(low) + ", i64 " +
              std::to_string(high) + " }";
    }
    llvm_ir += "]\n";
    llvm_ir += "@ski_aot_entry_table = global %aot_table { i64 3, i64 " +
          std::to_string(entries_.size()) + ", ptr @ski_native_entries }\n";
    return llvm_ir;
}

} // namespace aot
} // namespace ski
