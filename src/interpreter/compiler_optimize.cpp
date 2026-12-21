#include "compiler_optimize.h"

#include "value_ops.h"
#include "verifier.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

using ski::bc::Constant;
using ski::bc::ConstantKind;
using ski::bc::Instr;
using ski::bc::Op;
using ski::bc::Proto;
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

void thread_jumps(Proto &proto) {
    const size_t count = proto.code.size();
    for (size_t pc = 0; pc < count; ++pc) {
        Instr &ins = proto.code[pc];
        const Op op = static_cast<Op>(ins.op);
        if (!op_is_threadable_jump(op))
            continue;
        uint32_t target = ins.b;
        for (int depth = 0; depth < 64 && target < count; ++depth) {
            if (static_cast<Op>(proto.code[target].op) != Op::Jump)
                break;
            const uint32_t next = proto.code[target].b;
            if (next == target)
                break;
            target = next;
        }
        ins.b = target;
    }
}

void eliminate_unreachable(Proto &proto) {
    const size_t count = proto.code.size();
    if (count == 0)
        return;

    /*
     * The verifier performs a linear handler-balance pass over the whole
     * instruction stream, including unreachable handler-closing opcodes.
     * Keep those protos intact rather than removing bookkeeping instructions
     * that the runtime never executes but verification still requires.
     */
    for (const Instr &ins : proto.code) {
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
        const Instr &ins = proto.code[pc];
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
        Instr ins = proto.code[pc];
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op))
            ins.b = new_pc[ins.b < count ? ins.b : count];
        code.push_back(ins);
        if (pc < proto.locs.size())
            locs.push_back(proto.locs[pc]);
        else
            locs.push_back(SourceLoc());
    }
    proto.code = std::move(code);
    proto.locs = std::move(locs);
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

