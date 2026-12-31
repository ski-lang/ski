#include "jit.h"

#include "jit_internal.h"

#include "diagnostics.h"
#include "dict.h"
#include "control_runtime.h"
#include "import_runtime.h"
#include "eval_context.h"
#include "gc.h"
#include "gc_roots.h"
#include "scalar_contract.h"
#include "list_grow.h"
#include "string_grow.h"
#include "builtin_ids.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "structtype.h"
#include "symbol.h"
#include "unicode.h"
#include "value_ops.h"
#include "refvalue.h"
#include "value_runtime.h"
#include "vm_eval.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#define SKI_JIT_SYSV __attribute__((sysv_abi))
#else
#define SKI_JIT_SYSV
#endif

#if defined(_MSC_VER)
#define SKI_JIT_ALWAYS_INLINE __forceinline
#elif defined(__GNUC__) || defined(__clang__)
#define SKI_JIT_ALWAYS_INLINE inline __attribute__((always_inline))
#else
#define SKI_JIT_ALWAYS_INLINE inline
#endif

static SKI_JIT_ALWAYS_INLINE void jit_set_location(int line,
                                                   int column) {
    g_error_line = line;
    g_error_column = column;
}
static SKI_JIT_ALWAYS_INLINE size_t jit_gc_roots_push_array(
    scope_context &context, value_t **values, size_t count) {
    const size_t mark = context.gc_roots.size();
    gc_root_frame frame;
    frame.kind = gc_root_frame::Kind::Array;
    frame.ctx = values;
    frame.count = count;
    context.gc_roots.push_back(frame);
    return mark;
}

static SKI_JIT_ALWAYS_INLINE void jit_gc_roots_pop(
    scope_context &context, size_t mark) {
    if (mark < context.gc_roots.size())
        context.gc_roots.resize(mark);
    else if (mark > context.gc_roots.size())
        context.gc_roots.clear();
}

static SKI_JIT_ALWAYS_INLINE bool fast_exec_budget_expired() {
    if (!g_exec_budget_initialized)
        return exec_budget_expired();
    return g_exec_deadline_ms != 0 && exec_budget_expired();
}

