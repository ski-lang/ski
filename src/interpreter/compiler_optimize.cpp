#include "compiler_optimize.h"

#include "ast.h"
#include "compiler.h"
#include "diagnostics.h"
#include "scalar_contract.h"
#include "structtype.h"
#include "structeval.h"
#include "value_ops.h"
#include "verifier.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using ski::bc::Constant;
using ski::bc::ConstantKind;
using ski::bc::Instr;
using ski::bc::Op;
using ski::bc::BytecodeIr;
using ski::bc::SourceLoc;

bool bytecode_optimization_enabled() {
    static const bool enabled = []() {
        const char *configured = std::getenv("SKI_VM_OPT");
        if (!configured || !*configured)
            return true;
        return std::strcmp(configured, "0") != 0 &&
               std::strcmp(configured, "false") != 0 &&
               std::strcmp(configured, "off") != 0;
    }();
    return enabled;
}

bool op_has_jump_target(Op op) {
    switch (op) {
        case Op::Jump:
        case Op::JumpIfFalse:
        case Op::JumpIfTrue:
        case Op::CmpJump:
        case Op::IterNext:
        case Op::PushFailHandler:
        case Op::PushRecoverHandler:
            return true;
        default:
            return false;
    }
}

bool op_is_conditional_jump(Op op) {
    switch (op) {
        case Op::JumpIfFalse:
        case Op::JumpIfTrue:
        case Op::CmpJump:
        case Op::IterNext:
            return true;
        default:
            return false;
    }
}

bool op_is_threadable_jump(Op op) {
    return op == Op::Jump || op_is_conditional_jump(op);
}

bool op_is_terminal(Op op) {
    switch (op) {
        case Op::Return:
        case Op::TailCall:
        case Op::Fail:
        case Op::Pass:
        case Op::Recover:
        case Op::ControlBreak:
        case Op::ControlContinue:
        case Op::RuntimeError:
            return true;
        default:
            return false;
    }
}

void thread_jumps(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    for (size_t pc = 0; pc < count; ++pc) {
        Instr &ins = ir.code[pc];
        const Op op = static_cast<Op>(ins.op);
        if (!op_is_threadable_jump(op))
            continue;
        uint32_t target = ins.b;
        for (int depth = 0; depth < 64 && target < count; ++depth) {
            if (static_cast<Op>(ir.code[target].op) != Op::Jump)
                break;
            const uint32_t next = ir.code[target].b;
            if (next == target)
                break;
            target = next;
        }
        ins.b = target;
    }
}

void eliminate_unreachable(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    if (count == 0)
        return;

    /*
     * The verifier performs a linear handler-balance pass over the whole
     * instruction stream, including unreachable handler-closing opcodes.
     * Keep those irs intact rather than removing bookkeeping instructions
     * that the runtime never executes but verification still requires.
     */
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op == Op::PushFailHandler || op == Op::PushRecoverHandler ||
            op == Op::PopHandler || op == Op::EnterHandlerBody ||
            op == Op::LeaveHandlerBody)
            return;
    }

    std::vector<uint8_t> reachable(count, 0);
    std::vector<uint32_t> worklist;
    worklist.push_back(0);
    while (!worklist.empty()) {
        const uint32_t pc = worklist.back();
        worklist.pop_back();
        if (pc >= count || reachable[pc])
            continue;
        reachable[pc] = 1;
        const Instr &ins = ir.code[pc];
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            worklist.push_back(ins.b);
        if (op == Op::Jump || op_is_terminal(op))
            continue;
        if (pc + 1 < count)
            worklist.push_back(pc + 1);
    }

    std::vector<uint32_t> new_pc(count + 1, 0);
    uint32_t kept = 0;
    for (size_t pc = 0; pc < count; ++pc) {
        new_pc[pc] = kept;
        if (reachable[pc])
            ++kept;
    }
    new_pc[count] = kept;
    if (kept == count)
        return;

    std::vector<Instr> code;
    std::vector<SourceLoc> locs;
    code.reserve(kept);
    locs.reserve(kept);
    for (size_t pc = 0; pc < count; ++pc) {
        if (!reachable[pc])
            continue;
        Instr ins = ir.code[pc];
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op))
            ins.b = new_pc[ins.b < count ? ins.b : count];
        code.push_back(ins);
        if (pc < ir.locs.size())
            locs.push_back(ir.locs[pc]);
        else
            locs.push_back(SourceLoc());
    }
    ir.code = std::move(code);
    ir.locs = std::move(locs);
}

bool op_is_binary_arith(Op op) {
    switch (op) {
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::Shl:
        case Op::Shr:
        case Op::Ushr:
            return true;
        default:
            return false;
    }
}

void fuse_slot_operations(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    if (count < 4)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    for (size_t i = 0; i + 3 < count; ++i) {
        if (target[i + 1] || target[i + 2] || target[i + 3])
            continue;
        auto fusable_dest = [&](uint32_t dest) {
            return dest < ir.slots.size() &&
                   !ir.slots[dest].is_const &&
                   ir.slots[dest].type.kind == TYPE_ANY;
        };
        const Op first = static_cast<Op>(ir.code[i].op);
        const Op second = static_cast<Op>(ir.code[i + 1].op);
        const Op operation = static_cast<Op>(ir.code[i + 2].op);
        const Op store = static_cast<Op>(ir.code[i + 3].op);
        if (store != Op::StoreSlot || !op_is_binary_arith(operation))
            continue;

        if (first == Op::LoadSlot && second == Op::LoadSlot) {
            const uint32_t left = ir.code[i].b;
            const uint32_t right = ir.code[i + 1].b;
            const uint32_t dest = ir.code[i + 3].b;
            if (left > UINT16_MAX || right > UINT16_MAX ||
                dest > UINT16_MAX || !fusable_dest(dest))
                continue;
            Instr fused;
            fused.op = static_cast<uint8_t>(Op::BinarySlots);
            fused.flags = ir.code[i + 2].op;
            fused.a = static_cast<uint16_t>(left);
            fused.b = right | (dest << 16);
            ir.code[i] = fused;
            for (size_t j = i + 1; j <= i + 3; ++j)
                ir.code[j].op = static_cast<uint8_t>(Op::Nop);
            i += 3;
            continue;
        }

        if (first == Op::LoadSlot && second == Op::LoadConst) {
            const uint32_t slot = ir.code[i].b;
            const uint32_t dest = ir.code[i + 3].b;
            if (slot > UINT16_MAX || dest != slot || !fusable_dest(dest))
                continue;
            Instr fused;
            fused.op = static_cast<uint8_t>(Op::BinarySlotConst);
            fused.flags = ir.code[i + 2].op;
            fused.a = static_cast<uint16_t>(slot);
            fused.b = ir.code[i + 1].b;
            ir.code[i] = fused;
            for (size_t j = i + 1; j <= i + 3; ++j)
                ir.code[j].op = static_cast<uint8_t>(Op::Nop);
            i += 3;
        }
    }
}

