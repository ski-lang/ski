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

IrTypeFact fact_unknown() {
    IrTypeFact fact;
    fact.state = IrTypeState::Unknown;
    fact.scalar = ScalarKind::None;
    return fact;
}

IrTypeFact fact_dynamic() {
    IrTypeFact fact;
    fact.state = IrTypeState::Dynamic;
    fact.scalar = ScalarKind::None;
    return fact;
}

IrTypeFact fact_exact(ScalarKind kind) {
    IrTypeFact fact;
    fact.state = kind == ScalarKind::None ? IrTypeState::Dynamic
                                          : IrTypeState::Exact;
    fact.scalar = kind;
    return fact;
}

IrTypeFact fact_callable() {
    IrTypeFact fact;
    fact.state = IrTypeState::Callable;
    fact.scalar = kPlanCallable;
    return fact;
}

IrTypeFact fact_from_constraint(const struct type_constraint *type) {
    const ScalarKind kind = scalar_kind_from_constraint(type);
    return kind == ScalarKind::None ? fact_dynamic() : fact_exact(kind);
}

bool fact_is_exact(const IrTypeFact &fact) {
    return fact.state == IrTypeState::Exact &&
           fact.scalar != ScalarKind::None;
}

IrTypeFact join_fact(const IrTypeFact &a, const IrTypeFact &b) {
    if (ir_type_fact_equal(a, b))
        return a;
    if (a.state == IrTypeState::Unknown ||
        b.state == IrTypeState::Unknown)
        return fact_unknown();
    if (a.state == IrTypeState::Dynamic ||
        b.state == IrTypeState::Dynamic)
        return fact_dynamic();
    return fact_dynamic();
}

struct type_plan_state {
    std::vector<IrTypeFact> stack;
    std::vector<IrTypeFact> params;
    std::vector<IrTypeFact> slots;
    std::vector<uint8_t> initialized;
};

bool state_equal(const type_plan_state &a, const type_plan_state &b) {
    if (a.stack.size() != b.stack.size() ||
        a.params.size() != b.params.size() ||
        a.slots.size() != b.slots.size() ||
        a.initialized.size() != b.initialized.size())
        return false;
    for (std::size_t i = 0; i < a.stack.size(); ++i)
        if (!ir_type_fact_equal(a.stack[i], b.stack[i]))
            return false;
    for (std::size_t i = 0; i < a.params.size(); ++i)
        if (!ir_type_fact_equal(a.params[i], b.params[i]))
            return false;
    for (std::size_t i = 0; i < a.slots.size(); ++i)
        if (!ir_type_fact_equal(a.slots[i], b.slots[i]))
            return false;
    for (std::size_t i = 0; i < a.initialized.size(); ++i)
        if (a.initialized[i] != b.initialized[i])
            return false;
    return true;
}

bool merge_state(const type_plan_state &current,
                 const type_plan_state &incoming,
                 type_plan_state &merged) {
    if (current.stack.size() != incoming.stack.size())
        return false;
    merged = current;
    for (std::size_t i = 0; i < merged.stack.size(); ++i)
        merged.stack[i] = join_fact(current.stack[i], incoming.stack[i]);
    for (std::size_t i = 0; i < merged.params.size(); ++i)
        merged.params[i] =
            join_fact(current.params[i], incoming.params[i]);
    for (std::size_t i = 0; i < merged.slots.size(); ++i)
        merged.slots[i] = join_fact(current.slots[i], incoming.slots[i]);
    for (std::size_t i = 0; i < merged.initialized.size(); ++i)
        merged.initialized[i] =
            current.initialized[i] && incoming.initialized[i] ? 1 : 0;
    return true;
}

uint32_t compile_method_field_count(const BytecodeIr &ir) {
    if (!ir.is_method || ir.inout_receiver ||
        ir.scalar_method_receiver_fields.empty())
        return 0;
    return static_cast<uint32_t>(
        ir.scalar_method_receiver_fields.size());
}

