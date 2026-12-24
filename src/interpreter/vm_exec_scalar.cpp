#include "vm_executor.h"

#include "scalar_contract.h"

#include <cmath>
#include <cstring>
#include <limits>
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
        const double lhs = scalar_bits_to_double(lhs_bits);
        const double rhs = scalar_bits_to_double(rhs_bits);
        if (std::isnan(lhs) || std::isnan(rhs)) {
            out = code == 3;
            return true;
        }
        switch (code) {
            case 1: out = lhs > rhs; return true;
            case 2: out = lhs < rhs; return true;
            case 3: out = lhs != rhs; return true;
            case 4: out = lhs == rhs; return true;
            case 5: out = lhs >= rhs; return true;
            case 6: out = lhs <= rhs; return true;
            default: return false;
        }
    }
    const long long lhs =
        lhs_kind == SK::Byte
            ? static_cast<long long>(lhs_bits & 0xFFu)
            : static_cast<long long>(lhs_bits);
    const long long rhs =
        rhs_kind == SK::Byte
            ? static_cast<long long>(rhs_bits & 0xFFu)
            : static_cast<long long>(rhs_bits);
    switch (code) {
        case 1: out = lhs > rhs; return true;
        case 2: out = lhs < rhs; return true;
        case 3: out = lhs != rhs; return true;
        case 4: out = lhs == rhs; return true;
        case 5: out = lhs >= rhs; return true;
        case 6: out = lhs <= rhs; return true;
        default: return false;
    }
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
    const Proto &p = proto();
    const ski::bc::ScalarPlan &plan = p.scalar_plan;
    if (!plan.eligible || plan.version != 1 ||
        plan.ops.size() != p.code.size() ||
        p.stack_depth.size() < p.code.size() ||
        plan.params.size() != p.nparams ||
        plan.slots.size() != p.slots.size() ||
        plan.return_kind == SK::None ||
        !vm_param_pool_enabled() || !vm_slot_pool_enabled() ||
        (p.nparams != 0 && !direct_params_) ||
        (!p.slots.empty() && !direct_slots_)) {
        scalar_frame_ = false;
        return ScalarRunResult::ContinueGeneric;
    }
    if (scalar_has_self_calls_) {
        /* A scalar self-recursive frame resolves the marked name/global
         * bindings once at entry. Scalar ops cannot rebind globals, and
         * recursive calls stay inside this scalar loop, so checking here is
         * enough to preserve dynamic reassignment semantics; any mismatch
         * falls back to the generic VM frame untouched. */
        bool guard_ok = current_def_ && current_def_->code;
        if (guard_ok) {
            for (const Instr &ins : p.code) {
                const Op op = static_cast<Op>(ins.op);
                if (op != Op::LoadGlobal && op != Op::LoadName)
                    continue;
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0)
                    continue;
                struct symbol *sym =
                    op == Op::LoadGlobal ? global_symbol(ins.a, ins.b)
                                         : cached_symbol(ins.b);
                if (!sym || sym->is_uninitialized || !sym->val ||
                    sym->val->type != T_func) {
                    guard_ok = false;
                    break;
                }
                struct func_value_t *fn =
                    reinterpret_cast<struct func_value_t *>(sym->val);
                if (!fn->def || !fn->def->code ||
                    fn->def->code.get() != current_def_->code.get()) {
                    guard_ok = false;
                    break;
                }
            }
        }
        if (!guard_ok) {
            scalar_frame_ = false;
            scalar_has_self_calls_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
    }
    scalar_params_.resize(p.nparams);
    scalar_slots_.assign(p.slots.size(), 0);
    scalar_stack_.assign(p.max_stack > 0 ? p.max_stack : 1, 0);
    std::vector<uint64_t> &params = scalar_params_;
    std::vector<uint64_t> &slots = scalar_slots_;
    std::vector<uint64_t> &stack = scalar_stack_;
    for (uint32_t i = 0; i < p.nparams; ++i) {
        const SK kind = plan.params[i].kind;
        value_t *value = i < param_values_.size() ? param_values_[i] : nullptr;
        if (kind == SK::None || !scalar_value_bits(value, kind, params[i])) {
            scalar_frame_ = false;
            return ScalarRunResult::ContinueGeneric;
        }
    }
    const size_t code_size = p.code.size();
    const Instr *code = p.code.data();
    const ski::bc::ScalarOpInfo *ops = plan.ops.data();
    const int *stack_depths = p.stack_depth.data();
    const SourceLoc *locs = p.locs.data();
    const size_t locs_size = p.locs.size();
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
    };
    std::vector<ScalarFrameSave> scalar_call_stack;
    scalar_call_stack.reserve(16);
    std::vector<ScalarFrameData> scalar_free_frames;
    scalar_free_frames.reserve(16);
    std::vector<uint64_t> scalar_call_args(p.nparams);

    auto unwind_nested_scalar_frames = [&]() {
        while (!scalar_call_stack.empty()) {
            if (diag_frames_ > 0) {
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
            if (g_interrupted || exec_budget_fail())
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
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0) {
                    scalar_set_location(loc);
                    yyerror("internal scalar self-call load mismatch");
                    return abort_now();
                }
                stack[depth] = 0;
                break;
            }
            case Op::Call: {
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0) {
                    scalar_set_location(loc);
                    yyerror("internal scalar call mismatch");
                    return abort_now();
                }
                const uint32_t argc = ins.b;
                if (argc != p.nparams ||
                    depth < static_cast<int>(argc) + 1) {
                    scalar_set_location(loc);
                    yyerror("internal scalar self-call mismatch");
                    return abort_now();
                }
                for (uint32_t i = 0; i < argc; ++i) {
                    const int arg_depth =
                        depth - static_cast<int>(argc) +
                        static_cast<int>(i);
                    scalar_call_args[i] = stack[arg_depth];
                }
                scalar_set_location(loc);
                const int limit = vm_max_depth();
                if (context_.vm_call_depth >= limit) {
                    yyerror("maximum recursion depth (%d) exceeded", limit);
                    return abort_now();
                }
                const function_code *code_def =
                    current_def_ ? current_def_->code.get() : nullptr;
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
                                      scalar_call_args.end());
                scalar_slots_.assign(p.slots.size(), 0);
                scalar_stack_.assign(p.max_stack > 0 ? p.max_stack : 1, 0);
                pc_ = 0;
                ++context_.vm_call_depth;
                diag_push_call(frame_name, caller_source, frame_line,
                               frame_column);
                ++diag_frames_;
                break;
            }
            case Op::TailCall: {
                if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0) {
                    scalar_set_location(loc);
                    yyerror("internal scalar tail-call mismatch");
                    return abort_now();
                }
                const uint32_t argc = ins.b;
                if (argc != p.nparams ||
                    depth < static_cast<int>(argc) + 1) {
                    scalar_set_location(loc);
                    yyerror("internal scalar tail-call mismatch");
                    return abort_now();
                }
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
            case Op::LoadConst: {
                uint64_t bits = 0;
                if (!scalar_constant_bits(p.consts[ins.b], info.result_kind,
                                          bits)) {
                    scalar_set_location(loc);
                    yyerror("internal scalar constant mismatch");
                    return abort_now();
                }
                stack[depth] = bits;
                break;
            }
            case Op::LoadParam:
                stack[depth] = params[ins.b];
                break;
            case Op::StoreParam:
                params[ins.b] = stack[depth - 1];
                break;
            case Op::CompoundParam: {
                const SK kind = plan.params[ins.b].kind;
                uint64_t result = 0;
                if (!scalar_binary_fast(static_cast<char>(ins.flags & 0x7f),
                                        kind, params[ins.b], info.rhs_kind,
                                        stack[depth - 1], info.result_kind,
                                        result, loc))
                    return abort_now();
                params[ins.b] = result;
                stack[depth - 1] = result;
                break;
            }
            case Op::IncDecParam: {
                const SK kind = plan.params[ins.b].kind;
                const uint64_t old = params[ins.b];
                uint64_t updated = 0;
                if (!scalar_binary_fast(ins.a ? '+' : '-', kind, old, kind,
                                        scalar_one_bits(kind), kind, updated,
                                        loc))
                    return abort_now();
                params[ins.b] = updated;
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
                const SK kind = plan.slots[ins.b].kind;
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
                const SK kind = plan.slots[ins.b].kind;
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
                if (!scalar_constant_bits(p.consts[ins.b], info.rhs_kind,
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
                    if (diag_frames_ > 0) {
                        diag_pop_call();
                        --diag_frames_;
                    }
                    if (context_.vm_call_depth > 0)
                        --context_.vm_call_depth;
                    ScalarFrameSave save =
                        std::move(scalar_call_stack.back());
                    scalar_call_stack.pop_back();
                    scalar_free_frames.push_back(
                        ScalarFrameData{std::move(scalar_params_),
                                        std::move(scalar_slots_),
                                        std::move(scalar_stack_)});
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