bool op_binary_char(Op op, uint8_t &out) {
    switch (op) {
        case Op::Add: out = '+'; return true;
        case Op::Sub: out = '-'; return true;
        case Op::Mul: out = '*'; return true;
        case Op::Div: out = '/'; return true;
        case Op::Mod: out = '%'; return true;
        case Op::BitAnd: out = '&'; return true;
        case Op::BitOr: out = '|'; return true;
        case Op::BitXor: out = '^'; return true;
        case Op::Shl: out = 's'; return true;
        case Op::Shr: out = 'r'; return true;
        case Op::Ushr: out = 'z'; return true;
        default: return false;
    }
}

bool op_rhs_stack_effect(const BytecodeIr &ir, const Instr &ins,
                         int &pop, int &push, bool allow_global,
                         bool allow_index) {
    const Op op = static_cast<Op>(ins.op);
    if (op_is_binary_arith(op)) {
        if (ins.flags != 0)
            return false;
        pop = 2;
        push = 1;
        return true;
    }
    switch (op) {
        case Op::LoadConst:
            if (ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind != ConstantKind::Value ||
                !ir.consts[ins.b].value)
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadNull:
            pop = 0;
            push = 1;
            return true;
        case Op::LoadSlot:
            if (ins.flags != 0 || ins.b >= ir.slots.size())
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadParam:
            if (ins.flags != 0 || ins.b >= ir.param_names.size())
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadGlobal:
            if (!allow_global || ins.flags != 0 ||
                ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind != ConstantKind::Name)
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::GetIndexBaseCached: {
            if (!allow_index || ins.b >= ir.index_ops.size())
                return false;
            const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
            if (desc.fields.size() != 1)
                return false;
            if (desc.const_key != UINT32_MAX) {
                pop = 0;
                push = 1;
            } else {
                pop = 1;
                push = 1;
            }
            return true;
        }
        case Op::GetIndex:
        case Op::GetField:
            pop = 2;
            push = 1;
            return true;
        case Op::GetIndexCached:
            if (ins.b >= ir.index_read_ic.size())
                return false;
            pop = 2;
            push = 1;
            return true;
        case Op::GetFieldName:
            if (ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind != ConstantKind::Name)
                return false;
            pop = 1;
            push = 1;
            return true;
        case Op::GetFieldOrEnum:
            if (ins.b >= ir.field_or_enum.size())
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::NewList:
            if (ins.b > static_cast<uint32_t>(INT32_MAX - 1))
                return false;
            pop = static_cast<int>(ins.b);
            push = 1;
            return true;
        case Op::NewDict:
            if (ins.b > static_cast<uint32_t>((INT32_MAX - 1) / 2))
                return false;
            pop = static_cast<int>(ins.b) * 2;
            push = 1;
            return true;
        case Op::NewStruct:
        case Op::NewEnum: {
            if (ins.b >= ir.constructs.size())
                return false;
            const size_t fields =
                ir.constructs[ins.b].fields.size();
            if (fields > static_cast<size_t>(INT32_MAX - 1))
                return false;
            pop = static_cast<int>(fields);
            push = 1;
            return true;
        }
        case Op::Call:
            if (ins.b >= static_cast<uint32_t>(INT32_MAX - 1))
                return false;
            pop = static_cast<int>(ins.b) + 1;
            push = 1;
            return true;
        case Op::CallMethod:
            if (ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind != ConstantKind::Name)
                return false;
            pop = static_cast<int>(ins.a) + 1;
            push = 1;
            return true;
        case Op::CmpEq:
        case Op::CmpNe:
        case Op::CmpLt:
        case Op::CmpLe:
        case Op::CmpGt:
        case Op::CmpGe:
            pop = 2;
            push = 1;
            return true;
        case Op::IsType:
        case Op::CheckType:
            if (ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind != ConstantKind::Type)
                return false;
            pop = 1;
            push = 1;
            return true;
        case Op::Dup:
            pop = 1;
            push = 2;
            return true;
        case Op::Swap:
            pop = 2;
            push = 2;
            return true;
        case Op::Neg:
        case Op::Not:
        case Op::BitNot:
            if (ins.flags != 0)
                return false;
            pop = 1;
            push = 1;
            return true;
        default:
            return false;
    }
}

void fuse_compound_assignments(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    if (count < 4)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    const bool local_safe =
        !ir.has_closures && !ir.uses_defers && !ir.uses_handlers;
    for (size_t i = 0; i + 3 < count; ++i) {
        const Instr &head = ir.code[i];
        const Op head_op = static_cast<Op>(head.op);

        if (head_op == Op::LoadSlot && head.flags == 0 && local_safe) {
            const uint32_t slot = head.b;
            if (slot >= ir.slots.size() ||
                ir.slots[slot].is_const ||
                ir.slots[slot].type.kind != TYPE_ANY)
                continue;
            int height = 0;
            const size_t limit = std::min(count - 1, i + 20);
            for (size_t e = i + 1; e < limit; ++e) {
                if (target[e] || target[e + 1])
                    break;
                uint8_t opch = 0;
                const Op cur_op = static_cast<Op>(ir.code[e].op);
                if (height == 1 && ir.code[e].flags == 0 &&
                    op_binary_char(cur_op, opch) &&
                    static_cast<Op>(ir.code[e + 1].op) ==
                        Op::StoreSlot &&
                    ir.code[e + 1].flags == 0 &&
                    ir.code[e + 1].b == slot) {
                    Instr fused_ins;
                    fused_ins.op = static_cast<uint8_t>(Op::CompoundSlot);
                    fused_ins.flags = static_cast<uint8_t>(
                        opch | ski::bc::kInstrFlagBinaryAssign);
                    fused_ins.a = 0;
                    fused_ins.b = slot;
                    ir.code[e] = fused_ins;
                    ir.code[i].op = static_cast<uint8_t>(Op::Nop);
                    ir.code[e + 1].op =
                        static_cast<uint8_t>(Op::Nop);
                    i = e + 1;
                    break;
                }
                int pop = 0;
                int push = 0;
                if (!op_rhs_stack_effect(ir, ir.code[e], pop,
                                         push, true, true))
                    break;
                if (height < pop)
                    break;
                height += push - pop;
                if (height > 12)
                    break;
            }
            continue;
        }

        const bool global_head = head_op == Op::LoadGlobal;
        const bool name_head = head_op == Op::LoadName;
        if ((global_head || name_head) && head.flags == 0 &&
            head.b < ir.consts.size() &&
            ir.consts[head.b].kind == ConstantKind::Name &&
            i + 3 < count) {
            if (target[i + 1] || target[i + 2] || target[i + 3])
                continue;
            const Instr &rhs = ir.code[i + 1];
            if (rhs.flags != 0)
                continue;
            const Op rhs_op = static_cast<Op>(rhs.op);
            bool pure_rhs = false;
            if (rhs_op == Op::LoadConst) {
                pure_rhs = rhs.b < ir.consts.size() &&
                           ir.consts[rhs.b].kind ==
                               ConstantKind::Value &&
                           ir.consts[rhs.b].value != nullptr;
            } else if (rhs_op == Op::LoadNull) {
                pure_rhs = true;
            }
            if (!pure_rhs)
                continue;
            const Instr &bin = ir.code[i + 2];
            uint8_t opch = 0;
            if (bin.flags != 0 ||
                !op_binary_char(static_cast<Op>(bin.op), opch))
                continue;
            const Instr &store = ir.code[i + 3];
            const Op store_op = static_cast<Op>(store.op);
            if (store.flags != 0 ||
                store.b >= ir.consts.size() ||
                ir.consts[store.b].kind != ConstantKind::Name)
                continue;
            if (global_head) {
                if (store_op != Op::StoreGlobal || store.a != head.a)
                    continue;
            } else if (store_op != Op::StoreName) {
                continue;
            }
            if (ir.consts[store.b].name !=
                ir.consts[head.b].name)
                continue;
            Instr fused_ins;
            fused_ins.op = static_cast<uint8_t>(
                global_head ? Op::CompoundGlobal : Op::CompoundName);
            fused_ins.flags = static_cast<uint8_t>(
                opch | ski::bc::kInstrFlagBinaryAssign);
            fused_ins.a = global_head ? store.a : 0;
            fused_ins.b = store.b;
            ir.code[i + 2] = fused_ins;
            ir.code[i].op = static_cast<uint8_t>(Op::Nop);
            ir.code[i + 3].op = static_cast<uint8_t>(Op::Nop);
            i += 3;
            continue;
        }
    }
}
void fold_constant_jumps(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    if (count < 2)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    for (size_t i = 0; i + 1 < count; ++i) {
        const Op value_op = static_cast<Op>(ir.code[i].op);
        if (target[i + 1] ||
            (value_op != Op::LoadConst && value_op != Op::LoadNull))
            continue;
        const Op jump = static_cast<Op>(ir.code[i + 1].op);
        if (jump != Op::JumpIfFalse && jump != Op::JumpIfTrue)
            continue;
        bool truth = false;
        if (value_op == Op::LoadConst) {
            if (ir.code[i].b >= ir.consts.size())
                continue;
            const Constant &constant = ir.consts[ir.code[i].b];
            if (constant.kind != ConstantKind::Value)
                continue;
            truth = constant.value ? truthy(constant.value.get()) : false;
        }
        const bool jump_true = jump == Op::JumpIfTrue;
        const bool taken = jump_true ? truth : !truth;
        if (taken) {
            Instr branch = ir.code[i + 1];
            branch.op = static_cast<uint8_t>(Op::Jump);
            branch.flags = 0;
            branch.a = 0;
            ir.code[i] = branch;
            if (i < ir.locs.size() && i + 1 < ir.locs.size())
                ir.locs[i] = ir.locs[i + 1];
        } else {
            ir.code[i].op = static_cast<uint8_t>(Op::Nop);
        }
        ir.code[i + 1].op = static_cast<uint8_t>(Op::Nop);
        ++i;
    }
}