void analyze_ir_types_impl(
    const BytecodeIr &ir,
    const std::vector<ScalarSlotInfo> &hints,
    const std::vector<ScalarKind> &param_hints,
    ScalarKind return_hint, IrTypePlan &out) {
    out = IrTypePlan{};
    const std::size_t count = ir.code.size();
    out.ops.resize(count);
    for (std::size_t i = 0; i < count; ++i)
        out.ops[i].pc = static_cast<uint32_t>(i);
    if (count == 0) {
        out.failure_reason = "empty-ir";
        return;
    }

    ScalarKind return_kind = scalar_kind_from_constraint(&ir.return_type);
    if (return_kind == ScalarKind::None)
        return_kind = return_hint;
    const uint32_t method_fields = compile_method_field_count(ir);
    auto plan_param = [&](uint32_t ir_index) -> uint32_t {
        if (method_fields == 0)
            return ir_index;
        if (ir_index == 0 || ir_index >= ir.nparams)
            return UINT32_MAX;
        return method_fields + ir_index - 1;
    };
    std::vector<IrTypeFact> initial_params;
    if (method_fields > 0) {
        initial_params.reserve(
            method_fields + (ir.nparams > 0 ? ir.nparams - 1 : 0));
        for (const auto &field : ir.scalar_method_receiver_fields)
            initial_params.push_back(fact_exact(field.second));
        for (uint32_t i = 1; i < ir.nparams; ++i) {
            if (i < param_hints.size() &&
                param_hints[i] != ScalarKind::None)
                initial_params.push_back(fact_exact(param_hints[i]));
            else if (i < ir.param_types.size())
                initial_params.push_back(
                    fact_from_constraint(&ir.param_types[i]));
            else
                initial_params.push_back(fact_dynamic());
        }
    } else {
        initial_params.reserve(ir.nparams);
        for (uint32_t i = 0; i < ir.nparams; ++i) {
            if (i < param_hints.size() &&
                param_hints[i] != ScalarKind::None)
                initial_params.push_back(fact_exact(param_hints[i]));
            else if (i < ir.param_types.size())
                initial_params.push_back(
                    fact_from_constraint(&ir.param_types[i]));
            else
                initial_params.push_back(fact_dynamic());
        }
    }
    out.params = initial_params;

    const std::size_t slot_count = ir.slots.size();
    std::vector<IrTypeFact> initial_slots(slot_count, fact_dynamic());
    for (std::size_t i = 0; i < slot_count; ++i) {
        ScalarKind kind = scalar_kind_from_constraint(&ir.slots[i].type);
        if (kind == ScalarKind::None && i < hints.size())
            kind = hints[i].kind;
        initial_slots[i] =
            kind == ScalarKind::None ? fact_dynamic() : fact_exact(kind);
    }
    out.slots = initial_slots;

    type_plan_state initial;
    initial.params = initial_params;
    initial.slots = initial_slots;
    initial.initialized.assign(slot_count, 0);

    std::vector<type_plan_state> states(count);
    std::vector<uint8_t> has_state(count, 0);
    std::vector<uint8_t> op_visited(count, 0);
    std::vector<int> return_slots(count, -1);
    std::deque<std::uint32_t> work;
    states[0] = initial;
    has_state[0] = 1;
    work.push_back(0);

    bool aborted = false;
    auto fail_analysis = [&](const char *reason) {
        out.failure_reason = reason ? reason : "analysis-failed";
        aborted = true;
    };
    auto mark_scalar_invalid = [&](const char *reason) {
        if (out.scalar_failure_reason.empty())
            out.scalar_failure_reason = reason ? reason : "unknown";
    };
    std::vector<ScalarKind> slot_kinds(slot_count, ScalarKind::None);
    for (std::size_t i = 0; i < slot_count; ++i) {
        if (fact_is_exact(initial_slots[i]))
            slot_kinds[i] = initial_slots[i].scalar;
    }
    auto declared_slot_kind = [&](uint32_t index) -> ScalarKind {
        if (index >= slot_count)
            return ScalarKind::None;
        if (fact_is_exact(initial_slots[index]))
            return initial_slots[index].scalar;
        return slot_kinds[index];
    };
    auto record_slot_write = [&](uint32_t index,
                                 const IrTypeFact &value) -> bool {
        if (index >= slot_count || !fact_is_exact(value))
            return false;
        if (slot_kinds[index] == ScalarKind::None) {
            slot_kinds[index] = value.scalar;
            return true;
        }
        return slot_kinds[index] == value.scalar;
    };

    auto enqueue = [&](std::uint32_t target,
                       const type_plan_state &incoming) -> bool {
        if (target > count) {
            fail_analysis("invalid-jump-target");
            return false;
        }
        if (target == count) {
            /* The verifier permits a jump to the end-of-code epilogue.  The
             * general operand plan may stop this path as terminal, while the
             * scalar fast-path view remains conservative. */
            out.scalar_flow_conflict = true;
            mark_scalar_invalid("invalid-jump-target");
            return true;
        }
        if (!has_state[target]) {
            states[target] = incoming;
            has_state[target] = 1;
            work.push_back(target);
            return true;
        }
        type_plan_state merged;
        if (!merge_state(states[target], incoming, merged)) {
            fail_analysis("control-flow-merge-conflict");
            return false;
        }
        for (std::size_t i = 0; i < merged.stack.size(); ++i) {
            if (!ir_type_fact_equal(merged.stack[i],
                                    states[target].stack[i]) ||
                !ir_type_fact_equal(merged.stack[i],
                                    incoming.stack[i])) {
                out.scalar_flow_conflict = true;
                mark_scalar_invalid("control-flow-merge-conflict");
            }
        }
        if (!state_equal(merged, states[target])) {
            states[target] = std::move(merged);
            work.push_back(target);
        }
        return true;
    };

    while (!work.empty() && !aborted) {
        const std::uint32_t pc = work.front();
        work.pop_front();
        if (pc >= count || !has_state[pc]) {
            fail_analysis("invalid-plan-state");
            break;
        }
        const Instr &ins = ir.code[pc];
        type_plan_state state = states[pc];
        IrOpTypeInfo info;
        info.pc = pc;
        bool scalar_valid = true;
        auto invalid_scalar = [&](const char *reason) {
            scalar_valid = false;
            mark_scalar_invalid(reason);
        };
        auto pop = [&](IrTypeFact &fact) -> bool {
            if (state.stack.empty()) {
                fail_analysis("stack-underflow");
                return false;
            }
            fact = state.stack.back();
            state.stack.pop_back();
            return true;
        };
        auto push = [&](const IrTypeFact &fact) {
            state.stack.push_back(fact);
        };
        auto set_lhs = [&](const IrTypeFact &fact) {
            info.lhs = fact;
            info.lhs_present = true;
        };
        auto set_rhs = [&](const IrTypeFact &fact) {
            info.rhs = fact;
            info.rhs_present = true;
        };
        auto set_result = [&](const IrTypeFact &fact) {
            info.result = fact;
            info.result_present = true;
        };
        auto generic_stack_op = [&](uint64_t pops, uint64_t pushes) -> bool {
            for (uint64_t i = 0; i < pops; ++i) {
                IrTypeFact fact = fact_unknown();
                if (!pop(fact))
                    return false;
                if (i == 0)
                    set_lhs(fact);
                else if (i == 1)
                    set_rhs(fact);
            }
            for (uint64_t i = 0; i < pushes; ++i) {
                const IrTypeFact fact = fact_dynamic();
                push(fact);
                if (i + 1 == pushes)
                    set_result(fact);
            }
            invalid_scalar("unsupported-opcode");
            return true;
        };

        const Op op = static_cast<Op>(ins.op);
        bool has_fallthrough = true;
        switch (op) {
            case Op::Nop:
            case Op::PushScope:
            case Op::PopScope:
                break;
            case Op::LoadNull: {
                const IrTypeFact fact = fact_dynamic();
                push(fact);
                set_result(fact);
                break;
            }
            case Op::LoadGlobal:
            case Op::LoadName: {
                const uint8_t scalar_flags = static_cast<uint8_t>(
                    ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                 ski::bc::kInstrFlagScalarDirectCall));
                if (scalar_flags == 0 ||
                    scalar_flags == (ski::bc::kInstrFlagScalarSelfCall |
                                     ski::bc::kInstrFlagScalarDirectCall)) {
                    const IrTypeFact fact = fact_dynamic();
                    push(fact);
                    set_result(fact);
                    invalid_scalar("dynamic-global-or-call");
                } else {
                    const IrTypeFact fact = fact_callable();
                    push(fact);
                    set_result(fact);
                }
                break;
            }
            case Op::Call:
            case Op::TailCall: {
                const uint32_t argc = ins.b;
                std::vector<IrTypeFact> arg_facts(argc, fact_unknown());
                for (uint32_t i = argc; i > 0; --i) {
                    if (!pop(arg_facts[i - 1]))
                        break;
                }
                IrTypeFact callee = fact_unknown();
                if (!aborted && !pop(callee))
                    break;
                if (aborted)
                    break;
                IrTypeFact result = fact_dynamic();
                bool call_scalar_valid = true;
                const uint8_t scalar_flags = static_cast<uint8_t>(
                    ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                 ski::bc::kInstrFlagScalarDirectCall));
                if ((ins.flags & (1u | 2u | 4u | 8u)) != 0) {
                    call_scalar_valid = false;
                    invalid_scalar("dynamic-call");
                } else if (scalar_flags == 0 ||
                           scalar_flags ==
                               (ski::bc::kInstrFlagScalarSelfCall |
                                ski::bc::kInstrFlagScalarDirectCall)) {
                    call_scalar_valid = false;
                    invalid_scalar("dynamic-call");
                } else if (callee.state != IrTypeState::Callable) {
                    call_scalar_valid = false;
                    invalid_scalar("stack-underflow");
                } else if (scalar_flags ==
                           ski::bc::kInstrFlagScalarSelfCall) {
                    if (argc != initial_params.size()) {
                        call_scalar_valid = false;
                        invalid_scalar("call-arity");
                    } else {
                        for (uint32_t i = 0; i < argc; ++i) {
                            if (!fact_is_exact(arg_facts[i]) ||
                                !fact_is_exact(initial_params[i]) ||
                                arg_facts[i].scalar !=
                                    initial_params[i].scalar) {
                                call_scalar_valid = false;
                                invalid_scalar("call-arg-type");
                                break;
                            }
                        }
                        if (call_scalar_valid) {
                            if (return_kind == ScalarKind::None) {
                                call_scalar_valid = false;
                                invalid_scalar("non-scalar-return");
                            } else {
                                result = fact_exact(return_kind);
                            }
                        }
                    }
                } else if (ins.a >= ir.call_descs.size()) {
                    call_scalar_valid = false;
                    invalid_scalar("missing-call-descriptor");
                } else {
                    const CallDesc &desc = ir.call_descs[ins.a];
                    if (!desc.scalar_direct ||
                        argc != desc.scalar_param_kinds.size()) {
                        call_scalar_valid = false;
                        invalid_scalar("non-scalar-direct-call");
                    } else {
                        for (uint32_t i = 0; i < argc; ++i) {
                            const ScalarKind expected =
                                static_cast<ScalarKind>(
                                    desc.scalar_param_kinds[i]);
                            if (!is_scalar(expected) ||
                                !fact_is_exact(arg_facts[i]) ||
                                arg_facts[i].scalar != expected) {
                                call_scalar_valid = false;
                                invalid_scalar("call-arg-type");
                                break;
                            }
                        }
                        const ScalarKind desc_return =
                            static_cast<ScalarKind>(
                                desc.scalar_return_kind);
                        if (call_scalar_valid) {
                            if (!is_scalar(desc_return)) {
                                call_scalar_valid = false;
                                invalid_scalar("non-scalar-call-return");
                            } else {
                                result = fact_exact(desc_return);
                            }
                        }
                    }
                }
                if (!call_scalar_valid)
                    scalar_valid = false;
                set_result(result);
                if (op == Op::TailCall) {
                    has_fallthrough = false;
                } else {
                    push(result);
                }
                break;
            }
            case Op::LoadConst: {
                if (ins.b >= ir.consts.size()) {
                    fail_analysis("missing-constant");
                    break;
                }
                const ScalarKind kind =
                    constant_scalar_kind(ir.consts[ins.b]);
                const IrTypeFact fact =
                    kind == ScalarKind::None ? fact_dynamic()
                                             : fact_exact(kind);
                push(fact);
                set_result(fact);
                break;
            }
            case Op::LoadParam: {
                const uint32_t mapped = plan_param(ins.b);
                if (mapped == UINT32_MAX) {
                    const IrTypeFact fact = fact_dynamic();
                    push(fact);
                    set_result(fact);
                    invalid_scalar("non-scalar-parameter");
                    break;
                }
                if (mapped >= state.params.size()) {
                    fail_analysis("missing-parameter");
                    break;
                }
                const IrTypeFact fact = state.params[mapped];
                push(fact);
                set_result(fact);
                if (!fact_is_exact(fact))
                    invalid_scalar("non-scalar-parameter");
                break;
            }
            case Op::StoreParam: {
                const uint32_t mapped = plan_param(ins.b);
                if (mapped == UINT32_MAX) {
                    IrTypeFact value = fact_unknown();
                    if (!pop(value))
                        break;
                    set_lhs(value);
                    push(fact_dynamic());
                    set_result(fact_dynamic());
                    invalid_scalar("non-scalar-parameter");
                    break;
                }
                if (mapped >= state.params.size()) {
                    fail_analysis("missing-parameter");
                    break;
                }
                IrTypeFact value = fact_unknown();
                if (!pop(value))
                    break;
                set_lhs(value);
                state.params[mapped] = value;
                push(value);
                set_result(value);
                const bool expected =
                    mapped < initial_params.size() &&
                    fact_is_exact(initial_params[mapped]);
                if (!expected || !fact_is_exact(value) ||
                    value.scalar != initial_params[mapped].scalar)
                    invalid_scalar("parameter-type-mismatch");
                break;
            }
            case Op::CompoundParam: {
                const uint32_t mapped = plan_param(ins.b);
                if (mapped == UINT32_MAX) {
                    IrTypeFact rhs = fact_unknown();
                    if (!pop(rhs))
                        break;
                    set_lhs(fact_dynamic());
                    set_rhs(rhs);
                    push(fact_dynamic());
                    set_result(fact_dynamic());
                    invalid_scalar("non-scalar-parameter");
                    break;
                }
                if (mapped >= state.params.size()) {
                    fail_analysis("missing-parameter");
                    break;
                }
                IrTypeFact rhs = fact_unknown();
                if (!pop(rhs))
                    break;
                const IrTypeFact lhs = state.params[mapped];
                set_lhs(lhs);
                set_rhs(rhs);
                ScalarKind result_kind = ScalarKind::None;
                const bool computed =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_binary_result(
                        static_cast<char>(ins.flags & 0x7fu), lhs.scalar,
                        rhs.scalar, result_kind);
                const IrTypeFact result =
                    computed ? fact_exact(result_kind) : fact_dynamic();
                state.params[mapped] = result;
                push(result);
                set_result(result);
                const bool expected =
                    mapped < initial_params.size() &&
                    fact_is_exact(initial_params[mapped]);
                if (!expected || !computed ||
                    !fact_is_exact(lhs) ||
                    lhs.scalar != initial_params[mapped].scalar ||
                    result_kind != initial_params[mapped].scalar)
                    invalid_scalar("parameter-type-mismatch");
                break;
            }
            case Op::IncDecParam: {
                const uint32_t mapped = plan_param(ins.b);
                if (mapped == UINT32_MAX) {
                    push(fact_dynamic());
                    set_result(fact_dynamic());
                    invalid_scalar("non-scalar-parameter");
                    break;
                }
                if (mapped >= state.params.size()) {
                    fail_analysis("missing-parameter");
                    break;
                }
                const IrTypeFact current = state.params[mapped];
                const bool ok =
                    fact_is_exact(current) &&
                    (current.scalar == ScalarKind::Int ||
                     current.scalar == ScalarKind::Float ||
                     current.scalar == ScalarKind::Byte);
                const IrTypeFact result =
                    ok ? current : fact_dynamic();
                state.params[mapped] = result;
                push(result);
                set_result(result);
                const bool expected =
                    mapped < initial_params.size() &&
                    fact_is_exact(initial_params[mapped]) &&
                    (initial_params[mapped].scalar == ScalarKind::Int ||
                     initial_params[mapped].scalar == ScalarKind::Float ||
                     initial_params[mapped].scalar == ScalarKind::Byte);
                if (!expected || !ok)
                    invalid_scalar("parameter-type-mismatch");
                break;
            }
            case Op::LoadSlot: {
                if (ins.b >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                const bool initialized = state.initialized[ins.b] != 0;
                const IrTypeFact fact =
                    initialized ? state.slots[ins.b] : fact_dynamic();
                push(fact);
                set_result(fact);
                const ScalarKind expected = declared_slot_kind(ins.b);
                if (expected == ScalarKind::None || !initialized) {
                    invalid_scalar("unknown-slot-type");
                } else if (!fact_is_exact(fact) ||
                           fact.scalar != expected) {
                    invalid_scalar("slot-type-mismatch");
                }
                break;
            }
            case Op::StoreSlot: {
                if (ins.b >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                IrTypeFact value = fact_unknown();
                if (!pop(value))
                    break;
                set_lhs(value);
                const bool was_initialized =
                    state.initialized[ins.b] != 0;
                state.initialized[ins.b] = 1;
                state.slots[ins.b] = value;
                push(value);
                set_result(value);
                const ScalarKind expected = declared_slot_kind(ins.b);
                if (expected == ScalarKind::None)
                    invalid_scalar("unknown-slot-type");
                else if (ir.slots[ins.b].is_const)
                    invalid_scalar("const-slot");
                else if (!was_initialized)
                    invalid_scalar("uninitialized-slot");
                else if (!record_slot_write(ins.b, value))
                    invalid_scalar("slot-type-mismatch");
                break;
            }
            case Op::DefineSlot: {
                if (ins.b >= slot_count || (ins.flags & 1) == 0) {
                    fail_analysis("unsupported-slot-define");
                    break;
                }
                IrTypeFact value = fact_unknown();
                if (!pop(value))
                    break;
                set_lhs(value);
                state.initialized[ins.b] = 1;
                state.slots[ins.b] = value;
                const IrTypeFact result = fact_dynamic();
                push(result);
                set_result(result);
                if (declared_slot_kind(ins.b) == ScalarKind::None) {
                    if (!record_slot_write(ins.b, value))
                        invalid_scalar("unknown-slot-type");
                } else if (!record_slot_write(ins.b, value)) {
                    invalid_scalar("slot-type-mismatch");
                }
                break;
            }
            case Op::ClearSlot: {
                if (ins.b >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                state.initialized[ins.b] = 0;
                state.slots[ins.b] = fact_dynamic();
                if (declared_slot_kind(ins.b) == ScalarKind::None)
                    invalid_scalar("unknown-slot-type");
                break;
            }
            case Op::CompoundSlot: {
                if (ins.b >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                IrTypeFact rhs = fact_unknown();
                if (!pop(rhs))
                    break;
                const bool was_initialized =
                    state.initialized[ins.b] != 0;
                const IrTypeFact lhs =
                    was_initialized ? state.slots[ins.b] : fact_dynamic();
                set_lhs(lhs);
                set_rhs(rhs);
                ScalarKind result_kind = ScalarKind::None;
                const bool computed =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_binary_result(
                        static_cast<char>(ins.flags & 0x7fu), lhs.scalar,
                        rhs.scalar, result_kind);
                const IrTypeFact result =
                    computed ? fact_exact(result_kind) : fact_dynamic();
                state.initialized[ins.b] = 1;
                state.slots[ins.b] = result;
                push(result);
                set_result(result);
                const ScalarKind expected = declared_slot_kind(ins.b);
                if (expected == ScalarKind::None)
                    invalid_scalar("unknown-slot-type");
                else if (ir.slots[ins.b].is_const)
                    invalid_scalar("const-slot");
                else if (!was_initialized)
                    invalid_scalar("uninitialized-slot");
                else if (!computed || result_kind != expected ||
                         !record_slot_write(ins.b, result))
                    invalid_scalar("slot-type-mismatch");
                break;
            }
            case Op::IncDecSlot: {
                if (ins.b >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                const bool was_initialized =
                    state.initialized[ins.b] != 0;
                const IrTypeFact current =
                    was_initialized ? state.slots[ins.b] : fact_dynamic();
                const bool ok =
                    fact_is_exact(current) &&
                    (current.scalar == ScalarKind::Int ||
                     current.scalar == ScalarKind::Float ||
                     current.scalar == ScalarKind::Byte);
                const IrTypeFact result =
                    ok ? current : fact_dynamic();
                state.slots[ins.b] = result;
                push(result);
                set_result(result);
                const ScalarKind expected = declared_slot_kind(ins.b);
                if (expected != ScalarKind::Int &&
                    expected != ScalarKind::Float &&
                    expected != ScalarKind::Byte)
                    invalid_scalar("slot-type-mismatch");
                else if (ir.slots[ins.b].is_const)
                    invalid_scalar("const-slot");
                else if (!was_initialized)
                    invalid_scalar("uninitialized-slot");
                else if (!ok || !record_slot_write(ins.b, result))
                    invalid_scalar("slot-type-mismatch");
                break;
            }
            case Op::BinarySlots: {
                const std::uint16_t left_index = ins.a;
                const std::uint16_t right_index =
                    static_cast<std::uint16_t>(ins.b & 0xffffu);
                const std::uint16_t dest_index =
                    static_cast<std::uint16_t>(ins.b >> 16);
                if (left_index >= slot_count || right_index >= slot_count ||
                    dest_index >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                const bool left_init =
                    state.initialized[left_index] != 0;
                const bool right_init =
                    state.initialized[right_index] != 0;
                const bool dest_init =
                    state.initialized[dest_index] != 0;
                const IrTypeFact left_fact = left_init
                    ? state.slots[left_index] : fact_dynamic();
                const IrTypeFact right_fact = right_init
                    ? state.slots[right_index] : fact_dynamic();
                set_lhs(left_fact);
                set_rhs(right_fact);
                ScalarKind result_kind = ScalarKind::None;
                const bool computed =
                    fact_is_exact(left_fact) &&
                    fact_is_exact(right_fact) &&
                    scalar_binary_flag_result(
                        ins.flags, left_fact.scalar, right_fact.scalar,
                        result_kind);
                const IrTypeFact result =
                    computed ? fact_exact(result_kind) : fact_dynamic();
                state.initialized[dest_index] = 1;
                state.slots[dest_index] = result;
                push(result);
                set_result(result);
                const ScalarKind left_kind =
                    declared_slot_kind(left_index);
                const ScalarKind right_kind =
                    declared_slot_kind(right_index);
                const ScalarKind dest_kind =
                    declared_slot_kind(dest_index);
                if (left_kind == ScalarKind::None ||
                    right_kind == ScalarKind::None ||
                    dest_kind == ScalarKind::None)
                    invalid_scalar("unknown-slot-type");
                else if (ir.slots[dest_index].is_const)
                    invalid_scalar("const-slot");
                else if (!left_init || !right_init || !dest_init)
                    invalid_scalar("uninitialized-slot");
                else if (!computed || result_kind != dest_kind ||
                         !record_slot_write(dest_index, result))
                    invalid_scalar("binary-type-mismatch");
                break;
            }
            case Op::BinarySlotConst: {
                if (ins.a >= slot_count) {
                    fail_analysis("missing-slot");
                    break;
                }
                if (ins.b >= ir.consts.size()) {
                    fail_analysis("missing-constant");
                    break;
                }
                const bool was_initialized =
                    state.initialized[ins.a] != 0;
                const IrTypeFact lhs = was_initialized
                    ? state.slots[ins.a] : fact_dynamic();
                const ScalarKind rhs_kind =
                    constant_scalar_kind(ir.consts[ins.b]);
                const IrTypeFact rhs =
                    rhs_kind == ScalarKind::None ? fact_dynamic()
                                                 : fact_exact(rhs_kind);
                set_lhs(lhs);
                set_rhs(rhs);
                ScalarKind result_kind = ScalarKind::None;
                const bool computed =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_binary_flag_result(
                        ins.flags, lhs.scalar, rhs.scalar, result_kind);
                const IrTypeFact result =
                    computed ? fact_exact(result_kind) : fact_dynamic();
                state.initialized[ins.a] = 1;
                state.slots[ins.a] = result;
                push(result);
                set_result(result);
                const ScalarKind expected = declared_slot_kind(ins.a);
                if (expected == ScalarKind::None)
                    invalid_scalar("unknown-slot-type");
                else if (ir.slots[ins.a].is_const)
                    invalid_scalar("const-slot");
                else if (!was_initialized)
                    invalid_scalar("uninitialized-slot");
                else if (!computed || rhs_kind == ScalarKind::None ||
                         result_kind != expected ||
                         !record_slot_write(ins.a, result))
                    invalid_scalar("binary-type-mismatch");
                break;
            }
            case Op::Pop: {
                IrTypeFact ignored = fact_unknown();
                if (!pop(ignored))
                    break;
                if (ignored.state == IrTypeState::Callable)
                    invalid_scalar("operand-type-mismatch");
                break;
            }
            case Op::Dup: {
                if (state.stack.empty()) {
                    fail_analysis("stack-underflow");
                    break;
                }
                const IrTypeFact fact = state.stack.back();
                push(fact);
                set_lhs(fact);
                set_result(fact);
                if (!fact_is_exact(fact))
                    invalid_scalar("operand-type-mismatch");
                break;
            }
            case Op::Swap: {
                if (state.stack.size() < 2) {
                    fail_analysis("stack-underflow");
                    break;
                }
                const IrTypeFact below =
                    state.stack[state.stack.size() - 2];
                const IrTypeFact above = state.stack.back();
                std::swap(state.stack.back(),
                          state.stack[state.stack.size() - 2]);
                set_lhs(below);
                set_rhs(above);
                if (!fact_is_exact(below) || !fact_is_exact(above))
                    invalid_scalar("operand-type-mismatch");
                break;
            }
            case Op::Neg: {
                IrTypeFact operand = fact_unknown();
                if (!pop(operand))
                    break;
                set_lhs(operand);
                const bool ok =
                    fact_is_exact(operand) &&
                    (operand.scalar == ScalarKind::Int ||
                     operand.scalar == ScalarKind::Float ||
                     operand.scalar == ScalarKind::Byte);
                const IrTypeFact result =
                    ok ? operand : fact_dynamic();
                push(result);
                set_result(result);
                if (!ok)
                    invalid_scalar("operand-type-mismatch");
                break;
            }
            case Op::BitNot: {
                IrTypeFact operand = fact_unknown();
                if (!pop(operand))
                    break;
                set_lhs(operand);
                const bool ok =
                    fact_is_exact(operand) &&
                    (operand.scalar == ScalarKind::Int ||
                     operand.scalar == ScalarKind::Byte);
                const IrTypeFact result =
                    ok ? operand : fact_dynamic();
                push(result);
                set_result(result);
                if (!ok)
                    invalid_scalar("operand-type-mismatch");
                break;
            }
            case Op::Not: {
                IrTypeFact operand = fact_unknown();
                if (!pop(operand))
                    break;
                set_lhs(operand);
                const bool ok = fact_is_exact(operand);
                const IrTypeFact result =
                    ok ? fact_exact(ScalarKind::Bool) : fact_dynamic();
                push(result);
                set_result(result);
                if (!ok)
                    invalid_scalar("operand-type-mismatch");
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
                IrTypeFact rhs = fact_unknown();
                IrTypeFact lhs = fact_unknown();
                if (!pop(rhs))
                    break;
                if (!pop(lhs))
                    break;
                set_lhs(lhs);
                set_rhs(rhs);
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
                ScalarKind result_kind = ScalarKind::None;
                const bool ok =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_binary_result(source, lhs.scalar, rhs.scalar,
                                         result_kind);
                const IrTypeFact result =
                    ok ? fact_exact(result_kind) : fact_dynamic();
                push(result);
                set_result(result);
                if (!ok)
                    invalid_scalar("binary-type-mismatch");
                break;
            }
            case Op::CmpEq:
            case Op::CmpNe:
            case Op::CmpLt:
            case Op::CmpLe:
            case Op::CmpGt:
            case Op::CmpGe: {
                IrTypeFact rhs = fact_unknown();
                IrTypeFact lhs = fact_unknown();
                if (!pop(rhs))
                    break;
                if (!pop(lhs))
                    break;
                set_lhs(lhs);
                set_rhs(rhs);
                const bool ok =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_compare_result(compare_code_for_op(op),
                                          lhs.scalar, rhs.scalar);
                const IrTypeFact result = fact_exact(ScalarKind::Bool);
                push(result);
                set_result(result);
                if (!ok)
                    invalid_scalar("compare-type-mismatch");
                break;
            }
            case Op::CmpJump: {
                IrTypeFact rhs = fact_unknown();
                IrTypeFact lhs = fact_unknown();
                if (!pop(rhs))
                    break;
                if (!pop(lhs))
                    break;
                set_lhs(lhs);
                set_rhs(rhs);
                const int code = ins.flags & 0x7f;
                const bool ok =
                    fact_is_exact(lhs) && fact_is_exact(rhs) &&
                    scalar_compare_result(code, lhs.scalar, rhs.scalar);
                if (!ok)
                    invalid_scalar("compare-type-mismatch");
                if (!enqueue(ins.b, state))
                    break;
                if (!enqueue(pc + 1, state))
                    break;
                has_fallthrough = false;
                break;
            }
            case Op::JumpIfFalse:
            case Op::JumpIfTrue: {
                IrTypeFact cond = fact_unknown();
                if (!pop(cond))
                    break;
                set_lhs(cond);
                if (!fact_is_exact(cond))
                    invalid_scalar("operand-type-mismatch");
                if (!enqueue(ins.b, state))
                    break;
                if (!enqueue(pc + 1, state))
                    break;
                has_fallthrough = false;
                break;
            }
            case Op::Jump: {
                if (!enqueue(ins.b, state))
                    break;
                has_fallthrough = false;
                break;
            }
            case Op::Return: {
                IrTypeFact value = fact_unknown();
                if (!pop(value))
                    break;
                set_lhs(value);
                if (return_slots[pc] < 0) {
                    return_slots[pc] =
                        static_cast<int>(out.return_facts.size());
                    out.return_facts.push_back(value);
                } else {
                    out.return_facts[static_cast<std::size_t>(
                        return_slots[pc])] = value;
                }
                const bool ok =
                    fact_is_exact(value) &&
                    (return_kind == ScalarKind::None ||
                     value.scalar == return_kind);
                if (!ok)
                    invalid_scalar(return_kind == ScalarKind::None
                                       ? "return-type-unchecked"
                                       : "return-type-mismatch");
                has_fallthrough = false;
                break;
            }
            case Op::CheckRedefine:
            case Op::StoreBack:
            case Op::StoreBackPlace:
            case Op::StoreResultBack:
            case Op::StoreResultBackPlace:
                generic_stack_op(0, 0);
                break;
            case Op::StoreName:
            case Op::CompoundName:
            case Op::StoreGlobal:
            case Op::CompoundGlobal:
            case Op::StoreUpvalue:
            case Op::CompoundUpvalue:
            case Op::BindFunc:
            case Op::BindTypeArgs:
            case Op::IsType:
            case Op::CheckType:
            case Op::Yield:
            case Op::CaseMatch:
            case Op::MatchTest:
            case Op::MatchBind:
            case Op::ListConcatSelf:
            case Op::StringAppendSelf:
                generic_stack_op(1, 1);
                break;
            case Op::IncDecName:
            case Op::IncDecGlobal:
            case Op::IncDecUpvalue:
            case Op::LoadUpvalue:
            case Op::Closure:
            case Op::ExportName:
            case Op::GetFieldOrEnum:
            case Op::DeclareStruct:
            case Op::DeclareEnum:
            case Op::DeclareProtocol:
            case Op::DeclareImpl:
            case Op::DeclarePackage:
            case Op::Import:
                generic_stack_op(0, 1);
                break;
            case Op::NewList:
                if (!generic_stack_op(ins.b, 1))
                    break;
                break;
            case Op::NewDict:
                if (!generic_stack_op(static_cast<uint64_t>(ins.b) * 2, 1))
                    break;
                break;
            case Op::GetIndex:
            case Op::GetIndexCached:
            case Op::GetField:
            case Op::GetFieldName:
                generic_stack_op(2, 1);
                break;
            case Op::GetIndexBaseCached: {
                if (ins.b >= ir.index_ops.size()) {
                    fail_analysis("missing-index-descriptor");
                    break;
                }
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                const bool const_key =
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].kind ==
                        ConstantKind::Value &&
                    ir.consts[desc.const_key].value != nullptr;
                const value_t *index_key =
                    const_key ? ir.consts[desc.const_key].value.get()
                              : nullptr;
                const bool scalar_key =
                    index_key &&
                    (index_key->type == T_int ||
                     index_key->type == T_float ||
                     index_key->type == T_bool ||
                     index_key->type == T_char ||
                     index_key->type == T_byte ||
                     index_key->type == T_string);
                if (method_fields > 0 &&
                    desc.base_kind == ski::bc::IndexBaseKind::Param &&
                    desc.base_index == 0 &&
                    desc.fields.size() == 1 && desc.fields[0] &&
                    (desc.slices.empty() || !desc.slices[0]) &&
                    scalar_key && index_key->type == T_string &&
                    desc.field_hint >= 1 &&
                    desc.field_hint <= method_fields &&
                    desc.scalar_result_kind >= 1 &&
                    desc.scalar_result_kind <= 5) {
                    const uint32_t field =
                        static_cast<uint32_t>(desc.field_hint - 1);
                    const ScalarKind kind =
                        static_cast<ScalarKind>(
                            desc.scalar_result_kind);
                    const IrTypeFact fact = fact_exact(kind);
                    if (field < state.params.size() &&
                        fact_is_exact(state.params[field]) &&
                        state.params[field].scalar == kind) {
                        push(fact);
                        set_result(fact);
                    } else {
                        push(fact);
                        set_result(fact);
                        invalid_scalar("method-receiver-field");
                    }
                } else if (desc.base_kind == ski::bc::IndexBaseKind::Global &&
                    desc.fields.size() == 1 && !desc.fields[0] &&
                    (desc.slices.empty() || !desc.slices[0]) &&
                    scalar_key && desc.scalar_result_kind >= 1 &&
                    desc.scalar_result_kind <= 5) {
                    const ScalarKind kind =
                        static_cast<ScalarKind>(
                            desc.scalar_result_kind);
                    const IrTypeFact fact = fact_exact(kind);
                    push(fact);
                    set_result(fact);
                } else {
                    generic_stack_op(const_key ? 0 : 1, 1);
                }
                break;
            }
            case Op::NewStruct:
            case Op::NewEnum:
                if (ins.b >= ir.constructs.size()) {
                    fail_analysis("missing-construct-descriptor");
                    break;
                }
                generic_stack_op(ir.constructs[ins.b].fields.size(), 1);
                break;
            case Op::DefineName:
                generic_stack_op((ins.flags & 1) != 0 ? 1 : 0, 1);
                break;
            case Op::AssignIndex:
            case Op::CompoundIndex:
            case Op::IncDecIndex: {
                if (ins.b >= ir.index_ops.size()) {
                    fail_analysis("missing-index-descriptor");
                    break;
                }
                const auto &desc = ir.index_ops[ins.b];
                uint64_t pops = 0;
                if (desc.const_key != UINT32_MAX) {
                    pops = op == Op::IncDecIndex ? 0 : 1;
                } else {
                    pops = desc.fields.size() +
                           (op == Op::IncDecIndex ? 0 : 1);
                }
                generic_stack_op(pops, 1);
                break;
            }
            case Op::CallMethod:
                generic_stack_op(static_cast<uint64_t>(ins.a) + 1, 1);
                break;
            case Op::CallSpread:
                if (ins.b >= ir.call_descs.size()) {
                    fail_analysis("missing-call-descriptor");
                    break;
                }
                generic_stack_op(
                    ir.call_descs[ins.b].spread.size() + 1, 1);
                break;
            case Op::ListAppendSelf:
                generic_stack_op(static_cast<uint64_t>(ins.a) + 2, 1);
                break;
            default: {
                std::string reason = "unsupported-opcode:";
                reason += op_name(op);
                fail_analysis(reason.c_str());
                break;
            }
        }
        if (aborted)
            break;
        if (op_visited[pc])
            scalar_valid = scalar_valid && out.ops[pc].scalar_valid;
        info.scalar_valid = scalar_valid;
        info.analyzed = true;
        out.ops[pc] = info;
        op_visited[pc] = 1;
        if (has_fallthrough && !enqueue(pc + 1, state))
            break;
    }

    for (std::size_t i = 0; i < slot_count; ++i) {
        out.slots[i] = slot_kinds[i] == ScalarKind::None
                           ? initial_slots[i]
                           : fact_exact(slot_kinds[i]);
    }
    if (aborted) {
        out.complete = false;
        return;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (!has_state[i] || !op_visited[i]) {
            out.failure_reason = "unreachable-ir";
            out.complete = false;
            return;
        }
    }
    out.complete = true;
}

} // namespace

void analyze_ir_types(const BytecodeIr &ir,
                      const std::vector<ScalarSlotInfo> &hints,
                      IrTypePlan &out) {
    static const std::vector<ScalarKind> no_param_hints;
    analyze_ir_types_impl(ir, hints, no_param_hints, ScalarKind::None,
                          out);
}

void analyze_ir_types(const BytecodeIr &ir, IrTypePlan &out) {
    static const std::vector<ScalarSlotInfo> empty;
    analyze_ir_types(ir, empty, out);
}

namespace {

bool compute_scalar_plan(const BytecodeIr &ir,
                         const std::vector<ScalarSlotInfo> &hints,
                         const IrTypePlan &types, ScalarPlan &out,
                         const char **reason_out) {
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
    if (ir.inout_receiver)
        return fail("method-or-inout");
    const uint32_t method_fields = compile_method_field_count(ir);
    if (ir.is_method && method_fields == 0)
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
    ScalarKind return_kind = ScalarKind::None;
    if (ir.checks_return_type) {
        return_kind = scalar_kind_from_constraint(&ir.return_type);
        if (return_kind == ScalarKind::None)
            return fail("non-scalar-return");
    } else {
        bool found_return = false;
        for (const IrTypeFact &fact : types.return_facts) {
            if (!fact_is_exact(fact))
                return fail("return-type-unchecked");
            if (!found_return) {
                return_kind = fact.scalar;
                found_return = true;
            } else if (return_kind != fact.scalar) {
                return fail("return-type-mismatch");
            }
        }
        for (std::size_t i = 0; i < ir.code.size(); ++i) {
            if (static_cast<Op>(ir.code[i].op) != Op::TailCall)
                continue;
            if (i >= types.ops.size() ||
                !fact_is_exact(types.ops[i].result))
                return fail("return-type-unchecked");
            if (!found_return) {
                return_kind = types.ops[i].result.scalar;
                found_return = true;
            } else if (return_kind != types.ops[i].result.scalar) {
                return fail("return-type-mismatch");
            }
        }
        if (!found_return || return_kind == ScalarKind::None)
            return fail("return-type-unchecked");
    }
    if (ir.param_types.size() < ir.nparams)
        return fail("missing-parameter-types");
    if (ir.code.empty())
        return fail("empty-ir");

    std::vector<ScalarParamInfo> params;
    const uint32_t scalar_param_count =
        method_fields > 0
            ? method_fields + (ir.nparams > 0 ? ir.nparams - 1 : 0)
            : ir.nparams;
    params.reserve(scalar_param_count);
    if (method_fields > 0) {
        for (uint32_t i = 0; i < method_fields; ++i) {
            const ScalarKind kind =
                i < types.params.size() && fact_is_exact(types.params[i])
                    ? types.params[i].scalar
                    : ir.scalar_method_receiver_fields[i].second;
            if (kind == ScalarKind::None)
                return fail("non-scalar-parameter");
            ScalarParamInfo info;
            info.index = i;
            info.kind = kind;
            info.entry_guard_required = true;
            params.push_back(info);
        }
        for (uint32_t i = 1; i < ir.nparams; ++i) {
            const uint32_t flat = method_fields + i - 1;
            const ScalarKind kind =
                flat < types.params.size() &&
                        fact_is_exact(types.params[flat])
                    ? types.params[flat].scalar
                    : scalar_kind_from_constraint(&ir.param_types[i]);
            if (kind == ScalarKind::None)
                return fail("non-scalar-parameter");
            ScalarParamInfo info;
            info.index = flat;
            info.kind = kind;
            info.entry_guard_required = true;
            params.push_back(info);
        }
    } else {
        for (uint32_t i = 0; i < ir.nparams; ++i) {
            const ScalarKind kind =
                i < types.params.size() && fact_is_exact(types.params[i])
                    ? types.params[i].scalar
                    : scalar_kind_from_constraint(&ir.param_types[i]);
            if (kind == ScalarKind::None)
                return fail("non-scalar-parameter");
            ScalarParamInfo info;
            info.index = i;
            info.kind = kind;
            info.entry_guard_required = true;
            params.push_back(info);
        }
    }

    std::vector<ScalarSlotInfo> slots;
    slots.reserve(ir.slots.size());
    for (std::size_t i = 0; i < ir.slots.size(); ++i) {
        ScalarKind kind = ScalarKind::None;
        if (i < types.slots.size() && fact_is_exact(types.slots[i]))
            kind = types.slots[i].scalar;
        if (kind == ScalarKind::None) {
            kind = scalar_kind_from_constraint(&ir.slots[i].type);
            if (kind == ScalarKind::None && i < hints.size())
                kind = hints[i].kind;
        }
        ScalarSlotInfo info;
        info.index = static_cast<uint32_t>(i);
        info.kind = kind;
        info.immutable = ir.slots[i].is_const;
        slots.push_back(info);
    }

    if (!types.complete) {
        return fail(types.failure_reason.empty()
                        ? "type-analysis-incomplete"
                        : types.failure_reason.c_str());
    }
    if (types.scalar_flow_conflict)
        return fail("control-flow-merge-conflict");
    for (std::size_t i = 0; i < ir.code.size(); ++i) {
        if (i >= types.ops.size() || !types.ops[i].scalar_valid) {
            return fail(types.scalar_failure_reason.empty()
                            ? "scalar-plan-ineligible"
                            : types.scalar_failure_reason.c_str());
        }
    }

    std::vector<ScalarOpInfo> ops(ir.code.size());
    auto as_scalar = [](const IrTypeFact &fact) -> ScalarKind {
        return fact_is_exact(fact) ? fact.scalar : ScalarKind::None;
    };
    for (std::size_t i = 0; i < ir.code.size(); ++i) {
        ops[i].pc = static_cast<uint32_t>(i);
        if (i < types.ops.size()) {
            ops[i].lhs_kind = as_scalar(types.ops[i].lhs);
            ops[i].rhs_kind = as_scalar(types.ops[i].rhs);
            ops[i].result_kind = as_scalar(types.ops[i].result);
        }
    }

    out.version = 1;
    out.eligible = true;
    out.return_kind = return_kind;
    out.params = std::move(params);
    out.slots = std::move(slots);
    out.ops = std::move(ops);
    return true;
}

int scalar_kind_preference(ScalarKind kind) {
    switch (kind) {
        case ScalarKind::Int: return 0;
        case ScalarKind::Float: return 1;
        case ScalarKind::Bool: return 2;
        case ScalarKind::Char: return 3;
        case ScalarKind::Byte: return 4;
        default: return 5;
    }
}

struct scalar_candidate_score {
    bool valid = false;
    int mixed_ops = 0;
    int kind_rank = 0;
    int return_rank = 0;
};

bool candidate_score_better(const scalar_candidate_score &a,
                            const scalar_candidate_score &b) {
    if (a.valid != b.valid)
        return a.valid;
    if (!a.valid)
        return false;
    if (a.mixed_ops != b.mixed_ops)
        return a.mixed_ops < b.mixed_ops;
    if (a.kind_rank != b.kind_rank)
        return a.kind_rank < b.kind_rank;
    return a.return_rank < b.return_rank;
}

bool has_scalar_self_call(const BytecodeIr &ir) {
    for (const Instr &ins : ir.code) {
        const Op op = static_cast<Op>(ins.op);
        if (op != Op::Call && op != Op::TailCall)
            continue;
        if ((ins.flags & kInstrFlagScalarSelfCall) != 0)
            return true;
    }
    return false;
}

scalar_candidate_score score_scalar_candidate(
    const BytecodeIr &ir, const IrTypePlan &types,
    const ScalarPlan &plan, const std::vector<ScalarKind> &assignment) {
    scalar_candidate_score score;
    score.valid = true;
    for (std::size_t i = 0; i < ir.code.size() && i < types.ops.size();
         ++i) {
        const IrOpTypeInfo &info = types.ops[i];
        if (!info.lhs_present || !info.rhs_present)
            continue;
        if (fact_is_exact(info.lhs) && fact_is_exact(info.rhs) &&
            info.lhs.scalar != info.rhs.scalar)
            ++score.mixed_ops;
    }
    for (ScalarKind kind : assignment)
        score.kind_rank += scalar_kind_preference(kind);
    score.return_rank = scalar_kind_preference(plan.return_kind);
    return score;
}

} // namespace

void annotate_scalar_method_fields(BytecodeIr &ir) {
    const uint32_t method_fields = compile_method_field_count(ir);
    if (method_fields == 0)
        return;
    for (ski::bc::IndexDesc &desc : ir.index_ops) {
        if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
            desc.base_index != 0 || desc.fields.size() != 1 ||
            !desc.fields[0] ||
            (!desc.slices.empty() && desc.slices[0]) ||
            desc.const_key >= ir.consts.size() ||
            ir.consts[desc.const_key].kind != ConstantKind::Value ||
            !ir.consts[desc.const_key].value ||
            ir.consts[desc.const_key].value->type != T_string)
            continue;
        const std::string &name =
            ((const struct string_value_t *)
                 ir.consts[desc.const_key].value.get())
                ->value;
        bool found = false;
        for (uint32_t i = 0; i < method_fields; ++i) {
            if (ir.scalar_method_receiver_fields[i].first != name)
                continue;
            desc.field_hint = static_cast<uint16_t>(i + 1);
            desc.scalar_result_kind = static_cast<uint8_t>(
                ir.scalar_method_receiver_fields[i].second);
            found = true;
            break;
        }
        if (!found) {
            desc.field_hint = 0;
            desc.scalar_result_kind = 0;
        }
    }
}

void build_scalar_plan(BytecodeIr &ir) {
    annotate_scalar_method_fields(ir);
    const std::vector<ScalarSlotInfo> hints = ir.scalar_plan.slots;
    IrTypePlan types;
    ScalarPlan plan;
    const char *reason = NULL;
    bool plan_ready = false;

    bool allow_search =
        ir.param_types.size() >= ir.nparams &&
        ir.param_unannotated.size() >= ir.nparams;
    std::vector<uint32_t> inferable;
    const uint32_t method_fields = compile_method_field_count(ir);
    if (ir.is_method && method_fields == 0)
        allow_search = false;
    if (allow_search) {
        for (uint32_t i = (method_fields > 0 ? 1u : 0u);
             i < ir.nparams; ++i) {
            const bool unannotated = ir.param_unannotated[i] != 0;
            const ScalarKind explicit_kind =
                scalar_kind_from_constraint(&ir.param_types[i]);
            if (unannotated) {
                if (explicit_kind != ScalarKind::None ||
                    ir.param_types[i].kind != TYPE_ANY ||
                    ir.param_types[i].nullable) {
                    allow_search = false;
                    break;
                }
                inferable.push_back(i);
            } else if (explicit_kind == ScalarKind::None) {
                allow_search = false;
                break;
            }
        }
    }
    bool search_return = false;
    ScalarKind fixed_return = ScalarKind::None;
    if (allow_search) {
        if (ir.checks_return_type) {
            fixed_return =
                scalar_kind_from_constraint(&ir.return_type);
            if (fixed_return == ScalarKind::None)
                allow_search = false;
        } else {
            search_return = true;
        }
        if (allow_search && inferable.empty() &&
            !(search_return && has_scalar_self_call(ir)))
            allow_search = false;
    }

    if (allow_search) {
        static const ScalarKind kinds[] = {
            ScalarKind::Int, ScalarKind::Float, ScalarKind::Bool,
            ScalarKind::Char, ScalarKind::Byte};
        std::vector<ScalarKind> return_candidates;
        if (search_return) {
            for (ScalarKind kind : kinds)
                return_candidates.push_back(kind);
        } else {
            return_candidates.push_back(fixed_return);
        }

        bool found = false;
        scalar_candidate_score best_score;
        IrTypePlan best_types;
        ScalarPlan best_plan;
        auto evaluate_assignment =
            [&](const std::vector<ScalarKind> &assignment) {
                scalar_candidate_score assignment_best;
                for (ScalarKind return_candidate : return_candidates) {
                    std::vector<ScalarKind> param_hints(
                        ir.nparams, ScalarKind::None);
                    for (std::size_t i = 0; i < inferable.size(); ++i)
                        param_hints[inferable[i]] = assignment[i];
                    IrTypePlan trial_types;
                    analyze_ir_types_impl(ir, hints, param_hints,
                                          return_candidate, trial_types);
                    ScalarPlan trial_plan;
                    const char *trial_reason = NULL;
                    if (!compute_scalar_plan(ir, hints, trial_types,
                                             trial_plan, &trial_reason))
                        continue;
                    scalar_candidate_score score = score_scalar_candidate(
                        ir, trial_types, trial_plan, assignment);
                    if (!assignment_best.valid ||
                        candidate_score_better(score, assignment_best))
                        assignment_best = score;
                    if (!found ||
                        candidate_score_better(score, best_score)) {
                        found = true;
                        best_score = score;
                        best_types = std::move(trial_types);
                        best_plan = std::move(trial_plan);
                    }
                }
                return assignment_best;
            };

        const std::size_t k = inferable.size();
        if (k <= 3) {
            std::uint64_t combinations = 1;
            for (std::size_t i = 0; i < k; ++i)
                combinations *= 5;
            std::vector<ScalarKind> assignment(k, ScalarKind::Int);
            for (std::uint64_t combo = 0; combo < combinations; ++combo) {
                std::uint64_t code = combo;
                for (std::size_t i = 0; i < k; ++i) {
                    assignment[i] = kinds[code % 5];
                    code /= 5;
                }
                evaluate_assignment(assignment);
            }
        } else {
            std::vector<ScalarKind> current(k, ScalarKind::Int);
            scalar_candidate_score current_score;
            bool have_current = false;
            for (ScalarKind kind : kinds) {
                std::vector<ScalarKind> candidate(k, kind);
                scalar_candidate_score score =
                    evaluate_assignment(candidate);
                if (score.valid &&
                    (!have_current ||
                     candidate_score_better(score, current_score))) {
                    current = std::move(candidate);
                    current_score = score;
                    have_current = true;
                }
            }
            if (have_current) {
                for (int pass = 0; pass < 4; ++pass) {
                    bool improved = false;
                    for (std::size_t i = 0; i < k; ++i) {
                        for (ScalarKind kind : kinds) {
                            if (kind == current[i])
                                continue;
                            std::vector<ScalarKind> candidate = current;
                            candidate[i] = kind;
                            scalar_candidate_score score =
                                evaluate_assignment(candidate);
                            if (score.valid &&
                                candidate_score_better(score,
                                                       current_score)) {
                                current = std::move(candidate);
                                current_score = score;
                                improved = true;
                            }
                        }
                    }
                    if (!improved)
                        break;
                }
            }
        }
        if (found) {
            types = std::move(best_types);
            plan = std::move(best_plan);
            plan_ready = true;
        }
    }
    if (!plan_ready)
        analyze_ir_types(ir, hints, types);

    std::uint64_t analyzed_ops = 0;
    std::uint64_t scalar_valid_ops = 0;
    std::uint64_t exact_facts = 0;
    std::uint64_t dynamic_facts = 0;
    std::uint64_t unknown_facts = 0;
    for (const IrOpTypeInfo &op : types.ops) {
        if (!op.analyzed)
            continue;
        ++analyzed_ops;
        if (op.scalar_valid)
            ++scalar_valid_ops;
        auto count_fact = [&](const IrTypeFact &fact, bool present) {
            if (!present)
                return;
            if (fact_is_exact(fact))
                ++exact_facts;
            else if (fact.state == IrTypeState::Unknown)
                ++unknown_facts;
            else
                ++dynamic_facts;
        };
        count_fact(op.lhs, op.lhs_present);
        count_fact(op.rhs, op.rhs_present);
        count_fact(op.result, op.result_present);
    }
    ski::optstats::note_ir_type_plan(
        types.complete,
        types.failure_reason.empty() ? NULL
                                     : types.failure_reason.c_str(),
        ir.code.size(), analyzed_ops, scalar_valid_ops, exact_facts,
        dynamic_facts, unknown_facts);

    if (!plan_ready)
        plan_ready = compute_scalar_plan(ir, hints, types, plan, &reason);
    const bool top_level = ir.name.rfind("<top>", 0) == 0;
    const std::uint64_t instructions = ir.code.size();
    std::uint64_t typed_slots = 0;
    for (std::size_t i = 0; i < ir.slots.size(); ++i) {
        if (i < types.slots.size() && fact_is_exact(types.slots[i]))
            ++typed_slots;
    }
    if (!plan_ready) {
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
bool scalar_plan_flattened_method(const BytecodeIr &ir,
                                  const ScalarPlan &plan,
                                  uint32_t &field_count) {
    field_count = 0;
    if (!ir.is_method || ir.inout_receiver || !plan.eligible ||
        plan.version != 1 || ir.nparams == 0 ||
        plan.params.size() < static_cast<std::size_t>(ir.nparams))
        return false;
    const uint32_t fields = static_cast<uint32_t>(
        plan.params.size() - (ir.nparams - 1));
    if (fields == 0)
        return false;
    for (uint32_t i = 0; i < plan.params.size(); ++i) {
        if (plan.params[i].index != i ||
            plan.params[i].kind == ScalarKind::None)
            return false;
    }
    field_count = fields;
    return true;
}

uint32_t scalar_plan_ir_param_index(const BytecodeIr &ir,
                                    const ScalarPlan &plan,
                                    uint32_t ir_index) {
    uint32_t fields = 0;
    if (!scalar_plan_flattened_method(ir, plan, fields))
        return ir_index;
    if (ir_index == 0 || ir_index >= ir.nparams)
        return UINT32_MAX;
    return fields + ir_index - 1;
}

uint32_t scalar_compile_param_index(const BytecodeIr &ir,
                                    uint32_t receiver_fields,
                                    uint32_t ir_index) {
    if (receiver_fields == 0)
        return ir_index;
    if (ir_index == 0 || ir_index >= ir.nparams)
        return UINT32_MAX;
    return receiver_fields + ir_index - 1;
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