static SKI_JIT_ALWAYS_INLINE bool fast_exec_budget_fail() {
    if (!g_exec_budget_initialized)
        return exec_budget_fail();
    return g_exec_deadline_ms != 0 && exec_budget_fail();
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_scope(
    ski::jit::thread_state *ts);

namespace import_runtime = ski::import_runtime;

static symbol *resolve_global_symbol_cached(
    uint32_t slot, const char *name, void **cached_symbol,
    const void **cached_owner, uint64_t *cached_generation);

namespace {

using ski::jit::internal::read_bool_env;
using ski::jit::internal::resolve_global_symbol;
using ski::jit::internal::unpack_index_meta_loc;
using ski::jit::internal::unpack_loc;
using ski::jit::internal::unpack_write_loc;

static symbol *resolve_global_symbol_cached_entry(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache) {
    if (!ir || name_index >= ir->consts.size())
        return nullptr;
    return resolve_global_symbol_cached(
        slot, ir->consts[name_index].name.c_str(),
        cache ? &cache->symbol : nullptr,
        cache ? &cache->owner : nullptr,
        cache ? &cache->generation : nullptr);
}

} // namespace

extern "C" SKI_JIT_SYSV int ski_jit_check_interrupt() {
    if (runtime_interrupted())
        return 1;
    return fast_exec_budget_fail() ? 1 : 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_poll(ski::jit::thread_state *ts) {
    if (runtime_interrupted())
        return 1;
    if (fast_exec_budget_fail())
        return 1;
    if (!ts || !ts->ctx || g_package_loading)
        return 0;
    gc_safepoint(ts->ctx->scopes);
    return 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_post_call(ski::jit::thread_state *ts) {
    if (runtime_interrupted())
        return 1;
    if (fast_exec_budget_fail())
        return 1;
    if (!ts || !ts->ctx)
        return 0;
    const enum eval_control_kind control = ts->ctx->control;
    return control == EVAL_CONTROL_FAIL || control == EVAL_CONTROL_RECOVER
               ? 1
               : 0;
}

/*
 * C helpers called from generated code.  They must not throw C++ exceptions
 * across the JIT frame.
 */

extern "C" SKI_JIT_SYSV value_t *ski_jit_null() { return newnull(); }

extern "C" SKI_JIT_SYSV value_t *ski_jit_int(long long value) {
    return newintval_fast(value);
}

static SKI_JIT_ALWAYS_INLINE value_t *jit_dup_int_or_value(value_t *value) {
    if (value && value->type == T_int)
        return newintval_fast(((const int_value_t *)value)->value);
    return dupval(value);
}

static SKI_JIT_ALWAYS_INLINE void jit_propagate_readonly(
    value_t *container, value_t *result) {
    if (!result)
        return;
    switch (result->type) {
        case T_list:
        case T_dict:
        case T_struct:
        case T_bytes:
        case T_tensor:
        case T_userdata:
            value_propagate_readonly(container, result);
            break;
        default:
            break;
    }
}

static SKI_JIT_ALWAYS_INLINE void jit_free_value(value_t *value) {
    if (!value)
        return;
    if (value->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)value;
        if (!integer->interned)
            freeintval_fast(integer);
        return;
    }
    if (value->type == T_bool || value->type == T_null)
        return;
    freeval(value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_int_replace(value_t *old,
                                                     long long value) {
    if (old && old->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)old;
        if (!integer->interned) {
            integer->value = value;
            return old;
        }
    }
    return newintval_fast(value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_binary_int_replace(
    value_t *left, value_t *right, long long value) {
    if (left && left->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)left;
        if (!integer->interned) {
            integer->value = value;
            if (right && right != left && right->type == T_int &&
                !((struct int_value_t *)right)->interned) {
                jit_free_value(right);
            }
            return left;
        }
    }
    if (right && right->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)right;
        if (!integer->interned) {
            integer->value = value;
            return right;
        }
    }
    return newintval_fast(value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_dup(value_t *value) {
    return jit_dup_int_or_value(value);
}

extern "C" SKI_JIT_SYSV void ski_jit_free(value_t *value) {
    if (value && value->type == T_int) {
        struct int_value_t *integer = (struct int_value_t *)value;
        if (integer->interned)
            return;
        freeintval_fast(integer);
        return;
    }
    jit_free_value(value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_take_inout_self() {
    return inout_take_for_store_back();
}

extern "C" SKI_JIT_SYSV void ski_jit_capture_inout_self(
    ski::jit::thread_state *ts, function_def *def, value_t *self,
    value_t *result) {
    if (!self || is_ref_value(self) || !result)
        return;
    if (result->type == T_return || result->type == T_break ||
        result->type == T_continue)
        return;
    if (def && def->out_token) {
        inout_token_store(def->out_token, self);
        return;
    }
    if (ts && !ts->pending_out_tokens.empty())
        inout_token_store_pending(ts->pending_out_tokens.back(), self);
}

/* Simple frames without closures, defers or handlers cannot observe their
 * parameter slot after Return, so the receiver value can move into the
 * write-back token instead of being duplicated for the epilogue cleanup. */
extern "C" SKI_JIT_SYSV void ski_jit_capture_inout_self_move(
    ski::jit::thread_state *ts, function_def *def, value_t **self_slot,
    value_t *result) {
    if (!self_slot || !result)
        return;
    value_t *self = *self_slot;
    if (!self || is_ref_value(self))
        return;
    if (result->type == T_return || result->type == T_break ||
        result->type == T_continue)
        return;
    if (def && def->out_token) {
        *self_slot = nullptr;
        inout_token_store_owned(def->out_token, self);
        return;
    }
    if (!ts || ts->pending_out_tokens.empty() ||
        !ts->pending_out_tokens.back())
        return;
    *self_slot = nullptr;
    inout_token_store_owned_pending(ts->pending_out_tokens.back(), self);
}

namespace {

/* Scalar kind values mirror Ski::bc::ScalarKind: 1 int, 2 float, 3 bool,
 * 4 char, 5 byte. */
SKI_JIT_ALWAYS_INLINE int jit_scalar_kind(const value_t *value) {
    if (!value)
        return 0;
    switch (value->type) {
        case T_int: return 1;
        case T_float: return 2;
        case T_bool: return 3;
        case T_char: return 4;
        case T_byte: return 5;
        default: return 0;
    }
}

SKI_JIT_ALWAYS_INLINE long long jit_scalar_int(const value_t *value) {
    if (value->type == T_byte)
        return (long long)((const byte_value_t *)value)->value;
    if (value->type == T_char)
        return (long long)((const char_value_t *)value)->value;
    return ((const int_value_t *)value)->value;
}

SKI_JIT_ALWAYS_INLINE double jit_scalar_double(const value_t *value) {
    switch (value->type) {
        case T_int:
            return (double)((const int_value_t *)value)->value;
        case T_float:
            return ((const float_value_t *)value)->value;
        case T_byte:
            return (double)((const byte_value_t *)value)->value;
        default:
            return 0.0;
    }
}

bool jit_infer_scalar_binary(char op, int lhs_kind, int rhs_kind,
                             int &result_kind) {
    const bool lhs_numeric = lhs_kind == 1 || lhs_kind == 2 || lhs_kind == 5;
    const bool rhs_numeric = rhs_kind == 1 || rhs_kind == 2 || rhs_kind == 5;
    if (!lhs_numeric || !rhs_numeric)
        return false;
    if (lhs_kind == 2 || rhs_kind == 2) {
        if (op == '+' || op == '-' || op == '*' || op == '/' || op == '%') {
            result_kind = 2;
            return true;
        }
        return false;
    }
    if (lhs_kind != 1 && lhs_kind != 5)
        return false;
    if (rhs_kind != 1 && rhs_kind != 5)
        return false;
    if (op == '+' || op == '-' || op == '*' || op == '/' || op == '%' ||
        op == '&' || op == '|' || op == '^' || op == 's' || op == 'r' ||
        op == 'z') {
        result_kind = (lhs_kind == 5 && rhs_kind == 5) ? 5 : 1;
        return true;
    }
    return false;
}

/*
 * Try the shared scalar contract on boxed JIT operands.  `expected_*` are
 * zero when the caller did not carry ScalarPlan kinds (the dynamic helper);
 * otherwise they must match the actual operand/result kinds.  `handled` is
 * false only when the call should fall back to apply_binary_value (non-scalar
 * values or an unsupported operator).
 */
value_t *jit_try_scalar_binary(value_t *left, value_t *right, char op,
                               int expected_lhs, int expected_rhs,
                               int expected_result, bool &handled) {
    handled = false;
    if (!left || !right)
        return nullptr;
    const int lhs_kind = jit_scalar_kind(left);
    const int rhs_kind = jit_scalar_kind(right);
    if (lhs_kind == 0 || rhs_kind == 0)
        return nullptr;
    int result_kind = expected_result;
    if (expected_lhs != 0 || expected_rhs != 0 || expected_result != 0) {
        if (lhs_kind != expected_lhs || rhs_kind != expected_rhs ||
            result_kind == 0)
            return nullptr;
    } else if (!jit_infer_scalar_binary(op, lhs_kind, rhs_kind,
                                        result_kind)) {
        return nullptr;
    }
    handled = true;
    if (result_kind == 5) {
        return ski::scalar::apply_byte_binary(
            op, jit_scalar_int(left), jit_scalar_int(right));
    }
    if (result_kind == 1) {
        if (op == 's' || op == 'r' || op == 'z') {
            if (lhs_kind == 5 || rhs_kind == 5) {
                return ski::scalar::apply_byte_mixed_shift(
                    op, jit_scalar_int(left), jit_scalar_int(right),
                    lhs_kind == 5);
            }
        }
        return ski::scalar::apply_int_binary(
            op, jit_scalar_int(left), jit_scalar_int(right));
    }
    if (result_kind == 2) {
        return ski::scalar::apply_float_binary(
            op, jit_scalar_double(left), jit_scalar_double(right));
    }
    handled = false;
    return nullptr;
}

bool jit_try_scalar_compare(int op, value_t *left, value_t *right,
                            int &result) {
    bool compared = false;
    if (!ski::value_compare::try_scalar(left, right, op, compared))
        return false;
    result = compared ? 1 : 0;
    return true;
}

} // namespace

extern "C" SKI_JIT_SYSV value_t *ski_jit_scalar_binary(
    value_t *left, value_t *right, int packed, int line, int column) {
    jit_set_location(line, column);
    if (!left || !right) {
        jit_free_value(left);
        jit_free_value(right);
        return nullptr;
    }
    const char op = static_cast<char>(packed & 0xff);
    const int lhs_kind = (packed >> 8) & 0xff;
    const int rhs_kind = (packed >> 16) & 0xff;
    const int result_kind = (packed >> 24) & 0xff;
    bool handled = false;
    value_t *result = jit_try_scalar_binary(
        left, right, op, lhs_kind, rhs_kind, result_kind, handled);
    if (!handled)
        result = apply_binary_value(op, left, right);
    jit_free_value(left);
    jit_free_value(right);
    return result;
}

/*
 * Unboxed scalar helpers used by the dedicated scalar JIT frame.  Operands and
 * results are raw 64-bit payloads (float payloads are IEEE-754 bit patterns),
 * so hot paths never box temporary values.  The helpers reuse the shared
 * scalar contract for computation and report diagnostics through the same
 * owning slow paths as the generic JIT.
 */
extern "C" SKI_JIT_SYSV int ski_jit_scalar_binary_bits(
    uint64_t lhs_bits, uint64_t rhs_bits, uint64_t *out_bits, int packed,
    int line, int column) {
    jit_set_location(line, column);
    if (!out_bits)
        return 0;
    const char op = static_cast<char>(packed & 0xff);
    const int lhs_kind = (packed >> 8) & 0xff;
    const int rhs_kind = (packed >> 16) & 0xff;
    const int result_kind = (packed >> 24) & 0xff;
    const int kInt = static_cast<int>(ski::bc::ScalarKind::Int);
    const int kFloat = static_cast<int>(ski::bc::ScalarKind::Float);
    const int kByte = static_cast<int>(ski::bc::ScalarKind::Byte);
    const long long lhs_int =
        lhs_kind == kByte ? static_cast<long long>(lhs_bits & 0xFFu)
                          : static_cast<long long>(lhs_bits);
    const long long rhs_int =
        rhs_kind == kByte ? static_cast<long long>(rhs_bits & 0xFFu)
                          : static_cast<long long>(rhs_bits);
    auto as_double = [](int kind, uint64_t bits) -> double {
        if (kind == static_cast<int>(ski::bc::ScalarKind::Float)) {
            double value = 0.0;
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        }
        if (kind == static_cast<int>(ski::bc::ScalarKind::Byte))
            return static_cast<double>(bits & 0xFFu);
        return static_cast<double>(static_cast<long long>(bits));
    };
    if (result_kind == kByte) {
        long long result = 0;
        if (ski::scalar::byte_binary(op, lhs_int, rhs_int, result)) {
            *out_bits = static_cast<uint64_t>(result & 0xFF);
            return 1;
        }
        value_t *reported =
            ski::scalar::apply_byte_binary(op, lhs_int, rhs_int);
        if (reported)
            jit_free_value(reported);
        return 0;
    }
    if (result_kind == kInt) {
        long long result = 0;
        if (op == 's' || op == 'r' || op == 'z') {
            if (lhs_kind == kByte || rhs_kind == kByte) {
                if (ski::scalar::byte_mixed_shift(
                        op, lhs_int, rhs_int, lhs_kind == kByte, result)) {
                    *out_bits = static_cast<uint64_t>(result);
                    return 1;
                }
                value_t *reported = ski::scalar::apply_byte_mixed_shift(
                    op, lhs_int, rhs_int, lhs_kind == kByte);
                if (reported)
                    jit_free_value(reported);
                return 0;
            }
        }
        if (ski::scalar::int_binary(op, lhs_int, rhs_int, result)) {
            *out_bits = static_cast<uint64_t>(result);
            return 1;
        }
        value_t *reported =
            ski::scalar::apply_int_binary(op, lhs_int, rhs_int);
        if (reported)
            jit_free_value(reported);
        return 0;
    }
    if (result_kind == kFloat) {
        double result = 0.0;
        const double lhs = as_double(lhs_kind, lhs_bits);
        const double rhs = as_double(rhs_kind, rhs_bits);
        if (ski::scalar::float_binary(op, lhs, rhs, result)) {
            std::memcpy(out_bits, &result, sizeof(result));
            return 1;
        }
        value_t *reported = ski::scalar::apply_float_binary(op, lhs, rhs);
        if (reported)
            jit_free_value(reported);
        return 0;
    }
    yyerror("internal scalar fast path kind mismatch");
    return 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_scalar_index_global_bits(
    const ski::bc::BytecodeIr *ir, uint32_t desc_index, int out_kind,
    uint64_t *out_bits, int line, int column) {
    jit_set_location(line, column);
    if (!ir || !out_bits || desc_index >= ir->index_ops.size())
        return 0;
    const ski::bc::IndexDesc &desc = ir->index_ops[desc_index];
    if (desc.base_kind != ski::bc::IndexBaseKind::Global ||
        desc.fields.size() != 1 || desc.fields[0] ||
        (!desc.slices.empty() && desc.slices[0]) ||
        desc.const_key >= ir->consts.size() ||
        ir->consts[desc.const_key].kind !=
            ski::bc::ConstantKind::Value ||
        !ir->consts[desc.const_key].value) {
        yyerror("invalid scalar index descriptor");
        return 0;
    }
    const value_t *key = ir->consts[desc.const_key].value.get();
    return ski::scalar::read_global_const_index_value(
               static_cast<long long>(desc.base_index),
               desc.base_name.c_str(), key,
               static_cast<std::uint8_t>(out_kind), *out_bits)
               ? 1
               : 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_scalar_method_receiver(
    value_t *receiver, const ski::bc::BytecodeIr *ir,
    uint64_t *raw_args) {
    if (!receiver || !ir || !raw_args || !ir->is_method)
        return 0;
    uint32_t fields = 0;
    if (!ski::bc::scalar_plan_flattened_method(
            *ir, ir->scalar_plan, fields))
        return 0;
    if (receiver->type != T_struct)
        return 0;
    const struct_value_t *sv = (const struct_value_t *)receiver;
    if (!sv->def || !sv->payload ||
        sv->payload->fields.size() < fields ||
        sv->def->fields.size() < fields)
        return 0;
    for (std::size_t i = 0; i < fields; ++i)
        raw_args[i] = 0;
    for (const ski::bc::IndexDesc &desc : ir->index_ops) {
        if (desc.base_kind != ski::bc::IndexBaseKind::Param ||
            desc.base_index != 0 || desc.fields.size() != 1 ||
            !desc.fields[0] ||
            (!desc.slices.empty() && desc.slices[0]))
            continue;
        if (desc.const_key >= ir->consts.size() ||
            ir->consts[desc.const_key].kind !=
                ski::bc::ConstantKind::Value ||
            !ir->consts[desc.const_key].value ||
            ir->consts[desc.const_key].value->type != T_string)
            return 0;
        if (desc.field_hint < 1 || desc.field_hint > fields)
            return 0;
        const uint32_t field = desc.field_hint - 1;
        const std::uint8_t kind = static_cast<std::uint8_t>(
            ir->scalar_plan.params[field].kind);
        const char *name =
            ((const struct string_value_t *)
                 ir->consts[desc.const_key].value.get())
                ->value;
        if (!ski::scalar::read_struct_field_bits(
                receiver, field, name, kind, raw_args[field]))
            return 0;
    }
    return 1;
}

extern "C" SKI_JIT_SYSV int ski_jit_scalar_negate_bits(
    uint64_t bits, uint64_t *out_bits, int kind, int line, int column) {
    jit_set_location(line, column);
    if (!out_bits)
        return 0;
    if (kind == static_cast<int>(ski::bc::ScalarKind::Int)) {
        const long long value = static_cast<long long>(bits);
        long long result = 0;
        if (ski::scalar::int_negate(value, result)) {
            *out_bits = static_cast<uint64_t>(result);
            return 1;
        }
        value_t *reported = ski::scalar::apply_int_negate(value);
        if (reported)
            jit_free_value(reported);
        return 0;
    }
    if (kind == static_cast<int>(ski::bc::ScalarKind::Float)) {
        double value = 0.0;
        std::memcpy(&value, &bits, sizeof(value));
        double result = 0.0;
        ski::scalar::float_negate(value, result);
        std::memcpy(out_bits, &result, sizeof(result));
        return 1;
    }
    if (kind == static_cast<int>(ski::bc::ScalarKind::Byte)) {
        *out_bits =
            static_cast<uint64_t>((0u - (static_cast<unsigned>(bits) & 0xFFu)) &
                                  0xFFu);
        return 1;
    }
    yyerror("internal scalar fast path kind mismatch");
    return 0;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_scalar_box(int kind,
                                                    uint64_t bits) {
    switch (kind) {
        case static_cast<int>(ski::bc::ScalarKind::Int):
            return newintval_fast(static_cast<long long>(bits));
        case static_cast<int>(ski::bc::ScalarKind::Float): {
            double value = 0.0;
            std::memcpy(&value, &bits, sizeof(value));
            return newfloatval(value);
        }
        case static_cast<int>(ski::bc::ScalarKind::Bool):
            return newboolval(bits != 0);
        case static_cast<int>(ski::bc::ScalarKind::Char):
            return newcharval(static_cast<unsigned int>(bits));
        case static_cast<int>(ski::bc::ScalarKind::Byte):
            return newbyteval(static_cast<unsigned int>(bits & 0xFFu));
        default:
            return nullptr;
    }
}

extern "C" SKI_JIT_SYSV int ski_jit_scalar_self_guard(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index) {
    if (!def || !def->code || !ir || name_index >= ir->consts.size())
        return 0;
    const char *name = ir->consts[name_index].name.c_str();
    if (!name || !*name)
        return 0;
    symbol *sym =
        ski::jit::internal::resolve_global_symbol(slot, name);
    if (!sym || sym->is_uninitialized || !sym->val ||
        sym->val->type != T_func)
        return 0;
    struct func_value_t *fn = (struct func_value_t *)sym->val;
    if (!fn->def || !fn->def->code)
        return 0;
    return fn->def->code.get() == def->code.get() ? 1 : 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_scalar_direct_guard(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index, uint64_t signature) {
    ski::jit::scalar_direct_resolve_fn resolver =
        ski::jit::scalar_direct_resolve();
    if (!resolver)
        return 0;
    return resolver(def, ir, slot, name_index, signature, nullptr) ? 1 : 0;
}

extern "C" SKI_JIT_SYSV void *ski_jit_scalar_direct_resolve(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index, uint64_t signature,
    function_def **target_def_out) {
    ski::jit::scalar_direct_resolve_fn resolver =
        ski::jit::scalar_direct_resolve();
    if (!resolver)
        return nullptr;
    return resolver(def, ir, slot, name_index, signature,
                    target_def_out);
}

extern "C" SKI_JIT_SYSV void ski_jit_scalar_tail_request(
    ski::jit::thread_state *ts, void *entry, function_def *def,
    uint64_t *raw_args, uint32_t argc) {
    if (!ts)
        return;
    if (!entry || !def || argc > 16 || (argc > 0 && !raw_args)) {
        ts->scalar_tail.pending = false;
        return;
    }
    if (ts->diag_hot && def->code && def != ts->active_def) {
        diag_runtime_state &diag = *ts->diag_hot;
        if (diag.call_stack.size() < 64) {
            const function_code *code = def->code.get();
            int line = ts->error_line_slot ? *ts->error_line_slot : 0;
            int column =
                ts->error_column_slot ? *ts->error_column_slot : 0;
            if (line <= 0)
                line = code->def_line;
            if (column <= 0)
                column = code->def_column;
            const std::string *source =
                diag.interned_current_source_valid
                    ? diag.interned_current_source
                    : diag_intern_source(diag_current_source_name());
            diag_call_frame frame;
            frame.name = code->name.empty() ? "<anonymous>"
                                            : code->name.c_str();
            frame.source = source;
            frame.line = line;
            frame.column = column;
            diag.call_stack.push_back_inline(frame);
            ++ts->retained_diag_frames;
        }
    }
    ts->active_def = def;
    ts->scalar_tail.entry = entry;
    ts->scalar_tail.def = def;
    for (uint32_t i = 0; i < argc; ++i)
        ts->scalar_tail.args[i] = raw_args[i];
    ts->scalar_tail.argc = argc;
    ts->scalar_tail.pending = true;
}

extern "C" SKI_JIT_SYSV ski::jit::scalar_tail_request *
ski_jit_scalar_tail_take(ski::jit::thread_state *ts) {
    if (!ts || !ts->scalar_tail.pending)
        return nullptr;
    ts->scalar_tail.pending = false;
    return &ts->scalar_tail;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_binary(value_t *left, value_t *right, int op,
                                    int line, int column) {
    jit_set_location(line, column);
    if (!left || !right) {
        jit_free_value(left);
        jit_free_value(right);
        return nullptr;
    }
    bool handled = false;
    value_t *result = jit_try_scalar_binary(
        left, right, static_cast<char>(op), 0, 0, 0, handled);
    if (!handled)
        result = apply_binary_value(op, left, right);
    jit_free_value(left);
    jit_free_value(right);
    return result;
}

extern "C" SKI_JIT_SYSV int ski_jit_compare(int op, value_t *left, value_t *right,
                                 int *valid, int line, int column) {
    jit_set_location(line, column);
    if (valid)
        *valid = 0;
    if (!left || !right) {
        jit_free_value(left);
        jit_free_value(right);
        return 0;
    }

    int scalar_result = 0;
    if (jit_try_scalar_compare(op, left, right, scalar_result)) {
        jit_free_value(left);
        jit_free_value(right);
        if (valid)
            *valid = 1;
        return scalar_result;
    }
    bool result = false;
    value_t *compared = ski_vm_do_compare(op, left, right);
    if (compared) {
        result = truthy(compared);
        jit_free_value(compared);
        if (valid)
            *valid = 1;
    }

    jit_free_value(left);
    jit_free_value(right);
    return result ? 1 : 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_truthy(value_t *value) {
    int result = truthy(value) ? 1 : 0;
    jit_free_value(value);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_load_slot(value_t *value, int line,
                                        int column) {
    jit_set_location(line, column);
    if (!value) {
        yyerror("symbol not found");
        return nullptr;
    }
    return jit_dup_int_or_value(value);
}

static SKI_JIT_ALWAYS_INLINE bool jit_exact_scalar_slot_type(
    const struct type_constraint &type, const value_t *value) {
    if (!value || type.nullable || type.arity != 0 || type.detail != nullptr)
        return false;
    switch (type.kind) {
        case TYPE_INT: return value->type == T_int;
        case TYPE_FLOAT: return value->type == T_float;
        case TYPE_BOOL: return value->type == T_bool;
        case TYPE_CHAR: return value->type == T_char;
        case TYPE_BYTE: return value->type == T_byte;
        default: return false;
    }
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_define_slot(const ski::bc::SlotDesc *desc,
                                          value_t *value, value_t **dest,
                                          int line, int column) {
    jit_set_location(line, column);
    if (!desc || !dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    if (desc->type.kind != TYPE_ANY &&
        jit_exact_scalar_slot_type(desc->type, value)) {
        if (desc->is_const)
            value_mark_readonly(value);
        jit_free_value(*dest);
        *dest = value;
        return newnull();
    }
    if (desc->type.kind == TYPE_ANY) {
        value = coerce_store_unconstrained(value, *dest);
    } else {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(value);
            return nullptr;
        }
        value = coerce_store_value(&desc->type, *dest, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(&desc->type, value)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(value));
            jit_free_value(value);
            return nullptr;
        }
    }
    if (!value)
        return nullptr;
    if (desc->is_const)
        value_mark_readonly(value);
    jit_free_value(*dest);
    *dest = value;
    return newnull();
}

static value_t *store_slot_impl(const ski::bc::SlotDesc *desc,
                                value_t *value, value_t **dest,
                                int line, int column, bool duplicate) {
    jit_set_location(line, column);
    if (!desc || !dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    string_refresh_cache(*dest, value);
    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    if (desc->type.kind == TYPE_NAMED && desc->type.detail == nullptr &&
        !(*dest && is_ref_value(*dest))) {
        const char *type_source =
            desc->type.source ? desc->type.source : "";
        const char *type_name = desc->type.name;
        const type_def *value_def = nullptr;
        if (value->type == T_struct)
            value_def = ((const struct struct_value_t *)value)->def;
        else if (value->type == T_enum)
            value_def = ((const struct enum_value_t *)value)->def;
        if (value_def && type_name) {
            const char *def_source = value_def->source.c_str();
            const char *def_name = value_def->name.c_str();
            if ((def_source == type_source ||
                 std::strcmp(def_source, type_source) == 0) &&
                (def_name == type_name ||
                 std::strcmp(def_name, type_name) == 0)) {
                jit_free_value(*dest);
                *dest = value;
                return duplicate ? jit_dup_int_or_value(value) : newnull();
            }
        }
    }
    if (desc->type.kind != TYPE_ANY &&
        jit_exact_scalar_slot_type(desc->type, value)) {
        jit_free_value(*dest);
        *dest = value;
        return duplicate ? jit_dup_int_or_value(value) : newnull();
    }
    if (desc->type.kind == TYPE_ANY) {
        value = coerce_store_unconstrained(value, *dest);
    } else {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(value);
            return nullptr;
        }
        value = coerce_store_value(&desc->type, *dest, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(&desc->type, value)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(value));
            jit_free_value(value);
            return nullptr;
        }
    }
    if (!value)
        return nullptr;
    jit_free_value(*dest);
    *dest = value;
    return duplicate ? jit_dup_int_or_value(value) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_slot(const ski::bc::SlotDesc *desc,
                                         value_t *value, value_t **dest,
                                         int line, int column) {
    return store_slot_impl(desc, value, dest, line, column, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_slot_consumed(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest, int line,
    int column) {
    return store_slot_impl(desc, value, dest, line, column, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_call_spread(
    const ski::bc::CallDesc *desc, value_t **args, uint32_t argc,
    value_t *callee) {
    std::vector<value_t *> expanded;
    expanded.reserve(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        const bool spread =
            desc && i < desc->spread.size() && desc->spread[i];
        value_t *value = args[i];
        args[i] = nullptr;
        if (!spread) {
            expanded.push_back(value);
            continue;
        }
        if (!value || value->type != T_list) {
            yyerror("spread expects a list, got %s", typename_of(value));
            jit_free_value(value);
            for (value_t *item : expanded)
                jit_free_value(item);
            jit_free_value(callee);
            return nullptr;
        }
        struct list_value_t *list = (struct list_value_t *)value;
        for (value_t *item : list->payload->items)
            expanded.push_back(jit_dup_int_or_value(item));
        jit_free_value(value);
    }
    if (desc && !desc->type_args.empty()) {
        ski::jit::invoke_typed_fn typed = ski::jit::invoke_typed();
        if (typed) {
            return typed(callee, expanded.data(),
                         (uint32_t)expanded.size(), &desc->type_args);
        }
    }
    ski::jit::invoke_fn fn = ski::jit::invoke();
    if (!fn) {
        for (value_t *item : expanded)
            jit_free_value(item);
        jit_free_value(callee);
        yyerror("JIT call spread is not installed");
        return nullptr;
    }
    return fn(callee, expanded.data(), (uint32_t)expanded.size());
}

extern "C" SKI_JIT_SYSV int ski_jit_switch_check(value_t *subject) {
    if (!subject)
        return 0;
    if (!switch_value_supported(subject)) {
        yyerror("switch does not support %s", typename_of(subject));
        return 0;
    }
    return 1;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_case_match(value_t *subject,
                                                   value_t *values) {
    if (!values || values->type != T_list) {
        yyerror("switch case values must be a list");
        jit_free_value(values);
        return nullptr;
    }
    if (!subject) {
        jit_free_value(values);
        return nullptr;
    }
    struct list_value_t *list = (struct list_value_t *)values;
    for (value_t *item : list->payload->items) {
        if (!switch_value_supported(item)) {
            yyerror("switch does not support %s case value",
                    typename_of(item));
            jit_free_value(values);
            return nullptr;
        }
    }
    bool matched = false;
    for (value_t *item : list->payload->items) {
        if (value_equals(subject, item)) {
            matched = true;
            break;
        }
    }
    jit_free_value(values);
    return newboolval(matched);
}

extern "C" SKI_JIT_SYSV int ski_jit_match_begin(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject) {
    ski::jit::match_op_fn fn = ski::jit::match_op();
    if (!fn) {
        yyerror("match support is not available");
        return -1;
    }
    return fn(ir, static_cast<int>(ski::bc::Op::MatchBegin), index,
              subject, nullptr, 0);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_match_test(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject,
    value_t **values, int flags) {
    ski::jit::match_op_fn fn = ski::jit::match_op();
    if (!fn) {
        jit_free_value(subject);
        yyerror("match support is not available");
        return nullptr;
    }
    const int result =
        fn(ir, static_cast<int>(ski::bc::Op::MatchTest), index, subject,
           values, flags);
    jit_free_value(subject);
    if (result < 0)
        return nullptr;
    return newboolval(result != 0);
}

extern "C" SKI_JIT_SYSV int ski_jit_match_bind(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject,
    value_t **values, int flags) {
    ski::jit::match_op_fn fn = ski::jit::match_op();
    if (!fn) {
        jit_free_value(subject);
        yyerror("match support is not available");
        return -1;
    }
    const int result =
        fn(ir, static_cast<int>(ski::bc::Op::MatchBind), index, subject,
           values, flags);
    jit_free_value(subject);
    return result < 0 ? -1 : 0;
}

static value_t *store_param_impl(const ski::bc::BytecodeIr *ir,
                                 uint32_t index, value_t **dest,
                                 value_t *value, int is_const,
                                 uint64_t packed_loc, bool duplicate) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode parameter slot");
        return nullptr;
    }
    if (is_const) {
        yyerror("cannot assign to constant self");
        jit_free_value(value);
        return nullptr;
    }
    const struct type_constraint *type =
        ir && index < ir->param_types.size()
            ? &ir->param_types[index]
            : nullptr;
    if (type && type->kind == TYPE_ANY) {
        string_refresh_cache(*dest, value);
        value = coerce_store_unconstrained(value, *dest);
        if (!value)
            return nullptr;
    } else if (type) {
        string_refresh_cache(*dest, value);
        if (!validate_type_constraint(type)) {
            jit_free_value(value);
            return nullptr;
        }
        value = coerce_store_value(type, *dest, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(type, value)) {
            yyerror("parameter %u expects %s, got %s", index,
                    type_constraint_name(type), typename_of(value));
            jit_free_value(value);
            return nullptr;
        }
    }
    value_thaw_for_store(value);
    jit_free_value(*dest);
    *dest = value;
    return duplicate ? jit_dup_int_or_value(value) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_param(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc) {
    return store_param_impl(ir, index, dest, value, is_const, packed_loc,
                            true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_param_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc) {
    return store_param_impl(ir, index, dest, value, is_const, packed_loc,
                            false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_slot(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest,
    int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!desc || !dest || !value || !*dest) {
        jit_free_value(value);
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    const bool binary_assign =
        (op & ski::bc::kInstrFlagBinaryAssign) != 0;
    const int op_char = op & ~static_cast<int>(
        ski::bc::kInstrFlagBinaryAssign);
    if (op_char == 'P' &&
        power_rejects_negative_target(&desc->type, desc->name.c_str(), value)) {
        jit_free_value(value);
        return nullptr;
    }
    const bool fast_scalar_slot =
        desc->type.kind == TYPE_ANY ||
        (desc->type.kind == TYPE_INT || desc->type.kind == TYPE_FLOAT ||
         desc->type.kind == TYPE_CHAR || desc->type.kind == TYPE_BYTE);
    if (fast_scalar_slot) {
        bool handled = false;
        const bool old_byte = (*dest)->type == T_byte;
        value_t *fast = jit_try_scalar_binary(
            *dest, value, op_char, 0, 0, 0, handled);
        if (handled) {
            if (fast && old_byte && fast->type == T_int) {
                const long long n = ((const int_value_t *)fast)->value;
                jit_free_value(fast);
                fast = newbyteval((unsigned int)n & 0xFFu);
            }
            if (!fast) {
                jit_free_value(value);
                return nullptr;
            }
            if (desc->type.kind == TYPE_ANY ||
                jit_exact_scalar_slot_type(desc->type, fast)) {
                jit_free_value(value);
                jit_free_value(*dest);
                *dest = fast;
                return jit_dup_int_or_value(fast);
            }
            jit_free_value(fast);
        }
    }
    value_t *result =
        binary_assign ? apply_binary_value(op_char, *dest, value)
                      : apply_compound_value(op_char, *dest, value);
    jit_free_value(value);
    if (!result)
        return nullptr;
    if (desc->type.kind == TYPE_ANY) {
        result = coerce_store_unconstrained(result, *dest);
        if (!result)
            return nullptr;
    } else {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(result);
            return nullptr;
        }
        result = coerce_store_value(&desc->type, *dest, result);
        if (!result)
            return nullptr;
        if (!type_constraint_matches(&desc->type, result)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(result));
            jit_free_value(result);
            return nullptr;
        }
    }
    jit_free_value(*dest);
    *dest = result;
    return jit_dup_int_or_value(result);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_slot(
    const ski::bc::SlotDesc *desc, value_t **dest, int delta, int prefix,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!desc || !dest || !*dest) {
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        return nullptr;
    }
    value_t *result = nullptr;
    if ((*dest)->type == T_int) {
        long long out = 0;
        if (ski::scalar::increment_int(
                ((const int_value_t *)*dest)->value, delta, out)) {
            result = newintval_fast(out);
        } else {
            result = apply_increment(*dest, delta);
        }
    } else if ((*dest)->type == T_float) {
        double out = 0.0;
        ski::scalar::increment_float(
            ((const float_value_t *)*dest)->value, delta, out);
        result = newfloatval(out);
    } else if ((*dest)->type == T_byte) {
        const unsigned int out =
            (((const byte_value_t *)*dest)->value + (unsigned int)delta) &
            0xFFu;
        result = newbyteval(out);
    } else {
        result = apply_increment(*dest, delta);
    }
    if (!result)
        return nullptr;
    if (desc->type.kind != TYPE_ANY &&
        desc->type.kind != TYPE_INT && desc->type.kind != TYPE_BYTE &&
        desc->type.kind != TYPE_FLOAT &&
        desc->type.kind != TYPE_CHAR) {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(result);
            return nullptr;
        }
        if (!type_constraint_matches(&desc->type, result)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(result));
            jit_free_value(result);
            return nullptr;
        }
    }
    value_t *ret = prefix ? jit_dup_int_or_value(result) : jit_dup_int_or_value(*dest);
    jit_free_value(*dest);
    *dest = result;
    return ret;
}

static struct symlist *jit_param_meta(function_def *def, uint32_t index) {
    if (!def || !def->code)
        return nullptr;
    uint32_t current = 0;
    for (struct symlist *sl = def->code->sl; sl; sl = sl->next, ++current)
        if (current == index)
            return sl;
    return nullptr;
}

static const char *jit_param_name(struct symlist *meta) {
    if (meta && meta->sym && meta->sym->name && *meta->sym->name)
        return meta->sym->name;
    return "parameter";
}

static bool jit_check_param_type(struct symlist *meta, value_t *value) {
    if (!meta || !meta->type || meta->type->kind == TYPE_ANY)
        return true;
    if (!validate_type_constraint(meta->type))
        return false;
    if (type_constraint_matches(meta->type, value))
        return true;
    yyerror("variable %s expects %s, got %s", jit_param_name(meta),
            type_constraint_name(meta->type), typename_of(value));
    return false;
}

static value_t *compound_param_impl(
    function_def *def, uint32_t index, value_t *value, value_t **dest,
    int op, uint64_t packed_loc, bool duplicate) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    struct symlist *meta = jit_param_meta(def, index);
    if (!def || !def->code || !dest || !*dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode parameter slot");
        return nullptr;
    }
    if (index == 0 && def->code->is_method) {
        jit_free_value(value);
        yyerror("cannot assign to constant self");
        return nullptr;
    }
    if (op == 'P' && meta && meta->type &&
        power_rejects_negative_target(meta->type, jit_param_name(meta),
                                      value)) {
        jit_free_value(value);
        return nullptr;
    }
    string_refresh_cache(*dest, value);
    value_t *result = apply_compound_value(op, *dest, value);
    jit_free_value(value);
    if (!result)
        return nullptr;
    if (meta && meta->type && meta->type->kind == TYPE_ANY) {
        result = coerce_store_unconstrained(result, *dest);
        if (!result)
            return nullptr;
    } else {
        if (meta && meta->type) {
            if (!validate_type_constraint(meta->type)) {
                jit_free_value(result);
                return nullptr;
            }
            result = coerce_store_value(meta->type, *dest, result);
            if (!result)
                return nullptr;
        }
        if (!jit_check_param_type(meta, result)) {
            jit_free_value(result);
            return nullptr;
        }
    }
    jit_free_value(*dest);
    *dest = result;
    return duplicate ? jit_dup_int_or_value(result) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_param(
    function_def *def, uint32_t index, value_t *value, value_t **dest,
    int op, uint64_t packed_loc) {
    return compound_param_impl(def, index, value, dest, op, packed_loc,
                               true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_param_consumed(
    function_def *def, uint32_t index, value_t *value, value_t **dest,
    int op, uint64_t packed_loc) {
    return compound_param_impl(def, index, value, dest, op, packed_loc,
                               false);
}

static value_t *incdec_param_impl(
    function_def *def, uint32_t index, int delta, int prefix,
    value_t **dest, uint64_t packed_loc, bool duplicate) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    struct symlist *meta = jit_param_meta(def, index);
    if (!def || !def->code || !dest || !*dest) {
        yyerror("invalid bytecode parameter slot");
        return nullptr;
    }
    if (index == 0 && def->code->is_method) {
        yyerror("cannot assign to constant self");
        return nullptr;
    }
    value_t *result = apply_increment(*dest, delta);
    if (!result)
        return nullptr;
    const bool exact_scalar =
        meta && meta->type &&
        (meta->type->kind == TYPE_INT || meta->type->kind == TYPE_BYTE ||
         meta->type->kind == TYPE_FLOAT);
    if (!exact_scalar && !jit_check_param_type(meta, result)) {
        jit_free_value(result);
        return nullptr;
    }
    value_t *ret =
        duplicate ? (prefix ? jit_dup_int_or_value(result) : jit_dup_int_or_value(*dest)) : newnull();
    jit_free_value(*dest);
    *dest = result;
    return ret;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_param(
    function_def *def, uint32_t index, int delta, int prefix,
    value_t **dest, uint64_t packed_loc) {
    return incdec_param_impl(def, index, delta, prefix, dest, packed_loc,
                             true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_param_consumed(
    function_def *def, uint32_t index, int delta, int prefix,
    value_t **dest, uint64_t packed_loc) {
    return incdec_param_impl(def, index, delta, prefix, dest, packed_loc,
                             false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_slot_binary(value_t *left, value_t *right,
                                          value_t **dest,
                                          const ski::bc::SlotDesc *desc,
                                          int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!left || !right || !dest || !desc) {
        yyerror("symbol not found");
        return nullptr;
    }

    value_t *left_copy = jit_dup_int_or_value(left);
    value_t *right_copy = jit_dup_int_or_value(right);
    value_t *result = apply_binary_value(op, left_copy, right_copy);
    jit_free_value(left_copy);
    jit_free_value(right_copy);
    if (!result)
        return nullptr;

    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        jit_free_value(result);
        return nullptr;
    }
    if (desc->type.kind != TYPE_ANY) {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(result);
            return nullptr;
        }
        if (!type_constraint_matches(&desc->type, result)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(result));
            jit_free_value(result);
            return nullptr;
        }
    }
    jit_free_value(*dest);
    *dest = result;
    return jit_dup_int_or_value(result);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_slot_binary_const(
    value_t *left, const value_t *constant, value_t **dest,
    const ski::bc::SlotDesc *desc, int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!left || !dest || !desc) {
        yyerror("symbol not found");
        return nullptr;
    }

    value_t *left_copy = jit_dup_int_or_value(left);
    value_t *right_copy = constant ? jit_dup_int_or_value(const_cast<value_t *>(constant))
                                   : newnull();
    value_t *result = apply_binary_value(op, left_copy, right_copy);
    jit_free_value(left_copy);
    jit_free_value(right_copy);
    if (!result)
        return nullptr;

    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        jit_free_value(result);
        return nullptr;
    }
    if (desc->type.kind != TYPE_ANY) {
        if (!validate_type_constraint(&desc->type)) {
            jit_free_value(result);
            return nullptr;
        }
        if (!type_constraint_matches(&desc->type, result)) {
            yyerror("variable %s expects %s, got %s", desc->name.c_str(),
                    type_constraint_name(&desc->type), typename_of(result));
            jit_free_value(result);
            return nullptr;
        }
    }
    jit_free_value(*dest);
    *dest = result;
    return jit_dup_int_or_value(result);
}

static value_t *load_global_impl(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache, int line, int column) {
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym =
        resolve_global_symbol_cached_entry(ir, slot, name_index, cache);
    if (!sym) {
        yyerror("symbol not found %s", name);
        return nullptr;
    }
    if (sym->is_uninitialized) {
        yyerror("parameter %s is used before it is initialized", name);
        return nullptr;
    }
    return jit_dup_int_or_value(sym->val);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_load_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int line, int column) {
    return load_global_impl(ir, slot, name_index, nullptr, line, column);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_load_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache, int line, int column) {
    return load_global_impl(ir, slot, name_index, cache, line, column);
}

/*
 * Resolve a global without duplicating its value.  Used by the fused
 * LoadGlobal + simple-argument CALL path, where the global's symbol slot
 * keeps the callee alive while the argument loads run.
 */
extern "C" SKI_JIT_SYSV value_t *ski_jit_load_global_borrowed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache, int line, int column) {
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym =
        resolve_global_symbol_cached_entry(ir, slot, name_index, cache);
    if (!sym) {
        yyerror("symbol not found %s", name);
        return nullptr;
    }
    if (sym->is_uninitialized) {
        yyerror("parameter %s is used before it is initialized", name);
        return nullptr;
    }
    return sym->val;
}

static value_t *store_global_impl(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column, bool exact, bool duplicate,
    ski::bc::GlobalAccessCacheEntry *cache) {
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        jit_free_value(value);
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym =
        resolve_global_symbol_cached_entry(ir, slot, name_index, cache);
    if (!sym) {
        yyerror("symbol not found %s", name);
        jit_free_value(value);
        return nullptr;
    }
    if (exact)
        return duplicate ? assign_symbol_direct_exact(sym, value)
                         : assign_symbol_direct_exact_consumed(sym, value);
    return duplicate ? assign_symbol_direct(sym, value)
                     : assign_symbol_direct_consumed(sym, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column) {
    return store_global_impl(ir, slot, name_index, value, line, column,
                             false, true, nullptr);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column) {
    return store_global_impl(ir, slot, name_index, value, line, column,
                             false, false, nullptr);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    return store_global_impl(ir, slot, name_index, value, line, column,
                             false, true, cache);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_exact_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    return store_global_impl(ir, slot, name_index, value, line, column,
                             true, true, cache);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    return store_global_impl(ir, slot, name_index, value, line, column,
                             false, false, cache);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_exact_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    return store_global_impl(ir, slot, name_index, value, line, column,
                             true, false, cache);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_tail_request(
    ski::jit::thread_state *ts, value_t *callee, value_t **args,
    uint32_t argc) {
    if (!ts) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        jit_free_value(callee);
        yyerror("JIT tail request without state");
        return nullptr;
    }
    ts->tail_callee = callee;
    ts->tail_args.assign(args, args + argc);
    for (uint32_t i = 0; i < argc; ++i)
        args[i] = nullptr;
    ts->tail_argc = argc;
    ts->tail_pending = true;
    return nullptr;
}

extern "C" SKI_JIT_SYSV size_t ski_jit_push_roots(
    ski::jit::thread_state *ts, value_t **values, uint32_t count) {
    if (!ts || !ts->ctx || !values)
        return SIZE_MAX;
    const size_t mark = jit_gc_roots_push_array(
        ts->ctx->scopes, values, static_cast<size_t>(count));
    /*
     * Package loading keeps freshly built namespaces in C++ locals before
     * they are published; a collection triggered from a JIT prologue could
     * clear their package scopes.  Leave stress collections to the VM while
     * a package is loading.
     */
    if (ts->gc_stress && g_package_loading == 0)
        collect_cycles(ts->ctx->scopes);
    return mark;
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_roots(
    ski::jit::thread_state *ts, size_t mark) {
    if (!ts || !ts->ctx || mark == SIZE_MAX)
        return;
    jit_gc_roots_pop(ts->ctx->scopes, mark);
}

extern "C" SKI_JIT_SYSV void ski_jit_gc_safepoint(
    ski::jit::thread_state *ts) {
    if (!ts || !ts->ctx || g_package_loading)
        return;
    gc_safepoint(ts->ctx->scopes);
}

extern "C" SKI_JIT_SYSV int ski_jit_tail_self(ski::jit::thread_state *ts,
                                   function_def *current_def,
                                   value_t *callee, value_t **params,
                                   value_t **args, uint32_t argc) {
    if (!ts || !ts->ctx || !current_def || !current_def->code ||
        !callee || callee->type != T_func || !params || !args)
        return 0;
    struct func_value_t *fv = (struct func_value_t *)callee;
    if (!fv->def || !fv->def->code ||
        fv->def->code.get() != current_def->code.get())
        return 0;
    if (current_def->code->is_method ||
        argc != (uint32_t)current_def->code->nparams)
        return 0;

    int index = 0;
    for (struct symlist *sl = current_def->code->sl; sl;
         sl = sl->next, ++index) {
        if (sl->has_pattern || sl->variadic)
            return 0;
        if (!type_constraint_matches(sl->type, args[(size_t)index]))
            return 0;
    }

    /*
     * A reused frame cannot run defers: refuse the fast path when any scope
     * still has pending deferred work (the generic tail path exits cleanly).
     */
    for (size_t i = ts->frame_defer_mark; i < ts->defer_scopes.size(); ++i) {
        if (!ts->defer_scopes[i].empty())
            return 0;
    }

    while (ts->ctx->scopes.restore_stack.size() > ts->frame_scope_mark)
        ski_jit_pop_scope(ts);
    while (ts->defer_scopes.size() > ts->frame_defer_mark)
        ts->defer_scopes.pop_back();
    for (uint32_t i = 0; i < argc; ++i) {
        jit_free_value(params[i]);
        value_thaw_for_store(args[i]);
        params[i] = args[i];
        args[i] = nullptr;
    }
    jit_free_value(callee);
    return 1;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_tail_invoke(value_t *callee, value_t **args,
                                          uint32_t argc, int line,
                                          int column) {
    jit_set_location(line, column);
    ski::jit::invoke_fn fn = ski::jit::tail_invoke();
    if (!fn) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        jit_free_value(callee);
        yyerror("JIT tail call target is not installed");
        return nullptr;
    }
    value_t *result = fn(callee, args, argc);
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_new_enum(
    const ski::bc::ConstructDesc *desc, value_t **fields) {
    if (!desc || !fields) {
        yyerror("invalid bytecode constructor");
        return nullptr;
    }
    ski::jit::enum_construct_fn fn = ski::jit::enum_construct();
    if (!fn) {
        for (size_t i = 0; i < desc->fields.size(); ++i)
            jit_free_value(fields[i]);
        yyerror("JIT enum construction is not installed");
        return nullptr;
    }
    return fn(*desc, fields);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_new_struct(
    const ski::bc::ConstructDesc *desc, value_t **fields) {
    if (!desc || !fields) {
        yyerror("invalid bytecode constructor");
        return nullptr;
    }
    ski::jit::construct_fn fn = ski::jit::construct();
    if (!fn) {
        for (size_t i = 0; i < desc->fields.size(); ++i)
            jit_free_value(fields[i]);
        yyerror("JIT struct construction is not installed");
        return nullptr;
    }
    return fn(*desc, fields);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_get_field(value_t *container,
                                        const char *name, int line,
                                        int column) {
    jit_set_location(line, column);
    if (!container || !name) {
        jit_free_value(container);
        return nullptr;
    }

    if (container->type == T_struct) {
        struct struct_value_t *sv = (struct struct_value_t *)container;
        if (!sv->def) {
            yyerror("invalid struct value");
            jit_free_value(container);
            return nullptr;
        }
        if (!private_member_access_allowed(name,
                                           sv->def->package.c_str())) {
            yyerror("private member %s", name);
            jit_free_value(container);
            return nullptr;
        }
        const int field = structtype_field_index(sv->def, name);
        if (field >= 0 && sv->payload &&
            (size_t)field < sv->payload->fields.size()) {
            value_t *result =
                jit_dup_int_or_value(sv->payload->fields[(size_t)field]);
            jit_propagate_readonly(container, result);
            jit_free_value(container);
            return result;
        }
        ski::intrusive_ptr<function_def> method =
            structtype_method(sv->def, name);
        if (method && !structtype_is_constructor(method.get())) {
            if (structtype_method_self_is_inout(method.get())) {
                yyerror("&self method %s cannot be used as a value", name);
                jit_free_value(container);
                return nullptr;
            }
            value_t *result =
                newmethodval(jit_dup_int_or_value(container), method);
            jit_free_value(container);
            return result;
        }
        yyerror("field %s not found in %s", name, sv->def->name.c_str());
        jit_free_value(container);
        return nullptr;
    }

    if (container->type == T_enum) {
        struct enum_value_t *ev = (struct enum_value_t *)container;
        if (!ev->def || ev->variant < 0 ||
            (size_t)ev->variant >= ev->def->variants.size()) {
            yyerror("invalid enum value");
            jit_free_value(container);
            return nullptr;
        }
        const struct variant_def &variant =
            ev->def->variants[(size_t)ev->variant];
        if (!private_member_access_allowed(name,
                                           ev->def->package.c_str())) {
            yyerror("private member %s", name);
            jit_free_value(container);
            return nullptr;
        }
        const int field = structtype_variant_field_index(&variant, name);
        if (field >= 0 && ev->payload &&
            (size_t)field < ev->payload->fields.size()) {
            value_t *result =
                jit_dup_int_or_value(ev->payload->fields[(size_t)field]);
            jit_propagate_readonly(container, result);
            jit_free_value(container);
            return result;
        }
        ski::intrusive_ptr<function_def> method =
            structtype_method(ev->def, name);
        if (method && !structtype_is_constructor(method.get())) {
            value_t *result =
                newmethodval(jit_dup_int_or_value(container), method);
            jit_free_value(container);
            return result;
        }
        yyerror("field %s not found in %s.%s", name,
                ev->def->name.c_str(), variant.name.c_str());
        jit_free_value(container);
        return nullptr;
    }

    struct string_value_t key;
    key.type = T_string;
    key.value = const_cast<char *>(name);
    value_t *result = ski_vm_read_member_value(
        container, (value_t *)&key, true);
    jit_free_value(container);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_neg(value_t *value, int line, int column) {
    jit_set_location(line, column);
    if (!value)
        return nullptr;
    value_t *result = nullptr;
    if (value->type == T_int) {
        long long out = 0;
        if (ski::scalar::int_negate(
                ((const int_value_t *)value)->value, out)) {
            result = newintval_fast(out);
        } else {
            result = apply_unary_negate(value);
        }
    } else if (value->type == T_float) {
        result = newfloatval(-((const float_value_t *)value)->value);
    } else if (value->type == T_byte) {
        result = newbyteval(
            (0u - ((const byte_value_t *)value)->value) & 0xFFu);
    } else {
        result = apply_unary_negate(value);
    }
    jit_free_value(value);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_not(value_t *value, int line, int column) {
    jit_set_location(line, column);
    if (!value)
        return nullptr;
    value_t *result = newboolval(!truthy(value));
    jit_free_value(value);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compare_value(
    int op, value_t *left, value_t *right, int line, int column) {
    jit_set_location(line, column);
    if (!left || !right) {
        jit_free_value(left);
        jit_free_value(right);
        yyerror("symbol not found");
        return nullptr;
    }
    int scalar_result = 0;
    value_t *result = nullptr;
    if (jit_try_scalar_compare(op, left, right, scalar_result)) {
        result = newboolval(scalar_result != 0);
    } else {
        result = ski_vm_do_compare(op, left, right);
    }
    jit_free_value(left);
    jit_free_value(right);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_bitnot(value_t *value, int line, int column) {
    jit_set_location(line, column);
    if (!value)
        return nullptr;
    value_t *result = nullptr;
    if (value->type == T_byte) {
        unsigned int n = ((struct byte_value_t *)value)->value;
        result = newbyteval((~n) & 0xFFu);
    } else if (value->type != T_int) {
        yyerror("bitwise not expects an int, got %s", typename_of(value));
    } else {
        result = newintval_fast(~((struct int_value_t *)value)->value);
    }
    jit_free_value(value);
    return result;
}

static value_t *compound_global_impl(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int op,
    ski::bc::GlobalAccessCacheEntry *cache, uint64_t packed_loc,
    bool duplicate) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        jit_free_value(value);
        return nullptr;
    }
    symbol *sym =
        resolve_global_symbol_cached_entry(ir, slot, name_index, cache);
    if (!sym) {
        yyerror("symbol not found %s",
                ir->consts[name_index].name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    return duplicate ? compound_symbol_direct(sym, op, value)
                     : compound_symbol_direct_consumed(sym, op, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int op, uint64_t packed_loc) {
    return compound_global_impl(ir, slot, name_index, value, op, nullptr,
                                packed_loc, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int op, uint64_t packed_loc) {
    return compound_global_impl(ir, slot, name_index, value, op, nullptr,
                                packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot_op, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    const uint32_t slot = slot_op & 0xffffu;
    const int op = static_cast<int>((slot_op >> 16) & 0xffu);
    return compound_global_impl(ir, slot, name_index, value, op, cache,
                                packed_loc, true);
}

extern "C" SKI_JIT_SYSV value_t *
ski_jit_compound_global_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot_op, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc) {
    const uint32_t slot = slot_op & 0xffffu;
    const int op = static_cast<int>((slot_op >> 16) & 0xffu);
    return compound_global_impl(ir, slot, name_index, value, op, cache,
                                packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int delta, int prefix, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    symbol *sym = resolve_global_symbol(ir, slot, name_index);
    if (!sym) {
        yyerror("symbol not found %s",
                ir->consts[name_index].name.c_str());
        return nullptr;
    }
    return increment_symbol_direct(sym, delta, prefix != 0);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int delta, int prefix, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    symbol *sym = resolve_global_symbol(ir, slot, name_index);
    if (!sym) {
        yyerror("symbol not found %s",
                ir->consts[name_index].name.c_str());
        return nullptr;
    }
    return increment_symbol_direct_consumed(sym, delta, prefix != 0);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_get_field_cached(
    value_t *container, const char *name,
    ski::bc::MemberCacheEntry *cache, int line, int column) {
    jit_set_location(line, column);
    if (!container || !name) {
        jit_free_value(container);
        return nullptr;
    }
    /* Keep the overwhelmingly common cached struct/enum field hit local so
     * hot reads do not pay for a second out-of-line dispatch or re-validate a
     * name that already passed the cache-fill path. */
    if (cache) {
        if (container->type == T_struct) {
            struct struct_value_t *sv = (struct struct_value_t *)container;
            if (sv->def && cache->owner == sv->def && cache->field >= 0 &&
                sv->payload &&
                (size_t)cache->field < sv->payload->fields.size() &&
                (name[0] != '_' ||
                 private_member_access_allowed(
                     name, sv->def->package.c_str()))) {
                value_t *field = sv->payload->fields[(size_t)cache->field];
                value_t *result = jit_dup_int_or_value(field);
                jit_propagate_readonly(container, result);
                jit_free_value(container);
                return result;
            }
        } else if (container->type == T_enum) {
            struct enum_value_t *ev = (struct enum_value_t *)container;
            if (ev->def && cache->owner == ev->def &&
                cache->variant == ev->variant && cache->field >= 0 &&
                ev->payload &&
                (size_t)cache->field < ev->payload->fields.size() &&
                (name[0] != '_' ||
                 private_member_access_allowed(
                     name, ev->def->package.c_str()))) {
                value_t *field = ev->payload->fields[(size_t)cache->field];
                value_t *result = jit_dup_int_or_value(field);
                jit_propagate_readonly(container, result);
                jit_free_value(container);
                return result;
            }
        }
    }
    value_t *result = read_member_cached(container, name, cache);
    jit_free_value(container);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_get_field_or_enum(
    const ski::bc::FieldOrEnumDesc *desc, int line, int column) {
    jit_set_location(line, column);
    if (!desc) {
        yyerror("invalid field-or-enum descriptor");
        return nullptr;
    }

    struct symbol *base = lookupsym(desc->base.c_str());
    if (base) {
        if (base->is_uninitialized) {
            yyerror("parameter %s is used before it is initialized",
                    desc->base.c_str());
            return nullptr;
        }
        value_t *container = jit_dup_int_or_value(base->val);
        if (!container)
            return nullptr;
        struct string_value_t key;
        key.type = T_string;
        key.value = const_cast<char *>(desc->field.c_str());
        value_t *result =
            ski_vm_read_member_value(container, (value_t *)&key, true);
        jit_free_value(container);
        return result;
    }

    structtype_lookup_result lookup;
    std::string error;
    structtype_lookup_status status = structtype_lookup_type_fallback(
        desc->source.c_str(), diag_current_source_name().c_str(),
        diag_current_package_name().c_str(), desc->base.c_str(), lookup,
        error);
    if (status == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.kind == STRUCTTYPE_LOOKUP_ENUM && lookup.enumeration) {
        ski::jit::build_enum_fn build = ski::jit::build_enum();
        if (!build) {
            yyerror("enum construction is not installed");
            return nullptr;
        }
        std::vector<std::pair<std::string, value_t *>> fields;
        std::vector<bool> spread;
        const std::vector<std::shared_ptr<const struct type_constraint>>
            type_args;
        return build(lookup.enumeration->source.c_str(),
                     lookup.enumeration->name.c_str(), desc->field.c_str(),
                     fields, spread, type_args);
    }
    if (status == STRUCTTYPE_LOOKUP_FOUND &&
        lookup.kind == STRUCTTYPE_LOOKUP_STRUCT &&
        desc->field == "new" && lookup.structure) {
        value_t *constructor =
            structtype_constructor_value(lookup.structure);
        if (!constructor) {
            yyerror("type %s has no constructor", desc->base.c_str());
            return nullptr;
        }
        return constructor;
    }
    if (status == STRUCTTYPE_LOOKUP_AMBIGUOUS ||
        status == STRUCTTYPE_LOOKUP_NOT_VISIBLE ||
        status == STRUCTTYPE_LOOKUP_ERROR) {
        yyerror("%s", error.c_str());
    } else {
        yyerror("symbol not found %s", desc->base.c_str());
    }
    return nullptr;
}

extern "C" SKI_JIT_SYSV void ski_jit_fail(value_t *value,
                                              uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!value) {
        yyerror("fail value is missing");
        return;
    }
    ski_vm_eval_raise(value);
}

extern "C" SKI_JIT_SYSV void ski_jit_runtime_error(
    const char *message, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    yyerror("%s", message ? message : "runtime error");
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_load_name(const ski::bc::BytecodeIr *ir,
                                        uint32_t name_index, int line,
                                        int column) {
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym = lookupsym(name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        return nullptr;
    }
    if (sym->is_uninitialized) {
        yyerror("parameter %s is used before it is initialized", name);
        return nullptr;
    }
    return jit_dup_int_or_value(sym->val);
}

static value_t *store_name_impl(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column, bool exact, bool duplicate) {
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        jit_free_value(value);
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    if (exact)
        return duplicate ? assign_symbol_value_exact(name, value)
                         : assign_symbol_value_exact_consumed(name, value);
    return duplicate ? assign_symbol_value(name, value)
                     : assign_symbol_value_consumed(name, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_name(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column) {
    return store_name_impl(ir, name_index, value, line, column, false,
                           true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column) {
    return store_name_impl(ir, name_index, value, line, column, false,
                           false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_name(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size() || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym = lookupsym(name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        jit_free_value(value);
        return nullptr;
    }
    return compound_symbol_direct(sym, op, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size() || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym = lookupsym(name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        jit_free_value(value);
        return nullptr;
    }
    return compound_symbol_direct_consumed(sym, op, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_name(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int delta, int prefix,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym = lookupsym(name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        return nullptr;
    }
    return increment_symbol_direct(sym, delta, prefix != 0);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int delta, int prefix,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    symbol *sym = lookupsym(name);
    if (!sym) {
        if (!report_type_name_as_value(
                diag_current_package_name().c_str(), name))
            yyerror("symbol not found %s", name);
        return nullptr;
    }
    return increment_symbol_direct_consumed(sym, delta, prefix != 0);
}

extern "C" SKI_JIT_SYSV int ski_jit_check_redefine(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || name_index >= ir->consts.size()) {
        yyerror("invalid bytecode constant");
        return 0;
    }
    const char *name = ir->consts[name_index].name.c_str();
    if (isrepeated(name)) {
        yyerror("symbol repeated %s", name ? name : "");
        return 0;
    }
    return 1;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_define_name(
    const ski::bc::BytecodeIr *ir, uint32_t decl_index, value_t *value,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || decl_index >= ir->decls.size() || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode declaration");
        return nullptr;
    }
    const ski::bc::DeclDesc &decl = ir->decls[decl_index];
    if (isrepeated(decl.name.c_str())) {
        yyerror("symbol repeated %s", decl.name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    if (decl.type.kind == TYPE_ANY) {
        value = coerce_store_unconstrained(value, NULL);
        if (!value)
            return nullptr;
    } else {
        if (!validate_type_constraint(&decl.type)) {
            jit_free_value(value);
            return nullptr;
        }
        value = coerce_store_value(&decl.type, NULL, value);
        if (!value)
            return nullptr;
        if (!type_constraint_matches(&decl.type, value)) {
            yyerror("variable %s expects %s, got %s", decl.name.c_str(),
                    type_constraint_name(&decl.type), typename_of(value));
            jit_free_value(value);
            return nullptr;
        }
    }
    if (decl.is_const)
        value_mark_readonly(value);
    symbol *sym = newsym(decl.name.c_str());
    sym->val = value;
    type_constraint_assign(&sym->type, &decl.type);
    if (decl.type.kind == TYPE_ANY)
        type_constraint_set_from_ref(&sym->type, value);
    sym->exported = decl.exported;
    sym->is_const = decl.is_const;
    savesym(sym);
    return newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_load_upvalue(
    function_def *def, uint32_t index, int line, int column) {
    jit_set_location(line, column);
    upvalue_cell *cell =
        def && index < def->upvalues.size() ? def->upvalues[index].get()
                                            : nullptr;
    if (!cell) {
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    value_t *value = upvalue_load(cell);
    if (!value) {
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    return value;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_upvalue(
    function_def *def, uint32_t index, value_t *value, int line,
    int column) {
    jit_set_location(line, column);
    upvalue_cell *cell =
        def && index < def->upvalues.size() ? def->upvalues[index].get()
                                            : nullptr;
    if (!cell) {
        jit_free_value(value);
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    return upvalue_store(cell, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_upvalue(
    function_def *def, uint32_t index, int op, value_t *value, int line,
    int column) {
    jit_set_location(line, column);
    upvalue_cell *cell =
        def && index < def->upvalues.size() ? def->upvalues[index].get()
                                            : nullptr;
    if (!cell) {
        jit_free_value(value);
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    return upvalue_compound(cell, op, value);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_upvalue(
    function_def *def, uint32_t index, int delta, int prefix, int line,
    int column) {
    jit_set_location(line, column);
    upvalue_cell *cell =
        def && index < def->upvalues.size() ? def->upvalues[index].get()
                                            : nullptr;
    if (!cell) {
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    return upvalue_incdec(cell, delta, prefix != 0);
}

extern "C" SKI_JIT_SYSV size_t ski_jit_push_cell_mark(
    ski::jit::thread_state *ts) {
    return ts ? ts->open_cells.size() : SIZE_MAX;
}

extern "C" SKI_JIT_SYSV void ski_jit_close_cells(
    ski::jit::thread_state *ts, size_t mark) {
    if (!ts || mark == SIZE_MAX || mark > ts->open_cells.size())
        return;
    for (size_t i = ts->open_cells.size(); i > mark; --i)
        close_upvalue_cell(*ts->open_cells[i - 1]);
    ts->open_cells.resize(mark);
}
extern "C" SKI_JIT_SYSV void ski_jit_push_frame_scope(
    function_def *def) {
    ski_vm_eval_push_closure_scope(def ? def->closure : nullptr);
}

namespace {

ski::intrusive_ptr<upvalue_cell> jit_open_cell(
    ski::jit::thread_state *ts, value_t **storage,
    const struct type_constraint *type, const std::string &name, bool is_const) {
    if (ts) {
        for (const auto &cell : ts->open_cells)
            if (cell->slot == storage)
                return cell;
    }
    ski::intrusive_ptr<upvalue_cell> cell = ski::make_intrusive<upvalue_cell>();
    cell->slot = storage;
    cell->type = type;
    cell->owner = &active_scope_context();
    cell->name = name;
    cell->is_const = is_const;
    if (ts)
        ts->open_cells.push_back(cell);
    return cell;
}

const struct type_constraint *jit_param_type(function_def *def, uint32_t index) {
    if (!def || !def->code)
        return nullptr;
    uint32_t current = 0;
    for (struct symlist *sl = def->code->sl; sl; sl = sl->next, ++current) {
        if (current == index)
            return sl->type;
    }
    return nullptr;
}

ski::intrusive_ptr<upvalue_cell> jit_capture_slot(
    ski::jit::thread_state *ts, function_def *def,
    const ski::bc::BytecodeIr *ir, value_t **frame_values,
    uint32_t slot, const std::string &name) {
    (void)def;
    if (!ir || slot >= ir->slots.size())
        return nullptr;
    const ski::bc::SlotDesc &desc = ir->slots[slot];
    return jit_open_cell(ts, &frame_values[ir->nparams + slot],
                         &desc.type, name, desc.is_const);
}

ski::intrusive_ptr<upvalue_cell> jit_capture_upvalue(
    ski::jit::thread_state *ts, function_def *def,
    const ski::bc::BytecodeIr *ir, value_t **frame_values,
    const std::string &name) {
    for (uint32_t i = 0; i < ir->param_names.size(); ++i) {
        if (ir->param_names[i] != name)
            continue;
        return jit_open_cell(ts, &frame_values[i],
                             jit_param_type(def, i), name, false);
    }
    for (uint32_t i = 0; i < ir->slots.size(); ++i) {
        const ski::bc::SlotDesc &slot = ir->slots[i];
        if (slot.name != name)
            continue;
        return jit_open_cell(ts, &frame_values[ir->nparams + i],
                             &slot.type, name, slot.is_const);
    }
    /*
     * Name-based locals live in this function's block scopes.  Walk only up
     * to the function boundary: the closure parent belongs to another
     * function, and inherited captures are resolved below through
     * `def->upvalues`.
     */
    for (scope_t *s = active_scope_context().current.get(); s;
         s = s->parent.get()) {
        if (s->is_global)
            break;
        if (struct symbol *local = s->syms.find(std::string_view(name)))
            return jit_open_cell(ts, &local->val, &local->type, name,
                                 local->is_const);
        if (s->is_function)
            break;
    }
    if (def) {
        for (size_t i = 0; i < ir->upvalues.size() &&
                           i < def->upvalues.size();
             ++i) {
            if (ir->upvalues[i] == name)
                return def->upvalues[i];
        }
    }
    /* The VM stores a null cell for names that cannot be captured; leave
     * the runtime error to the first LOAD_UPVALUE, matching its behavior. */
    return nullptr;
}

} // namespace

extern "C" SKI_JIT_SYSV value_t *ski_jit_closure(
    ski::jit::thread_state *ts, function_def *def,
    const ski::bc::BytecodeIr *ir, uint32_t const_index,
    value_t **frame_values, uint64_t loc) {
    int line = 0;
    int column = 0;
    ski::jit::internal::unpack_loc(loc, line, column);
    jit_set_location(line, column);
    if (!ir || const_index >= ir->consts.size() || !frame_values) {
        yyerror("invalid bytecode function");
        return nullptr;
    }
    const ski::bc::Constant &constant = ir->consts[const_index];
    if (constant.kind != ski::bc::ConstantKind::Function ||
        !constant.function) {
        yyerror("invalid bytecode function");
        return nullptr;
    }
    if (!validate_function_params(constant.function->name.c_str(),
                                  constant.function->sl))
        return nullptr;
    std::shared_ptr<scope_t> closure = current_scope();
    if (closure && closure->is_global)
        closure.reset();
    std::vector<ski::intrusive_ptr<upvalue_cell>> upvalues;
    upvalues.reserve(constant.function->upvalues.size());
    for (std::size_t i = 0; i < constant.function->upvalues.size(); ++i) {
        const std::string &name = constant.function->upvalues[i];
        const uint32_t slot =
            i < constant.function->upvalue_slots.size()
                ? constant.function->upvalue_slots[i]
                : UINT32_MAX;
        if (slot != UINT32_MAX) {
            upvalues.push_back(
                jit_capture_slot(ts, def, ir, frame_values, slot, name));
        } else {
            upvalues.push_back(
                jit_capture_upvalue(ts, def, ir, frame_values, name));
        }
    }
    value_t *result =
        newfuncval(constant.function, closure, std::move(upvalues));
    type_env_capture(((struct func_value_t *)result)->def.get());
    return result;
}

extern "C" SKI_JIT_SYSV void ski_jit_push_scope() { ski_vm_eval_pushscope(); }

extern "C" SKI_JIT_SYSV void ski_jit_frame_scope_pushed(
    ski::jit::thread_state *ts) {
    if (ts && ts->ctx)
        ts->frame_scope_mark = ts->ctx->scopes.restore_stack.size();
}

namespace {

int jit_handler_index(ski::jit::thread_state *ts, size_t mark, int kind) {
    if (!ts)
        return -1;
    for (size_t i = ts->handlers.size(); i > mark; --i) {
        if (ts->handlers[i - 1].kind == kind)
            return static_cast<int>(i - 1);
    }
    return -1;
}

value_t *jit_end_handler_capture(ski::jit::thread_state::handler_state &h) {
    if (!h.capture)
        return nullptr;
    h.capture = false;
    eval_capture_result result = ski_vm_eval_capture_end(h.snapshot);
    return result.error;
}

} // namespace

extern "C" SKI_JIT_SYSV size_t ski_jit_push_handler_mark(
    ski::jit::thread_state *ts) {
    if (!ts)
        return SIZE_MAX;
    ts->frame_handler_mark = ts->handlers.size();
    return ts->frame_handler_mark;
}

extern "C" SKI_JIT_SYSV void ski_jit_discard_handlers(
    ski::jit::thread_state *ts, size_t mark) {
    if (!ts || mark > ts->handlers.size())
        return;
    while (ts->handlers.size() > mark) {
        value_t *error = jit_end_handler_capture(ts->handlers.back());
        jit_free_value(error);
        ts->handlers.pop_back();
    }
}

extern "C" SKI_JIT_SYSV int ski_jit_push_handler(
    ski::jit::thread_state *ts, int kind, int32_t target,
    int32_t stack_depth, int flags, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ts || !ts->ctx) {
        yyerror("handler state is not installed");
        return 0;
    }
    ski::jit::thread_state::handler_state handler;
    handler.kind = kind;
    handler.target = target;
    handler.stack_depth = stack_depth;
    handler.scope_depth = ts->ctx->scopes.restore_stack.size();
    if (kind == 1 && (flags & 1) != 0 && handler.scope_depth > 0)
        --handler.scope_depth;
    handler.body_depth = ts->handler_body_depth;
    handler.eval_handler_depth = ts->ctx->handler_depth;
    handler.capture = kind == 0 && (flags & 1) != 0;
    if (handler.capture)
        ski_vm_eval_capture_begin(handler.snapshot);
    ts->handlers.push_back(std::move(handler));
    return 1;
}

extern "C" SKI_JIT_SYSV int ski_jit_control_needs_unwind(
    ski::jit::thread_state *ts) {
    if (!ts || !ts->ctx)
        return 0;
    const enum eval_control_kind control = ts->ctx->control;
    return control == EVAL_CONTROL_FAIL ||
                   control == EVAL_CONTROL_RECOVER
               ? 1
               : 0;
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_handler(
    ski::jit::thread_state *ts, size_t mark) {
    if (!ts || ts->handlers.size() <= mark) {
        yyerror("internal bytecode handler underflow");
        return;
    }
    value_t *error = jit_end_handler_capture(ts->handlers.back());
    jit_free_value(error);
    ts->handlers.pop_back();
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_handlers(
    ski::jit::thread_state *ts, size_t target, int body_depth) {
    if (!ts)
        return;
    if (ts->handlers.size() < target) {
        yyerror("internal bytecode handler underflow");
        return;
    }
    while (ts->handlers.size() > target) {
        value_t *error = jit_end_handler_capture(ts->handlers.back());
        jit_free_value(error);
        ts->handlers.pop_back();
    }
    ts->handler_body_depth = body_depth;
    if (ts->ctx)
        ts->ctx->handler_depth = ts->saved_handler_depth + body_depth;
}

extern "C" SKI_JIT_SYSV void ski_jit_enter_handler_body(
    ski::jit::thread_state *ts) {
    if (!ts || !ts->ctx)
        return;
    ++ts->handler_body_depth;
    ++ts->ctx->handler_depth;
}

extern "C" SKI_JIT_SYSV void ski_jit_leave_handler_body(
    ski::jit::thread_state *ts) {
    if (!ts || !ts->ctx)
        return;
    if (ts->handler_body_depth > 0)
        --ts->handler_body_depth;
    if (ts->ctx->handler_depth > ts->saved_handler_depth)
        --ts->ctx->handler_depth;
}

extern "C" SKI_JIT_SYSV int ski_jit_check_result(
    ski::jit::thread_state *ts, value_t **slot, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!slot || !*slot) {
        yyerror("internal bytecode stack underflow");
        return -1;
    }
    value_t *value = *slot;
    *slot = nullptr;
    if (value->type != T_result) {
        *slot = value;
        return 0;
    }
    struct result_value_t *result = (struct result_value_t *)value;
    if (result->ok) {
        value_t *inner = jit_dup_int_or_value(result->value);
        jit_free_value(value);
        *slot = inner ? inner : newnull();
        return 0;
    }
    value_t *error = jit_dup_int_or_value(result->error);
    jit_free_value(value);
    if (!error)
        error = newerrorval("fail", "");
    set_eval_control(EVAL_CONTROL_FAIL, error);
    (void)ts;
    return 1;
}

extern "C" SKI_JIT_SYSV int ski_jit_bind_name(
    ski::jit::thread_state *ts, value_t *value, value_t **slot,
    const char *name, int is_const, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    (void)ts;
    if (!value) {
        yyerror("symbol not found %s", name ? name : "");
        return 0;
    }
    if (is_const)
        value_mark_readonly(value);
    else
        value_thaw_for_store(value);
    if (slot) {
        jit_free_value(*slot);
        *slot = value;
        return 1;
    }
    if (!name) {
        yyerror("invalid bytecode name");
        jit_free_value(value);
        return 0;
    }
    if (isrepeated(name)) {
        yyerror("symbol repeated %s", name);
        jit_free_value(value);
        return 0;
    }
    struct symbol *sym = newsym(name);
    sym->val = value;
    sym->is_const = is_const != 0;
    savesym(sym);
    return 1;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_bind_func(
    ski::jit::thread_state *ts, value_t *value,
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int exported,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    (void)ts;
    if (!value || !ir || name_index >= ir->consts.size()) {
        jit_free_value(value);
        yyerror("invalid bytecode function binding");
        return nullptr;
    }
    const char *name = ir->consts[name_index].name.c_str();
    if (isrepeated(name)) {
        yyerror("symbol repeated %s", name);
        jit_free_value(value);
        return nullptr;
    }
    struct symbol *sym = newsym(name);
    sym->val = value;
    sym->exported = exported != 0;
    savesym(sym);
    return newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_bind_type_args(
    value_t *value,
    const std::vector<std::shared_ptr<const struct type_constraint>> *args) {
    if (!value || !args || args->empty())
        return value;
    if (value->type == T_func)
        ((struct func_value_t *)value)->type_args = *args;
    else if (value->type == T_method)
        ((struct method_value_t *)value)->type_args = *args;
    return value;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_import(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **slots,
    uint32_t slot_index, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || index >= ir->imports.size()) {
        yyerror("invalid bytecode import descriptor");
        return nullptr;
    }
    const ski::bc::ImportDesc &desc = ir->imports[index];
    import_runtime::request request;
    request.path = desc.path;
    request.base = desc.base;
    request.alias = desc.alias;
    for (const ski::bc::ImportSelectionDesc &sel : desc.selections) {
        import_runtime::selection item;
        item.name = sel.name;
        item.alias = sel.alias;
        item.slot = sel.slot == UINT32_MAX
                        ? -1
                        : static_cast<int32_t>(sel.slot);
        request.selections.push_back(std::move(item));
    }

    import_runtime::result resolved;
    if (!import_runtime::prepare(request, ski::jit::import(), resolved))
        return nullptr;
    value_t *import_namespace = resolved.ns;

    if (!resolved.bindings.empty()) {
        bool ok = true;
        for (import_runtime::binding &bound : resolved.bindings) {
            if (bound.slot >= 0 && slots &&
                (size_t)bound.slot < ir->slots.size()) {
                jit_free_value(slots[(size_t)bound.slot]);
                slots[(size_t)bound.slot] = bound.value;
                bound.value = nullptr;
            } else if (isrepeated(bound.name.c_str())) {
                yyerror("import name already exists: %s",
                        bound.name.c_str());
                jit_free_value(bound.value);
                bound.value = nullptr;
                ok = false;
                break;
            } else if (!bound.type_only) {
                struct symbol *sym = newsym(bound.name.c_str());
                sym->val = bound.value;
                bound.value = nullptr;
                savesym(sym);
            } else {
                jit_free_value(bound.value);
                bound.value = nullptr;
            }
        }
        if (!ok) {
            import_runtime::release(resolved);
            diag_mark_script_failure();
            return nullptr;
        }
        import_runtime::register_selection_aliases(resolved);
        import_runtime::release(resolved);
        return newnull();
    }

    const char *name = resolved.package_binding.c_str();
    if (slots && slot_index != UINT32_MAX &&
        slot_index < ir->slots.size()) {
        jit_free_value(slots[slot_index]);
        slots[slot_index] = resolved.ns;
        resolved.ns = nullptr;
    } else if (isrepeated(name)) {
        struct symbol *existing = lookupsym(name);
        bool same_namespace =
            existing && existing->val && resolved.ns &&
            existing->val->type == T_dict && resolved.ns->type == T_dict &&
            ((struct dict_value_t *)existing->val)->payload ==
                ((struct dict_value_t *)resolved.ns)->payload;
        if (!same_namespace) {
            yyerror("import name already exists: %s", name);
            import_runtime::release(resolved);
            return nullptr;
        }
    } else {
        struct symbol *sym = newsym(name);
        sym->val = resolved.ns;
        resolved.ns = nullptr;
        savesym(sym);
    }

    import_runtime::register_package_alias(request, resolved,
                                           import_namespace);
    import_runtime::release(resolved);
    return newnull();
}

extern "C" SKI_JIT_SYSV void ski_jit_recover(
    ski::jit::thread_state *ts, value_t *value, size_t mark,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!value) {
        yyerror("recover value is missing");
        return;
    }
    if (jit_handler_index(ts, mark, 1) < 0) {
        yyerror("recover outside error handler");
        jit_free_value(value);
        return;
    }
    set_eval_control(EVAL_CONTROL_RECOVER, value);}

extern "C" SKI_JIT_SYSV void ski_jit_pass(
    ski::jit::thread_state *ts, value_t *value, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!value) {
        yyerror("pass value is missing");
        return;
    }
    if (!ts || ts->handler_body_depth <= 0) {
        yyerror("pass outside error handler");
        jit_free_value(value);
        return;
    }
    ski_vm_eval_raise(value);
}

extern "C" SKI_JIT_SYSV int64_t ski_jit_unwind(
    ski::jit::thread_state *ts, size_t mark) {
    if (!ts || !ts->ctx)
        return -1;
    eval_context &context = *ts->ctx;
    if (context.control == EVAL_CONTROL_CLOSE)
        return -1;

    int kind = 0;
    if (context.control == EVAL_CONTROL_RECOVER)
        kind = 1;
    else if (context.control != EVAL_CONTROL_NONE &&
             context.control != EVAL_CONTROL_FAIL)
        return -1;

    const int index = jit_handler_index(ts, mark, kind);
    if (index < 0)
        return -1;

    value_t *value = nullptr;
    if (context.control == EVAL_CONTROL_FAIL)
        value = take_eval_control(EVAL_CONTROL_FAIL);
    else if (context.control == EVAL_CONTROL_RECOVER)
        value = take_eval_control(EVAL_CONTROL_RECOVER);

    for (size_t i = ts->handlers.size(); i > (size_t)index + 1; --i) {
        value_t *error = jit_end_handler_capture(ts->handlers[i - 1]);
        jit_free_value(error);
    }
    ski::jit::thread_state::handler_state handler =
        ts->handlers[(size_t)index];
    value_t *captured = jit_end_handler_capture(ts->handlers[(size_t)index]);
    ts->handlers.resize((size_t)index);
    if (!value)
        value = captured;
    else
        jit_free_value(captured);
    if (!value) {
        value = eval_build_error(
            context.has_captured_error ? context.captured_error
                                       : std::string("runtime error"),
            context.captured_source, context.captured_line,
            context.captured_column, context.captured_trace);
    }
    if (!value)
        value = newerrorval("runtime", "runtime error");

    while (context.scopes.restore_stack.size() > handler.scope_depth)
        ski_jit_pop_scope(ts);
    ts->handler_body_depth = handler.body_depth;
    context.handler_depth = handler.eval_handler_depth;
    ts->unwind_value = value;
    return handler.target;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_take_unwind_value(
    ski::jit::thread_state *ts) {
    if (!ts)
        return nullptr;
    value_t *value = ts->unwind_value;
    ts->unwind_value = nullptr;
    return value;
}

extern "C" SKI_JIT_SYSV void ski_jit_clear_slot(
    ski::jit::thread_state *ts, value_t **slot) {
    if (!slot)
        return;
    if (ts) {
        for (auto it = ts->open_cells.begin(); it != ts->open_cells.end();) {
            auto &cell = *it;
            if (cell && cell->slot == slot) {
                close_upvalue_cell(*cell);
                it = ts->open_cells.erase(it);
            } else {
                ++it;
            }
        }
    }
    jit_free_value(*slot);
    *slot = nullptr;
}

extern "C" SKI_JIT_SYSV void ski_jit_drop_slots(value_t **slots,
                                                    uint32_t count) {
    if (!slots)
        return;
    for (uint32_t i = 0; i < count; ++i) {
        jit_free_value(slots[i]);
        slots[i] = nullptr;
    }
}

extern "C" SKI_JIT_SYSV void ski_jit_enter_defer_frame(
    ski::jit::thread_state *ts) {
    if (!ts)
        return;
    ts->frame_defer_mark = ts->defer_scopes.size();
    ts->defer_scopes.emplace_back();
}

extern "C" SKI_JIT_SYSV void ski_jit_push_defer_scope(
    ski::jit::thread_state *ts) {
    if (ts)
        ts->defer_scopes.emplace_back();
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_defer_scope(
    ski::jit::thread_state *ts) {
    if (!ts || ts->defer_scopes.size() <= ts->frame_defer_mark)
        return;
    std::vector<ski::jit::thread_state::defer_record> records =
        std::move(ts->defer_scopes.back());
    ts->defer_scopes.pop_back();
    ski::jit::run_defer_scope_fn run = ski::jit::run_defer_scope();
    if (run)
        run(records);
}

extern "C" SKI_JIT_SYSV int ski_jit_run_frame_defers(
    ski::jit::thread_state *ts) {
    if (!ts || !ts->ctx)
        return 0;
    eval_context &context = *ts->ctx;
    const int errors_before = context.runtime_error_count;
    ski::jit::run_defer_scope_fn run = ski::jit::run_defer_scope();
    while (ts->defer_scopes.size() > ts->frame_defer_mark) {
        std::vector<ski::jit::thread_state::defer_record> records =
            std::move(ts->defer_scopes.back());
        ts->defer_scopes.pop_back();
        if (run)
            run(records);
    }
    return context.runtime_error_count != errors_before ||
                   context.control != EVAL_CONTROL_NONE
               ? 1
               : 0;
}

extern "C" SKI_JIT_SYSV int ski_jit_defer_push(
    ski::jit::thread_state *ts, const ski::bc::BytecodeIr *ir,
    uint32_t index, value_t **frame_values, function_def *def,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ts || !ir || !frame_values || !def ||
        index >= ir->defer_irs.size() || !ir->defer_irs[index] ||
        ts->defer_scopes.empty()) {
        yyerror("invalid bytecode defer descriptor");
        return 0;
    }

    ski::jit::thread_state::defer_record record;
    record.ir = ir->defer_irs[index];
    if (index < ir->defer_captures.size()) {
        for (const ski::bc::DeferCapture &capture :
             ir->defer_captures[index]) {
            ski::intrusive_ptr<upvalue_cell> cell;
            switch (capture.kind) {
                case ski::bc::DeferCaptureKind::Slot: {
                    if (capture.index >= ir->slots.size()) {
                        yyerror("invalid defer slot capture %s",
                                capture.name.c_str());
                        return 0;
                    }
                    const ski::bc::SlotDesc &slot =
                        ir->slots[capture.index];
                    cell = jit_open_cell(
                        ts, &frame_values[ir->nparams + capture.index],
                        &slot.type, capture.name, slot.is_const);
                    break;
                }
                case ski::bc::DeferCaptureKind::Param: {
                    if (capture.index >= ir->nparams) {
                        yyerror("invalid defer parameter capture %s",
                                capture.name.c_str());
                        return 0;
                    }
                    cell = jit_open_cell(
                        ts, &frame_values[capture.index],
                        jit_param_type(def, capture.index), capture.name,
                        false);
                    break;
                }
                case ski::bc::DeferCaptureKind::Upvalue: {
                    if (capture.index >= def->upvalues.size() ||
                        !def->upvalues[capture.index]) {
                        yyerror("upvalue %s is not captured by a frame slot",
                                capture.name.c_str());
                        return 0;
                    }
                    cell = def->upvalues[capture.index];
                    break;
                }
            }
            if (!cell)
                return 0;
            record.upvalues.push_back(std::move(cell));
        }
    }
    ts->defer_scopes.back().push_back(std::move(record));
    return 1;
}

namespace {

constexpr uint64_t jit_iter_active = 1;
constexpr uint64_t jit_iter_generator = 2;

} // namespace

extern "C" SKI_JIT_SYSV value_t *ski_jit_iter_new(
    value_t **slot, uint64_t *state, const ski::bc::IterDesc *desc,
    value_t *iterable, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!slot || !state || !desc || !iterable) {
        jit_free_value(iterable);
        yyerror("invalid bytecode iterator");
        return nullptr;
    }
    jit_free_value(*slot);
    *slot = nullptr;
    state[0] = 0;
    state[1] = 0;
    state[2] = 0;

    if (!unwrap_ref_for_iteration(iterable))
        return nullptr;

    if (iterable->type == T_struct || iterable->type == T_enum) {
        const type_def *def =
            iterable->type == T_struct
                ? static_cast<const type_def *>(
                      ((struct struct_value_t *)iterable)->def)
                : static_cast<const type_def *>(
                      ((struct enum_value_t *)iterable)->def);
        ski::intrusive_ptr<function_def> method;
        if (!def || !structtype_find_iter_method(def, method)) {
            yyerror("type %s does not implement Iterable",
                    def ? def->name.c_str() : "value");
            jit_free_value(iterable);
            return nullptr;
        }
        struct func_value_t function;
        function.type = T_func;
        function.def = method;
        std::vector<value_t *> call_args;
        call_args.push_back(iterable);
        value_t *result = ski_vm_call_value_args(
            (value_t *)&function, std::move(call_args));
        if (!result || runtime_interrupted()) {
            jit_free_value(result);
            return nullptr;
        }
        iterable = result;
    }

    if (ski::jit::generator_test() &&
        ski::jit::generator_test()(iterable)) {
        if (desc->two_vars) {
            yyerror("two-variable for-in requires dict, got generator");
            jit_free_value(iterable);
            return nullptr;
        }
        *slot = iterable;
        state[2] = jit_iter_active | jit_iter_generator;
        return newnull();
    }

    if (iterable->type == T_deque || iterable->type == T_heap ||
        iterable->type == T_set) {
        struct list_value_t *materialized = newlistval();
        std::vector<value_t *> items;
        if (iterable->type == T_deque) {
            deque_items_in_order(
                ((struct deque_value_t *)iterable)->payload.get(), items);
        } else if (iterable->type == T_heap) {
            heap_items_level_order(
                ((struct heap_value_t *)iterable)->payload.get(), items);
        } else {
            set_values_in_order(
                ((struct set_value_t *)iterable)->payload.get(), items);
        }
        materialized->payload->items.reserve(items.size());
        for (value_t *item : items)
            materialized->payload->items.push_back(jit_dup_int_or_value(item));
        jit_free_value(iterable);
        iterable = (value_t *)materialized;
    }

    size_t count = 0;
    if (iterable->type == T_list) {
        count = ((struct list_value_t *)iterable)->payload->items.size();
    } else if (iterable->type == T_dict) {
        count = ((struct dict_value_t *)iterable)->payload->items.size();
    } else if (iterable->type == T_string) {
        count = string_length((struct string_value_t *)iterable);
    } else if (iterable->type == T_bytes) {
        count = ((struct bytes_value_t *)iterable)->value.size();
    } else {
        yyerror("cannot iterate %s", typename_of(iterable));
        jit_free_value(iterable);
        return nullptr;
    }

    if (desc->two_vars && iterable->type != T_dict) {
        yyerror("two-variable for-in requires dict, got %s",
                typename_of(iterable));
        jit_free_value(iterable);
        return nullptr;
    }
    if (desc->two_vars && desc->key_name == desc->value_name) {
        yyerror("loop variable repeated: %s", desc->key_name.c_str());
        jit_free_value(iterable);
        return nullptr;
    }

    *slot = iterable;
    state[1] = count;
    state[2] = jit_iter_active;
    return newnull();
}

extern "C" SKI_JIT_SYSV int ski_jit_iter_next(
    value_t **slot, uint64_t *state, value_t **dest_key,
    value_t **dest_value, const ski::bc::IterDesc *desc,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!slot || !state || !desc || !dest_key) {
        yyerror("invalid bytecode iterator");
        return -1;
    }
    if (!(state[2] & jit_iter_active) || !*slot)
        return 1;

    if (state[2] & jit_iter_generator) {
        ski::jit::generator_step_fn step = ski::jit::generator_step();
        if (!step) {
            yyerror("generator support is not installed");
            return -1;
        }
        value_t *item = nullptr;
        bool done = false;
        if (!step(*slot, item, done)) {
            jit_free_value(item);
            return -1;
        }
        if (done) {
            jit_free_value(item);
            return 1;
        }
        jit_free_value(*dest_key);
        *dest_key = item;
        ++state[0];
        return 0;
    }

    const size_t index = (size_t)state[0];
    if (index >= (size_t)state[1])
        return 1;

    value_t *item = nullptr;
    value_t *second = nullptr;
    if ((*slot)->type == T_list) {
        item = jit_dup_int_or_value(((struct list_value_t *)*slot)->payload->items[index]);
    } else if ((*slot)->type == T_dict) {
        struct dict_value_t *dict = (struct dict_value_t *)*slot;
        if (desc->two_vars) {
            item = jit_dup_int_or_value(dict->payload->items[index].first);
            second = jit_dup_int_or_value(dict->payload->items[index].second);
        } else {
            struct list_value_t *pair = newtupleval();
            pair->payload->items.push_back(
                jit_dup_int_or_value(dict->payload->items[index].first));
            pair->payload->items.push_back(
                jit_dup_int_or_value(dict->payload->items[index].second));
            item = (value_t *)pair;
        }
    } else if ((*slot)->type == T_string) {
        unsigned int codepoint = 0;
        if (!string_codepoint_at((struct string_value_t *)*slot, index,
                                 codepoint)) {
            yyerror("invalid UTF-8 string iteration");
            return -1;
        }
        item = newcharval(codepoint);
    } else if ((*slot)->type == T_bytes) {
        item = newbyteval((unsigned char)((struct bytes_value_t *)*slot)
                              ->value[index]);
    } else {
        yyerror("cannot iterate %s", typename_of(*slot));
        return -1;
    }

    jit_free_value(*dest_key);
    *dest_key = item;
    if (desc->two_vars && dest_value) {
        jit_free_value(*dest_value);
        *dest_value = second;
    } else {
        jit_free_value(second);
    }
    ++state[0];
    return 0;
}

extern "C" SKI_JIT_SYSV void ski_jit_iter_end(value_t **slot,
                                                  uint64_t *state) {
    if (slot) {
        jit_free_value(*slot);
        *slot = nullptr;
    }
    if (state) {
        state[0] = 0;
        state[1] = 0;
        state[2] = 0;
    }
}

extern "C" SKI_JIT_SYSV void ski_jit_pop_scope(
    ski::jit::thread_state *ts) {
    /*
     * A block scope owns the symbols declared inside it.  Close any cells the
     * JIT opened on those values before the scope (and its symbols) is freed,
     * and drop them from open_cells so closed cells do not stay rooted.
     */
    scope_t *scope = topscope();
    if (ts && scope) {
        for (auto it = ts->open_cells.begin(); it != ts->open_cells.end();) {
            auto &cell = *it;
            if (!cell || !cell->slot) {
                ++it;
                continue;
            }
            bool closed = false;
            for (symbol *sym : scope->syms.small) {
                if (sym && cell->slot == &sym->val) {
                    close_upvalue_cell(*cell);
                    closed = true;
                    break;
                }
            }
            if (!closed) {
                for (auto &entry : scope->syms.index) {
                    if (entry.second && cell->slot == &entry.second->val) {
                        close_upvalue_cell(*cell);
                        closed = true;
                        break;
                    }
                }
            }
            if (closed)
                it = ts->open_cells.erase(it);
            else
                ++it;
        }
    }
    ski_vm_eval_popscope();
}

extern "C" SKI_JIT_SYSV int ski_jit_bind_patterns(function_def *def, value_t **values,
                                       uint32_t argc) {
    ski::jit::bind_frame_fn fn = ski::jit::bind_frame();
    if (!fn) {
        yyerror("JIT pattern binder is not installed");
        return 0;
    }
    return fn(def, values, argc);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_new_list(value_t **items,
                                       uint32_t count, uint32_t frozen,
                                       int line, int column) {
    jit_set_location(line, column);
    struct list_value_t *list =
        frozen ? newtupleval() : newlistval();
    if (count && list->payload) {
        list->payload->items.assign(items, items + count);
        for (uint32_t i = 0; i < count; ++i)
            items[i] = nullptr;
    }
    return (value_t *)list;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_new_dict(value_t **items, uint32_t count,
                                       int line, int column) {
    jit_set_location(line, column);
    struct dict_value_t *dict = newdictval();
    for (uint32_t i = 0; i < count; ++i) {
        value_t *key = items[(size_t)i * 2];
        value_t *value = items[(size_t)i * 2 + 1];
        items[(size_t)i * 2] = nullptr;
        items[(size_t)i * 2 + 1] = nullptr;
        if (!dict_key_allowed(key)) {
            yyerror("%s, got %s", dict_key_error(), typename_of(key));
            jit_free_value(key);
            jit_free_value(value);
            for (uint32_t j = i + 1; j < count; ++j) {
                jit_free_value(items[(size_t)j * 2]);
                jit_free_value(items[(size_t)j * 2 + 1]);
                items[(size_t)j * 2] = nullptr;
                items[(size_t)j * 2 + 1] = nullptr;
            }
            jit_free_value((value_t *)dict);
            return nullptr;
        }
        int found = dict_find_index(dict, key);
        if (found >= 0) {
            jit_free_value(dict->payload->items[(size_t)found].second);
            dict->payload->items[(size_t)found].second = value;
            jit_free_value(key);
        } else {
            dict_append_item_unversioned(dict, key, value);
        }
    }
    if (count && dict->payload)
        dict->payload->items.touch();
    return (value_t *)dict;
}

/*
 * Field read from a borrowed direct base.  A cached struct/enum field hit
 * avoids both the wrapper duplicate/free and the name lookup; anything more
 * involved (methods, diagnostics, non-field containers) stays on the shared
 * member read path.
 */
static value_t *read_field_borrowed(value_t *container, value_t *index,
                                    ski::bc::IndexReadCacheEntry *cache,
                                    bool cacheable) {
    if (!container || !index)
        return nullptr;
    if (container->type == T_struct && index->type == T_string) {
        struct struct_value_t *sv = (struct struct_value_t *)container;
        const char *name = ((struct string_value_t *)index)->value;
        if (sv->def && !(name[0] == '_' &&
                         !private_member_access_allowed(
                             name, sv->def->package.c_str()))) {
            int field = -1;
            const bool hit = cacheable && cache &&
                             cache->field_owner == sv->def &&
                             cache->field_key == index &&
                             cache->field_variant == -1 &&
                             cache->field >= 0;
            if (hit)
                field = cache->field;
            else if (cacheable && cache) {
                field = structtype_field_index(sv->def, name);
                if (field >= 0) {
                    cache->field_owner = sv->def;
                    cache->field_variant = -1;
                    cache->field = field;
                    cache->field_key = index;
                }
            } else {
                field = structtype_field_index(sv->def, name);
            }
            if (field >= 0 && sv->payload &&
                (size_t)field < sv->payload->fields.size()) {
                if (cacheable && cache) {
                    cache->field_payload = sv->payload.get();
                    cache->field_payload_id = sv->payload->id;
                    cache->field_slot =
                        &sv->payload->fields[(size_t)field];
                }
                value_t *result =
                    jit_dup_int_or_value(sv->payload->fields[(size_t)field]);
                jit_propagate_readonly(container, result);
                return result;
            }
        }
        return ski_vm_read_member_value(container, index, true);
    }
    if (container->type == T_enum && index->type == T_string) {
        struct enum_value_t *ev = (struct enum_value_t *)container;
        if (ev->def && ev->variant >= 0 &&
            (size_t)ev->variant < ev->def->variants.size()) {
            const struct variant_def &variant =
                ev->def->variants[(size_t)ev->variant];
            const char *name = ((struct string_value_t *)index)->value;
            if (!(name[0] == '_' &&
                  !private_member_access_allowed(
                      name, ev->def->package.c_str()))) {
                int field = -1;
                const bool hit = cacheable && cache &&
                                 cache->field_owner == ev->def &&
                                 cache->field_key == index &&
                                 cache->field_variant == ev->variant &&
                                 cache->field >= 0;
                if (hit)
                    field = cache->field;
                else if (cacheable && cache) {
                    field = structtype_variant_field_index(&variant, name);
                    if (field >= 0) {
                        cache->field_owner = ev->def;
                        cache->field_variant = ev->variant;
                        cache->field = field;
                        cache->field_key = index;
                    }
                } else {
                    field = structtype_variant_field_index(&variant, name);
                }
                if (field >= 0 && ev->payload &&
                    (size_t)field < ev->payload->fields.size()) {
                    value_t *result =
                        jit_dup_int_or_value(
                            ev->payload->fields[(size_t)field]);
                    jit_propagate_readonly(container, result);
                    return result;
                }
            }
        }
        return ski_vm_read_member_value(container, index, true);
    }
    return ski_vm_read_member_value(container, index, true);
}

/*
 * Index read that borrows both operands.  `container` and `index` must stay
 * alive for the duration of the call; the returned value is a new reference.
 */
static value_t *read_index_borrowed(value_t *container, value_t *index,
                                    ski::bc::IndexReadCacheEntry *cache,
                                    bool constant_key = false) {
    if (container->type == T_list && index && index->type == T_int) {
        struct list_value_t *list = (struct list_value_t *)container;
        if (!list->payload)
            return ski_vm_read_member_value(container, index, false);
        struct list_payload *payload = list->payload.get();
        auto &items = payload->items;
        if (constant_key && cache && cache->list_payload == payload &&
            cache->list_payload_id == payload->id &&
            cache->list_version == items.version && cache->list_slot) {
            value_t *result = jit_dup_int_or_value(*cache->list_slot);
            jit_propagate_readonly(container, result);
            return result;
        }
        long long i = ((struct int_value_t *)index)->value;
        if (i < 0)
            i += (long long)items.size();
        if (i >= 0 && (unsigned long long)i < items.size()) {
            if (constant_key && cache) {
                cache->list_payload = payload;
                cache->list_payload_id = payload->id;
                cache->list_version = items.version;
                cache->list_slot = &items[(size_t)i];
            }
            value_t *result = jit_dup_int_or_value(items[(size_t)i]);
            jit_propagate_readonly(container, result);
            return result;
        }
    }
    if (container->type == T_dict && ((dict_value_t *)container)->payload) {
        struct dict_value_t *dict = (struct dict_value_t *)container;
        struct dict_payload *payload = dict->payload.get();
        if (constant_key && cache &&
            cache->dict_payload == payload &&
            cache->dict_payload_id == payload->id &&
            cache->dict_version == payload->items.version &&
            cache->dict_slot) {
            value_t *result = jit_dup_int_or_value(*cache->dict_slot);
            jit_propagate_readonly(container, result);
            return result;
        }
        auto &items = payload->items;
        int found = -1;
        if (cache && cache->index >= 0 && cache->size == items.size() &&
            (size_t)cache->index < items.size() &&
            dict_key_equals(items[(size_t)cache->index].first, index)) {
            found = cache->index;
        } else {
            if (!dict_key_allowed(index)) {
                yyerror("%s, got %s", dict_key_error(), typename_of(index));
                return nullptr;
            }
            found = dict_find_index(dict, index);
            if (found < 0) {
                yyerror("key not found");
                return nullptr;
            }
        }
        if (cache) {
            cache->size = items.size();
            cache->index = found;
            if (constant_key) {
                cache->dict_payload = payload;
                cache->dict_payload_id = payload->id;
                cache->dict_version = items.version;
                cache->dict_slot = &items[(size_t)found].second;
            }
        }
        value_t *result = jit_dup_int_or_value(items[(size_t)found].second);
        jit_propagate_readonly(container, result);
        return result;
    }
    return ski_vm_read_member_value(container, index, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_is_type(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *value,
    int line, int column) {
    jit_set_location(line, column);
    if (!ir || index >= ir->consts.size() ||
        ir->consts[index].kind != ski::bc::ConstantKind::Type ||
        !ir->consts[index].type) {
        jit_free_value(value);
        yyerror("invalid bytecode type constant");
        return nullptr;
    }
    const type_constraint *type = ir->consts[index].type;
    if (!validate_type_constraint(type)) {
        jit_free_value(value);
        return nullptr;
    }
    struct type_constraint runtime_resolved;
    const type_constraint *effective =
        runtime_resolve_constraint(type, runtime_resolved);
    const bool matched =
        type_constraint_matches(effective, value, true);
    jit_free_value(value);
    return newboolval(matched);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_get_index(
    value_t *container, value_t *index, int field, int line, int column) {
    jit_set_location(line, column);
    if (!container || !index) {
        jit_free_value(container);
        jit_free_value(index);
        return nullptr;
    }
    value_t *result = read_member_value(container, index, field != 0);
    jit_free_value(container);
    jit_free_value(index);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_get_index_cached(
    value_t *container, value_t *index,
    ski::bc::IndexReadCacheEntry *cache, int line, int column) {
    jit_set_location(line, column);
    if (!container || !index) {
        jit_free_value(container);
        jit_free_value(index);
        return nullptr;
    }
    value_t *result = read_index_borrowed(container, index, cache);
    jit_free_value(container);
    jit_free_value(index);
    return result;
}

static symbol *resolve_global_symbol_cached(
    uint32_t slot, const char *name, void **cached_symbol,
    const void **cached_owner, uint64_t *cached_generation) {
    if (!cached_symbol || !cached_owner || !cached_generation)
        return resolve_global_symbol(slot, name);
    scope_context &scope = active_scope_context();
    const void *owner = scope.global_scope.get();
    const uint64_t generation = scope_global_generation();
    if (*cached_symbol && *cached_owner == owner &&
        *cached_generation == generation)
        return static_cast<symbol *>(*cached_symbol);
    symbol *sym = resolve_global_symbol(slot, name);
    if (sym) {
        *cached_symbol = sym;
        *cached_owner = owner;
        *cached_generation = generation;
    }
    return sym;
}

/*
 * Fused `name[key]` read.  The base is resolved directly from its frame or
 * global slot and the key may be borrowed from the ir constants, so
 * neither operand needs a reference-counted copy.
 */
extern "C" SKI_JIT_SYSV value_t *ski_jit_get_index_base_cached(
    const ski::bc::IndexDesc *desc, value_t **base_slot, value_t *key,
    ski::bc::IndexReadCacheEntry *cache, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    const bool owns_key = desc && desc->const_key == UINT32_MAX;
    if (!desc || !key) {
        if (owns_key)
            jit_free_value(key);
        return nullptr;
    }

    using ski::bc::IndexBaseKind;
    value_t *container = nullptr;
    if (desc->base_kind == IndexBaseKind::Slot ||
        desc->base_kind == IndexBaseKind::Param) {
        if (!base_slot || !*base_slot) {
            if (desc->base_kind == IndexBaseKind::Param)
                yyerror("parameter %s is used before it is initialized",
                        desc->base_name.c_str());
            else
                yyerror("symbol not found %s", desc->base_name.c_str());
        } else {
            container = *base_slot;
        }
    } else if (desc->base_kind == IndexBaseKind::Global) {
        symbol *sym = resolve_global_symbol_cached(
            desc->base_index, desc->base_name.c_str(),
            cache ? &cache->global_symbol : nullptr,
            cache ? &cache->global_owner : nullptr,
            cache ? &cache->global_generation : nullptr);
        if (!sym) {
            yyerror("symbol not found %s", desc->base_name.c_str());
        } else if (sym->is_uninitialized) {
            yyerror("parameter %s is used before it is initialized",
                    desc->base_name.c_str());
        } else if (!sym->val) {
            yyerror("symbol not found %s", desc->base_name.c_str());
        } else {
            container = sym->val;
        }
    } else {
        yyerror("invalid bytecode index descriptor");
    }

    if (!container) {
        if (owns_key)
            jit_free_value(key);
        return nullptr;
    }
    value_t *result =
        desc->fields[0]
            ? read_field_borrowed(container, key, cache,
                                  desc->const_key != UINT32_MAX)
            : read_index_borrowed(container, key, cache,
                                  desc->const_key != UINT32_MAX);
    if (owns_key)
        jit_free_value(key);
    return result;
}

static void jit_free_indices(value_t **indices, uint32_t count) {
    if (!indices)
        return;
    for (uint32_t i = 0; i < count; ++i) {
        jit_free_value(indices[i]);
        indices[i] = nullptr;
    }
}

struct jit_index_base_state {
    struct symbol view {};
    symbol *base = nullptr;
    upvalue_cell *upvalue = nullptr;
    value_t *upvalue_before = nullptr;
    value_t **base_slot_ptr = nullptr;
};

static symbol *jit_resolve_index_base(
    const ski::bc::IndexDesc *desc, value_t **base_slot,
    jit_index_base_state &state, bool base_is_const = false,
    void **cached_symbol = nullptr, const void **cached_owner = nullptr,
    uint64_t *cached_generation = nullptr) {
    using ski::bc::IndexBaseKind;
    if (desc->base_kind == IndexBaseKind::Slot ||
        desc->base_kind == IndexBaseKind::Param) {
        if (!base_slot || !*base_slot) {
            yyerror("symbol not found %s", desc->base_name.c_str());
            return nullptr;
        }
        state.base_slot_ptr = base_slot;
        state.view.name = const_cast<char *>(desc->base_name.c_str());
        state.view.name_len = desc->base_name.size();
        state.view.val = *base_slot;
        state.view.type.kind = TYPE_ANY;
        state.view.is_const = base_is_const;
        state.base = &state.view;
        return state.base;
    }
    if (desc->base_kind == IndexBaseKind::Upvalue) {
        function_def *def = reinterpret_cast<function_def *>(base_slot);
        if (!def || desc->base_index >= def->upvalues.size()) {
            yyerror("invalid bytecode upvalue");
            return nullptr;
        }
        state.upvalue = def->upvalues[desc->base_index].get();
        state.view.name = const_cast<char *>(desc->base_name.c_str());
        state.view.name_len = desc->base_name.size();
        state.view.type.kind = TYPE_ANY;
        if (state.upvalue) {
            state.upvalue_before = upvalue_cell_value(state.upvalue);
            state.view.val = state.upvalue_before;
            state.view.is_const = state.upvalue->is_const;
            state.base = &state.view;
            return state.base;
        }
        symbol *sym = lookupsym(desc->base_name.c_str());
        scope_context &scopes = active_scope_context();
        if (!sym || !scopes.global_scope ||
            scopes.global_scope->syms.find(desc->base_name) != sym) {
            yyerror("upvalue %s is not captured by a frame slot",
                    desc->base_name.c_str());
            return nullptr;
        }
        state.base = sym;
        return state.base;
    }
    if (desc->base_kind == IndexBaseKind::Global) {
        state.base = resolve_global_symbol_cached(
            desc->base_index, desc->base_name.c_str(), cached_symbol,
            cached_owner, cached_generation);
    } else if (desc->base_kind == IndexBaseKind::Name) {
        state.base = lookupsym(desc->base_name.c_str());
    } else {
        yyerror("invalid bytecode index descriptor");
        return nullptr;
    }
    if (!state.base)
        yyerror("symbol not found %s", desc->base_name.c_str());
    return state.base;
}

static void jit_sync_index_base(jit_index_base_state &state) {
    if (state.base != &state.view)
        return;
    if (state.upvalue && state.view.val != state.upvalue_before) {
        if (state.upvalue->slot)
            *state.upvalue->slot = state.view.val;
        else
            state.upvalue->value = state.view.val;
        jit_free_value(state.upvalue_before);
        state.upvalue_before = nullptr;
        state.view.val = nullptr;
    } else if (state.base_slot_ptr &&
               *state.base_slot_ptr != state.view.val) {
        jit_free_value(*state.base_slot_ptr);
        *state.base_slot_ptr = state.view.val;
        state.view.val = nullptr;
    }
}

static value_t *assign_index_helper(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc, bool duplicate,
    bool exact = false) {
    int line = 0;
    int column = 0;
    bool base_is_const = false;
    unpack_write_loc(packed_loc, line, column, base_is_const);
    jit_set_location(line, column);
    if (!desc || !indices || !value || desc->fields.empty()) {
        jit_free_value(value);
        return nullptr;
    }
    const uint32_t count = static_cast<uint32_t>(desc->fields.size());

    jit_index_base_state state;
    symbol *base =
        jit_resolve_index_base(desc, base_slot, state, base_is_const);
    if (!base) {
        jit_free_indices(indices, count);
        jit_free_value(value);
        return nullptr;
    }

    /*
     * Common case: one non-field write into a dictionary.  The generic path
     * builds argument vectors and re-resolves the container; do the same
     * checks directly.  `assign_dict_index_fast` consumes the key and value,
     * and generated code clears the matching frame slots.
     */
    if (count == 1 && !desc->fields[0] &&
        (desc->slices.empty() || !desc->slices[0]) && !base->is_const &&
        base->val && base->val->type == T_dict &&
        !value_is_readonly(base->val)) {
        return assign_dict_index_fast(base->val, indices[0], value,
                                      duplicate);
    }
    if (count == 1) {
        value_t *result = assign_single_index_symbol(
            base, desc->base_name.c_str(), indices[0], desc->fields[0],
            !desc->slices.empty() && desc->slices[0], value, duplicate,
            exact);
        jit_sync_index_base(state);
        return result;
    }

    std::vector<value_t *> args(indices, indices + count);
    value_t *result =
        assign_index_symbol(base, desc->base_name.c_str(), args,
                            desc->fields, desc->slices, value);
    jit_sync_index_base(state);
    if (!duplicate && result) {
        jit_free_value(result);
        return newnull();
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc) {
    return assign_index_helper(desc, indices, value, base_slot, packed_loc,
                               true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_consumed(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc) {
    return assign_index_helper(desc, indices, value, base_slot, packed_loc,
                               false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_exact(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc) {
    return assign_index_helper(desc, indices, value, base_slot, packed_loc,
                               true, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_consumed_exact(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc) {
    return assign_index_helper(desc, indices, value, base_slot, packed_loc,
                               false, true);
}

static value_t *assign_index_const_helper(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc, bool duplicate, bool exact = false) {
    int line = 0;
    int column = 0;
    bool base_is_const = false;
    unpack_write_loc(packed_loc, line, column, base_is_const);
    jit_set_location(line, column);
    if (!desc || !key || !value || desc->fields.size() != 1) {
        jit_free_value(value);
        return nullptr;
    }
    jit_index_base_state state;
    symbol *base = jit_resolve_index_base(
        desc, base_slot, state, base_is_const,
        cache ? &cache->global_symbol : nullptr,
        cache ? &cache->global_owner : nullptr,
        cache ? &cache->global_generation : nullptr);
    if (!base) {
        jit_free_value(value);
        return nullptr;
    }
    value_t *result = assign_index_const_symbol(
        base, desc->base_name.c_str(), key, desc->fields[0],
        !desc->slices.empty() && desc->slices[0], value, duplicate, cache,
        exact);
    jit_sync_index_base(state);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_const(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc) {
    return assign_index_const_helper(desc, key, value, base_slot, cache,
                                     packed_loc, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_const_consumed(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc) {
    return assign_index_const_helper(desc, key, value, base_slot, cache,
                                     packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_const_exact(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc) {
    return assign_index_const_helper(desc, key, value, base_slot, cache,
                                     packed_loc, true, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_index_const_consumed_exact(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc) {
    return assign_index_const_helper(desc, key, value, base_slot, cache,
                                     packed_loc, false, true);
}

/*
 * Fast continuation for generated-code struct field writes after the inline
 * cache has validated owner/field/payload/value kinds.  It still performs the
 * COW separation and cache refresh so the next generated-code hit stays valid.
 */
static value_t *assign_struct_field_cached_helper(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t packed_loc, bool duplicate) {
    int line = 0;
    int column = 0;
    bool base_is_const = false;
    unpack_write_loc(packed_loc, line, column, base_is_const);
    (void)base_is_const;
    jit_set_location(line, column);
    if (!container || container->type != T_struct || !cache || !value ||
        cache->field_variant != -1 || cache->field < 0) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    struct struct_value_t *sv = (struct struct_value_t *)container;
    if (!sv->def || cache->field_owner != sv->def ||
        (size_t)cache->field >= sv->def->fields.size()) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    ensure_unique_struct(sv);
    if (!sv->payload ||
        (size_t)cache->field >= sv->payload->fields.size()) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    const size_t field = (size_t)cache->field;
    jit_free_value(sv->payload->fields[field]);
    sv->payload->fields[field] = value;
    cache->field_payload = sv->payload.get();
    cache->field_payload_id = sv->payload->id;
    cache->field_slot = &sv->payload->fields[field];
    return duplicate ? jit_dup_int_or_value(value) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t packed_loc) {
    return assign_struct_field_cached_helper(container, cache, value,
                                             packed_loc, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_assign_struct_field_cached_consumed(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t packed_loc) {
    return assign_struct_field_cached_helper(container, cache, value,
                                             packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_index(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, int op, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    bool base_is_const = false;
    unpack_write_loc(packed_loc, line, column, base_is_const);
    jit_set_location(line, column);
    if (!desc || !indices || !value || desc->fields.empty()) {
        jit_free_value(value);
        return nullptr;
    }
    index_diag_locs locs;
    const index_diag_locs *diag_locs = nullptr;
    if (desc->has_read_loc) {
        locs.read_line = desc->read_loc.line;
        locs.read_column = desc->read_loc.column;
        locs.write_line = line;
        locs.write_column = column;
        diag_locs = &locs;
        jit_set_location(locs.read_line, locs.read_column);
    }
    const uint32_t count = static_cast<uint32_t>(desc->fields.size());

    jit_index_base_state state;
    symbol *base =
        jit_resolve_index_base(desc, base_slot, state, base_is_const);
    if (!base) {
        jit_free_indices(indices, count);
        jit_free_value(value);
        return nullptr;
    }

    if (count == 1) {
        value_t *result = compound_single_index_symbol(
            base, desc->base_name.c_str(), op, indices[0], desc->fields[0],
            value, diag_locs);
        jit_sync_index_base(state);
        return result;
    }
    std::vector<value_t *> args(indices, indices + count);
    value_t *result =
        compound_index_symbol(base, desc->base_name.c_str(), op, args,
                              desc->fields, value, diag_locs);
    jit_sync_index_base(state);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_index(
    const ski::bc::IndexDesc *desc, value_t **indices, int delta,
    int prefix, value_t **base_slot, uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    bool base_is_const = false;
    unpack_write_loc(packed_loc, line, column, base_is_const);
    jit_set_location(line, column);
    if (!desc || !indices || desc->fields.empty()) {
        return nullptr;
    }
    const uint32_t count = static_cast<uint32_t>(desc->fields.size());

    jit_index_base_state state;
    symbol *base =
        jit_resolve_index_base(desc, base_slot, state, base_is_const);
    if (!base) {
        jit_free_indices(indices, count);
        return nullptr;
    }

    if (count == 1) {
        value_t *result = increment_single_index_symbol(
            base, desc->base_name.c_str(), delta, prefix != 0, indices[0],
            desc->fields[0]);
        jit_sync_index_base(state);
        return result;
    }
    std::vector<value_t *> args(indices, indices + count);
    value_t *result =
        increment_index_symbol(base, desc->base_name.c_str(), delta,
                               prefix != 0, args, desc->fields);
    jit_sync_index_base(state);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t meta, uint64_t read_loc) {
    int line = 0;
    int column = 0;
    uint16_t flags = 0;
    unpack_index_meta_loc(meta, line, column, flags);
    const int op = static_cast<int>(flags & 0x7fu);
    const bool duplicate = (flags & 0x80u) != 0;
    int read_line = 0;
    int read_column = 0;
    if (read_loc != 0)
        unpack_loc(read_loc, read_line, read_column);
    jit_set_location(line, column);
    if (!container || container->type != T_struct || !cache || !value ||
        cache->field_variant != -1 || cache->field < 0 ||
        cache->field_fast != 1) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    if (value_is_readonly(container)) {
        jit_free_value(value);
        yyerror("cannot modify a read-only %s", typename_of(container));
        return nullptr;
    }
    struct struct_value_t *sv = (struct struct_value_t *)container;
    if (!sv->def || cache->field_owner != sv->def || !sv->payload ||
        (size_t)cache->field >= sv->payload->fields.size() ||
        cache->field_payload != sv->payload.get() ||
        cache->field_payload_id != sv->payload->id ||
        cache->field_slot != &sv->payload->fields[(size_t)cache->field]) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    value_t *old = sv->payload->fields[(size_t)cache->field];
    if (!old || old->type != T_int || value->type != T_int) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    ensure_unique_struct(sv);
    if (!sv->payload ||
        (size_t)cache->field >= sv->payload->fields.size()) {
        jit_free_value(value);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    old = sv->payload->fields[(size_t)cache->field];
    if (read_line > 0)
        jit_set_location(read_line, read_column);
    value_t *result = apply_compound_value(op, old, value);
    jit_free_value(value);
    if (read_line > 0)
        jit_set_location(line, column);
    if (!result)
        return nullptr;
    if (result->type != T_int) {
        jit_free_value(result);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    jit_free_value(old);
    sv->payload->fields[(size_t)cache->field] = result;
    cache->field_payload = sv->payload.get();
    cache->field_payload_id = sv->payload->id;
    cache->field_slot = &sv->payload->fields[(size_t)cache->field];
    return duplicate ? jit_dup_int_or_value(result) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t meta) {
    int line = 0;
    int column = 0;
    uint16_t flags = 0;
    unpack_index_meta_loc(meta, line, column, flags);
    const bool prefix = (flags & 1u) != 0;
    const int delta = (flags & 2u) ? 1 : -1;
    const bool duplicate = (flags & 4u) != 0;
    jit_set_location(line, column);
    if (!container || container->type != T_struct || !cache ||
        cache->field_variant != -1 || cache->field < 0 ||
        cache->field_fast != 1) {
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    if (value_is_readonly(container)) {
        yyerror("cannot modify a read-only %s", typename_of(container));
        return nullptr;
    }
    struct struct_value_t *sv = (struct struct_value_t *)container;
    if (!sv->def || cache->field_owner != sv->def || !sv->payload ||
        (size_t)cache->field >= sv->payload->fields.size() ||
        cache->field_payload != sv->payload.get() ||
        cache->field_payload_id != sv->payload->id ||
        cache->field_slot != &sv->payload->fields[(size_t)cache->field]) {
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    value_t *old = sv->payload->fields[(size_t)cache->field];
    if (!old || old->type != T_int) {
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    ensure_unique_struct(sv);
    if (!sv->payload ||
        (size_t)cache->field >= sv->payload->fields.size()) {
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    old = sv->payload->fields[(size_t)cache->field];
    value_t *newv = apply_increment(old, delta);
    if (!newv)
        return nullptr;
    if (newv->type != T_int) {
        jit_free_value(newv);
        yyerror("invalid struct field assignment");
        return nullptr;
    }
    value_t *ret = duplicate ? jit_dup_int_or_value(prefix ? newv : old) : newnull();
    jit_free_value(old);
    sv->payload->fields[(size_t)cache->field] = newv;
    cache->field_payload = sv->payload.get();
    cache->field_payload_id = sv->payload->id;
    cache->field_slot = &sv->payload->fields[(size_t)cache->field];
    return ret;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_compound_index_const_cached(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t meta) {
    int line = 0;
    int column = 0;
    uint16_t flags = 0;
    unpack_index_meta_loc(meta, line, column, flags);
    jit_set_location(line, column);
    const int op = static_cast<int>(flags & 0x7fu);
    const bool duplicate = (flags & 0x80u) != 0;
    const bool base_is_const = (flags & 0x100u) != 0;
    if (!desc || !key || !value || desc->fields.size() != 1) {
        jit_free_value(value);
        yyerror("invalid bytecode index descriptor");
        return nullptr;
    }
    index_diag_locs locs;
    const index_diag_locs *diag_locs = nullptr;
    if (desc->has_read_loc) {
        locs.read_line = desc->read_loc.line;
        locs.read_column = desc->read_loc.column;
        locs.write_line = line;
        locs.write_column = column;
        diag_locs = &locs;
        jit_set_location(locs.read_line, locs.read_column);
    }
    jit_index_base_state state;
    symbol *base = jit_resolve_index_base(
        desc, base_slot, state, base_is_const,
        cache ? &cache->global_symbol : nullptr,
        cache ? &cache->global_owner : nullptr,
        cache ? &cache->global_generation : nullptr);
    if (!base) {
        jit_free_value(value);
        return nullptr;
    }
    value_t *result = compound_index_const_symbol(
        base, desc->base_name.c_str(), op, key, desc->fields[0], value,
        duplicate, cache, diag_locs);
    jit_sync_index_base(state);
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_incdec_index_const_cached(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t **base_slot,
    ski::bc::IndexWriteCacheEntry *cache, uint64_t meta) {
    int line = 0;
    int column = 0;
    uint16_t flags = 0;
    unpack_index_meta_loc(meta, line, column, flags);
    jit_set_location(line, column);
    const bool prefix = (flags & 1u) != 0;
    const int delta = (flags & 2u) ? 1 : -1;
    const bool duplicate = (flags & 4u) != 0;
    const bool base_is_const = (flags & 8u) != 0;
    if (!desc || !key || desc->fields.size() != 1) {
        yyerror("invalid bytecode index descriptor");
        return nullptr;
    }
    jit_index_base_state state;
    symbol *base = jit_resolve_index_base(
        desc, base_slot, state, base_is_const,
        cache ? &cache->global_symbol : nullptr,
        cache ? &cache->global_owner : nullptr,
        cache ? &cache->global_generation : nullptr);
    if (!base)
        return nullptr;
    value_t *result = increment_index_const_symbol(
        base, desc->base_name.c_str(), delta, prefix, key, desc->fields[0],
        duplicate, cache);
    jit_sync_index_base(state);
    return result;
}

extern "C" SKI_JIT_SYSV void ski_jit_set_call_location(int line,
                                                            int column) {
    jit_set_location(line, column);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke(value_t *callee, value_t **args,
                                     uint32_t argc, int line, int column) {
    jit_set_location(line, column);
    ski::jit::invoke_fn fn = ski::jit::invoke();
    if (!fn) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        jit_free_value(callee);
        yyerror("JIT call target is not installed");
        return nullptr;
    }
    value_t *result = fn(callee, args, argc);
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke_typed(
    value_t *callee, value_t **args, uint32_t argc, int line, int column,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args) {
    jit_set_location(line, column);
    ski::jit::invoke_typed_fn fn = ski::jit::invoke_typed();
    if (!fn) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        jit_free_value(callee);
        yyerror("JIT call target is not installed");
        return nullptr;
    }
    value_t *result = fn(callee, args, argc, type_args);
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke_raw(
    value_t *callee, value_t **args, uint32_t argc, int line, int column) {
    jit_set_location(line, column);
    ski::jit::invoke_fn fn = ski::jit::raw_invoke();
    if (!fn) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        jit_free_value(callee);
        yyerror("JIT raw async call target is not installed");
        return nullptr;
    }
    value_t *result = fn(callee, args, argc);
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke_method_cached(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    ski::jit::invoke_method_cached_fn fn =
        ski::jit::invoke_method_cached();
    if (!fn)
        return ski::jit::method_fallback_marker();
    return fn(receiver, name, args, argc, cache, ts);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke_method_cached_borrowed(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    ski::jit::invoke_method_cached_borrowed_fn fn =
        ski::jit::invoke_method_cached_borrowed();
    if (!fn)
        return ski::jit::method_fallback_marker();
    return fn(receiver, name, args, argc, cache, ts);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_invoke_method(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    int line, int column, uint32_t store_back) {
    jit_set_location(line, column);
    if (receiver && name && argc == 0 && std::strcmp(name, "iter") == 0) {
        int builtin_id = builtin_iter_method_id(receiver);
        if (builtin_id >= 0) {
            value_t *builtin = newbuiltinval(builtin_id);
            std::vector<value_t *> call_args;
            call_args.push_back(receiver);
            value_t *result =
                ski_vm_call_value_args(builtin, std::move(call_args));
            jit_free_value(builtin);
            if (runtime_interrupted()) {
                jit_free_value(result);
                return nullptr;
            }
            return result;
        }
    }
    if (receiver && name && argc == 0 &&
        (std::strcmp(name, "length") == 0 ||
         std::strcmp(name, "size") == 0)) {
        int builtin_id = builtin_length_method_id(receiver);
        /* Primitive scalars have no members; route them through B_len so
         * callers get the canonical diagnostic while user-defined `length`
         * methods keep the field path. */
        if (builtin_id < 0 &&
            (receiver->type == T_int || receiver->type == T_float ||
             receiver->type == T_bool || receiver->type == T_null))
            builtin_id = B_len;
        if (builtin_id >= 0) {
            value_t *builtin = newbuiltinval(builtin_id);
            std::vector<value_t *> call_args;
            call_args.push_back(receiver);
            value_t *result =
                ski_vm_call_value_args(builtin, std::move(call_args));
            jit_free_value(builtin);
            if (runtime_interrupted()) {
                jit_free_value(result);
                return nullptr;
            }
            return result;
        }
    }
    value_t *callee = nullptr;
    bool receiver_owned = false;
    if (receiver && name) {
        const char *private_owner = nullptr;
        if (receiver->type == T_struct) {
            const struct struct_value_t *sv =
                (const struct struct_value_t *)receiver;
            if (sv->def)
                private_owner = sv->def->package.c_str();
        } else if (receiver->type == T_enum) {
            const struct enum_value_t *ev =
                (const struct enum_value_t *)receiver;
            if (ev->def)
                private_owner = ev->def->package.c_str();
        }
        if (private_owner &&
            !private_member_access_allowed(name, private_owner)) {
            yyerror("private member %s", name);
            jit_free_value(receiver);
            for (uint32_t i = 0; i < argc; ++i)
                jit_free_value(args[i]);
            return nullptr;
        }
        if (receiver->type == T_struct) {
            struct struct_value_t *sv = (struct struct_value_t *)receiver;
            if (sv->def) {
                ski::intrusive_ptr<function_def> method =
                    structtype_method(sv->def, name);
                if (method && !structtype_is_constructor(method.get())) {
                    if (structtype_method_self_is_inout(method.get()) &&
                        value_is_readonly(receiver)) {
                        yyerror("cannot call &self method %s on a read-only "
                                "receiver", name);
                        jit_free_value(receiver);
                        for (uint32_t i = 0; i < argc; ++i)
                            jit_free_value(args[i]);
                        return nullptr;
                    }
                    /* A value receiver's &self body needs a caller-owned
                     * token so its Return can publish the final receiver for
                     * the StoreBack that follows this call. */
                    if (store_back &&
                        structtype_method_self_is_inout(method.get()) &&
                        !method->code->suppress_inout_capture &&
                        !is_ref_value(receiver)) {
                        method = ski::make_intrusive<function_def>(*method);
                        method->out_token = inout_token_make(true);
                    }
                    callee = newmethodval(receiver, method);
                }
            }
        } else if (receiver->type == T_enum) {
            struct enum_value_t *ev = (struct enum_value_t *)receiver;
            if (ev->def) {
                ski::intrusive_ptr<function_def> method =
                    structtype_method(ev->def, name);
                if (method && !structtype_is_constructor(method.get())) {
                    if (store_back &&
                        structtype_method_self_is_inout(method.get()) &&
                        !method->code->suppress_inout_capture &&
                        !is_ref_value(receiver)) {
                        method = ski::make_intrusive<function_def>(*method);
                        method->out_token = inout_token_make(true);
                    }
                    callee = newmethodval(receiver, method);
                }
            }
        }
        if (!callee) {
            struct string_value_t key;
            key.type = T_string;
            key.value = const_cast<char *>(name);
            callee = ski_vm_read_member_value(receiver,
                                                (struct value_t *)&key,
                                                true);
            /* Keep the receiver alive until the nested call returns: its JIT
             * slot is still rooted while callee runs. */
            if (callee)
                receiver_owned = true;
        }
    }
    if (!callee) {
        jit_free_value(receiver);
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        return nullptr;
    }
    ski::jit::invoke_fn fn = ski::jit::invoke();
    if (!fn) {
        if (receiver_owned)
            jit_free_value(receiver);
        jit_free_value(callee);
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        yyerror("JIT call target is not installed");
        return nullptr;
    }
    value_t *result = fn(callee, args, argc);
    if (receiver_owned)
        jit_free_value(receiver);
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_list_append_self(
    value_t *callee, value_t *list, value_t **args, uint32_t argc,
    int line, int column) {
    jit_set_location(line, column);
    const bool append_builtin =
        callee && callee->type == T_builtin &&
        ((builtin_value_t *)callee)->functype == B_list_append;
    if (append_builtin && list_grow_append(list, args, argc)) {
        jit_free_value(callee);
        value_t *result = jit_dup_int_or_value(list);
        jit_free_value(list);
        return result;
    }
    std::vector<value_t *> call_args;
    call_args.reserve((size_t)argc + 1);
    call_args.push_back(list);
    for (uint32_t i = 0; i < argc; ++i)
        call_args.push_back(args[i]);
    ski::jit::invoke_fn fn = ski::jit::invoke();
    if (!fn) {
        jit_free_value(callee);
        jit_free_value(list);
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        yyerror("JIT call target is not installed");
        return nullptr;
    }
    value_t *result =
        fn(callee, call_args.data(), (uint32_t)call_args.size());
    if (runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_list_concat_self(
    value_t *left, value_t *right, int line, int column) {
    jit_set_location(line, column);
    if (left && right && left->type == T_list && right->type == T_list &&
        list_grow_concat(left, right)) {
        jit_free_value(right);
        value_t *result = jit_dup_int_or_value(left);
        jit_free_value(left);
        return result;
    }
    value_t *result = ski_vm_apply_binary_value('+', left, right);
    jit_free_value(left);
    jit_free_value(right);
    if (!result || runtime_interrupted()) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_string_append_self(
    value_t *left, value_t *right, int line, int column) {
    jit_set_location(line, column);
    if (!left || !right) {
        jit_free_value(left);
        jit_free_value(right);
        return nullptr;
    }
    if (string_append_in_place(left, right, 1)) {
        jit_free_value(right);
        return left;
    }
    const int errors_before = active_eval_context().runtime_error_count;
    value_t *result = ski_vm_apply_binary_value('+', left, right);
    jit_free_value(left);
    jit_free_value(right);
    if (!result || runtime_interrupted() ||
        active_eval_context().runtime_error_count != errors_before) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

static SKI_JIT_ALWAYS_INLINE bool tiny_scalar_value(const value_t *value) {
    if (!value)
        return false;
    switch (value->type) {
        case T_int:
        case T_float:
        case T_bool:
        case T_string:
        case T_char:
        case T_byte:
        case T_null:
            return true;
        default:
            return false;
    }
}

static SKI_JIT_ALWAYS_INLINE bool tiny_fast_arg_matches(
    uint8_t kind, const value_t *value) {
    if (!value)
        return false;
    switch (kind) {
        case 1: return true;
        case 2: return value->type == T_int;
        case 3: return value->type == T_float;
        case 4: return value->type == T_bool;
        case 5: return value->type == T_string;
        case 6: return value->type == T_char;
        case 7: return value->type == T_byte;
        case 8: return value->type == T_null;
        default: return false;
    }
}

static SKI_JIT_ALWAYS_INLINE bool tiny_return_ok(
    const ski::bc::DirectCallCacheEntry *cache, const value_t *value) {
    if (!value)
        return false;
    if (cache->tiny_return_mode == 1)
        return tiny_scalar_value(value);
    if (cache->tiny_return_mode == 2)
        return value->type == cache->tiny_return_val_type;
    return false;
}

static SKI_JIT_ALWAYS_INLINE value_t *tiny_direct_binary_result(
    const ski::bc::DirectCallCacheEntry *cache, long long a, long long b,
    value_t *reuse_a = nullptr, value_t *reuse_b = nullptr) {
    __int128 computed = 0;
    if (cache->tiny_op == '+')
        computed = (__int128)a + b;
    else if (cache->tiny_op == '-')
        computed = (__int128)a - b;
    else if (cache->tiny_op == '*')
        computed = (__int128)a * b;
    else
        return nullptr;
    if (computed < (__int128)std::numeric_limits<long long>::min() ||
        computed > (__int128)std::numeric_limits<long long>::max())
        return nullptr;
    value_t *candidate = nullptr;
    if (reuse_a && reuse_a->type == T_int &&
        !((const int_value_t *)reuse_a)->interned &&
        tiny_return_ok(cache, reuse_a))
        candidate = reuse_a;
    else if (reuse_b && reuse_b->type == T_int &&
             !((const int_value_t *)reuse_b)->interned &&
             tiny_return_ok(cache, reuse_b))
        candidate = reuse_b;
    if (candidate) {
        ((int_value_t *)candidate)->value = (long long)computed;
        return candidate;
    }
    value_t *result = newintval_fast((long long)computed);
    if (!result)
        return nullptr;
    if (!tiny_return_ok(cache, result)) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

static SKI_JIT_ALWAYS_INLINE value_t *try_tiny_direct_call(
    ski::bc::DirectCallCacheEntry *cache,
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, bool release_callee, bool &handled) {
    handled = false;
    if (!cache || !cache->tiny_kind || !args ||
        !ts || !ts->ctx || ts->tail_call || ts->tail_pending ||
        ts->ctx->vm_call_depth >= ts->max_depth)
        return nullptr;
    if (cache->tiny_kind == 1) {
        if (cache->tiny_a >= argc)
            return nullptr;
        value_t *result = args[cache->tiny_a];
        if (!tiny_return_ok(cache, result))
            return nullptr;
        for (uint32_t i = 0; i < argc; ++i) {
            if (i != cache->tiny_a)
                jit_free_value(args[i]);
        }
        if (release_callee)
            jit_free_value(callee);
        handled = true;
        return result;
    }
    if (cache->tiny_kind == 2) {
        const value_t *constant = cache->tiny_constant.get();
        if (!constant || !tiny_return_ok(cache, constant))
            return nullptr;
        value_t *result = jit_dup_int_or_value(const_cast<value_t *>(constant));
        if (!result)
            return nullptr;
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        if (release_callee)
            jit_free_value(callee);
        handled = true;
        return result;
    }
    if (cache->tiny_kind == 3) {
        if (cache->tiny_a >= argc || cache->tiny_b >= argc)
            return nullptr;
        value_t *left = args[cache->tiny_a];
        value_t *right = args[cache->tiny_b];
        if (!left || !right || left->type != T_int || right->type != T_int)
            return nullptr;
        const long long a = ((const int_value_t *)left)->value;
        const long long b = ((const int_value_t *)right)->value;
        __int128 computed = 0;
        if (cache->tiny_op == '+')
            computed = (__int128)a + b;
        else if (cache->tiny_op == '-')
            computed = (__int128)a - b;
        else if (cache->tiny_op == '*')
            computed = (__int128)a * b;
        else
            return nullptr;
        if (computed < (__int128)std::numeric_limits<long long>::min() ||
            computed > (__int128)std::numeric_limits<long long>::max())
            return nullptr;
        if (!tiny_return_ok(cache, left))
            return nullptr;
        int reuse_arg = -1;
        auto can_reuse = [&](uint32_t index) {
            const value_t *candidate = args[index];
            if (!candidate || candidate->type != T_int ||
                ((const int_value_t *)candidate)->interned)
                return false;
            for (uint32_t i = 0; i < argc; ++i) {
                if (i != index && args[i] == candidate)
                    return false;
            }
            return true;
        };
        if (can_reuse(cache->tiny_a))
            reuse_arg = cache->tiny_a;
        else if (can_reuse(cache->tiny_b))
            reuse_arg = cache->tiny_b;
        value_t *result = nullptr;
        if (reuse_arg >= 0) {
            result = args[(uint32_t)reuse_arg];
            ((int_value_t *)result)->value = (long long)computed;
            ((int_value_t *)result)->interned = false;
        } else {
            result = newintval_fast((long long)computed);
            if (!result)
                return nullptr;
            if (!tiny_return_ok(cache, result)) {
                jit_free_value(result);
                return nullptr;
            }
        }
        for (uint32_t i = 0; i < argc; ++i) {
            if ((int)i != reuse_arg)
                jit_free_value(args[i]);
        }
        if (release_callee)
            jit_free_value(callee);
        handled = true;
        return result;
    }
    if (cache->tiny_kind == 4) {
        if (argc != 1 || cache->tiny_pattern_kind == 0 || !args[0])
            return nullptr;
        value_t *container = args[0];
        long long a = 0;
        long long b = 0;
        if (cache->tiny_pattern_kind == 1) {
            if (container->type != T_list)
                return nullptr;
            struct list_value_t *list = (struct list_value_t *)container;
            if (!list->payload || list->payload->items.size() != 2)
                return nullptr;
            value_t *left = list->payload->items[cache->tiny_a];
            value_t *right = list->payload->items[cache->tiny_b];
            if (!left || !right || left->type != T_int ||
                right->type != T_int)
                return nullptr;
            a = ((const int_value_t *)left)->value;
            b = ((const int_value_t *)right)->value;
        } else {
            if (container->type != T_dict)
                return nullptr;
            struct dict_value_t *dict = (struct dict_value_t *)container;
            if (!dict->payload)
                return nullptr;
            value_t *values[2] = {nullptr, nullptr};
            const char *keys[2] = {cache->tiny_key_a.c_str(),
                                   cache->tiny_key_b.c_str()};
            for (const auto &entry : dict->payload->items) {
                value_t *key = entry.first;
                if (!key || key->type != T_string)
                    continue;
                const char *text =
                    ((const struct string_value_t *)key)->value;
                if (!values[0] &&
                    std::strcmp(text, keys[0]) == 0)
                    values[0] = entry.second;
                else if (!values[1] &&
                         std::strcmp(text, keys[1]) == 0)
                    values[1] = entry.second;
            }
            value_t *left = values[cache->tiny_a];
            value_t *right = values[cache->tiny_b];
            if (!left || !right || left->type != T_int ||
                right->type != T_int)
                return nullptr;
            a = ((const int_value_t *)left)->value;
            b = ((const int_value_t *)right)->value;
        }
        value_t *result = tiny_direct_binary_result(cache, a, b);
        if (!result)
            return nullptr;
        for (uint32_t i = 0; i < argc; ++i)
            jit_free_value(args[i]);
        if (release_callee)
            jit_free_value(callee);
        handled = true;
        return result;
    }
    return nullptr;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_direct_call(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args) {
    if (!callee || !ts)
        return ski::jit::method_fallback_marker();
    ski::bc::DirectCallCacheEntry *cache = ts->pending_direct_cache;
    function_def *def = nullptr;
    void *entry = nullptr;
    bool cache_hit = false;
    if (!type_args && cache && cache->valid && cache->entry &&
        cache->code && cache->arg_simple_ok && cache->arg_count == argc &&
        cache->argc == argc && callee->type == T_func &&
        !ts->tail_call && !ts->tail_pending) {
        struct func_value_t *fn = (struct func_value_t *)callee;
        if (fn->def && fn->def->code &&
            fn->def->code.get() == cache->code) {
            bool args_ok = cache->all_args_any;
            if (!args_ok) {
                args_ok = true;
                for (uint32_t i = 0; i < argc; ++i) {
                    if (i < 64 && ((static_args >> i) & 1ULL) != 0)
                        continue;
                    if (!tiny_fast_arg_matches(cache->arg_kinds[i],
                                               args[i])) {
                        args_ok = false;
                        break;
                    }
                }
            }
            if (args_ok) {
                def = fn->def.get();
                entry = cache->entry;
                cache_hit = true;
            }
        }
    }
    if (!cache_hit) {
        ski::jit::direct_fn fn = ski::jit::direct();
        if (!fn)
            return ski::jit::method_fallback_marker();
        entry = fn(callee, args, argc, ts, &def, static_args);
        if (!entry || !def)
            return ski::jit::method_fallback_marker();
    }
    bool tiny_handled = false;
    if (!type_args && cache && cache->valid && cache->tiny_kind != 0 &&
        def && def->code && cache->code == def->code.get() &&
        cache->argc == argc) {
        value_t *tiny =
            try_tiny_direct_call(cache, callee, args, argc, ts, true,
                                 tiny_handled);
        if (tiny_handled) {
            if (runtime_interrupted()) {
                if (cache_hit)
                    jit_set_location(cache->line, cache->column);
                jit_free_value(tiny);
                return nullptr;
            }
            if (fast_exec_budget_expired()) {
                if (cache_hit)
                    jit_set_location(cache->line, cache->column);
                (void)exec_budget_fail();
                jit_free_value(tiny);
                return nullptr;
            }
            if (ts->ctx &&
                (ts->ctx->control == EVAL_CONTROL_FAIL ||
                 ts->ctx->control == EVAL_CONTROL_RECOVER)) {
                if (cache_hit)
                    jit_set_location(cache->line, cache->column);
                jit_free_value(tiny);
                return nullptr;
            }
            return tiny;
        }
    }
    if (cache_hit) {
        *ts->error_line_slot = cache->line;
        *ts->error_column_slot = cache->column;
    }
    if (type_args)
        ts->pending_type_args = type_args;
    using raw_entry = value_t *(*)(ski::jit::thread_state *, function_def *,
                                   value_t **, uint32_t);
    value_t *result =
        reinterpret_cast<raw_entry>(entry)(ts, def, args, argc);
    jit_free_value(callee);
    if (runtime_interrupted() || fast_exec_budget_fail()) {
        jit_free_value(result);
        return nullptr;
    }
    if (ts->ctx &&
        (ts->ctx->control == EVAL_CONTROL_FAIL ||
         ts->ctx->control == EVAL_CONTROL_RECOVER)) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

/*
 * Fused LoadGlobal + simple-argument CALL.  The callee is borrowed from the
 * global symbol slot: tiny leaf calls consume their arguments and return
 * without ever copying or freeing the function wrapper.  Non-tiny direct JIT
 * entries keep the function_def alive locally for the call; all other callees
 * are duplicated into the generated frame's callee slot for the ordinary
 * generic-call slow path (which then owns both callee and arguments).
 */
static value_t *global_call_slow(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    value_t **callee_out) {
    if (!callee_out || !callee || !ts || !ts->ctx) {
        if (args) {
            for (uint32_t i = 0; i < argc; ++i)
                jit_free_value(args[i]);
        }
        return nullptr;
    }
    ski::bc::DirectCallCacheEntry *cache = ts->pending_direct_cache;
    function_def *def = nullptr;
    void *entry = nullptr;
    bool from_cache = false;
    if (cache && cache->valid && cache->entry && cache->code &&
        cache->arg_simple_ok && cache->arg_count == argc &&
        cache->argc == argc && callee->type == T_func &&
        !ts->tail_call && !ts->tail_pending) {
        struct func_value_t *fn = (struct func_value_t *)callee;
        if (fn->def && fn->def->code &&
            fn->def->code.get() == cache->code) {
            bool args_ok = cache->all_args_any;
            if (!args_ok) {
                args_ok = true;
                for (uint32_t i = 0; i < argc; ++i) {
                    if (i < 64 && ((static_args >> i) & 1ULL) != 0)
                        continue;
                    if (!tiny_fast_arg_matches(cache->arg_kinds[i],
                                               args[i])) {
                        args_ok = false;
                        break;
                    }
                }
            }
            if (args_ok) {
                def = fn->def.get();
                entry = cache->entry;
                from_cache = true;
            }
        }
    }
    if (!from_cache) {
        ski::jit::direct_fn resolver = ski::jit::direct();
        entry = resolver ? resolver(callee, args, argc, ts, &def, static_args)
                         : nullptr;
        if (!entry || !def) {
            value_t *copy = jit_dup_int_or_value(callee);
            if (!copy) {
                for (uint32_t i = 0; i < argc; ++i)
                    jit_free_value(args[i]);
                return nullptr;
            }
            *callee_out = copy;
            return ski::jit::method_fallback_marker();
        }
    }
    if (cache && cache->valid && cache->tiny_kind != 0 && def &&
        def->code && cache->code == def->code.get() &&
        cache->argc == argc) {
        bool tiny_handled = false;
        value_t *tiny = try_tiny_direct_call(
            cache, callee, args, argc, ts, false, tiny_handled);
        if (tiny_handled) {
            if (runtime_interrupted()) {
                if (from_cache) {
                    *ts->error_line_slot = cache->line;
                    *ts->error_column_slot = cache->column;
                }
                jit_free_value(tiny);
                return nullptr;
            }
            if (fast_exec_budget_expired()) {
                if (from_cache) {
                    *ts->error_line_slot = cache->line;
                    *ts->error_column_slot = cache->column;
                }
                (void)exec_budget_fail();
                jit_free_value(tiny);
                return nullptr;
            }
            if (ts->ctx &&
                (ts->ctx->control == EVAL_CONTROL_FAIL ||
                 ts->ctx->control == EVAL_CONTROL_RECOVER)) {
                if (from_cache) {
                    *ts->error_line_slot = cache->line;
                    *ts->error_column_slot = cache->column;
                }
                jit_free_value(tiny);
                return nullptr;
            }
            return tiny;
        }
    }
    if (from_cache) {
        *ts->error_line_slot = cache->line;
        *ts->error_column_slot = cache->column;
    }
    ski::intrusive_ptr<function_def> def_hold;
    if (callee->type == T_func && ts->active_def != def)
        def_hold = ((struct func_value_t *)callee)->def;
    using raw_entry = value_t *(*)(ski::jit::thread_state *, function_def *,
                                   value_t **, uint32_t);
    value_t *result =
        reinterpret_cast<raw_entry>(entry)(ts, def, args, argc);
    if (runtime_interrupted() || fast_exec_budget_fail()) {
        jit_free_value(result);
        return nullptr;
    }
    if (ts->ctx &&
        (ts->ctx->control == EVAL_CONTROL_FAIL ||
         ts->ctx->control == EVAL_CONTROL_RECOVER)) {
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static value_t *global_call_direct_fast(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    value_t **callee_out) {
    if (callee_out && callee && ts && ts->ctx && !ts->tail_call &&
        !ts->tail_pending && callee->type == T_func) {
        ski::bc::DirectCallCacheEntry *cache =
            ts->pending_direct_cache;
        if (cache && cache->valid && cache->entry && cache->code &&
            cache->arg_simple_ok && cache->arg_count == argc &&
            cache->argc == argc && cache->tiny_kind == 0) {
            struct func_value_t *fn = (struct func_value_t *)callee;
            function_def *def = fn->def.get();
            if (def && def->code && def->code.get() == cache->code &&
                ts->active_def == def) {
                bool args_ok = cache->all_args_any;
                if (!args_ok) {
                    args_ok = true;
                    for (uint32_t i = 0; i < argc; ++i) {
                        if (i < 64 &&
                            ((static_args >> i) & 1ULL) != 0)
                            continue;
                        if (!tiny_fast_arg_matches(cache->arg_kinds[i],
                                                   args[i])) {
                            args_ok = false;
                            break;
                        }
                    }
                }
                if (args_ok) {
                    *ts->error_line_slot = cache->line;
                    *ts->error_column_slot = cache->column;
                    using raw_entry = value_t *(*)(
                        ski::jit::thread_state *, function_def *,
                        value_t **, uint32_t);
                    value_t *result = reinterpret_cast<raw_entry>(
                        cache->entry)(ts, def, args, argc);
                    if (runtime_interrupted() || fast_exec_budget_fail()) {
                        jit_free_value(result);
                        return nullptr;
                    }
                    if (ts->ctx->control == EVAL_CONTROL_FAIL ||
                        ts->ctx->control == EVAL_CONTROL_RECOVER) {
                        jit_free_value(result);
                        return nullptr;
                    }
                    return result;
                }
            }
        }
    }
    return global_call_slow(callee, args, argc, ts, static_args,
                            callee_out);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static value_t *tiny_global_call_check(
    value_t *result, ski::bc::DirectCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    if (runtime_interrupted()) {
        jit_set_location(cache->line, cache->column);
        jit_free_value(result);
        return nullptr;
    }
    if (fast_exec_budget_expired()) {
        jit_set_location(cache->line, cache->column);
        (void)exec_budget_fail();
        jit_free_value(result);
        return nullptr;
    }
    if (ts->ctx && (ts->ctx->control == EVAL_CONTROL_FAIL ||
                    ts->ctx->control == EVAL_CONTROL_RECOVER)) {
        jit_set_location(cache->line, cache->column);
        jit_free_value(result);
        return nullptr;
    }
    return result;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static value_t *tiny_global_call_cleanup(
    value_t *result, value_t **args, uint32_t argc, int reuse,
    ski::bc::DirectCallCacheEntry *cache,
    ski::jit::thread_state *ts) {
    for (uint32_t i = 0; i < argc; ++i) {
        if ((int)i == reuse)
            continue;
        value_t *arg = args[i];
        if (!arg)
            continue;
        if (arg->type == T_int &&
            ((const int_value_t *)arg)->interned)
            continue;
        jit_free_value(arg);
    }
    return tiny_global_call_check(result, cache, ts);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static value_t *tiny_global_call_alloc(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    value_t **callee_out, ski::bc::DirectCallCacheEntry *cache,
    long long value) {
    value_t *result = newintval_fast(value);
    if (!result || !tiny_return_ok(cache, result)) {
        jit_free_value(result);
        return global_call_slow(callee, args, argc, ts, static_args,
                                callee_out);
    }
    return tiny_global_call_cleanup(result, args, argc, -1, cache, ts);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_global_call(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    value_t **callee_out) {
    if (callee_out && callee && ts && ts->ctx && args && argc == 2 &&
        !ts->tail_call && !ts->tail_pending) {
        ski::bc::DirectCallCacheEntry *cache =
            ts->pending_direct_cache;
        if (cache && cache->valid && cache->tiny_kind == 3 &&
            cache->entry && cache->code && cache->arg_simple_ok &&
            cache->all_args_any && cache->arg_count == argc &&
            cache->argc == argc && cache->tiny_a < argc &&
            cache->tiny_b < argc && callee->type == T_func) {
            struct func_value_t *fn = (struct func_value_t *)callee;
            if (fn->def && fn->def->code &&
                fn->def->code.get() == cache->code) {
                value_t *left = args[cache->tiny_a];
                value_t *right = args[cache->tiny_b];
                if (left && right && left->type == T_int &&
                    right->type == T_int &&
                    (left != right ||
                     ((const int_value_t *)left)->interned)) {
                    const long long a =
                        ((const int_value_t *)left)->value;
                    const long long b =
                        ((const int_value_t *)right)->value;
                    __int128 computed = 0;
                    bool supported = true;
                    if (cache->tiny_op == '+')
                        computed = (__int128)a + b;
                    else if (cache->tiny_op == '-')
                        computed = (__int128)a - b;
                    else if (cache->tiny_op == '*')
                        computed = (__int128)a * b;
                    else
                        supported = false;
                    if (supported &&
                        computed >=
                            (__int128)std::numeric_limits<long long>::min() &&
                        computed <=
                            (__int128)std::numeric_limits<long long>::max()) {
                        const long long value = (long long)computed;
                        int reuse = -1;
                        if (left != right &&
                            !((const int_value_t *)left)->interned) {
                            reuse = cache->tiny_a;
                            ((int_value_t *)left)->value = value;
                        } else if (left != right &&
                                   !((const int_value_t *)right)
                                        ->interned) {
                            reuse = cache->tiny_b;
                            ((int_value_t *)right)->value = value;
                        }
                        if (reuse < 0) {
                            return tiny_global_call_alloc(
                                callee, args, argc, ts, static_args,
                                callee_out, cache, value);
                        }
                        value_t *result = args[(uint32_t)reuse];
                        bool needs_cleanup = false;
                        for (uint32_t i = 0; i < argc; ++i) {
                            if ((int)i == reuse)
                                continue;
                            value_t *arg = args[i];
                            if (!arg)
                                continue;
                            if (arg->type == T_int &&
                                ((const int_value_t *)arg)->interned)
                                continue;
                            needs_cleanup = true;
                            break;
                        }
                        if (needs_cleanup) {
                            return tiny_global_call_cleanup(
                                result, args, argc, reuse, cache, ts);
                        }
                        if (runtime_interrupted() ||
                            !g_exec_budget_initialized ||
                            g_exec_deadline_ms != 0 ||
                            (ts->ctx->control == EVAL_CONTROL_FAIL ||
                             ts->ctx->control == EVAL_CONTROL_RECOVER)) {
                            return tiny_global_call_check(
                                result, cache, ts);
                        }
                        return result;
                    }
                }
            }
        }
    }
    return global_call_direct_fast(callee, args, argc, ts, static_args,
                                   callee_out);
}

/*
 * Fused literal construction plus CALL for a one-argument call site whose
 * argument is an immediately preceding list/dict literal.  The fast path
 * consumes the raw literal items directly when the tiny pattern direct-call
 * plan is warm and the operands are matching ints; all other cases materialize
 * the literal and fall through to the ordinary direct/generic call path.
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static bool match_tiny_dict_values(
    ski::bc::DirectCallCacheEntry *cache, value_t **items,
    bool borrowed_dict_keys, value_t *&v0, value_t *&v1) {
    const char *keys[2] = {cache->tiny_key_a.c_str(),
                           cache->tiny_key_b.c_str()};
    int item0_slot = -1;
    for (uint32_t i = 0; i < 2; ++i) {
        value_t *key = items[(size_t)i * 2];
        value_t *value = items[(size_t)i * 2 + 1];
        if (!key || key->type != T_string || !value)
            return false;
        const char *text = ((const struct string_value_t *)key)->value;
        auto key_matches = [&](const char *wanted) {
            size_t j = 0;
            while (wanted[j] != '\0') {
                if (text[j] != wanted[j])
                    return false;
                ++j;
            }
            return text[j] == '\0';
        };
        if (key_matches(keys[0])) {
            if (v0)
                return false;
            v0 = value;
            if (i == 0)
                item0_slot = 0;
        } else if (key_matches(keys[1])) {
            if (v1)
                return false;
            v1 = value;
            if (i == 0)
                item0_slot = 1;
        } else {
            return false;
        }
    }
    if (borrowed_dict_keys && item0_slot >= 0)
        cache->tiny_literal_order = item0_slot == 0 ? 1 : 2;
    return true;
}

static SKI_JIT_ALWAYS_INLINE value_t *literal_call_tiny(
    value_t *callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, int call_line, int call_column,
    bool release_callee, bool &handled) {
    handled = false;
    const bool borrowed_dict_keys =
        (count_flags & 0x80000000u) != 0;
    const uint32_t layout_flags =
        count_flags & ~0x80000000u;
    const uint32_t count = layout_flags >> 2;
    const bool is_dict = (layout_flags & 2u) != 0;
    const bool frozen = (layout_flags & 1u) != 0;
    if (callee && callee->type == T_func && ts && ts->ctx &&
        !ts->tail_call && !ts->tail_pending &&
        ts->ctx->vm_call_depth < ts->max_depth) {
        struct func_value_t *fn = (struct func_value_t *)callee;
        ski::bc::DirectCallCacheEntry *cache = ts->pending_direct_cache;
        if (fn->def && fn->def->code && cache && cache->valid &&
            cache->pattern_frame && cache->tiny_kind == 4 &&
            cache->all_args_any && cache->argc == 1 &&
            cache->code == fn->def->code.get() && count == 2 &&
            !frozen) {
            long long a = 0;
            long long b = 0;
            value_t *reuse_a = nullptr;
            value_t *reuse_b = nullptr;
            bool operands_ok = false;
            if (!is_dict && cache->tiny_pattern_kind == 1) {
                value_t *left = items[0];
                value_t *right = items[1];
                if (left && right && left->type == T_int &&
                    right->type == T_int) {
                    value_t *va =
                        cache->tiny_a == 0 ? left : right;
                    value_t *vb =
                        cache->tiny_b == 0 ? left : right;
                    a = ((const int_value_t *)va)->value;
                    b = ((const int_value_t *)vb)->value;
                    reuse_a = va;
                    reuse_b = vb;
                    operands_ok = true;
                }
            } else if (is_dict && cache->tiny_pattern_kind == 2) {
                value_t *v0 = nullptr;
                value_t *v1 = nullptr;
                bool valid = true;
                if (borrowed_dict_keys && cache->tiny_literal_order != 0) {
                    if (cache->tiny_literal_order == 1) {
                        v0 = items[1];
                        v1 = items[3];
                    } else {
                        v0 = items[3];
                        v1 = items[1];
                    }
                } else {
                    valid = match_tiny_dict_values(
                        cache, items, borrowed_dict_keys, v0, v1);
                }
                if (valid && v0 && v1 && v0->type == T_int &&
                    v1->type == T_int) {
                    value_t *va =
                        cache->tiny_a == 0 ? v0 : v1;
                    value_t *vb =
                        cache->tiny_b == 0 ? v0 : v1;
                    a = ((const int_value_t *)va)->value;
                    b = ((const int_value_t *)vb)->value;
                    reuse_a = va;
                    reuse_b = vb;
                    operands_ok = true;
                }
            }
            if (operands_ok) {
                value_t *result = tiny_direct_binary_result(
                    cache, a, b, reuse_a, reuse_b);
                if (result) {
                    const uint32_t raw_count = is_dict ? 4 : 2;
                    if (is_dict && borrowed_dict_keys) {
                        items[0] = nullptr;
                        items[2] = nullptr;
                        for (uint32_t i = 1; i < 4; i += 2) {
                            value_t *value = items[i];
                            items[i] = nullptr;
                            if (!value || value == result)
                                continue;
                            if (value->type == T_int &&
                                ((const int_value_t *)value)->interned)
                                continue;
                            jit_free_value(value);
                        }
                    } else {
                        for (uint32_t i = 0; i < raw_count; ++i) {
                            value_t *value = items[i];
                            items[i] = nullptr;
                            if (value == result)
                                continue;
                            if (value && value->type == T_int &&
                                ((const int_value_t *)value)->interned)
                                continue;
                            jit_free_value(value);
                        }
                    }
                    if (release_callee)
                        jit_free_value(callee);
                    handled = true;
                    if (runtime_interrupted()) {
                        jit_set_location(call_line, call_column);
                        jit_free_value(result);
                        return nullptr;
                    }
                    if (fast_exec_budget_expired()) {
                        jit_set_location(call_line, call_column);
                        (void)exec_budget_fail();
                        jit_free_value(result);
                        return nullptr;
                    }
                    if (ts->ctx &&
                        (ts->ctx->control == EVAL_CONTROL_FAIL ||
                         ts->ctx->control == EVAL_CONTROL_RECOVER)) {
                        jit_set_location(call_line, call_column);
                        jit_free_value(result);
                        return nullptr;
                    }
                    return result;
                }
            }
        }
    }
    return nullptr;
}

static value_t *literal_call_slow(
    value_t *callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, int literal_line, int literal_column,
    int call_line, int call_column) {
    const bool borrowed_dict_keys =
        (count_flags & 0x80000000u) != 0;
    const uint32_t layout_flags =
        count_flags & ~0x80000000u;
    const uint32_t count = layout_flags >> 2;
    const bool is_dict = (layout_flags & 2u) != 0;
    const bool frozen = (layout_flags & 1u) != 0;
    jit_set_location(literal_line, literal_column);
    value_t *container =
        is_dict ? ski_jit_new_dict(items, count, literal_line, literal_column)
                : ski_jit_new_list(items, count, frozen ? 1u : 0u,
                                   literal_line, literal_column);
    if (!container) {
        jit_free_value(callee);
        return nullptr;
    }
    value_t *arg = container;
    value_t *result = ski_jit_direct_call(callee, &arg, 1, ts, 0, nullptr);
    if (result == ski::jit::method_fallback_marker()) {
        result = ski_jit_invoke(callee, &arg, 1, call_line, call_column);
        if (result && ski_jit_control_needs_unwind(ts)) {
            jit_free_value(result);
            return nullptr;
        }
        return result;
    }
    return result;
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_literal_call(
    value_t *callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, uint64_t literal_loc, uint64_t call_loc) {
    int literal_line = 0;
    int literal_column = 0;
    int call_line = 0;
    int call_column = 0;
    unpack_loc(literal_loc, literal_line, literal_column);
    unpack_loc(call_loc, call_line, call_column);
    bool handled = false;
    value_t *result = literal_call_tiny(
        callee, items, count_flags, ts, call_line, call_column, true,
        handled);
    if (handled)
        return result;
    return literal_call_slow(callee, items, count_flags, ts, literal_line,
                             literal_column, call_line, call_column);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_global_literal_call(
    value_t *borrowed_callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, uint64_t literal_loc, uint64_t call_loc) {
    int literal_line = 0;
    int literal_column = 0;
    int call_line = 0;
    int call_column = 0;
    unpack_loc(literal_loc, literal_line, literal_column);
    unpack_loc(call_loc, call_line, call_column);
    bool handled = false;
    value_t *result = literal_call_tiny(
        borrowed_callee, items, count_flags, ts, call_line, call_column,
        false, handled);
    if (handled)
        return result;
    value_t *owned = jit_dup_int_or_value(borrowed_callee);
    const bool borrowed_dict_keys =
        (count_flags & 0x80000000u) != 0;
    const uint32_t layout_flags =
        count_flags & ~0x80000000u;
    const uint32_t count = layout_flags >> 2;
    const uint32_t raw_count =
        (layout_flags & 2u) ? count * 2 : count;
    if (!owned) {
        for (uint32_t i = 0; i < raw_count; ++i)
            jit_free_value(items[i]);
        return nullptr;
    }
    if (borrowed_dict_keys && (layout_flags & 2u) != 0) {
        for (uint32_t i = 0; i < raw_count; i += 2) {
            value_t *copy = jit_dup_int_or_value(items[i]);
            if (!copy) {
                for (uint32_t j = 0; j < raw_count; ++j) {
                    value_t *value = items[j];
                    items[j] = nullptr;
                    if (j >= i && (j % 2u) == 0)
                        continue;
                    jit_free_value(value);
                }
                jit_free_value(owned);
                return nullptr;
            }
            items[i] = copy;
        }
    }
    return literal_call_slow(owned, items, layout_flags, ts, literal_line,
                             literal_column, call_line, call_column);
}

static SKI_JIT_ALWAYS_INLINE void jit_thaw_parameter(value_t *value) {
    if (!value || value->type == T_int)
        return;
    constexpr unsigned kThawMask =
        (1u << T_list) | (1u << T_dict) | (1u << T_struct) |
        (1u << T_bytes) | (1u << T_tensor);
    const unsigned type = static_cast<unsigned>(value->type);
    if (type >= 32u || (kThawMask & (1u << type)) == 0)
        return;
    switch (value->type) {
        case T_list:
            ((list_value_t *)value)->readonly = false;
            break;
        case T_dict:
            ((dict_value_t *)value)->readonly = false;
            break;
        case T_struct:
            ((struct_value_t *)value)->readonly = false;
            break;
        case T_bytes:
            ((bytes_value_t *)value)->readonly = false;
            break;
        case T_tensor:
            ((tensor_value_t *)value)->readonly = false;
            break;
        default:
            break;
    }
}

static SKI_JIT_ALWAYS_INLINE void jit_enter_diag_frame(
    ski::jit::thread_state *ts, const function_code *code,
    const char *name, bool debug_enabled) {
    diag_runtime_state &diag = *ts->diag_hot;
    const bool push = diag.call_stack.size() < 64;
    const std::string *caller_source = nullptr;
    if (push) {
        if (!diag.interned_current_source_valid) {
            diag.interned_current_source =
                diag_intern_source(diag.source_name);
            diag.interned_current_source_valid = true;
        }
        caller_source = diag.interned_current_source;
    }
    if (code) {
        if (!code->package.empty() &&
            &code->package != diag.cached_jit_package_ptr) {
            if (code->package != diag.package_name) {
                ts->saved_package = diag.package_name;
                ts->saved_package_valid = true;
                diag.package_name = code->package;
            }
            diag.cached_jit_package_ptr = &code->package;
        }
        if (!code->source.empty() &&
            &code->source != diag.cached_jit_source_ptr) {
            if (code->source != diag.source_name) {
                ts->saved_source = diag.source_name;
                ts->saved_source_valid = true;
                diag.source_name = code->source;
                diag.interned_current_source_valid = false;
            }
            diag.cached_jit_source_ptr = &code->source;
        }
    }
    int line = *ts->error_line_slot;
    int column = *ts->error_column_slot;
    if (code) {
        if (line <= 0)
            line = code->def_line;
        if (column <= 0)
            column = code->def_column;
    }
    if (!push)
        return;
    if (debug_enabled) {
        std::fprintf(stderr, "[jit] enter %s depth=%d\n",
                     name ? name : "<anonymous>",
                     static_cast<int>(diag.call_stack.size()));
    }
    diag_call_frame frame;
    frame.name = name ? name : "<anonymous>";
    frame.source = caller_source;
    frame.line = line;
    frame.column = column;
    diag.call_stack.push_back_inline(frame);
    ts->diag_pushed = true;
}
static SKI_JIT_ALWAYS_INLINE bool thaw_enter_args(function_def *def,
                                                  value_t **args,
                                                  uint32_t argc) {
    if (!def || !def->code || !args)
        return true;
    if (!def->code->is_method) {
        for (uint32_t i = 0; i < argc; ++i)
            jit_thaw_parameter(args[i]);
        return true;
    }
    int index = 0;
    for (struct symlist *sl = def->code->sl;
         sl && index < (int)argc; sl = sl->next, ++index) {
        value_t *value = args[(size_t)index];
        if (!value)
            continue;
        if (index == 0) {
            if (sl->inout_receiver) {
                if (value_is_readonly(value)) {
                    yyerror("cannot call &self method on a read-only receiver");
                    return false;
                }
                jit_thaw_parameter(value);
            }
        } else {
            jit_thaw_parameter(value);
        }
    }
    return true;
}

template <bool SimpleFrame>
static int enter_impl(ski::jit::thread_state *ts, function_def *def,
                      value_t **args, uint32_t argc, int64_t *type_env_mark) {
    if (!ts || !ts->ctx)
        return 0;
    const function_code *code =
        (def && def->code) ? def->code.get() : nullptr;
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *pending_type_args = nullptr;
    if constexpr (!SimpleFrame)
        pending_type_args = ts->pending_type_args;
    ts->pending_type_args = nullptr;
    eval_context &context = *ts->ctx;
    ts->tail_pending = false;
    if (!thaw_enter_args(def, args, argc))
        return 0;
    if (!ts->tail_call && context.vm_call_depth >= ts->max_depth) {
        yyerror("maximum recursion depth (%d) exceeded", ts->max_depth);
        return 0;
    }
    if constexpr (!SimpleFrame) {
        if (type_env_mark) {
            *type_env_mark = (int64_t)type_env_depth();
            type_env_push(
                def && def->code && def->code->is_method && argc > 0
                    ? args[0]
                    : nullptr,
                def && def->code ? def->code.get() : nullptr,
                pending_type_args, def ? &def->type_env : nullptr);
        }
    }

    static const bool debug_enabled =
        read_bool_env("SKI_JIT_DEBUG", false);
    if constexpr (SimpleFrame) {
        diag_runtime_state *diag = ts->diag_hot;
        const bool fast_recursive =
            code && def && ts->simple_fast_eligible &&
            ts->active_def == def && ts->active_simple_code == code &&
            !ts->tail_call &&
            diag && diag->call_stack.size() < 64 &&
            diag->interned_current_source_valid;
        if (fast_recursive) {
            ++ts->fast_recursion_depth;
            ++context.vm_call_depth;
            ts->depth_counted = true;
            if (ts->scalar_tail_shared_diag) {
                ts->scalar_tail_shared_diag = false;
                ts->diag_pushed = true;
                return 1;
            }
            const char *name =
                !code->name.empty() ? code->name.c_str()
                                    : "<anonymous>";
            int line = *ts->error_line_slot;
            int column = *ts->error_column_slot;
            if (line <= 0)
                line = code->def_line;
            if (column <= 0)
                column = code->def_column;
            diag_call_frame frame;
            frame.name = name;
            frame.source = diag->interned_current_source;
            frame.line = line;
            frame.column = column;
            diag->call_stack.push_back_inline(frame);
            return 1;
        }
    }

    /*
     * Direct JIT-to-JIT calls reuse the caller's thread_state.  Save the
     * caller's per-call fields so nested enters/leaves form a proper stack.
     */
    ts->saves.emplace_back();
    ski::jit::thread_state::call_save &saved = ts->saves.back();
    saved.fast_recursion_depth = ts->fast_recursion_depth;
    saved.active_simple_code = ts->active_simple_code;
    saved.active_def = ts->active_def;
    saved.simple_fast_eligible = ts->simple_fast_eligible;
    ts->active_simple_code = SimpleFrame ? code : nullptr;
    ts->active_def = def;
    ts->simple_fast_eligible = false;
    saved.saved_handler_depth = ts->saved_handler_depth;
    saved.handler_body_depth = ts->handler_body_depth;
    saved.scope_mark = ts->scope_mark;
    saved.frame_scope_mark = ts->frame_scope_mark;
    saved.frame_defer_mark = ts->frame_defer_mark;
    saved.entered = ts->entered;
    saved.depth_counted = ts->depth_counted;
    saved.diag_pushed = ts->diag_pushed;
    saved.tail_call = ts->tail_call;
    saved.top_level = ts->top_level;
    saved.package_valid = ts->saved_package_valid;
    if (saved.package_valid) {
        ts->package_restore_stack.push_back(std::move(ts->saved_package));
        ts->saved_package.clear();
    }
    saved.source_valid = ts->saved_source_valid;
    if (saved.source_valid) {
        ts->source_restore_stack.push_back(std::move(ts->saved_source));
        ts->saved_source.clear();
    }
    saved.private_package = *ts->private_package_slot;
    saved.frame_handler_mark = ts->frame_handler_mark;

    *ts->private_package_slot =
        def && def->code ? &def->code->package : nullptr;
    if (def)
        ts->top_level = false;

    ts->saved_handler_depth = context.handler_depth;
    ts->handler_body_depth = 0;
    ts->scope_mark = context.scopes.restore_stack.size();
    /* Updated by the prologue when the frame pushes its own scope. */
    ts->frame_scope_mark = ts->scope_mark;
    ts->frame_defer_mark = ts->defer_scopes.size();
    ts->saved_package_valid = false;
    ts->saved_source_valid = false;
    ts->entered = true;
    if (!ts->tail_call) {
        ++context.vm_call_depth;
        ts->depth_counted = true;
    } else {
        ts->depth_counted = false;
    }
    context.handler_depth = 0;

    if (ts->scalar_tail_shared_diag) {
        ts->scalar_tail_shared_diag = false;
        ts->diag_pushed = true;
    } else if (!ts->top_level) {
        const char *name = "<anonymous>";
        if (code && !code->name.empty())
            name = code->name.c_str();
        jit_enter_diag_frame(ts, code, name, debug_enabled);
    }
    if constexpr (SimpleFrame) {
        diag_runtime_state *diag = ts->diag_hot;
        ts->simple_fast_eligible =
            code && def && ts->entered && ts->depth_counted &&
            !ts->top_level && ts->diag_pushed &&
            !ts->saved_package_valid && !ts->saved_source_valid &&
            ts->handler_body_depth == 0 && context.handler_depth == 0 &&
            ts->saved_handler_depth == 0 &&
            ts->scope_mark == context.scopes.restore_stack.size() &&
            ts->frame_scope_mark == ts->scope_mark &&
            ts->frame_defer_mark == ts->defer_scopes.size() &&
            diag && diag->call_stack.size() < 64 &&
            diag->interned_current_source_valid && !debug_enabled;
    }
    return 1;
}

extern "C" SKI_JIT_SYSV int ski_jit_enter(ski::jit::thread_state *ts,
                               function_def *def, value_t **args,
                               uint32_t argc, int64_t *type_env_mark) {
    return enter_impl<false>(ts, def, args, argc, type_env_mark);
}

static int enter_frame_finish_roots(ski::jit::thread_state *ts,
                                    value_t **values, uint32_t count) {
    if (!ts || !ts->ctx || !values)
        return 0;
    if (count == 0) {
        ts->frame_root_mark = static_cast<size_t>(-1);
        return 1;
    }
    const size_t mark = jit_gc_roots_push_array(
        ts->ctx->scopes, values, static_cast<size_t>(count));
    if (ts->gc_stress && g_package_loading == 0)
        collect_cycles(ts->ctx->scopes);
    ts->frame_root_mark = mark;
    return 1;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static int ski_jit_enter_frame_slow(
    ski::jit::thread_state *ts, function_def *def, value_t **args,
    uint32_t argc, value_t **values, uint32_t count) {
    if (!enter_impl<true>(ts, def, args, argc, nullptr))
        return 0;
    return enter_frame_finish_roots(ts, values, count);
}

extern "C" SKI_JIT_SYSV int ski_jit_enter_frame(
    ski::jit::thread_state *ts, function_def *def, value_t **args,
    uint32_t argc, value_t **values, uint32_t count) {
    if (ts && ts->ctx && values && def && def->code) {
        const function_code *code = def->code.get();
        eval_context &context = *ts->ctx;
        ts->pending_type_args = nullptr;
        ts->tail_pending = false;
        if (!thaw_enter_args(def, args, argc))
            return 0;
        diag_runtime_state *diag = ts->diag_hot;
        if (!ts->tail_call && context.vm_call_depth < ts->max_depth &&
            ts->simple_fast_eligible &&
            ts->active_def == def && ts->active_simple_code == code &&
            diag && diag->call_stack.size() < 64 &&
            diag->interned_current_source_valid) {
            ++ts->fast_recursion_depth;
            ++context.vm_call_depth;
            ts->depth_counted = true;
            if (ts->scalar_tail_shared_diag) {
                ts->scalar_tail_shared_diag = false;
                ts->diag_pushed = true;
                return enter_frame_finish_roots(ts, values, count);
            }
            const char *name =
                !code->name.empty() ? code->name.c_str()
                                    : "<anonymous>";
            int line = *ts->error_line_slot;
            int column = *ts->error_column_slot;
            if (line <= 0)
                line = code->def_line;
            if (column <= 0)
                column = code->def_column;
            diag_call_frame frame;
            frame.name = name;
            frame.source = diag->interned_current_source;
            frame.line = line;
            frame.column = column;
            diag->call_stack.push_back_inline(frame);
            return enter_frame_finish_roots(ts, values, count);
        }
    }
    return ski_jit_enter_frame_slow(ts, def, args, argc, values, count);
}

extern "C" SKI_JIT_SYSV void ski_jit_type_env_restore(int64_t mark) {
    if (mark < 0)
        return;
    type_env_truncate((std::size_t)mark);
}

/* Validate a frame's result against the declared return type while the
 * frame's type environment is still installed.  Mirrors the checks the VM
 * bridge applies after a top-level JIT call. */
extern "C" SKI_JIT_SYSV void ski_jit_coerce_return(function_def *def,
                                                  value_t **result) {
    if (!def || !def->code || !result || !*result)
        return;
    const std::shared_ptr<const struct type_constraint> &ret =
        def->code->ret_type;
    if (!ret)
        return;
    value_t *value = coerce_return_value(ret.get(), *result);
    if (!value) {
        *result = nullptr;
        return;
    }
    *result = value;
}

extern "C" SKI_JIT_SYSV void ski_jit_leave(ski::jit::thread_state *ts) {
    if (!ts || !ts->entered || !ts->ctx)
        return;
    eval_context &context = *ts->ctx;
    const uint32_t base_fast_depth =
        ts->saves.empty() ? 0
                          : ts->saves.back().fast_recursion_depth;
    if (ts->fast_recursion_depth > base_fast_depth) {
        if (!ts->simple_fast_eligible) {
            while (context.scopes.restore_stack.size() > ts->scope_mark)
                ski_vm_eval_popscope();
        }
        context.handler_depth = ts->saved_handler_depth;
        if (ts->depth_counted && context.vm_call_depth > 0)
            --context.vm_call_depth;
        bool scalar_tail_handoff = false;
        if (ts->diag_pushed && ts->diag_hot) {
            if (ts->tail_pending)
                ++ts->retained_diag_frames;
            else if (ts->scalar_tail.pending)
                scalar_tail_handoff = true;
            else
                ts->diag_hot->call_stack.pop_back_inline();
        }
        --ts->fast_recursion_depth;
        if (scalar_tail_handoff)
            ts->scalar_tail_shared_diag = true;
        return;
    }
    const bool scalar_tail_pending = ts->scalar_tail.pending;
    while (context.scopes.restore_stack.size() > ts->scope_mark)
        ski_vm_eval_popscope();
    context.handler_depth = ts->saved_handler_depth;
    if (!ts->tail_pending && !scalar_tail_pending) {
        diag_runtime_state &diag = *ts->diag_hot;
        if (ts->saved_package_valid) {
            diag.package_name = ts->saved_package;
            diag.cached_jit_package_ptr = nullptr;
        }
        if (ts->saved_source_valid) {
            diag.source_name = ts->saved_source;
            diag.interned_current_source_valid = false;
            diag.cached_jit_source_ptr = nullptr;
        }
    }
    if (ts->depth_counted && context.vm_call_depth > 0)
        --context.vm_call_depth;
    bool scalar_tail_handoff = false;
    if (!ts->top_level && ts->diag_pushed) {
        static const bool debug_enabled =
            read_bool_env("SKI_JIT_DEBUG", false);
        diag_runtime_state &diag = *ts->diag_hot;
        if (debug_enabled)
            std::fprintf(stderr, "[jit] leave depth=%d tail=%d\n",
                         static_cast<int>(diag.call_stack.size()),
                         ts->tail_pending ? 1 : 0);
        if (ts->tail_pending)
            ++ts->retained_diag_frames;
        else if (scalar_tail_pending)
            scalar_tail_handoff = true;
        else if (!diag.call_stack.empty())
            diag.call_stack.pop_back();
    }

    if (!ts->saves.empty()) {
        const ski::jit::thread_state::call_save &saved =
            ts->saves.back();
        ts->saved_handler_depth = saved.saved_handler_depth;
        ts->handler_body_depth = saved.handler_body_depth;
        ts->frame_handler_mark = saved.frame_handler_mark;
        ts->scope_mark = saved.scope_mark;
        ts->frame_scope_mark = saved.frame_scope_mark;
        ts->frame_defer_mark = saved.frame_defer_mark;
        ts->saved_package_valid = saved.package_valid;
        if (saved.package_valid) {
            ts->saved_package =
                std::move(ts->package_restore_stack.back());
            ts->package_restore_stack.pop_back();
        }
        ts->saved_source_valid = saved.source_valid;
        if (saved.source_valid) {
            ts->saved_source =
                std::move(ts->source_restore_stack.back());
            ts->source_restore_stack.pop_back();
        }
        ts->entered = saved.entered;
        ts->depth_counted = saved.depth_counted;
        ts->diag_pushed = saved.diag_pushed;
        ts->tail_call = saved.tail_call;
        ts->top_level = saved.top_level;
        *ts->private_package_slot = saved.private_package;
        ts->active_simple_code = saved.active_simple_code;
        ts->active_def = saved.active_def;
        ts->simple_fast_eligible = saved.simple_fast_eligible;
        ts->saves.pop_back();
    } else {
        ts->simple_fast_eligible = false;
        ts->diag_pushed = false;
        ts->entered = false;
        ts->top_level = false;
        ts->handler_body_depth = 0;
        ts->saved_package_valid = false;
        ts->saved_source_valid = false;
    }
    if (scalar_tail_handoff)
        ts->scalar_tail_shared_diag = true;
}

static void free_frame_values(value_t **values, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        value_t *value = values[i];
        if (!value)
            continue;
        if (value->type == T_int) {
            struct int_value_t *integer = (struct int_value_t *)value;
            if (integer->interned)
                continue;
            freeintval_fast(integer);
            continue;
        } else if (value->type == T_bool || value->type == T_null) {
            continue;
        }
        jit_free_value(value);
    }
}

extern "C" SKI_JIT_SYSV void ski_jit_cleanup(ski::jit::thread_state *ts,
                                  value_t **values, uint32_t count) {
    free_frame_values(values, count);
    ski_jit_leave(ts);
}

extern "C" SKI_JIT_SYSV void ski_jit_finish_frame(
    ski::jit::thread_state *ts, value_t **values, uint32_t count,
    size_t root_mark) {
    if (ts && ts->ctx && root_mark != static_cast<size_t>(-1)) {
        auto &roots = ts->ctx->scopes.gc_roots;
        if (root_mark + 1 == roots.size())
            roots.pop_back();
        else
            jit_gc_roots_pop(ts->ctx->scopes, root_mark);
    }
    free_frame_values(values, count);
    ski_jit_leave(ts);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_define_slot_exact(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest,
    int line, int column) {
    jit_set_location(line, column);
    if (!desc || !dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    value = coerce_store_exact(value);
    if (!value)
        return nullptr;
    if (desc->is_const)
        value_mark_readonly(value);
    jit_free_value(*dest);
    *dest = value;
    return newnull();
}

static value_t *store_slot_exact_impl(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest,
    int line, int column, bool duplicate) {
    jit_set_location(line, column);
    if (!desc || !dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode slot");
        return nullptr;
    }
    string_refresh_cache(*dest, value);
    if (desc->is_const) {
        yyerror("cannot assign to constant %s", desc->name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    value = coerce_store_exact(value);
    if (!value)
        return nullptr;
    jit_free_value(*dest);
    *dest = value;
    return duplicate ? jit_dup_int_or_value(value) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_slot_exact(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest,
    int line, int column) {
    return store_slot_exact_impl(desc, value, dest, line, column, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_slot_exact_consumed(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest,
    int line, int column) {
    return store_slot_exact_impl(desc, value, dest, line, column, false);
}

static value_t *store_param_exact_impl(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc, bool duplicate) {
    (void)ir;
    (void)index;
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!dest || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode parameter slot");
        return nullptr;
    }
    if (is_const) {
        yyerror("cannot assign to constant self");
        jit_free_value(value);
        return nullptr;
    }
    string_refresh_cache(*dest, value);
    value = coerce_store_exact(value);
    if (!value)
        return nullptr;
    jit_free_value(*dest);
    *dest = value;
    return duplicate ? jit_dup_int_or_value(value) : newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_param_exact(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc) {
    return store_param_exact_impl(ir, index, dest, value, is_const,
                                  packed_loc, true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_param_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc) {
    return store_param_exact_impl(ir, index, dest, value, is_const,
                                  packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_define_name_exact(
    const ski::bc::BytecodeIr *ir, uint32_t decl_index, value_t *value,
    uint64_t packed_loc) {
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    jit_set_location(line, column);
    if (!ir || decl_index >= ir->decls.size() || !value) {
        jit_free_value(value);
        yyerror("invalid bytecode declaration");
        return nullptr;
    }
    const ski::bc::DeclDesc &decl = ir->decls[decl_index];
    if (isrepeated(decl.name.c_str())) {
        yyerror("symbol repeated %s", decl.name.c_str());
        jit_free_value(value);
        return nullptr;
    }
    value = coerce_store_exact(value);
    if (!value)
        return nullptr;
    if (decl.is_const)
        value_mark_readonly(value);
    symbol *sym = newsym(decl.name.c_str());
    sym->val = value;
    type_constraint_assign(&sym->type, &decl.type);
    if (decl.type.kind == TYPE_ANY)
        type_constraint_set_from_ref(&sym->type, value);
    sym->exported = decl.exported;
    sym->is_const = decl.is_const;
    savesym(sym);
    return newnull();
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_name_exact(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column) {
    return store_name_impl(ir, name_index, value, line, column, true,
                           true);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_name_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column) {
    return store_name_impl(ir, name_index, value, line, column, true,
                           false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_exact(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column) {
    return store_global_impl(ir, slot, name_index, value, line, column,
                             true, true, nullptr);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_global_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column) {
    return store_global_impl(ir, slot, name_index, value, line, column,
                             true, false, nullptr);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_upvalue_exact(
    function_def *def, uint32_t index, value_t *value, int line,
    int column) {
    jit_set_location(line, column);
    upvalue_cell *cell =
        def && index < def->upvalues.size() ? def->upvalues[index].get()
                                            : nullptr;
    if (!cell) {
        jit_free_value(value);
        yyerror("invalid bytecode upvalue");
        return nullptr;
    }
    return upvalue_store_exact(cell, value);
}

/* Combined token-take + consumed store helpers for simple variable StoreBack
 * targets.  They return the non-null null singleton on success (including the
 * no-token no-op case) and nullptr after reporting an error. */
extern "C" SKI_JIT_SYSV value_t *ski_jit_store_back_slot(
    const ski::bc::SlotDesc *desc, value_t **dest, uint64_t packed_loc,
    int exact) {
    value_t *value = inout_take_for_store_back();
    if (!value)
        return newnull();
    int line = 0;
    int column = 0;
    unpack_loc(packed_loc, line, column);
    return exact ? store_slot_exact_impl(desc, value, dest, line, column,
                                         false)
                 : store_slot_impl(desc, value, dest, line, column, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_back_param(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    uint64_t packed_loc, int exact) {
    value_t *value = inout_take_for_store_back();
    if (!value)
        return newnull();
    return exact ? store_param_exact_impl(ir, index, dest, value, 0,
                                          packed_loc, false)
                 : store_param_impl(ir, index, dest, value, 0,
                                    packed_loc, false);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_back_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int line, int column, int exact) {
    value_t *value = inout_take_for_store_back();
    if (!value)
        return newnull();
    return store_global_impl(ir, slot, name_index, value, line, column,
                             exact != 0, false, nullptr);
}

extern "C" SKI_JIT_SYSV value_t *ski_jit_store_back_name(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int line, int column,
    int exact) {
    value_t *value = inout_take_for_store_back();
    if (!value)
        return newnull();
    return store_name_impl(ir, name_index, value, line, column,
                           exact != 0, false);
}