void remove_nops(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    std::vector<uint32_t> new_pc(count + 1, 0);
    uint32_t kept = 0;
    for (size_t pc = 0; pc < count; ++pc) {
        new_pc[pc] = kept;
        if (static_cast<Op>(ir.code[pc].op) != Op::Nop)
            ++kept;
    }
    new_pc[count] = kept;
    if (kept == count)
        return;

    std::vector<Instr> code;
    std::vector<SourceLoc> locs;
    code.reserve(kept);
    locs.reserve(kept);
    for (size_t pc = 0; pc < count; ++pc) {
        const Op op = static_cast<Op>(ir.code[pc].op);
        if (op == Op::Nop)
            continue;
        Instr ins = ir.code[pc];
        if (op_has_jump_target(op))
            ins.b = new_pc[ins.b < count ? ins.b : count];
        code.push_back(ins);
        if (pc < ir.locs.size())
            locs.push_back(ir.locs[pc]);
        else
            locs.push_back(SourceLoc());
    }
    ir.code = std::move(code);
    ir.locs = std::move(locs);
}

ski::bc::ScalarKind scalar_kind_from_value(const value_t *value) {
    if (!value)
        return ski::bc::ScalarKind::None;
    switch (value->type) {
        case T_int: return ski::bc::ScalarKind::Int;
        case T_float: return ski::bc::ScalarKind::Float;
        case T_bool: return ski::bc::ScalarKind::Bool;
        case T_char: return ski::bc::ScalarKind::Char;
        case T_byte: return ski::bc::ScalarKind::Byte;
        default: return ski::bc::ScalarKind::None;
    }
}

struct struct_slot_sroa {
    uint32_t slot = 0;
    uint32_t init_start = 0;
    uint32_t new_struct_pc = 0;
    uint32_t define_slot_pc = 0;
    uint32_t pop_pc = 0;
    struct_def *def = nullptr;
    std::vector<uint32_t> field_stack_positions;
    std::vector<uint32_t> field_slots;
    std::unordered_map<std::string, uint32_t> field_slot_by_name;
    std::unordered_map<std::string, const value_t *> initial_field_values;
};

struct ConstScalar {
    ski::bc::ScalarKind kind = ski::bc::ScalarKind::None;
    std::uint64_t bits = 0;
};

bool scalar_bits_from_value(const value_t *value, ConstScalar &out) {
    out = ConstScalar{};
    if (!value)
        return false;
    switch (value->type) {
        case T_int:
            out.kind = ski::bc::ScalarKind::Int;
            out.bits = static_cast<std::uint64_t>(
                static_cast<std::int64_t>(
                    ((const int_value_t *)value)->value));
            return true;
        case T_float: {
            out.kind = ski::bc::ScalarKind::Float;
            const double d = ((const float_value_t *)value)->value;
            std::memcpy(&out.bits, &d, sizeof(out.bits));
            return true;
        }
        case T_bool:
            out.kind = ski::bc::ScalarKind::Bool;
            out.bits = ((const bool_value_t *)value)->value ? 1 : 0;
            return true;
        case T_char:
            out.kind = ski::bc::ScalarKind::Char;
            out.bits = ((const char_value_t *)value)->value;
            return true;
        case T_byte:
            out.kind = ski::bc::ScalarKind::Byte;
            out.bits = ((const byte_value_t *)value)->value & 0xffu;
            return true;
        default:
            return false;
    }
}

value_t *box_scalar_const(const ConstScalar &value) {
    switch (value.kind) {
        case ski::bc::ScalarKind::Int:
            return newintval_fast(static_cast<long long>(value.bits));
        case ski::bc::ScalarKind::Float: {
            double d = 0.0;
            std::memcpy(&d, &value.bits, sizeof(d));
            return newfloatval(d);
        }
        case ski::bc::ScalarKind::Bool:
            return newboolval(value.bits != 0);
        case ski::bc::ScalarKind::Char:
            return newcharval(static_cast<unsigned int>(value.bits));
        case ski::bc::ScalarKind::Byte:
            return newbyteval(static_cast<unsigned int>(value.bits & 0xffu));
        default:
            return nullptr;
    }
}

bool scalar_const_truthy(const ConstScalar &value) {
    if (value.kind == ski::bc::ScalarKind::Float) {
        double d = 0.0;
        std::memcpy(&d, &value.bits, sizeof(d));
        return d != 0.0;
    }
    if (value.kind == ski::bc::ScalarKind::Char)
        return true;
    return value.bits != 0;
}

