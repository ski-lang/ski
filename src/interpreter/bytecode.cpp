#include "bytecode.h"

#include "opt_stats.h"

#include <deque>
#include <iomanip>
#include <sstream>

namespace ski {
namespace bc {

ScalarKind scalar_kind_from_constraint(const struct type_constraint *type) {
    if (!type || type->nullable)
        return ScalarKind::None;
    switch (type->kind) {
        case TYPE_INT: return ScalarKind::Int;
        case TYPE_FLOAT: return ScalarKind::Float;
        case TYPE_BOOL: return ScalarKind::Bool;
        case TYPE_CHAR: return ScalarKind::Char;
        case TYPE_BYTE: return ScalarKind::Byte;
        default: return ScalarKind::None;
    }
}

const char *op_name(Op op) {
    switch (op) {
        case Op::Nop: return "NOP";
        case Op::LoadNull: return "LOAD_NULL";
        case Op::LoadConst: return "LOAD_CONST";
        case Op::LoadName: return "LOAD_NAME";
        case Op::StoreName: return "STORE_NAME";
        case Op::CompoundName: return "COMPOUND_NAME";
        case Op::IncDecName: return "INCDEC_NAME";
        case Op::LoadGlobal: return "LOAD_GLOBAL";
        case Op::StoreGlobal: return "STORE_GLOBAL";
        case Op::CompoundGlobal: return "COMPOUND_GLOBAL";
        case Op::IncDecGlobal: return "INCDEC_GLOBAL";
        case Op::DefineName: return "DEFINE_NAME";
        case Op::CheckRedefine: return "CHECK_REDEFINE";
        case Op::LoadParam: return "LOAD_PARAM";
        case Op::StoreParam: return "STORE_PARAM";
        case Op::CompoundParam: return "COMPOUND_PARAM";
        case Op::IncDecParam: return "INCDEC_PARAM";
        case Op::DefineSlot: return "DEFINE_SLOT";
        case Op::LoadSlot: return "LOAD_SLOT";
        case Op::StoreSlot: return "STORE_SLOT";
        case Op::CompoundSlot: return "COMPOUND_SLOT";
        case Op::IncDecSlot: return "INCDEC_SLOT";
        case Op::BinarySlots: return "BINARY_SLOTS";
        case Op::BinarySlotConst: return "BINARY_SLOT_CONST";
        case Op::ClearSlot: return "CLEAR_SLOT";
        case Op::LoadUpvalue: return "LOAD_UPVALUE";
        case Op::StoreUpvalue: return "STORE_UPVALUE";
        case Op::CompoundUpvalue: return "COMPOUND_UPVALUE";
        case Op::IncDecUpvalue: return "INCDEC_UPVALUE";
        case Op::Pop: return "POP";
        case Op::Dup: return "DUP";
        case Op::Swap: return "SWAP";
        case Op::Add: return "ADD";
        case Op::Sub: return "SUB";
        case Op::Mul: return "MUL";
        case Op::Div: return "DIV";
        case Op::Mod: return "MOD";
        case Op::Neg: return "NEG";
        case Op::BitAnd: return "BIT_AND";
        case Op::BitOr: return "BIT_OR";
        case Op::BitXor: return "BIT_XOR";
        case Op::Shl: return "SHL";
        case Op::Shr: return "SHR";
        case Op::Ushr: return "USHR";
        case Op::BitNot: return "BIT_NOT";
        case Op::Not: return "NOT";
        case Op::CmpEq: return "CMP_EQ";
        case Op::CmpNe: return "CMP_NE";
        case Op::CmpLt: return "CMP_LT";
        case Op::CmpLe: return "CMP_LE";
        case Op::CmpGt: return "CMP_GT";
        case Op::CmpGe: return "CMP_GE";
        case Op::CmpJump: return "CMP_JUMP";
        case Op::IsType: return "IS_TYPE";
        case Op::CheckType: return "CHECK_TYPE";
        case Op::Jump: return "JUMP";
        case Op::JumpIfFalse: return "JUMP_IF_FALSE";
        case Op::JumpIfTrue: return "JUMP_IF_TRUE";
        case Op::NewList: return "NEW_LIST";
        case Op::NewDict: return "NEW_DICT";
        case Op::GetIndex: return "GET_INDEX";
        case Op::GetIndexCached: return "GET_INDEX_CACHED";
        case Op::GetIndexBaseCached: return "GET_INDEX_BASE_CACHED";
        case Op::GetField: return "GET_FIELD";
        case Op::GetFieldName: return "GET_FIELD_NAME";
        case Op::GetFieldOrEnum: return "GET_FIELD_OR_ENUM";
        case Op::IterNew: return "ITER_NEW";
        case Op::IterNext: return "ITER_NEXT";
        case Op::IterEnd: return "ITER_END";
        case Op::SwitchCheck: return "SWITCH_CHECK";
        case Op::CaseMatch: return "CASE_MATCH";
        case Op::MatchBegin: return "MATCH_BEGIN";
        case Op::MatchTest: return "MATCH_TEST";
        case Op::MatchBind: return "MATCH_BIND";
        case Op::AssignIndex: return "ASSIGN_INDEX";
        case Op::CompoundIndex: return "COMPOUND_INDEX";
        case Op::IncDecIndex: return "INCDEC_INDEX";
        case Op::Yield: return "YIELD";
        case Op::Fail: return "FAIL";
        case Op::Pass: return "PASS";
        case Op::Recover: return "RECOVER";
        case Op::PushFailHandler: return "PUSH_FAIL_HANDLER";
        case Op::PushRecoverHandler: return "PUSH_RECOVER_HANDLER";
        case Op::PopHandler: return "POP_HANDLER";
        case Op::PopHandlers: return "POP_HANDLERS";
        case Op::CheckResult: return "CHECK_RESULT";
        case Op::BindName: return "BIND_NAME";
        case Op::EnterHandlerBody: return "ENTER_HANDLER_BODY";
        case Op::LeaveHandlerBody: return "LEAVE_HANDLER_BODY";
        case Op::DeferPush: return "DEFER_PUSH";
        case Op::NewStruct: return "NEW_STRUCT";
        case Op::NewEnum: return "NEW_ENUM";
        case Op::DeclareStruct: return "DECLARE_STRUCT";
        case Op::DeclareEnum: return "DECLARE_ENUM";
        case Op::DeclareProtocol: return "DECLARE_PROTOCOL";
        case Op::DeclareImpl: return "DECLARE_IMPL";
        case Op::Closure: return "CLOSURE";
        case Op::BindFunc: return "BIND_FUNC";
        case Op::BindTypeArgs: return "BIND_TYPE_ARGS";
        case Op::CallSpread: return "CALL_SPREAD";
        case Op::DeclarePackage: return "DECLARE_PACKAGE";
        case Op::Import: return "IMPORT";
        case Op::Call: return "CALL";
        case Op::CallMethod: return "CALL_METHOD";
        case Op::StoreBack: return "STORE_BACK";
        case Op::StoreBackPlace: return "STORE_BACK_PLACE";
        case Op::StoreResultBack: return "STORE_RESULT_BACK";
        case Op::StoreResultBackPlace: return "STORE_RESULT_BACK_PLACE";
        case Op::ListAppendSelf: return "LIST_APPEND_SELF";
        case Op::ListConcatSelf: return "LIST_CONCAT_SELF";
        case Op::StringAppendSelf: return "STRING_APPEND_SELF";
        case Op::TailCall: return "TAIL_CALL";
        case Op::Return: return "RETURN";
        case Op::PushScope: return "PUSH_SCOPE";
        case Op::PopScope: return "POP_SCOPE";
        case Op::ControlBreak: return "CONTROL_BREAK";
        case Op::ControlContinue: return "CONTROL_CONTINUE";
        case Op::RuntimeError: return "RUNTIME_ERROR";
        case Op::ExportName: return "EXPORT_NAME";
        case Op::Count: break;
    }
    return "?";
}

namespace {

std::string constant_brief(const Constant &c) {
    switch (c.kind) {
        case ConstantKind::Value:
            return c.value ? value_to_string(c.value.get()) : "null";
        case ConstantKind::Name:
            return c.name;
        case ConstantKind::Type:
            return "<type>";
        case ConstantKind::Function:
            return c.function ? c.function->name : "<function>";
    }
    return "?";
}

} // namespace

bool bytecode_ir_may_suspend(const BytecodeIr &ir) {
    if (ir.is_generator)
        return true;
    for (const Instr &ins : ir.code) {
        if (ins.op == static_cast<uint8_t>(Op::Yield))
            return true;
    }
    return false;
}

std::string disassemble(const BytecodeIr &ir) {
    std::ostringstream out;
    out << "ir " << (ir.name.empty() ? "<anonymous>" : ir.name)
        << " params=" << ir.nparams
        << " required=" << ir.required_params
        << " locals=" << ir.nlocals
        << " max_stack=" << ir.max_stack << "\n";

    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const Instr &ins = ir.code[pc];
        const SourceLoc &loc =
            pc < ir.locs.size() ? ir.locs[pc] : SourceLoc();
        out << std::setw(5) << pc << "  "
            << std::setw(18) << std::left << op_name(static_cast<Op>(ins.op))
            << std::right;
        if (ins.flags)
            out << " flags=" << (unsigned)ins.flags;
        if (ins.a)
            out << " a=" << ins.a;
        if (ins.b)
            out << " b=" << ins.b;
        const Op op = static_cast<Op>(ins.op);
        bool const_operand =
            op == Op::LoadConst || op == Op::LoadName ||
            op == Op::StoreName || op == Op::CompoundName ||
            op == Op::IncDecName ||
            op == Op::LoadGlobal || op == Op::StoreGlobal ||
            op == Op::CompoundGlobal || op == Op::IncDecGlobal ||
            op == Op::GetFieldName ||
            op == Op::BinarySlotConst ||
            op == Op::IsType ||
            op == Op::CheckType ||
            op == Op::BindName ||
            op == Op::Closure || op == Op::BindFunc ||
            op == Op::ControlBreak || op == Op::ControlContinue ||
            op == Op::RuntimeError;
        if (const_operand && ins.b < ir.consts.size())
            out << " (" << constant_brief(ir.consts[ins.b]) << ")";
        if (op == Op::DefineName && ins.b < ir.decls.size())
            out << " (" << ir.decls[ins.b].name << ")";
        if ((op == Op::IterNew || op == Op::IterNext || op == Op::IterEnd) &&
            ins.a < ir.iters.size()) {
            out << " iter=" << ins.a << "(" << ir.iters[ins.a].key_name;
            if (ir.iters[ins.a].two_vars)
                out << "," << ir.iters[ins.a].value_name;
            out << ")";
        }
        if ((op == Op::AssignIndex || op == Op::CompoundIndex ||
             op == Op::IncDecIndex || op == Op::GetIndexBaseCached) &&
            ins.b < ir.index_ops.size()) {
            out << " index=" << ins.b << "("
                << ir.index_ops[ins.b].base_name << ","
                << ir.index_ops[ins.b].fields.size() << ")";
        }
        if (op == Op::GetIndexCached)
            out << " cache=" << ins.b;
        if (op == Op::GetIndexBaseCached && ins.b < ir.index_ops.size())
            out << " cache=" << ir.index_ops[ins.b].read_cache
                << " key=" << ir.index_ops[ins.b].const_key;
        if (op == Op::BinarySlots) {
            out << " slots=" << ins.a << "," << (ins.b & 0xffffu)
                << "->" << (ins.b >> 16);
        }
        if (op == Op::BinarySlotConst)
            out << " slot=" << ins.a;
        if (op == Op::Import && ins.a < ir.imports.size()) {
            out << " import=" << ir.imports[ins.a].path;
            if (!ir.imports[ins.a].selections.empty())
                out << " select=" << ir.imports[ins.a].selections.size();
        }
        if (op == Op::DeferPush && ins.b < ir.defer_irs.size())
            out << " defer=" << ins.b;
        if ((op == Op::NewStruct || op == Op::NewEnum) &&
            ins.b < ir.constructs.size())
            out << " construct=" << ir.constructs[ins.b].name;
        if (op == Op::DeclareStruct && ins.b < ir.struct_decls.size())
            out << " struct=" << ir.struct_decls[ins.b].name;
        if (op == Op::DeclareEnum && ins.b < ir.enum_decls.size())
            out << " enum=" << ir.enum_decls[ins.b].name;
        if (op == Op::DeclareProtocol && ins.b < ir.protocol_decls.size())
            out << " proto=" << ir.protocol_decls[ins.b].name;
        if (op == Op::DeclareImpl && ins.b < ir.impl_decls.size())
            out << " impl=" << ir.impl_decls[ins.b].type_name;
        if (op == Op::DeclarePackage && ins.b < ir.packages.size())
            out << " package=" << ir.packages[ins.b].name;
        if ((op == Op::DefineSlot || op == Op::LoadSlot ||
             op == Op::StoreSlot || op == Op::CompoundSlot ||
             op == Op::IncDecSlot || op == Op::ClearSlot) &&
            ins.b < ir.slots.size())
            out << " slot=" << ins.b << "("
                << ir.slots[ins.b].name << ")";
        if ((op == Op::LoadUpvalue || op == Op::StoreUpvalue ||
             op == Op::CompoundUpvalue || op == Op::IncDecUpvalue) &&
            ins.b < ir.upvalues.size())
            out << " upvalue=" << ins.b << "("
                << ir.upvalues[ins.b] << ")";
        if (op == Op::CallSpread && ins.b < ir.call_descs.size())
            out << " args=" << ir.call_descs[ins.b].spread.size();
        if (loc.line > 0)
            out << "  @" << loc.line << ":" << loc.column;
        out << "\n";
    }
    return out.str();
}

namespace {

/* Internal-only stack kind used while validating a direct scalar self-call:
 * the flagged LoadGlobal/LoadName pushes this marker and the matching Call
 * consumes it.  It is never serialized into ScalarOpInfo. */
constexpr ScalarKind kPlanCallable = static_cast<ScalarKind>(6);

bool is_scalar(ScalarKind kind) {
    return kind == ScalarKind::Int || kind == ScalarKind::Float ||
           kind == ScalarKind::Bool || kind == ScalarKind::Char ||
           kind == ScalarKind::Byte;
}

bool is_numeric_scalar(ScalarKind kind) {
    return kind == ScalarKind::Int || kind == ScalarKind::Float ||
           kind == ScalarKind::Byte;
}

bool is_integer_scalar(ScalarKind kind) {
    return kind == ScalarKind::Int || kind == ScalarKind::Byte;
}

bool scalar_binary_result(char op, ScalarKind lhs, ScalarKind rhs,
                          ScalarKind &out) {
    out = ScalarKind::None;
    if (op == '&' || op == '|' || op == '^') {
        if (!is_integer_scalar(lhs) || !is_integer_scalar(rhs))
            return false;
        out = (lhs == ScalarKind::Byte && rhs == ScalarKind::Byte)
                  ? ScalarKind::Byte
                  : ScalarKind::Int;
        return true;
    }
    if (op == 's' || op == 'r' || op == 'z') {
        if (!is_integer_scalar(lhs) || !is_integer_scalar(rhs))
            return false;
        out = (lhs == ScalarKind::Byte && rhs == ScalarKind::Byte)
                  ? ScalarKind::Byte
                  : ScalarKind::Int;
        return true;
    }
    if (op == '%') {
        if (!is_integer_scalar(lhs) || !is_integer_scalar(rhs))
            return false;
        out = (lhs == ScalarKind::Byte && rhs == ScalarKind::Byte)
                  ? ScalarKind::Byte
                  : ScalarKind::Int;
        return true;
    }
    if (op == '+' || op == '-' || op == '*' || op == '/') {
        if (!is_numeric_scalar(lhs) || !is_numeric_scalar(rhs))
            return false;
        if (lhs == ScalarKind::Float || rhs == ScalarKind::Float) {
            out = ScalarKind::Float;
        } else if (lhs == ScalarKind::Byte && rhs == ScalarKind::Byte) {
            out = ScalarKind::Byte;
        } else {
            out = ScalarKind::Int;
        }
        return true;
    }
    return false;
}

bool scalar_binary_flag_result(uint8_t flags, ScalarKind lhs,
                               ScalarKind rhs, ScalarKind &out) {
    char op = 0;
    switch ((Op)flags) {
        case Op::Add: op = '+'; break;
        case Op::Sub: op = '-'; break;
        case Op::Mul: op = '*'; break;
        case Op::Div: op = '/'; break;
        case Op::Mod: op = '%'; break;
        case Op::BitAnd: op = '&'; break;
        case Op::BitOr: op = '|'; break;
        case Op::BitXor: op = '^'; break;
        case Op::Shl: op = 's'; break;
        case Op::Shr: op = 'r'; break;
        case Op::Ushr: op = 'z'; break;
        default: return false;
    }
    return scalar_binary_result(op, lhs, rhs, out);
}

bool scalar_compare_result(int compare_code, ScalarKind lhs, ScalarKind rhs) {
    if (compare_code < 1 || compare_code > 6)
        return false;
    if (!is_scalar(lhs) || !is_scalar(rhs))
        return false;
    const bool both_integer_pair =
        is_integer_scalar(lhs) && is_integer_scalar(rhs);
    if (lhs != rhs && !both_integer_pair)
        return false;
    if (compare_code == 3 || compare_code == 4)
        return true;
    return lhs == ScalarKind::Int || lhs == ScalarKind::Float ||
           lhs == ScalarKind::Char || lhs == ScalarKind::Byte;
}

int compare_code_for_op(Op op) {
    switch (op) {
        case Op::CmpGt: return 1;
        case Op::CmpLt: return 2;
        case Op::CmpNe: return 3;
        case Op::CmpEq: return 4;
        case Op::CmpGe: return 5;
        case Op::CmpLe: return 6;
        default: return 0;
    }
}

ScalarKind constant_scalar_kind(const Constant &constant) {
    if (constant.kind != ConstantKind::Value || !constant.value)
        return ScalarKind::None;
    switch (constant.value->type) {
        case T_int: return ScalarKind::Int;
        case T_float: return ScalarKind::Float;
        case T_bool: return ScalarKind::Bool;
        case T_char: return ScalarKind::Char;
        case T_byte: return ScalarKind::Byte;
        default: return ScalarKind::None;
    }
}

struct plan_state {
    std::vector<ScalarKind> stack;
    std::vector<uint8_t> initialized;
};

bool compute_scalar_plan(const BytecodeIr &ir,
                         const std::vector<ScalarSlotInfo> &hints,
                         ScalarPlan &out, const char **reason_out) {
    out = ScalarPlan{};
    auto fail = [&](const char *reason) -> bool {
        if (reason_out)
            *reason_out = reason;
        return false;
    };
    if (ir.variadic)
        return fail("variadic");
    if (ir.is_generator)
        return fail("generator");
    if (ir.is_method || ir.inout_receiver)
        return fail("method-or-inout");
    if (ir.has_closures || !ir.upvalues.empty())
        return fail("closure-or-upvalue");
    if (ir.uses_defers)
        return fail("defer");
    if (ir.uses_handlers)
        return fail("handler");
    if (!ir.param_patterns.empty())
        return fail("parameter-pattern");
    if (ir.fast_frame_blocked)
        return fail("fast-frame-blocked");
    if (ir.required_params != ir.nparams)
        return fail("default-or-optional-parameter");
    if (!ir.checks_return_type)
        return fail("return-type-unchecked");
    const ScalarKind return_kind =
        scalar_kind_from_constraint(&ir.return_type);
    if (return_kind == ScalarKind::None)
        return fail("non-scalar-return");
    if (ir.param_types.size() < ir.nparams)
        return fail("missing-parameter-types");

    std::vector<ScalarParamInfo> params;
    params.reserve(ir.nparams);
    for (uint32_t i = 0; i < ir.nparams; ++i) {
        const ScalarKind kind =
            scalar_kind_from_constraint(&ir.param_types[i]);
        if (kind == ScalarKind::None)
            return fail("non-scalar-parameter");
        ScalarParamInfo info;
        info.index = i;
        info.kind = kind;
        info.entry_guard_required = true;
        params.push_back(info);
    }

    const std::size_t slot_count = ir.slots.size();
    std::vector<ScalarKind> slot_kinds(slot_count, ScalarKind::None);
    std::vector<ScalarSlotInfo> slots;
    slots.reserve(slot_count);
    for (std::size_t i = 0; i < slot_count; ++i) {
        ScalarKind kind = scalar_kind_from_constraint(&ir.slots[i].type);
        if (kind == ScalarKind::None && i < hints.size())
            kind = hints[i].kind;
        slot_kinds[i] = kind;
        ScalarSlotInfo info;
        info.index = static_cast<uint32_t>(i);
        info.kind = kind;
        info.immutable = ir.slots[i].is_const;
        slots.push_back(info);
    }

    const std::size_t count = ir.code.size();
    if (count == 0)
        return fail("empty-ir");
    std::vector<ScalarOpInfo> ops(count);
    for (std::size_t i = 0; i < count; ++i) {
        ops[i].pc = static_cast<uint32_t>(i);
    }
    std::vector<plan_state> states(count);
    std::vector<uint8_t> has_state(count, 0);
    std::deque<std::uint32_t> work;

    states[0].initialized.assign(slot_count, 0);
    has_state[0] = 1;
    work.push_back(0);

    auto enqueue = [&](std::uint32_t target, const plan_state &state) -> bool {
        if (target >= count)
            return fail("invalid-jump-target");
        if (!has_state[target]) {
            states[target] = state;
            has_state[target] = 1;
            work.push_back(target);
            return true;
        }
        plan_state &current = states[target];
        if (current.stack.size() != state.stack.size())
            return fail("control-flow-merge-conflict");
        for (std::size_t i = 0; i < current.stack.size(); ++i) {
            if (current.stack[i] != state.stack[i])
                return fail("control-flow-merge-conflict");
        }
        bool changed = false;
        for (std::size_t i = 0; i < slot_count; ++i) {
            const uint8_t merged =
                current.initialized[i] && state.initialized[i] ? 1 : 0;
            if (merged != current.initialized[i]) {
                current.initialized[i] = merged;
                changed = true;
            }
        }
        if (changed)
            work.push_back(target);
        return true;
    };

    while (!work.empty()) {
        const std::uint32_t pc = work.front();
        work.pop_front();
        if (pc >= count || !has_state[pc])
            return fail("invalid-plan-state");
        const Instr &ins = ir.code[pc];
        plan_state state = states[pc];
        ScalarOpInfo info;
        info.pc = pc;

        auto pop = [&](ScalarKind &kind) -> bool {
            if (state.stack.empty()) {
                if (reason_out)
                    *reason_out = "stack-underflow";
                return false;
            }
            kind = state.stack.back();
            state.stack.pop_back();
            return true;
        };
        auto push = [&](ScalarKind kind) { state.stack.push_back(kind); };
        auto fallthrough = [&]() -> bool {
            return enqueue(pc + 1, state);
        };

        const Op op = static_cast<Op>(ins.op);
        bool ok = true;
        bool has_fallthrough = true;
        switch (op) {
            case Op::Nop:
            case Op::PushScope:
            case Op::PopScope:
                break;
            case Op::LoadNull:
                push(ScalarKind::None);
                break;
            case Op::LoadGlobal:
            case Op::LoadName: {
                const uint8_t scalar_flags = static_cast<uint8_t>(
                    ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                 ski::bc::kInstrFlagScalarDirectCall));
                if (scalar_flags == 0 ||
                    scalar_flags == (ski::bc::kInstrFlagScalarSelfCall |
                                     ski::bc::kInstrFlagScalarDirectCall))
                    return fail("dynamic-global-or-call");
                info.result_kind = ScalarKind::None;
                push(kPlanCallable);
                break;
            }
            case Op::Call:
            case Op::TailCall: {
                if ((ins.flags & (1u | 2u | 4u | 8u)) != 0)
                    return fail("dynamic-call");
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call)
                    return fail("dynamic-call");
                const uint32_t argc = ins.b;
                std::vector<ScalarKind> arg_kinds(argc);
                for (uint32_t i = argc; i > 0; --i)
                    if (!pop(arg_kinds[i - 1]))
                        return fail("stack-underflow");
                ScalarKind result_kind = ScalarKind::None;
                if (self_call) {
                    if (argc != params.size())
                        return fail("call-arity");
                    for (uint32_t i = 0; i < argc; ++i)
                        if (arg_kinds[i] != params[i].kind)
                            return fail("call-arg-type");
                    result_kind = return_kind;
                } else {
                    if (ins.a >= ir.call_descs.size())
                        return fail("missing-call-descriptor");
                    const CallDesc &desc = ir.call_descs[ins.a];
                    if (!desc.scalar_direct ||
                        argc != desc.scalar_param_kinds.size())
                        return fail("non-scalar-direct-call");
                    for (uint32_t i = 0; i < argc; ++i) {
                        const ScalarKind expected =
                            static_cast<ScalarKind>(
                                desc.scalar_param_kinds[i]);
                        if (!is_scalar(expected) ||
                            arg_kinds[i] != expected)
                            return fail("call-arg-type");
                    }
                    result_kind = static_cast<ScalarKind>(
                        desc.scalar_return_kind);
                    if (!is_scalar(result_kind))
                        return fail("non-scalar-call-return");
                }
                ScalarKind callee = ScalarKind::None;
                if (!pop(callee) || callee != kPlanCallable)
                    return fail("stack-underflow");
                info.result_kind = result_kind;
                if (op == Op::TailCall) {
                    has_fallthrough = false;
                    break;
                }
                push(result_kind);
                break;
            }
            case Op::LoadConst: {
                if (ins.b >= ir.consts.size())
                    return fail("missing-constant");
                const ScalarKind kind =
                    constant_scalar_kind(ir.consts[ins.b]);
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::LoadParam: {
                if (ins.b >= params.size())
                    return fail("missing-parameter");
                const ScalarKind kind = params[ins.b].kind;
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::StoreParam: {
                if (ins.b >= params.size())
                    return fail("missing-parameter");
                ScalarKind value = ScalarKind::None;
                if (!pop(value) || value == ScalarKind::None ||
                    value != params[ins.b].kind)
                    return fail("parameter-type-mismatch");
                info.lhs_kind = value;
                info.result_kind = value;
                push(value);
                break;
            }
            case Op::CompoundParam: {
                if (ins.b >= params.size())
                    return fail("missing-parameter");
                ScalarKind rhs = ScalarKind::None;
                if (!pop(rhs))
                    return fail("stack-underflow");
                const ScalarKind lhs = params[ins.b].kind;
                ScalarKind result = ScalarKind::None;
                if (!scalar_binary_result((char)(ins.flags & 0x7fu), lhs,
                                          rhs, result) ||
                    result != lhs)
                    return fail("parameter-type-mismatch");
                info.lhs_kind = lhs;
                info.rhs_kind = rhs;
                info.result_kind = result;
                push(result);
                break;
            }
            case Op::IncDecParam: {
                if (ins.b >= params.size())
                    return fail("missing-parameter");
                const ScalarKind kind = params[ins.b].kind;
                if (kind != ScalarKind::Int && kind != ScalarKind::Float &&
                    kind != ScalarKind::Byte)
                    return fail("parameter-type-mismatch");
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::LoadSlot: {
                if (ins.b >= slot_count)
                    return fail("missing-slot");
                const ScalarKind kind = slot_kinds[ins.b];
                if (kind == ScalarKind::None || !state.initialized[ins.b])
                    return fail("unknown-slot-type");
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::StoreSlot: {
                if (ins.b >= slot_count)
                    return fail("missing-slot");
                const ScalarKind slot_kind = slot_kinds[ins.b];
                if (slot_kind == ScalarKind::None)
                    return fail("unknown-slot-type");
                if (ir.slots[ins.b].is_const)
                    return fail("const-slot");
                if (!state.initialized[ins.b])
                    return fail("uninitialized-slot");
                ScalarKind value = ScalarKind::None;
                if (!pop(value) || value != slot_kind)
                    return fail("slot-type-mismatch");
                info.lhs_kind = value;
                info.result_kind = value;
                push(value);
                break;
            }
            case Op::DefineSlot: {
                if (ins.b >= slot_count || (ins.flags & 1) == 0)
                    return fail("unsupported-slot-define");
                const ScalarKind slot_kind = slot_kinds[ins.b];
                if (slot_kind == ScalarKind::None)
                    return fail("unknown-slot-type");
                ScalarKind value = ScalarKind::None;
                if (!pop(value) || value != slot_kind)
                    return fail("slot-type-mismatch");
                state.initialized[ins.b] = 1;
                info.lhs_kind = value;
                info.result_kind = ScalarKind::None;
                push(ScalarKind::None);
                break;
            }
            case Op::ClearSlot: {
                if (ins.b >= slot_count)
                    return fail("missing-slot");
                if (slot_kinds[ins.b] == ScalarKind::None)
                    return fail("unknown-slot-type");
                state.initialized[ins.b] = 0;
                break;
            }
            case Op::CompoundSlot: {
                if (ins.b >= slot_count)
                    return fail("missing-slot");
                const ScalarKind slot_kind = slot_kinds[ins.b];
                if (slot_kind == ScalarKind::None)
                    return fail("unknown-slot-type");
                if (ir.slots[ins.b].is_const)
                    return fail("const-slot");
                if (!state.initialized[ins.b])
                    return fail("uninitialized-slot");
                ScalarKind rhs = ScalarKind::None;
                if (!pop(rhs))
                    return fail("stack-underflow");
                ScalarKind result = ScalarKind::None;
                if (!scalar_binary_result((char)(ins.flags & 0x7fu),
                                          slot_kind, rhs, result) ||
                    result != slot_kind)
                    return fail("slot-type-mismatch");
                info.lhs_kind = slot_kind;
                info.rhs_kind = rhs;
                info.result_kind = result;
                push(result);
                break;
            }
            case Op::IncDecSlot: {
                if (ins.b >= slot_count)
                    return fail("missing-slot");
                const ScalarKind kind = slot_kinds[ins.b];
                if (kind != ScalarKind::Int && kind != ScalarKind::Float &&
                    kind != ScalarKind::Byte)
                    return fail("slot-type-mismatch");
                if (ir.slots[ins.b].is_const)
                    return fail("const-slot");
                if (!state.initialized[ins.b])
                    return fail("uninitialized-slot");
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::BinarySlots: {
                const std::uint16_t left_index = ins.a;
                const std::uint16_t right_index =
                    static_cast<std::uint16_t>(ins.b & 0xffffu);
                const std::uint16_t dest_index =
                    static_cast<std::uint16_t>(ins.b >> 16);
                if (left_index >= slot_count || right_index >= slot_count ||
                    dest_index >= slot_count)
                    return fail("missing-slot");
                const ScalarKind left_kind = slot_kinds[left_index];
                const ScalarKind right_kind = slot_kinds[right_index];
                const ScalarKind dest_kind = slot_kinds[dest_index];
                if (left_kind == ScalarKind::None ||
                    right_kind == ScalarKind::None ||
                    dest_kind == ScalarKind::None)
                    return fail("unknown-slot-type");
                if (ir.slots[dest_index].is_const)
                    return fail("const-slot");
                if (!state.initialized[left_index] ||
                    !state.initialized[right_index] ||
                    !state.initialized[dest_index])
                    return fail("uninitialized-slot");
                ScalarKind result = ScalarKind::None;
                if (!scalar_binary_flag_result(ins.flags, left_kind,
                                               right_kind, result) ||
                    result != dest_kind)
                    return fail("binary-type-mismatch");
                info.lhs_kind = left_kind;
                info.rhs_kind = right_kind;
                info.result_kind = result;
                push(result);
                break;
            }
            case Op::BinarySlotConst: {
                if (ins.a >= slot_count)
                    return fail("missing-slot");
                if (ins.b >= ir.consts.size())
                    return fail("missing-constant");
                const ScalarKind slot_kind = slot_kinds[ins.a];
                const ScalarKind rhs_kind =
                    constant_scalar_kind(ir.consts[ins.b]);
                if (slot_kind == ScalarKind::None ||
                    rhs_kind == ScalarKind::None)
                    return fail("unknown-slot-type");
                if (ir.slots[ins.a].is_const)
                    return fail("const-slot");
                if (!state.initialized[ins.a])
                    return fail("uninitialized-slot");
                ScalarKind result = ScalarKind::None;
                if (!scalar_binary_flag_result(ins.flags, slot_kind,
                                               rhs_kind, result) ||
                    result != slot_kind)
                    return fail("binary-type-mismatch");
                info.lhs_kind = slot_kind;
                info.rhs_kind = rhs_kind;
                info.result_kind = result;
                push(result);
                break;
            }
            case Op::Pop: {
                ScalarKind ignored = ScalarKind::None;
                if (!pop(ignored))
                    return fail("stack-underflow");
                if (ignored == kPlanCallable)
                    return fail("operand-type-mismatch");
                break;
            }
            case Op::Dup: {
                if (state.stack.empty())
                    return fail("stack-underflow");
                if (!is_scalar(state.stack.back()))
                    return fail("operand-type-mismatch");
                const ScalarKind kind = state.stack.back();
                info.lhs_kind = kind;
                info.result_kind = kind;
                push(kind);
                break;
            }
            case Op::Swap: {
                if (state.stack.size() < 2)
                    return fail("stack-underflow");
                if (!is_scalar(state.stack.back()) ||
                    !is_scalar(state.stack[state.stack.size() - 2]))
                    return fail("operand-type-mismatch");
                info.lhs_kind = state.stack[state.stack.size() - 2];
                info.rhs_kind = state.stack.back();
                std::swap(state.stack.back(), state.stack[state.stack.size() - 2]);
                break;
            }
            case Op::Neg: {
                ScalarKind operand = ScalarKind::None;
                if (!pop(operand))
                    return fail("stack-underflow");
                if (operand != ScalarKind::Int &&
                    operand != ScalarKind::Float &&
                    operand != ScalarKind::Byte)
                    return fail("operand-type-mismatch");
                info.lhs_kind = operand;
                info.result_kind = operand;
                push(operand);
                break;
            }
            case Op::BitNot: {
                ScalarKind operand = ScalarKind::None;
                if (!pop(operand))
                    return fail("stack-underflow");
                if (operand != ScalarKind::Int &&
                    operand != ScalarKind::Byte)
                    return fail("operand-type-mismatch");
                info.lhs_kind = operand;
                info.result_kind = operand;
                push(operand);
                break;
            }
            case Op::Not: {
                ScalarKind operand = ScalarKind::None;
                if (!pop(operand))
                    return fail("stack-underflow");
                if (!is_scalar(operand))
                    return fail("operand-type-mismatch");
                info.lhs_kind = operand;
                info.result_kind = ScalarKind::Bool;
                push(ScalarKind::Bool);
                break;
            }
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
            case Op::Ushr: {
                ScalarKind rhs = ScalarKind::None;
                ScalarKind lhs = ScalarKind::None;
                if (!pop(rhs) || !pop(lhs))
                    return fail("stack-underflow");
                char source = 0;
                switch (op) {
                    case Op::Add: source = '+'; break;
                    case Op::Sub: source = '-'; break;
                    case Op::Mul: source = '*'; break;
                    case Op::Div: source = '/'; break;
                    case Op::Mod: source = '%'; break;
                    case Op::BitAnd: source = '&'; break;
                    case Op::BitOr: source = '|'; break;
                    case Op::BitXor: source = '^'; break;
                    case Op::Shl: source = 's'; break;
                    case Op::Shr: source = 'r'; break;
                    case Op::Ushr: source = 'z'; break;
                    default: break;
                }
                ScalarKind result = ScalarKind::None;
                if (!scalar_binary_result(source, lhs, rhs, result))
                    return fail("binary-type-mismatch");
                info.lhs_kind = lhs;
                info.rhs_kind = rhs;
                info.result_kind = result;
                push(result);
                break;
            }
            case Op::CmpEq:
            case Op::CmpNe:
            case Op::CmpLt:
            case Op::CmpLe:
            case Op::CmpGt:
            case Op::CmpGe: {
                ScalarKind rhs = ScalarKind::None;
                ScalarKind lhs = ScalarKind::None;
                if (!pop(rhs) || !pop(lhs))
                    return fail("stack-underflow");
                if (!scalar_compare_result(compare_code_for_op(op), lhs, rhs))
                    return fail("compare-type-mismatch");
                info.lhs_kind = lhs;
                info.rhs_kind = rhs;
                info.result_kind = ScalarKind::Bool;
                push(ScalarKind::Bool);
                break;
            }
            case Op::CmpJump: {
                ScalarKind rhs = ScalarKind::None;
                ScalarKind lhs = ScalarKind::None;
                if (!pop(rhs) || !pop(lhs))
                    return fail("stack-underflow");
                const int code = ins.flags & 0x7f;
                if (!scalar_compare_result(code, lhs, rhs))
                    return fail("compare-type-mismatch");
                info.lhs_kind = lhs;
                info.rhs_kind = rhs;
                if (!enqueue(ins.b, state))
                    return fail("control-flow-merge-conflict");
                if (!enqueue(pc + 1, state))
                    return fail("control-flow-merge-conflict");
                has_fallthrough = false;
                break;
            }
            case Op::JumpIfFalse:
            case Op::JumpIfTrue: {
                ScalarKind cond = ScalarKind::None;
                if (!pop(cond))
                    return fail("stack-underflow");
                if (!is_scalar(cond))
                    return fail("operand-type-mismatch");
                info.lhs_kind = cond;
                if (!enqueue(ins.b, state))
                    return fail("control-flow-merge-conflict");
                has_fallthrough = false;
                // Conditional branches also fall through.
                ok = ok && enqueue(pc + 1, state);
                break;
            }
            case Op::Jump: {
                if (!enqueue(ins.b, state))
                    return fail("control-flow-merge-conflict");
                has_fallthrough = false;
                break;
            }
            case Op::Return: {
                ScalarKind value = ScalarKind::None;
                if (!pop(value))
                    return fail("stack-underflow");
                if (value != return_kind)
                    return fail("return-type-mismatch");
                info.lhs_kind = value;
                has_fallthrough = false;
                break;
            }
            default:
                return fail("unsupported-opcode");
        }
        if (!ok)
            return fail("control-flow-merge-conflict");
        ops[pc] = info;
        if (has_fallthrough && op != Op::JumpIfFalse &&
            op != Op::JumpIfTrue && op != Op::CmpJump) {
            if (!fallthrough())
                return fail("control-flow-merge-conflict");
        }
    }

    for (std::size_t i = 0; i < count; ++i) {
        if (!has_state[i])
            return fail("unreachable-ir");
    }

    out.version = 1;
    out.eligible = true;
    out.return_kind = return_kind;
    out.params = std::move(params);
    out.slots = std::move(slots);
    out.ops = std::move(ops);
    return true;
}

} // namespace

void build_scalar_plan(BytecodeIr &ir) {
    const std::vector<ScalarSlotInfo> hints = ir.scalar_plan.slots;
    ScalarPlan plan;
    const char *reason = NULL;
    const bool top_level = ir.name.rfind("<top>", 0) == 0;
    const std::uint64_t instructions = ir.code.size();
    std::uint64_t typed_slots = 0;
    for (std::size_t i = 0; i < ir.slots.size(); ++i) {
        ScalarKind kind = scalar_kind_from_constraint(&ir.slots[i].type);
        if (kind == ScalarKind::None && i < hints.size())
            kind = hints[i].kind;
        if (kind != ScalarKind::None)
            ++typed_slots;
    }
    if (!compute_scalar_plan(ir, hints, plan, &reason)) {
        ski::optstats::note_scalar_plan(
            top_level, false, reason, instructions, 0,
            ir.slots.size(), typed_slots, 0, 0);
        ir.scalar_plan = ScalarPlan{};
        ir.scalar_plan.slots.resize(ir.slots.size());
        for (std::size_t i = 0; i < ir.slots.size(); ++i) {
            ir.scalar_plan.slots[i].index =
                static_cast<std::uint32_t>(i);
        }
        return;
    }
    std::uint64_t typed_ops = 0;
    for (const ScalarOpInfo &op : plan.ops) {
        if (op.lhs_kind != ScalarKind::None ||
            op.rhs_kind != ScalarKind::None ||
            op.result_kind != ScalarKind::None)
            ++typed_ops;
    }
    ski::optstats::note_scalar_plan(
        top_level, true, NULL, instructions, instructions,
        plan.slots.size(), typed_slots, plan.ops.size(), typed_ops);
    ir.scalar_plan = std::move(plan);
}

bool bytecode_ir_returns_exact(const BytecodeIr &ir) {
    if (!ir.checks_return_type)
        return false;
    bool saw_return = false;
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op == Op::TailCall)
            return false;
        if (op == Op::Return) {
            if ((ins.flags & kInstrFlagReturnExact) == 0)
                return false;
            saw_return = true;
        }
    }
    return saw_return;
}

} // namespace bc
} // namespace ski