void fuse_slot_operations(Proto &proto) {
    const size_t count = proto.code.size();
    if (count < 4)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : proto.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    for (size_t i = 0; i + 3 < count; ++i) {
        if (target[i + 1] || target[i + 2] || target[i + 3])
            continue;
        auto fusable_dest = [&](uint32_t dest) {
            return dest < proto.slots.size() &&
                   !proto.slots[dest].is_const &&
                   proto.slots[dest].type.kind == TYPE_ANY;
        };
        const Op first = static_cast<Op>(proto.code[i].op);
        const Op second = static_cast<Op>(proto.code[i + 1].op);
        const Op operation = static_cast<Op>(proto.code[i + 2].op);
        const Op store = static_cast<Op>(proto.code[i + 3].op);
        if (store != Op::StoreSlot || !op_is_binary_arith(operation))
            continue;

        if (first == Op::LoadSlot && second == Op::LoadSlot) {
            const uint32_t left = proto.code[i].b;
            const uint32_t right = proto.code[i + 1].b;
            const uint32_t dest = proto.code[i + 3].b;
            if (left > UINT16_MAX || right > UINT16_MAX ||
                dest > UINT16_MAX || !fusable_dest(dest))
                continue;
            Instr fused;
            fused.op = static_cast<uint8_t>(Op::BinarySlots);
            fused.flags = proto.code[i + 2].op;
            fused.a = static_cast<uint16_t>(left);
            fused.b = right | (dest << 16);
            proto.code[i] = fused;
            for (size_t j = i + 1; j <= i + 3; ++j)
                proto.code[j].op = static_cast<uint8_t>(Op::Nop);
            i += 3;
            continue;
        }

        if (first == Op::LoadSlot && second == Op::LoadConst) {
            const uint32_t slot = proto.code[i].b;
            const uint32_t dest = proto.code[i + 3].b;
            if (slot > UINT16_MAX || dest != slot || !fusable_dest(dest))
                continue;
            Instr fused;
            fused.op = static_cast<uint8_t>(Op::BinarySlotConst);
            fused.flags = proto.code[i + 2].op;
            fused.a = static_cast<uint16_t>(slot);
            fused.b = proto.code[i + 1].b;
            proto.code[i] = fused;
            for (size_t j = i + 1; j <= i + 3; ++j)
                proto.code[j].op = static_cast<uint8_t>(Op::Nop);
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

bool op_rhs_stack_effect(const Proto &proto, const Instr &ins,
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
            if (ins.b >= proto.consts.size() ||
                proto.consts[ins.b].kind != ConstantKind::Value ||
                !proto.consts[ins.b].value)
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadNull:
            pop = 0;
            push = 1;
            return true;
        case Op::LoadSlot:
            if (ins.flags != 0 || ins.b >= proto.slots.size())
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadParam:
            if (ins.flags != 0 || ins.b >= proto.param_names.size())
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::LoadGlobal:
            if (!allow_global || ins.flags != 0 ||
                ins.b >= proto.consts.size() ||
                proto.consts[ins.b].kind != ConstantKind::Name)
                return false;
            pop = 0;
            push = 1;
            return true;
        case Op::GetIndexBaseCached: {
            if (!allow_index || ins.b >= proto.index_ops.size())
                return false;
            const ski::bc::IndexDesc &desc = proto.index_ops[ins.b];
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
            if (ins.b >= proto.index_read_ic.size())
                return false;
            pop = 2;
            push = 1;
            return true;
        case Op::GetFieldName:
            if (ins.b >= proto.consts.size() ||
                proto.consts[ins.b].kind != ConstantKind::Name)
                return false;
            pop = 1;
            push = 1;
            return true;
        case Op::GetFieldOrEnum:
            if (ins.b >= proto.field_or_enum.size())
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
            if (ins.b >= proto.constructs.size())
                return false;
            const size_t fields =
                proto.constructs[ins.b].fields.size();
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
            if (ins.a >= static_cast<uint32_t>(INT32_MAX - 1) ||
                ins.b >= proto.consts.size() ||
                proto.consts[ins.b].kind != ConstantKind::Name)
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
            if (ins.b >= proto.consts.size() ||
                proto.consts[ins.b].kind != ConstantKind::Type)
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

void fuse_compound_assignments(Proto &proto) {
    const size_t count = proto.code.size();
    if (count < 4)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : proto.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    const bool local_safe =
        !proto.has_closures && !proto.uses_defers && !proto.uses_handlers;
    for (size_t i = 0; i + 3 < count; ++i) {
        const Instr &head = proto.code[i];
        const Op head_op = static_cast<Op>(head.op);

        if (head_op == Op::LoadSlot && head.flags == 0 && local_safe) {
            const uint32_t slot = head.b;
            if (slot >= proto.slots.size() ||
                proto.slots[slot].is_const ||
                proto.slots[slot].type.kind != TYPE_ANY)
                continue;
            int height = 0;
            const size_t limit = std::min(count - 1, i + 20);
            for (size_t e = i + 1; e < limit; ++e) {
                if (target[e] || target[e + 1])
                    break;
                uint8_t opch = 0;
                const Op cur_op = static_cast<Op>(proto.code[e].op);
                if (height == 1 && proto.code[e].flags == 0 &&
                    op_binary_char(cur_op, opch) &&
                    static_cast<Op>(proto.code[e + 1].op) ==
                        Op::StoreSlot &&
                    proto.code[e + 1].flags == 0 &&
                    proto.code[e + 1].b == slot) {
                    Instr fused_ins;
                    fused_ins.op = static_cast<uint8_t>(Op::CompoundSlot);
                    fused_ins.flags = static_cast<uint8_t>(
                        opch | ski::bc::kInstrFlagBinaryAssign);
                    fused_ins.a = 0;
                    fused_ins.b = slot;
                    proto.code[e] = fused_ins;
                    proto.code[i].op = static_cast<uint8_t>(Op::Nop);
                    proto.code[e + 1].op =
                        static_cast<uint8_t>(Op::Nop);
                    i = e + 1;
                    break;
                }
                int pop = 0;
                int push = 0;
                if (!op_rhs_stack_effect(proto, proto.code[e], pop,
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

        if (head_op == Op::LoadGlobal && head.flags == 0 &&
            head.b < proto.consts.size() &&
            proto.consts[head.b].kind == ConstantKind::Name &&
            i + 3 < count) {
            if (target[i + 1] || target[i + 2] || target[i + 3])
                continue;
            const Instr &rhs = proto.code[i + 1];
            if (rhs.flags != 0)
                continue;
            const Op rhs_op = static_cast<Op>(rhs.op);
            bool pure_rhs = false;
            if (rhs_op == Op::LoadConst) {
                pure_rhs = rhs.b < proto.consts.size() &&
                           proto.consts[rhs.b].kind ==
                               ConstantKind::Value &&
                           proto.consts[rhs.b].value != nullptr;
            } else if (rhs_op == Op::LoadNull) {
                pure_rhs = true;
            }
            if (!pure_rhs)
                continue;
            const Instr &bin = proto.code[i + 2];
            uint8_t opch = 0;
            if (bin.flags != 0 ||
                !op_binary_char(static_cast<Op>(bin.op), opch))
                continue;
            const Instr &store = proto.code[i + 3];
            if (static_cast<Op>(store.op) != Op::StoreGlobal ||
                store.flags != 0 || store.a != head.a ||
                store.b >= proto.consts.size() ||
                proto.consts[store.b].kind != ConstantKind::Name)
                continue;
            if (proto.consts[store.b].name !=
                proto.consts[head.b].name)
                continue;
            Instr fused_ins;
            fused_ins.op = static_cast<uint8_t>(Op::CompoundGlobal);
            fused_ins.flags = static_cast<uint8_t>(
                opch | ski::bc::kInstrFlagBinaryAssign);
            fused_ins.a = store.a;
            fused_ins.b = store.b;
            proto.code[i + 2] = fused_ins;
            proto.code[i].op = static_cast<uint8_t>(Op::Nop);
            proto.code[i + 3].op = static_cast<uint8_t>(Op::Nop);
            i += 3;
            continue;
        }
    }
}
void fold_constant_jumps(Proto &proto) {
    const size_t count = proto.code.size();
    if (count < 2)
        return;

    std::vector<uint8_t> target(count, 0);
    for (const Instr &ins : proto.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op_has_jump_target(op) && ins.b < count)
            target[ins.b] = 1;
    }

    for (size_t i = 0; i + 1 < count; ++i) {
        const Op value_op = static_cast<Op>(proto.code[i].op);
        if (target[i + 1] ||
            (value_op != Op::LoadConst && value_op != Op::LoadNull))
            continue;
        const Op jump = static_cast<Op>(proto.code[i + 1].op);
        if (jump != Op::JumpIfFalse && jump != Op::JumpIfTrue)
            continue;
        bool truth = false;
        if (value_op == Op::LoadConst) {
            if (proto.code[i].b >= proto.consts.size())
                continue;
            const Constant &constant = proto.consts[proto.code[i].b];
            if (constant.kind != ConstantKind::Value)
                continue;
            truth = constant.value ? truthy(constant.value.get()) : false;
        }
        const bool jump_true = jump == Op::JumpIfTrue;
        const bool taken = jump_true ? truth : !truth;
        if (taken) {
            Instr branch = proto.code[i + 1];
            branch.op = static_cast<uint8_t>(Op::Jump);
            branch.flags = 0;
            branch.a = 0;
            proto.code[i] = branch;
            if (i < proto.locs.size() && i + 1 < proto.locs.size())
                proto.locs[i] = proto.locs[i + 1];
        } else {
            proto.code[i].op = static_cast<uint8_t>(Op::Nop);
        }
        proto.code[i + 1].op = static_cast<uint8_t>(Op::Nop);
        ++i;
    }
}

void remove_nops(Proto &proto) {
    const size_t count = proto.code.size();
    std::vector<uint32_t> new_pc(count + 1, 0);
    uint32_t kept = 0;
    for (size_t pc = 0; pc < count; ++pc) {
        new_pc[pc] = kept;
        if (static_cast<Op>(proto.code[pc].op) != Op::Nop)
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
        const Op op = static_cast<Op>(proto.code[pc].op);
        if (op == Op::Nop)
            continue;
        Instr ins = proto.code[pc];
        if (op_has_jump_target(op))
            ins.b = new_pc[ins.b < count ? ins.b : count];
        code.push_back(ins);
        if (pc < proto.locs.size())
            locs.push_back(proto.locs[pc]);
        else
            locs.push_back(SourceLoc());
    }
    proto.code = std::move(code);
    proto.locs = std::move(locs);
}

void optimize_proto(Proto &proto) {
    if (!bytecode_optimization_enabled())
        return;
    thread_jumps(proto);
    fold_constant_jumps(proto);
    eliminate_unreachable(proto);
    fuse_slot_operations(proto);
    fuse_compound_assignments(proto);
    remove_nops(proto);
}

bool constant_is_self(const Proto &proto, uint32_t index) {
    return index < proto.consts.size() &&
           proto.consts[index].kind == ConstantKind::Name &&
           proto.consts[index].name == "self";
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
bool proto_inout_self_unchanged(const Proto &proto) {
    if (!proto.inout_receiver || proto.suppress_inout_capture)
        return false;
    if (!proto.params_direct || proto.has_closures || proto.uses_defers ||
        proto.uses_handlers)
        return false;
    for (const Instr &ins : proto.code) {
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
                if (constant_is_self(proto, ins.b))
                    return false;
                break;
            case Op::AssignIndex:
            case Op::CompoundIndex:
            case Op::IncDecIndex:
                if (ins.b < proto.index_ops.size() &&
                    index_writes_self(proto.index_ops[ins.b]))
                    return false;
                break;
            case Op::StoreBack:
            case Op::StoreResultBack:
                if (ins.flags == 1 && ins.b == 0)
                    return false;
                if ((ins.flags == 3 || ins.flags == 4) &&
                    constant_is_self(proto, ins.b))
                    return false;
                break;
            case Op::StoreBackPlace:
            case Op::StoreResultBackPlace:
                if (ins.b < proto.store_back_descs.size()) {
                    uint32_t desc = proto.store_back_descs[ins.b].index_desc;
                    if (desc < proto.index_ops.size() &&
                        index_writes_self(proto.index_ops[desc]))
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

bool proto_returns_exact(const ski::bc::Proto &proto) {
    if (!proto.checks_return_type)
        return false;
    bool saw_return = false;
    for (const Instr &ins : proto.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op == Op::TailCall)
            return false;
        if (op == Op::Return) {
            if ((ins.flags & ski::bc::kInstrFlagReturnExact) == 0)
                return false;
            saw_return = true;
        }
    }
    return saw_return;
}

bool finalize_proto(ski::bc::Proto &proto, std::string &error) {

    optimize_proto(proto);
    proto.call_method_ic.assign(proto.code.size(),
                                ski::bc::MethodCallCacheEntry{});
    uint32_t max_stack = 0;
    if (!ski::bc::verify(proto, error, &max_stack))
        return false;
    proto.max_stack = max_stack;
    proto.returns_exact = proto_returns_exact(proto);
    proto.inout_self_unchanged = proto_inout_self_unchanged(proto);

    proto.slots_direct_safe = true;
    return true;
}