bool scalar_const_binary(ski::bc::Op op, const ConstScalar &lhs,
                         const ConstScalar &rhs,
                         ski::bc::ScalarKind result_kind,
                         std::uint64_t &out) {
    using K = ski::bc::ScalarKind;
    char source = 0;
    switch (op) {
        case ski::bc::Op::Add: source = '+'; break;
        case ski::bc::Op::Sub: source = '-'; break;
        case ski::bc::Op::Mul: source = '*'; break;
        case ski::bc::Op::Div: source = '/'; break;
        case ski::bc::Op::Mod: source = '%'; break;
        case ski::bc::Op::BitAnd: source = '&'; break;
        case ski::bc::Op::BitOr: source = '|'; break;
        case ski::bc::Op::BitXor: source = '^'; break;
        case ski::bc::Op::Shl: source = 's'; break;
        case ski::bc::Op::Shr: source = 'r'; break;
        case ski::bc::Op::Ushr: source = 'z'; break;
        default: return false;
    }
    if (result_kind == K::Int) {
        if (lhs.kind == K::Float || rhs.kind == K::Float)
            return false;
        const long long a = lhs.kind == K::Byte
                                ? static_cast<long long>(lhs.bits & 0xffu)
                                : static_cast<long long>(lhs.bits);
        const long long b = rhs.kind == K::Byte
                                ? static_cast<long long>(rhs.bits & 0xffu)
                                : static_cast<long long>(rhs.bits);
        long long result = 0;
        if ((source == 's' || source == 'r' || source == 'z') &&
            (lhs.kind == K::Byte || rhs.kind == K::Byte)) {
            if (!ski::scalar::byte_mixed_shift(
                    source, a, b, lhs.kind == K::Byte, result))
                return false;
        } else if (!ski::scalar::int_binary(source, a, b, result)) {
            return false;
        }
        out = static_cast<std::uint64_t>(result);
        return true;
    }
    if (result_kind == K::Byte) {
        if (lhs.kind != K::Byte || rhs.kind != K::Byte)
            return false;
        long long result = 0;
        if (!ski::scalar::byte_binary(
                source, static_cast<long long>(lhs.bits & 0xffu),
                static_cast<long long>(rhs.bits & 0xffu), result))
            return false;
        out = static_cast<std::uint64_t>(result & 0xff);
        return true;
    }
    if (result_kind == K::Float) {
        auto as_double = [](const ConstScalar &value) -> double {
            if (value.kind == K::Float) {
                double d = 0.0;
                std::memcpy(&d, &value.bits, sizeof(d));
                return d;
            }
            if (value.kind == K::Byte)
                return static_cast<double>(value.bits & 0xffu);
            if (value.kind == K::Int)
                return static_cast<double>(
                    static_cast<long long>(value.bits));
            return 0.0;
        };
        if (lhs.kind == K::Bool || lhs.kind == K::Char ||
            rhs.kind == K::Bool || rhs.kind == K::Char)
            return false;
        double result = 0.0;
        if (!ski::scalar::float_binary(source, as_double(lhs),
                                       as_double(rhs), result))
            return false;
        std::memcpy(&out, &result, sizeof(out));
        return true;
    }
    return false;
}

bool evaluate_constant_method_ir(const BytecodeIr &ir,
                                 const std::vector<ConstScalar> &initial,
                                 ConstScalar &result) {
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != ir.code.size() || ir.checks_return_type)
        return false;
    uint32_t fields = 0;
    if (!ski::bc::scalar_plan_flattened_method(ir, plan, fields) ||
        plan.params.size() != initial.size())
        return false;
    for (std::size_t i = 0; i < initial.size(); ++i) {
        if (i >= plan.params.size() ||
            plan.params[i].kind != initial[i].kind ||
            plan.params[i].kind == ski::bc::ScalarKind::None)
            return false;
    }
    std::vector<ConstScalar> params = initial;
    std::vector<ConstScalar> stack;
    stack.reserve(8);
    for (std::size_t pc = 0; pc < ir.code.size(); ++pc) {
        const Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        const ski::bc::ScalarOpInfo &info = plan.ops[pc];
        switch (op) {
            case ski::bc::Op::Nop:
                break;
            case ski::bc::Op::LoadNull:
                return false;
            case ski::bc::Op::LoadParam: {
                const uint32_t mapped = ski::bc::scalar_plan_ir_param_index(
                    ir, plan, ins.b);
                if (mapped == UINT32_MAX || mapped >= params.size())
                    return false;
                stack.push_back(params[mapped]);
                break;
            }
            case ski::bc::Op::LoadConst: {
                if (ins.b >= ir.consts.size())
                    return false;
                const ski::bc::Constant &constant = ir.consts[ins.b];
                if (constant.kind != ski::bc::ConstantKind::Value ||
                    !constant.value)
                    return false;
                ConstScalar value;
                if (!scalar_bits_from_value(constant.value.get(), value) ||
                    value.kind != info.result_kind)
                    return false;
                stack.push_back(value);
                break;
            }
            case ski::bc::Op::GetIndexBaseCached: {
                if (ins.b >= ir.index_ops.size() ||
                    info.result_kind == ski::bc::ScalarKind::None)
                    return false;
                const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
                if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
                    desc.base_index != 0 || desc.fields.size() != 1 ||
                    !desc.fields[0] ||
                    (!desc.slices.empty() && desc.slices[0]) ||
                    desc.field_hint < 1 || desc.field_hint > fields)
                    return false;
                const uint32_t field =
                    static_cast<uint32_t>(desc.field_hint - 1);
                if (field >= params.size() ||
                    params[field].kind != info.result_kind)
                    return false;
                stack.push_back(params[field]);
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
            case ski::bc::Op::Ushr: {
                if (stack.size() < 2)
                    return false;
                const ConstScalar rhs = stack.back();
                stack.pop_back();
                const ConstScalar lhs = stack.back();
                stack.pop_back();
                if (lhs.kind != info.lhs_kind ||
                    rhs.kind != info.rhs_kind ||
                    info.result_kind == ski::bc::ScalarKind::None)
                    return false;
                ConstScalar out;
                out.kind = info.result_kind;
                if (!scalar_const_binary(op, lhs, rhs, out.kind, out.bits))
                    return false;
                stack.push_back(out);
                break;
            }
            case ski::bc::Op::Neg: {
                if (stack.empty() || ins.flags != 0)
                    return false;
                ConstScalar value = stack.back();
                stack.pop_back();
                if (value.kind != info.lhs_kind ||
                    value.kind != info.result_kind)
                    return false;
                using K = ski::bc::ScalarKind;
                if (value.kind == K::Int) {
                    long long out = 0;
                    if (!ski::scalar::int_negate(
                            static_cast<long long>(value.bits), out))
                        return false;
                    value.bits = static_cast<std::uint64_t>(out);
                } else if (value.kind == K::Float) {
                    double d = 0.0;
                    std::memcpy(&d, &value.bits, sizeof(d));
                    double out = 0.0;
                    ski::scalar::float_negate(d, out);
                    std::memcpy(&value.bits, &out, sizeof(out));
                } else if (value.kind == K::Byte) {
                    value.bits =
                        (0u - (static_cast<unsigned>(value.bits) & 0xffu)) &
                        0xffu;
                } else {
                    return false;
                }
                stack.push_back(value);
                break;
            }
            case ski::bc::Op::BitNot: {
                if (stack.empty() || ins.flags != 0)
                    return false;
                ConstScalar value = stack.back();
                stack.pop_back();
                if (value.kind != info.lhs_kind ||
                    value.kind != info.result_kind ||
                    (value.kind != ski::bc::ScalarKind::Int &&
                     value.kind != ski::bc::ScalarKind::Byte))
                    return false;
                value.bits = ~value.bits;
                if (value.kind == ski::bc::ScalarKind::Byte)
                    value.bits &= 0xffu;
                stack.push_back(value);
                break;
            }
            case ski::bc::Op::Not: {
                if (stack.empty() || ins.flags != 0)
                    return false;
                ConstScalar value = stack.back();
                stack.pop_back();
                if (value.kind != info.lhs_kind ||
                    info.result_kind != ski::bc::ScalarKind::Bool)
                    return false;
                ConstScalar out;
                out.kind = ski::bc::ScalarKind::Bool;
                out.bits = scalar_const_truthy(value) ? 0 : 1;
                stack.push_back(out);
                break;
            }
            case ski::bc::Op::Return: {
                if (stack.size() != 1 || pc + 1 != ir.code.size())
                    return false;
                const ConstScalar value = stack.back();
                if (value.kind != plan.return_kind ||
                    value.kind != info.lhs_kind)
                    return false;
                result = value;
                return true;
            }
            default:
                return false;
        }
    }
    return false;
}

