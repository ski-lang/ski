#include "bytecode.h"

#include <cstdio>
#include <string>
#include <vector>

using ski::bc::BytecodeIr;
using ski::bc::Constant;
using ski::bc::ConstantKind;
using ski::bc::Instr;
using ski::bc::IrOpTypeInfo;
using ski::bc::IrTypeFact;
using ski::bc::IrTypePlan;
using ski::bc::IrTypeState;
using ski::bc::Op;
using ski::bc::ScalarKind;

static int failures = 0;

static void expect(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++failures;
    }
}

static Instr make(Op op, uint8_t flags = 0, uint16_t a = 0,
                  uint32_t b = 0) {
    Instr ins;
    ins.op = static_cast<uint8_t>(op);
    ins.flags = flags;
    ins.a = a;
    ins.b = b;
    return ins;
}

static type_constraint scalar_type(enum type_constraint_kind kind) {
    type_constraint type{};
    type.kind = kind;
    return type;
}

static bool fact_is(const IrTypeFact &fact, IrTypeState state,
                    ScalarKind kind = ScalarKind::None) {
    return fact.state == state &&
           (state != IrTypeState::Exact || fact.scalar == kind);
}

int main() {
    {
        BytecodeIr ir;
        ir.nparams = 2;
        ir.required_params = 2;
        ir.param_types = {scalar_type(TYPE_INT), scalar_type(TYPE_INT)};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 1));
        ir.code.push_back(make(Op::Add));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete, "straight-line scalar analysis completes");
        expect(plan.ops.size() == 4, "ops indexed by pc");
        expect(plan.return_facts.size() == 1, "return fact recorded");
        expect(fact_is(plan.return_facts[0], IrTypeState::Exact,
                       ScalarKind::Int),
               "return fact is exact int");
        const IrOpTypeInfo &add = plan.ops[2];
        expect(add.analyzed && add.scalar_valid, "add analyzed/scalar-valid");
        expect(fact_is(add.lhs, IrTypeState::Exact, ScalarKind::Int) &&
                   fact_is(add.rhs, IrTypeState::Exact, ScalarKind::Int) &&
                   fact_is(add.result, IrTypeState::Exact, ScalarKind::Int),
               "add operand/result facts exact int");

        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible, "scalar plan derived from type plan");
        expect(ir.scalar_plan.version == 1,
               "scalar plan serialized version stays 1");
        expect(ir.scalar_plan.return_kind == ScalarKind::Int,
               "scalar return kind preserved");
        expect(ir.scalar_plan.ops[2].result_kind == ScalarKind::Int,
               "scalar op kinds derived from operand facts");
    }

    {
        BytecodeIr ir;
        ir.nparams = 3;
        ir.required_params = 3;
        ir.param_types = {scalar_type(TYPE_BOOL), scalar_type(TYPE_INT),
                          scalar_type(TYPE_INT)};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::JumpIfFalse, 0, 0, 4));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 1));
        ir.code.push_back(make(Op::Jump, 0, 0, 5));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 2));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete, "same-kind branch analysis completes");
        expect(plan.ops[5].analyzed, "merge target analyzed");
        expect(fact_is(plan.ops[5].lhs, IrTypeState::Exact,
                       ScalarKind::Int),
               "branch merge keeps exact int");
        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "same-kind branch scalar plan eligible");
    }

    {
        BytecodeIr ir;
        ir.nparams = 3;
        ir.required_params = 3;
        ir.param_types = {scalar_type(TYPE_BOOL), scalar_type(TYPE_INT),
                          scalar_type(TYPE_FLOAT)};
        ir.return_type = scalar_type(TYPE_FLOAT);
        ir.checks_return_type = true;
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::JumpIfFalse, 0, 0, 4));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 1));
        ir.code.push_back(make(Op::Jump, 0, 0, 5));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 2));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete,
               "mismatched branch still produces operand plan");
        expect(fact_is(plan.ops[5].lhs, IrTypeState::Dynamic),
               "incompatible branch kinds merge to dynamic");
        expect(!plan.ops[5].scalar_valid,
               "dynamic branch merge rejected by scalar plan view");
        ski::bc::build_scalar_plan(ir);
        expect(!ir.scalar_plan.eligible,
               "mismatched branch scalar plan ineligible");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_INT)};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        Constant name;
        name.kind = ConstantKind::Name;
        name.name = "unknown_callable";
        ir.consts.push_back(std::move(name));
        ir.code.push_back(make(Op::LoadName, 0, 0, 0));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::Call, 0, 0, 1));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete, "unknown call boundary analysis completes");
        expect(fact_is(plan.ops[2].result, IrTypeState::Dynamic),
               "unknown call result is dynamic");
        expect(!plan.ops[2].scalar_valid,
               "unknown call is not scalar-valid");
        expect(!plan.ops[3].scalar_valid,
               "dynamic return is not scalar-valid");
        ski::bc::build_scalar_plan(ir);
        expect(!ir.scalar_plan.eligible,
               "unknown call scalar plan ineligible");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_INT)};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        ski::bc::SlotDesc slot;
        slot.name = "inferred";
        slot.type = scalar_type(TYPE_ANY);
        ir.slots.push_back(std::move(slot));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::DefineSlot, 1, 0, 0));
        ir.code.push_back(make(Op::Pop));
        ir.code.push_back(make(Op::LoadSlot, 0, 0, 0));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete, "flow-proven slot analysis completes");
        expect(fact_is(plan.slots[0], IrTypeState::Exact,
                       ScalarKind::Int),
               "flow analysis proves slot scalar kind without hint");
        expect(plan.ops[3].scalar_valid,
               "flow-proven slot load is scalar-valid");
        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "flow-proven slot enables scalar plan");
        expect(ir.scalar_plan.slots[0].kind == ScalarKind::Int,
               "flow-proven slot kind exported in ScalarPlan");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_INT)};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        ski::bc::SlotDesc slot;
        slot.name = "x";
        slot.type = scalar_type(TYPE_INT);
        ir.slots.push_back(std::move(slot));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::DefineSlot, 1, 0, 0));
        ir.code.push_back(make(Op::Pop));
        ir.code.push_back(make(Op::LoadSlot, 0, 0, 0));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(plan.complete, "slot flow analysis completes");
        expect(fact_is(plan.ops[3].result, IrTypeState::Exact,
                       ScalarKind::Int),
               "slot keeps exact scalar after define");
        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "slot define/load scalar plan eligible");
    }


    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_ANY)};
        ir.param_unannotated = {1};
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::Add));
        ir.code.push_back(make(Op::Return));

        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "unannotated scalar parameter gets guarded plan");
        expect(ir.scalar_plan.params.size() == 1 &&
                   ir.scalar_plan.params[0].kind == ScalarKind::Int &&
                   ir.scalar_plan.params[0].entry_guard_required,
               "unannotated parameter infers guarded int kind");
        expect(ir.scalar_plan.return_kind == ScalarKind::Int,
               "unannotated parameter plan infers return kind");
        expect(ir.scalar_plan.ops[2].result_kind == ScalarKind::Int,
               "inferred parameter feeds scalar op kind");
    }


    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_ANY)};
        ir.param_unannotated = {1};
        Constant self_name;
        self_name.kind = ConstantKind::Name;
        self_name.name = "self_rec";
        ir.consts.push_back(std::move(self_name));
        ir.code.push_back(make(Op::LoadName,
                               ski::bc::kInstrFlagScalarSelfCall, 0, 0));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::Call,
                               ski::bc::kInstrFlagScalarSelfCall, 0, 1));
        ir.code.push_back(make(Op::Return));

        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "unannotated self call infers guarded scalar plan");
        expect(ir.scalar_plan.params.size() == 1 &&
                   ir.scalar_plan.params[0].kind == ScalarKind::Int &&
                   ir.scalar_plan.return_kind == ScalarKind::Int,
               "self call infers matching parameter/return kind");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_ANY)};
        ir.param_unannotated = {0};
        ir.return_type = scalar_type(TYPE_INT);
        ir.checks_return_type = true;
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::Return));

        ski::bc::build_scalar_plan(ir);
        expect(!ir.scalar_plan.eligible,
               "explicit any parameter stays off scalar fast path");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_ANY)};
        ir.param_unannotated = {1};
        ski::bc::SlotDesc slot;
        slot.name = "forced_float";
        slot.type = scalar_type(TYPE_FLOAT);
        ir.slots.push_back(std::move(slot));
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::DefineSlot, 1, 0, 0));
        ir.code.push_back(make(Op::Pop));
        ir.code.push_back(make(Op::LoadSlot, 0, 0, 0));
        ir.code.push_back(make(Op::Return));

        ski::bc::build_scalar_plan(ir);
        expect(ir.scalar_plan.eligible,
               "unannotated parameter selects matching scalar kind");
        expect(ir.scalar_plan.params[0].kind == ScalarKind::Float &&
                   ir.scalar_plan.return_kind == ScalarKind::Float,
               "float slot forces unannotated parameter to infer float");
    }

    {
        BytecodeIr ir;
        ir.nparams = 1;
        ir.required_params = 1;
        ir.param_types = {scalar_type(TYPE_INT)};
        ir.code.push_back(make(Op::LoadParam, 0, 0, 0));
        ir.code.push_back(make(Op::IterNew, 0, 0, 0));
        ir.code.push_back(make(Op::Return));

        IrTypePlan plan;
        ski::bc::analyze_ir_types(ir, plan);
        expect(!plan.complete, "unsupported opcode stops analysis");
        expect(plan.failure_reason.rfind("unsupported-opcode:", 0) == 0,
               "unsupported opcode reason recorded");
        expect(plan.ops[0].analyzed && !plan.ops[1].analyzed,
               "partial plan retains analyzed prefix only");
    }

    if (failures != 0)
        return 1;
    std::printf("ir type analysis tests passed\n");
    return 0;
}
