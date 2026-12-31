#include "vm_executor.h"

#include "scalar_contract.h"

#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace vm_exec {

namespace {

#if defined(_MSC_VER)
#define VM_SCALAR_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define VM_SCALAR_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define VM_SCALAR_ALWAYS_INLINE inline
#endif

using SK = ski::bc::ScalarKind;
using ski::bc::CallDesc;
using ski::bc::ScalarOpInfo;
using ski::bc::ScalarPlan;

inline double scalar_bits_to_double(uint64_t bits) {
    double value = 0.0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline uint64_t scalar_double_to_bits(double value) {
    uint64_t bits = 0;
    std::memcpy(&bits, &value, sizeof(value));
    return bits;
}

inline uint64_t scalar_one_bits(SK kind) {
    return kind == SK::Float ? scalar_double_to_bits(1.0) : uint64_t(1);
}

bool scalar_value_bits(const value_t *value, SK kind, uint64_t &bits) {
    if (!value)
        return false;
    switch (kind) {
        case SK::Int:
            if (value->type != T_int)
                return false;
            bits = static_cast<uint64_t>(
                reinterpret_cast<const int_value_t *>(value)->value);
            return true;
        case SK::Float:
            if (value->type != T_float)
                return false;
            bits = scalar_double_to_bits(
                reinterpret_cast<const float_value_t *>(value)->value);
            return true;
        case SK::Bool:
            if (value->type != T_bool)
                return false;
            bits = reinterpret_cast<const bool_value_t *>(value)->value ? 1 : 0;
            return true;
        case SK::Char:
            if (value->type != T_char)
                return false;
            bits = reinterpret_cast<const char_value_t *>(value)->value;
            return true;
        case SK::Byte:
            if (value->type != T_byte)
                return false;
            bits = reinterpret_cast<const byte_value_t *>(value)->value;
            return true;
        case SK::None:
        default:
            return false;
    }
}

value_t *scalar_box_value(SK kind, uint64_t bits) {
    switch (kind) {
        case SK::Int:
            return newintval_fast(static_cast<long long>(bits));
        case SK::Float:
            return newfloatval(scalar_bits_to_double(bits));
        case SK::Bool:
            return newboolval(bits != 0);
        case SK::Char:
            return newcharval(static_cast<unsigned int>(bits));
        case SK::Byte:
            return newbyteval(static_cast<unsigned int>(bits & 0xFFu));
        case SK::None:
        default:
            return nullptr;
    }
}

bool scalar_constant_bits(const ski::bc::Constant &constant, SK kind,
                          uint64_t &bits) {
    bits = 0;
    if (kind == SK::None)
        return true;
    if (constant.kind != ski::bc::ConstantKind::Value || !constant.value)
        return false;
    const value_t *value = constant.value.get();
    switch (kind) {
        case SK::Int:
            if (value->type != T_int)
                return false;
            bits = static_cast<uint64_t>(
                reinterpret_cast<const int_value_t *>(value)->value);
            return true;
        case SK::Float:
            if (value->type != T_float)
                return false;
            bits = scalar_double_to_bits(
                reinterpret_cast<const float_value_t *>(value)->value);
            return true;
        case SK::Bool:
            if (value->type != T_bool)
                return false;
            bits = reinterpret_cast<const bool_value_t *>(value)->value ? 1 : 0;
            return true;
        case SK::Char:
            if (value->type != T_char)
                return false;
            bits = reinterpret_cast<const char_value_t *>(value)->value;
            return true;
        case SK::Byte:
            if (value->type != T_byte)
                return false;
            bits = reinterpret_cast<const byte_value_t *>(value)->value;
            return true;
        case SK::None:
        default:
            return false;
    }
}

inline void scalar_set_location(const ski::bc::SourceLoc *loc) {
    if (loc && loc->line > 0)
        diag_set_location(loc->line, loc->column);
}

void scalar_report_failure(value_t *value) {
    if (value)
        freeval(value);
}

bool scalar_binary_contract(char op, SK lhs_kind, uint64_t lhs_bits,
                            SK rhs_kind, uint64_t rhs_bits, SK result_kind,
                            uint64_t &out, const ski::bc::SourceLoc *loc) {
    const long long lhs_int =
        lhs_kind == SK::Byte
            ? static_cast<long long>(lhs_bits & 0xFFu)
            : static_cast<long long>(lhs_bits);
    const long long rhs_int =
        rhs_kind == SK::Byte
            ? static_cast<long long>(rhs_bits & 0xFFu)
            : static_cast<long long>(rhs_bits);
    if (result_kind == SK::Int) {
        long long result = 0;
        if ((op == 's' || op == 'r' || op == 'z') &&
            (lhs_kind == SK::Byte || rhs_kind == SK::Byte)) {
            if (ski::scalar::byte_mixed_shift(op, lhs_int, rhs_int,
                                              lhs_kind == SK::Byte, result)) {
                out = static_cast<uint64_t>(result);
                return true;
            }
            scalar_set_location(loc);
            scalar_report_failure(ski::scalar::apply_byte_mixed_shift(
                op, lhs_int, rhs_int, lhs_kind == SK::Byte));
            return false;
        }
        if (ski::scalar::int_binary(op, lhs_int, rhs_int, result)) {
            out = static_cast<uint64_t>(result);
            return true;
        }
        scalar_set_location(loc);
        scalar_report_failure(
            ski::scalar::apply_int_binary(op, lhs_int, rhs_int));
        return false;
    }
    if (result_kind == SK::Byte) {
        long long result = 0;
        if (ski::scalar::byte_binary(op, lhs_int, rhs_int, result)) {
            out = static_cast<uint64_t>(result & 0xFF);
            return true;
        }
        scalar_set_location(loc);
        scalar_report_failure(
            ski::scalar::apply_byte_binary(op, lhs_int, rhs_int));
        return false;
    }
    if (result_kind == SK::Float) {
        auto as_double = [](SK kind, uint64_t bits) -> double {
            if (kind == SK::Float)
                return scalar_bits_to_double(bits);
            if (kind == SK::Byte)
                return static_cast<double>(bits & 0xFFu);
            return static_cast<double>(static_cast<long long>(bits));
        };
        const double lhs = as_double(lhs_kind, lhs_bits);
        const double rhs = as_double(rhs_kind, rhs_bits);
        double result = 0.0;
        if (ski::scalar::float_binary(op, lhs, rhs, result)) {
            out = scalar_double_to_bits(result);
            return true;
        }
        scalar_set_location(loc);
        scalar_report_failure(
            ski::scalar::apply_float_binary(op, lhs, rhs));
        return false;
    }
    scalar_set_location(loc);
    yyerror("internal scalar fast path kind mismatch");
    return false;
}

VM_SCALAR_ALWAYS_INLINE bool scalar_binary_fast(
    char op, SK lhs_kind, uint64_t lhs_bits,
                        SK rhs_kind, uint64_t rhs_bits, SK result_kind,
                        uint64_t &out, const ski::bc::SourceLoc *loc) {
    constexpr long long kMin =
        std::numeric_limits<long long>::min();
    constexpr long long kMax =
        std::numeric_limits<long long>::max();
    if (result_kind == SK::Int && lhs_kind != SK::Float &&
        rhs_kind != SK::Float &&
        (lhs_kind == SK::Int || lhs_kind == SK::Byte) &&
        (rhs_kind == SK::Int || rhs_kind == SK::Byte)) {
        const long long lhs =
            lhs_kind == SK::Byte
                ? static_cast<long long>(lhs_bits & 0xFFu)
                : static_cast<long long>(lhs_bits);
        const long long rhs =
            rhs_kind == SK::Byte
                ? static_cast<long long>(rhs_bits & 0xFFu)
                : static_cast<long long>(rhs_bits);
        switch (op) {
            case '+': {
                const __int128 r = (__int128)lhs + (__int128)rhs;
                if (r >= kMin && r <= kMax) {
                    out = static_cast<uint64_t>(static_cast<long long>(r));
                    return true;
                }
                break;
            }
            case '-': {
                const __int128 r = (__int128)lhs - (__int128)rhs;
                if (r >= kMin && r <= kMax) {
                    out = static_cast<uint64_t>(static_cast<long long>(r));
                    return true;
                }
                break;
            }
            case '*': {
                const __int128 r = (__int128)lhs * (__int128)rhs;
                if (r >= kMin && r <= kMax) {
                    out = static_cast<uint64_t>(static_cast<long long>(r));
                    return true;
                }
                break;
            }
            case '&':
                out = static_cast<uint64_t>(lhs & rhs);
                return true;
            case '|':
                out = static_cast<uint64_t>(lhs | rhs);
                return true;
            case '^':
                out = static_cast<uint64_t>(lhs ^ rhs);
                return true;
            case 's':
                if (lhs_kind == SK::Byte) {
                    if (rhs < 0 || rhs >= 8)
                        break;
                    out = static_cast<uint64_t>(
                        (static_cast<unsigned int>(lhs & 0xFF))
                        << static_cast<unsigned>(rhs));
                    return true;
                }
                if (rhs < 0 || rhs >= 64)
                    break;
                out = static_cast<uint64_t>(
                    static_cast<unsigned long long>(lhs)
                    << static_cast<unsigned>(rhs));
                return true;
            case 'r':
                if (lhs_kind == SK::Byte) {
                    if (rhs < 0 || rhs >= 8)
                        break;
                    out = static_cast<uint64_t>(
                        static_cast<unsigned>(lhs & 0xFF) >>
                        static_cast<unsigned>(rhs));
                    return true;
                }
                if (rhs < 0 || rhs >= 64)
                    break;
                out = static_cast<uint64_t>(lhs >> static_cast<unsigned>(rhs));
                return true;
            case 'z':
                if (lhs_kind == SK::Byte) {
                    if (rhs < 0 || rhs >= 8)
                        break;
                    out = static_cast<uint64_t>(
                        static_cast<unsigned>(lhs & 0xFF) >>
                        static_cast<unsigned>(rhs));
                    return true;
                }
                if (rhs < 0 || rhs >= 64)
                    break;
                out = static_cast<uint64_t>(
                    static_cast<unsigned long long>(lhs) >>
                    static_cast<unsigned>(rhs));
                return true;
            case '/':
                if (rhs == 0 || (lhs == kMin && rhs == -1))
                    break;
                out = static_cast<uint64_t>(lhs / rhs);
                return true;
            case '%':
                if (rhs == 0)
                    break;
                if (rhs == -1) {
                    out = 0;
                    return true;
                }
                out = static_cast<uint64_t>(lhs % rhs);
                return true;
            default:
                break;
        }
        return scalar_binary_contract(op, lhs_kind, lhs_bits, rhs_kind,
                                      rhs_bits, result_kind, out, loc);
    }
    if (result_kind == SK::Byte && lhs_kind == SK::Byte &&
        rhs_kind == SK::Byte) {
        const unsigned int lhs = static_cast<unsigned>(lhs_bits & 0xFFu);
        const unsigned int rhs = static_cast<unsigned>(rhs_bits & 0xFFu);
        switch (op) {
            case '+':
                out = (lhs + rhs) & 0xFFu;
                return true;
            case '-':
                out = (lhs - rhs) & 0xFFu;
                return true;
            case '*':
                out = (lhs * rhs) & 0xFFu;
                return true;
            case '&':
                out = (lhs & rhs) & 0xFFu;
                return true;
            case '|':
                out = (lhs | rhs) & 0xFFu;
                return true;
            case '^':
                out = (lhs ^ rhs) & 0xFFu;
                return true;
            case 's':
                if (rhs >= 8)
                    break;
                out = (lhs << rhs) & 0xFFu;
                return true;
            case 'r':
            case 'z':
                if (rhs >= 8)
                    break;
                out = (lhs >> rhs) & 0xFFu;
                return true;
            case '/':
                if (rhs == 0)
                    break;
                out = (lhs / rhs) & 0xFFu;
                return true;
            case '%':
                if (rhs == 0)
                    break;
                out = (lhs % rhs) & 0xFFu;
                return true;
            default:
                break;
        }
        return scalar_binary_contract(op, lhs_kind, lhs_bits, rhs_kind,
                                      rhs_bits, result_kind, out, loc);
    }
    if (result_kind == SK::Float) {
        auto as_double = [](SK kind, uint64_t bits) -> double {
            if (kind == SK::Float)
                return scalar_bits_to_double(bits);
            if (kind == SK::Byte)
                return static_cast<double>(bits & 0xFFu);
            return static_cast<double>(static_cast<long long>(bits));
        };
        const double lhs = as_double(lhs_kind, lhs_bits);
        const double rhs = as_double(rhs_kind, rhs_bits);
        switch (op) {
            case '+':
                out = scalar_double_to_bits(lhs + rhs);
                return true;
            case '-':
                out = scalar_double_to_bits(lhs - rhs);
                return true;
            case '*':
                out = scalar_double_to_bits(lhs * rhs);
                return true;
            case '/':
                if (rhs == 0.0)
                    break;
                out = scalar_double_to_bits(lhs / rhs);
                return true;
            case '%':
                if (rhs == 0.0)
                    break;
                out = scalar_double_to_bits(std::fmod(lhs, rhs));
                return true;
            default:
                break;
        }
        return scalar_binary_contract(op, lhs_kind, lhs_bits, rhs_kind,
                                      rhs_bits, result_kind, out, loc);
    }
    return scalar_binary_contract(op, lhs_kind, lhs_bits, rhs_kind,
                                  rhs_bits, result_kind, out, loc);
}

VM_SCALAR_ALWAYS_INLINE bool scalar_negate_fast(
    SK kind, uint64_t bits, uint64_t &out,
    const ski::bc::SourceLoc *loc) {
    if (kind == SK::Int) {
        const long long value = static_cast<long long>(bits);
        if (value == std::numeric_limits<long long>::min()) {
            scalar_set_location(loc);
            scalar_report_failure(ski::scalar::apply_int_negate(value));
            return false;
        }
        out = static_cast<uint64_t>(-value);
        return true;
    }
    if (kind == SK::Float) {
        out = bits ^ (uint64_t(1) << 63);
        return true;
    }
    if (kind == SK::Byte) {
        out = (0u - (static_cast<unsigned>(bits) & 0xFFu)) & 0xFFu;
        return true;
    }
    scalar_set_location(loc);
    yyerror("internal scalar fast path kind mismatch");
    return false;
}

VM_SCALAR_ALWAYS_INLINE bool scalar_compare_fast(
    int code, SK lhs_kind, uint64_t lhs_bits, SK rhs_kind,
    uint64_t rhs_bits, bool &out) {
    if (lhs_kind == SK::Float || rhs_kind == SK::Float) {
        return ski::value_compare::float_relation(
            code, scalar_bits_to_double(lhs_bits),
            scalar_bits_to_double(rhs_bits), out);
    }
    const long long lhs =
        lhs_kind == SK::Byte
            ? static_cast<long long>(lhs_bits & 0xFFu)
            : static_cast<long long>(lhs_bits);
    const long long rhs =
        rhs_kind == SK::Byte
            ? static_cast<long long>(rhs_bits & 0xFFu)
            : static_cast<long long>(rhs_bits);
    return ski::value_compare::int_relation(code, lhs, rhs, out);
}

inline bool scalar_truthy(SK kind, uint64_t bits) {
    if (kind == SK::Float)
        return scalar_bits_to_double(bits) != 0.0;
    if (kind == SK::Char)
        return true;
    return bits != 0;
}

inline int scalar_compare_code(Op op) {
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

inline char scalar_binary_op_char(uint8_t opcode) {
    switch (static_cast<Op>(opcode)) {
        case Op::Add: return '+';
        case Op::Sub: return '-';
        case Op::Mul: return '*';
        case Op::Div: return '/';
        case Op::Mod: return '%';
        case Op::BitAnd: return '&';
        case Op::BitOr: return '|';
        case Op::BitXor: return '^';
        case Op::Shl: return 's';
        case Op::Shr: return 'r';
        case Op::Ushr: return 'z';
        default: return 0;
    }
}

} // namespace

Executor::ScalarRunResult Executor::run_scalar_frame(value_t *&outcome) {
    const BytecodeIr &root_ir = ir();
    const ski::bc::ScalarPlan &root_plan = root_ir.scalar_plan;
    uint32_t root_method_fields = 0;
    const bool root_method = ski::bc::scalar_plan_flattened_method(
        root_ir, root_plan, root_method_fields);
    if (!root_plan.eligible || root_plan.version != 1 ||
        root_plan.ops.size() != root_ir.code.size() ||
        root_ir.stack_depth.size() < root_ir.code.size() ||
        (!root_method && root_plan.params.size() != root_ir.nparams) ||
        (root_method &&
         (root_ir.nparams == 0 ||
          root_plan.params.size() !=
              root_method_fields + root_ir.nparams - 1)) ||
        root_plan.slots.size() != root_ir.slots.size() ||
        root_plan.return_kind == SK::None ||
        !vm_param_pool_enabled() || !vm_slot_pool_enabled() ||
        (root_ir.nparams != 0 && !direct_params_) ||
        (!root_ir.slots.empty() && !direct_slots_)) {
        scalar_frame_ = false;
        return ScalarRunResult::ContinueGeneric;
    }

    struct ScalarDirectTarget {
        uint32_t load_pc = 0;
        ski::intrusive_ptr<function_def> def;
        BytecodeIrPtr ir_hold;
        const BytecodeIr *ir = nullptr;
        const ScalarPlan *plan = nullptr;
    };
    using ScalarTargetList = std::vector<ScalarDirectTarget>;
    std::unordered_map<const BytecodeIr *, std::shared_ptr<ScalarTargetList>>
        target_lists;
    std::unordered_map<const BytecodeIr *, bool> ir_tail_switches;
    std::shared_ptr<const ScalarTargetList> current_targets;
    bool current_can_tail_switch = false;

    if (scalar_has_self_calls_) {
        /* Resolve and validate every statically marked self / direct call
         * binding reachable from this scalar frame once at entry. Scalar ops
         * cannot rebind globals, so a failed guard can fall back to the
         * untouched generic VM frame without partial execution. */
        if (!current_def_ || !current_def_->code) {
            scalar_frame_ = false;
            scalar_has_self_calls_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
        const std::shared_ptr<scope_t> root_closure = current_def_->closure;
        const function_code *root_code = current_def_->code.get();
        std::unordered_set<const BytecodeIr *> validated;
        bool validation_cross_module = false;
        auto resolve_scalar_load = [&](const BytecodeIr &fp, const Instr &ins,
                                       Op op, struct symbol **out) -> bool {
            *out = nullptr;
            if (ins.b >= fp.consts.size())
                return false;
            const char *name = fp.consts[ins.b].name.c_str();
            if (!name || !*name)
                return false;
            scope_context &scope = active_scope_context();
            struct symbol *sym = nullptr;
            if (op == Op::LoadGlobal) {
                if (ins.a < scope.global_slots.size()) {
                    struct symbol *candidate = scope.global_slots[ins.a];
                    if (candidate && candidate->name &&
                        std::strcmp(candidate->name, name) == 0)
                        sym = candidate;
                }
                if (!sym)
                    sym = lookup_lexical_global(name);
            }
            if (!sym)
                sym = lookupsym(name);
            if (!sym)
                sym = lookup_lexical_global(name);
            if (!sym && scope.global_scope)
                sym = scope.global_scope->syms.find(name);
            if (!sym)
                return false;
            *out = sym;
            return true;
        };
        std::function<bool(const function_def *, const BytecodeIr &)>
            validate_frame = [&](const function_def *def,
                                 const BytecodeIr &fp) -> bool {
            if (validated.find(&fp) != validated.end())
                return true;
            const ScalarPlan &fp_plan = fp.scalar_plan;
            uint32_t fp_method_fields = 0;
            const bool fp_method = ski::bc::scalar_plan_flattened_method(
                fp, fp_plan, fp_method_fields);
            if (!def || !def->code || !fp_plan.eligible ||
                fp_plan.version != 1 ||
                fp_plan.ops.size() != fp.code.size() ||
                fp.stack_depth.size() < fp.code.size() ||
                (!fp_method && fp_plan.params.size() != fp.nparams) ||
                (fp_method &&
                 (fp.nparams == 0 ||
                  fp_plan.params.size() !=
                      fp_method_fields + fp.nparams - 1)) ||
                fp_plan.slots.size() != fp.slots.size() ||
                fp_plan.return_kind == SK::None)
                return false;
            validated.insert(&fp);
            auto list = std::make_shared<ScalarTargetList>();
            target_lists.emplace(&fp, list);
            std::vector<uint32_t> direct_load_stack;
            std::vector<std::pair<uint32_t, const CallDesc *>> direct_calls;
            bool tail_switch = false;
            for (std::size_t pc = 0; pc < fp.code.size(); ++pc) {
                const Instr &ins = fp.code[pc];
                const Op op = static_cast<Op>(ins.op);
                if (op == Op::LoadGlobal || op == Op::LoadName) {
                    const bool self_load =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarSelfCall) != 0;
                    const bool direct_load =
                        (ins.flags &
                         ski::bc::kInstrFlagScalarDirectCall) != 0;
                    if (!self_load && !direct_load)
                        continue;
                    if (self_load == direct_load)
                        return false;
                    if (direct_load) {
                        direct_load_stack.push_back(
                            static_cast<uint32_t>(pc));
                        continue;
                    }
                    struct symbol *sym = nullptr;
                    if (!resolve_scalar_load(fp, ins, op, &sym) || !sym ||
                        sym->is_uninitialized || !sym->val ||
                        sym->val->type != T_func)
                        return false;
                    struct func_value_t *fn =
                        reinterpret_cast<struct func_value_t *>(sym->val);
                    if (!fn->def || !fn->def->code ||
                        fn->def->code.get() != def->code.get())
                        return false;
                    if (fn->def->closure != root_closure ||
                        fn->def->code->package != root_code->package ||
                        fn->def->code->source != root_code->source) {
                        validation_cross_module = true;
                        return false;
                    }
                    continue;
                }
                if (op != Op::Call && op != Op::TailCall)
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
                if (ins.a >= fp.call_descs.size())
                    return false;
                const CallDesc *desc = &fp.call_descs[ins.a];
                if (!desc->scalar_direct || direct_load_stack.empty())
                    return false;
                const uint32_t load_pc = direct_load_stack.back();
                direct_load_stack.pop_back();
                direct_calls.emplace_back(load_pc, desc);
                if (op == Op::TailCall)
                    tail_switch = true;
            }
            if (!direct_load_stack.empty())
                return false;
            ir_tail_switches[&fp] = tail_switch;
            for (const auto &entry : direct_calls) {
                const uint32_t load_pc = entry.first;
                const CallDesc *desc = entry.second;
                if (load_pc >= fp.code.size())
                    return false;
                const Instr &load_ins = fp.code[load_pc];
                const Op load_op = static_cast<Op>(load_ins.op);
                if ((load_op != Op::LoadGlobal &&
                     load_op != Op::LoadName) ||
                    (load_ins.flags &
                     ski::bc::kInstrFlagScalarSelfCall) != 0 ||
                    (load_ins.flags &
                     ski::bc::kInstrFlagScalarDirectCall) == 0)
                    return false;
                const SK return_kind = static_cast<SK>(
                    desc->scalar_return_kind);
                if (return_kind != SK::Int && return_kind != SK::Float &&
                    return_kind != SK::Bool && return_kind != SK::Char &&
                    return_kind != SK::Byte)
                    return false;
                for (uint8_t kind : desc->scalar_param_kinds) {
                    const SK param_kind = static_cast<SK>(kind);
                    if (param_kind != SK::Int &&
                        param_kind != SK::Float &&
                        param_kind != SK::Bool &&
                        param_kind != SK::Char &&
                        param_kind != SK::Byte)
                        return false;
                }
                struct symbol *sym = nullptr;
                if (!resolve_scalar_load(fp, load_ins, load_op, &sym) ||
                    !sym || sym->is_uninitialized || !sym->val ||
                    sym->val->type != T_func)
                    return false;
                struct func_value_t *fn =
                    reinterpret_cast<struct func_value_t *>(sym->val);
                if (!fn->def || !fn->def->code)
                    return false;
                const ski::intrusive_ptr<function_def> &target_def = fn->def;
                function_code *target_code = target_def->code.get();
                if (!target_code)
                    return false;
                if (target_def->closure != root_closure ||
                    target_code->package != root_code->package ||
                    target_code->source != root_code->source) {
                    validation_cross_module = true;
                    return false;
                }
                if (target_code->variadic || target_code->is_generator ||
                    target_code->is_method ||
                    !target_code->generic_params.empty())
                    return false;
                BytecodeIrPtr target_ir =
                    ski_vm_prepare_function_body(target_def);
                if (!target_ir)
                    return false;
                const ScalarPlan &target_plan = target_ir->scalar_plan;
                if (!target_plan.eligible || target_plan.version != 1 ||
                    target_plan.ops.size() != target_ir->code.size() ||
                    target_ir->stack_depth.size() <
                        target_ir->code.size() ||
                    target_plan.params.size() != target_ir->nparams ||
                    target_plan.slots.size() != target_ir->slots.size() ||
                    target_plan.return_kind == SK::None ||
                    static_cast<uint8_t>(target_plan.return_kind) !=
                        desc->scalar_return_kind ||
                    target_plan.params.size() !=
                        desc->scalar_param_kinds.size())
                    return false;
                for (std::size_t i = 0;
                     i < target_plan.params.size(); ++i) {
                    if (static_cast<uint8_t>(
                            target_plan.params[i].kind) !=
                        desc->scalar_param_kinds[i])
                        return false;
                }
                ScalarDirectTarget target;
                target.load_pc = load_pc;
                target.def = target_def;
                target.ir_hold = target_ir;
                target.ir = target_ir.get();
                target.plan = &target_ir->scalar_plan;
                list->push_back(std::move(target));
                if (!validate_frame(target_def.get(), *target_ir))
                    return false;
            }
            return true;
        };
        const bool frame_valid = validate_frame(current_def_.get(), root_ir);
        ski::scalar::scalar_stats_note_guard(
            ski::scalar::ScalarGuardChannel::VmFrame, frame_valid,
            validation_cross_module);
        if (!frame_valid) {
            scalar_frame_ = false;
            scalar_has_self_calls_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
        auto found = target_lists.find(&root_ir);
        current_targets = found != target_lists.end()
                              ? found->second
                              : std::make_shared<ScalarTargetList>();
        auto tail_found = ir_tail_switches.find(&root_ir);
        current_can_tail_switch =
            tail_found != ir_tail_switches.end() && tail_found->second;
    }

    scalar_params_.assign(root_plan.params.size(), 0);
    scalar_slots_.assign(root_ir.slots.size(), 0);
    scalar_stack_.assign(root_ir.max_stack > 0 ? root_ir.max_stack : 1, 0);
    if (root_method) {
        if (root_ir.nparams == 0 ||
            param_values_.size() != root_ir.nparams ||
            !param_values_[0] ||
            param_values_[0]->type != T_struct) {
            scalar_frame_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
        const struct_value_t *receiver_value =
            (const struct_value_t *)param_values_[0];
        if (!receiver_value->def || !receiver_value->payload) {
            scalar_frame_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
        for (const ski::bc::IndexDesc &desc : root_ir.index_ops) {
            if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
                desc.base_index != 0 || desc.fields.size() != 1 ||
                !desc.fields[0] ||
                (!desc.slices.empty() && desc.slices[0]) ||
                desc.const_key >= root_ir.consts.size() ||
                root_ir.consts[desc.const_key].kind !=
                    ski::bc::ConstantKind::Value ||
                !root_ir.consts[desc.const_key].value ||
                root_ir.consts[desc.const_key].value->type != T_string)
                continue;
            if (desc.field_hint < 1 ||
                desc.field_hint > root_method_fields) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
            const uint32_t field =
                static_cast<uint32_t>(desc.field_hint - 1);
            const SK kind = root_plan.params[field].kind;
            const char *name =
                ((const struct string_value_t *)
                     root_ir.consts[desc.const_key].value.get())
                    ->value;
            if (kind == SK::None ||
                field >= receiver_value->payload->fields.size() ||
                field >= receiver_value->def->fields.size() ||
                receiver_value->def->fields[field].name != name) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
            const value_t *field_value =
                receiver_value->payload->fields[field];
            uint64_t bits = 0;
            if (!scalar_value_bits(field_value, kind, bits)) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
            scalar_params_[field] = bits;
        }
        for (uint32_t i = 1; i < root_ir.nparams; ++i) {
            const uint32_t flat = root_method_fields + i - 1;
            if (flat >= root_plan.params.size()) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
            const SK kind = root_plan.params[flat].kind;
            value_t *value =
                i < param_values_.size() ? param_values_[i] : nullptr;
            if (kind == SK::None ||
                !scalar_value_bits(value, kind, scalar_params_[flat])) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
        }
    } else {
        for (uint32_t i = 0; i < root_ir.nparams; ++i) {
            const SK kind = root_plan.params[i].kind;
            value_t *value =
                i < param_values_.size() ? param_values_[i] : nullptr;
            if (kind == SK::None ||
                !scalar_value_bits(value, kind, scalar_params_[i])) {
                scalar_frame_ = false;
                return ScalarRunResult::ContinueGeneric;
            }
        }
    }
    const bool gc_stress = gc_stress_enabled();

    struct ScalarFrameData {
        std::vector<uint64_t> params;
        std::vector<uint64_t> slots;
        std::vector<uint64_t> stack;
    };
    struct ScalarFrameSave {
        size_t return_pc = 0;
        size_t return_stack_index = 0;
        ScalarFrameData data;
        const BytecodeIr *saved_ir = nullptr;
        ski::intrusive_ptr<function_def> saved_def;
        std::shared_ptr<const ScalarTargetList> saved_targets;
        size_t saved_diag_frames = 0;
        bool context_saved = false;
        bool saved_can_tail_switch = false;
    };
    std::vector<ScalarFrameSave> scalar_call_stack;
    std::vector<ScalarFrameData> scalar_free_frames;
    std::vector<uint64_t> scalar_call_args;
    if (scalar_has_self_calls_) {
        scalar_call_stack.reserve(4);
        scalar_free_frames.reserve(4);
        scalar_call_args.resize(root_ir.nparams);
    }

    auto unwind_nested_scalar_frames = [&]() {
        while (!scalar_call_stack.empty()) {
            const size_t keep = scalar_call_stack.back().saved_diag_frames;
            while (diag_frames_ > keep) {
                diag_pop_call();
                --diag_frames_;
            }
            if (context_.vm_call_depth > 0)
                --context_.vm_call_depth;
            scalar_call_stack.pop_back();
        }
    };
    auto abort_now = [&]() -> ScalarRunResult {
        unwind_nested_scalar_frames();
        outcome = abort_error();
        return ScalarRunResult::Finished;
    };

    const BytecodeIr *p = &root_ir;
    const ScalarPlan *plan = &root_plan;
    size_t code_size = p->code.size();
    const Instr *code = p->code.data();
    const ScalarOpInfo *ops = plan->ops.data();
    const int *stack_depths = p->stack_depth.data();
    const SourceLoc *locs = p->locs.data();
    size_t locs_size = p->locs.size();
    std::vector<uint64_t> &params = scalar_params_;
    std::vector<uint64_t> &slots = scalar_slots_;
    std::vector<uint64_t> &stack = scalar_stack_;
    auto refresh_frame_views = [&]() {
        p = proto_ptr_;
        plan = &p->scalar_plan;
        code_size = p->code.size();
        code = p->code.data();
        ops = plan->ops.data();
        stack_depths = p->stack_depth.data();
        locs = p->locs.data();
        locs_size = p->locs.size();
    };
    auto mapped_param = [&](uint32_t ir_index) -> uint32_t {
        uint32_t fields = 0;
        if (!ski::bc::scalar_plan_flattened_method(*p, *plan, fields))
            return ir_index;
        if (ir_index == 0 || ir_index >= p->nparams)
            return UINT32_MAX;
        return fields + ir_index - 1;
    };
    while (true) {
        if (pc_ >= code_size) {
            if (!scalar_call_stack.empty()) {
                scalar_set_location(nullptr);
                yyerror("internal scalar self-call fallthrough");
                return abort_now();
            }
            if (saved_states_.empty()) {
                outcome = finish();
                return ScalarRunResult::Finished;
            }
            bool completed = false;
            value_t *abort = fast_frame_return(newnull(), completed);
            if (!completed) {
                outcome = abort;
                return ScalarRunResult::Finished;
            }
            return ScalarRunResult::ReturnedToCaller;
        }
        if (((++instruction_count_) & 1023u) == 0) {
            if (runtime_interrupted() || exec_budget_fail())
                return abort_now();
            if (!g_package_loading)
                gc_safepoint(context_.scopes);
        }
        if (gc_stress && ((++gc_stress_ticks_) & 4095u) == 0) {
            collect_cycles(context_.scopes);
        }

        const size_t pc = pc_;
        const Instr ins = code[pc];
        const SourceLoc *loc = pc < locs_size ? &locs[pc] : nullptr;
        const ski::bc::ScalarOpInfo &info = ops[pc];
        const int depth = stack_depths[pc];
        ++pc_;
        const Op op = static_cast<Op>(ins.op);

        switch (op) {
            case Op::Nop:
            case Op::Pop:
            case Op::PushScope:
            case Op::PopScope:
                break;
            case Op::LoadNull:
                stack[depth] = 0;
                break;
            case Op::LoadGlobal:
            case Op::LoadName: {
                const bool self_load =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_load =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_load == direct_load) {
                    scalar_set_location(loc);
                    yyerror("internal scalar call load mismatch");
                    return abort_now();
                }
                if (self_load) {
                    stack[depth] = 0;
                    break;
                }
                if (!current_targets) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct-call target missing");
                    return abort_now();
                }
                int target_index = -1;
                for (std::size_t i = 0; i < current_targets->size(); ++i) {
                    if ((*current_targets)[i].load_pc ==
                        static_cast<uint32_t>(pc)) {
                        target_index = static_cast<int>(i);
                        break;
                    }
                }
                if (target_index < 0) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct-call target missing");
                    return abort_now();
                }
                stack[depth] = static_cast<uint64_t>(target_index + 1);
                break;
            }
            case Op::Call: {
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call) {
                    scalar_set_location(loc);
                    yyerror("internal scalar call mismatch");
                    return abort_now();
                }
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1) {
                    scalar_set_location(loc);
                    yyerror("internal scalar call mismatch");
                    return abort_now();
                }
                ScalarDirectTarget direct_target;
                ski::intrusive_ptr<function_def> child_def;
                const BytecodeIr *child_ir = nullptr;
                std::shared_ptr<const ScalarTargetList> child_targets;
                const function_code *code_def = nullptr;
                if (self_call) {
                    if (argc != p->nparams) {
                        scalar_set_location(loc);
                        yyerror("internal scalar self-call mismatch");
                        return abort_now();
                    }
                    code_def = current_def_ ? current_def_->code.get()
                                            : nullptr;
                    child_ir = p;
                    child_targets = current_targets;
                } else {
                    if (ins.a >= p->call_descs.size()) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct-call descriptor");
                        return abort_now();
                    }
                    const CallDesc &desc = p->call_descs[ins.a];
                    if (!desc.scalar_direct ||
                        argc != desc.scalar_param_kinds.size() ||
                        !current_targets) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct-call descriptor");
                        return abort_now();
                    }
                    const uint64_t token = stack[depth - static_cast<int>(argc) - 1];
                    if (token == 0 ||
                        token - 1 >= current_targets->size()) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct-call target");
                        return abort_now();
                    }
                    direct_target =
                        (*current_targets)[static_cast<std::size_t>(token - 1)];
                    if (!direct_target.def || !direct_target.ir ||
                        !direct_target.plan ||
                        direct_target.plan->params.size() != argc ||
                        static_cast<uint8_t>(
                            direct_target.plan->return_kind) !=
                            desc.scalar_return_kind) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct-call mismatch");
                        return abort_now();
                    }
                    for (uint32_t i = 0; i < argc; ++i) {
                        if (static_cast<uint8_t>(
                                direct_target.plan->params[i].kind) !=
                            desc.scalar_param_kinds[i]) {
                            scalar_set_location(loc);
                            yyerror("internal scalar direct-call mismatch");
                            return abort_now();
                        }
                    }
                    auto list_it = target_lists.find(direct_target.ir);
                    if (list_it == target_lists.end()) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct-call target");
                        return abort_now();
                    }
                    code_def = direct_target.def->code
                                   ? direct_target.def->code.get()
                                   : nullptr;
                    child_def = direct_target.def;
                    child_ir = direct_target.ir;
                    child_targets = list_it->second;
                }
                scalar_call_args.resize(argc);
                for (uint32_t i = 0; i < argc; ++i) {
                    const int arg_depth =
                        depth - static_cast<int>(argc) +
                        static_cast<int>(i);
                    scalar_call_args[i] = stack[arg_depth];
                }
                scalar_set_location(loc);
                /* Only non-tail calls add a logical frame. Optimized tail
                 * self / direct calls above never increment vm_call_depth,
                 * so max_depth bounds stack depth rather than tail iterations. */
                const int limit = vm_max_depth();
                if (context_.vm_call_depth >= limit) {
                    yyerror("maximum recursion depth (%d) exceeded", limit);
                    return abort_now();
                }
                const char *frame_name =
                    (code_def && !code_def->name.empty())
                        ? code_def->name.c_str()
                        : "<anonymous>";
                const int frame_line =
                    g_error_line > 0
                        ? g_error_line
                        : (code_def ? code_def->def_line : 0);
                const int frame_column =
                    g_error_line > 0
                        ? g_error_column
                        : (code_def ? code_def->def_column : 0);
                const std::string *caller_source =
                    diag_current_interned_source();

                ScalarFrameSave save;
                save.return_pc = pc_;
                save.return_stack_index = static_cast<size_t>(
                    depth - static_cast<int>(argc) - 1);
                save.saved_diag_frames = diag_frames_;
                save.context_saved =
                    direct_call || current_can_tail_switch;
                if (save.context_saved) {
                    save.saved_ir = proto_ptr_;
                    save.saved_def = current_def_;
                    save.saved_targets = current_targets;
                    save.saved_can_tail_switch =
                        current_can_tail_switch;
                }
                save.data.params = std::move(scalar_params_);
                save.data.slots = std::move(scalar_slots_);
                save.data.stack = std::move(scalar_stack_);
                scalar_call_stack.push_back(std::move(save));

                if (!scalar_free_frames.empty()) {
                    ScalarFrameData child =
                        std::move(scalar_free_frames.back());
                    scalar_free_frames.pop_back();
                    scalar_params_ = std::move(child.params);
                    scalar_slots_ = std::move(child.slots);
                    scalar_stack_ = std::move(child.stack);
                }
                scalar_params_.assign(scalar_call_args.begin(),
                                      scalar_call_args.begin() + argc);
                scalar_slots_.assign(child_ir->slots.size(), 0);
                scalar_stack_.assign(
                    child_ir->max_stack > 0 ? child_ir->max_stack : 1,
                    0);
                if (direct_call) {
                    proto_ptr_ = child_ir;
                    current_def_ = std::move(child_def);
                    current_targets = std::move(child_targets);
                    auto tail_it = ir_tail_switches.find(child_ir);
                    current_can_tail_switch =
                        tail_it != ir_tail_switches.end() &&
                        tail_it->second;
                    refresh_frame_views();
                }
                pc_ = 0;
                ++context_.vm_call_depth;
                diag_push_call(frame_name, caller_source, frame_line,
                               frame_column);
                ++diag_frames_;
                break;
            }
            case Op::TailCall: {
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call) {
                    scalar_set_location(loc);
                    yyerror("internal scalar tail-call mismatch");
                    return abort_now();
                }
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1) {
                    scalar_set_location(loc);
                    yyerror("internal scalar tail-call mismatch");
                    return abort_now();
                }
                if (self_call) {
                    if (argc != p->nparams) {
                        scalar_set_location(loc);
                        yyerror("internal scalar tail-call mismatch");
                        return abort_now();
                    }
                    scalar_call_args.resize(argc);
                    for (uint32_t i = 0; i < argc; ++i) {
                        const int arg_depth =
                            depth - static_cast<int>(argc) +
                            static_cast<int>(i);
                        scalar_call_args[i] = stack[arg_depth];
                    }
                    for (uint32_t i = 0; i < argc; ++i)
                        params[i] = scalar_call_args[i];
                    std::fill(slots.begin(), slots.end(), uint64_t(0));
                    std::fill(stack.begin(), stack.end(), uint64_t(0));
                    pc_ = 0;
                    break;
                }
                if (ins.a >= p->call_descs.size() || !current_targets) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct tail-call descriptor");
                    return abort_now();
                }
                const CallDesc &desc = p->call_descs[ins.a];
                if (!desc.scalar_direct ||
                    argc != desc.scalar_param_kinds.size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct tail-call descriptor");
                    return abort_now();
                }
                const uint64_t token =
                    stack[depth - static_cast<int>(argc) - 1];
                if (token == 0 || token - 1 >= current_targets->size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct tail-call target");
                    return abort_now();
                }
                ScalarDirectTarget target =
                    (*current_targets)[static_cast<std::size_t>(token - 1)];
                if (!target.def || !target.ir || !target.plan ||
                    target.plan->params.size() != argc ||
                    static_cast<uint8_t>(target.plan->return_kind) !=
                        desc.scalar_return_kind) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct tail-call mismatch");
                    return abort_now();
                }
                for (uint32_t i = 0; i < argc; ++i) {
                    if (static_cast<uint8_t>(
                            target.plan->params[i].kind) !=
                        desc.scalar_param_kinds[i]) {
                        scalar_set_location(loc);
                        yyerror("internal scalar direct tail-call mismatch");
                        return abort_now();
                    }
                }
                auto list_it = target_lists.find(target.ir);
                if (list_it == target_lists.end()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar direct tail-call target");
                    return abort_now();
                }
                scalar_call_args.resize(argc);
                for (uint32_t i = 0; i < argc; ++i) {
                    const int arg_depth =
                        depth - static_cast<int>(argc) +
                        static_cast<int>(i);
                    scalar_call_args[i] = stack[arg_depth];
                }
                const bool same_function =
                    current_def_ && target.def &&
                    current_def_.get() == target.def.get();
                const function_code *target_code =
                    target.def && target.def->code
                        ? target.def->code.get()
                        : nullptr;
                const char *target_name =
                    target_code && !target_code->name.empty()
                        ? target_code->name.c_str()
                        : "<anonymous>";
                const int target_line =
                    loc && loc->line > 0
                        ? loc->line
                        : (target_code ? target_code->def_line : 0);
                const int target_column =
                    loc && loc->column > 0
                        ? loc->column
                        : (target_code ? target_code->def_column : 0);
                const std::string *caller_source =
                    diag_current_interned_source();
                scalar_params_.assign(scalar_call_args.begin(),
                                      scalar_call_args.begin() + argc);
                scalar_slots_.assign(target.ir->slots.size(), 0);
                scalar_stack_.assign(
                    target.ir->max_stack > 0 ? target.ir->max_stack : 1,
                    0);
                proto_ptr_ = target.ir;
                current_def_ = std::move(target.def);
                current_targets = list_it->second;
                {
                    auto tail_it = ir_tail_switches.find(target.ir);
                    current_can_tail_switch =
                        tail_it != ir_tail_switches.end() &&
                        tail_it->second;
                }
                refresh_frame_views();
                if (!same_function) {
                    diag_push_call(target_name, caller_source,
                                   target_line, target_column);
                    ++diag_frames_;
                }
                pc_ = 0;
                break;
            }
            case Op::GetIndexBaseCached: {
                if (ins.b >= p->index_ops.size() ||
                    info.result_kind == SK::None) {
                    scalar_set_location(loc);
                    yyerror("internal scalar index descriptor");
                    return abort_now();
                }
                const ski::bc::IndexDesc &desc = p->index_ops[ins.b];
                uint32_t method_fields = 0;
                if (ski::bc::scalar_plan_flattened_method(
                        *p, *plan, method_fields)) {
                    if (desc.base_kind !=
                            ski::bc::IndexBaseKind::Param ||
                        desc.base_index != 0 ||
                        desc.fields.size() != 1 || !desc.fields[0] ||
                        (!desc.slices.empty() && desc.slices[0]) ||
                        desc.field_hint < 1 ||
                        desc.field_hint > method_fields) {
                        scalar_set_location(loc);
                        yyerror("internal scalar index descriptor");
                        return abort_now();
                    }
                    stack[depth] = params[desc.field_hint - 1];
                    break;
                }
                if (desc.base_kind != ski::bc::IndexBaseKind::Global ||
                    desc.fields.size() != 1 || desc.fields[0] ||
                    (!desc.slices.empty() && desc.slices[0]) ||
                    desc.const_key >= p->consts.size() ||
                    p->consts[desc.const_key].kind !=
                        ski::bc::ConstantKind::Value ||
                    !p->consts[desc.const_key].value) {
                    scalar_set_location(loc);
                    yyerror("internal scalar index descriptor");
                    return abort_now();
                }
                scalar_set_location(loc);
                uint64_t bits = 0;
                if (!ski::scalar::read_global_const_index_value(
                        static_cast<long long>(desc.base_index),
                        desc.base_name.c_str(),
                        p->consts[desc.const_key].value.get(),
                        static_cast<uint8_t>(info.result_kind), bits))
                    return abort_now();
                stack[depth] = bits;
                break;
            }
            case Op::LoadConst: {
                uint64_t bits = 0;
                if (!scalar_constant_bits(p->consts[ins.b], info.result_kind,
                                          bits)) {
                    scalar_set_location(loc);
                    yyerror("internal scalar constant mismatch");
                    return abort_now();
                }
                stack[depth] = bits;
                break;
            }
            case Op::LoadParam: {
                const uint32_t mapped = mapped_param(ins.b);
                if (mapped == UINT32_MAX || mapped >= params.size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar parameter mapping");
                    return abort_now();
                }
                stack[depth] = params[mapped];
                break;
            }
            case Op::StoreParam: {
                const uint32_t mapped = mapped_param(ins.b);
                if (mapped == UINT32_MAX || mapped >= params.size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar parameter mapping");
                    return abort_now();
                }
                params[mapped] = stack[depth - 1];
                break;
            }
            case Op::CompoundParam: {
                const uint32_t mapped = mapped_param(ins.b);
                if (mapped == UINT32_MAX || mapped >= params.size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar parameter mapping");
                    return abort_now();
                }
                const SK kind = plan->params[mapped].kind;
                uint64_t result = 0;
                if (!scalar_binary_fast(static_cast<char>(ins.flags & 0x7f),
                                        kind, params[mapped], info.rhs_kind,
                                        stack[depth - 1], info.result_kind,
                                        result, loc))
                    return abort_now();
                params[mapped] = result;
                stack[depth - 1] = result;
                break;
            }
            case Op::IncDecParam: {
                const uint32_t mapped = mapped_param(ins.b);
                if (mapped == UINT32_MAX || mapped >= params.size()) {
                    scalar_set_location(loc);
                    yyerror("internal scalar parameter mapping");
                    return abort_now();
                }
                const SK kind = plan->params[mapped].kind;
                const uint64_t old = params[mapped];
                uint64_t updated = 0;
                if (!scalar_binary_fast(ins.a ? '+' : '-', kind, old, kind,
                                        scalar_one_bits(kind), kind, updated,
                                        loc))
                    return abort_now();
                params[mapped] = updated;
                stack[depth] = (ins.flags & 1) != 0 ? updated : old;
                break;
            }
            case Op::LoadSlot:
                stack[depth] = slots[ins.b];
                break;
            case Op::StoreSlot:
                slots[ins.b] = stack[depth - 1];
                break;
            case Op::DefineSlot:
                slots[ins.b] = stack[depth - 1];
                stack[depth - 1] = 0;
                break;
            case Op::ClearSlot:
                slots[ins.b] = 0;
                break;
            case Op::CompoundSlot: {
                const SK kind = plan->slots[ins.b].kind;
                uint64_t result = 0;
                if (!scalar_binary_fast(static_cast<char>(ins.flags & 0x7f),
                                        kind, slots[ins.b], info.rhs_kind,
                                        stack[depth - 1], info.result_kind,
                                        result, loc))
                    return abort_now();
                slots[ins.b] = result;
                stack[depth - 1] = result;
                break;
            }
            case Op::IncDecSlot: {
                const SK kind = plan->slots[ins.b].kind;
                const uint64_t old = slots[ins.b];
                uint64_t updated = 0;
                if (!scalar_binary_fast(ins.a ? '+' : '-', kind, old, kind,
                                        scalar_one_bits(kind), kind, updated,
                                        loc))
                    return abort_now();
                slots[ins.b] = updated;
                stack[depth] = (ins.flags & 1) != 0 ? updated : old;
                break;
            }
            case Op::BinarySlots: {
                const uint32_t left_index = ins.a;
                const uint32_t right_index =
                    static_cast<uint16_t>(ins.b & 0xffffu);
                const uint32_t dest_index = ins.b >> 16;
                const char binop =
                    scalar_binary_op_char(
                        static_cast<uint8_t>(ins.flags & 0x7f));
                uint64_t result = 0;
                if (!binop ||
                    !scalar_binary_fast(binop, info.lhs_kind,
                                        slots[left_index], info.rhs_kind,
                                        slots[right_index], info.result_kind,
                                        result, loc))
                    return abort_now();
                slots[dest_index] = result;
                stack[depth] = result;
                break;
            }
            case Op::BinarySlotConst: {
                uint64_t rhs_bits = 0;
                if (!scalar_constant_bits(p->consts[ins.b], info.rhs_kind,
                                          rhs_bits)) {
                    scalar_set_location(loc);
                    yyerror("internal scalar constant mismatch");
                    return abort_now();
                }
                const char binop =
                    scalar_binary_op_char(
                        static_cast<uint8_t>(ins.flags & 0x7f));
                uint64_t result = 0;
                if (!binop ||
                    !scalar_binary_fast(binop, info.lhs_kind,
                                        slots[ins.a], info.rhs_kind, rhs_bits,
                                        info.result_kind, result, loc))
                    return abort_now();
                slots[ins.a] = result;
                stack[depth] = result;
                break;
            }
            case Op::Dup:
                stack[depth] = stack[depth - 1];
                break;
            case Op::Swap:
                std::swap(stack[depth - 2], stack[depth - 1]);
                break;
            case Op::Neg: {
                uint64_t result = 0;
                if (!scalar_negate_fast(info.lhs_kind, stack[depth - 1],
                                        result, loc))
                    return abort_now();
                stack[depth - 1] = result;
                break;
            }
            case Op::BitNot: {
                uint64_t result = ~stack[depth - 1];
                if (info.result_kind == SK::Byte)
                    result &= 0xFFu;
                stack[depth - 1] = result;
                break;
            }
            case Op::Not:
                stack[depth - 1] = scalar_truthy(info.lhs_kind,
                                                 stack[depth - 1])
                                       ? 0
                                       : 1;
                break;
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
                const char binop =
                    scalar_binary_op_char(static_cast<uint8_t>(ins.op));
                uint64_t result = 0;
                if (!binop ||
                    !scalar_binary_fast(binop, info.lhs_kind,
                                        stack[depth - 2], info.rhs_kind,
                                        stack[depth - 1], info.result_kind,
                                        result, loc))
                    return abort_now();
                stack[depth - 2] = result;
                break;
            }
            case Op::CmpEq:
            case Op::CmpNe:
            case Op::CmpLt:
            case Op::CmpLe:
            case Op::CmpGt:
            case Op::CmpGe: {
                bool result = false;
                if (!scalar_compare_fast(
                        scalar_compare_code(op), info.lhs_kind,
                        stack[depth - 2], info.rhs_kind, stack[depth - 1],
                        result)) {
                    scalar_set_location(loc);
                    yyerror("internal scalar compare mismatch");
                    return abort_now();
                }
                stack[depth - 2] = result ? 1 : 0;
                break;
            }
            case Op::CmpJump: {
                const int code = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                bool result = false;
                if (!scalar_compare_fast(code, info.lhs_kind,
                                         stack[depth - 2], info.rhs_kind,
                                         stack[depth - 1], result)) {
                    scalar_set_location(loc);
                    yyerror("internal scalar compare mismatch");
                    return abort_now();
                }
                if (jump_true ? result : !result)
                    pc_ = ins.b;
                break;
            }
            case Op::Jump:
                pc_ = ins.b;
                break;
            case Op::JumpIfFalse:
            case Op::JumpIfTrue: {
                const bool truth =
                    scalar_truthy(info.lhs_kind, stack[depth - 1]);
                if (op == Op::JumpIfTrue ? truth : !truth)
                    pc_ = ins.b;
                break;
            }
            case Op::Return: {
                if (!scalar_call_stack.empty()) {
                    const uint64_t result_bits = stack[depth - 1];
                    ScalarFrameSave save =
                        std::move(scalar_call_stack.back());
                    scalar_call_stack.pop_back();
                    while (diag_frames_ > save.saved_diag_frames) {
                        diag_pop_call();
                        --diag_frames_;
                    }
                    if (context_.vm_call_depth > 0)
                        --context_.vm_call_depth;
                    scalar_free_frames.push_back(
                        ScalarFrameData{std::move(scalar_params_),
                                        std::move(scalar_slots_),
                                        std::move(scalar_stack_)});
                    if (save.context_saved) {
                        proto_ptr_ = save.saved_ir;
                        current_def_ = std::move(save.saved_def);
                        current_targets =
                            std::move(save.saved_targets);
                        current_can_tail_switch =
                            save.saved_can_tail_switch;
                        refresh_frame_views();
                    }
                    scalar_params_ = std::move(save.data.params);
                    scalar_slots_ = std::move(save.data.slots);
                    scalar_stack_ = std::move(save.data.stack);
                    pc_ = save.return_pc;
                    scalar_stack_[save.return_stack_index] = result_bits;
                    break;
                }
                scalar_set_location(loc);
                value_t *value =
                    scalar_box_value(info.lhs_kind, stack[depth - 1]);
                if (!value) {
                    scalar_set_location(loc);
                    yyerror("internal scalar return mismatch");
                    return abort_now();
                }
                if (!saved_states_.empty()) {
                    bool completed = false;
                    value_t *abort = fast_frame_return(value, completed);
                    if (!completed) {
                        outcome = abort;
                        return ScalarRunResult::Finished;
                    }
                    return ScalarRunResult::ReturnedToCaller;
                }
                if (is_control(value)) {
                    outcome = abort_control(value);
                    return ScalarRunResult::Finished;
                }
                if (!retval(value)) {
                    yyerror("return outside function");
                    freeval(value);
                    return abort_now();
                }
                outcome = abort_control(newreturn());
                return ScalarRunResult::Finished;
            }
            default:
                scalar_set_location(loc);
                yyerror("internal scalar bytecode opcode");
                return abort_now();
        }
    }
}

} // namespace vm_exec
} // namespace ski