bool evaluate_constant_method_call(const function_code *method_code,
                                   const std::vector<ConstScalar> &initial,
                                   ConstScalar &result) {
    if (!method_code || method_code->variadic ||
        method_code->is_generator || !method_code->is_method ||
        method_code->generic_params.size() != 0 ||
        method_code->nparams != method_code->required_params)
        return false;
    if (!function_body_ast(const_cast<function_code *>(method_code)))
        return false;
    static SKI_THREAD_LOCAL std::unordered_set<const function_code *> active;
    if (!active.insert(method_code).second)
        return false;
    struct active_guard {
        const function_code *code;
        ~active_guard() { active.erase(code); }
    } guard{method_code};
    struct probe_suppress_guard {
        bool saved;
        probe_suppress_guard() : saved(yyerror_is_suppressed()) {
            yyerror_set_suppressed(true);
            diag_suppress_push();
        }
        ~probe_suppress_guard() {
            diag_suppress_pop();
            yyerror_set_suppressed(saved);
        }
    };
    ski::bc::BytecodeIrPtr method_ir;
    {
        probe_suppress_guard suppress;
        std::string error;
        method_ir = ski_compile_function_body(
            const_cast<function_code *>(method_code),
            method_code->package, error);
    }
    if (!method_ir)
        return false;
    return evaluate_constant_method_ir(*method_ir, initial, result);
}

/*
 * Scalarize read-only, non-escaping local structs whose fields are all
 * closed scalar types and initialized from matching scalar constants.
 *
 * `let p = Point { x: 1, y: 2 }` becomes independent field slots; reads
 * through `GET_INDEX_BASE_CACHED` become `LOAD_SLOT`.  Any slot/field escape,
 * write, capture, or non-constant initializer leaves the struct untouched so
 * the generic path keeps exact object/error semantics.
 */
