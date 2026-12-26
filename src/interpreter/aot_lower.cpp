#include "aot_lower.h"

#include "aot_scalar_lower.h"
#include "ipc_native_protocol.h"
#include "native_provider.h"
#include "proto_codec.h"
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

bool lower_function_generic(const ski::bc::Proto &proto,
                            const std::string &symbol,
                            std::string &function_out, std::string &error) {
    function_out.clear();
    error.clear();

    /* Every branch target, plus the fall-through edge of a conditional. */
    std::unordered_set<std::uint32_t> targets;
    for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
        const ski::bc::Op op = (ski::bc::Op)proto.code[pc].op;
        if (is_branch(op)) {
            targets.insert(proto.code[pc].b);
            targets.insert((std::uint32_t)pc + 1);
        } else if (op == ski::bc::Op::Jump) {
            targets.insert(proto.code[pc].b);
        } else if (op == ski::bc::Op::IterNext) {
            targets.insert(proto.code[pc].b);
            targets.insert((std::uint32_t)pc + 1);
        } else if (op == ski::bc::Op::PushFailHandler ||
                   op == ski::bc::Op::PushRecoverHandler) {
            targets.insert(proto.code[pc].b);
        }
    }

    /* The VM exposes a variadic function's rest parameter as one more
     * parameter than the fixed list recorded in the Proto. */
    const std::size_t nparams =
        (std::size_t)proto.nparams + (proto.variadic ? 1 : 0);
    const std::size_t slot_count =
        proto.slots.size() > (std::size_t)proto.nlocals
            ? proto.slots.size()
            : (std::size_t)proto.nlocals;
    const std::size_t root_capacity =
        (std::size_t)proto.max_stack * 2 + 64;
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
    prologue += "  %frame = call ptr %frame_new(ptr %args, i64 " +
                std::to_string(nparams) + ", i64 " +
                std::to_string(slot_count) + ")\n";

    const std::size_t iter_count = proto.iters.size();
    /* Slot-backed frames do not need runtime block scopes unless names,
     * defers, handlers, patterns, or iterators can observe them. */
    const bool elide_block_scopes =
        !proto.uses_block_scope_names && !proto.uses_defers &&
        !proto.uses_handlers && proto.param_patterns.empty() &&
        proto.patterns.empty() && proto.iters.empty();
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
    auto materialize_constant = [&](std::uint32_t index,
                                    std::string &reg) -> bool {
        if (index >= proto.consts.size())
            return false;
        const ski::bc::Constant &constant = proto.consts[index];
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
        for (const ski::bc::Instr &instruction : proto.code) {
            const ski::bc::Op op = (ski::bc::Op)instruction.op;
            if (op != ski::bc::Op::LoadConst &&
                op != ski::bc::Op::BinarySlotConst)
                continue;
            if (instruction.b < proto.consts.size() &&
                proto.consts[instruction.b].kind ==
                    ski::bc::ConstantKind::Value &&
                proto.consts[instruction.b].value)
                used_constants.push_back(instruction.b);
        }
        for (const ski::bc::IndexDesc &desc : proto.index_ops) {
            if (desc.const_key >= proto.consts.size() ||
                proto.consts[desc.const_key].kind !=
                    ski::bc::ConstantKind::Value ||
                !proto.consts[desc.const_key].value)
                continue;
            const struct value_t *value =
                proto.consts[desc.const_key].value.get();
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

    struct fused_operand_desc {
        int kind = 0; /* 0 slot, 1 param, 2 const */
        std::uint32_t index = 0;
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
                if (operand.index >= proto.consts.size())
                    return 0;
                const struct value_t *value =
                    proto.consts[operand.index].value.get();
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
                if (operand.index >= proto.slots.size())
                    return 0;
                const struct type_constraint &type =
                    proto.slots[operand.index].type;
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
        for (std::size_t pc = 0; pc + 2 < proto.code.size(); ++pc) {
            fused_operand_desc lhs;
            fused_operand_desc rhs;
            if (!fusable_load(proto.code[pc], lhs) ||
                !fusable_load(proto.code[pc + 1], rhs))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const ski::bc::Instr &cmp = proto.code[pc + 2];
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
        for (std::size_t pc = 0; pc + 2 < proto.code.size(); ++pc) {
            fused_operand_desc base;
            fused_operand_desc key;
            if (!fusable_load(proto.code[pc], base) ||
                !fusable_load(proto.code[pc + 1], key))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const ski::bc::Op index_op =
                (ski::bc::Op)proto.code[pc + 2].op;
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
        for (std::size_t pc = 0; pc + 2 < proto.code.size(); ++pc) {
            fused_operand_desc lhs;
            fused_operand_desc rhs;
            if (!fusable_load(proto.code[pc], lhs) ||
                !fusable_load(proto.code[pc + 1], rhs))
                continue;
            if (targets.count((std::uint32_t)(pc + 1)) ||
                targets.count((std::uint32_t)(pc + 2)))
                continue;
            const char *op_char =
                binary_char((ski::bc::Op)proto.code[pc + 2].op);
            if (!op_char)
                continue;
            fused_binary_desc desc;
            desc.lhs = lhs;
            desc.rhs = rhs;
            desc.op_char = (int)(unsigned char)*op_char;
            desc.binary_pc = (std::uint32_t)(pc + 2);
            fused_binaries.emplace((std::uint32_t)pc, desc);
        }
        for (std::size_t pc = 0; pc + 1 < proto.code.size(); ++pc) {
            if (targets.count((std::uint32_t)(pc + 1)))
                continue;
            const ski::bc::Instr &field_ins = proto.code[pc + 1];
            if ((ski::bc::Op)field_ins.op != ski::bc::Op::GetFieldName)
                continue;
            if (field_ins.b >= proto.consts.size() ||
                proto.consts[field_ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                continue;
            fused_operand_desc base;
            if (!fusable_load(proto.code[pc], base))
                continue;
            fused_field_desc desc;
            desc.base = base;
            desc.field_pc = (std::uint32_t)(pc + 1);
            desc.name_index = field_ins.b;
            desc.hint = (long long)field_ins.a;
            fused_fields.emplace((std::uint32_t)pc, desc);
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
    };
    std::vector<boxed_direct_site> boxed_direct_sites;
    std::unordered_map<std::uint32_t, std::uint32_t> boxed_direct_by_load;
    std::unordered_map<std::uint32_t, std::uint32_t> boxed_direct_by_call;
    const bool has_stack_depth =
        proto.stack_depth.size() == proto.code.size();
    auto boxed_direct_stack_ok =
        [&](std::uint32_t load_pc, std::uint32_t call_pc,
            std::uint32_t argc) -> bool {
        if (!has_stack_depth || load_pc >= proto.code.size() ||
            call_pc >= proto.code.size())
            return false;
        const int base = proto.stack_depth[load_pc];
        if (base < 0 ||
            proto.stack_depth[call_pc] !=
                base + 1 + (int)argc)
            return false;
        for (std::uint32_t j = load_pc + 1; j < call_pc; ++j) {
            const ski::bc::Op jop =
                (ski::bc::Op)proto.code[j].op;
            if (jop == ski::bc::Op::Pop || jop == ski::bc::Op::Dup ||
                jop == ski::bc::Op::Swap)
                return false;
            if (proto.stack_depth[j] < base + 1 ||
                proto.stack_depth[j + 1] < base + 2)
                return false;
        }
        return true;
    };
    if (has_stack_depth) {
        std::vector<std::uint32_t> pending_loads;
        for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
            const ski::bc::Instr &ins = proto.code[pc];
            const ski::bc::Op op = (ski::bc::Op)ins.op;
            if ((op == ski::bc::Op::LoadGlobal ||
                 op == ski::bc::Op::LoadName) &&
                (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0) {
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0 &&
                    ins.b < proto.consts.size())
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
            if (ins.a >= proto.call_descs.size() ||
                !proto.call_descs[ins.a].scalar_direct)
                continue;
            if ((ins.flags & (1u | 4u | 8u)) != 0)
                continue;
            if (targets.count((std::uint32_t)pc))
                continue;
            const ski::bc::Instr &load_ins = proto.code[load_pc];
            const ski::bc::Op load_op =
                (ski::bc::Op)load_ins.op;
            if ((load_op != ski::bc::Op::LoadGlobal &&
                 load_op != ski::bc::Op::LoadName) ||
                load_ins.b >= proto.consts.size() ||
                proto.consts[load_ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                continue;
            bool safe = true;
            for (std::size_t j = load_pc + 1; j < pc; ++j) {
                if (targets.count((std::uint32_t)j)) {
                    safe = false;
                    break;
                }
                switch ((ski::bc::Op)proto.code[j].op) {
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
            const std::uint32_t site_index =
                (std::uint32_t)boxed_direct_sites.size();
            boxed_direct_sites.push_back(site);
            boxed_direct_by_load.emplace(load_pc, site_index);
            boxed_direct_by_call.emplace((std::uint32_t)pc, site_index);
        }
    }

    if (has_stack_depth) {
        for (std::size_t load_pc = 0; load_pc < proto.code.size();
             ++load_pc) {
            if (boxed_direct_by_load.count((std::uint32_t)load_pc))
                continue;
            const ski::bc::Instr &load_ins = proto.code[load_pc];
            const ski::bc::Op load_op =
                (ski::bc::Op)load_ins.op;
            if (load_op != ski::bc::Op::LoadSlot &&
                load_op != ski::bc::Op::LoadParam)
                continue;
            const int base_depth = proto.stack_depth[load_pc];
            if (base_depth < 0)
                continue;
            for (std::size_t pc = load_pc + 1;
                 pc < proto.code.size(); ++pc) {
                const int height = proto.stack_depth[pc];
                if (height < 0)
                    break;
                if (targets.count((std::uint32_t)pc))
                    break;
                const ski::bc::Instr &ins = proto.code[pc];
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
                        boxed_direct_site site;
                        site.load_pc = (std::uint32_t)load_pc;
                        site.call_pc = (std::uint32_t)pc;
                        site.argc = argc;
                        site.frame_load = true;
                        site.frame_kind =
                            load_op == ski::bc::Op::LoadSlot ? 0 : 1;
                        site.frame_index = load_ins.b;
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
                if (pc + 1 >= proto.code.size() ||
                    proto.stack_depth[pc + 1] < base_depth + 2)
                    break;
            }
        frame_site_next_load:;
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
            body += "  ret ptr null\n";
            reachable = false;
        }
        handler_states = saved_handlers;
        body += "Lokchk" + id + ":\n";
        current_block = "Lokchk" + id;
        reachable = true;
        return true;
    };
    auto emit_safepoint = [&]() -> bool {
        const std::string id = std::to_string(next++);
        const std::string status = "%sf" + id;
        const std::string failed = "%sf_fail" + id;
        const std::string fail_block = "Lsf_fail" + id;
        const std::string ok_block = "Lsf_ok" + id;
        body += "  " + status + " = call i64 %gc_safepoint()\n";
        body += "  " + failed + " = icmp ne i64 " + status + ", 0\n";
        body += "  br i1 " + failed + ", label %" + fail_block +
                ", label %" + ok_block + "\n";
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
    if (proto.param_patterns_bound && !proto.param_patterns.empty()) {
        for (std::size_t i = 0; i < proto.param_patterns.size(); ++i) {
            const std::uint32_t root = proto.param_patterns[i];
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

    int emitted_loc_line = -1;
    int emitted_loc_column = -1;
    std::size_t skip_until_pc = 0;
    auto next_is_popped = [&](std::size_t pc) {
        return pc + 1 < proto.code.size() &&
               static_cast<ski::bc::Op>(proto.code[pc + 1].op) ==
                   ski::bc::Op::Pop &&
               !targets.count(static_cast<std::uint32_t>(pc + 1));
    };
    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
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
                const std::string raw = "%v" + std::to_string(next++);
                body += "  " + raw +
                        " = call ptr %frame_param(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ")\n";
                const std::string value = "%v" + std::to_string(next++);
                body += "  " + value + " = call ptr %dup_value(ptr " + raw +
                        ")\n";
                stack.push_back({value, true});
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "constant index out of range"); return -1; }
                const ski::bc::Constant &constant =
                    proto.consts[instruction.b];
                auto cached = cached_constants.find(instruction.b);
                if (cached != cached_constants.end()) {
                    stack.push_back({cached->second, false});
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
                stack.push_back(
                    {reg, !constant_is_singleton(constant)});
                break;
            }
            case ski::bc::Op::LoadNull: {
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %null_value()\n";
                stack.push_back({reg, false});
                break;
            }
            case ski::bc::Op::Dup: {
                if (stack.empty())
                    { fail(error, "dup on an empty stack"); return -1; }
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %dup_value(ptr " +
                        stack.back().reg + ")\n";
                stack.push_back({reg, true});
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
                stack.push_back({reg, true});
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
                stack.push_back({reg, true});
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
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %binary_op(i64 " +
                        std::to_string((int)source_op) + ", ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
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
                const std::string cmp = "%cmp" + std::to_string(next++);
                const int compare_op = instruction.flags & 0x7f;
                body += "  " + cmp + " = call i64 %compare_values(i64 " +
                        std::to_string(compare_op) + ", ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            ")\n";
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
                const std::string raw = "%v" + std::to_string(next++);
                body += "  " + raw +
                        " = call ptr %frame_slot(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ")\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %dup_value(ptr " + raw +
                        ")\n";
                stack.push_back({reg, true});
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
                const bool discard = next_is_popped(pc);
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %" +
                        (discard ? "slot_store_discard" : "slot_store") +
                        "(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ", ptr " + stored +
                        ", i64 " +
                        (op == ski::bc::Op::DefineSlot ? "1" : "0") +
                        ", i64 " +
                        ((instruction.flags & ski::bc::kInstrFlagStoreExact)
                             ? "1"
                             : "0") +
                        ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (discard) {
                    skip_until_pc = pc + 2;
                } else {
                    stack.push_back({reg, true});
                }
                break;
            }
            case ski::bc::Op::ClearSlot: {
                if (slot_count == 0 || instruction.b >= slot_count)
                    { fail(error, "slot index out of range"); return -1; }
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
                stack.push_back({reg, true});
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
                const std::string cmp = "%cmp" + std::to_string(next++);
                body += "  " + cmp + " = call i64 %compare_values(i64 " +
                        std::to_string(compare_op) + ", ptr " + lhs.reg +
                        ", ptr " + rhs.reg + ")\n";
                if (rhs.owned)
                    body += "  call void %release_value(ptr " + rhs.reg +
                            ")\n";
                if (lhs.owned)
                    body += "  call void %release_value(ptr " + lhs.reg +
                            ")\n";
                const std::string bit = "%cmpb" + std::to_string(next++);
                body += "  " + bit + " = icmp " + predicate + " i64 " + cmp +
                        ", 0\n";
                const std::string wide = "%cmpi" + std::to_string(next++);
                body += "  " + wide + " = zext i1 " + bit + " to i64\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %make_bool(i64 " + wide +
                        ")\n";
                stack.push_back({reg, true});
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
                std::vector<std::string> call_roots;
                call_roots.reserve(argc + 1);
                if (!boxed_direct_call)
                    call_roots.push_back(callee.reg);
                for (const stack_item &item : call_args)
                    call_roots.push_back(item.reg);
                if ((instruction.flags & (1 | 4)) != 0) {
                    const std::string reg = "%v" + std::to_string(next++);
                    const bool rooted = emit_root_push(call_roots);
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
                const bool rooted = emit_root_push(call_roots);
                if (boxed_direct_call && argc == 0) {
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
                            ", ptr %error_slot)\n";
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                const std::string &name = proto.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %load_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::StoreName:
            case ski::bc::Op::StoreGlobal: {
                if (instruction.b >= proto.consts.size())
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
                    proto.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %store_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ", ptr " +
                        value.reg + ")\n";
                if (!emit_value_failure_check(reg))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::CompoundGlobal: {
                if (instruction.b >= proto.consts.size())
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
                    proto.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const std::string old = "%v" + std::to_string(next++);
                body += "  " + old + " = call ptr %load_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ")\n";
                const int source_op =
                    (int)(instruction.flags &
                          ~ski::bc::kInstrFlagBinaryAssign);
                const std::string computed = "%v" + std::to_string(next++);
                body += "  " + computed + " = call ptr %binary_op(i64 " +
                        std::to_string(source_op) + ", ptr " + old + ", ptr " +
                        value.reg + ")\n";
                body += "  call void %release_value(ptr " + old + ")\n";
                body += "  call void %release_value(ptr " + value.reg +
                        ")\n";
                const std::string reg = "%v" + std::to_string(next++);
                body += "  " + reg + " = call ptr %store_global_named(i64 " +
                        std::to_string(instruction.a) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ", ptr " +
                        computed + ")\n";
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::IncDecName:
            case ski::bc::Op::IncDecGlobal: {
                if (instruction.b >= proto.consts.size())
                    { fail(error, "global name index out of range"); return -1; }
                const std::string &name =
                    proto.consts[instruction.b].name;
                const std::string global = intern_string(name);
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
                const bool prefix = (instruction.flags & 1) != 0;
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
                if (instruction.b >= proto.decls.size())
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "redefine name index out of range"); return -1; }
                const std::string &name =
                    proto.consts[instruction.b].name;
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
                if (instruction.b >= proto.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    proto.index_ops[instruction.b];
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
                if (instruction.b >= proto.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    proto.index_ops[instruction.b];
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
                std::string self_reg;
                if (op == ski::bc::Op::StoreResultBack) {
                    if (stack.empty())
                        { fail(error, "stack underflow at STORE_RESULT_BACK"); return -1; }
                    self_reg = "%v" + std::to_string(next++);
                    body += self_reg + " = call ptr %dup_value(ptr " +
                            stack.back().reg + ")\n";
                } else {
                    self_reg = "%v" + std::to_string(next++);
                    body += self_reg + " = call ptr %inout_take()\n";
                }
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
                if (instruction.b >= proto.constructs.size())
                    { fail(error, "constructor descriptor out of range"); return -1; }
                const ski::bc::ConstructDesc &desc =
                    proto.constructs[instruction.b];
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
                } else {
                    for (const stack_item &item : items)
                        roots.push_back(item.reg);
                }
                const std::string reg = "%v" + std::to_string(next++);
                const bool rooted = emit_root_push(roots);
                body += "  " + reg + " = call ptr %new_construct(i64 " +
                        std::to_string(instruction.b) + ", ptr " + array +
                        ", i64 " + std::to_string(count) + ", i64 " +
                        (op == ski::bc::Op::NewEnum ? "1" : "0") + ")\n";
                emit_root_pop(rooted);
                stack.push_back({reg, true});
                break;
            }
            case ski::bc::Op::CallMethod: {
                const std::size_t argc = instruction.a;
                if (stack.size() < argc + 1)
                    { fail(error, "stack underflow at CALL_METHOD"); return -1; }
                if (instruction.b >= proto.consts.size())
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
                    proto.consts[instruction.b].name;
                const std::string global = intern_string(name);
                const bool write_back =
                    pc + 1 < proto.code.size() &&
                    ((ski::bc::Op)proto.code[pc + 1].op ==
                         ski::bc::Op::StoreBack ||
                     (ski::bc::Op)proto.code[pc + 1].op ==
                         ski::bc::Op::StoreBackPlace);
                const std::string reg = "%v" + std::to_string(next++);
                std::vector<std::string> method_roots;
                method_roots.push_back(receiver.reg);
                for (const stack_item &item : call_args)
                    method_roots.push_back(item.reg);
                const bool rooted = emit_root_push(method_roots);
                body += "  " + reg +
                        " = call ptr %call_method_value_checked_named(ptr " +
                        receiver.reg + ", ptr " + global + ", i64 " +
                        std::to_string(name.size()) + ", ptr " + array +
                        ", i64 " + std::to_string(argc) + ", i64 " +
                        (write_back ? "1" : "0") + ", ptr %error_slot)\n";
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
                if (instruction.b >= proto.store_back_descs.size())
                    { fail(error, "store-back descriptor out of range"); return -1; }
                const ski::bc::StoreBackDesc &store =
                    proto.store_back_descs[instruction.b];
                if (store.index_desc >= proto.index_ops.size())
                    { fail(error, "store-back index out of range"); return -1; }
                const ski::bc::IndexDesc &index =
                    proto.index_ops[store.index_desc];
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
                const ski::bc::IterDesc &desc = proto.iters[desc_index];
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
                const ski::bc::IterDesc &desc = proto.iters[desc_index];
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
                if (instruction.b >= proto.call_descs.size())
                    { fail(error, "call descriptor out of range"); return -1; }
                const ski::bc::CallDesc &desc =
                    proto.call_descs[instruction.b];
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
                body += "Lmatch_bad" + id + ":\n  unreachable\n";
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                current_block = "Lmatch_bad" + id;
                body += "Lmatch_ok" + id + ":\n";
                current_block = "Lmatch_ok" + id;
                current_block = "Lmatch_ok" + id;
                current_block = "Lmatch_ok" + id;
                current_block = "Lmatch_ok" + id;
                current_block = "Lmatch_ok" + id;
                current_block = "Lmatch_ok" + id;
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "type constant index out of range"); return -1; }
                const ski::bc::Constant &constant =
                    proto.consts[instruction.b];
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
                if (instruction.b >= proto.index_ops.size())
                    { fail(error, "index descriptor out of range"); return -1; }
                const ski::bc::IndexDesc &desc =
                    proto.index_ops[instruction.b];
                if (desc.fields.size() != 1)
                    { fail(error, "index descriptor shape"); return -1; }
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
                    desc.const_key < proto.consts.size() &&
                    proto.consts[desc.const_key].kind ==
                        ski::bc::ConstantKind::Value &&
                    proto.consts[desc.const_key].value &&
                    proto.consts[desc.const_key].value->type == T_string) {
                    const char *text =
                        ((const struct string_value_t *)
                             proto.consts[desc.const_key].value.get())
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
                        (desc.fields[0] ? "1" : "0") + ")\n";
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
                const bool discard = next_is_popped(pc);
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %incdec_slot(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ", i64 " +
                        (instruction.a ? "1" : "-1") + ", i64 " +
                        (prefix ? "1" : "0") + ", i64 " +
                        (discard ? "0" : "1") + ")\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (discard)
                    skip_until_pc = pc + 2;
                else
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
                const bool discard = next_is_popped(pc);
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
                if (discard)
                    skip_until_pc = pc + 2;
                else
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
                        instruction.b < proto.consts.size() &&
                        constant_is_singleton(proto.consts[instruction.b]);
                }
                const bool discard = next_is_popped(pc);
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
                if (discard)
                    skip_until_pc = pc + 2;
                else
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "field name index out of range"); return -1; }
                if (stack.empty())
                    { fail(error, (std::string("stack underflow at ") +
                                 ski::bc::op_name(op)).c_str()); return -1; }
                const stack_item container = stack.back();
                stack.pop_back();
                const std::string &name = proto.consts[instruction.b].name;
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
                const bool discard = next_is_popped(pc);
                const std::string assigned = "%v" + std::to_string(next++);
                body += "  " + assigned +
                        " = call ptr %compound_slot(ptr %frame, i64 " +
                        std::to_string(instruction.b) + ", i64 " +
                        std::to_string(source_op) + ", ptr " + value.reg +
                        ", i64 " +
                        ((instruction.flags &
                          ski::bc::kInstrFlagBinaryAssign)
                             ? "1"
                             : "0") +
                        ", i64 " + (discard ? "0" : "1") + ")\n";
                if (value.owned)
                    body += "  call void %release_value(ptr " + value.reg +
                            ")\n";
                if (!emit_value_failure_check(assigned))
                    { fail(error,
                                "inconsistent state at a handler merge"); return -1; }
                if (discard)
                    skip_until_pc = pc + 2;
                else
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
                        (op == ski::bc::Op::GetField ? "1" : "0") + ")\n";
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "closure constant out of range"); return -1; }
                const ski::bc::Constant &constant =
                    proto.consts[instruction.b];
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
                if (instruction.b >= proto.consts.size())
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
                    proto.consts[instruction.b].name;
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
                if (instruction.b >= proto.consts.size())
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
                    proto.consts[instruction.b].name;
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
                    instruction.b < proto.consts.size()) {
                    const std::string &label =
                        proto.consts[instruction.b].name;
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "export name index out of range"); return -1; }
                const std::string &name =
                    proto.consts[instruction.b].name;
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
                if (instruction.b >= proto.consts.size())
                    { fail(error, "runtime error message out of range"); return -1; }
                const std::string &message =
                    proto.consts[instruction.b].name;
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

    for (std::size_t pc = 0; pc < proto.code.size(); ++pc) {
        if (pc < skip_until_pc)
            continue;
        const ski::bc::Instr &instruction = proto.code[pc];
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
                desc.compare_pc < proto.locs.size()
                    ? proto.locs[desc.compare_pc]
                    : ski::bc::SourceLoc{};
            if (!desc.safe_no_error && cmp_loc.line > 0 &&
                (cmp_loc.line != emitted_loc_line ||
                 cmp_loc.column != emitted_loc_column)) {
                body += "  call void %set_location(i64 " +
                        std::to_string(cmp_loc.line) + ", i64 " +
                        std::to_string(cmp_loc.column) + ")\n";
                emitted_loc_line = cmp_loc.line;
                emitted_loc_column = cmp_loc.column;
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
            long long left_kind = 0;
            long long left_index = 0;
            long long right_kind = 0;
            long long right_index = 0;
            std::string left_const;
            std::string right_const;
            operand_parts(desc.lhs, left_kind, left_index, left_const);
            operand_parts(desc.rhs, right_kind, right_index, right_const);
            const std::string cmp = "%cmp" + std::to_string(next++);
            body += "  " + cmp +
                    " = call i64 %compare_frame_values(ptr %frame, i64 " +
                    std::to_string(left_kind) + ", i64 " +
                    std::to_string(left_index) + ", ptr " + left_const +
                    ", i64 " + std::to_string(right_kind) + ", i64 " +
                    std::to_string(right_index) + ", ptr " + right_const +
                    ", i64 " + std::to_string(desc.compare_op) + ")\n";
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
                stack.push_back({reg, true});
            }
            skip_until_pc = pc + 3;
            continue;
        }
        auto field_it = fused_fields.find((std::uint32_t)pc);
        if (field_it != fused_fields.end()) {
            const fused_field_desc &desc = field_it->second;
            const ski::bc::SourceLoc field_loc =
                desc.field_pc < proto.locs.size()
                    ? proto.locs[desc.field_pc]
                    : ski::bc::SourceLoc{};
            if (field_loc.line > 0 &&
                (field_loc.line != emitted_loc_line ||
                 field_loc.column != emitted_loc_column)) {
                body += "  call void %set_location(i64 " +
                        std::to_string(field_loc.line) + ", i64 " +
                        std::to_string(field_loc.column) + ")\n";
                emitted_loc_line = field_loc.line;
                emitted_loc_column = field_loc.column;
            }
            long long base_kind = desc.base.kind;
            long long base_index =
                desc.base.kind == 2 ? 0 : (long long)desc.base.index;
            std::string base_const = "null";
            if (desc.base.kind == 2) {
                auto found = cached_constants.find(desc.base.index);
                if (found != cached_constants.end())
                    base_const = found->second;
            }
            const std::string &name =
                proto.consts[desc.name_index].name;
            const std::string global = intern_string(name);
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg +
                    " = call ptr %get_field_frame_hint(ptr %frame, i64 " +
                    std::to_string(base_kind) + ", i64 " +
                    std::to_string(base_index) + ", ptr " + base_const +
                    ", i64 " + std::to_string(desc.hint) + ", ptr " +
                    global + ", i64 " + std::to_string(name.size()) +
                    ")\n";
            stack.push_back({reg, true});
            skip_until_pc = pc + 2;
            continue;
        }
        auto index_it = fused_indexes.find((std::uint32_t)pc);
        if (index_it != fused_indexes.end()) {
            const fused_index_desc &desc = index_it->second;
            const ski::bc::SourceLoc index_loc =
                desc.index_pc < proto.locs.size()
                    ? proto.locs[desc.index_pc]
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
                desc.binary_pc < proto.locs.size()
                    ? proto.locs[desc.binary_pc]
                    : ski::bc::SourceLoc{};
            if (binary_loc.line > 0 &&
                (binary_loc.line != emitted_loc_line ||
                 binary_loc.column != emitted_loc_column)) {
                body += "  call void %set_location(i64 " +
                        std::to_string(binary_loc.line) + ", i64 " +
                        std::to_string(binary_loc.column) + ")\n";
                emitted_loc_line = binary_loc.line;
                emitted_loc_column = binary_loc.column;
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
            long long left_kind = 0;
            long long left_index = 0;
            long long right_kind = 0;
            long long right_index = 0;
            std::string left_const;
            std::string right_const;
            operand_parts(desc.lhs, left_kind, left_index, left_const);
            operand_parts(desc.rhs, right_kind, right_index, right_const);
            const std::string reg = "%v" + std::to_string(next++);
            body += "  " + reg +
                    " = call ptr %binary_frame_values(ptr %frame, i64 " +
                    std::to_string(left_kind) + ", i64 " +
                    std::to_string(left_index) + ", ptr " + left_const +
                    ", i64 " + std::to_string(right_kind) + ", i64 " +
                    std::to_string(right_index) + ", ptr " + right_const +
                    ", i64 " + std::to_string(desc.op_char) + ")\n";
            if (!emit_value_failure_check(reg))
                return fail(error,
                            "inconsistent state at a handler merge");
            stack.push_back({reg, true});
            skip_until_pc = pc + 3;
            continue;
        }
        const ski::bc::Op op = (ski::bc::Op)instruction.op;
        const ski::bc::SourceLoc loc =
            pc < proto.locs.size() ? proto.locs[pc]
                                   : ski::bc::SourceLoc{};
        if (op_requires_location(op) && loc.line > 0 &&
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
            if (site.frame_load) {
                body += "  call void %boxed_direct_prepare_frame(ptr %frame, i64 " +
                        std::to_string(site.frame_kind) + ", i64 " +
                        std::to_string(site.frame_index) + ", i64 " +
                        std::to_string(site.argc) + ")\n";
            } else {
                const std::string &name =
                    proto.consts[site.name_index].name;
                const std::string global = intern_string(name);
                body += "  call void %boxed_direct_prepare(ptr %frame, i64 " +
                        std::to_string(site.slot) + ", ptr " + global +
                        ", i64 " + std::to_string(name.size()) + ", i64 " +
                        std::to_string(site.argc) + ")\n";
            }
            stack.push_back({"null", false});
            stack.back().direct_callee_site =
                (int)direct_load_it->second;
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
    const std::uint32_t end_pc = (std::uint32_t)proto.code.size();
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
    /* A branch may target the end of the Proto.  Merge those edges like any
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
    const bool cleanup_rooted =
        emit_root_push_regs({"%return_value"});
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
    if (proto.inout_receiver && !proto.suppress_inout_capture &&
        nparams > 0) {
        body += "  %inout_self = call ptr %frame_param(ptr %frame, i64 0)\n";
        body += "  %inout_copy = call ptr %dup_value(ptr %inout_self)\n";
        body += "  call void %inout_publish(ptr %inout_copy)\n";
    }
    body += "  call void %pop_all_scopes(ptr %frame)\n";
    body += "  call void %defer_run_all(ptr %frame)\n";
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

bool lower_function(const ski::bc::Proto &proto, const std::string &symbol,
                    std::string &function_out, std::string &error,
                    std::string *scalar_abi_symbol = nullptr) {
    if (scalar_abi_symbol)
        scalar_abi_symbol->clear();
    if (aot_scalar_fastpath_enabled() && proto.scalar_plan.eligible) {
        std::string scalar;
        const std::string generic_symbol = symbol + "_generic";
        if (lower_scalar_function(proto, symbol, generic_symbol, scalar)) {
            std::string generic;
            std::string generic_error;
            if (!lower_function_generic(proto, generic_symbol, generic,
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
    return lower_function_generic(proto, symbol, function_out, error);
}

} // namespace

bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error) {
    std::string function;
    if (!lower_function(proto, "native_entry", function, error))
        return false;
    ir = "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n";
    ir += "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n";
    ir += "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n";
    ir += function;
    return true;
}

namespace {

std::string metadata_key(const std::array<std::uint8_t, 16> &id) {
    return std::string(reinterpret_cast<const char *>(id.data()), id.size());
}

std::string metadata_key(const ski::ipc::CodeId &id) {
    return metadata_key(id.bytes);
}

std::vector<std::uint8_t> proto_upvalue_use(const ski::bc::Proto &proto) {
    std::vector<std::uint8_t> used(proto.upvalues.size(), 0);
    std::unordered_map<std::string, std::size_t> by_name;
    for (std::size_t i = 0; i < proto.upvalues.size(); ++i)
        by_name.emplace(proto.upvalues[i], i);
    auto note_name = [&](const std::string &name) {
        auto it = by_name.find(name);
        if (it != by_name.end())
            used[it->second] = 1;
    };
    for (const ski::bc::Instr &ins : proto.code) {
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
                if (ins.b < proto.consts.size() &&
                    proto.consts[ins.b].kind ==
                        ski::bc::ConstantKind::Name)
                    note_name(proto.consts[ins.b].name);
                break;
            default:
                break;
        }
    }
    for (const ski::bc::Constant &constant : proto.consts) {
        if (constant.kind != ski::bc::ConstantKind::Function ||
            !constant.function)
            continue;
        std::vector<std::string> nested;
        ski_vm_collect_nested_upvalue_names(constant.function, nested);
        for (const std::string &name : nested)
            note_name(name);
    }
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Upvalue &&
            index.base_index < used.size())
            used[index.base_index] = 1;
        else if (index.base_kind == ski::bc::IndexBaseKind::Name)
            note_name(index.base_name);
    }
    return used;
}

std::vector<std::string> proto_global_use(const ski::bc::Proto &proto) {
    std::vector<std::string> names;
    std::unordered_set<std::string> seen;
    auto is_upvalue = [&](const std::string &name) {
        for (const std::string &upvalue : proto.upvalues)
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
    for (const ski::bc::Instr &ins : proto.code) {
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
                if (ins.b < proto.consts.size() &&
                    proto.consts[ins.b].kind ==
                        ski::bc::ConstantKind::Name)
                    note(proto.consts[ins.b].name);
                break;
            default:
                break;
        }
    }
    for (const ski::bc::IndexDesc &index : proto.index_ops) {
        if (index.base_kind == ski::bc::IndexBaseKind::Global)
            note(index.base_name);
    }
    return names;
}

} // namespace

const native_module_builder::function_identity &
native_module_builder::ensure_function_identity(const function_code &code,
                                                const ski::bc::Proto *body) {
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
    const ski::bc::ProtoPtr body = ski_vm_cached_code_proto(code);
    if (!body)
        return;
    const function_identity &identity =
        ensure_function_identity(*code, body.get());
    const ski::ipc::ProtoLayout &layout = identity.layout;
    const ski::ipc::CodeId &id = identity.code_id;
    collect_metadata(*body, &id);
    function_meta meta;
    meta.upvalue_slots = layout.upvalue_slots;
    meta.upvalue_used = proto_upvalue_use(*body);
    meta.global_names = proto_global_use(*body);
    const std::vector<ski::bc::ProtoPtr> defaults =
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
    ski::bc::ProtoPtr pattern;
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
    const ski::bc::Proto &proto, const ski::ipc::CodeId *identity) {
    const ski::ipc::CodeId id =
        identity ? *identity : ski::ipc::code_id_from_proto(proto);
    const std::string key = metadata_key(id);
    if (!metadata_protos_.count(key)) {
        metadata_protos_[key] = std::make_shared<ski::bc::Proto>(proto);
    }
    if (!scanned_metadata_.insert(key).second)
        return;
    for (const ski::bc::PatternDesc &pattern : proto.patterns) {
        if (pattern.literal_expr)
            collect_metadata(*pattern.literal_expr);
    }
    for (const std::shared_ptr<const ski::bc::Proto> &defer :
         proto.defer_protos) {
        if (defer)
            collect_metadata(*defer);
    }
    for (const ski::bc::PackageDesc &package : proto.packages) {
        if (package.body)
            collect_metadata(*package.body);
    }
    for (const ski::bc::Constant &constant : proto.consts) {
        if (constant.kind == ski::bc::ConstantKind::Function)
            note_function_code(constant.function);
    }
    for (const ski::bc::StructDeclMeta &decl : proto.struct_decls) {
        for (const ski::bc::DeclFieldMeta &field : decl.fields)
            note_function_code(field.default_code);
    }
    for (const ski::bc::EnumDeclMeta &decl : proto.enum_decls) {
        for (const ski::bc::EnumVariantMeta &variant : decl.variants) {
            for (const ski::bc::DeclFieldMeta &field : variant.fields)
                note_function_code(field.default_code);
        }
    }
    for (const ski::bc::ProtocolDeclMeta &decl : proto.protocol_decls) {
        for (const ski::bc::ProtocolMethodMeta &method : decl.methods)
            note_function_code(method.code);
    }
    for (const ski::bc::ImplDeclMeta &decl : proto.impl_decls) {
        for (const ski::bc::DeclMethodMeta &method : decl.methods)
            note_function_code(method.code);
    }
}

bool native_module_builder::add(const ski::bc::Proto &proto,
                                std::uint64_t &hash, std::string &error) {
    return add_impl(proto, nullptr, nullptr, hash, error);
}

bool native_module_builder::add_function(const function_code &code,
                                         const ski::bc::Proto &proto,
                                         std::uint64_t &hash,
                                         std::string &error) {
    const function_identity &identity =
        ensure_function_identity(code, &proto);
    return add_impl(proto, &identity.layout, &identity.code_id, hash,
                    error);
}

bool native_module_builder::add_impl(
    const ski::bc::Proto &proto, const ski::ipc::ProtoLayout *layout,
    const ski::ipc::CodeId *identity_override, std::uint64_t &hash,
    std::string &error) {
    hash = proto_fingerprint(proto);
    const ski::ipc::CodeId identity =
        identity_override
            ? *identity_override
            : (layout ? ski::ipc::code_id_from_proto(proto, *layout)
                      : ski::ipc::code_id_from_proto(proto));
    collect_metadata(proto, &identity);
    for (const entry &existing : entries_) {
        if (existing.code_id == identity.bytes)
            return true;
    }
    entry item;
    item.hash = hash;
    item.code_id = identity.bytes;
    item.symbol = "ski_native_" + std::to_string(entries_.size());
    item.name = proto.name.empty() ? item.symbol : proto.name;
    std::string function;
    if (!lower_function(proto, item.symbol, function, error,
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
    ski::bc::codec::proto_codec_hooks hooks;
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
            const ski::bc::ProtoPtr body = ski_vm_cached_code_proto(code);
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
        [](const ski::bc::Proto &, const function_code *) { return false; };
    hooks.write_proto_ref =
        [](ski::transfer_codec::writer &out, const ski::bc::Proto &proto,
           std::string &) {
            const ski::ipc::CodeId id = ski::ipc::code_id_from_proto(proto);
            out.data.append(
                reinterpret_cast<const char *>(id.bytes.data()),
                id.bytes.size());
            return true;
        };
    for (const auto &item : metadata_protos_) {
        ski::transfer_codec::writer blob;
        std::string error;
        if (!ski::bc::codec::write_proto_metadata(blob, *item.second,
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
        const ski::bc::ProtoPtr body = ski_vm_cached_code_proto(code);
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
        const ski::bc::Proto &proto = *item.second;
        for (const ski::bc::StructDeclMeta &decl : proto.struct_decls) {
            const std::string key =
                manifest_type_key(decl.source, decl.name);
            if (manifest_types.count(key))
                continue;
            ski::ipc::TypeDesc type;
            type.kind = ski::ipc::TypeDescKind::InlineStruct;
            type.is_enum = false;
            type.source = decl.source;
            type.package = proto.package;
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
        for (const ski::bc::EnumDeclMeta &decl : proto.enum_decls) {
            const std::string key =
                manifest_type_key(decl.source, decl.name);
            if (manifest_types.count(key))
                continue;
            ski::ipc::TypeDesc type;
            type.kind = ski::ipc::TypeDescKind::InlineEnum;
            type.is_enum = true;
            type.source = decl.source;
            type.package = proto.package;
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
        const ski::bc::Proto &proto = *item.second;
        for (const ski::bc::ImplDeclMeta &decl : proto.impl_decls) {
            ski::ipc::TypeDesc *target = nullptr;
            auto exact = manifest_types.find(
                manifest_type_key(decl.source, decl.type_name));
            if (exact != manifest_types.end()) {
                target = &exact->second;
            } else {
                for (auto &candidate : manifest_types) {
                    if (candidate.second.package == proto.package &&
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

    std::string ir;
    ir += "declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n";
    ir += "declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n";
    ir += "declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n";
    ir += "%aot_entry = type { i64, ptr, ptr, ptr, i64, i64 }\n";
    ir += "%aot_table = type { i64, i64, ptr }\n";
    ir += "%aot_manifest = type { i64, ptr, i64 }\n";
    if (!manifest.data.empty()) {
        ir += "@ski_aot_manifest_data = private constant [" +
              std::to_string(manifest.data.size()) + " x i8] c\"" +
              llvm_string_literal(manifest.data) + "\"\n";
    }
    ir += "@ski_aot_manifest = global %aot_manifest { i64 1, ptr ";
    ir += manifest.data.empty() ? "null" : "@ski_aot_manifest_data";
    ir += ", i64 " + std::to_string(manifest.data.size()) + " }\n";
    ir += functions_;
    if (entries_.empty()) {
        ir += "@ski_aot_entry_table = global %aot_table "
              "{ i64 3, i64 0, ptr null }\n";
        return ir;
    }
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        ir += "@ski_native_" + std::to_string(i) +
              "_name = private unnamed_addr constant [" +
              std::to_string(entries_[i].name.size() + 1) + " x i8] c\"" +
              llvm_string_literal(entries_[i].name) + "\\00\"\n";
    }
    ir += "@ski_native_entries = global [" +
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
        ir += std::string(i == 0 ? "" : ", ") + "%aot_entry { i64 " +
              std::to_string(entries_[i].hash) + ", ptr @ski_native_" +
              std::to_string(i) + "_name, ptr @" + entries_[i].symbol +
              ", ptr ";
        if (entries_[i].scalar_abi.empty())
            ir += "null";
        else
            ir += "@" + entries_[i].scalar_abi;
        ir += ", i64 " + std::to_string(low) + ", i64 " +
              std::to_string(high) + " }";
    }
    ir += "]\n";
    ir += "@ski_aot_entry_table = global %aot_table { i64 3, i64 " +
          std::to_string(entries_.size()) + ", ptr @ski_native_entries }\n";
    return ir;
}

} // namespace aot
} // namespace ski