bool scalarize_local_struct_slots(BytecodeIr &ir) {
    const size_t count = ir.code.size();
    if (count == 0 || ir.uses_defers || ir.has_closures ||
        !ir.upvalues.empty() || ir.uses_handlers ||
        !ir.param_patterns.empty() || !ir.patterns.empty() ||
        ir.name.rfind("<top>", 0) == 0)
        return false;

    std::vector<uint8_t> jump_targets(count + 1, 0);
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b <= count)
            jump_targets[ins.b] = 1;
    }

    std::unordered_map<uint32_t, struct_slot_sroa> candidates;
    for (size_t pc = 0; pc < count; ++pc) {
        const Instr &ins = ir.code[pc];
        if (static_cast<Op>(ins.op) != Op::NewStruct)
            continue;
        if (pc + 2 >= count || ins.b >= ir.constructs.size())
            continue;
        const Instr &define = ir.code[pc + 1];
        const Instr &pop = ir.code[pc + 2];
        if (static_cast<Op>(define.op) != Op::DefineSlot ||
            (define.flags & 1) == 0 ||
            static_cast<Op>(pop.op) != Op::Pop ||
            define.b >= ir.slots.size())
            continue;
        const ski::bc::ConstructDesc &construct = ir.constructs[ins.b];
        if (construct.is_ref || !construct.variant.empty() ||
            !construct.type_args.empty() || construct.fields.empty())
            continue;
        bool spread = false;
        for (bool item : construct.spread) {
            if (item) {
                spread = true;
                break;
            }
        }
        if (spread)
            continue;
        structtype_lookup_result lookup;
        std::string lookup_error;
        structtype_lookup_status status = structtype_lookup_type(
            construct.source.c_str(), ir.package.c_str(),
            construct.name.c_str(), lookup, lookup_error);
        if (status != STRUCTTYPE_LOOKUP_FOUND ||
            lookup.kind != STRUCTTYPE_LOOKUP_STRUCT ||
            !lookup.structure || !lookup.structure->generic_params.empty())
            continue;
        struct_def *def = lookup.structure;
        if (def->fields.empty() ||
            def->fields.size() != construct.fields.size())
            continue;
        std::unordered_map<std::string, const field_def *> by_name;
        bool fields_ok = true;
        for (const field_def &field : def->fields) {
            if (field.name.empty() ||
                ski::bc::scalar_kind_from_constraint(&field.type) ==
                    ski::bc::ScalarKind::None ||
                !by_name.emplace(field.name, &field).second) {
                fields_ok = false;
                break;
            }
        }
        if (!fields_ok)
            continue;
        const uint32_t nfields =
            static_cast<uint32_t>(construct.fields.size());
        if (pc < nfields)
            continue;
        const uint32_t init_start =
            static_cast<uint32_t>(pc) - nfields;
        std::vector<uint32_t> field_slots;
        field_slots.reserve(nfields);
        std::unordered_set<std::string> seen_fields;
        std::unordered_map<std::string, uint32_t> slot_by_name;
        for (uint32_t i = 0; i < nfields; ++i) {
            const std::string &name = construct.fields[i];
            auto field_it = by_name.find(name);
            if (name.empty() || field_it == by_name.end() ||
                !seen_fields.insert(name).second) {
                fields_ok = false;
                break;
            }
            const Instr &load = ir.code[init_start + i];
            if (static_cast<Op>(load.op) != Op::LoadConst ||
                load.b >= ir.consts.size() ||
                ir.consts[load.b].kind != ConstantKind::Value ||
                !ir.consts[load.b].value) {
                fields_ok = false;
                break;
            }
            const ski::bc::ScalarKind expected =
                ski::bc::scalar_kind_from_constraint(&field_it->second->type);
            if (expected == ski::bc::ScalarKind::None ||
                scalar_kind_from_value(ir.consts[load.b].value.get()) !=
                    expected) {
                fields_ok = false;
                break;
            }
            // Field slot index is patched after the candidate is accepted.
            field_slots.push_back(i);
            slot_by_name.emplace(name, i);
        }
        if (!fields_ok || field_slots.size() != nfields)
            continue;
        // Do not split a jump into the initialization sequence.
        bool jump_inside = false;
        for (uint32_t j = init_start; j <= pc + 2; ++j) {
            if (jump_targets[j]) {
                jump_inside = true;
                break;
            }
        }
        if (jump_inside || candidates.count(define.b))
            continue;
        struct_slot_sroa candidate;
        candidate.slot = define.b;
        candidate.init_start = init_start;
        candidate.new_struct_pc = static_cast<uint32_t>(pc);
        candidate.define_slot_pc = static_cast<uint32_t>(pc + 1);
        candidate.pop_pc = static_cast<uint32_t>(pc + 2);
        candidate.def = def;
        candidate.field_stack_positions = field_slots;
        candidate.field_slots = std::move(field_slots);
        for (uint32_t i = 0; i < nfields; ++i) {
            candidate.field_slot_by_name.emplace(
                construct.fields[i], i);
            candidate.initial_field_values.emplace(
                construct.fields[i],
                ir.consts[ir.code[init_start + i].b].value.get());
        }
        candidates.emplace(candidate.slot, std::move(candidate));
    }
    if (candidates.empty())
        return false;

    // Fold readonly value-receiver method calls on non-escaping local struct
    // literals with scalar constant fields and scalar constant arguments.
    // Only pure scalar method IR is evaluated, and any failure leaves the
    // original call untouched so diagnostics and fallback semantics stay
    // identical.  Removing the call lets the receiver SROA pass scalarize the
    // fields and makes the surrounding loop eligible for the shared plan.
    struct fold_site {
        uint32_t start = 0;
        uint32_t call = 0;
        std::vector<uint32_t> arg_pcs;
        ConstScalar result;
    };
    for (auto &entry : candidates) {
        struct_slot_sroa &candidate = entry.second;
        if (!candidate.def || candidate.initial_field_values.empty())
            continue;
        std::vector<fold_site> sites;
        std::vector<uint8_t> in_site(count, 0);
        for (size_t pc = 0; pc < count; ++pc) {
            if (in_site[pc])
                continue;
            const Instr &head = ir.code[pc];
            if (static_cast<Op>(head.op) != Op::LoadSlot ||
                head.flags != 0 || head.b != candidate.slot)
                continue;
            std::vector<uint32_t> arg_pcs;
            std::vector<ConstScalar> arg_values;
            size_t q = pc + 1;
            while (q < count) {
                const Instr &arg = ir.code[q];
                if (static_cast<Op>(arg.op) != Op::LoadConst ||
                    arg.flags != 0 || arg.b >= ir.consts.size() ||
                    ir.consts[arg.b].kind != ConstantKind::Value ||
                    !ir.consts[arg.b].value)
                    break;
                ConstScalar value;
                if (!scalar_bits_from_value(
                        ir.consts[arg.b].value.get(), value)) {
                    arg_pcs.clear();
                    arg_values.clear();
                    break;
                }
                arg_pcs.push_back(static_cast<uint32_t>(q));
                arg_values.push_back(value);
                ++q;
            }
            if (q >= count || arg_pcs.size() != arg_values.size())
                continue;
            const Instr &call = ir.code[q];
            if (static_cast<Op>(call.op) != Op::CallMethod ||
                (call.flags & 1u) != 0 ||
                call.a != arg_pcs.size() ||
                call.b >= ir.consts.size() ||
                ir.consts[call.b].kind != ConstantKind::Name)
                continue;
            bool jump_inside = false;
            for (size_t j = pc + 1; j <= q; ++j)
                if (j < jump_targets.size() && jump_targets[j]) {
                    jump_inside = true;
                    break;
                }
            if (jump_inside)
                continue;
            ski::intrusive_ptr<function_def> method =
                structtype_method(candidate.def,
                                  ir.consts[call.b].name);
            if (!method || !method->code || !method->code->is_method ||
                structtype_method_self_is_inout(method.get()) ||
                method->code->nparams !=
                    static_cast<int>(arg_values.size() + 1))
                continue;
            std::vector<ConstScalar> initial;
            initial.reserve(candidate.def->fields.size() +
                            arg_values.size());
            bool fields_ok = true;
            for (const field_def &field : candidate.def->fields) {
                auto it = candidate.initial_field_values.find(field.name);
                ConstScalar value;
                if (it == candidate.initial_field_values.end() ||
                    !scalar_bits_from_value(it->second, value)) {
                    fields_ok = false;
                    break;
                }
                initial.push_back(value);
            }
            if (!fields_ok)
                continue;
            for (const ConstScalar &arg : arg_values)
                initial.push_back(arg);
            ConstScalar result;
            if (!evaluate_constant_method_call(method->code.get(),
                                               initial, result))
                continue;
            fold_site site;
            site.start = static_cast<uint32_t>(pc);
            site.call = static_cast<uint32_t>(q);
            site.arg_pcs = std::move(arg_pcs);
            site.result = result;
            for (size_t j = pc; j <= q; ++j)
                in_site[j] = 1;
            sites.push_back(std::move(site));
            pc = q;
        }
        if (sites.empty())
            continue;
        bool safe = true;
        for (const ski::bc::StoreBackDesc &store_back :
             ir.store_back_descs) {
            if (store_back.index_desc < ir.index_ops.size()) {
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[store_back.index_desc];
                if (desc.base_kind == ski::bc::IndexBaseKind::Slot &&
                    desc.base_index == candidate.slot)
                    safe = false;
            }
        }
        for (size_t pc = 0; pc < count && safe; ++pc) {
            if (in_site[pc])
                continue;
            const Instr &ins = ir.code[pc];
            const Op op = static_cast<Op>(ins.op);
            if (op == Op::BinarySlots) {
                if (ins.a == candidate.slot ||
                    (ins.b & 0xffffu) == candidate.slot ||
                    (ins.b >> 16) == candidate.slot)
                    safe = false;
            } else if (op == Op::LoadSlot || op == Op::StoreSlot ||
                       op == Op::CompoundSlot || op == Op::IncDecSlot ||
                       op == Op::ClearSlot) {
                if (ins.b == candidate.slot)
                    safe = false;
            } else if (op == Op::DefineSlot) {
                if (ins.b == candidate.slot &&
                    pc != candidate.define_slot_pc)
                    safe = false;
            } else if (op == Op::BindName) {
                if (ins.a == candidate.slot)
                    safe = false;
            } else if (op == Op::GetIndexBaseCached ||
                       op == Op::AssignIndex ||
                       op == Op::CompoundIndex ||
                       op == Op::IncDecIndex) {
                if (ins.b >= ir.index_ops.size())
                    continue;
                const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
                if (desc.base_kind != ski::bc::IndexBaseKind::Slot ||
                    desc.base_index != candidate.slot)
                    continue;
                bool allowed = false;
                if (op == Op::GetIndexBaseCached &&
                    desc.fields.size() == 1 && desc.fields[0] &&
                    (desc.slices.empty() || !desc.slices[0]) &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].kind ==
                        ConstantKind::Value &&
                    ir.consts[desc.const_key].value &&
                    ir.consts[desc.const_key].value->type == T_string) {
                    const std::string &field_name =
                        ((const struct string_value_t *)
                             ir.consts[desc.const_key].value.get())
                            ->value;
                    allowed = candidate.field_slot_by_name.contains(
                        field_name);
                }
                if (!allowed)
                    safe = false;
            }
        }
        if (!safe)
            continue;
        for (const fold_site &site : sites) {
            value_t *boxed = box_scalar_const(site.result);
            if (!boxed)
                continue;
            Constant constant;
            constant.kind = ConstantKind::Value;
            constant.value = std::shared_ptr<value_t>(
                boxed, [](value_t *value) { freeval(value); });
            uint32_t value_index =
                static_cast<uint32_t>(ir.consts.size());
            ir.consts.push_back(std::move(constant));
            Instr load;
            load.op = static_cast<uint8_t>(Op::LoadConst);
            load.flags = 0;
            load.a = 0;
            load.b = value_index;
            ir.code[site.start] = load;
            for (uint32_t pc : site.arg_pcs) {
                Instr nop;
                nop.op = static_cast<uint8_t>(Op::Nop);
                ir.code[pc] = nop;
            }
            Instr nop;
            nop.op = static_cast<uint8_t>(Op::Nop);
            ir.code[site.call] = nop;
        }
    }

    // A field store / escape / alias disqualifies the candidate slot.
    for (const ski::bc::StoreBackDesc &store_back : ir.store_back_descs) {
        if (store_back.index_desc < ir.index_ops.size()) {
            const ski::bc::IndexDesc &desc =
                ir.index_ops[store_back.index_desc];
            if (desc.base_kind == ski::bc::IndexBaseKind::Slot)
                candidates.erase(desc.base_index);
        }
    }
    for (size_t pc = 0; pc < count; ++pc) {
        const Instr &ins = ir.code[pc];
        const Op op = static_cast<Op>(ins.op);
        auto reject_slot = [&](uint32_t slot) {
            candidates.erase(slot);
        };
        switch (op) {
            case Op::BinarySlots:
                reject_slot(ins.a);
                reject_slot(ins.b & 0xffffu);
                reject_slot(ins.b >> 16);
                break;
            default:
                break;
        }
        // Handle slot-referencing opcodes that are not the initial define.
        if (op == Op::LoadSlot || op == Op::StoreSlot ||
            op == Op::CompoundSlot || op == Op::IncDecSlot ||
            op == Op::ClearSlot) {
            reject_slot(ins.b);
        } else if (op == Op::DefineSlot) {
            for (auto it = candidates.begin(); it != candidates.end();) {
                if (it->first == ins.b &&
                    pc != it->second.define_slot_pc)
                    it = candidates.erase(it);
                else
                    ++it;
            }
        } else if (op == Op::BindName && ins.a != UINT16_MAX) {
            reject_slot(ins.a);
        }
        auto check_index_desc = [&](uint32_t desc_index, Op op_kind,
                                    const Instr &instr) {
            if (desc_index >= ir.index_ops.size())
                return;
            const ski::bc::IndexDesc &desc = ir.index_ops[desc_index];
            if (desc.base_kind != ski::bc::IndexBaseKind::Slot)
                return;
            auto it = candidates.find(desc.base_index);
            if (it == candidates.end())
                return;
            bool allowed = false;
            if (op_kind == Op::GetIndexBaseCached &&
                desc.fields.size() == 1 && desc.fields[0] &&
                (desc.slices.empty() || !desc.slices[0]) &&
                desc.const_key < ir.consts.size() &&
                ir.consts[desc.const_key].kind == ConstantKind::Value &&
                ir.consts[desc.const_key].value &&
                ir.consts[desc.const_key].value->type == T_string) {
                const std::string &field_name =
                    ((const struct string_value_t *)
                         ir.consts[desc.const_key].value.get())
                        ->value;
                allowed = it->second.field_slot_by_name.contains(field_name);
                (void)instr;
            }
            if (!allowed)
                candidates.erase(it);
        };
        if (op == Op::GetIndexBaseCached || op == Op::AssignIndex ||
            op == Op::CompoundIndex || op == Op::IncDecIndex)
            check_index_desc(ins.b, op, ins);
    }
    if (candidates.empty())
        return false;

    // Allocate scalar field slots and populate compiler slot hints.
    for (auto &entry : candidates) {
        struct_slot_sroa &candidate = entry.second;
        const Instr &new_struct = ir.code[candidate.new_struct_pc];
        const ski::bc::ConstructDesc &construct =
            ir.constructs[new_struct.b];
        structtype_lookup_result lookup;
        std::string lookup_error;
        if (structtype_lookup_type(construct.source.c_str(),
                                   ir.package.c_str(),
                                   construct.name.c_str(), lookup,
                                   lookup_error) !=
                STRUCTTYPE_LOOKUP_FOUND ||
            lookup.kind != STRUCTTYPE_LOOKUP_STRUCT ||
            !lookup.structure)
            continue;
        struct_def *def = lookup.structure;
        std::unordered_map<std::string, uint32_t> slot_by_field;
        for (const field_def &field : def->fields) {
            ski::bc::SlotDesc slot;
            slot.name = ir.slots[candidate.slot].name + "." + field.name;
            slot.type = copy_type_constraint(&field.type);
            slot.is_const = ir.slots[candidate.slot].is_const;
            const uint32_t index = static_cast<uint32_t>(ir.slots.size());
            ir.slots.push_back(std::move(slot));
            slot_by_field.emplace(field.name, index);
            while (ir.scalar_plan.slots.size() < ir.slots.size()) {
                ski::bc::ScalarSlotInfo hint;
                hint.index = static_cast<uint32_t>(
                    ir.scalar_plan.slots.size());
                ir.scalar_plan.slots.push_back(hint);
            }
            ir.scalar_plan.slots[index].kind =
                ski::bc::scalar_kind_from_constraint(&field.type);
            ir.scalar_plan.slots[index].immutable =
                ir.slots[index].is_const;
        }
        candidate.field_slots.clear();
        candidate.field_slot_by_name.clear();
        for (const std::string &name : construct.fields) {
            auto it = slot_by_field.find(name);
            if (it == slot_by_field.end()) {
                candidate.field_slots.clear();
                break;
            }
            candidate.field_slots.push_back(it->second);
            candidate.field_slot_by_name.emplace(name, it->second);
        }
    }
    for (auto it = candidates.begin(); it != candidates.end();) {
        if (it->second.field_slots.size() !=
                it->second.field_stack_positions.size() ||
            it->second.field_slot_by_name.empty())
            it = candidates.erase(it);
        else
            ++it;
    }
    if (candidates.empty())
        return false;

    std::vector<uint32_t> old_to_new(count + 1, 0);
    std::vector<std::pair<size_t, uint32_t>> jump_patches;
    std::vector<Instr> new_code;
    std::vector<ski::bc::SourceLoc> new_locs;
    new_code.reserve(count + candidates.size() * 4);
    new_locs.reserve(count + candidates.size() * 4);
    for (size_t pc = 0; pc < count;) {
        const Instr &ins = ir.code[pc];
        const Op op = static_cast<Op>(ins.op);
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc{};
        bool handled_init = false;
        for (const auto &entry : candidates) {
            const struct_slot_sroa &candidate = entry.second;
            if (pc != candidate.init_start)
                continue;
            const uint32_t start_new =
                static_cast<uint32_t>(new_code.size());
            for (uint32_t i = 0; i < candidate.field_slots.size(); ++i) {
                const Instr &load = ir.code[pc + i];
                new_code.push_back(load);
                new_locs.push_back(
                    pc + i < ir.locs.size() ? ir.locs[pc + i]
                                            : ski::bc::SourceLoc{});
                Instr define;
                define.op = static_cast<uint8_t>(Op::DefineSlot);
                define.flags = 1;
                define.a = 0;
                define.b = candidate.field_slots[i];
                new_code.push_back(define);
                new_locs.push_back(loc);
                Instr pop;
                pop.op = static_cast<uint8_t>(Op::Pop);
                pop.flags = 0;
                pop.a = 0;
                pop.b = 0;
                new_code.push_back(pop);
                new_locs.push_back(loc);
            }
            for (uint32_t j = candidate.init_start;
                 j <= candidate.pop_pc; ++j)
                old_to_new[j] = start_new;
            pc = candidate.pop_pc + 1;
            handled_init = true;
            break;
        }
        if (handled_init)
            continue;
        old_to_new[pc] = static_cast<uint32_t>(new_code.size());
        Instr rewritten = ins;
        if (op == Op::GetIndexBaseCached && ins.b < ir.index_ops.size()) {
            const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
            if (desc.base_kind == ski::bc::IndexBaseKind::Slot) {
                auto cand_it = candidates.find(desc.base_index);
                if (cand_it != candidates.end() &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].kind ==
                        ConstantKind::Value &&
                    ir.consts[desc.const_key].value &&
                    ir.consts[desc.const_key].value->type == T_string) {
                    const std::string &field_name =
                        ((const struct string_value_t *)
                             ir.consts[desc.const_key].value.get())
                            ->value;
                    auto slot_it =
                        cand_it->second.field_slot_by_name.find(field_name);
                    if (slot_it !=
                        cand_it->second.field_slot_by_name.end()) {
                        rewritten.op =
                            static_cast<uint8_t>(Op::LoadSlot);
                        rewritten.flags = 0;
                        rewritten.a = 0;
                        rewritten.b = slot_it->second;
                    }
                }
            }
        }
        const size_t new_index = new_code.size();
        new_code.push_back(rewritten);
        new_locs.push_back(loc);
        if (op_has_jump_target(op))
            jump_patches.emplace_back(new_index, ins.b);
        ++pc;
    }
    old_to_new[count] = static_cast<uint32_t>(new_code.size());
    for (const auto &patch : jump_patches) {
        if (patch.second > count) {
            // Leave malformed jumps to the verifier.
            continue;
        }
        new_code[patch.first].b = old_to_new[patch.second];
    }
    ir.code = std::move(new_code);
    ir.locs = std::move(new_locs);
    ir.uses_slots = true;
    return true;
}

void optimize_ir(BytecodeIr &ir) {
    if (!bytecode_optimization_enabled())
        return;
    thread_jumps(ir);
    fold_constant_jumps(ir);
    eliminate_unreachable(ir);
    fuse_slot_operations(ir);
    fuse_compound_assignments(ir);
    remove_nops(ir);
}

bool constant_is_self(const BytecodeIr &ir, uint32_t index) {
    return index < ir.consts.size() &&
           ir.consts[index].kind == ConstantKind::Name &&
           ir.consts[index].name == "self";
}

bool index_writes_self(const ski::bc::IndexDesc &desc) {
    if (desc.base_kind == ski::bc::IndexBaseKind::Param)
        return desc.base_index == 0;
    if (desc.base_kind == ski::bc::IndexBaseKind::Name)
        return desc.base_name == "self";
    return false;
}

/*
 * A plain `&self` body only needs receiver write-back when it can change its
 * `self` parameter.  Closures, defers, handlers, and non-direct parameter
 * frames can reach the receiver through hidden state, so they stay on the
 * generic token path.  Everything else is checked directly on bytecode:
 * parameter stores, field/index writes rooted at `self`, and nested `&self`
 * write-backs all target either parameter 0 or the `self` name.
 */
bool bytecode_ir_inout_self_unchanged(const BytecodeIr &ir) {
    if (!ir.inout_receiver || ir.suppress_inout_capture)
        return false;
    if (!ir.params_direct || ir.has_closures || ir.uses_defers ||
        ir.uses_handlers)
        return false;
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        switch (op) {
            case Op::StoreParam:
            case Op::CompoundParam:
            case Op::IncDecParam:
                if (ins.b == 0)
                    return false;
                break;
            case Op::StoreName:
            case Op::CompoundName:
            case Op::IncDecName:
            case Op::StoreGlobal:
            case Op::CompoundGlobal:
            case Op::IncDecGlobal:
                if (constant_is_self(ir, ins.b))
                    return false;
                break;
            case Op::AssignIndex:
            case Op::CompoundIndex:
            case Op::IncDecIndex:
                if (ins.b < ir.index_ops.size() &&
                    index_writes_self(ir.index_ops[ins.b]))
                    return false;
                break;
            case Op::StoreBack:
            case Op::StoreResultBack:
                if (ins.flags == 1 && ins.b == 0)
                    return false;
                if ((ins.flags == 3 || ins.flags == 4) &&
                    constant_is_self(ir, ins.b))
                    return false;
                break;
            case Op::StoreBackPlace:
            case Op::StoreResultBackPlace:
                if (ins.b < ir.store_back_descs.size()) {
                    uint32_t desc = ir.store_back_descs[ins.b].index_desc;
                    if (desc < ir.index_ops.size() &&
                        index_writes_self(ir.index_ops[desc]))
                        return false;
                }
                break;
            default:
                break;
        }
    }
    return true;
}

} // namespace

bool finalize_ir(ski::bc::BytecodeIr &ir, std::string &error) {

    optimize_ir(ir);
    scalarize_local_struct_slots(ir);
    remove_nops(ir);
    ir.call_method_ic.assign(ir.code.size(),
                                ski::bc::MethodCallCacheEntry{});
    uint32_t max_stack = 0;
    if (!ski::bc::verify(ir, error, &max_stack))
        return false;
    ir.max_stack = max_stack;
    ir.returns_exact = bytecode_ir_returns_exact(ir);
    ir.inout_self_unchanged = bytecode_ir_inout_self_unchanged(ir);
    ski::bc::build_scalar_plan(ir);

    ir.slots_direct_safe = true;
    return true;
}
