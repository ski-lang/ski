#include "jit.h"

#include "jit_internal.h"

#include "diagnostics.h"
#include "dict.h"
#include "eval_context.h"
#include "gc.h"
#include "gc_roots.h"
#include "scalar_contract.h"
#include "scopestack.h"
#include "structtype.h"
#include "symbol.h"
#include "value_ops.h"
#include "value_runtime.h"
#include "vm_eval.h"

#include <asmjit/core.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <asmjit/x86.h>
#else
#include <asmjit/a64.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

/* Generated code needs exact field offsets of payload helpers whose members
 * are intentionally non-standard-layout (constructors/destructors). */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif

/*
 * JIT helpers use the SysV register convention even on Windows.  The JIT
 * entry thunk itself follows the native ABI (Win64 on MinGW); using SysV for
 * the small helper calls keeps the emitted call sequences identical across
 * platforms.  MinGW GCC/Clang support this attribute.
 */
#if defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))
#define SKI_JIT_SYSV __attribute__((sysv_abi))
#else
#define SKI_JIT_SYSV
#endif

extern "C" {
SKI_JIT_SYSV value_t *ski_jit_null();
SKI_JIT_SYSV value_t *ski_jit_int(long long value);
SKI_JIT_SYSV value_t *ski_jit_int_replace(value_t *old, long long value);
SKI_JIT_SYSV value_t *ski_jit_binary_int_replace(
    value_t *left, value_t *right, long long value);
SKI_JIT_SYSV value_t *ski_jit_dup(value_t *value);
SKI_JIT_SYSV void ski_jit_free(value_t *value);
SKI_JIT_SYSV value_t *ski_jit_take_inout_self();
SKI_JIT_SYSV void ski_jit_capture_inout_self(
    ski::jit::thread_state *ts, function_def *def, value_t *self,
    value_t *result);
SKI_JIT_SYSV void ski_jit_capture_inout_self_move(
    ski::jit::thread_state *ts, function_def *def, value_t **self_slot,
    value_t *result);
SKI_JIT_SYSV value_t *ski_jit_binary(value_t *left, value_t *right, int op, int line,
                          int column);
SKI_JIT_SYSV value_t *ski_jit_scalar_binary(value_t *left, value_t *right,
                                            int packed, int line, int column);
SKI_JIT_SYSV int ski_jit_scalar_binary_bits(uint64_t lhs_bits,
                                            uint64_t rhs_bits,
                                            uint64_t *out_bits, int packed,
                                            int line, int column);
SKI_JIT_SYSV int ski_jit_scalar_negate_bits(uint64_t bits,
                                            uint64_t *out_bits, int kind,
                                            int line, int column);
SKI_JIT_SYSV int ski_jit_scalar_index_global_bits(
    const ski::bc::BytecodeIr *ir, uint32_t desc_index, int out_kind,
    uint64_t *out_bits, int line, int column);
SKI_JIT_SYSV int ski_jit_scalar_method_receiver(
    value_t *receiver, const ski::bc::BytecodeIr *ir,
    uint64_t *raw_args);
SKI_JIT_SYSV value_t *ski_jit_scalar_box(int kind, uint64_t bits);
SKI_JIT_SYSV int ski_jit_scalar_self_guard(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index);
SKI_JIT_SYSV int ski_jit_scalar_direct_guard(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index, uint64_t signature);
SKI_JIT_SYSV void *ski_jit_scalar_direct_resolve(
    function_def *def, const ski::bc::BytecodeIr *ir, uint32_t slot,
    uint32_t name_index, uint64_t signature,
    function_def **target_def_out);
SKI_JIT_SYSV void ski_jit_scalar_tail_request(
    ski::jit::thread_state *ts, void *entry, function_def *def,
    uint64_t *raw_args, uint32_t argc);
SKI_JIT_SYSV ski::jit::scalar_tail_request *ski_jit_scalar_tail_take(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV int ski_jit_compare(int op, value_t *left, value_t *right, int *valid,
                      int line, int column);
SKI_JIT_SYSV int ski_jit_truthy(value_t *value);
SKI_JIT_SYSV value_t *ski_jit_load_global(const ski::bc::BytecodeIr *ir, uint32_t slot,
                               uint32_t name_index, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_global(const ski::bc::BytecodeIr *ir, uint32_t slot,
                                uint32_t name_index, value_t *value,
                                int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_global_exact(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_global_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_load_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_load_global_borrowed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    ski::bc::GlobalAccessCacheEntry *cache, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_global_exact_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_global_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_global_exact_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_compound_global(const ski::bc::BytecodeIr *ir,
                                   uint32_t slot, uint32_t name_index,
                                   value_t *value, int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    value_t *value, int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_global_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot_op, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_global_consumed_cached(
    const ski::bc::BytecodeIr *ir, uint32_t slot_op, uint32_t name_index,
    value_t *value, ski::bc::GlobalAccessCacheEntry *cache,
    uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_global(const ski::bc::BytecodeIr *ir,
                                 uint32_t slot, uint32_t name_index,
                                 int delta, int prefix, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_global_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int delta, int prefix, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_neg(value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_not(value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_compare_value(int op, value_t *left,
                                                value_t *right, int line,
                                                int column);
SKI_JIT_SYSV value_t *ski_jit_bitnot(value_t *value, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_load_name(const ski::bc::BytecodeIr *ir,
                             uint32_t name_index, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_get_field_or_enum(
    const ski::bc::FieldOrEnumDesc *desc, int line, int column);
SKI_JIT_SYSV void ski_jit_fail(value_t *value, uint64_t loc);
SKI_JIT_SYSV void ski_jit_runtime_error(const char *message,
                                            uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_store_name(const ski::bc::BytecodeIr *ir,
                              uint32_t name_index, value_t *value, int line,
                              int column);
SKI_JIT_SYSV value_t *ski_jit_store_name_exact(const ski::bc::BytecodeIr *ir,
                              uint32_t name_index, value_t *value, int line,
                              int column);
SKI_JIT_SYSV value_t *ski_jit_store_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_name_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int line, int column);
SKI_JIT_SYSV value_t *ski_jit_compound_name(const ski::bc::BytecodeIr *ir,
                                uint32_t name_index, value_t *value, int op,
                                uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, value_t *value,
    int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_name(const ski::bc::BytecodeIr *ir,
                              uint32_t name_index, int delta, int prefix,
                              uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_name_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int delta, int prefix,
    uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_define_name(const ski::bc::BytecodeIr *ir,
                              uint32_t decl_index, value_t *value,
                              uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_define_name_exact(
    const ski::bc::BytecodeIr *ir, uint32_t decl_index, value_t *value,
    uint64_t loc);
SKI_JIT_SYSV int ski_jit_check_redefine(const ski::bc::BytecodeIr *ir,
                            uint32_t name_index, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_iter_new(value_t **slot, uint64_t *state,
                           const ski::bc::IterDesc *desc,
                           value_t *iterable, uint64_t loc);
SKI_JIT_SYSV int ski_jit_iter_next(value_t **slot, uint64_t *state,
                       value_t **dest_key, value_t **dest_value,
                       const ski::bc::IterDesc *desc, uint64_t loc);
SKI_JIT_SYSV void ski_jit_iter_end(value_t **slot, uint64_t *state);
SKI_JIT_SYSV value_t *ski_jit_load_upvalue(function_def *def,
                               uint32_t index, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_upvalue(function_def *def,
                                uint32_t index, value_t *value, int line,
                                int column);
SKI_JIT_SYSV value_t *ski_jit_store_upvalue_exact(
    function_def *def, uint32_t index, value_t *value, int line,
    int column);
SKI_JIT_SYSV value_t *ski_jit_compound_upvalue(function_def *def,
                                   uint32_t index, int op, value_t *value,
                                   int line, int column);
SKI_JIT_SYSV value_t *ski_jit_incdec_upvalue(function_def *def,
                                 uint32_t index, int delta, int prefix,
                                 int line, int column);
SKI_JIT_SYSV size_t ski_jit_push_cell_mark(ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_close_cells(ski::jit::thread_state *ts,
                           size_t mark);
SKI_JIT_SYSV void ski_jit_push_frame_scope(function_def *def);
SKI_JIT_SYSV void ski_jit_frame_scope_pushed(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV size_t ski_jit_push_handler_mark(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_discard_handlers(
    ski::jit::thread_state *ts, size_t mark);
SKI_JIT_SYSV int ski_jit_push_handler(ski::jit::thread_state *ts,
                                          int kind, int32_t target,
                                          int32_t stack_depth, int flags,
                                          uint64_t loc);
SKI_JIT_SYSV void ski_jit_pop_handler(ski::jit::thread_state *ts,
                                          size_t mark);
SKI_JIT_SYSV void ski_jit_enter_handler_body(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_leave_handler_body(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV int ski_jit_check_result(ski::jit::thread_state *ts,
                                          value_t **slot, uint64_t loc);
SKI_JIT_SYSV int ski_jit_bind_name(
    ski::jit::thread_state *ts, value_t *value, value_t **slot,
    const char *name, int is_const, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_bind_func(ski::jit::thread_state *ts,
                                            value_t *value,
                                            const ski::bc::BytecodeIr *ir,
                                            uint32_t name_index, int exported,
                                            uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_bind_type_args(
    value_t *value,
    const std::vector<std::shared_ptr<const struct type_constraint>> *args);
SKI_JIT_SYSV value_t *ski_jit_import(const ski::bc::BytecodeIr *ir,
                                         uint32_t index, value_t **slots,
                                         uint32_t slot_index, uint64_t loc);
SKI_JIT_SYSV void ski_jit_recover(ski::jit::thread_state *ts,
                                      value_t *value, size_t mark,
                                      uint64_t loc);
SKI_JIT_SYSV void ski_jit_pass(ski::jit::thread_state *ts,
                                   value_t *value, uint64_t loc);
SKI_JIT_SYSV int64_t ski_jit_unwind(ski::jit::thread_state *ts,
                                        size_t mark);
SKI_JIT_SYSV value_t *ski_jit_take_unwind_value(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_drop_slots(value_t **slots, uint32_t count);
SKI_JIT_SYSV void ski_jit_clear_slot(ski::jit::thread_state *ts,
                                         value_t **slot);
SKI_JIT_SYSV int ski_jit_defer_push(ski::jit::thread_state *ts,
                                        const ski::bc::BytecodeIr *ir,
                                        uint32_t index, value_t **frame_values,
                                        function_def *def, uint64_t loc);
SKI_JIT_SYSV void ski_jit_push_defer_scope(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_pop_defer_scope(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_enter_defer_frame(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV int ski_jit_run_frame_defers(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV value_t *ski_jit_closure(
    ski::jit::thread_state *ts, function_def *def,
    const ski::bc::BytecodeIr *ir, uint32_t const_index,
    value_t **frame_values, uint64_t loc);
SKI_JIT_SYSV void ski_jit_push_scope();
SKI_JIT_SYSV void ski_jit_pop_scope(ski::jit::thread_state *ts);
SKI_JIT_SYSV value_t *ski_jit_new_list(value_t **items, uint32_t count,
                            uint32_t frozen, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_new_dict(value_t **items, uint32_t count, int line,
                            int column);
SKI_JIT_SYSV int ski_jit_bind_patterns(function_def *def, value_t **values,
                            uint32_t argc);
SKI_JIT_SYSV value_t *ski_jit_invoke(value_t *callee, value_t **args, uint32_t argc,
                          int line, int column);
SKI_JIT_SYSV value_t *ski_jit_invoke_raw(value_t *callee, value_t **args,
                             uint32_t argc, int line, int column);
/*
 * Fast-path resolver used by generated CALL sites.  Returns the native entry
 * of an already-compiled callee, or null when the generic invoke path must be
 * used.  It does not consume `callee` or `args`.
 */
SKI_JIT_SYSV value_t *ski_jit_direct_call(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args);
SKI_JIT_SYSV value_t *ski_jit_global_call(
    value_t *callee, value_t **args, uint32_t argc,
    ski::jit::thread_state *ts, uint64_t static_args,
    value_t **callee_out);
SKI_JIT_SYSV value_t *ski_jit_literal_call(
    value_t *callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, uint64_t literal_loc, uint64_t call_loc);
SKI_JIT_SYSV value_t *ski_jit_global_literal_call(
    value_t *callee, value_t **items, uint32_t count_flags,
    ski::jit::thread_state *ts, uint64_t literal_loc, uint64_t call_loc);
SKI_JIT_SYSV void ski_jit_set_call_location(int line, int column);
SKI_JIT_SYSV value_t *ski_jit_invoke_method_cached(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts);
SKI_JIT_SYSV value_t *ski_jit_invoke_method_cached_borrowed(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    ski::bc::MethodCallCacheEntry *cache,
    ski::jit::thread_state *ts);
char ski_jit_method_fallback_marker = 0;
SKI_JIT_SYSV value_t *ski_jit_tail_invoke(value_t *callee, value_t **args,
                               uint32_t argc, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_invoke_method(
    value_t *receiver, const char *name, value_t **args, uint32_t argc,
    int line, int column, uint32_t store_back);
SKI_JIT_SYSV value_t *ski_jit_list_append_self(
    value_t *callee, value_t *list, value_t **args, uint32_t argc,
    int line, int column);
SKI_JIT_SYSV value_t *ski_jit_list_concat_self(value_t *left,
                                                   value_t *right,
                                                   int line, int column);
SKI_JIT_SYSV value_t *ski_jit_string_append_self(
    value_t *left, value_t *right, int line, int column);
SKI_JIT_SYSV int ski_jit_tail_self(ski::jit::thread_state *ts,
                        function_def *current_def, value_t *callee,
                        value_t **params, value_t **args, uint32_t argc);
SKI_JIT_SYSV value_t *ski_jit_tail_request(ski::jit::thread_state *ts,
                                value_t *callee, value_t **args,
                                uint32_t argc);
SKI_JIT_SYSV size_t ski_jit_push_roots(ski::jit::thread_state *ts,
                                           value_t **values,
                                           uint32_t count);
SKI_JIT_SYSV void ski_jit_pop_roots(ski::jit::thread_state *ts,
                                        size_t mark);
SKI_JIT_SYSV value_t *ski_jit_define_slot(const ski::bc::SlotDesc *desc,
                               value_t *value, value_t **dest, int line,
                               int column);
SKI_JIT_SYSV value_t *ski_jit_define_slot_exact(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest, int line,
    int column);
SKI_JIT_SYSV value_t *ski_jit_load_slot(value_t *value, int line, int column);
SKI_JIT_SYSV int ski_jit_control_needs_unwind(
    ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_pop_handlers(
    ski::jit::thread_state *ts, size_t target, int body_depth);
SKI_JIT_SYSV value_t *ski_jit_call_spread(
    const ski::bc::CallDesc *desc, value_t **args, uint32_t argc,
    value_t *callee);
SKI_JIT_SYSV int ski_jit_switch_check(value_t *subject);
SKI_JIT_SYSV value_t *ski_jit_case_match(value_t *subject, value_t *values);
SKI_JIT_SYSV int ski_jit_match_begin(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject);
SKI_JIT_SYSV value_t *ski_jit_match_test(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject,
    value_t **values, int flags);
SKI_JIT_SYSV int ski_jit_match_bind(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *subject,
    value_t **values, int flags);
SKI_JIT_SYSV value_t *ski_jit_is_type(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t *value,
    int line, int column);
SKI_JIT_SYSV value_t *ski_jit_store_back_slot(
    const ski::bc::SlotDesc *desc, value_t **dest, uint64_t packed_loc,
    int exact);
SKI_JIT_SYSV value_t *ski_jit_store_back_param(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    uint64_t packed_loc, int exact);
SKI_JIT_SYSV value_t *ski_jit_store_back_global(
    const ski::bc::BytecodeIr *ir, uint32_t slot, uint32_t name_index,
    int line, int column, int exact);
SKI_JIT_SYSV value_t *ski_jit_store_back_name(
    const ski::bc::BytecodeIr *ir, uint32_t name_index, int line, int column,
    int exact);
SKI_JIT_SYSV value_t *ski_jit_store_param(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_param_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_param_exact(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_param_exact_consumed(
    const ski::bc::BytecodeIr *ir, uint32_t index, value_t **dest,
    value_t *value, int is_const, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_store_slot(const ski::bc::SlotDesc *desc,
                              value_t *value, value_t **dest, int line,
                              int column);
SKI_JIT_SYSV value_t *ski_jit_store_slot_consumed(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest, int line,
    int column);
SKI_JIT_SYSV value_t *ski_jit_store_slot_exact(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest, int line,
    int column);
SKI_JIT_SYSV value_t *ski_jit_store_slot_exact_consumed(
    const ski::bc::SlotDesc *desc, value_t *value, value_t **dest, int line,
    int column);
SKI_JIT_SYSV value_t *ski_jit_compound_slot(const ski::bc::SlotDesc *desc,
                                 value_t *value, value_t **dest, int op,
                                 uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_slot(const ski::bc::SlotDesc *desc,
                               value_t **dest, int delta, int prefix,
                               uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_param(
    function_def *def, uint32_t index, value_t *value, value_t **dest,
    int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_compound_param_consumed(
    function_def *def, uint32_t index, value_t *value, value_t **dest,
    int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_param(
    function_def *def, uint32_t index, int delta, int prefix,
    value_t **dest, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_param_consumed(
    function_def *def, uint32_t index, int delta, int prefix,
    value_t **dest, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_slot_binary(value_t *left, value_t *right,
                               value_t **dest,
                               const ski::bc::SlotDesc *desc, int op,
                               uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_slot_binary_const(value_t *left,
                                     const value_t *constant,
                                     value_t **dest,
                                     const ski::bc::SlotDesc *desc,
                                     int op, uint64_t loc);
SKI_JIT_SYSV value_t *ski_jit_new_enum(
    const ski::bc::ConstructDesc *desc, value_t **fields);
SKI_JIT_SYSV value_t *ski_jit_new_struct(const ski::bc::ConstructDesc *desc,
                              value_t **fields);
SKI_JIT_SYSV value_t *ski_jit_get_index(
    value_t *container, value_t *index, int field, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_get_field(value_t *container, const char *name, int line,
                             int column);
SKI_JIT_SYSV value_t *ski_jit_get_field_cached(
    value_t *container, const char *name,
    ski::bc::MemberCacheEntry *cache, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_get_index_cached(
    value_t *container, value_t *index,
    ski::bc::IndexReadCacheEntry *cache, int line, int column);
SKI_JIT_SYSV value_t *ski_jit_get_index_base_cached(
    const ski::bc::IndexDesc *desc, value_t **base_slot, value_t *key,
    ski::bc::IndexReadCacheEntry *cache, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index(const ski::bc::IndexDesc *desc,
                                value_t **indices, value_t *value,
                                value_t **base_slot, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_consumed(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_const(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_const_consumed(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_exact(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_consumed_exact(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_const_exact(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_index_const_consumed_exact(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_assign_struct_field_cached_consumed(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_compound_index(
    const ski::bc::IndexDesc *desc, value_t **indices, value_t *value,
    value_t **base_slot, int op, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_index(
    const ski::bc::IndexDesc *desc, value_t **indices, int delta,
    int prefix, value_t **base_slot, uint64_t packed_loc);
SKI_JIT_SYSV value_t *ski_jit_compound_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, value_t *value,
    uint64_t meta, uint64_t read_loc);
SKI_JIT_SYSV value_t *ski_jit_incdec_struct_field_cached(
    value_t *container, ski::bc::IndexWriteCacheEntry *cache, uint64_t meta);
SKI_JIT_SYSV value_t *ski_jit_compound_index_const_cached(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t *value,
    value_t **base_slot, ski::bc::IndexWriteCacheEntry *cache,
    uint64_t meta);
SKI_JIT_SYSV value_t *ski_jit_incdec_index_const_cached(
    const ski::bc::IndexDesc *desc, const value_t *key, value_t **base_slot,
    ski::bc::IndexWriteCacheEntry *cache, uint64_t meta);
SKI_JIT_SYSV value_t *ski_jit_invoke_typed(
    value_t *callee, value_t **args, uint32_t argc, int line, int column,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args);
SKI_JIT_SYSV int ski_jit_enter(ski::jit::thread_state *ts, function_def *def,
                               value_t **args, uint32_t argc,
                               int64_t *type_env_mark);
SKI_JIT_SYSV int ski_jit_enter_frame(
    ski::jit::thread_state *ts, function_def *def, value_t **args,
    uint32_t argc, value_t **values, uint32_t count);
SKI_JIT_SYSV void ski_jit_finish_frame(
    ski::jit::thread_state *ts, value_t **values, uint32_t count,
    size_t root_mark);
SKI_JIT_SYSV void ski_jit_leave(ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_type_env_restore(int64_t mark);
SKI_JIT_SYSV void ski_jit_coerce_return(function_def *def,
                                        value_t **result);
SKI_JIT_SYSV void ski_jit_cleanup(ski::jit::thread_state *ts, value_t **values,
                       uint32_t count);
SKI_JIT_SYSV int ski_jit_check_interrupt();
SKI_JIT_SYSV int ski_jit_poll(ski::jit::thread_state *ts);
SKI_JIT_SYSV int ski_jit_post_call(ski::jit::thread_state *ts);
SKI_JIT_SYSV void ski_jit_gc_safepoint(ski::jit::thread_state *ts);
}

namespace {

using ski::jit::internal::read_bool_env;

struct JitRuntimeState {
    asmjit::JitRuntime runtime;
    std::mutex mutex;
};

JitRuntimeState &runtime_state() {
    static JitRuntimeState state;
    return state;
}

template <typename Fn>
uint64_t fn_address(Fn fn) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fn));
}

constexpr int kTsOff = 8;
constexpr int kDefOff = 16;
constexpr int kResultOff = 24;
constexpr int kStatusOff = 32;
#if defined(_WIN32)
constexpr int kSavedRdiOff = 40;
constexpr int kSavedRsiOff = 48;
constexpr int kRootMarkOff = 56;
constexpr int kBorrowedCalleeOff = 64;
constexpr int kCellMarkOff = 72;
constexpr int kHandlerMarkOff = 80;
constexpr int kTypeEnvMarkOff = 88;
constexpr int kHeaderSize = 96;
#else
constexpr int kRootMarkOff = 40;
constexpr int kBorrowedCalleeOff = 48;
constexpr int kCellMarkOff = 56;
constexpr int kHandlerMarkOff = 64;
constexpr int kTypeEnvMarkOff = 72;
constexpr int kHeaderSize = 80;
#endif
/* The scalar frame leaves the slot at -kHeaderSize unused; internal
 * recursive scalar entries keep their output pointer there. */
constexpr int kScalarOutOff = kHeaderSize;

int slot_op_char(uint8_t opcode) {
    switch (static_cast<ski::bc::Op>(opcode)) {
        case ski::bc::Op::Add: return '+';
        case ski::bc::Op::Sub: return '-';
        case ski::bc::Op::Mul: return '*';
        case ski::bc::Op::Div: return '/';
        case ski::bc::Op::Mod: return '%';
        case ski::bc::Op::BitAnd: return '&';
        case ski::bc::Op::BitOr: return '|';
        case ski::bc::Op::BitXor: return '^';
        case ski::bc::Op::Shl: return 's';
        case ski::bc::Op::Shr: return 'r';
        case ski::bc::Op::Ushr: return 'z';
        default: return 0;
    }
}

bool is_binary_op_char(int op) {
    switch (op) {
        case '+': case '-': case '*': case '/': case '%':
        case '&': case '|': case '^': case 's': case 'r': case 'z':
            return true;
        default:
            return false;
    }
}

uint64_t pack_loc(const ski::bc::SourceLoc &loc) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(loc.line)) << 32) |
           static_cast<uint32_t>(loc.column);
}

uint64_t pack_write_loc(const ski::bc::BytecodeIr &ir,
                        const ski::bc::IndexDesc &desc,
                        const ski::bc::SourceLoc &loc) {
    uint64_t packed = pack_loc(loc);
    bool base_is_const = false;
    using ski::bc::IndexBaseKind;
    if (desc.base_kind == IndexBaseKind::Slot) {
        base_is_const = desc.base_index < ir.slots.size() &&
                        ir.slots[desc.base_index].is_const;
    } else if (desc.base_kind == IndexBaseKind::Param) {
        base_is_const = desc.base_index == 0 && ir.is_method &&
                        !ir.inout_receiver;
    }
    if (base_is_const)
        packed |= ski::jit::internal::kJitWriteLocationConstBit;
    return packed;
}

} // namespace

namespace ski {
namespace jit {

struct JitCode {
    const ski::bc::BytecodeIr *ir = nullptr;
    asmjit::JitRuntime *runtime = nullptr;
    void (*entry)() = nullptr;
    /* Generic compiled entry used by the scalar JIT entry guard fallback. */
    void (*fallback_entry)() = nullptr;
    /* Internal unboxed scalar ABI entry when this is scalar-compiled code. */
    void *scalar_internal = nullptr;
    size_t size = 0;
    bool top_level = false;
};

namespace {

invoke_fn g_invoke = nullptr;
invoke_typed_fn g_invoke_typed = nullptr;
invoke_fn g_raw_invoke = nullptr;
invoke_fn g_tail_invoke = nullptr;
construct_fn g_build_struct = nullptr;
enum_construct_fn g_enum_construct = nullptr;
bind_frame_fn g_bind_frame = nullptr;
match_op_fn g_match_op = nullptr;
direct_fn g_direct = nullptr;
scalar_direct_resolve_fn g_scalar_direct_resolve = nullptr;
/*
 * The VM bridge installs the cached method dispatcher at runtime.  Keeping it
 * behind a callback lets libski_jit stay independent of the interpreter
 * layer that owns struct/type metadata.
 */
invoke_method_cached_fn g_invoke_method_cached = nullptr;
invoke_method_cached_borrowed_fn g_invoke_method_cached_borrowed = nullptr;
generator_test_fn g_generator_test = nullptr;
generator_step_fn g_generator_step = nullptr;
build_enum_fn g_build_enum = nullptr;
run_defer_scope_fn g_run_defer_scope = nullptr;
import_fn g_import = nullptr;

} // namespace

void set_invoke(invoke_fn fn) { g_invoke = fn; }
invoke_fn invoke() { return g_invoke; }
void set_invoke_typed(invoke_typed_fn fn) { g_invoke_typed = fn; }
invoke_typed_fn invoke_typed() { return g_invoke_typed; }
void set_raw_invoke(invoke_fn fn) { g_raw_invoke = fn; }
invoke_fn raw_invoke() { return g_raw_invoke; }
void set_tail_invoke(invoke_fn fn) { g_tail_invoke = fn; }
invoke_fn tail_invoke() { return g_tail_invoke; }
void set_construct(construct_fn fn) { g_build_struct = fn; }
construct_fn construct() { return g_build_struct; }
void set_enum_construct(enum_construct_fn fn) { g_enum_construct = fn; }
enum_construct_fn enum_construct() { return g_enum_construct; }
void set_bind_frame(bind_frame_fn fn) { g_bind_frame = fn; }
bind_frame_fn bind_frame() { return g_bind_frame; }
void set_match_op(match_op_fn fn) { g_match_op = fn; }
match_op_fn match_op() { return g_match_op; }
void set_direct(direct_fn fn) { g_direct = fn; }
direct_fn direct() { return g_direct; }
void set_scalar_direct_resolve(scalar_direct_resolve_fn fn) {
    g_scalar_direct_resolve = fn;
}
scalar_direct_resolve_fn scalar_direct_resolve() {
    return g_scalar_direct_resolve;
}
void set_invoke_method_cached(invoke_method_cached_fn fn) {
    g_invoke_method_cached = fn;
}
invoke_method_cached_fn invoke_method_cached() {
    return g_invoke_method_cached;
}
void set_invoke_method_cached_borrowed(
    invoke_method_cached_borrowed_fn fn) {
    g_invoke_method_cached_borrowed = fn;
}
invoke_method_cached_borrowed_fn invoke_method_cached_borrowed() {
    return g_invoke_method_cached_borrowed;
}
value_t *method_fallback_marker() {
    return reinterpret_cast<value_t *>(&ski_jit_method_fallback_marker);
}
void set_generator_test(generator_test_fn fn) { g_generator_test = fn; }
generator_test_fn generator_test() { return g_generator_test; }
void set_generator_step(generator_step_fn fn) { g_generator_step = fn; }
generator_step_fn generator_step() { return g_generator_step; }
void set_build_enum(build_enum_fn fn) { g_build_enum = fn; }
build_enum_fn build_enum() { return g_build_enum; }
void set_run_defer_scope(run_defer_scope_fn fn) { g_run_defer_scope = fn; }
run_defer_scope_fn run_defer_scope() { return g_run_defer_scope; }
void set_import(import_fn fn) { g_import = fn; }
import_fn import() { return g_import; }

bool available() {
    static int state = -1;
    if (state < 0)
        state = read_bool_env("SKI_JIT", true) ? 1 : 0;
    return state != 0;
}

bool can_compile(const ski::bc::BytecodeIr &ir, bool top_level,
                 bool pattern_frame) {
    auto reject = [&](const char *why) {
        if (read_bool_env("SKI_JIT_DEBUG", false))
            std::fprintf(stderr, "[jit] reject %s: %s\n",
                         ir.name.empty() ? "<anonymous>"
                                            : ir.name.c_str(),
                         why);
        return false;
    };
    /*
     * Name-based locals are compiled through scope helpers, and the prologue
     * binds direct parameters into the frame.  A top-level statement has no
     * parameters; only its name-mode form is compiled because the plain form
     * would route calls through the generic (non-tail) path.
     */
    const bool frame_shape_ok =
        ir.params_direct || (top_level && ir.nparams == 0) ||
        pattern_frame;
    if (!frame_shape_ok)
        return reject("frame shape");
    if (ir.uses_defers) {
        if (ir.uses_handlers)
            return reject("handler + defer");
        if (top_level)
            return reject("top-level defer");
    }
    /* Top-level statements execute in the global scope; keep handler
     * statements on the VM path. */
    if (top_level && ir.uses_handlers)
        return reject("top-level handler");
    if (bytecode_ir_may_suspend(ir))
        return reject("suspend");
    if (ir.variadic)
        return reject("variadic");
    if (ir.nparams != ir.required_params)
        return reject("default parameters");
    if (ir.stack_depth.size() < ir.code.size())
        return reject("stack depth");

    const uint64_t value_count =
        static_cast<uint64_t>(ir.nparams) + ir.slots.size() +
        ir.max_stack + ir.iters.size();
    if (value_count > 512)
        return reject("frame too large");

    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Nop:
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
            case ski::bc::Op::BitNot:
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe:
                break;
            case ski::bc::Op::LoadParam:
            case ski::bc::Op::StoreParam:
                if (ins.b >= ir.nparams)
                    return reject("parameter index");
                break;
            case ski::bc::Op::CompoundParam:
                if (ins.b >= ir.nparams || !is_binary_op_char(ins.flags))
                    return reject("compound parameter");
                break;
            case ski::bc::Op::IncDecParam:
                if (ins.b >= ir.nparams)
                    return reject("incdec parameter");
                break;
            case ski::bc::Op::CallSpread:
                if (ins.b >= ir.call_descs.size())
                    return reject("call descriptor");
                if (ins.flags & 1)
                    return reject("fiber launch call");
                break;
            case ski::bc::Op::Call:
                /* `launch f()` uses flags & 1 to start a new fiber.  The JIT
                 * call helpers do not implement fiber launch, so compiling
                 * such a call would invoke the callee synchronously in the
                 * caller's fiber and misattribute its control flow (e.g. a
                 * `fail` would escape as an uncaught error instead of being
                 * reported as a detached task failure). */
                if (ins.flags & 1)
                    return reject("fiber launch call");
                break;
            case ski::bc::Op::CallMethod:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("call-method constant");
                break;
            case ski::bc::Op::ListAppendSelf:
            case ski::bc::Op::ListConcatSelf:
            case ski::bc::Op::StringAppendSelf:
                break;
            case ski::bc::Op::TailCall:
                /* Defensive: compile_call() never sets launch on a tail call,
                 * but the JIT call path is synchronous either way. */
                if (ins.flags & 1)
                    return reject("launch tail call");
                if (top_level)
                    return reject("top-level tail call");
                break;
            case ski::bc::Op::StoreBack:
            case ski::bc::Op::StoreResultBack:
                switch (ins.flags) {
                    case 0:
                        if (ins.b >= ir.slots.size())
                            return reject("store back slot");
                        break;
                    case 1:
                        if (ins.b >= ir.nparams)
                            return reject("store back parameter");
                        break;
                    case 2:
                        if (ins.b >= ir.upvalues.size())
                            return reject("store back upvalue");
                        break;
                    case 3:
                    case 4:
                        if (ins.b >= ir.consts.size() ||
                            ir.consts[ins.b].kind !=
                                ski::bc::ConstantKind::Name)
                            return reject("store back name");
                        break;
                    default:
                        return reject("store back kind");
                }
                break;
            case ski::bc::Op::StoreBackPlace:
            case ski::bc::Op::StoreResultBackPlace: {
                if (ins.b >= ir.store_back_descs.size())
                    return reject("store back place");
                const ski::bc::StoreBackDesc &place =
                    ir.store_back_descs[ins.b];
                if (place.index_desc >= ir.index_ops.size())
                    return reject("store back place descriptor");
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[place.index_desc];
                if (desc.fields.empty())
                    return reject("store back place fields");
                if (desc.fields.size() + 1 > 16)
                    return reject("store back place scratch");
                for (uint32_t slot : place.index_slots)
                    if (slot >= ir.slots.size())
                        return reject("store back place slot");
                using ski::bc::IndexBaseKind;
                if (desc.base_kind == IndexBaseKind::Slot ||
                    desc.base_kind == IndexBaseKind::Param) {
                    const size_t limit =
                        desc.base_kind == IndexBaseKind::Slot
                            ? ir.slots.size()
                            : ir.nparams;
                    if (desc.base_index >= limit)
                        return reject("store back place base");
                } else if (desc.base_kind == IndexBaseKind::Upvalue) {
                    if (desc.base_index >= ir.upvalues.size())
                        return reject("store back place upvalue");
                } else if (desc.base_kind != IndexBaseKind::Global &&
                           desc.base_kind != IndexBaseKind::Name) {
                    return reject("store back place base kind");
                }
                break;
            }
            case ski::bc::Op::PopHandlers:
                break;
            case ski::bc::Op::SwitchCheck:
            case ski::bc::Op::CaseMatch:
                break;
            case ski::bc::Op::MatchBegin:
                if (ins.b >= ir.match_arms.size())
                    return reject("match arm index");
                break;
            case ski::bc::Op::MatchTest:
            case ski::bc::Op::MatchBind:
                if (ins.b >= ir.patterns.size())
                    return reject("pattern index");
                break;
            case ski::bc::Op::IsType:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Type)
                    return reject("is-type constant");
                break;
            case ski::bc::Op::Return:
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
            case ski::bc::Op::Pop:
            case ski::bc::Op::Dup:
            case ski::bc::Op::Swap:
            case ski::bc::Op::Fail:
            case ski::bc::Op::Pass:
            case ski::bc::Op::Recover:
            case ski::bc::Op::CheckResult:
            case ski::bc::Op::EnterHandlerBody:
            case ski::bc::Op::LeaveHandlerBody:
            case ski::bc::Op::PopHandler:
                if (top_level &&
                    static_cast<ski::bc::Op>(ins.op) ==
                        ski::bc::Op::Return)
                    return reject("top-level return");
                break;
            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler:
                if (ins.b >= ir.code.size())
                    return reject("handler target");
                break;
            case ski::bc::Op::BindName:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("bind name constant");
                if (ins.a != UINT16_MAX && ins.a >= ir.slots.size())
                    return reject("bind name slot");
                break;
            case ski::bc::Op::BindFunc:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("bind func name");
                break;
            case ski::bc::Op::Import:
                if (ins.a >= ir.imports.size())
                    return reject("import descriptor");
                if (ins.b != UINT32_MAX && ins.b >= ir.slots.size())
                    return reject("import slot");
                for (const ski::bc::ImportSelectionDesc &sel :
                     ir.imports[ins.a].selections)
                    if (sel.slot != UINT32_MAX &&
                        sel.slot >= ir.slots.size())
                        return reject("import selection slot");
                break;
            case ski::bc::Op::RuntimeError:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("runtime-error message");
                break;
            case ski::bc::Op::DeferPush:
                if (ins.b >= ir.defer_irs.size())
                    return reject("defer descriptor");
                break;
            case ski::bc::Op::LoadConst:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Value ||
                    !ir.consts[ins.b].value)
                    return reject("load-const");
                break;
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreGlobal:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("global constant");
                break;
            case ski::bc::Op::CompoundGlobal:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name ||
                    !is_binary_op_char(
                        ins.flags & ~ski::bc::kInstrFlagBinaryAssign))
                    return false;
                break;
            case ski::bc::Op::IncDecGlobal:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return false;
                break;
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
                if (ins.b >= ir.upvalues.size())
                    return false;
                break;
            case ski::bc::Op::CompoundUpvalue:
                if (ins.b >= ir.upvalues.size() ||
                    !is_binary_op_char(ins.flags))
                    return false;
                break;
            case ski::bc::Op::IncDecUpvalue:
                if (ins.b >= ir.upvalues.size())
                    return false;
                break;
            case ski::bc::Op::Closure:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Function ||
                    !ir.consts[ins.b].function)
                    return reject("closure constant");
                break;
            case ski::bc::Op::BindTypeArgs:
                if (ins.b >= ir.call_descs.size())
                    return reject("bind type args descriptor");
                break;
            case ski::bc::Op::LoadSlot:
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::ClearSlot:
                if (ins.b >= ir.slots.size())
                    return reject("slot index");
                break;
            case ski::bc::Op::CompoundSlot:
                if (ins.b >= ir.slots.size() ||
                    !is_binary_op_char(
                        ins.flags & ~ski::bc::kInstrFlagBinaryAssign))
                    return false;
                break;
            case ski::bc::Op::IncDecSlot:
                if (ins.b >= ir.slots.size())
                    return false;
                break;
            case ski::bc::Op::DefineSlot:
                if (ins.b >= ir.slots.size() || (ins.flags & 1) == 0)
                    return reject("define slot");
                break;
            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                if (left >= ir.slots.size() ||
                    right >= ir.slots.size() ||
                    dest >= ir.slots.size() ||
                    slot_op_char(ins.flags) == 0)
                    return false;
                break;
            }
            case ski::bc::Op::BinarySlotConst:
                if (ins.a >= ir.slots.size() ||
                    ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Value ||
                    !ir.consts[ins.b].value ||
                    slot_op_char(ins.flags) == 0)
                    return false;
                break;
            case ski::bc::Op::NewList:
                if (ir.stack_depth[pc] < static_cast<int>(ins.b))
                    return false;
                break;
            case ski::bc::Op::NewDict:
                if (ir.stack_depth[pc] <
                    static_cast<int>(ins.b) * 2)
                    return false;
                break;
            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum: {
                if (ins.b >= ir.constructs.size())
                    return false;
                const ski::bc::ConstructDesc &desc =
                    ir.constructs[ins.b];
                const int depth = ir.stack_depth[pc];
                if (depth < static_cast<int>(desc.fields.size()))
                    return false;
                for (bool spread : desc.spread)
                    if (spread)
                        return false;
                break;
            }
            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetField:
                break;
            case ski::bc::Op::GetFieldName:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("field-name constant");
                break;
            case ski::bc::Op::GetFieldOrEnum:
                if (ins.b >= ir.field_or_enum.size())
                    return reject("field-or-enum descriptor");
                break;
            case ski::bc::Op::GetIndexCached:
                if (ins.b >= ir.index_read_ic.size())
                    return reject("index-read descriptor");
                break;
            case ski::bc::Op::GetIndexBaseCached: {
                if (ins.b >= ir.index_ops.size())
                    return reject("index-read-base descriptor");
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                if (desc.fields.size() != 1)
                    return reject("index-read-base fields");
                using ski::bc::IndexBaseKind;
                if (desc.base_kind == IndexBaseKind::Slot ||
                    desc.base_kind == IndexBaseKind::Param) {
                    const size_t limit =
                        desc.base_kind == IndexBaseKind::Slot
                            ? ir.slots.size()
                            : ir.param_names.size();
                    if (desc.base_index >= limit)
                        return reject("index-read-base slot");
                } else if (desc.base_kind != IndexBaseKind::Global) {
                    return reject("index-read-base kind");
                }
                if (desc.read_cache != UINT32_MAX &&
                    desc.read_cache >= ir.index_read_ic.size())
                    return reject("index-read-base cache");
                if (desc.const_key != UINT32_MAX) {
                    if (desc.const_key >= ir.consts.size() ||
                        ir.consts[desc.const_key].kind !=
                            ski::bc::ConstantKind::Value ||
                        !ir.consts[desc.const_key].value)
                        return reject("index-read-base key");
                }
                break;
            }
            case ski::bc::Op::AssignIndex:
            case ski::bc::Op::CompoundIndex:
            case ski::bc::Op::IncDecIndex: {
                if (ins.b >= ir.index_ops.size())
                    return reject("index-write descriptor");
                if (static_cast<ski::bc::Op>(ins.op) ==
                        ski::bc::Op::CompoundIndex &&
                    !is_binary_op_char(ins.flags))
                    return reject("compound index operator");
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                if (desc.fields.empty())
                    return reject("index-write fields");
                if (desc.const_key != UINT32_MAX) {
                    if (desc.fields.size() != 1 ||
                        (!desc.slices.empty() && desc.slices[0]))
                        return reject("index-write constant key");
                    if (desc.const_key >= ir.consts.size() ||
                        ir.consts[desc.const_key].kind !=
                            ski::bc::ConstantKind::Value ||
                        !ir.consts[desc.const_key].value)
                        return reject("index-write key constant");
                }
                using ski::bc::IndexBaseKind;
                if (desc.base_kind == IndexBaseKind::Slot ||
                    desc.base_kind == IndexBaseKind::Param) {
                    const size_t limit =
                        desc.base_kind == IndexBaseKind::Slot
                            ? ir.slots.size()
                            : ir.nparams;
                    if (desc.base_index >= limit)
                        return reject("index-write base slot");
                } else if (desc.base_kind == IndexBaseKind::Upvalue) {
                    if (desc.base_index >= ir.upvalues.size())
                        return reject("index-write upvalue");
                } else if (desc.base_kind != IndexBaseKind::Global &&
                           desc.base_kind != IndexBaseKind::Name) {
                    return reject("index-write base kind");
                }
                break;
            }
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return reject("name constant");
                break;
            case ski::bc::Op::CompoundName:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name ||
                    !is_binary_op_char(
                        ins.flags & ~ski::bc::kInstrFlagBinaryAssign))
                    return false;
                break;
            case ski::bc::Op::IncDecName:
            case ski::bc::Op::CheckRedefine:
                if (ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return false;
                break;
            case ski::bc::Op::DefineName:
                if (ins.b >= ir.decls.size() || (ins.flags & 1) == 0)
                    return false;
                break;
            case ski::bc::Op::IterNew:
            case ski::bc::Op::IterEnd: {
                if (ins.a >= ir.iters.size())
                    return reject("iterator index");
                const ski::bc::IterDesc &desc = ir.iters[ins.a];
                if (desc.key_slot >= ir.slots.size())
                    return reject("iterator key slot");
                if (desc.two_vars && desc.value_slot >= ir.slots.size())
                    return reject("iterator value slot");
                break;
            }
            case ski::bc::Op::IterNext: {
                if (ins.a >= ir.iters.size() ||
                    ins.b > ir.code.size())
                    return reject("iterator target");
                const ski::bc::IterDesc &desc = ir.iters[ins.a];
                if (desc.key_slot >= ir.slots.size())
                    return reject("iterator key slot");
                if (desc.two_vars && desc.value_slot >= ir.slots.size())
                    return reject("iterator value slot");
                break;
            }
            default:
                if (read_bool_env("SKI_JIT_DEBUG", false))
                    std::fprintf(stderr, "[jit] unsupported op %s in %s\n",
                                 ski::bc::op_name(
                                     static_cast<ski::bc::Op>(ins.op)),
                                 ir.name.empty() ? "<anonymous>"
                                                    : ir.name.c_str());
                return false;
        }
    }
    return true;
}

/*
 * Recognize the common loop/condition shape
 *     LoadSlot|LoadParam|LoadConst, LoadSlot|LoadParam|LoadConst, CmpJump
 * so generated code can compare two integers (or an integer and an immediate)
 * directly from their slots/arguments without allocating duplicate int
 * objects for the two temporary stack values.  Non-integer operands fall back
 * to the exact original sequence in the slow block.
 */
struct JitCmpOperand {
    enum Kind : uint8_t { Slot, Param, ConstInt };
    Kind kind = Slot;
    uint32_t index = 0;
    long long value = 0;
};

struct JitFusedCmp {
    bool valid = false;
    int op = 0;
    bool jump_true = false;
    uint32_t target = 0;
    int stack_depth = 0;
    JitCmpOperand left;
    JitCmpOperand right;
};

std::vector<uint8_t> jit_collect_branch_targets(const ski::bc::BytecodeIr &ir) {
    std::vector<uint8_t> targets(ir.code.size(), 0);
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        switch (op) {
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::IterNext:
            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler:
                if (ins.b < targets.size())
                    targets[ins.b] = 1;
                break;
            default:
                break;
        }
    }
    return targets;
}

bool jit_decode_cmp_operand(const ski::bc::BytecodeIr &ir,
                            const ski::bc::Instr &ins,
                            JitCmpOperand &out) {
    switch (static_cast<ski::bc::Op>(ins.op)) {
        case ski::bc::Op::LoadSlot:
            if (ins.b >= ir.slots.size())
                return false;
            out.kind = JitCmpOperand::Slot;
            out.index = ins.b;
            return true;
        case ski::bc::Op::LoadParam:
            if (ins.b >= ir.nparams)
                return false;
            out.kind = JitCmpOperand::Param;
            out.index = ins.b;
            return true;
        case ski::bc::Op::LoadConst: {
            if (ins.b >= ir.consts.size())
                return false;
            const ski::bc::Constant &constant = ir.consts[ins.b];
            if (constant.kind != ski::bc::ConstantKind::Value ||
                !constant.value || constant.value->type != T_int)
                return false;
            out.kind = JitCmpOperand::ConstInt;
            out.value =
                ((const int_value_t *)constant.value.get())->value;
            return true;
        }
        default:
            return false;
    }
}

JitFusedCmp jit_detect_fused_cmp(const ski::bc::BytecodeIr &ir, size_t pc,
                                 const std::vector<uint8_t> &targets) {
    JitFusedCmp result;
    if (pc + 2 >= ir.code.size() ||
        ir.stack_depth.size() <= pc + 2)
        return result;
    if ((pc + 1 < targets.size() && targets[pc + 1]) ||
        (pc + 2 < targets.size() && targets[pc + 2]))
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0 || ir.stack_depth[pc + 1] != depth + 1 ||
        ir.stack_depth[pc + 2] != depth + 2)
        return result;
    const ski::bc::Instr &cmp = ir.code[pc + 2];
    if (static_cast<ski::bc::Op>(cmp.op) != ski::bc::Op::CmpJump)
        return result;
    if (!jit_decode_cmp_operand(ir, ir.code[pc], result.left) ||
        !jit_decode_cmp_operand(ir, ir.code[pc + 1], result.right))
        return result;
    const int op = cmp.flags & 0x7f;
    if (op < 1 || op > 6)
        return result;
    result.valid = true;
    result.op = op;
    result.jump_true = (cmp.flags & 0x80) != 0;
    result.target = cmp.b;
    result.stack_depth = depth;
    return result;
}

struct JitFusedTruthy {
    bool valid = false;
    bool jump_true = false;
    uint32_t target = 0;
    int stack_depth = 0;
    JitCmpOperand operand;
};

JitFusedTruthy jit_detect_fused_truthy(
    const ski::bc::BytecodeIr &ir, size_t pc,
    const std::vector<uint8_t> &targets) {
    JitFusedTruthy result;
    if (pc + 1 >= ir.code.size() ||
        ir.stack_depth.size() <= pc + 1)
        return result;
    if (pc + 1 < targets.size() && targets[pc + 1])
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0 || ir.stack_depth[pc + 1] != depth + 1)
        return result;
    const ski::bc::Op jump =
        static_cast<ski::bc::Op>(ir.code[pc + 1].op);
    if (jump != ski::bc::Op::JumpIfFalse &&
        jump != ski::bc::Op::JumpIfTrue)
        return result;
    const ski::bc::Instr &load = ir.code[pc];
    switch (static_cast<ski::bc::Op>(load.op)) {
        case ski::bc::Op::LoadSlot:
            if (load.b >= ir.slots.size())
                return result;
            result.operand.kind = JitCmpOperand::Slot;
            result.operand.index = load.b;
            break;
        case ski::bc::Op::LoadParam:
            if (load.b >= ir.nparams)
                return result;
            result.operand.kind = JitCmpOperand::Param;
            result.operand.index = load.b;
            break;
        default:
            return result;
    }
    result.valid = true;
    result.jump_true = jump == ski::bc::Op::JumpIfTrue;
    result.target = ir.code[pc + 1].b;
    result.stack_depth = depth;
    return result;
}

struct JitFusedLiteralCall {
    bool valid = false;
    bool is_dict = false;
    bool frozen = false;
    uint32_t count = 0;
    uint32_t raw_count = 0;
    uint32_t call_pc = 0;
    int stack_depth = 0;
    int callee_depth = 0;
};

JitFusedLiteralCall jit_detect_fused_literal_call(
    const ski::bc::BytecodeIr &ir, size_t pc,
    const std::vector<uint8_t> &targets) {
    JitFusedLiteralCall result;
    if (pc + 1 >= ir.code.size() ||
        ir.stack_depth.size() <= pc + 1)
        return result;
    if (pc + 1 < targets.size() && targets[pc + 1])
        return result;
    const ski::bc::Instr &literal = ir.code[pc];
    const ski::bc::Op literal_op = static_cast<ski::bc::Op>(literal.op);
    if (literal_op != ski::bc::Op::NewList &&
        literal_op != ski::bc::Op::NewDict)
        return result;
    const ski::bc::Instr &call = ir.code[pc + 1];
    if (static_cast<ski::bc::Op>(call.op) != ski::bc::Op::Call ||
        call.b != 1 || call.flags != 0)
        return result;
    const uint32_t count = literal.b;
    if (count == 0 || count > (UINT32_MAX >> 2))
        return result;
    const bool is_dict = literal_op == ski::bc::Op::NewDict;
    const uint32_t raw_count = is_dict ? count * 2 : count;
    if (raw_count > static_cast<uint32_t>(INT32_MAX))
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0 ||
        depth < static_cast<int>(raw_count) + 1)
        return result;
    const int after_literal = depth - static_cast<int>(raw_count) + 1;
    if (ir.stack_depth[pc + 1] != after_literal)
        return result;
    if (pc + 2 < ir.code.size() &&
        ir.stack_depth.size() > pc + 2 &&
        ir.stack_depth[pc + 2] !=
            depth - static_cast<int>(raw_count))
        return result;
    result.valid = true;
    result.is_dict = is_dict;
    result.frozen = !is_dict && (literal.flags & 1) != 0;
    result.count = count;
    result.raw_count = raw_count;
    result.call_pc = static_cast<uint32_t>(pc + 1);
    result.stack_depth = depth;
    result.callee_depth =
        depth - static_cast<int>(raw_count) - 1;
    return result;
}

/*
 * Detect `LoadGlobal; <simple arg loads>; Call`.  The generated sequence
 * resolves the global without duplicating its function wrapper, lets the
 * argument loads run normally, then invokes `ski_jit_global_call`.  Only
 * side-effect-free one-value loads are accepted as arguments so the borrowed
 * callee cannot be invalidated while arguments are evaluated.
 */
struct JitFusedGlobalCall {
    bool valid = false;
    uint32_t call_pc = 0;
    uint32_t argc = 0;
    uint64_t static_args = 0;
    int stack_depth = 0;
};

JitFusedGlobalCall jit_detect_fused_global_call(
    const ski::bc::BytecodeIr &ir, size_t pc,
    const std::vector<uint8_t> &targets) {
    JitFusedGlobalCall result;
    if (pc >= ir.code.size() || ir.stack_depth.size() <= pc)
        return result;
    const ski::bc::Instr &load = ir.code[pc];
    if (static_cast<ski::bc::Op>(load.op) != ski::bc::Op::LoadGlobal ||
        load.flags != 0)
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0)
        return result;
    for (size_t q = pc + 1; q < ir.code.size(); ++q) {
        if (q < targets.size() && targets[q])
            return result;
        if (ir.stack_depth.size() <= q)
            return result;
        const ski::bc::Instr &ins = ir.code[q];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        const int stack_at_q = ir.stack_depth[q];
        if (stack_at_q < depth + 1)
            return result;
        if (op == ski::bc::Op::Call) {
            const uint32_t argc =
                static_cast<uint32_t>(stack_at_q - (depth + 1));
            if (ins.b != argc)
                return result;
            if (ins.flags != 0 && ins.flags != 16)
                return result;
            uint64_t static_args = 0;
            if (ins.flags == 16) {
                if (ins.a >= ir.call_descs.size())
                    return result;
                const ski::bc::CallDesc &desc = ir.call_descs[ins.a];
                if (!desc.spread.empty() || !desc.type_args.empty() ||
                    !desc.method_name.empty())
                    return result;
                static_args = desc.static_args;
            }
            if (q + 1 < ir.code.size() &&
                ir.stack_depth.size() > q + 1 &&
                ir.stack_depth[q + 1] != depth + 1)
                return result;
            result.valid = true;
            result.call_pc = static_cast<uint32_t>(q);
            result.argc = argc;
            result.static_args = static_args;
            result.stack_depth = depth;
            return result;
        }
        if (op == ski::bc::Op::Add || op == ski::bc::Op::Sub) {
            if (ins.flags != 0 || stack_at_q < depth + 3)
                return result;
            continue;
        }
        if (op != ski::bc::Op::LoadSlot &&
            op != ski::bc::Op::LoadParam &&
            op != ski::bc::Op::LoadConst &&
            op != ski::bc::Op::LoadNull)
            return result;
    }
    return result;
}

/*
 * Detect `LoadSlot receiver; <simple arg loads>; CallMethod`.  The generated
 * sequence borrows the receiver from its slot while the argument loads run,
 * avoiding the receiver wrapper duplicate/release for tiny value-receiver
 * methods.  Non-tiny/other methods duplicate the receiver for the normal slow
 * path, so mutable receiver and &self semantics stay unchanged.
 */
struct JitFusedMethodCall {
    bool valid = false;
    uint32_t call_pc = 0;
    uint32_t argc = 0;
    int stack_depth = 0;
};

JitFusedMethodCall jit_detect_fused_method_call(
    const ski::bc::BytecodeIr &ir, size_t pc,
    const std::vector<uint8_t> &targets) {
    JitFusedMethodCall result;
    if (pc >= ir.code.size() || ir.stack_depth.size() <= pc)
        return result;
    const ski::bc::Instr &load = ir.code[pc];
    if (static_cast<ski::bc::Op>(load.op) != ski::bc::Op::LoadSlot ||
        load.flags != 0 || load.b >= ir.slots.size())
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0)
        return result;
    uint32_t argc = 0;
    for (size_t q = pc + 1; q < ir.code.size(); ++q) {
        if (q < targets.size() && targets[q])
            return result;
        if (ir.stack_depth.size() <= q)
            return result;
        const ski::bc::Instr &ins = ir.code[q];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::CallMethod) {
            if (ir.stack_depth[q] != depth + 1 + (int)argc ||
                ins.a != argc)
                return result;
            if ((ins.flags & ~1u) != 0)
                return result;
            if (ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                return result;
            if (q + 1 < ir.code.size() &&
                ir.stack_depth.size() > q + 1 &&
                ir.stack_depth[q + 1] != depth + 1)
                return result;
            result.valid = true;
            result.call_pc = static_cast<uint32_t>(q);
            result.argc = argc;
            result.stack_depth = depth;
            return result;
        }
        if (op != ski::bc::Op::LoadSlot &&
            op != ski::bc::Op::LoadParam &&
            op != ski::bc::Op::LoadConst &&
            op != ski::bc::Op::LoadNull)
            return result;
        if (ir.stack_depth[q] != depth + 1 + (int)argc)
            return result;
        ++argc;
    }
    return result;
}

/*
 * Detect `LoadGlobal callee; <simple item loads>; NewList/NewDict; Call`.
 * The generated sequence borrows the global function wrapper while loading
 * the raw literal items, then invokes `ski_jit_global_literal_call`: tiny
 * pattern calls consume the raw items without constructing a container or
 * duplicating/freeing the callee wrapper; other calls materialize the
 * container and invoke the ordinary direct/generic call path with an owned
 * callee copy.
 */
struct JitFusedGlobalLiteralCall {
    bool valid = false;
    uint32_t literal_pc = 0;
    uint32_t call_pc = 0;
    uint32_t item_start_pc = 0;
    uint32_t count = 0;
    uint32_t raw_count = 0;
    bool is_dict = false;
    bool frozen = false;
    bool borrow_dict_keys = false;
    int stack_depth = 0;
};

JitFusedGlobalLiteralCall jit_detect_fused_global_literal_call(
    const ski::bc::BytecodeIr &ir, size_t pc,
    const std::vector<uint8_t> &targets) {
    JitFusedGlobalLiteralCall result;
    if (pc >= ir.code.size() || ir.stack_depth.size() <= pc)
        return result;
    const ski::bc::Instr &load = ir.code[pc];
    if (static_cast<ski::bc::Op>(load.op) != ski::bc::Op::LoadGlobal ||
        load.flags != 0)
        return result;
    const int depth = ir.stack_depth[pc];
    if (depth < 0)
        return result;
    uint32_t raw_items = 0;
    for (size_t q = pc + 1; q < ir.code.size(); ++q) {
        if (q < targets.size() && targets[q])
            return result;
        if (ir.stack_depth.size() <= q)
            return result;
        const ski::bc::Instr &ins = ir.code[q];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::NewList || op == ski::bc::Op::NewDict) {
            if (q + 1 >= ir.code.size() ||
                ir.stack_depth.size() <= q + 1)
                return result;
            if (q + 1 < targets.size() && targets[q + 1])
                return result;
            const ski::bc::Instr &call = ir.code[q + 1];
            if (static_cast<ski::bc::Op>(call.op) != ski::bc::Op::Call ||
                call.b != 1 || call.flags != 0)
                return result;
            const uint32_t count = ins.b;
            if (count == 0 || count > (UINT32_MAX >> 2))
                return result;
            const bool is_dict = op == ski::bc::Op::NewDict;
            const uint32_t raw_count = is_dict ? count * 2 : count;
            if (raw_count > static_cast<uint32_t>(INT32_MAX) ||
                raw_count != raw_items)
                return result;
            if (ir.stack_depth[q] !=
                    depth + 1 + static_cast<int>(raw_count) ||
                ir.stack_depth[q + 1] != depth + 2)
                return result;
            if (q + 2 < ir.code.size() &&
                ir.stack_depth.size() > q + 2 &&
                ir.stack_depth[q + 2] != depth + 1)
                return result;
            bool borrow_dict_keys = false;
            if (is_dict) {
                borrow_dict_keys = true;
                for (uint32_t i = 0; i < raw_count; i += 2) {
                    const ski::bc::Instr &item =
                        ir.code[pc + 1 + i];
                    if (static_cast<ski::bc::Op>(item.op) !=
                            ski::bc::Op::LoadConst ||
                        item.b >= ir.consts.size() ||
                        ir.consts[item.b].kind !=
                            ski::bc::ConstantKind::Value ||
                        !ir.consts[item.b].value ||
                        ir.consts[item.b].value->type != T_string) {
                        borrow_dict_keys = false;
                        break;
                    }
                }
            }
            result.valid = true;
            result.literal_pc = static_cast<uint32_t>(q);
            result.call_pc = static_cast<uint32_t>(q + 1);
            result.item_start_pc = static_cast<uint32_t>(pc + 1);
            result.count = count;
            result.raw_count = raw_count;
            result.is_dict = is_dict;
            result.frozen =
                !is_dict && (ins.flags & 1u) != 0;
            result.borrow_dict_keys = borrow_dict_keys;
            result.stack_depth = depth;
            return result;
        }
        if (op != ski::bc::Op::LoadSlot &&
            op != ski::bc::Op::LoadParam &&
            op != ski::bc::Op::LoadConst &&
            op != ski::bc::Op::LoadNull)
            return result;
        if (ir.stack_depth[q] !=
            depth + 1 + static_cast<int>(raw_items))
            return result;
        ++raw_items;
    }
    return result;
}

/*
 * Mark assignment-like slot operations whose result is immediately discarded
 * by Pop (possibly after a no-op block scope pop).  The JIT can then store the
 * updated slot value without allocating a second duplicate for the stack and
 * without emitting the Pop helper call.
 */
std::vector<uint8_t> jit_collect_discard_results(
    const ski::bc::BytecodeIr &ir, const std::vector<uint8_t> &targets) {
    std::vector<uint8_t> discard(ir.code.size(), 0);
    const bool scope_ops_noop =
        !ir.uses_names && !ir.uses_handlers && !ir.uses_defers;
    for (size_t pc = 0; pc + 1 < ir.code.size(); ++pc) {
        if (ir.stack_depth.size() <= pc ||
            ir.stack_depth[pc] < 0)
            continue;
        const int depth = ir.stack_depth[pc];
        int after_depth = -1;
        switch (static_cast<ski::bc::Op>(ir.code[pc].op)) {
            case ski::bc::Op::BinarySlots:
            case ski::bc::Op::BinarySlotConst:
            case ski::bc::Op::IncDecSlot:
            case ski::bc::Op::IncDecParam:
            case ski::bc::Op::IncDecGlobal:
            case ski::bc::Op::IncDecName:
                after_depth = depth + 1;
                break;
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::DefineSlot:
            case ski::bc::Op::CompoundSlot:
            case ski::bc::Op::StoreParam:
            case ski::bc::Op::CompoundParam:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
                after_depth = depth;
                break;
            case ski::bc::Op::AssignIndex:
            case ski::bc::Op::CompoundIndex:
            case ski::bc::Op::IncDecIndex: {
                if (ir.code[pc].b >= ir.index_ops.size())
                    continue;
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ir.code[pc].b];
                const int count = static_cast<int>(desc.fields.size());
                if (count <= 0)
                    continue;
                const ski::bc::Op index_op =
                    static_cast<ski::bc::Op>(ir.code[pc].op);
                if (desc.const_key != UINT32_MAX) {
                    if (index_op == ski::bc::Op::IncDecIndex)
                        after_depth = depth + 1;
                    else
                        after_depth = depth;
                    break;
                }
                after_depth =
                    depth - count +
                    (index_op == ski::bc::Op::IncDecIndex ? 1 : 0);
                break;
            }
            default:
                continue;
        }
        size_t next = pc + 1;
        int skipped = 0;
        while (next < ir.code.size() && skipped < 4) {
            if (next < targets.size() && targets[next])
                break;
            const ski::bc::Op op =
                static_cast<ski::bc::Op>(ir.code[next].op);
            if (op == ski::bc::Op::Jump || op == ski::bc::Op::JumpIfFalse ||
                op == ski::bc::Op::JumpIfTrue ||
                op == ski::bc::Op::CmpJump ||
                op == ski::bc::Op::IterNext ||
                op == ski::bc::Op::PushFailHandler ||
                op == ski::bc::Op::PushRecoverHandler ||
                op == ski::bc::Op::Return || op == ski::bc::Op::TailCall)
                break;
            if (op == ski::bc::Op::Pop) {
                if (ir.stack_depth.size() <= next ||
                    ir.stack_depth[next] <= 0)
                    break;
                if (ir.stack_depth[next] == after_depth)
                    discard[pc] = static_cast<uint8_t>(next - pc);
                break;
            }
            if (op == ski::bc::Op::Nop ||
                (scope_ops_noop &&
                 (op == ski::bc::Op::PushScope ||
                  op == ski::bc::Op::PopScope))) {
                ++next;
                ++skipped;
                continue;
            }
            break;
        }
    }
    return discard;
}

struct JitSlotCopyElision {
    uint32_t src_slot = UINT32_MAX;
    uint32_t tmp_slot = UINT32_MAX;
};

/*
 * Match `LoadSlot src; DefineSlot tmp; Pop; LoadSlot tmp` where `tmp` is a
 * plain untyped slot only read at that one point (plus optional clears).
 * The JIT emits an int-only branch that reads `src` directly and leaves `tmp`
 * uninitialised, falling back to the exact four-instruction sequence for all
 * other values and diagnostics.
 */
std::vector<JitSlotCopyElision> jit_detect_slot_copy_elisions(
    const ski::bc::BytecodeIr &ir, const std::vector<uint8_t> &targets) {
    std::vector<JitSlotCopyElision> result(ir.code.size());
    if (ir.has_closures || ir.uses_defers || ir.uses_handlers ||
        !ir.iters.empty() || !ir.store_back_descs.empty() ||
        !ir.patterns.empty() || !ir.index_ops.empty() ||
        !ir.defer_irs.empty() || !ir.match_arms.empty())
        return result;
    const size_t count = ir.code.size();
    for (size_t i = 0; i + 3 < count; ++i) {
        if ((i + 1 < targets.size() && targets[i + 1]) ||
            (i + 2 < targets.size() && targets[i + 2]) ||
            (i + 3 < targets.size() && targets[i + 3]))
            continue;
        const ski::bc::Instr &load_src = ir.code[i];
        const ski::bc::Instr &def_tmp = ir.code[i + 1];
        const ski::bc::Instr &pop = ir.code[i + 2];
        const ski::bc::Instr &load_tmp = ir.code[i + 3];
        constexpr uint8_t kDefineFlags = static_cast<uint8_t>(
            1u | ski::bc::kInstrFlagStoreExact);
        if (static_cast<ski::bc::Op>(load_src.op) !=
                ski::bc::Op::LoadSlot ||
            load_src.flags != 0 ||
            static_cast<ski::bc::Op>(def_tmp.op) !=
                ski::bc::Op::DefineSlot ||
            (def_tmp.flags & 1u) == 0 ||
            (def_tmp.flags & static_cast<uint8_t>(~kDefineFlags)) != 0 ||
            static_cast<ski::bc::Op>(pop.op) != ski::bc::Op::Pop ||
            pop.flags != 0 ||
            static_cast<ski::bc::Op>(load_tmp.op) !=
                ski::bc::Op::LoadSlot ||
            load_tmp.flags != 0)
            continue;
        const uint32_t src_slot = load_src.b;
        const uint32_t tmp_slot = def_tmp.b;
        if (src_slot >= ir.slots.size() ||
            tmp_slot >= ir.slots.size() || src_slot == tmp_slot)
            continue;
        const ski::bc::SlotDesc &tmp_desc = ir.slots[tmp_slot];
        if (tmp_desc.is_const || tmp_desc.type.kind != TYPE_ANY)
            continue;
        const int depth = ir.stack_depth.size() > i
                              ? ir.stack_depth[i]
                              : -1;
        if (depth < 0 || ir.stack_depth.size() <= i + 3 ||
            ir.stack_depth[i + 1] != depth + 1 ||
            ir.stack_depth[i + 2] != depth + 1 ||
            ir.stack_depth[i + 3] != depth)
            continue;
        bool tmp_ok = true;
        for (size_t pc = 0; pc < count && tmp_ok; ++pc) {
            const ski::bc::Instr &ins = ir.code[pc];
            const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
            switch (op) {
                case ski::bc::Op::DefineSlot:
                    if (ins.b == tmp_slot && pc != i + 1)
                        tmp_ok = false;
                    break;
                case ski::bc::Op::LoadSlot:
                    if (ins.b == tmp_slot && pc != i + 3)
                        tmp_ok = false;
                    break;
                case ski::bc::Op::ClearSlot:
                    break;
                case ski::bc::Op::StoreSlot:
                case ski::bc::Op::CompoundSlot:
                case ski::bc::Op::IncDecSlot:
                    if (ins.b == tmp_slot)
                        tmp_ok = false;
                    break;
                case ski::bc::Op::BinarySlots:
                    if (ins.a == tmp_slot ||
                        (ins.b & 0xffffu) == tmp_slot ||
                        (ins.b >> 16) == tmp_slot)
                        tmp_ok = false;
                    break;
                case ski::bc::Op::BinarySlotConst:
                    if (ins.a == tmp_slot)
                        tmp_ok = false;
                    break;
                default:
                    break;
            }
        }
        if (!tmp_ok)
            continue;
        result[i].src_slot = src_slot;
        result[i].tmp_slot = tmp_slot;
        i += 3;
    }
    return result;
}

bool jit_scalar_fastpath_enabled() {
    return read_bool_env("SKI_SCALAR_FASTPATH", true) &&
           read_bool_env("SKI_JIT_SCALAR_FASTPATH", true);
}

int scalar_expected_value_type(ski::bc::ScalarKind kind) {
    switch (kind) {
        case ski::bc::ScalarKind::Int: return T_int;
        case ski::bc::ScalarKind::Float: return T_float;
        case ski::bc::ScalarKind::Bool: return T_bool;
        case ski::bc::ScalarKind::Char: return T_char;
        case ski::bc::ScalarKind::Byte: return T_byte;
        default: return 0;
    }
}

bool scalar_constant_bits(const ski::bc::Constant &constant,
                          ski::bc::ScalarKind kind, uint64_t &bits) {
    bits = 0;
    if (kind == ski::bc::ScalarKind::None)
        return true;
    if (constant.kind != ski::bc::ConstantKind::Value || !constant.value)
        return false;
    const value_t *value = constant.value.get();
    switch (kind) {
        case ski::bc::ScalarKind::Int:
            if (value->type != T_int)
                return false;
            bits = static_cast<uint64_t>(
                reinterpret_cast<const int_value_t *>(value)->value);
            return true;
        case ski::bc::ScalarKind::Float: {
            if (value->type != T_float)
                return false;
            const double number =
                reinterpret_cast<const float_value_t *>(value)->value;
            std::memcpy(&bits, &number, sizeof(number));
            return true;
        }
        case ski::bc::ScalarKind::Bool:
            if (value->type != T_bool)
                return false;
            bits = reinterpret_cast<const bool_value_t *>(value)->value ? 1 : 0;
            return true;
        case ski::bc::ScalarKind::Char:
            if (value->type != T_char)
                return false;
            bits = reinterpret_cast<const char_value_t *>(value)->value;
            return true;
        case ski::bc::ScalarKind::Byte:
            if (value->type != T_byte)
                return false;
            bits = reinterpret_cast<const byte_value_t *>(value)->value;
            return true;
        case ski::bc::ScalarKind::None:
        default:
            return false;
    }
}

namespace {

struct jit_scalar_direct_site {
    uint32_t load_pc = 0;
    uint32_t call_pc = 0;
    uint32_t load_slot = UINT32_MAX; /* UINT32_MAX means LoadName. */
    uint32_t name_index = 0;
    const ski::bc::CallDesc *desc = nullptr;
    uint64_t signature = 0;
};

bool jit_scalar_direct_kind_valid(uint8_t raw) {
    return raw >= static_cast<uint8_t>(ski::bc::ScalarKind::Int) &&
           raw <= static_cast<uint8_t>(ski::bc::ScalarKind::Byte);
}

bool analyze_jit_scalar_direct_sites(
    const ski::bc::BytecodeIr &ir,
    std::vector<jit_scalar_direct_site> &out) {
    out.clear();
    std::vector<uint32_t> loads;
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op == ski::bc::Op::LoadGlobal ||
            op == ski::bc::Op::LoadName) {
            const bool self_load =
                (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
            const bool direct_load =
                (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
            if (!self_load && !direct_load)
                continue;
            if (self_load == direct_load ||
                ins.b >= ir.consts.size() ||
                ir.consts[ins.b].kind !=
                    ski::bc::ConstantKind::Name)
                return false;
            if (direct_load)
                loads.push_back(static_cast<uint32_t>(pc));
            continue;
        }
        if (op != ski::bc::Op::Call && op != ski::bc::Op::TailCall)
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
        if (loads.empty() || ins.a >= ir.call_descs.size())
            return false;
        const ski::bc::CallDesc &desc = ir.call_descs[ins.a];
        if (!desc.scalar_direct ||
            !jit_scalar_direct_kind_valid(desc.scalar_return_kind) ||
            static_cast<size_t>(ins.b) !=
                desc.scalar_param_kinds.size())
            return false;
        for (uint8_t kind : desc.scalar_param_kinds) {
            if (!jit_scalar_direct_kind_valid(kind))
                return false;
        }
        const uint64_t signature =
            ski::scalar::pack_scalar_direct_signature(
                desc.scalar_return_kind, desc.scalar_param_kinds);
        if (signature == 0)
            return false;
        const uint32_t load_pc = loads.back();
        loads.pop_back();
        const ski::bc::Instr &load_ins = ir.code[load_pc];
        const ski::bc::Op load_op = static_cast<ski::bc::Op>(load_ins.op);
        if ((load_op != ski::bc::Op::LoadGlobal &&
             load_op != ski::bc::Op::LoadName) ||
            load_ins.b >= ir.consts.size())
            return false;
        jit_scalar_direct_site site;
        site.load_pc = load_pc;
        site.call_pc = static_cast<uint32_t>(pc);
        site.load_slot = load_op == ski::bc::Op::LoadGlobal
                             ? load_ins.a
                             : UINT32_MAX;
        site.name_index = load_ins.b;
        site.desc = &desc;
        site.signature = signature;
        out.push_back(site);
    }
    return loads.empty();
}

} // namespace

bool can_compile_scalar(const ski::bc::BytecodeIr &ir, bool top_level,
                        bool pattern_frame) {
    if (top_level || pattern_frame || !ir.scalar_plan.eligible)
        return false;
    uint32_t method_fields = 0;
    const bool flattened_method =
        ski::bc::scalar_plan_flattened_method(
            ir, ir.scalar_plan, method_fields);
    if (ir.is_method && !flattened_method)
        return false;
    if (ir.variadic || ir.is_generator ||
        ir.inout_receiver || ir.has_closures || ir.uses_defers ||
        ir.uses_handlers || ir.uses_names || ir.may_need_type_env ||
        ir.nparams != ir.required_params ||
        !ir.upvalues.empty() || !ir.param_patterns.empty() ||
        ir.fast_frame_blocked)
        return false;
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;
    if (plan.version != 1 || plan.ops.size() != ir.code.size() ||
        (flattened_method &&
         plan.params.size() != method_fields + ir.nparams - 1) ||
        (!flattened_method && plan.params.size() != ir.nparams) ||
        plan.slots.size() != ir.slots.size() ||
        ir.stack_depth.size() < ir.code.size())
        return false;
    if (plan.return_kind == ski::bc::ScalarKind::None)
        return false;
    for (const ski::bc::ScalarParamInfo &param : plan.params) {
        if (param.kind == ski::bc::ScalarKind::None)
            return false;
    }
    for (std::size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::ScalarOpInfo &info = plan.ops[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        switch (op) {
            case ski::bc::Op::Nop:
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
            case ski::bc::Op::LoadNull:
            case ski::bc::Op::Pop:
            case ski::bc::Op::Dup:
            case ski::bc::Op::Swap:
            case ski::bc::Op::Neg:
            case ski::bc::Op::BitNot:
            case ski::bc::Op::Not:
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
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::ClearSlot:
            case ski::bc::Op::Return:
                break;
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::LoadName: {
                const bool self_load =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_load =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_load == direct_load ||
                    ins.b >= ir.consts.size() ||
                    ir.consts[ins.b].kind !=
                        ski::bc::ConstantKind::Name)
                    return false;
                break;
            }
            case ski::bc::Op::Call:
            case ski::bc::Op::TailCall: {
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call ||
                    (ins.flags & (1u | 2u | 4u | 8u)) != 0)
                    return false;
                if (self_call) {
                    if (ins.b != ir.nparams)
                        return false;
                } else {
                    if (ins.a >= ir.call_descs.size() ||
                        !ir.call_descs[ins.a].scalar_direct)
                        return false;
                }
                break;
            }
            case ski::bc::Op::LoadConst: {
                if (ins.b >= ir.consts.size())
                    return false;
                uint64_t bits = 0;
                if (!scalar_constant_bits(ir.consts[ins.b],
                                          info.result_kind, bits))
                    return false;
                break;
            }
            case ski::bc::Op::GetIndexBaseCached: {
                if (ins.b >= ir.index_ops.size() ||
                    info.result_kind == ski::bc::ScalarKind::None)
                    return false;
                const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
                if (desc.base_kind != ski::bc::IndexBaseKind::Global ||
                    desc.fields.size() != 1 || desc.fields[0] ||
                    (!desc.slices.empty() && desc.slices[0]) ||
                    desc.const_key >= ir.consts.size() ||
                    ir.consts[desc.const_key].kind !=
                        ski::bc::ConstantKind::Value ||
                    !ir.consts[desc.const_key].value)
                    return false;
                const value_t *key = ir.consts[desc.const_key].value.get();
                if (!key ||
                    (key->type != T_int && key->type != T_float &&
                     key->type != T_bool && key->type != T_char &&
                     key->type != T_byte && key->type != T_string))
                    return false;
                break;
            }
            case ski::bc::Op::LoadParam:
            case ski::bc::Op::StoreParam:
            case ski::bc::Op::CompoundParam:
            case ski::bc::Op::IncDecParam:
                if (ins.b >= ir.nparams)
                    return false;
                break;
            case ski::bc::Op::LoadSlot:
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::DefineSlot:
            case ski::bc::Op::CompoundSlot:
            case ski::bc::Op::IncDecSlot:
                if (ins.b >= ir.slots.size())
                    return false;
                break;
            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                if (left >= ir.slots.size() ||
                    right >= ir.slots.size() ||
                    dest >= ir.slots.size())
                    return false;
                break;
            }
            case ski::bc::Op::BinarySlotConst: {
                if (ins.a >= ir.slots.size() ||
                    ins.b >= ir.consts.size())
                    return false;
                uint64_t bits = 0;
                if (!scalar_constant_bits(ir.consts[ins.b],
                                          info.rhs_kind, bits))
                    return false;
                break;
            }
            default:
                return false;
        }
        if (ir.stack_depth[pc] < 0)
            return false;
    }
    std::vector<jit_scalar_direct_site> direct_sites;
    if (!analyze_jit_scalar_direct_sites(ir, direct_sites))
        return false;
    return true;
}

bool can_compile_scalar_ir(const ski::bc::BytecodeIr &ir) {
    return jit_scalar_fastpath_enabled() &&
           can_compile_scalar(ir, false, false);
}

constexpr int kScalarScratchSlots = 1;

#if defined(__x86_64__) || defined(_M_X64)

JitCode *compile_generic(const ski::bc::BytecodeIr &ir, bool top_level,
                         bool pattern_frame) {
    if (!available() || !can_compile(ir, top_level, pattern_frame))
        return nullptr;
    for (const ski::bc::CallDesc &desc : ir.call_descs) {
        if (!desc.method_name.empty())
            return nullptr; /* method spread calls stay on the VM path */
    }
    if (ir.call_method_ic.size() < ir.code.size())
        ir.call_method_ic.resize(ir.code.size());
    if (ir.call_ic.size() < ir.code.size())
        ir.call_ic.resize(ir.code.size());
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ir.code[pc].op);
        if (op != ski::bc::Op::Call && op != ski::bc::Op::CallMethod)
            continue;
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc();
        if (op == ski::bc::Op::Call) {
            ir.call_ic[pc].line = loc.line;
            ir.call_ic[pc].column = loc.column;
        } else {
            ir.call_method_ic[pc].line = loc.line;
            ir.call_method_ic[pc].column = loc.column;
        }
    }
    if (ir.member_ic.size() < ir.consts.size())
        ir.member_ic.resize(ir.consts.size());
    if (ir.index_write_ic.size() < ir.index_ops.size())
        ir.index_write_ic.resize(ir.index_ops.size());
    if (ir.global_ic.size() < ir.code.size())
        ir.global_ic.resize(ir.code.size());

    asmjit::JitRuntime &rt = runtime_state().runtime;
    asmjit::CodeHolder code;
    if (code.init(rt.environment(), rt.cpu_features()) != asmjit::kErrorOk)
        return nullptr;

    asmjit::StringLogger logger;
    const bool dump = read_bool_env("SKI_JIT_DUMP", false);
    if (dump)
        code.set_logger(&logger);

    asmjit::x86::Assembler a(&code);

    std::vector<asmjit::Label> labels(ir.code.size());
    for (asmjit::Label &label : labels)
        label = a.new_label();
    const asmjit::Label end_label = a.new_label();
    const asmjit::Label abort_label = a.new_label();
    const asmjit::Label epilogue_label = a.new_label();

    /* Bytecode targets of PUSH_*_HANDLER, used by the abort trampoline. */
    std::vector<uint32_t> handler_targets;
    std::vector<int> handler_depths;
    std::vector<asmjit::Label> handler_dispatch;
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::PushFailHandler &&
            op != ski::bc::Op::PushRecoverHandler)
            continue;
        if (std::find(handler_targets.begin(), handler_targets.end(),
                      ins.b) != handler_targets.end())
            continue;
        handler_targets.push_back(ins.b);
        /* The handler is entered with the raised value on the stack; the
         * verifier does not model that edge, so derive the depth from the
         * push site instead of stack_depth[target]. */
        handler_depths.push_back(
            pc < ir.stack_depth.size() ? ir.stack_depth[pc] + 1 : 0);
        handler_dispatch.push_back(a.new_label());
    }

    /*
     * The VM polls g_interrupted every 1024 instructions.  Generated code
     * must do the same at loop headers, otherwise a JIT-compiled tight loop
     * cannot be stopped with Ctrl-C.  A poll at the header (instead of at
     * the branching instruction) also avoids clobbering flags that CmpJump
     * carries into its conditional branch.  Self tail calls jump back to pc 0
     * without a bytecode branch, so mark that header as well.
     */
    std::vector<bool> poll_at(labels.size(), false);
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Jump:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
                if (ins.b < labels.size() && ins.b <= pc)
                    poll_at[ins.b] = true;
                break;
            case ski::bc::Op::TailCall:
                if (!ir.code.empty())
                    poll_at[0] = true;
                break;
            default:
                break;
        }
    }

    const uint32_t iter_count =
        static_cast<uint32_t>(ir.iters.size());
    /* 32 bytes per iterator: index, count, flags, padding. */
    const int iter_stride = 32;
    const int iter_bytes = static_cast<int>(iter_count) * iter_stride;
    /* StoreBackPlace/StoreResultBackPlace use temporary operand slots above
     * the verifier-computed stack depth.  Reserve only the scratch actually
     * needed so simple frames stay small. */
    uint32_t store_back_scratch = 0;
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::StoreBackPlace &&
            op != ski::bc::Op::StoreResultBackPlace)
            continue;
        if (ins.b >= ir.store_back_descs.size())
            continue;
        uint32_t index_desc = ir.store_back_descs[ins.b].index_desc;
        if (index_desc >= ir.index_ops.size())
            continue;
        uint32_t needed = static_cast<uint32_t>(
            ir.index_ops[index_desc].fields.size()) + 1;
        if (needed > store_back_scratch)
            store_back_scratch = needed;
    }
    const uint32_t value_count =
        ir.nparams + static_cast<uint32_t>(ir.slots.size()) +
        ir.max_stack + iter_count + store_back_scratch;
    const int values_low =
        kHeaderSize + iter_bytes + static_cast<int>(value_count) * 8;
    const int frame_size = (values_low + 15) & ~15;
    const bool simple_prologue =
        !ir.may_need_type_env && !ir.has_closures &&
        !ir.uses_names && !ir.uses_handlers && !ir.uses_defers;
    const bool simple_epilogue =
        !ir.uses_defers && !ir.has_closures &&
        !ir.uses_handlers && !ir.may_need_type_env;
#if defined(_WIN32)
    /* Windows stack probing is only needed for large frames; fall back to VM. */
    if (frame_size > 3072)
        return nullptr;
#endif

    auto value_off = [&](uint32_t index) -> int {
        return -values_low + static_cast<int>(index) * 8;
    };
    auto param_off = [&](uint32_t index) -> int {
        return value_off(index);
    };
    auto slot_off = [&](uint32_t index) -> int {
        return value_off(ir.nparams + index);
    };
    auto stack_off = [&](int depth) -> int {
        return value_off(ir.nparams +
                         static_cast<uint32_t>(ir.slots.size()) +
                         static_cast<uint32_t>(depth));
    };
    /*
     * Iterator state lives in the frame header, directly below the fixed
     * header fields; the iterable value itself is kept in a hidden value slot
     * (see `stack_off(max_stack + index)`) so the existing frame root covers
     * it.
     */
    auto iter_state_off = [&](uint32_t index) -> int {
        return -(kHeaderSize + static_cast<int>(index) * iter_stride + 8);
    };
    auto target_label = [&](uint32_t target) -> asmjit::Label {
        return target < labels.size() ? labels[target] : end_label;
    };
    auto call_addr = [&](uint64_t address) {
        a.mov(asmjit::x86::r11, asmjit::imm(address));
        a.call(asmjit::x86::r11);
    };
    auto push_reg = [&](int depth, const asmjit::x86::Gp &reg) {
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                     stack_off(depth)),
              reg);
    };
    auto clear_slot = [&](int depth) {
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                     stack_off(depth)),
              asmjit::imm(0));
    };
    /*
     * Consume an operand known to be an int.  Interned small ints need no
     * work; allocate a branch around the helper for the uncommon case.
     */
    auto free_int_slot = [&](int depth) {
        asmjit::Label skip = a.new_label();
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, stack_off(depth)));
        a.cmp(asmjit::x86::byte_ptr(
                  asmjit::x86::rdi,
                  static_cast<int>(offsetof(int_value_t, interned))),
              asmjit::imm(0));
        a.jne(skip);
        call_addr(fn_address(&ski_jit_free));
        a.bind(skip);
        clear_slot(depth);
    };
    auto slot_accepts_int_fast_path = [&](uint32_t index) {
        if (index >= ir.slots.size())
            return false;
        const ski::bc::SlotDesc &slot = ir.slots[index];
        if (slot.is_const)
            return false;
        if (slot.type.kind == TYPE_ANY)
            return true;
        return slot.type.kind == TYPE_INT && !slot.type.nullable &&
               slot.type.arity == 0 && slot.type.detail == nullptr;
    };

    /* Prologue. */
    a.push(asmjit::x86::rbp);
    a.mov(asmjit::x86::rbp, asmjit::x86::rsp);
    a.sub(asmjit::x86::rsp, frame_size);
#if defined(_WIN32)
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kSavedRdiOff),
          asmjit::x86::rdi);
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kSavedRsiOff),
          asmjit::x86::rsi);
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff),
          asmjit::x86::rcx);
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff),
          asmjit::x86::rdx);
#else
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff),
          asmjit::x86::rdi);
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff),
          asmjit::x86::rsi);
#endif
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kResultOff),
          asmjit::imm(0));
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kStatusOff),
          asmjit::imm(0));
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kRootMarkOff),
          asmjit::imm(static_cast<int64_t>(-1)));
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kCellMarkOff),
          asmjit::imm(static_cast<int64_t>(-1)));
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kHandlerMarkOff),
          asmjit::imm(static_cast<int64_t>(-1)));
    if (ir.may_need_type_env) {
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTypeEnvMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
    }
    a.xor_(asmjit::x86::eax, asmjit::x86::eax);
    for (uint32_t i = 0; i < value_count; ++i)
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                     value_off(i)),
              asmjit::x86::rax);
    for (uint32_t i = 0; i < iter_count * 4; ++i)
        a.mov(asmjit::x86::qword_ptr(
                  asmjit::x86::rbp, -(kHeaderSize + 8 + (int)i * 8)),
              asmjit::x86::rax);
    for (uint32_t i = 0; i < ir.nparams; ++i) {
#if defined(_WIN32)
        a.mov(asmjit::x86::rax,
              asmjit::x86::ptr(asmjit::x86::r8, i * 8));
#else
        a.mov(asmjit::x86::rax,
              asmjit::x86::ptr(asmjit::x86::rdx, i * 8));
#endif
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                     param_off(i)),
              asmjit::x86::rax);
    }

    a.mov(asmjit::x86::rdi,
          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
    a.mov(asmjit::x86::rsi,
          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
#if defined(_WIN32)
    /* Native args arrive in r8/r9; map them to SysV rdx/rcx for the helper. */
    a.mov(asmjit::x86::rdx, asmjit::x86::r8);
    a.mov(asmjit::x86::rcx, asmjit::x86::r9);
#endif
    if (simple_prologue) {
        a.lea(asmjit::x86::r8,
              asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
        a.mov(asmjit::x86::r9d, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_enter_frame));
    } else {
        if (ir.may_need_type_env)
            a.lea(asmjit::x86::r8,
                  asmjit::x86::ptr(asmjit::x86::rbp, -kTypeEnvMarkOff));
        else
            a.xor_(asmjit::x86::r8, asmjit::x86::r8);
        call_addr(fn_address(&ski_jit_enter));
    }
    a.test(asmjit::x86::eax, asmjit::x86::eax);
    a.jz(abort_label);
    if (pattern_frame) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
        a.lea(asmjit::x86::rsi,
              asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
        a.mov(asmjit::x86::edx, asmjit::imm(ir.nparams));
        call_addr(fn_address(&ski_jit_bind_patterns));
        a.test(asmjit::x86::eax, asmjit::x86::eax);
        a.jz(abort_label);
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_frame_scope_pushed));
    } else if ((ir.has_closures || ir.uses_names ||
                ir.uses_handlers) &&
               !top_level) {
        /* Name-based locals and closure creation both resolve through the
         * live scope chain, so such frames need their own scope.  Top-level
         * code deliberately runs in the global scope. */
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
        call_addr(fn_address(&ski_jit_push_frame_scope));
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_frame_scope_pushed));
    }
    if (ir.has_closures || ir.uses_defers) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_push_cell_mark));
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kCellMarkOff),
              asmjit::x86::rax);
    }
    if (ir.uses_handlers) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_push_handler_mark));
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kHandlerMarkOff),
              asmjit::x86::rax);
    }
    if (ir.uses_defers) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_enter_defer_frame));
    }
    if (simple_prologue) {
        a.mov(asmjit::x86::r10,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.mov(asmjit::x86::rax,
              asmjit::x86::qword_ptr(
                  asmjit::x86::r10,
                  static_cast<int>(offsetof(
                      ski::jit::thread_state, frame_root_mark))));
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kRootMarkOff),
              asmjit::x86::rax);
    } else {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.lea(asmjit::x86::rsi,
              asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
        a.mov(asmjit::x86::edx, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_push_roots));
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kRootMarkOff),
              asmjit::x86::rax);
    }
    a.jmp(ir.code.empty() ? end_label : labels[0]);
    const std::vector<uint8_t> cmp_targets =
        jit_collect_branch_targets(ir);
    const std::vector<uint8_t> discard_results =
        jit_collect_discard_results(ir, cmp_targets);
    const std::vector<JitSlotCopyElision> slot_copy_elisions =
        jit_detect_slot_copy_elisions(ir, cmp_targets);
    JitFusedGlobalCall active_fused_global;
    JitFusedMethodCall active_fused_method;
    JitFusedGlobalLiteralCall active_fused_global_literal;

    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
    auto emit_generic_x86_0 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Nop:
                break;

            case ski::bc::Op::LoadNull:
                call_addr(fn_address(&ski_jit_null));
                push_reg(depth, asmjit::x86::rax);
                break;

            case ski::bc::Op::LoadConst: {
                const ski::bc::Constant &constant = ir.consts[ins.b];
                const value_t *value = constant.value.get();
                bool shared_singleton = false;
                if (value) {
                    if (value->type == T_int)
                        shared_singleton =
                            ((const int_value_t *)value)->interned;
                    else if (value->type == T_bool ||
                             value->type == T_null)
                        shared_singleton = true;
                }
                if (shared_singleton) {
                    a.mov(asmjit::x86::rax,
                          asmjit::imm(fn_address(value)));
                    push_reg(depth, asmjit::x86::rax);
                } else if (value && value->type == T_int) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(((const int_value_t *)value)->value));
                    call_addr(fn_address(&ski_jit_int));
                    push_reg(depth, asmjit::x86::rax);
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(value)));
                    call_addr(fn_address(&ski_jit_dup));
                    push_reg(depth, asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                break;
            }

            case ski::bc::Op::LoadParam: {
                const asmjit::Label slow_load = a.new_label();
                const asmjit::Label copy_int = a.new_label();
                const asmjit::Label load_done = a.new_label();
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             param_off(ins.b)));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(slow_load);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax),
                      asmjit::imm(T_int));
                a.jne(slow_load);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.je(copy_int);
                push_reg(depth, asmjit::x86::rax);
                a.jmp(load_done);
                a.bind(copy_int);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(
                              offsetof(int_value_t, value))));
                call_addr(fn_address(&ski_jit_int));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.jmp(load_done);
                a.bind(slow_load);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             param_off(ins.b)));
                call_addr(fn_address(&ski_jit_dup));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.bind(load_done);
                break;
            }

            case ski::bc::Op::StoreParam: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       param_off(ins.b)));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::r8d,
                      asmjit::imm((ins.b == 0 && ir.is_method &&
                                   !ir.inout_receiver)
                                      ? 1
                                      : 0));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                   ? fn_address(
                                         &ski_jit_store_param_exact_consumed)
                                   : fn_address(
                                         &ski_jit_store_param_consumed));
                    clear_slot(value_depth);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                   ? fn_address(&ski_jit_store_param_exact)
                                   : fn_address(&ski_jit_store_param));
                    clear_slot(value_depth);
                    push_reg(value_depth, asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::LoadGlobal: {
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label hit = a.new_label();
                const asmjit::Label do_dup = a.new_label();
                const asmjit::Label interned = a.new_label();
                a.mov(asmjit::x86::r8,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::r8,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r8,
                          static_cast<int>(
                              offsetof(ski::jit::thread_state, ctx))));
                a.mov(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r8,
                          static_cast<int>(
                              offsetof(eval_context, scopes) +
                              offsetof(scope_context, global_scope_raw))));
                a.mov(asmjit::x86::rax, asmjit::imm(cache_addr));
                a.cmp(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::bc::GlobalAccessCacheEntry, owner))));
                a.jne(slow);
                a.mov(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r8,
                          static_cast<int>(
                              offsetof(eval_context, scopes) +
                              offsetof(scope_context, global_generation))));
                a.cmp(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::bc::GlobalAccessCacheEntry,
                              generation))));
                a.jne(slow);
                a.mov(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::bc::GlobalAccessCacheEntry, symbol))));
                a.test(asmjit::x86::r9, asmjit::x86::r9);
                a.jz(slow);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::r9,
                          static_cast<int>(
                              offsetof(struct symbol, is_uninitialized))),
                      asmjit::imm(0));
                a.jne(slow);
                a.mov(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r9,
                          static_cast<int>(offsetof(struct symbol, val))));
                a.test(asmjit::x86::r9, asmjit::x86::r9);
                a.jz(slow);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r9),
                      asmjit::imm(T_int));
                a.jne(do_dup);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::r9,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.jne(interned);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r9,
                          static_cast<int>(
                              offsetof(int_value_t, value))));
                call_addr(fn_address(&ski_jit_int));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.jmp(hit);
                a.bind(do_dup);
                a.mov(asmjit::x86::rdi, asmjit::x86::r9);
                call_addr(fn_address(&ski_jit_dup));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.jmp(hit);
                a.bind(interned);
                a.mov(asmjit::x86::rax, asmjit::x86::r9);
                a.jmp(hit);
                a.bind(slow);
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rcx, asmjit::imm(cache_addr));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_global_cached));
                a.bind(hit);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                push_reg(depth, asmjit::x86::rax);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_1 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::LoadName:
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_name));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;

            case ski::bc::Op::StoreName: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_name_exact_consumed)
                                  : fn_address(&ski_jit_store_name_consumed));
                    clear_slot(value_depth);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_name_exact)
                                  : fn_address(&ski_jit_store_name));
                    clear_slot(value_depth);
                    push_reg(value_depth, asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::CompoundName: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::ecx, asmjit::imm(ins.flags));
                a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_compound_name_consumed)
                              : fn_address(&ski_jit_compound_name));
                clear_slot(value_depth);
                if (!discard_result)
                    push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::IncDecName: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.a ? 1 : -1));
                a.mov(asmjit::x86::ecx,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_name_consumed)
                              : fn_address(&ski_jit_incdec_name));
                if (discard_result)
                    clear_slot(depth);
                else
                    push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::CheckRedefine:
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_check_redefine));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jz(abort_label);
                break;

            case ski::bc::Op::DefineName: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rcx, asmjit::imm(pack_loc(loc)));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                               ? fn_address(&ski_jit_define_name_exact)
                               : fn_address(&ski_jit_define_name));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::IterNew: {
                const int value_depth = depth - 1;
                const uint32_t desc_index = ins.a;
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(
                          asmjit::x86::rbp,
                          stack_off(static_cast<int>(ir.max_stack) +
                                    static_cast<int>(desc_index))));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       iter_state_off(desc_index)));
                a.mov(asmjit::x86::rdx,
                      asmjit::imm(fn_address(&ir.iters[desc_index])));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_iter_new));
                clear_slot(value_depth);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::IterNext: {
                const uint32_t desc_index = ins.a;
                const ski::bc::IterDesc &desc = ir.iters[desc_index];
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(
                          asmjit::x86::rbp,
                          stack_off(static_cast<int>(ir.max_stack) +
                                    static_cast<int>(desc_index))));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       iter_state_off(desc_index)));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       slot_off(desc.key_slot)));
                if (desc.two_vars)
                    a.lea(asmjit::x86::rcx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(desc.value_slot)));
                else
                    a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                a.mov(asmjit::x86::r8,
                      asmjit::imm(fn_address(&desc)));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_iter_next));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.js(abort_label);
                a.jnz(target_label(ins.b));
                break;
            }

            case ski::bc::Op::IterEnd:
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(
                          asmjit::x86::rbp,
                          stack_off(static_cast<int>(ir.max_stack) +
                                    static_cast<int>(ins.a))));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       iter_state_off(ins.a)));
                call_addr(fn_address(&ski_jit_iter_end));
                break;

            case ski::bc::Op::StoreGlobal: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label result = a.new_label();
                if (discard_result) {
                    const asmjit::Label store_done = a.new_label();
                    const asmjit::Label free_old = a.new_label();
                    const asmjit::Label type_ok = a.new_label();
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.test(asmjit::x86::rdx, asmjit::x86::rdx);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdx),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(offsetof(
                                  ski::jit::thread_state, ctx))));
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(
                                  offsetof(eval_context, scopes) +
                                  offsetof(scope_context,
                                           global_scope_raw))));
                    a.mov(asmjit::x86::rax,
                          asmjit::imm(cache_addr));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  owner))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(
                                  offsetof(eval_context, scopes) +
                                  offsetof(scope_context,
                                           global_generation))));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  generation))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  symbol))));
                    a.test(asmjit::x86::r10, asmjit::x86::r10);
                    a.jz(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, is_const))),
                          asmjit::imm(0));
                    a.jne(slow);
                    a.mov(asmjit::x86::r11d,
                          asmjit::x86::dword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, type) +
                                  offsetof(struct type_constraint,
                                           kind))));
                    a.cmp(asmjit::x86::r11d, asmjit::imm(TYPE_ANY));
                    a.je(type_ok);
                    a.cmp(asmjit::x86::r11d, asmjit::imm(TYPE_INT));
                    a.jne(slow);
                    a.bind(type_ok);
                    a.mov(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, val))));
                    a.test(asmjit::x86::r11, asmjit::x86::r11);
                    a.jz(store_done);
                    a.cmp(asmjit::x86::r11, asmjit::x86::rdx);
                    a.je(store_done);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r11),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r11,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(store_done);
                    a.bind(free_old);
                    a.mov(asmjit::x86::rdi, asmjit::x86::r11);
                    call_addr(fn_address(&ski_jit_free));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.mov(asmjit::x86::rax,
                          asmjit::imm(cache_addr));
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  symbol))));
                    a.bind(store_done);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, val))),
                          asmjit::x86::rdx);
                    a.mov(asmjit::x86::rax, asmjit::imm(1));
                    a.jmp(result);
                }
                a.bind(slow);
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::r8, asmjit::imm(cache_addr));
                a.mov(asmjit::x86::r9,
                      asmjit::imm(pack_loc(loc)));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_global_exact_consumed_cached)
                                  : fn_address(
                                        &ski_jit_store_global_consumed_cached));
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_global_exact_cached)
                                  : fn_address(
                                        &ski_jit_store_global_cached));
                }
                a.bind(result);
                clear_slot(value_depth);
                if (discard_result) {
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                } else {
                    push_reg(value_depth, asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_2 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundGlobal: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const char op = static_cast<char>(
                    ins.flags & ~ski::bc::kInstrFlagBinaryAssign);
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label result = a.new_label();
                if (op == '+' || op == '-') {
                    const asmjit::Label type_ok = a.new_label();
                    const asmjit::Label try_rhs = a.new_label();
                    const asmjit::Label reuse_old_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(offsetof(
                                  ski::jit::thread_state, ctx))));
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(
                                  offsetof(eval_context, scopes) +
                                  offsetof(scope_context,
                                           global_scope_raw))));
                    a.mov(asmjit::x86::rax,
                          asmjit::imm(cache_addr));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  owner))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(
                                  offsetof(eval_context, scopes) +
                                  offsetof(scope_context,
                                           global_generation))));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  generation))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  symbol))));
                    a.test(asmjit::x86::r10, asmjit::x86::r10);
                    a.jz(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(offsetof(
                                  struct symbol, is_const))),
                          asmjit::imm(0));
                    a.jne(slow);
                    a.mov(asmjit::x86::r11d,
                          asmjit::x86::dword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, type) +
                                  offsetof(struct type_constraint,
                                           kind))));
                    a.cmp(asmjit::x86::r11d, asmjit::imm(TYPE_ANY));
                    a.je(type_ok);
                    a.cmp(asmjit::x86::r11d, asmjit::imm(TYPE_INT));
                    a.jne(slow);
                    a.bind(type_ok);
                    a.mov(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, val))));
                    a.test(asmjit::x86::r11, asmjit::x86::r11);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r11),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    a.mov(asmjit::x86::rcx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r11,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    if (op == '+')
                        a.add(asmjit::x86::rcx, asmjit::x86::rdx);
                    else
                        a.sub(asmjit::x86::rcx, asmjit::x86::rdx);
                    a.jo(slow);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kStatusOff),
                          asmjit::x86::rcx);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r11,
                              static_cast<int>(
                                  offsetof(int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(try_rhs);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::r11,
                              static_cast<int>(
                                  offsetof(int_value_t, value))),
                          asmjit::x86::rcx);
                    a.cmp(asmjit::x86::rdi, asmjit::x86::r11);
                    a.je(reuse_old_ready);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(reuse_old_ready);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kResultOff),
                          asmjit::x86::r11);
                    call_addr(fn_address(&ski_jit_free));
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kResultOff));
                    a.jmp(hit);
                    a.bind(reuse_old_ready);
                    a.mov(asmjit::x86::rax, asmjit::x86::r11);
                    a.jmp(hit);
                    a.bind(try_rhs);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(alloc_new);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))),
                          asmjit::x86::rcx);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, val))),
                          asmjit::x86::rdi);
                    a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                    a.jmp(hit);
                    a.bind(alloc_new);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rcx);
                    call_addr(fn_address(&ski_jit_int));
                    a.mov(asmjit::x86::r10,
                          asmjit::imm(cache_addr));
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(offsetof(
                                  ski::bc::GlobalAccessCacheEntry,
                                  symbol))));
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(
                                  offsetof(struct symbol, val))),
                          asmjit::x86::rax);
                    a.bind(hit);
                    if (!discard_result) {
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                    }
                    a.jmp(result);
                }
                a.bind(slow);
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi,
                      asmjit::imm(static_cast<uint32_t>(ins.a) |
                                  (static_cast<uint32_t>(ins.flags)
                                   << 16)));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::r8, asmjit::imm(cache_addr));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(
                                    &ski_jit_compound_global_consumed_cached)
                              : fn_address(
                                    &ski_jit_compound_global_cached));
                a.bind(result);
                clear_slot(value_depth);
                if (!discard_result)
                    push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_3 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::IncDecGlobal: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::ecx,
                      asmjit::imm((ins.flags & 2) ? 1 : -1));
                a.mov(asmjit::x86::r8d,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_global_consumed)
                              : fn_address(&ski_jit_incdec_global));
                if (discard_result)
                    clear_slot(depth);
                else
                    push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::Closure: {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::rdx,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::ecx, asmjit::imm(ins.b));
                a.lea(asmjit::x86::r8,
                      asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_closure));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::LoadUpvalue:
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_upvalue));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;

            case ski::bc::Op::StoreUpvalue: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                 ? fn_address(&ski_jit_store_upvalue_exact)
                                 : fn_address(&ski_jit_store_upvalue));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::CompoundUpvalue: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.flags));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_compound_upvalue));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::IncDecUpvalue:
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.a ? 1 : -1));
                a.mov(asmjit::x86::ecx,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_incdec_upvalue));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;

            case ski::bc::Op::LoadSlot: {
                asmjit::Label slow = a.new_label();
                asmjit::Label interned = a.new_label();
                asmjit::Label alloc_big = a.new_label();
                asmjit::Label alloc_slow = a.new_label();
                asmjit::Label alloc_done = a.new_label();
                asmjit::Label done = a.new_label();
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             slot_off(ins.b)));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(slow);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax),
                      asmjit::imm(T_int));
                a.jne(slow);
                a.mov(asmjit::x86::r10,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(
                              offsetof(int_value_t, value))));
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.jne(interned);
                a.lea(asmjit::x86::rax,
                      asmjit::x86::ptr(asmjit::x86::r10, 512));
                a.mov(asmjit::x86::r11,
                      asmjit::imm(kSmallIntMax - kSmallIntMin + 1));
                a.cmp(asmjit::x86::rax, asmjit::x86::r11);
                a.jae(alloc_big);
                a.mov(asmjit::x86::r11,
                      asmjit::imm(fn_address(&g_small_int_values)));
                a.mov(asmjit::x86::r11,
                      asmjit::x86::qword_ptr(asmjit::x86::r11));
                a.test(asmjit::x86::r11, asmjit::x86::r11);
                a.jz(alloc_slow);
                a.lea(asmjit::x86::rax,
                      asmjit::x86::ptr(asmjit::x86::rax,
                                       asmjit::x86::rax, 1));
                a.lea(asmjit::x86::rax,
                      asmjit::x86::ptr(asmjit::x86::r11,
                                       asmjit::x86::rax, 3));
                a.jmp(alloc_done);
                a.bind(alloc_big);
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              free_int_head_slot))));
                a.mov(asmjit::x86::r11,
                      asmjit::x86::qword_ptr(asmjit::x86::rdi));
                a.test(asmjit::x86::r11, asmjit::x86::r11);
                a.jz(alloc_slow);
                a.mov(asmjit::x86::r8,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::r11,
                          static_cast<int>(offsetof(int_value_t, value))));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rdi),
                      asmjit::x86::r8);
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              free_int_count_slot))));
                a.mov(asmjit::x86::r8,
                      asmjit::x86::qword_ptr(asmjit::x86::rdi));
                a.sub(asmjit::x86::r8, asmjit::imm(1));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rdi),
                      asmjit::x86::r8);
                a.mov(asmjit::x86::rax, asmjit::x86::r11);
                a.mov(asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(int_value_t, value))),
                      asmjit::x86::r10);
                a.jmp(alloc_done);
                a.bind(alloc_slow);
                a.mov(asmjit::x86::rdi, asmjit::x86::r10);
                call_addr(fn_address(&ski_jit_int));
                a.bind(alloc_done);
                push_reg(depth, asmjit::x86::rax);
                a.jmp(done);
                a.bind(interned);
                push_reg(depth, asmjit::x86::rax);
                a.jmp(done);
                a.bind(slow);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             slot_off(ins.b)));
                a.mov(asmjit::x86::esi, asmjit::imm(loc.line));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_slot));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.bind(done);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_4 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::DefineSlot: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    (ins.flags & ski::bc::kInstrFlagStoreExact) == 0 &&
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                asmjit::Label slow = a.new_label();
                asmjit::Label done = a.new_label();
                if (int_fast) {
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(value_depth)));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jnz(slow);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)),
                          asmjit::x86::rax);
                    clear_slot(value_depth);
                    if (!discard_result) {
                        call_addr(fn_address(&ski_jit_null));
                        push_reg(value_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                    a.jmp(done);
                }
                a.bind(slow);
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir.slots[ins.b])));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp, stack_off(value_depth)));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       slot_off(ins.b)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                              ? fn_address(&ski_jit_define_slot_exact)
                              : fn_address(&ski_jit_define_slot));
                clear_slot(value_depth);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                if (!discard_result)
                    push_reg(value_depth, asmjit::x86::rax);
                a.bind(done);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::StoreSlot: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                asmjit::Label slow = a.new_label();
                asmjit::Label old_done = a.new_label();
                asmjit::Label old_freed = a.new_label();
                asmjit::Label free_slow = a.new_label();
                asmjit::Label same_result = a.new_label();
                asmjit::Label done = a.new_label();
                if (int_fast) {
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff),
                          asmjit::x86::r10);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kResultOff),
                          asmjit::x86::rax);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(old_done);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(old_freed);
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(offsetof(
                                  ski::jit::thread_state,
                                  free_int_count_slot))));
                    a.mov(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(asmjit::x86::r8));
                    a.cmp(asmjit::x86::r11,
                          asmjit::imm(kMaxFreeInts));
                    a.jae(free_slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  ski::jit::thread_state,
                                  free_int_head_slot))));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(asmjit::x86::r9));
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rsi);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::r9),
                          asmjit::x86::rdi);
                    a.add(asmjit::x86::r11, asmjit::imm(1));
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::r8),
                          asmjit::x86::r11);
                    a.jmp(old_freed);
                    a.bind(free_slow);
                    call_addr(fn_address(&ski_jit_free));
                    a.bind(old_freed);
                    a.bind(old_done);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kResultOff));
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)),
                          asmjit::x86::rax);
                    if (discard_result) {
                        clear_slot(value_depth);
                        a.jmp(done);
                    } else {
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.jmp(done);
                    }

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_slot_exact)
                                  : fn_address(&ski_jit_store_slot));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(value_depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        clear_slot(value_depth);
                        push_reg(value_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_slot_exact)
                                  : fn_address(&ski_jit_store_slot));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(value_depth);
                    } else {
                        clear_slot(value_depth);
                        push_reg(value_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_5 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundSlot: {
                const int value_depth = depth - 1;
                const char op = static_cast<char>(
                    ins.flags & ~ski::bc::kInstrFlagBinaryAssign);
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b) &&
                    (op == '+' || op == '-');
                asmjit::Label slow = a.new_label();
                asmjit::Label same_result = a.new_label();
                asmjit::Label done = a.new_label();
                if (int_fast) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)));
                    a.test(asmjit::x86::rsi, asmjit::x86::rsi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rsi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    if (op == '+')
                        a.add(asmjit::x86::rax, asmjit::x86::r10);
                    else
                        a.sub(asmjit::x86::rax, asmjit::x86::r10);
                    a.jo(slow);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff),
                          asmjit::x86::rax);
                    const asmjit::Label try_right = a.new_label();
                    const asmjit::Label left_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label replace_done = a.new_label();
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(try_right);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rax);
                    a.cmp(asmjit::x86::rsi, asmjit::x86::rdi);
                    a.je(left_ready);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(left_ready);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rsi);
                    call_addr(fn_address(&ski_jit_free));
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.jmp(replace_done);
                    a.bind(left_ready);
                    a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                    a.jmp(replace_done);
                    a.bind(try_right);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(alloc_new);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rax);
                    a.mov(asmjit::x86::rax, asmjit::x86::rsi);
                    a.jmp(replace_done);
                    a.bind(alloc_new);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)),
                          asmjit::x86::rax);
                    if (discard_result) {
                        clear_slot(value_depth);
                        a.jmp(done);
                    } else {
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.jmp(done);
                    }

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::ecx, asmjit::imm(ins.flags));
                    a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_compound_slot));
                    clear_slot(value_depth);
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        a.bind(done);
                    } else {
                        a.bind(done);
                        push_reg(value_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::ecx, asmjit::imm(ins.flags));
                    a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_compound_slot));
                    clear_slot(value_depth);
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                    } else {
                        push_reg(value_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::IncDecSlot: {
                const bool prefix = (ins.flags & 1) != 0;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                asmjit::Label slow = a.new_label();
                asmjit::Label same_result = a.new_label();
                asmjit::Label done = a.new_label();
                if (int_fast) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(ins.b)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    if (ins.a)
                        a.add(asmjit::x86::rax, asmjit::imm(1));
                    else
                        a.sub(asmjit::x86::rax, asmjit::imm(1));
                    a.jo(slow);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff),
                          asmjit::x86::rax);
                    if (discard_result) {
                        const asmjit::Label replace_alloc = a.new_label();
                        const asmjit::Label replace_store = a.new_label();
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(replace_alloc);
                        a.mov(asmjit::x86::rsi, asmjit::x86::rax);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))),
                              asmjit::x86::rsi);
                        a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                        a.jmp(replace_store);
                        a.bind(replace_alloc);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(replace_store);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, slot_off(ins.b)),
                              asmjit::x86::rax);
                        clear_slot(depth);
                        a.jmp(done);
                    } else if (!prefix) {
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, slot_off(ins.b)));
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, slot_off(ins.b)),
                              asmjit::x86::rax);
                        a.mov(asmjit::x86::rax, asmjit::x86::r10);
                        a.jmp(done);
                    } else {
                        const asmjit::Label replace_alloc =
                            a.new_label();
                        const asmjit::Label replace_store =
                            a.new_label();
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(replace_alloc);
                        a.mov(asmjit::x86::rsi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))),
                              asmjit::x86::rsi);
                        a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                        a.jmp(replace_store);
                        a.bind(replace_alloc);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(replace_store);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, slot_off(ins.b)),
                              asmjit::x86::rax);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.jmp(done);
                    }
                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::edx,
                          asmjit::imm(ins.a ? 1 : -1));
                    a.mov(asmjit::x86::ecx,
                          asmjit::imm(prefix ? 1 : 0));
                    a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_incdec_slot));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::edx,
                          asmjit::imm(ins.a ? 1 : -1));
                    a.mov(asmjit::x86::ecx,
                          asmjit::imm(prefix ? 1 : 0));
                    a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_incdec_slot));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_6 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundParam: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.lea(asmjit::x86::rcx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       param_off(ins.b)));
                a.mov(asmjit::x86::r8d, asmjit::imm(ins.flags));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_compound_param_consumed)
                              : fn_address(&ski_jit_compound_param));
                clear_slot(value_depth);
                if (!discard_result)
                    push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::IncDecParam: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::edx,
                      asmjit::imm(ins.a ? 1 : -1));
                a.mov(asmjit::x86::ecx,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.lea(asmjit::x86::r8,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       param_off(ins.b)));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_param_consumed)
                              : fn_address(&ski_jit_incdec_param));
                if (discard_result)
                    clear_slot(depth);
                else
                    push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::ClearSlot: {
                const bool plain_clear =
                    !ir.has_closures && !ir.uses_defers &&
                    !ir.uses_handlers;
                if (!plain_clear) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    call_addr(fn_address(&ski_jit_clear_slot));
                    break;
                }
                asmjit::Label skip = a.new_label();
                asmjit::Label free_it = a.new_label();
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             slot_off(ins.b)));
                a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                a.jz(skip);
                a.mov(asmjit::x86::qword_ptr(
                          asmjit::x86::rbp, slot_off(ins.b)),
                      asmjit::imm(0));
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                      asmjit::imm(T_int));
                a.jne(free_it);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::rdi,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.jne(skip);
                a.bind(free_it);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                break;
            }

            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                const char op = slot_op_char(ins.flags);
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    left < ir.slots.size() &&
                    right < ir.slots.size() &&
                    slot_accepts_int_fast_path(dest) &&
                    (op == '+' || op == '-');
                asmjit::Label slow = a.new_label();
                asmjit::Label old_done = a.new_label();
                asmjit::Label replace_alloc = a.new_label();
                asmjit::Label replace_done = a.new_label();
                asmjit::Label same_result = a.new_label();
                asmjit::Label done = a.new_label();
                if (int_fast) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(left)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(right)));
                    a.test(asmjit::x86::rsi, asmjit::x86::rsi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rsi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    if (op == '+')
                        a.add(asmjit::x86::rax,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rsi,
                                  static_cast<int>(
                                      offsetof(int_value_t, value))));
                    else
                        a.sub(asmjit::x86::rax,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rsi,
                                  static_cast<int>(
                                      offsetof(int_value_t, value))));
                    a.jo(slow);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff),
                          asmjit::x86::rax);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(dest)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(old_done);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.bind(old_done);
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(replace_alloc);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(replace_alloc);
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff));
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rsi);
                    a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                    a.jmp(replace_done);
                    a.bind(replace_alloc);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff));
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(dest)),
                          asmjit::x86::rax);
                    if (discard_result) {
                        clear_slot(depth);
                        a.jmp(done);
                    } else {
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kStatusOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.jmp(done);
                    }

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(left)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(right)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(dest)));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(&ir.slots[dest])));
                    a.mov(asmjit::x86::r8d, asmjit::imm(op));
                    a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(left)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(right)));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(dest)));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(&ir.slots[dest])));
                    a.mov(asmjit::x86::r8d, asmjit::imm(op));
                    a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_7 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::BinarySlotConst: {
                const uint32_t dest = ins.a;
                const char op = slot_op_char(ins.flags);
                const ski::bc::Constant &constant = ir.consts[ins.b];
                const value_t *constant_value = constant.value.get();
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    dest < ir.slots.size() &&
                    slot_accepts_int_fast_path(dest) &&
                    (op == '+' || op == '-') && constant_value &&
                    constant_value->type == T_int;
                if (int_fast) {
                    const long long rhs =
                        ((const int_value_t *)constant_value)->value;
                    asmjit::Label slow = a.new_label();
                    asmjit::Label same_result = a.new_label();
                    asmjit::Label done = a.new_label();
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 slot_off(dest)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    if (rhs != 0) {
                        a.mov(asmjit::x86::r10, asmjit::imm(rhs));
                        if (op == '+')
                            a.add(asmjit::x86::rax, asmjit::x86::r10);
                        else
                            a.sub(asmjit::x86::rax, asmjit::x86::r10);
                        a.jo(slow);
                    }
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kResultOff),
                          asmjit::x86::rax);
                    asmjit::Label old_interned = a.new_label();
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(old_interned);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))),
                          asmjit::x86::rax);
                    if (discard_result) {
                        clear_slot(depth);
                        a.jmp(done);
                    } else {
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_int));
                        push_reg(depth, asmjit::x86::rax);
                        a.jmp(done);
                    }
                    a.bind(old_interned);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_int));
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, slot_off(dest)),
                          asmjit::x86::rax);
                    if (discard_result) {
                        clear_slot(depth);
                        a.jmp(done);
                    } else {
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(
                                      offsetof(int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(same_result);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kResultOff));
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        push_reg(depth, asmjit::x86::rax);
                        a.jmp(done);
                    }

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 slot_off(dest)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(
                              ir.consts[ins.b].value.get())));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(dest)));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(&ir.slots[dest])));
                    a.mov(asmjit::x86::r8d, asmjit::imm(op));
                    a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary_const));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.bind(done);
                    }
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 slot_off(dest)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(
                              ir.consts[ins.b].value.get())));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(dest)));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(&ir.slots[dest])));
                    a.mov(asmjit::x86::r8d, asmjit::imm(op));
                    a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary_const));
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        push_reg(depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::NewList: {
                const int count = static_cast<int>(ins.b);
                const int first = depth - count;
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(first)));
                a.mov(asmjit::x86::esi, asmjit::imm(count));
                a.mov(asmjit::x86::edx,
                      asmjit::imm(static_cast<uint32_t>(ins.flags & 1)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_new_list));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                push_reg(first, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::NewDict: {
                const int count = static_cast<int>(ins.b);
                const int first = depth - count * 2;
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(first)));
                a.mov(asmjit::x86::esi, asmjit::imm(count));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_new_dict));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                push_reg(first, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum: {
                const ski::bc::ConstructDesc &desc =
                    ir.constructs[ins.b];
                const int count = static_cast<int>(desc.fields.size());
                const int first = depth - count;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(first)));
                if (static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::NewEnum)
                    call_addr(fn_address(&ski_jit_new_enum));
                else
                    call_addr(fn_address(&ski_jit_new_struct));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                push_reg(first, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetField: {
                const int container_depth = depth - 2;
                const int index_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(container_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(index_depth)));
                a.mov(asmjit::x86::edx,
                      asmjit::imm(static_cast<int>(ins.op) ==
                                          static_cast<int>(
                                              ski::bc::Op::GetField)
                                      ? 1
                                      : 0));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_index));
                clear_slot(container_depth);
                clear_slot(index_depth);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(container_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_8 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::GetFieldName: {
                const int value_depth = depth - 1;
                const std::string &name = ir.consts[ins.b].name;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::imm(fn_address(name.c_str())));
                if (ins.b < ir.member_ic.size()) {
                    a.mov(asmjit::x86::rdx,
                          asmjit::imm(fn_address(
                              &ir.member_ic[ins.b])));
                } else {
                    a.xor_(asmjit::x86::edx, asmjit::x86::edx);
                }
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_field_cached));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::GetFieldOrEnum: {
                const ski::bc::FieldOrEnumDesc &desc =
                    ir.field_or_enum[ins.b];
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.mov(asmjit::x86::esi, asmjit::imm(loc.line));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_field_or_enum));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::GetIndexBaseCached: {
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                const bool const_key = desc.const_key != UINT32_MAX;
                const int key_depth = depth - 1;
                const int result_depth = const_key ? depth : key_depth;
                const bool inline_field =
                    const_key && desc.fields.size() == 1 &&
                    desc.fields[0] &&
                    (desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                     desc.base_kind == ski::bc::IndexBaseKind::Param) &&
                    desc.read_cache < ir.index_read_ic.size();
                if (inline_field) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const ski::bc::IndexReadCacheEntry &cache =
                        ir.index_read_ic[desc.read_cache];
                    a.lea(asmjit::x86::r9,
                          asmjit::x86::ptr(
                              asmjit::x86::rbp,
                              desc.base_kind ==
                                      ski::bc::IndexBaseKind::Slot
                                  ? slot_off(desc.base_index)
                                  : param_off(desc.base_index)));
                    a.mov(asmjit::x86::r10,
                          asmjit::x86::qword_ptr(asmjit::x86::r9));
                    a.test(asmjit::x86::r10, asmjit::x86::r10);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10, 0),
                          asmjit::imm(T_struct));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(fn_address(&cache)));
                    a.mov(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(offsetof(
                                  struct struct_value_t, def))));
                    a.cmp(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  field_owner))));
                    a.jne(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(offsetof(
                                  struct struct_value_t, readonly))),
                          asmjit::imm(0));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r10,
                              static_cast<int>(offsetof(
                                  struct struct_value_t, payload_raw))));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(slow);
                    a.cmp(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  field_payload))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(struct_payload, id))));
                    a.cmp(asmjit::x86::r11,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  field_payload_id))));
                    a.jne(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  field_slot))));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(asmjit::x86::rax));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax, 0),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(hit);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_dup));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.jmp(hit);

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(
                              asmjit::x86::rbp,
                              desc.base_kind ==
                                      ski::bc::IndexBaseKind::Slot
                                  ? slot_off(desc.base_index)
                                  : param_off(desc.base_index)));
                    a.mov(asmjit::x86::rdx,
                          asmjit::imm(fn_address(
                              ir.consts[desc.const_key].value.get())));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(&cache)));
                    a.mov(asmjit::x86::r8,
                          asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(
                        &ski_jit_get_index_base_cached));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.bind(hit);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(result_depth)),
                          asmjit::x86::rax);
                    break;
                }
                const bool inline_dict =
                    const_key && desc.fields.size() == 1 &&
                    !desc.fields[0] &&
                    (desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                     desc.base_kind == ski::bc::IndexBaseKind::Param ||
                     desc.base_kind == ski::bc::IndexBaseKind::Global) &&
                    desc.read_cache < ir.index_read_ic.size() &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value;
                if (inline_dict) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const asmjit::Label interned = a.new_label();
                    const ski::bc::IndexReadCacheEntry &cache =
                        ir.index_read_ic[desc.read_cache];
                    const uint64_t cache_addr = fn_address(&cache);
                    const bool inline_list =
                        ir.consts[desc.const_key].value->type == T_int;
                    const asmjit::Label list_path = a.new_label();
                    if (desc.base_kind ==
                        ski::bc::IndexBaseKind::Global) {
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, -kTsOff));
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      ski::jit::thread_state, ctx))));
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_scope_raw))));
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      global_owner))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_generation))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      global_generation))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      global_symbol))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r9,
                                  static_cast<int>(offsetof(
                                      struct symbol, is_uninitialized))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r9,
                                  static_cast<int>(offsetof(
                                      struct symbol, val))));
                        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                        a.jz(slow);
                    } else {
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, base_off));
                        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                        a.jz(slow);
                    }
                    if (inline_list) {
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_list));
                        a.je(list_path);
                    }
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_dict));
                    a.jne(slow);
                    a.mov(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  struct dict_value_t, payload_raw))));
                    a.test(asmjit::x86::r8, asmjit::x86::r8);
                    a.jz(slow);
                    a.mov(asmjit::x86::rax,
                          asmjit::imm(cache_addr));
                    a.cmp(asmjit::x86::r8,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  dict_payload))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(offsetof(
                                  struct dict_payload, id))));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  dict_payload_id))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::r8,
                              static_cast<int>(
                                  offsetof(struct dict_payload, items) +
                                  offsetof(dict_item_list, version))));
                    a.cmp(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  dict_version))));
                    a.jne(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rax,
                              static_cast<int>(offsetof(
                                  ski::bc::IndexReadCacheEntry,
                                  dict_slot))));
                    a.test(asmjit::x86::r9, asmjit::x86::r9);
                    a.jz(slow);
                    a.mov(asmjit::x86::r9,
                          asmjit::x86::qword_ptr(asmjit::x86::r9));
                    a.test(asmjit::x86::r9, asmjit::x86::r9);
                    a.jz(slow);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r9),
                          asmjit::imm(T_int));
                    a.jne(slow);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::r9,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(interned);
                    a.mov(asmjit::x86::rdi, asmjit::x86::r9);
                    call_addr(fn_address(&ski_jit_dup));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.jmp(hit);
                    a.bind(interned);
                    a.mov(asmjit::x86::rax, asmjit::x86::r9);
                    a.jmp(hit);
                    if (inline_list) {
                        a.bind(list_path);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct list_value_t, payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      list_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct list_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      list_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(struct list_payload, items) +
                                      offsetof(list_item_list, version))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      list_version))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexReadCacheEntry,
                                      list_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r9),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r9,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(interned);
                        a.mov(asmjit::x86::rdi, asmjit::x86::r9);
                        call_addr(fn_address(&ski_jit_dup));
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.jmp(hit);
                    }

                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    if (desc.base_kind ==
                        ski::bc::IndexBaseKind::Global) {
                        a.xor_(asmjit::x86::esi, asmjit::x86::esi);
                    } else {
                        a.lea(asmjit::x86::rsi,
                              asmjit::x86::ptr(
                                  asmjit::x86::rbp,
                                  desc.base_kind ==
                                          ski::bc::IndexBaseKind::Slot
                                      ? slot_off(desc.base_index)
                                      : param_off(desc.base_index)));
                    }
                    a.mov(asmjit::x86::rdx,
                          asmjit::imm(fn_address(
                              ir.consts[desc.const_key].value.get())));
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(cache_addr));
                    a.mov(asmjit::x86::r8,
                          asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(
                        &ski_jit_get_index_base_cached));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.bind(hit);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(result_depth)),
                          asmjit::x86::rax);
                    break;
                }
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::rsi,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::rsi,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    default:
                        a.xor_(asmjit::x86::esi, asmjit::x86::esi);
                        break;
                }
                if (const_key) {
                    a.mov(asmjit::x86::rdx,
                          asmjit::imm(fn_address(
                              ir.consts[desc.const_key].value.get())));
                } else {
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(key_depth)));
                }
                if (desc.read_cache < ir.index_read_ic.size()) {
                    a.mov(asmjit::x86::rcx,
                          asmjit::imm(fn_address(
                              &ir.index_read_ic[desc.read_cache])));
                } else {
                    a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                }
                a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_get_index_base_cached));
                if (!const_key)
                    clear_slot(key_depth);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(result_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_9 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::GetIndexCached: {
                const int container_depth = depth - 2;
                const int index_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(container_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(index_depth)));
                a.mov(asmjit::x86::rdx,
                      asmjit::imm(fn_address(
                          &ir.index_read_ic[ins.b])));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_index_cached));
                clear_slot(container_depth);
                clear_slot(index_depth);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(container_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::AssignIndex: {
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                if (desc.const_key != UINT32_MAX) {
                    const int value_depth = depth - 1;
                    const char *const_key_name =
                        desc.const_key < ir.consts.size() &&
                                ir.consts[desc.const_key].value &&
                                ir.consts[desc.const_key].value->type ==
                                    T_string
                            ? ((const struct string_value_t *)
                                   ir.consts[desc.const_key].value.get())
                                  ->value
                            : nullptr;
                    const uint64_t write_loc =
                        pack_write_loc(ir, desc, loc);
                    const bool inline_struct_write =
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param) &&
                        const_key_name && const_key_name[0] != '_' &&
                        (write_loc &
                         ski::jit::internal::
                             kJitWriteLocationConstBit) == 0;
                    asmjit::Label slow = a.new_label();
                    asmjit::Label result = a.new_label();
                    if (inline_struct_write) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        const asmjit::Label old_ok = a.new_label();
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, base_off));
                        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                        a.jz(slow);
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)));
                        a.test(asmjit::x86::rdx, asmjit::x86::rdx);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_struct));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(fn_address(&cache)));
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, def))));
                        a.cmp(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_owner))));
                        a.jne(slow);
                        a.cmp(asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_variant))),
                              asmjit::imm(-1));
                        a.jne(slow);
                        a.mov(asmjit::x86::r10d,
                              asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field))));
                        a.test(asmjit::x86::r10d,
                               asmjit::x86::r10d);
                        a.js(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_fast))),
                              asmjit::imm(1));
                        a.jne(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdx),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t,
                                      payload_raw))));
                        a.test(asmjit::x86::r10, asmjit::x86::r10);
                        a.jz(slow);
                        a.cmp(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      struct_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(old_ok);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r9),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.bind(old_ok);
                        a.mov(asmjit::x86::rsi, asmjit::x86::rax);
                        a.mov(asmjit::x86::rcx,
                              asmjit::imm(write_loc));
                        call_addr(
                            discard_result
                                ? fn_address(
                                      &ski_jit_assign_struct_field_cached_consumed)
                                : fn_address(
                                      &ski_jit_assign_struct_field_cached));
                        a.jmp(result);
                    } else if (
                        discard_result &&
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && !desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Global) &&
                        (write_loc &
                         ski::jit::internal::
                             kJitWriteLocationConstBit) == 0) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const asmjit::Label store_done =
                            a.new_label();
                        const asmjit::Label free_old = a.new_label();
                        const asmjit::Label list_path =
                            a.new_label();
                        const asmjit::Label list_store_done =
                            a.new_label();
                        const asmjit::Label list_free_old =
                            a.new_label();
                        const bool key_is_int =
                            desc.const_key < ir.consts.size() &&
                            ir.consts[desc.const_key].value &&
                            ir.consts[desc.const_key].value->type ==
                                T_int;
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)));
                        a.test(asmjit::x86::rdx, asmjit::x86::rdx);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdx),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        if (desc.base_kind ==
                            ski::bc::IndexBaseKind::Global) {
                            a.mov(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kTsOff));
                            a.mov(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(offsetof(
                                          ski::jit::thread_state, ctx))));
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_scope_raw))));
                            a.mov(asmjit::x86::rax,
                                  asmjit::imm(cache_addr));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_owner))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_generation))));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_generation))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_symbol))));
                            a.test(asmjit::x86::r9, asmjit::x86::r9);
                            a.jz(slow);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol,
                                          is_uninitialized))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol, is_const))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.mov(asmjit::x86::rdi,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol, val))));
                            a.test(asmjit::x86::rdi,
                                   asmjit::x86::rdi);
                            a.jz(slow);
                        } else {
                            const int base_off =
                                desc.base_kind ==
                                        ski::bc::IndexBaseKind::Slot
                                    ? slot_off(desc.base_index)
                                    : param_off(desc.base_index);
                            a.mov(asmjit::x86::rdi,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, base_off));
                            a.test(asmjit::x86::rdi,
                                   asmjit::x86::rdi);
                            a.jz(slow);
                        }
                        if (key_is_int) {
                            a.cmp(asmjit::x86::dword_ptr(
                                      asmjit::x86::rdi),
                                  asmjit::imm(T_list));
                            a.je(list_path);
                        }
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_dict));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct dict_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct dict_value_t, payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct dict_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(struct dict_payload, items) +
                                      offsetof(dict_item_list, version))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_version))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r10, asmjit::x86::r10);
                        a.jz(store_done);
                        a.cmp(asmjit::x86::r10, asmjit::x86::rdx);
                        a.je(store_done);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10),
                              asmjit::imm(T_int));
                        a.jne(free_old);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(store_done);
                        a.bind(free_old);
                        a.mov(asmjit::x86::rdi, asmjit::x86::r10);
                        call_addr(fn_address(&ski_jit_free));
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)));
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_slot))));
                        a.bind(store_done);
                        a.mov(asmjit::x86::qword_ptr(asmjit::x86::r9),
                              asmjit::x86::rdx);
                        a.mov(asmjit::x86::rax, asmjit::imm(1));
                        a.jmp(result);
                        if (key_is_int) {
                            a.bind(list_path);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::rdi,
                                      static_cast<int>(offsetof(
                                          struct list_value_t,
                                          readonly))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.mov(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rdi,
                                      static_cast<int>(offsetof(
                                          struct list_value_t,
                                          payload_raw))));
                            a.test(asmjit::x86::r8, asmjit::x86::r8);
                            a.jz(slow);
                            a.mov(asmjit::x86::rax,
                                  asmjit::imm(cache_addr));
                            a.cmp(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          list_payload))));
                            a.jne(slow);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(offsetof(
                                          struct list_payload,
                                          frozen))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(offsetof(
                                          struct list_payload, id))));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          list_payload_id))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(
                                          offsetof(
                                              struct list_payload,
                                              items) +
                                          offsetof(list_item_list,
                                                   version))));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          list_version))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          list_slot))));
                            a.test(asmjit::x86::r9, asmjit::x86::r9);
                            a.jz(slow);
                            a.mov(asmjit::x86::r10,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r9));
                            a.test(asmjit::x86::r10,
                                   asmjit::x86::r10);
                            a.jz(list_store_done);
                            a.cmp(asmjit::x86::r10,
                                  asmjit::x86::rdx);
                            a.je(list_store_done);
                            a.cmp(asmjit::x86::dword_ptr(
                                      asmjit::x86::r10),
                                  asmjit::imm(T_int));
                            a.jne(list_free_old);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r10,
                                      static_cast<int>(offsetof(
                                          int_value_t, interned))),
                                  asmjit::imm(0));
                            a.jne(list_store_done);
                            a.bind(list_free_old);
                            a.mov(asmjit::x86::rdi,
                                  asmjit::x86::r10);
                            call_addr(fn_address(&ski_jit_free));
                            a.mov(asmjit::x86::rdx,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp,
                                      stack_off(value_depth)));
                            a.mov(asmjit::x86::rax,
                                  asmjit::imm(cache_addr));
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          list_slot))));
                            a.bind(list_store_done);
                            a.mov(asmjit::x86::qword_ptr(
                                      asmjit::x86::r9),
                                  asmjit::x86::rdx);
                            a.mov(asmjit::x86::rax,
                                  asmjit::imm(1));
                            a.jmp(result);
                        }
                    }
                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(
                              ir.consts[desc.const_key].value.get())));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(value_depth)));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      slot_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      param_off(desc.base_index)));
                            break;
                        default:
                            a.xor_(asmjit::x86::ecx,
                                   asmjit::x86::ecx);
                            break;
                    }
                    if (ins.b < ir.index_write_ic.size()) {
                        a.mov(asmjit::x86::r8,
                              asmjit::imm(fn_address(
                                  &ir.index_write_ic[ins.b])));
                    } else {
                        a.xor_(asmjit::x86::r8d, asmjit::x86::r8d);
                    }
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(write_loc));
                    const bool exact_const =
                        (ins.flags & ski::bc::kInstrFlagStoreExact) != 0;
                    call_addr(discard_result
                                  ? fn_address(
                                        exact_const
                                            ? &ski_jit_assign_index_const_consumed_exact
                                            : &ski_jit_assign_index_const_consumed)
                                  : fn_address(
                                        exact_const
                                            ? &ski_jit_assign_index_const_exact
                                            : &ski_jit_assign_index_const));
                    a.bind(result);
                    clear_slot(value_depth);
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    } else {
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)),
                              asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                    skip_next_pc = discard_results[pc];
                    break;
                }
                const int count = static_cast<int>(desc.fields.size());
                const int value_depth = depth - count - 1;
                const int indices_start = depth - count;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(indices_start)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        a.mov(asmjit::x86::rcx,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kDefOff));
                        break;
                    default:
                        a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                        break;
                }
                a.mov(asmjit::x86::r8,
                      asmjit::imm(pack_write_loc(ir, desc, loc)));
                const bool exact_index =
                    (ins.flags & ski::bc::kInstrFlagStoreExact) != 0;
                call_addr(discard_result
                              ? fn_address(
                                    exact_index
                                        ? &ski_jit_assign_index_consumed_exact
                                        : &ski_jit_assign_index_consumed)
                              : fn_address(
                                    exact_index
                                        ? &ski_jit_assign_index_exact
                                        : &ski_jit_assign_index));
                for (int i = value_depth; i < depth; ++i)
                    clear_slot(i);
                if (discard_result) {
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                } else {
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(value_depth)),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_10 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundIndex: {
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const uint64_t write_loc =
                    pack_write_loc(ir, desc, loc);
                if (desc.const_key != UINT32_MAX) {
                    const int value_depth = depth - 1;
                    const bool base_is_const =
                        (write_loc &
                         ski::jit::internal::kJitWriteLocationConstBit) != 0;
                    const uint16_t meta_flags = static_cast<uint16_t>(
                        (ins.flags & 0x7fu) |
                        (discard_result ? 0u : 0x80u) |
                        (base_is_const ? 0x100u : 0u));
                    const uint64_t meta = ski::jit::internal::pack_index_meta_loc(
                        loc.line, loc.column, meta_flags);
                    const uint64_t read_loc =
                        desc.has_read_loc ? pack_loc(desc.read_loc) : 0;
                    const value_t *key_ptr =
                        desc.const_key < ir.consts.size() &&
                                ir.consts[desc.const_key].value
                            ? ir.consts[desc.const_key].value.get()
                            : nullptr;
                    const char *key_name =
                        key_ptr && key_ptr->type == T_string
                            ? ((const struct string_value_t *)key_ptr)->value
                            : nullptr;
                    const bool inline_field =
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param) &&
                        key_name && key_name[0] != '_' &&
                        (ins.flags & 0x7f) != 'P' && !base_is_const;
                    const bool inline_index_compound =
                        discard_result &&
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && !desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Global) &&
                        ((ins.flags & 0x7fu) == '+' ||
                         (ins.flags & 0x7fu) == '-') &&
                        !base_is_const;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label result = a.new_label();
                    if (inline_field) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)));
                        a.test(asmjit::x86::rdx, asmjit::x86::rdx);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdx),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, base_off));
                        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_struct));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t,
                                      payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, def))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_owner))));
                        a.jne(slow);
                        a.cmp(asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_variant))),
                              asmjit::imm(-1));
                        a.jne(slow);
                        a.mov(asmjit::x86::r10d,
                              asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field))));
                        a.test(asmjit::x86::r10d,
                               asmjit::x86::r10d);
                        a.js(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_fast))),
                              asmjit::imm(1));
                        a.jne(slow);
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r10, asmjit::x86::r10);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.mov(asmjit::x86::rsi,
                              asmjit::imm(cache_addr));
                        a.mov(asmjit::x86::rcx,
                              asmjit::imm(meta));
                        a.mov(asmjit::x86::r8,
                              asmjit::imm(read_loc));
                        call_addr(fn_address(
                            &ski_jit_compound_struct_field_cached));
                        a.jmp(result);
                    } else if (inline_index_compound) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const asmjit::Label done = a.new_label();
                        const asmjit::Label dict_path = a.new_label();
                        const asmjit::Label list_path = a.new_label();
                        const asmjit::Label mutated = a.new_label();
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)));
                        a.test(asmjit::x86::rdx, asmjit::x86::rdx);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdx),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        if (desc.base_kind ==
                            ski::bc::IndexBaseKind::Global) {
                            a.mov(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kTsOff));
                            a.mov(asmjit::x86::r8,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(offsetof(
                                          ski::jit::thread_state, ctx))));
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_scope_raw))));
                            a.mov(asmjit::x86::rax,
                                  asmjit::imm(cache_addr));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_owner))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r8,
                                      static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_generation))));
                            a.cmp(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_generation))));
                            a.jne(slow);
                            a.mov(asmjit::x86::r9,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rax,
                                      static_cast<int>(offsetof(
                                          ski::bc::IndexWriteCacheEntry,
                                          global_symbol))));
                            a.test(asmjit::x86::r9, asmjit::x86::r9);
                            a.jz(slow);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol,
                                          is_uninitialized))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.cmp(asmjit::x86::byte_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol, is_const))),
                                  asmjit::imm(0));
                            a.jne(slow);
                            a.mov(asmjit::x86::rdi,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::r9,
                                      static_cast<int>(offsetof(
                                          struct symbol, val))));
                            a.test(asmjit::x86::rdi,
                                   asmjit::x86::rdi);
                            a.jz(slow);
                        } else {
                            const int base_off =
                                desc.base_kind ==
                                        ski::bc::IndexBaseKind::Slot
                                    ? slot_off(desc.base_index)
                                    : param_off(desc.base_index);
                            a.mov(asmjit::x86::rdi,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, base_off));
                            a.test(asmjit::x86::rdi,
                                   asmjit::x86::rdi);
                            a.jz(slow);
                        }
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_dict));
                        a.je(dict_path);
                        if (key_ptr && key_ptr->type == T_int) {
                            a.cmp(asmjit::x86::dword_ptr(
                                      asmjit::x86::rdi),
                                  asmjit::imm(T_list));
                            a.je(list_path);
                        }
                        a.jmp(slow);
                        a.bind(dict_path);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct dict_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct dict_value_t,
                                      payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct dict_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(struct dict_payload,
                                               items) +
                                      offsetof(dict_item_list,
                                               version))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_version))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      dict_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r10,
                               asmjit::x86::r10);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))));
                        if ((ins.flags & 0x7fu) == '+')
                            a.add(asmjit::x86::rax,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rdx,
                                      static_cast<int>(offsetof(
                                          int_value_t, value))));
                        else
                            a.sub(asmjit::x86::rax,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rdx,
                                      static_cast<int>(offsetof(
                                          int_value_t, value))));
                        a.jo(slow);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))),
                              asmjit::x86::rax);
                        a.jmp(mutated);
                        a.bind(list_path);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct list_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct list_value_t,
                                      payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      list_payload))));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct list_payload, frozen))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct list_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      list_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(
                                      offsetof(struct list_payload,
                                               items) +
                                      offsetof(list_item_list,
                                               version))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      list_version))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      list_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r10,
                               asmjit::x86::r10);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))));
                        if ((ins.flags & 0x7fu) == '+')
                            a.add(asmjit::x86::rax,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rdx,
                                      static_cast<int>(offsetof(
                                          int_value_t, value))));
                        else
                            a.sub(asmjit::x86::rax,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rdx,
                                      static_cast<int>(offsetof(
                                          int_value_t, value))));
                        a.jo(slow);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::r10,
                                  static_cast<int>(offsetof(
                                      int_value_t, value))),
                              asmjit::x86::rax);
                        a.bind(mutated);
                        a.cmp(asmjit::x86::rdx, asmjit::x86::r10);
                        a.je(done);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdx,
                                  static_cast<int>(offsetof(
                                      int_value_t, interned))),
                              asmjit::imm(0));
                        a.jne(done);
                        a.mov(asmjit::x86::rdi, asmjit::x86::rdx);
                        call_addr(fn_address(&ski_jit_free));
                        a.bind(done);
                        a.mov(asmjit::x86::rax, asmjit::imm(1));
                        a.jmp(result);
                    }
                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(key_ptr)));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(value_depth)));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      slot_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      param_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            a.mov(asmjit::x86::rcx,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kDefOff));
                            break;
                        default:
                            a.xor_(asmjit::x86::ecx,
                                   asmjit::x86::ecx);
                            break;
                    }
                    if (ins.b < ir.index_write_ic.size()) {
                        a.mov(asmjit::x86::r8,
                              asmjit::imm(fn_address(
                                  &ir.index_write_ic[ins.b])));
                    } else {
                        a.xor_(asmjit::x86::r8d, asmjit::x86::r8d);
                    }
                    a.mov(asmjit::x86::r9, asmjit::imm(meta));
                    call_addr(fn_address(
                        &ski_jit_compound_index_const_cached));
                    a.bind(result);
                    clear_slot(value_depth);
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    } else {
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(value_depth)),
                              asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                    skip_next_pc = discard_results[pc];
                    break;
                }
                const int count = static_cast<int>(desc.fields.size());
                const int value_depth = depth - count - 1;
                const int indices_start = depth - count;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(indices_start)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        a.mov(asmjit::x86::rcx,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kDefOff));
                        break;
                    default:
                        a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                        break;
                }
                a.mov(asmjit::x86::r8d, asmjit::imm(ins.flags));
                a.mov(asmjit::x86::r9,
                      asmjit::imm(write_loc));
                call_addr(fn_address(&ski_jit_compound_index));
                for (int i = value_depth; i < depth; ++i)
                    clear_slot(i);
                if (discard_result) {
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_free));
                } else {
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(value_depth)),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_11 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::IncDecIndex: {
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[ins.b];
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const uint64_t write_loc =
                    pack_write_loc(ir, desc, loc);
                if (desc.const_key != UINT32_MAX) {
                    const int base_depth = depth;
                    const bool base_is_const =
                        (write_loc &
                         ski::jit::internal::kJitWriteLocationConstBit) != 0;
                    const uint16_t meta_flags = static_cast<uint16_t>(
                        ((ins.flags & 1) ? 1u : 0u) |
                        (ins.a ? 2u : 0u) |
                        (discard_result ? 0u : 4u) |
                        (base_is_const ? 8u : 0u));
                    const uint64_t meta = ski::jit::internal::pack_index_meta_loc(
                        loc.line, loc.column, meta_flags);
                    const value_t *key_ptr =
                        desc.const_key < ir.consts.size() &&
                                ir.consts[desc.const_key].value
                            ? ir.consts[desc.const_key].value.get()
                            : nullptr;
                    const char *key_name =
                        key_ptr && key_ptr->type == T_string
                            ? ((const struct string_value_t *)key_ptr)->value
                            : nullptr;
                    const bool inline_field =
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param) &&
                        key_name && key_name[0] != '_' && !base_is_const;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label result = a.new_label();
                    if (inline_field) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp, base_off));
                        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                              asmjit::imm(T_struct));
                        a.jne(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, readonly))),
                              asmjit::imm(0));
                        a.jne(slow);
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t,
                                      payload_raw))));
                        a.test(asmjit::x86::r8, asmjit::x86::r8);
                        a.jz(slow);
                        a.mov(asmjit::x86::rax,
                              asmjit::imm(cache_addr));
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rdi,
                                  static_cast<int>(offsetof(
                                      struct struct_value_t, def))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_owner))));
                        a.jne(slow);
                        a.cmp(asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_variant))),
                              asmjit::imm(-1));
                        a.jne(slow);
                        a.mov(asmjit::x86::r10d,
                              asmjit::x86::dword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field))));
                        a.test(asmjit::x86::r10d,
                               asmjit::x86::r10d);
                        a.js(slow);
                        a.cmp(asmjit::x86::byte_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_fast))),
                              asmjit::imm(1));
                        a.jne(slow);
                        a.cmp(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::r8,
                                  static_cast<int>(offsetof(
                                      struct_payload, id))));
                        a.cmp(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_payload_id))));
                        a.jne(slow);
                        a.mov(asmjit::x86::r9,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rax,
                                  static_cast<int>(offsetof(
                                      ski::bc::IndexWriteCacheEntry,
                                      field_slot))));
                        a.test(asmjit::x86::r9, asmjit::x86::r9);
                        a.jz(slow);
                        a.mov(asmjit::x86::r10,
                              asmjit::x86::qword_ptr(asmjit::x86::r9));
                        a.test(asmjit::x86::r10, asmjit::x86::r10);
                        a.jz(slow);
                        a.cmp(asmjit::x86::dword_ptr(asmjit::x86::r10),
                              asmjit::imm(T_int));
                        a.jne(slow);
                        a.mov(asmjit::x86::rsi,
                              asmjit::imm(cache_addr));
                        a.mov(asmjit::x86::rdx,
                              asmjit::imm(meta));
                        call_addr(fn_address(
                            &ski_jit_incdec_struct_field_cached));
                        a.jmp(result);
                    }
                    a.bind(slow);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(key_ptr)));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            a.lea(asmjit::x86::rdx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      slot_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            a.lea(asmjit::x86::rdx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      param_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            a.mov(asmjit::x86::rdx,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kDefOff));
                            break;
                        default:
                            a.xor_(asmjit::x86::edx,
                                   asmjit::x86::edx);
                            break;
                    }
                    if (ins.b < ir.index_write_ic.size()) {
                        a.mov(asmjit::x86::rcx,
                              asmjit::imm(fn_address(
                                  &ir.index_write_ic[ins.b])));
                    } else {
                        a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                    }
                    a.mov(asmjit::x86::r8, asmjit::imm(meta));
                    call_addr(fn_address(
                        &ski_jit_incdec_index_const_cached));
                    a.bind(result);
                    if (discard_result) {
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    } else {
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(base_depth)),
                              asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                    }
                    skip_next_pc = discard_results[pc];
                    break;
                }
                const int count = static_cast<int>(desc.fields.size());
                const int base_depth = depth - count;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(base_depth)));
                a.mov(asmjit::x86::edx,
                      asmjit::imm(ins.a ? 1 : -1));
                a.mov(asmjit::x86::ecx,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::r8,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::r8,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        a.mov(asmjit::x86::r8,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kDefOff));
                        break;
                    default:
                        a.xor_(asmjit::x86::r8d, asmjit::x86::r8d);
                        break;
                }
                a.mov(asmjit::x86::r9,
                      asmjit::imm(write_loc));
                call_addr(fn_address(&ski_jit_incdec_index));
                for (int i = base_depth; i < depth; ++i)
                    clear_slot(i);
                if (discard_result) {
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_free));
                } else {
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(base_depth)),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_12 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Neg:
            case ski::bc::Op::Not:
            case ski::bc::Op::BitNot: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::esi, asmjit::imm(loc.line));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.column));
                const ski::bc::Op unary =
                    static_cast<ski::bc::Op>(ins.op);
                uint64_t fn = unary == ski::bc::Op::Neg
                                  ? fn_address(&ski_jit_neg)
                                  : unary == ski::bc::Op::Not
                                        ? fn_address(&ski_jit_not)
                                        : fn_address(&ski_jit_bitnot);
                call_addr(fn);
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::Dup: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                call_addr(fn_address(&ski_jit_dup));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe: {
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                int op = 4;
                switch (static_cast<ski::bc::Op>(ins.op)) {
                    case ski::bc::Op::CmpGt: op = 1; break;
                    case ski::bc::Op::CmpLt: op = 2; break;
                    case ski::bc::Op::CmpNe: op = 3; break;
                    case ski::bc::Op::CmpEq: op = 4; break;
                    case ski::bc::Op::CmpGe: op = 5; break;
                    case ski::bc::Op::CmpLe: op = 6; break;
                    default: break;
                }
                a.mov(asmjit::x86::rdi, asmjit::imm(op));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(right_depth)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_compare_value));
                clear_slot(left_depth);
                clear_slot(right_depth);
                push_reg(left_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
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
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                const int op = slot_op_char(ins.op);
                const ski::bc::ScalarOpInfo *scalar_info =
                    ir.scalar_plan.eligible &&
                            pc < ir.scalar_plan.ops.size()
                        ? &ir.scalar_plan.ops[pc]
                        : nullptr;
                const int binary_arg =
                    scalar_info
                        ? (op |
                           ((int)scalar_info->lhs_kind << 8) |
                           ((int)scalar_info->rhs_kind << 16) |
                           ((int)scalar_info->result_kind << 24))
                        : op;
                const uint64_t binary_fn =
                    scalar_info ? fn_address(&ski_jit_scalar_binary)
                                : fn_address(&ski_jit_binary);
                const bool int_fast_path =
                    op == '+' || op == '-' || op == '*' || op == '&' ||
                    op == '|' || op == '^' || op == 's' || op == 'r' ||
                    op == 'z';
                asmjit::Label slow_binary;
                asmjit::Label binary_done;
                if (int_fast_path) {
                    slow_binary = a.new_label();
                    binary_done = a.new_label();

                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(left_depth)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(right_depth)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow_binary);
                    a.test(asmjit::x86::rsi, asmjit::x86::rsi);
                    a.jz(slow_binary);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow_binary);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rsi),
                          asmjit::imm(T_int));
                    a.jne(slow_binary);

                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    const auto rhs_value = asmjit::x86::qword_ptr(
                        asmjit::x86::rsi,
                        static_cast<int>(offsetof(int_value_t, value)));
                    if (op == '+') {
                        a.add(asmjit::x86::rax, rhs_value);
                        a.jo(slow_binary);
                    } else if (op == '-') {
                        a.sub(asmjit::x86::rax, rhs_value);
                        a.jo(slow_binary);
                    } else if (op == '*') {
                        a.imul(asmjit::x86::rax, rhs_value);
                        a.jo(slow_binary);
                    } else if (op == '&') {
                        a.and_(asmjit::x86::rax, rhs_value);
                    } else if (op == '|') {
                        a.or_(asmjit::x86::rax, rhs_value);
                    } else if (op == '^') {
                        a.xor_(asmjit::x86::rax, rhs_value);
                    } else {
                        a.mov(asmjit::x86::rcx, rhs_value);
                        a.cmp(asmjit::x86::rcx, asmjit::imm(64));
                        a.jae(slow_binary);
                        if (op == 's')
                            a.shl(asmjit::x86::rax, asmjit::x86::cl);
                        else if (op == 'r')
                            a.sar(asmjit::x86::rax, asmjit::x86::cl);
                        else
                            a.shr(asmjit::x86::rax, asmjit::x86::cl);
                    }

                    const asmjit::Label try_right = a.new_label();
                    const asmjit::Label left_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label replace_done = a.new_label();
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(try_right);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rax);
                    a.cmp(asmjit::x86::rsi, asmjit::x86::rdi);
                    a.je(left_ready);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(left_ready);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rsi);
                    call_addr(fn_address(&ski_jit_free));
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(left_depth)));
                    a.jmp(replace_done);
                    a.bind(left_ready);
                    a.mov(asmjit::x86::rax, asmjit::x86::rdi);
                    a.jmp(replace_done);
                    a.bind(try_right);
                    a.cmp(asmjit::x86::byte_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, interned))),
                          asmjit::imm(0));
                    a.jne(alloc_new);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(offsetof(
                                  int_value_t, value))),
                          asmjit::x86::rax);
                    a.mov(asmjit::x86::rax, asmjit::x86::rsi);
                    a.jmp(replace_done);
                    a.bind(alloc_new);
                    a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    clear_slot(right_depth);
                    a.mov(asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(left_depth)),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.jmp(binary_done);
                    a.bind(slow_binary);
                    if (active_fused_global.valid) {
                        const asmjit::Label owned_ready =
                            a.new_label();
                        const int callee_depth =
                            active_fused_global.stack_depth;
                        a.mov(asmjit::x86::rax,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(callee_depth)));
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jnz(owned_ready);
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  -kBorrowedCalleeOff));
                        call_addr(fn_address(&ski_jit_dup));
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        a.mov(asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  stack_off(callee_depth)),
                              asmjit::x86::rax);
                        a.bind(owned_ready);
                    }
                }

                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(right_depth)));
                a.mov(asmjit::x86::edx, asmjit::imm(binary_arg));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(binary_fn);
                clear_slot(right_depth);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                if (int_fast_path)
                    a.bind(binary_done);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_13 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CmpJump: {
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                const int op = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                const bool int_fast_path = op >= 1 && op <= 6;
                asmjit::Label slow_compare;
                asmjit::Label compare_done;
                if (int_fast_path) {
                    asmjit::x86::CondCode cond =
                        asmjit::x86::CondCode::kNE;
                    switch (op) {
                        case 1:
                            cond = asmjit::x86::CondCode::kSignedGT;
                            break;
                        case 2:
                            cond = asmjit::x86::CondCode::kSignedLT;
                            break;
                        case 3: cond = asmjit::x86::CondCode::kNE; break;
                        case 4: cond = asmjit::x86::CondCode::kE; break;
                        case 5:
                            cond = asmjit::x86::CondCode::kSignedGE;
                            break;
                        case 6:
                            cond = asmjit::x86::CondCode::kSignedLE;
                            break;
                        default: break;
                    }

                    slow_compare = a.new_label();
                    compare_done = a.new_label();
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(left_depth)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(right_depth)));
                    a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                    a.jz(slow_compare);
                    a.test(asmjit::x86::rsi, asmjit::x86::rsi);
                    a.jz(slow_compare);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                          asmjit::imm(T_int));
                    a.jne(slow_compare);
                    a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rsi),
                          asmjit::imm(T_int));
                    a.jne(slow_compare);
                    a.mov(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rdi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    a.cmp(asmjit::x86::rax,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rsi,
                              static_cast<int>(
                                  offsetof(int_value_t, value))));
                    a.set(cond, asmjit::x86::al);
                    a.movzx(asmjit::x86::eax, asmjit::x86::al);
                    a.mov(asmjit::x86::dword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff),
                          asmjit::x86::eax);
                    free_int_slot(left_depth);
                    free_int_slot(right_depth);
                    a.mov(asmjit::x86::eax,
                          asmjit::x86::dword_ptr(asmjit::x86::rbp,
                                                 -kStatusOff));
                    a.test(asmjit::x86::al, asmjit::x86::al);
                    if (jump_true)
                        a.jnz(target_label(ins.b));
                    else
                        a.jz(target_label(ins.b));
                    a.jmp(compare_done);
                    a.bind(slow_compare);
                }

                a.mov(asmjit::x86::edi, asmjit::imm(op));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(right_depth)));
                a.lea(asmjit::x86::rcx,
                      asmjit::x86::ptr(asmjit::x86::rbp, -kStatusOff));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_compare));
                clear_slot(left_depth);
                clear_slot(right_depth);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rbp,
                                             -kStatusOff),
                      asmjit::imm(0));
                a.je(abort_label);
                a.test(asmjit::x86::al, asmjit::x86::al);
                if (jump_true)
                    a.jnz(target_label(ins.b));
                else
                    a.jz(target_label(ins.b));
                if (int_fast_path)
                    a.bind(compare_done);
                break;
            }

            case ski::bc::Op::Jump:
                a.jmp(target_label(ins.b));
                break;

            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue: {
                const int value_depth = depth - 1;
                const bool jump_true =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::JumpIfTrue;
                const asmjit::Label slow = a.new_label();
                const asmjit::Label check_bool = a.new_label();
                const asmjit::Label check_null = a.new_label();
                const asmjit::Label have = a.new_label();
                const asmjit::Label done = a.new_label();
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                a.jz(slow);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                      asmjit::imm(T_int));
                a.jne(check_bool);
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rdi,
                          static_cast<int>(offsetof(int_value_t, value))));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.setne(asmjit::x86::al);
                a.movzx(asmjit::x86::eax, asmjit::x86::al);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::rdi,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.jne(have);
                a.mov(asmjit::x86::dword_ptr(asmjit::x86::rbp,
                                             -kStatusOff),
                      asmjit::x86::eax);
                call_addr(fn_address(&ski_jit_free));
                a.mov(asmjit::x86::eax,
                      asmjit::x86::dword_ptr(asmjit::x86::rbp,
                                             -kStatusOff));
                a.jmp(have);
                a.bind(check_bool);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                      asmjit::imm(T_bool));
                a.jne(check_null);
                a.movzx(asmjit::x86::eax,
                        asmjit::x86::byte_ptr(
                            asmjit::x86::rdi,
                            static_cast<int>(
                                offsetof(bool_value_t, value))));
                a.jmp(have);
                a.bind(check_null);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                      asmjit::imm(T_null));
                a.jne(slow);
                a.xor_(asmjit::x86::eax, asmjit::x86::eax);
                a.bind(have);
                clear_slot(value_depth);
                a.test(asmjit::x86::al, asmjit::x86::al);
                if (jump_true)
                    a.jnz(target_label(ins.b));
                else
                    a.jz(target_label(ins.b));
                a.jmp(done);
                a.bind(slow);
                call_addr(fn_address(&ski_jit_truthy));
                clear_slot(value_depth);
                a.test(asmjit::x86::al, asmjit::x86::al);
                if (jump_true)
                    a.jnz(target_label(ins.b));
                else
                    a.jz(target_label(ins.b));
                a.bind(done);
                break;
            }

            case ski::bc::Op::Swap: {
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 1)));
                a.mov(asmjit::x86::r10,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 2)));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 1)),
                      asmjit::x86::r10);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 2)),
                      asmjit::x86::rax);
                break;
            }

            case ski::bc::Op::IsType: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_is_type));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_14 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Pop: {
                const int value_depth = depth - 1;
                const asmjit::Label skip = a.new_label();
                const asmjit::Label do_free = a.new_label();
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.test(asmjit::x86::rdi, asmjit::x86::rdi);
                a.jz(skip);
                a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                      asmjit::imm(T_int));
                a.jne(do_free);
                a.cmp(asmjit::x86::byte_ptr(
                          asmjit::x86::rdi,
                          static_cast<int>(
                              offsetof(int_value_t, interned))),
                      asmjit::imm(0));
                a.jne(skip);
                a.bind(do_free);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                clear_slot(value_depth);
                break;
            }

            case ski::bc::Op::CallSpread: {
                const ski::bc::CallDesc &desc = ir.call_descs[ins.b];
                const int count = static_cast<int>(desc.spread.size());
                const int args_start = depth - count;
                const int callee_depth = args_start - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(args_start)));
                a.mov(asmjit::x86::edx, asmjit::imm(count));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp, stack_off(callee_depth)));
                call_addr(fn_address(&ski_jit_call_spread));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                push_reg(callee_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::Call: {
                const int argc = static_cast<int>(ins.b);
                const int callee_depth = depth - argc - 1;
                /* Explicit type arguments and exact-argument masks travel
                 * in a call descriptor indexed by ins.a. */
                const ski::bc::CallDesc *call_desc =
                    (ins.flags & (8 | 16)) &&
                            ins.a < ir.call_descs.size()
                        ? &ir.call_descs[ins.a]
                        : nullptr;
                const ski::bc::CallDesc *type_arg_desc =
                    (ins.flags & 8) ? call_desc : nullptr;
                const uint64_t direct_static_args =
                    (ins.flags & 16) && call_desc ? call_desc->static_args
                                                   : 0;
                if (ins.flags & 4) {
                    /* Compiler-recognized direct async builtin: consume the
                     * callee/args and return the underlying task value. */
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(callee_depth)));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           stack_off(depth - argc)));
                    a.mov(asmjit::x86::edx, asmjit::imm(argc));
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_invoke_raw));
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(callee_depth)),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    break;
                }
                const asmjit::Label slow_call = a.new_label();
                const asmjit::Label call_done = a.new_label();

                /*
                 * Fast path: resolve an already-compiled callee, invoke its
                 * native entry, release the callee value, and run the
                 * post-call interrupt/control checks in one helper.  On a
                 * cache miss the helper returns the fallback marker without
                 * consuming callee or arguments.
                 */
                a.mov(asmjit::x86::r10,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::r11,
                      asmjit::imm(fn_address(&ir.call_ic[pc])));
                a.mov(asmjit::x86::qword_ptr(
                          asmjit::x86::r10,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              pending_direct_cache))),
                      asmjit::x86::r11);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::edx, asmjit::imm(argc));
                a.mov(asmjit::x86::rcx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::r8, asmjit::imm(direct_static_args));
                if (type_arg_desc)
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(
                              fn_address(&type_arg_desc->type_args)));
                else
                    a.xor_(asmjit::x86::r9d, asmjit::x86::r9d);
                call_addr(fn_address(&ski_jit_direct_call));
                a.mov(asmjit::x86::r10,
                      asmjit::imm(fn_address(
                          &ski_jit_method_fallback_marker)));
                a.cmp(asmjit::x86::rax, asmjit::x86::r10);
                a.je(slow_call);
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.jmp(call_done);

                a.bind(slow_call);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::edx, asmjit::imm(argc));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                if (type_arg_desc) {
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(
                              fn_address(&type_arg_desc->type_args)));
                    call_addr(fn_address(&ski_jit_invoke_typed));
                } else {
                    call_addr(fn_address(&ski_jit_invoke));
                }
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)),
                      asmjit::x86::rax);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_control_needs_unwind));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jnz(abort_label);
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.bind(call_done);
                break;
            }

            case ski::bc::Op::CallMethod: {
                const int argc = static_cast<int>(ins.a);
                const int receiver_depth = depth - argc - 1;
                const std::string &method_name = ir.consts[ins.b].name;
                const asmjit::Label slow_method = a.new_label();
                const asmjit::Label method_done = a.new_label();
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(receiver_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::imm(fn_address(method_name.c_str())));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::ecx, asmjit::imm(argc));
                a.mov(asmjit::x86::r8,
                      asmjit::imm(fn_address(&ir.call_method_ic[pc])));
                a.mov(asmjit::x86::r9,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::byte_ptr(
                          asmjit::x86::r9,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              store_back_expected))),
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                call_addr(fn_address(&ski_jit_invoke_method_cached));
                a.mov(asmjit::x86::r10,
                      asmjit::imm(fn_address(
                          &ski_jit_method_fallback_marker)));
                a.cmp(asmjit::x86::rax, asmjit::x86::r10);
                a.je(slow_method);
                for (int i = receiver_depth; i < depth; ++i)
                    clear_slot(i);
                push_reg(receiver_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.jmp(method_done);

                a.bind(slow_method);
                /*
                 * The helper is declared SKI_JIT_SYSV, so it uses the SysV
                 * register convention even on Windows (sysv_abi attribute).
                 */
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(receiver_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::imm(fn_address(method_name.c_str())));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::ecx, asmjit::imm(argc));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                /* Seventh argument: whether a StoreBack follows.  Keep
                 * rsp 16-byte aligned across the call. */
                a.sub(asmjit::x86::rsp, 16);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rsp),
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                call_addr(fn_address(&ski_jit_invoke_method));
                a.add(asmjit::x86::rsp, 16);
                for (int i = receiver_depth; i < depth; ++i)
                    clear_slot(i);
                push_reg(receiver_depth, asmjit::x86::rax);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_control_needs_unwind));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jnz(abort_label);
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(receiver_depth)));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.bind(method_done);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_15 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::ListAppendSelf: {
                const int argc = static_cast<int>(ins.a);
                const int callee_depth = depth - argc - 2;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth + 1)));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::ecx, asmjit::imm(argc));
                a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_list_append_self));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                push_reg(callee_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::ListConcatSelf: {
                const int left_depth = depth - 2;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth + 1)));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_list_concat_self));
                clear_slot(left_depth);
                clear_slot(left_depth + 1);
                push_reg(left_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::StringAppendSelf: {
                const int left_depth = depth - 2;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(left_depth + 1)));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                a.mov(asmjit::x86::ecx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_string_append_self));
                clear_slot(left_depth);
                clear_slot(left_depth + 1);
                push_reg(left_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::TailCall: {
                const int argc = static_cast<int>(ins.b);
                const int callee_depth = depth - argc - 1;
                const asmjit::Label slow_tail = a.new_label();

                /*
                 * Deferred expressions must run after the callee returns.
                 * A tail request exits this frame first, so use a regular
                 * call and then leave when the function has defers.
                 */
                if (ir.uses_defers) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(callee_depth)));
                    a.lea(asmjit::x86::rsi,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           stack_off(depth - argc)));
                    a.mov(asmjit::x86::edx, asmjit::imm(argc));
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_invoke));
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kResultOff),
                          asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.jmp(epilogue_label);
                    break;
                }

                /* Reuse the current frame when tail-calling this same code.
                 * An active iterator holds per-frame state, so skip the
                 * reuse then; the slow path keeps the VM's behaviour. */
                if (ir.iters.empty()) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 stack_off(callee_depth)));
                    a.lea(asmjit::x86::rcx,
                          asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
                    a.lea(asmjit::x86::r8,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           stack_off(depth - argc)));
                    a.mov(asmjit::x86::r9d, asmjit::imm(argc));
                    call_addr(fn_address(&ski_jit_tail_self));
                    a.test(asmjit::x86::eax, asmjit::x86::eax);
                    a.jz(slow_tail);
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    a.jmp(ir.code.empty() ? end_label : labels[0]);
                }

                a.bind(slow_tail);
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(callee_depth)));
                a.lea(asmjit::x86::rdx,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(depth - argc)));
                a.mov(asmjit::x86::ecx, asmjit::imm(argc));
                call_addr(fn_address(&ski_jit_tail_request));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             -kResultOff),
                      asmjit::imm(0));
                a.jmp(epilogue_label);
                break;
            }

            case ski::bc::Op::Fail: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rsi, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_fail));
                clear_slot(value_depth);
                a.jmp(abort_label);
                break;
            }

            case ski::bc::Op::Pass: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rdx, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_pass));
                clear_slot(value_depth);
                a.jmp(abort_label);
                break;
            }

            case ski::bc::Op::Recover: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              frame_handler_mark))));
                a.mov(asmjit::x86::rcx, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_recover));
                clear_slot(value_depth);
                a.jmp(abort_label);
                break;
            }

            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler: {
                const bool fail =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::PushFailHandler;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::esi, asmjit::imm(fail ? 0 : 1));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::ecx, asmjit::imm(depth));
                a.mov(asmjit::x86::r8d, asmjit::imm(ins.flags));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_push_handler));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::PopHandler:
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rax,
                          static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              frame_handler_mark))));
                call_addr(fn_address(&ski_jit_pop_handler));
                break;

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_16 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::EnterHandlerBody:
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_enter_handler_body));
                break;

            case ski::bc::Op::LeaveHandlerBody:
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_leave_handler_body));
                break;

            case ski::bc::Op::CheckResult: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(value_depth)));
                a.mov(asmjit::x86::rdx, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_check_result));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jnz(abort_label);
                break;
            }

            case ski::bc::Op::BindName: {
                const int value_depth = depth - 1;
                const std::string &name = ir.consts[ins.b].name;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                if (ins.a != UINT16_MAX)
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.a)));
                else
                    a.xor_(asmjit::x86::edx, asmjit::x86::edx);
                a.mov(asmjit::x86::rcx,
                      asmjit::imm(fn_address(name.c_str())));
                a.mov(asmjit::x86::r8d,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_bind_name));
                clear_slot(value_depth);
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::DeferPush: {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                a.lea(asmjit::x86::rcx,
                      asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
                a.mov(asmjit::x86::r8,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_defer_push));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::BindFunc: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rdx,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::ecx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::r8d,
                      asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_bind_func));
                clear_slot(value_depth);
                push_reg(value_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::BindTypeArgs: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::imm(fn_address(
                          &ir.call_descs[ins.b].type_args)));
                call_addr(fn_address(&ski_jit_bind_type_args));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::Import: {
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                if (!ir.slots.empty())
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(0)));
                else
                    a.xor_(asmjit::x86::edx, asmjit::x86::edx);
                a.mov(asmjit::x86::ecx, asmjit::imm(ins.b));
                a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_import));
                push_reg(depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::RuntimeError: {
                const std::string &message = ir.consts[ins.b].name;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(message.c_str())));
                a.mov(asmjit::x86::rsi, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_runtime_error));
                a.jmp(abort_label);
                break;
            }

            case ski::bc::Op::SwitchCheck: {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 1)));
                call_addr(fn_address(&ski_jit_switch_check));
                a.test(asmjit::x86::eax, asmjit::x86::eax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::CaseMatch: {
                const int values_depth = depth - 1;
                const int subject_depth = depth - 2;
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(subject_depth)));
                a.mov(asmjit::x86::rsi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(values_depth)));
                call_addr(fn_address(&ski_jit_case_match));
                clear_slot(values_depth);
                push_reg(values_depth, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                break;
            }

            case ski::bc::Op::MatchBegin: {
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(depth - 1)));
                call_addr(fn_address(&ski_jit_match_begin));
                a.cmp(asmjit::x86::eax, asmjit::imm(0));
                a.jle(abort_label);
                break;
            }

            case ski::bc::Op::MatchTest:
            case ski::bc::Op::MatchBind: {
                const bool is_test =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::MatchTest;
                const int subject_depth = depth - 1;
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&ir)));
                a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(subject_depth)));
                a.lea(asmjit::x86::rcx,
                      asmjit::x86::ptr(asmjit::x86::rbp, value_off(ir.nparams)));
                a.mov(asmjit::x86::r8d, asmjit::imm(ins.flags));
                if (is_test) {
                    call_addr(fn_address(&ski_jit_match_test));
                    clear_slot(subject_depth);
                    push_reg(subject_depth, asmjit::x86::rax);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                } else {
                    call_addr(fn_address(&ski_jit_match_bind));
                    clear_slot(subject_depth);
                    a.test(asmjit::x86::eax, asmjit::x86::eax);
                    a.js(abort_label);
                }
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_17 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Return: {
                const int value_depth = depth - 1;
                a.mov(asmjit::x86::rax,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             -kResultOff),
                      asmjit::x86::rax);
                clear_slot(value_depth);
                if (ir.inout_receiver &&
                    !ir.suppress_inout_capture) {
                    const bool can_move_self =
                        !ir.has_closures && !ir.uses_defers &&
                        !ir.uses_handlers;
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                    a.mov(asmjit::x86::rsi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
                    if (can_move_self)
                        a.lea(asmjit::x86::rdx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(0)));
                    else
                        a.mov(asmjit::x86::rdx,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     param_off(0)));
                    a.mov(asmjit::x86::rcx, asmjit::x86::rax);
                    if (can_move_self)
                        call_addr(
                            fn_address(&ski_jit_capture_inout_self_move));
                    else
                        call_addr(fn_address(&ski_jit_capture_inout_self));
                }
                a.jmp(epilogue_label);
                break;
            }

            case ski::bc::Op::StoreBack:
            case ski::bc::Op::StoreResultBack: {
                const bool from_result =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::StoreResultBack;
                if (!from_result && ins.flags != 2) {
                    const int exact =
                        (ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                            ? 1
                            : 0;
                    if (ins.flags == 1) {
                        a.mov(asmjit::x86::rdi,
                              asmjit::imm(fn_address(&ir)));
                        a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                        a.lea(asmjit::x86::rdx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(ins.b)));
                        a.mov(asmjit::x86::rcx,
                              asmjit::imm(pack_loc(loc)));
                        a.mov(asmjit::x86::r8d, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_param));
                    } else if (ins.flags == 0) {
                        a.mov(asmjit::x86::rdi,
                              asmjit::imm(fn_address(
                                  &ir.slots[ins.b])));
                        a.lea(asmjit::x86::rsi,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(ins.b)));
                        a.mov(asmjit::x86::rdx,
                              asmjit::imm(pack_loc(loc)));
                        a.mov(asmjit::x86::ecx, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_slot));
                    } else if (ins.flags == 3) {
                        a.mov(asmjit::x86::rdi,
                              asmjit::imm(fn_address(&ir)));
                        a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                        a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                        a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                        a.mov(asmjit::x86::r8d,
                              asmjit::imm(loc.column));
                        a.mov(asmjit::x86::r9d, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_global));
                    } else {
                        a.mov(asmjit::x86::rdi,
                              asmjit::imm(fn_address(&ir)));
                        a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                        a.mov(asmjit::x86::edx, asmjit::imm(loc.line));
                        a.mov(asmjit::x86::ecx,
                              asmjit::imm(loc.column));
                        a.mov(asmjit::x86::r8d, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_name));
                    }
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    break;
                }
                asmjit::Label skip = a.new_label();
                if (from_result) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(depth - 1)));
                    call_addr(fn_address(&ski_jit_dup));
                } else {
                    call_addr(fn_address(&ski_jit_take_inout_self));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(skip);
                }
                if (ins.flags == 1) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir)));
                    a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           param_off(ins.b)));
                    a.mov(asmjit::x86::rcx, asmjit::x86::rax);
                    a.mov(asmjit::x86::r8d, asmjit::imm(0));
                    a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(loc)));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                               ? fn_address(&ski_jit_store_param_exact)
                               : fn_address(&ski_jit_store_param_consumed));
                } else if (ins.flags == 0) {
                    a.mov(asmjit::x86::rsi, asmjit::x86::rax);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(
                              fn_address(&ir.slots[ins.b])));
                    a.lea(asmjit::x86::rdx,
                          asmjit::x86::ptr(asmjit::x86::rbp,
                                           slot_off(ins.b)));
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                              ? fn_address(&ski_jit_store_slot_exact)
                              : fn_address(&ski_jit_store_slot_consumed));
                } else if (ins.flags == 2) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kDefOff));
                    a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                    a.mov(asmjit::x86::rdx, asmjit::x86::rax);
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                 ? fn_address(&ski_jit_store_upvalue_exact)
                                 : fn_address(&ski_jit_store_upvalue));
                } else if (ins.flags == 3) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir)));
                    a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
                    a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
                    a.mov(asmjit::x86::rcx, asmjit::x86::rax);
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                ? fn_address(&ski_jit_store_global_exact)
                                : fn_address(&ski_jit_store_global));
                } else {
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&ir)));
                    a.mov(asmjit::x86::esi, asmjit::imm(ins.b));
                    a.mov(asmjit::x86::rdx, asmjit::x86::rax);
                    a.mov(asmjit::x86::ecx, asmjit::imm(loc.line));
                    a.mov(asmjit::x86::r8d, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                              ? fn_address(&ski_jit_store_name_exact)
                              : fn_address(&ski_jit_store_name));
                }
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                break;
            }

            case ski::bc::Op::StoreBackPlace: {
                const ski::bc::StoreBackDesc &place =
                    ir.store_back_descs[ins.b];
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[place.index_desc];
                const int count = static_cast<int>(desc.fields.size());
                const int saved_depth = depth;
                const int value_depth = saved_depth;
                const int indices_start = saved_depth + 1;
                const int call_depth = saved_depth + count + 1;
                const bool inline_const_place =
                    place.index_slots.empty() &&
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value &&
                    desc.fields.size() == 1;
                if (inline_const_place) {
                    asmjit::Label skip = a.new_label();
                    const value_t *key =
                        ir.consts[desc.const_key].value.get();
                    call_addr(fn_address(&ski_jit_take_inout_self));
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(skip);
                    push_reg(value_depth, asmjit::x86::rax);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(key)));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(value_depth)));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      slot_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      param_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            a.mov(asmjit::x86::rcx,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kDefOff));
                            break;
                        default:
                            a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                            break;
                    }
                    if (place.index_desc < ir.index_write_ic.size())
                        a.mov(asmjit::x86::r8,
                              asmjit::imm(fn_address(
                                  &ir.index_write_ic[
                                      place.index_desc])));
                    else
                        a.xor_(asmjit::x86::r8d, asmjit::x86::r8d);
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(
                        &ski_jit_assign_index_const_consumed));
                    for (int i = value_depth; i < call_depth; ++i)
                        clear_slot(i);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    a.bind(skip);
                    break;
                }
                asmjit::Label skip = a.new_label();
                call_addr(fn_address(&ski_jit_take_inout_self));
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(skip);
                push_reg(value_depth, asmjit::x86::rax);
                for (int i = 0; i < count; ++i) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              slot_off(place.index_slots[(size_t)i])));
                    call_addr(fn_address(&ski_jit_dup));
                    push_reg(indices_start + i, asmjit::x86::rax);
                }
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(indices_start)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp, stack_off(value_depth)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        a.mov(asmjit::x86::rcx,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kDefOff));
                        break;
                    default:
                        a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                        break;
                }
                a.mov(asmjit::x86::r8,
                      asmjit::imm(pack_write_loc(ir, desc, loc)));
                call_addr(fn_address(&ski_jit_assign_index));
                for (int i = value_depth; i < call_depth; ++i)
                    clear_slot(i);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                call_addr(fn_address(&ski_jit_free));
                clear_slot(value_depth);
                a.bind(skip);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_x86_18 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::StoreResultBackPlace: {
                const ski::bc::StoreBackDesc &place =
                    ir.store_back_descs[ins.b];
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[place.index_desc];
                const int count = static_cast<int>(desc.fields.size());
                const int saved_depth = depth;
                const int value_depth = saved_depth;
                const int indices_start = saved_depth + 1;
                const int call_depth = saved_depth + count + 1;
                const bool inline_const_place =
                    place.index_slots.empty() &&
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value &&
                    desc.fields.size() == 1;
                if (inline_const_place) {
                    const value_t *key =
                        ir.consts[desc.const_key].value.get();
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              stack_off(saved_depth - 1)));
                    call_addr(fn_address(&ski_jit_dup));
                    push_reg(value_depth, asmjit::x86::rax);
                    a.mov(asmjit::x86::rdi,
                          asmjit::imm(fn_address(&desc)));
                    a.mov(asmjit::x86::rsi,
                          asmjit::imm(fn_address(key)));
                    a.mov(asmjit::x86::rdx,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp, stack_off(value_depth)));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      slot_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            a.lea(asmjit::x86::rcx,
                                  asmjit::x86::ptr(
                                      asmjit::x86::rbp,
                                      param_off(desc.base_index)));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            a.mov(asmjit::x86::rcx,
                                  asmjit::x86::qword_ptr(
                                      asmjit::x86::rbp, -kDefOff));
                            break;
                        default:
                            a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                            break;
                    }
                    if (place.index_desc < ir.index_write_ic.size())
                        a.mov(asmjit::x86::r8,
                              asmjit::imm(fn_address(
                                  &ir.index_write_ic[
                                      place.index_desc])));
                    else
                        a.xor_(asmjit::x86::r8d, asmjit::x86::r8d);
                    a.mov(asmjit::x86::r9,
                          asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(
                        &ski_jit_assign_index_const_consumed));
                    for (int i = value_depth; i < call_depth; ++i)
                        clear_slot(i);
                    a.test(asmjit::x86::rax, asmjit::x86::rax);
                    a.jz(abort_label);
                    break;
                }
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(saved_depth - 1)));
                call_addr(fn_address(&ski_jit_dup));
                push_reg(value_depth, asmjit::x86::rax);
                for (int i = 0; i < count; ++i) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(
                              asmjit::x86::rbp,
                              slot_off(place.index_slots[(size_t)i])));
                    call_addr(fn_address(&ski_jit_dup));
                    push_reg(indices_start + i, asmjit::x86::rax);
                }
                a.mov(asmjit::x86::rdi,
                      asmjit::imm(fn_address(&desc)));
                a.lea(asmjit::x86::rsi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(indices_start)));
                a.mov(asmjit::x86::rdx,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp, stack_off(value_depth)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               slot_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        a.lea(asmjit::x86::rcx,
                              asmjit::x86::ptr(asmjit::x86::rbp,
                                               param_off(desc.base_index)));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        a.mov(asmjit::x86::rcx,
                              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                     -kDefOff));
                        break;
                    default:
                        a.xor_(asmjit::x86::ecx, asmjit::x86::ecx);
                        break;
                }
                a.mov(asmjit::x86::r8,
                      asmjit::imm(pack_write_loc(ir, desc, loc)));
                call_addr(fn_address(&ski_jit_assign_index));
                for (int i = value_depth; i < call_depth; ++i)
                    clear_slot(i);
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(value_depth)),
                      asmjit::x86::rax);
                a.test(asmjit::x86::rax, asmjit::x86::rax);
                a.jz(abort_label);
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                call_addr(fn_address(&ski_jit_free));
                clear_slot(value_depth);
                break;
            }

            case ski::bc::Op::PopHandlers: {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                a.mov(asmjit::x86::rsi, asmjit::imm(ins.a));
                a.mov(asmjit::x86::edx, asmjit::imm(ins.flags));
                call_addr(fn_address(&ski_jit_pop_handlers));
                break;
            }

            case ski::bc::Op::PushScope:
                if (ir.uses_names || ir.uses_handlers)
                    call_addr(fn_address(&ski_jit_push_scope));
                if (ir.uses_defers) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                    call_addr(fn_address(&ski_jit_push_defer_scope));
                }
                break;

            case ski::bc::Op::PopScope:
                if (ir.uses_defers) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                    call_addr(fn_address(&ski_jit_pop_defer_scope));
                }
                if (ir.uses_names || ir.uses_handlers) {
                    a.mov(asmjit::x86::rdi,
                          asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                                 -kTsOff));
                    call_addr(fn_address(&ski_jit_pop_scope));
                }
                break;

            default:
                return false;
        }
        return true;
    };
    /* Map each bytecode opcode to its bounded lowering chunk. */
    auto generic_x86_emit_group = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::Nop:
                return 0;
            case ski::bc::Op::LoadNull:
                return 0;
            case ski::bc::Op::LoadConst:
                return 0;
            case ski::bc::Op::LoadParam:
                return 0;
            case ski::bc::Op::StoreParam:
                return 0;
            case ski::bc::Op::LoadGlobal:
                return 0;
            case ski::bc::Op::LoadName:
                return 1;
            case ski::bc::Op::StoreName:
                return 1;
            case ski::bc::Op::CompoundName:
                return 1;
            case ski::bc::Op::IncDecName:
                return 1;
            case ski::bc::Op::CheckRedefine:
                return 1;
            case ski::bc::Op::DefineName:
                return 1;
            case ski::bc::Op::IterNew:
                return 1;
            case ski::bc::Op::IterNext:
                return 1;
            case ski::bc::Op::IterEnd:
                return 1;
            case ski::bc::Op::StoreGlobal:
                return 1;
            case ski::bc::Op::CompoundGlobal:
                return 2;
            case ski::bc::Op::IncDecGlobal:
                return 3;
            case ski::bc::Op::Closure:
                return 3;
            case ski::bc::Op::LoadUpvalue:
                return 3;
            case ski::bc::Op::StoreUpvalue:
                return 3;
            case ski::bc::Op::CompoundUpvalue:
                return 3;
            case ski::bc::Op::IncDecUpvalue:
                return 3;
            case ski::bc::Op::LoadSlot:
                return 3;
            case ski::bc::Op::DefineSlot:
                return 4;
            case ski::bc::Op::StoreSlot:
                return 4;
            case ski::bc::Op::CompoundSlot:
                return 5;
            case ski::bc::Op::IncDecSlot:
                return 5;
            case ski::bc::Op::CompoundParam:
                return 6;
            case ski::bc::Op::IncDecParam:
                return 6;
            case ski::bc::Op::ClearSlot:
                return 6;
            case ski::bc::Op::BinarySlots:
                return 6;
            case ski::bc::Op::BinarySlotConst:
                return 7;
            case ski::bc::Op::NewList:
                return 7;
            case ski::bc::Op::NewDict:
                return 7;
            case ski::bc::Op::NewStruct:
                return 7;
            case ski::bc::Op::NewEnum:
                return 7;
            case ski::bc::Op::GetIndex:
                return 7;
            case ski::bc::Op::GetField:
                return 7;
            case ski::bc::Op::GetFieldName:
                return 8;
            case ski::bc::Op::GetFieldOrEnum:
                return 8;
            case ski::bc::Op::GetIndexBaseCached:
                return 8;
            case ski::bc::Op::GetIndexCached:
                return 9;
            case ski::bc::Op::AssignIndex:
                return 9;
            case ski::bc::Op::CompoundIndex:
                return 10;
            case ski::bc::Op::IncDecIndex:
                return 11;
            case ski::bc::Op::Neg:
                return 12;
            case ski::bc::Op::Not:
                return 12;
            case ski::bc::Op::BitNot:
                return 12;
            case ski::bc::Op::Dup:
                return 12;
            case ski::bc::Op::CmpEq:
                return 12;
            case ski::bc::Op::CmpNe:
                return 12;
            case ski::bc::Op::CmpLt:
                return 12;
            case ski::bc::Op::CmpLe:
                return 12;
            case ski::bc::Op::CmpGt:
                return 12;
            case ski::bc::Op::CmpGe:
                return 12;
            case ski::bc::Op::Add:
                return 12;
            case ski::bc::Op::Sub:
                return 12;
            case ski::bc::Op::Mul:
                return 12;
            case ski::bc::Op::Div:
                return 12;
            case ski::bc::Op::Mod:
                return 12;
            case ski::bc::Op::BitAnd:
                return 12;
            case ski::bc::Op::BitOr:
                return 12;
            case ski::bc::Op::BitXor:
                return 12;
            case ski::bc::Op::Shl:
                return 12;
            case ski::bc::Op::Shr:
                return 12;
            case ski::bc::Op::Ushr:
                return 12;
            case ski::bc::Op::CmpJump:
                return 13;
            case ski::bc::Op::Jump:
                return 13;
            case ski::bc::Op::JumpIfFalse:
                return 13;
            case ski::bc::Op::JumpIfTrue:
                return 13;
            case ski::bc::Op::Swap:
                return 13;
            case ski::bc::Op::IsType:
                return 13;
            case ski::bc::Op::Pop:
                return 14;
            case ski::bc::Op::CallSpread:
                return 14;
            case ski::bc::Op::Call:
                return 14;
            case ski::bc::Op::CallMethod:
                return 14;
            case ski::bc::Op::ListAppendSelf:
                return 15;
            case ski::bc::Op::ListConcatSelf:
                return 15;
            case ski::bc::Op::StringAppendSelf:
                return 15;
            case ski::bc::Op::TailCall:
                return 15;
            case ski::bc::Op::Fail:
                return 15;
            case ski::bc::Op::Pass:
                return 15;
            case ski::bc::Op::Recover:
                return 15;
            case ski::bc::Op::PushFailHandler:
                return 15;
            case ski::bc::Op::PushRecoverHandler:
                return 15;
            case ski::bc::Op::PopHandler:
                return 15;
            case ski::bc::Op::EnterHandlerBody:
                return 16;
            case ski::bc::Op::LeaveHandlerBody:
                return 16;
            case ski::bc::Op::CheckResult:
                return 16;
            case ski::bc::Op::BindName:
                return 16;
            case ski::bc::Op::DeferPush:
                return 16;
            case ski::bc::Op::BindFunc:
                return 16;
            case ski::bc::Op::BindTypeArgs:
                return 16;
            case ski::bc::Op::Import:
                return 16;
            case ski::bc::Op::RuntimeError:
                return 16;
            case ski::bc::Op::SwitchCheck:
                return 16;
            case ski::bc::Op::CaseMatch:
                return 16;
            case ski::bc::Op::MatchBegin:
                return 16;
            case ski::bc::Op::MatchTest:
                return 16;
            case ski::bc::Op::MatchBind:
                return 16;
            case ski::bc::Op::Return:
                return 17;
            case ski::bc::Op::StoreBack:
                return 17;
            case ski::bc::Op::StoreResultBack:
                return 17;
            case ski::bc::Op::StoreBackPlace:
                return 17;
            case ski::bc::Op::StoreResultBackPlace:
                return 18;
            case ski::bc::Op::PopHandlers:
                return 18;
            case ski::bc::Op::PushScope:
                return 18;
            case ski::bc::Op::PopScope:
                return 18;

            default:
                return -1;
        }
    };

    /* Fused-instruction / slot-copy paths are kept in separate
     * helpers to bound the outer compile function's debug scopes. */
    auto run_generic_x86_prelude_0 = [&](std::size_t &pc) {
        (void)pc;
            const JitSlotCopyElision &elision = slot_copy_elisions[pc];
            const ski::bc::SourceLoc loc_src =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc_def =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc_load =
                pc + 3 < ir.locs.size() ? ir.locs[pc + 3]
                                           : ski::bc::SourceLoc();
            const bool exact =
                (ir.code[pc + 1].flags &
                 ski::bc::kInstrFlagStoreExact) != 0;
            const int slot_depth = ir.stack_depth[pc];
            const asmjit::Label slow = a.new_label();
            const asmjit::Label interned = a.new_label();
            const asmjit::Label done = a.new_label();
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      slot_off(elision.src_slot)));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(slow);
            a.cmp(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      slot_off(elision.tmp_slot)),
                  asmjit::imm(0));
            a.jne(slow);
            a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rax),
                  asmjit::imm(T_int));
            a.jne(slow);
            a.cmp(asmjit::x86::byte_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(int_value_t, interned))),
                  asmjit::imm(0));
            a.jne(interned);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(int_value_t, value))));
            call_addr(fn_address(&ski_jit_int));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.jmp(done);
            a.bind(interned);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)),
                  asmjit::x86::rax);
            a.jmp(done);
            a.bind(slow);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      slot_off(elision.src_slot)));
            a.mov(asmjit::x86::esi, asmjit::imm(loc_src.line));
            a.mov(asmjit::x86::edx, asmjit::imm(loc_src.column));
            call_addr(fn_address(&ski_jit_load_slot));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.mov(asmjit::x86::rdi,
                  asmjit::imm(fn_address(&ir.slots[elision.tmp_slot])));
            a.mov(asmjit::x86::rsi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)));
            a.lea(asmjit::x86::rdx,
                  asmjit::x86::ptr(
                      asmjit::x86::rbp,
                      slot_off(elision.tmp_slot)));
            a.mov(asmjit::x86::ecx, asmjit::imm(loc_def.line));
            a.mov(asmjit::x86::r8d, asmjit::imm(loc_def.column));
            call_addr(fn_address(
                exact ? &ski_jit_define_slot_exact
                      : &ski_jit_define_slot));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)),
                  asmjit::imm(0));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      slot_off(elision.tmp_slot)));
            a.mov(asmjit::x86::esi, asmjit::imm(loc_load.line));
            a.mov(asmjit::x86::edx, asmjit::imm(loc_load.column));
            call_addr(fn_address(&ski_jit_load_slot));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(slot_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.bind(done);
            pc += 3;
    };
    auto run_generic_x86_prelude_1 = [&](const ski::bc::Instr &ins, int depth) {
        (void)ins; (void)depth;
            const value_t *value = ir.consts[ins.b].value.get();
            a.mov(asmjit::x86::rax,
                  asmjit::imm(fn_address(value)));
            push_reg(depth, asmjit::x86::rax);
    };
    auto run_generic_x86_prelude_2 = [&](std::size_t &pc, int depth) {
        (void)pc; (void)depth;
            const ski::bc::SourceLoc call_loc =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const int argc = static_cast<int>(active_fused_global.argc);
            const int callee_depth = active_fused_global.stack_depth;
            const int args_depth = callee_depth + 1;
            const int call_depth = depth;
            const asmjit::Label slow_call = a.new_label();
            const asmjit::Label call_done = a.new_label();
            const asmjit::Label owned_call = a.new_label();
            a.mov(asmjit::x86::r10,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r11,
                  asmjit::imm(fn_address(&ir.call_ic[pc])));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          pending_direct_cache))),
                  asmjit::x86::r11);
            a.cmp(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(callee_depth)),
                  asmjit::imm(0));
            a.jne(owned_call);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         -kBorrowedCalleeOff));
            a.lea(asmjit::x86::rsi,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(args_depth)));
            a.mov(asmjit::x86::edx, asmjit::imm(argc));
            a.mov(asmjit::x86::rcx,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8,
                  asmjit::imm(active_fused_global.static_args));
            a.lea(asmjit::x86::r9,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(callee_depth)));
            call_addr(fn_address(&ski_jit_global_call));
            a.mov(asmjit::x86::r10,
                  asmjit::imm(fn_address(
                      &ski_jit_method_fallback_marker)));
            a.cmp(asmjit::x86::rax, asmjit::x86::r10);
            a.je(slow_call);
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.jmp(call_done);

            a.bind(owned_call);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)));
            a.lea(asmjit::x86::rsi,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(args_depth)));
            a.mov(asmjit::x86::edx, asmjit::imm(argc));
            a.mov(asmjit::x86::rcx,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8,
                  asmjit::imm(active_fused_global.static_args));
            a.xor_(asmjit::x86::r9d, asmjit::x86::r9d);
            call_addr(fn_address(&ski_jit_direct_call));
            a.mov(asmjit::x86::r10,
                  asmjit::imm(fn_address(
                      &ski_jit_method_fallback_marker)));
            a.cmp(asmjit::x86::rax, asmjit::x86::r10);
            a.je(slow_call);
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.jmp(call_done);

            a.bind(slow_call);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)));
            a.lea(asmjit::x86::rsi,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(args_depth)));
            a.mov(asmjit::x86::edx, asmjit::imm(argc));
            a.mov(asmjit::x86::ecx, asmjit::imm(call_loc.line));
            a.mov(asmjit::x86::r8d, asmjit::imm(call_loc.column));
            call_addr(fn_address(&ski_jit_invoke));
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)),
                  asmjit::x86::rax);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            call_addr(fn_address(&ski_jit_control_needs_unwind));
            a.test(asmjit::x86::eax, asmjit::x86::eax);
            a.jnz(abort_label);
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.bind(call_done);
            active_fused_global.valid = false;
    };
    auto run_generic_x86_prelude_3 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth) {
        (void)pc; (void)ins; (void)loc; (void)depth;
            const std::string &method_name = ir.consts[ins.b].name;
            const int argc = static_cast<int>(active_fused_method.argc);
            const int receiver_depth = active_fused_method.stack_depth;
            const int args_depth = receiver_depth + 1;
            const int call_depth = depth;
            const asmjit::Label slow_method = a.new_label();
            const asmjit::Label method_done = a.new_label();
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::byte_ptr(
                      asmjit::x86::r9,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          store_back_expected))),
                  asmjit::imm((ins.flags & 1) ? 1 : 0));
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         -kBorrowedCalleeOff));
            a.mov(asmjit::x86::rsi,
                  asmjit::imm(fn_address(method_name.c_str())));
            a.lea(asmjit::x86::rdx,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(args_depth)));
            a.mov(asmjit::x86::ecx, asmjit::imm(argc));
            a.mov(asmjit::x86::r8,
                  asmjit::imm(fn_address(&ir.call_method_ic[pc])));
            {
                /*
                 * Registered runtime callbacks use the platform's native
                 * calling convention, while generated helper calls follow the
                 * SysV-style JIT convention.  Those match on SysV targets but
                 * not on Windows, so route through the JIT-ABI wrapper there.
                 */
#if defined(_WIN32)
                const ski::jit::invoke_method_cached_borrowed_fn direct =
                    nullptr;
#else
                const ski::jit::invoke_method_cached_borrowed_fn direct =
                    ski::jit::invoke_method_cached_borrowed();
#endif
                if (direct)
                    call_addr(fn_address(direct));
                else
                    call_addr(fn_address(
                        &ski_jit_invoke_method_cached_borrowed));
            }
            a.mov(asmjit::x86::r10,
                  asmjit::imm(fn_address(
                      &ski_jit_method_fallback_marker)));
            a.cmp(asmjit::x86::rax, asmjit::x86::r10);
            a.je(slow_method);
            for (int i = receiver_depth; i < call_depth; ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, stack_off(receiver_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.jmp(method_done);

            a.bind(slow_method);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(receiver_depth)));
            a.mov(asmjit::x86::rsi,
                  asmjit::imm(fn_address(method_name.c_str())));
            a.lea(asmjit::x86::rdx,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(depth - argc)));
            a.mov(asmjit::x86::ecx, asmjit::imm(argc));
            a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
            a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
            a.sub(asmjit::x86::rsp, 16);
            a.mov(asmjit::x86::qword_ptr(asmjit::x86::rsp),
                  asmjit::imm((ins.flags & 1) ? 1 : 0));
            call_addr(fn_address(&ski_jit_invoke_method));
            a.add(asmjit::x86::rsp, 16);
            for (int i = receiver_depth; i < call_depth; ++i)
                clear_slot(i);
            push_reg(receiver_depth, asmjit::x86::rax);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            call_addr(fn_address(&ski_jit_control_needs_unwind));
            a.test(asmjit::x86::eax, asmjit::x86::eax);
            a.jnz(abort_label);
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(receiver_depth)));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.bind(method_done);
            active_fused_method.valid = false;
    };
    auto run_generic_x86_prelude_4 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc) {
        (void)pc; (void)loc;
            const uint32_t raw_count =
                active_fused_global_literal.raw_count;
            const uint32_t count_flags =
                (active_fused_global_literal.count << 2) |
                (active_fused_global_literal.is_dict ? 2u : 0u) |
                (active_fused_global_literal.frozen ? 1u : 0u) |
                (active_fused_global_literal.borrow_dict_keys
                     ? 0x80000000u
                     : 0u);
            const int callee_depth =
                active_fused_global_literal.stack_depth;
            const int items_depth = callee_depth + 1;
            const ski::bc::SourceLoc call_loc =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            a.mov(asmjit::x86::r10,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r11,
                  asmjit::imm(fn_address(
                      &ir.call_ic[active_fused_global_literal.call_pc])));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          pending_direct_cache))),
                  asmjit::x86::r11);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         -kBorrowedCalleeOff));
            a.lea(asmjit::x86::rsi,
                  asmjit::x86::ptr(asmjit::x86::rbp,
                                   stack_off(items_depth)));
            a.mov(asmjit::x86::edx, asmjit::imm(count_flags));
            a.mov(asmjit::x86::rcx,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
            a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(call_loc)));
            call_addr(fn_address(&ski_jit_global_literal_call));
            for (int i = callee_depth;
                 i < callee_depth + 1 + static_cast<int>(raw_count); ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(callee_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            pc += 1;
            active_fused_global_literal.valid = false;
    };
    auto run_generic_x86_prelude_5 = [&](std::size_t &pc, const JitFusedCmp &fused_cmp) {
        (void)pc; (void)fused_cmp;
            const int d = fused_cmp.stack_depth;
            const ski::bc::SourceLoc loc0 =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc1 =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc2 =
                pc + 2 < ir.locs.size() ? ir.locs[pc + 2]
                                           : ski::bc::SourceLoc();
            asmjit::Label slow = a.new_label();
            asmjit::Label done = a.new_label();
            auto load_fast = [&](const JitCmpOperand &operand,
                                 const asmjit::x86::Gp &ptr,
                                 const asmjit::x86::Gp &value) {
                if (operand.kind == JitCmpOperand::ConstInt) {
                    a.mov(value, asmjit::imm(operand.value));
                    return;
                }
                a.mov(ptr,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp,
                          operand.kind == JitCmpOperand::Slot
                              ? slot_off(operand.index)
                              : param_off(operand.index)));
                a.test(ptr, ptr);
                a.jz(slow);
                a.cmp(asmjit::x86::dword_ptr(ptr),
                      asmjit::imm(T_int));
                a.jne(slow);
                a.mov(value,
                      asmjit::x86::qword_ptr(
                          ptr, static_cast<int>(
                                   offsetof(int_value_t, value))));
            };
            load_fast(fused_cmp.left, asmjit::x86::rdi,
                      asmjit::x86::r10);
            load_fast(fused_cmp.right, asmjit::x86::rsi,
                      asmjit::x86::rax);
            clear_slot(d);
            clear_slot(d + 1);
            a.cmp(asmjit::x86::r10, asmjit::x86::rax);
            asmjit::x86::CondCode cond = asmjit::x86::CondCode::kNE;
            asmjit::x86::CondCode inverse = asmjit::x86::CondCode::kE;
            switch (fused_cmp.op) {
                case 1:
                    cond = asmjit::x86::CondCode::kSignedGT;
                    inverse = asmjit::x86::CondCode::kSignedLE;
                    break;
                case 2:
                    cond = asmjit::x86::CondCode::kSignedLT;
                    inverse = asmjit::x86::CondCode::kSignedGE;
                    break;
                case 3:
                    cond = asmjit::x86::CondCode::kNE;
                    inverse = asmjit::x86::CondCode::kE;
                    break;
                case 4:
                    cond = asmjit::x86::CondCode::kE;
                    inverse = asmjit::x86::CondCode::kNE;
                    break;
                case 5:
                    cond = asmjit::x86::CondCode::kSignedGE;
                    inverse = asmjit::x86::CondCode::kSignedLT;
                    break;
                case 6:
                    cond = asmjit::x86::CondCode::kSignedLE;
                    inverse = asmjit::x86::CondCode::kSignedGT;
                    break;
                default:
                    break;
            }
            a.j(fused_cmp.jump_true ? cond : inverse,
                target_label(fused_cmp.target));
            a.jmp(done);

            a.bind(slow);
            auto load_slow = [&](const JitCmpOperand &operand,
                                 const ski::bc::SourceLoc &src_loc,
                                 int target_depth) {
                switch (operand.kind) {
                    case JitCmpOperand::ConstInt:
                        a.mov(asmjit::x86::rdi,
                              asmjit::imm(operand.value));
                        call_addr(fn_address(&ski_jit_int));
                        push_reg(target_depth, asmjit::x86::rax);
                        break;
                    case JitCmpOperand::Slot:
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  slot_off(operand.index)));
                        a.mov(asmjit::x86::esi,
                              asmjit::imm(src_loc.line));
                        a.mov(asmjit::x86::edx,
                              asmjit::imm(src_loc.column));
                        call_addr(fn_address(&ski_jit_load_slot));
                        push_reg(target_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        break;
                    case JitCmpOperand::Param:
                        a.mov(asmjit::x86::rdi,
                              asmjit::x86::qword_ptr(
                                  asmjit::x86::rbp,
                                  param_off(operand.index)));
                        call_addr(fn_address(&ski_jit_dup));
                        push_reg(target_depth, asmjit::x86::rax);
                        a.test(asmjit::x86::rax, asmjit::x86::rax);
                        a.jz(abort_label);
                        break;
                }
            };
            load_slow(fused_cmp.left, loc0, d);
            load_slow(fused_cmp.right, loc1, d + 1);
            a.mov(asmjit::x86::edi, asmjit::imm(fused_cmp.op));
            a.mov(asmjit::x86::rsi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         stack_off(d)));
            a.mov(asmjit::x86::rdx,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         stack_off(d + 1)));
            a.lea(asmjit::x86::rcx,
                  asmjit::x86::ptr(asmjit::x86::rbp, -kStatusOff));
            a.mov(asmjit::x86::r8d, asmjit::imm(loc2.line));
            a.mov(asmjit::x86::r9d, asmjit::imm(loc2.column));
            call_addr(fn_address(&ski_jit_compare));
            clear_slot(d);
            clear_slot(d + 1);
            a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rbp, -kStatusOff),
                  asmjit::imm(0));
            a.je(abort_label);
            a.test(asmjit::x86::al, asmjit::x86::al);
            if (fused_cmp.jump_true)
                a.jnz(target_label(fused_cmp.target));
            else
                a.jz(target_label(fused_cmp.target));
            a.bind(done);
            pc += 2;
    };
    auto run_generic_x86_prelude_6 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc, const JitFusedTruthy &fused_truthy) {
        (void)pc; (void)loc; (void)fused_truthy;
            const int d = fused_truthy.stack_depth;
            const asmjit::Label slow = a.new_label();
            const asmjit::Label check_bool = a.new_label();
            const asmjit::Label check_null = a.new_label();
            const asmjit::Label have = a.new_label();
            const asmjit::Label done = a.new_label();
            const int ptr_off =
                fused_truthy.operand.kind == JitCmpOperand::Slot
                    ? slot_off(fused_truthy.operand.index)
                    : param_off(fused_truthy.operand.index);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, ptr_off));
            a.test(asmjit::x86::rdi, asmjit::x86::rdi);
            a.jz(slow);
            a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                  asmjit::imm(T_int));
            a.jne(check_bool);
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rdi,
                      static_cast<int>(offsetof(int_value_t, value))));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.setne(asmjit::x86::al);
            a.movzx(asmjit::x86::eax, asmjit::x86::al);
            a.cmp(asmjit::x86::byte_ptr(
                      asmjit::x86::rdi,
                      static_cast<int>(offsetof(int_value_t, interned))),
                  asmjit::imm(0));
            a.jne(have);
            a.mov(asmjit::x86::dword_ptr(asmjit::x86::rbp, -kStatusOff),
                  asmjit::x86::eax);
            call_addr(fn_address(&ski_jit_free));
            a.mov(asmjit::x86::eax,
                  asmjit::x86::dword_ptr(asmjit::x86::rbp, -kStatusOff));
            a.jmp(have);
            a.bind(check_bool);
            a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                  asmjit::imm(T_bool));
            a.jne(check_null);
            a.movzx(asmjit::x86::eax,
                    asmjit::x86::byte_ptr(
                        asmjit::x86::rdi,
                        static_cast<int>(offsetof(bool_value_t, value))));
            a.jmp(have);
            a.bind(check_null);
            a.cmp(asmjit::x86::dword_ptr(asmjit::x86::rdi),
                  asmjit::imm(T_null));
            a.jne(slow);
            a.xor_(asmjit::x86::eax, asmjit::x86::eax);
            a.bind(have);
            clear_slot(d);
            a.test(asmjit::x86::al, asmjit::x86::al);
            if (fused_truthy.jump_true)
                a.jnz(target_label(fused_truthy.target));
            else
                a.jz(target_label(fused_truthy.target));
            a.jmp(done);

            a.bind(slow);
            if (fused_truthy.operand.kind == JitCmpOperand::Slot) {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp,
                          slot_off(fused_truthy.operand.index)));
                a.mov(asmjit::x86::esi, asmjit::imm(loc.line));
                a.mov(asmjit::x86::edx, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_slot));
            } else {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(
                          asmjit::x86::rbp,
                          param_off(fused_truthy.operand.index)));
                call_addr(fn_address(&ski_jit_dup));
            }
            push_reg(d, asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            a.mov(asmjit::x86::rdi, asmjit::x86::rax);
            call_addr(fn_address(&ski_jit_truthy));
            clear_slot(d);
            a.test(asmjit::x86::al, asmjit::x86::al);
            if (fused_truthy.jump_true)
                a.jnz(target_label(fused_truthy.target));
            else
                a.jz(target_label(fused_truthy.target));
            a.bind(done);
            pc += 1;
    };
    auto run_generic_x86_prelude_7 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc, const JitFusedLiteralCall &fused_literal) {
        (void)pc; (void)loc; (void)fused_literal;
            const ski::bc::SourceLoc call_loc =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const uint32_t count_flags =
                (fused_literal.count << 2) |
                (fused_literal.is_dict ? 2u : 0u) |
                (fused_literal.frozen ? 1u : 0u);
            a.mov(asmjit::x86::r10,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r11,
                  asmjit::imm(fn_address(
                      &ir.call_ic[fused_literal.call_pc])));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          pending_direct_cache))),
                  asmjit::x86::r11);
            a.mov(asmjit::x86::rdi,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(fused_literal.callee_depth)));
            a.lea(asmjit::x86::rsi,
                  asmjit::x86::ptr(
                      asmjit::x86::rbp,
                      stack_off(fused_literal.stack_depth -
                                static_cast<int>(fused_literal.raw_count))));
            a.mov(asmjit::x86::edx, asmjit::imm(count_flags));
            a.mov(asmjit::x86::rcx,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8, asmjit::imm(pack_loc(loc)));
            a.mov(asmjit::x86::r9, asmjit::imm(pack_loc(call_loc)));
            call_addr(fn_address(&ski_jit_literal_call));
            for (int i = fused_literal.callee_depth;
                 i < fused_literal.stack_depth; ++i)
                clear_slot(i);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp,
                      stack_off(fused_literal.callee_depth)),
                  asmjit::x86::rax);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            pc += 1;
    };
    auto run_generic_x86_prelude_8 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth, const JitFusedGlobalCall &fused_global) {
        (void)pc; (void)ins; (void)loc; (void)depth; (void)fused_global;
            const ski::bc::GlobalAccessCacheEntry &cache =
                ir.global_ic[pc];
            const uint64_t cache_addr = fn_address(&cache);
            const asmjit::Label slow = a.new_label();
            const asmjit::Label hit = a.new_label();
            a.mov(asmjit::x86::r8,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(ski::jit::thread_state, ctx))));
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(eval_context, scopes) +
                          offsetof(scope_context, global_scope_raw))));
            a.mov(asmjit::x86::rax, asmjit::imm(cache_addr));
            a.cmp(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry, owner))));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(eval_context, scopes) +
                          offsetof(scope_context, global_generation))));
            a.cmp(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry,
                          generation))));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry, symbol))));
            a.test(asmjit::x86::r9, asmjit::x86::r9);
            a.jz(slow);
            a.cmp(asmjit::x86::byte_ptr(
                      asmjit::x86::r9,
                      static_cast<int>(
                          offsetof(struct symbol, is_uninitialized))),
                  asmjit::imm(0));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r9,
                      static_cast<int>(offsetof(struct symbol, val))));
            a.test(asmjit::x86::r9, asmjit::x86::r9);
            a.jz(slow);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff),
                  asmjit::x86::r9);
            a.jmp(hit);
            a.bind(slow);
            a.mov(asmjit::x86::rdi,
                  asmjit::imm(fn_address(&ir)));
            a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
            a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
            a.mov(asmjit::x86::rcx, asmjit::imm(cache_addr));
            a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
            a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_global_borrowed));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff),
                  asmjit::x86::rax);
            a.bind(hit);
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            clear_slot(depth);
            active_fused_global = fused_global;
    };
    auto run_generic_x86_prelude_9 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, const JitFusedGlobalLiteralCall &fused_global_literal) {
        (void)pc; (void)ins; (void)loc; (void)fused_global_literal;
            const ski::bc::GlobalAccessCacheEntry &cache =
                ir.global_ic[pc];
            const uint64_t cache_addr = fn_address(&cache);
            const asmjit::Label slow = a.new_label();
            const asmjit::Label hit = a.new_label();
            a.mov(asmjit::x86::r8,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::r8,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(ski::jit::thread_state, ctx))));
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(eval_context, scopes) +
                          offsetof(scope_context, global_scope_raw))));
            a.mov(asmjit::x86::rax, asmjit::imm(cache_addr));
            a.cmp(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry, owner))));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r8,
                      static_cast<int>(
                          offsetof(eval_context, scopes) +
                          offsetof(scope_context, global_generation))));
            a.cmp(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry,
                          generation))));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rax,
                      static_cast<int>(offsetof(
                          ski::bc::GlobalAccessCacheEntry, symbol))));
            a.test(asmjit::x86::r9, asmjit::x86::r9);
            a.jz(slow);
            a.cmp(asmjit::x86::byte_ptr(
                      asmjit::x86::r9,
                      static_cast<int>(
                          offsetof(struct symbol, is_uninitialized))),
                  asmjit::imm(0));
            a.jne(slow);
            a.mov(asmjit::x86::r9,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r9,
                      static_cast<int>(offsetof(struct symbol, val))));
            a.test(asmjit::x86::r9, asmjit::x86::r9);
            a.jz(slow);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff),
                  asmjit::x86::r9);
            a.jmp(hit);
            a.bind(slow);
            a.mov(asmjit::x86::rdi,
                  asmjit::imm(fn_address(&ir)));
            a.mov(asmjit::x86::esi, asmjit::imm(ins.a));
            a.mov(asmjit::x86::edx, asmjit::imm(ins.b));
            a.mov(asmjit::x86::rcx, asmjit::imm(cache_addr));
            a.mov(asmjit::x86::r8d, asmjit::imm(loc.line));
            a.mov(asmjit::x86::r9d, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_global_borrowed));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff),
                  asmjit::x86::rax);
            a.bind(hit);
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff));
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(abort_label);
            active_fused_global_literal = fused_global_literal;
    };
    auto run_generic_x86_prelude_10 = [&](const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth, const JitFusedMethodCall &fused_method) {
        (void)ins; (void)loc; (void)depth; (void)fused_method;
            const asmjit::Label missing = a.new_label();
            const asmjit::Label ready = a.new_label();
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, slot_off(ins.b)));
            clear_slot(depth);
            a.test(asmjit::x86::rax, asmjit::x86::rax);
            a.jz(missing);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::rbp, -kBorrowedCalleeOff),
                  asmjit::x86::rax);
            a.jmp(ready);
            a.bind(missing);
            a.xor_(asmjit::x86::edi, asmjit::x86::edi);
            a.mov(asmjit::x86::esi, asmjit::imm(loc.line));
            a.mov(asmjit::x86::edx, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_slot));
            a.jmp(abort_label);
            a.bind(ready);
            active_fused_method = fused_method;
    };

    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        a.bind(labels[pc]);
        if (poll_at[pc]) {
            const asmjit::Label poll_ok = a.new_label();
            a.mov(asmjit::x86::r10,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          poll_countdown))));
            a.sub(asmjit::x86::rax, asmjit::imm(1));
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          poll_countdown))),
                  asmjit::x86::rax);
            a.jnz(poll_ok);
            a.mov(asmjit::x86::qword_ptr(
                      asmjit::x86::r10,
                      static_cast<int>(offsetof(
                          ski::jit::thread_state,
                          poll_countdown))),
                  asmjit::imm(32));
            a.mov(asmjit::x86::rdi, asmjit::x86::r10);
            call_addr(fn_address(&ski_jit_poll));
            a.test(asmjit::x86::eax, asmjit::x86::eax);
            a.jnz(abort_label);
            a.bind(poll_ok);
        }
        if (pc < slot_copy_elisions.size() &&
            slot_copy_elisions[pc].src_slot != UINT32_MAX) {
            run_generic_x86_prelude_0(pc);
            continue;
        }
        const int depth = ir.stack_depth[pc];
        if (depth < 0)
            continue;

        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc]
                                   : ski::bc::SourceLoc();
        if (active_fused_global_literal.valid &&
            active_fused_global_literal.borrow_dict_keys &&
            pc >= active_fused_global_literal.item_start_pc &&
            pc < active_fused_global_literal.literal_pc &&
            ((pc - active_fused_global_literal.item_start_pc) % 2u) == 0) {
            run_generic_x86_prelude_1(ins, depth);
            continue;
        }
        if (active_fused_global.valid &&
            pc == active_fused_global.call_pc) {
            run_generic_x86_prelude_2(pc, depth);
            continue;
        }
        if (active_fused_method.valid &&
            pc == active_fused_method.call_pc) {
            run_generic_x86_prelude_3(pc, ins, loc, depth);
            continue;
        }
        if (active_fused_global_literal.valid &&
            pc == active_fused_global_literal.literal_pc) {
            run_generic_x86_prelude_4(pc, loc);
            continue;
        }
        const JitFusedCmp fused_cmp =
            jit_detect_fused_cmp(ir, pc, cmp_targets);
        if (fused_cmp.valid) {
            run_generic_x86_prelude_5(pc, fused_cmp);
            continue;
        }
        const JitFusedTruthy fused_truthy =
            jit_detect_fused_truthy(ir, pc, cmp_targets);
        if (fused_truthy.valid) {
            run_generic_x86_prelude_6(pc, loc, fused_truthy);
            continue;
        }
        const JitFusedLiteralCall fused_literal =
            jit_detect_fused_literal_call(ir, pc, cmp_targets);
        if (fused_literal.valid) {
            run_generic_x86_prelude_7(pc, loc, fused_literal);
            continue;
        }
        const JitFusedGlobalCall fused_global =
            jit_detect_fused_global_call(ir, pc, cmp_targets);
        if (fused_global.valid) {
            run_generic_x86_prelude_8(pc, ins, loc, depth, fused_global);
            continue;
        }
        const JitFusedGlobalLiteralCall fused_global_literal =
            jit_detect_fused_global_literal_call(ir, pc, cmp_targets);
        if (fused_global_literal.valid) {
            run_generic_x86_prelude_9(pc, ins, loc, fused_global_literal);
            continue;
        }
        const JitFusedMethodCall fused_method =
            jit_detect_fused_method_call(ir, pc, cmp_targets);
        if (fused_method.valid) {
            run_generic_x86_prelude_10(ins, loc, depth, fused_method);
            continue;
        }
        size_t skip_next_pc = 0;
        const ski::bc::Op op =
            static_cast<ski::bc::Op>(ins.op);
        switch (generic_x86_emit_group(op)) {
            case 0:
                emit_generic_x86_0(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 1:
                emit_generic_x86_1(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 2:
                emit_generic_x86_2(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 3:
                emit_generic_x86_3(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 4:
                emit_generic_x86_4(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 5:
                emit_generic_x86_5(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 6:
                emit_generic_x86_6(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 7:
                emit_generic_x86_7(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 8:
                emit_generic_x86_8(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 9:
                emit_generic_x86_9(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 10:
                emit_generic_x86_10(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 11:
                emit_generic_x86_11(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 12:
                emit_generic_x86_12(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 13:
                emit_generic_x86_13(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 14:
                emit_generic_x86_14(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 15:
                emit_generic_x86_15(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 16:
                emit_generic_x86_16(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 17:
                emit_generic_x86_17(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 18:
                emit_generic_x86_18(pc, ins, op, depth, loc, skip_next_pc);
                break;
            default:
                a.jmp(abort_label);
                break;
                }

        if (skip_next_pc)
            pc += skip_next_pc;
    }

    a.bind(end_label);
    if (top_level) {
        const int final_depth =
            ir.stack_depth.size() > ir.code.size()
                ? ir.stack_depth[ir.code.size()]
                : -1;
        if (final_depth > 0) {
            const int value_depth = final_depth - 1;
            a.mov(asmjit::x86::rax,
                  asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         stack_off(value_depth)));
            a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         -kResultOff),
                  asmjit::x86::rax);
            clear_slot(value_depth);
        } else {
            call_addr(fn_address(&ski_jit_null));
            a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                         -kResultOff),
                  asmjit::x86::rax);
        }
    } else {
        call_addr(fn_address(&ski_jit_null));
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kResultOff),
              asmjit::x86::rax);
    }
    a.jmp(epilogue_label);

    a.bind(abort_label);
    if (ir.uses_handlers) {
        const asmjit::Label no_handler = a.new_label();
        a.mov(asmjit::x86::rax,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.mov(asmjit::x86::rsi,
              asmjit::x86::qword_ptr(
                  asmjit::x86::rax,
                  static_cast<int>(offsetof(
                      ski::jit::thread_state,
                      frame_handler_mark))));
        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
        call_addr(fn_address(&ski_jit_unwind));
        a.cmp(asmjit::x86::rax, asmjit::imm(-1));
        a.je(no_handler);
        for (size_t i = 0; i < handler_targets.size(); ++i) {
            a.cmp(asmjit::x86::rax, asmjit::imm(handler_targets[i]));
            a.je(handler_dispatch[i]);
        }
        a.jmp(no_handler);

        for (size_t i = 0; i < handler_targets.size(); ++i) {
            a.bind(handler_dispatch[i]);
            const uint32_t target = handler_targets[i];
            const int target_depth = handler_depths[i];
            const int start = target_depth - 1;
            if (target < labels.size() && start >= 0 &&
                start < static_cast<int>(ir.max_stack)) {
                const uint32_t count =
                    ir.max_stack - static_cast<uint32_t>(start);
                a.lea(asmjit::x86::rdi,
                      asmjit::x86::ptr(asmjit::x86::rbp,
                                       stack_off(start)));
                a.mov(asmjit::x86::esi, asmjit::imm(count));
                call_addr(fn_address(&ski_jit_drop_slots));
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_take_unwind_value));
                a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                             stack_off(start)),
                      asmjit::x86::rax);
            } else {
                a.mov(asmjit::x86::rdi,
                      asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_take_unwind_value));
                a.mov(asmjit::x86::rdi, asmjit::x86::rax);
                call_addr(fn_address(&ski_jit_free));
            }
            a.jmp(target < labels.size() ? labels[target] : end_label);
        }
        a.bind(no_handler);
    }
    a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kResultOff),
          asmjit::imm(0));

    a.bind(epilogue_label);
    if (ir.uses_defers) {
        const asmjit::Label defer_done = a.new_label();
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        call_addr(fn_address(&ski_jit_run_frame_defers));
        a.test(asmjit::x86::eax, asmjit::x86::eax);
        a.jz(defer_done);
        a.mov(asmjit::x86::qword_ptr(asmjit::x86::rbp, -kResultOff),
              asmjit::imm(0));
        a.bind(defer_done);
    }
    if (ir.checks_return_type && !ir.returns_exact) {
        const asmjit::Label ret_done = a.new_label();
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kDefOff));
        a.test(asmjit::x86::rdi, asmjit::x86::rdi);
        a.jz(ret_done);
        a.lea(asmjit::x86::rsi,
              asmjit::x86::ptr(asmjit::x86::rbp, -kResultOff));
        call_addr(fn_address(&ski_jit_coerce_return));
        a.bind(ret_done);
    }
    if (ir.may_need_type_env) {
        const asmjit::Label env_done = a.new_label();
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp,
                                    -kTypeEnvMarkOff));
        a.cmp(asmjit::x86::rdi, asmjit::imm(-1));
        a.je(env_done);
        call_addr(fn_address(&ski_jit_type_env_restore));
        a.bind(env_done);
    }
    if (!simple_epilogue) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.mov(asmjit::x86::rsi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kRootMarkOff));
        call_addr(fn_address(&ski_jit_pop_roots));
    }
    if (ir.has_closures || ir.uses_defers) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.mov(asmjit::x86::rsi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kCellMarkOff));
        call_addr(fn_address(&ski_jit_close_cells));
    }
    if (ir.uses_handlers) {
        a.mov(asmjit::x86::rax,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.mov(asmjit::x86::rdi, asmjit::x86::rax);
        a.mov(asmjit::x86::rsi,
              asmjit::x86::qword_ptr(
                  asmjit::x86::rax,
                  static_cast<int>(offsetof(ski::jit::thread_state,
                                            frame_handler_mark))));
        call_addr(fn_address(ski_jit_discard_handlers));
    }
    if (simple_epilogue) {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.lea(asmjit::x86::rsi,
              asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
        a.mov(asmjit::x86::edx, asmjit::imm(value_count));
        a.mov(asmjit::x86::rcx,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kRootMarkOff));
        call_addr(fn_address(&ski_jit_finish_frame));
    } else {
        a.mov(asmjit::x86::rdi,
              asmjit::x86::qword_ptr(asmjit::x86::rbp, -kTsOff));
        a.lea(asmjit::x86::rsi,
              asmjit::x86::ptr(asmjit::x86::rbp, -values_low));
        a.mov(asmjit::x86::edx, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_cleanup));
    }
    a.mov(asmjit::x86::rax,
          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kResultOff));
#if defined(_WIN32)
    a.mov(asmjit::x86::rdi,
          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kSavedRdiOff));
    a.mov(asmjit::x86::rsi,
          asmjit::x86::qword_ptr(asmjit::x86::rbp, -kSavedRsiOff));
#endif
    a.mov(asmjit::x86::rsp, asmjit::x86::rbp);
    a.pop(asmjit::x86::rbp);
    a.ret();

    if (dump) {
        std::fprintf(stderr, "[jit] compile %s\n%s\n",
                     ir.name.empty() ? "<anonymous>" : ir.name.c_str(),
                     logger.data());
    }

    void (*entry)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(runtime_state().mutex);
        asmjit::Error err = rt.add(&entry, &code);
        if (err != asmjit::kErrorOk) {
            if (read_bool_env("SKI_JIT_DEBUG", false))
                std::fprintf(stderr, "[jit] asmjit error: %s\n",
                             asmjit::stringify_error(err));
            return nullptr;
        }
    }

    JitCode *result = new JitCode;
    result->ir = &ir;
    result->runtime = &rt;
    result->entry = entry;
    result->size = code.code_size();
    result->top_level = top_level;
    return result;
}

/* Dedicated unboxed scalar JIT entry for eligible ScalarPlan functions.
 * The generic JIT entry is still compiled and used as the entry-guard
 * fallback whenever an argument does not have the statically expected scalar
 * kind. */
JitCode *compile_scalar(const ski::bc::BytecodeIr &ir,
                        void (*fallback_entry)()) {
    using namespace asmjit::x86;
    using SK = ski::bc::ScalarKind;
    if (!can_compile_scalar(ir, false, false))
        return nullptr;
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;

    asmjit::JitRuntime &rt = runtime_state().runtime;
    asmjit::CodeHolder code;
    if (code.init(rt.environment(), rt.cpu_features()) != asmjit::kErrorOk)
        return nullptr;
    asmjit::StringLogger logger;
    const bool dump = read_bool_env("SKI_JIT_DUMP", false);
    if (dump)
        code.set_logger(&logger);
    Assembler a(&code);

    const std::size_t code_size = ir.code.size();
    std::vector<asmjit::Label> labels(code_size);
    for (asmjit::Label &label : labels)
        label = a.new_label();
    const asmjit::Label end_label = a.new_label();
    const asmjit::Label abort_label = a.new_label();
    const asmjit::Label epilogue_label = a.new_label();
    const asmjit::Label fallback_label = a.new_label();

    std::vector<bool> poll_at(code_size, false);
    for (std::size_t pc = 0; pc < code_size; ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Jump:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
                if (ins.b < labels.size() && ins.b <= pc)
                    poll_at[ins.b] = true;
                break;
            case ski::bc::Op::TailCall:
                if (!ir.code.empty())
                    poll_at[0] = true;
                break;
            default:
                break;
        }
    }

    std::vector<jit_scalar_direct_site> direct_sites;
    if (!analyze_jit_scalar_direct_sites(ir, direct_sites))
        return nullptr;
    bool has_self_calls = false;
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::LoadGlobal && op != ski::bc::Op::LoadName &&
            op != ski::bc::Op::Call && op != ski::bc::Op::TailCall)
            continue;
        if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0) {
            has_self_calls = true;
            break;
        }
    }
    /* Every scalar function gets the boxed wrapper plus the internal unboxed
     * ABI so direct scalar callers can invoke it without boxing. */
    const bool recursive = true;
    const asmjit::Label internal_entry = a.new_label();

    uint32_t method_fields = 0;
    const bool flattened_method =
        ski::bc::scalar_plan_flattened_method(
            ir, plan, method_fields);
    const uint32_t nparams = static_cast<uint32_t>(plan.params.size());
    const uint32_t nslots =
        static_cast<uint32_t>(ir.slots.size());
    const uint32_t max_stack = ir.max_stack;
    const uint32_t raw_arg_count = nparams > 0 ? nparams : 1;
    uint32_t max_call_args = nparams;
    for (const jit_scalar_direct_site &site : direct_sites) {
        const uint32_t param_count =
            static_cast<uint32_t>(site.desc->scalar_param_kinds.size());
        if (param_count > max_call_args)
            max_call_args = param_count;
    }
    const bool has_calls = has_self_calls || !direct_sites.empty();
    const uint32_t scratch_count =
        has_calls ? max_call_args + 1 : kScalarScratchSlots;
    const uint32_t out_scratch_index = has_calls ? max_call_args : 0;
    const uint32_t direct_base_index =
        nparams + nslots + max_stack + scratch_count;
    const uint32_t value_count = nparams + nslots + max_stack +
                                 scratch_count +
                                 static_cast<uint32_t>(direct_sites.size()) * 2;
    if (value_count > 512)
        return nullptr;
    const int values_low = kHeaderSize + static_cast<int>(value_count) * 8;
    const int frame_size = (values_low + 15) & ~15;
#if defined(_WIN32)
    if (frame_size > 3072)
        return nullptr;
#endif

    auto value_off = [&](uint32_t index) -> int {
        return -values_low + static_cast<int>(index) * 8;
    };
    auto param_off = [&](uint32_t index) -> int {
        return value_off(index);
    };
    auto ir_param_index = [&](uint32_t ir_index) -> uint32_t {
        if (!flattened_method)
            return ir_index;
        if (ir_index == 0 || ir_index >= ir.nparams)
            return UINT32_MAX;
        return method_fields + ir_index - 1;
    };
    auto slot_off = [&](uint32_t index) -> int {
        return value_off(nparams + index);
    };
    auto stack_off = [&](int depth) -> int {
        return value_off(nparams + nslots + static_cast<uint32_t>(depth));
    };
    auto scratch_off = [&](uint32_t index) -> int {
        return value_off(nparams + nslots + max_stack + index);
    };
    auto direct_entry_off = [&](size_t index) -> int {
        return value_off(direct_base_index +
                         static_cast<uint32_t>(index) * 2);
    };
    auto direct_def_off = [&](size_t index) -> int {
        return value_off(direct_base_index +
                         static_cast<uint32_t>(index) * 2 + 1);
    };
    std::vector<int> direct_site_at_pc(code_size, -1);
    for (size_t i = 0; i < direct_sites.size(); ++i)
        direct_site_at_pc[direct_sites[i].call_pc] = static_cast<int>(i);
    const int tail_entry_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, entry));
    const int tail_def_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, def));
    const int tail_args_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, args));
    auto target_label = [&](uint32_t target) -> asmjit::Label {
        return target < labels.size() ? labels[target] : end_label;
    };
    auto call_addr = [&](uint64_t address) {
        a.mov(r11, asmjit::imm(address));
        a.call(r11);
    };
    auto frame_load = [&](const Gp &reg, int off) {
        a.mov(reg, qword_ptr(rbp, off));
    };
    auto frame_store = [&](int off, const Gp &reg) {
        a.mov(qword_ptr(rbp, off), reg);
    };

    if (recursive) {
        struct guard_site {
            uint32_t slot = 0;
            uint32_t name = 0;
        };
        std::vector<guard_site> guards;
        for (const ski::bc::Instr &ins : ir.code) {
            const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
            if (op != ski::bc::Op::LoadGlobal &&
                op != ski::bc::Op::LoadName)
                continue;
            if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0)
                continue;
            if (ins.b >= ir.consts.size())
                return nullptr;
            bool duplicate = false;
            for (const guard_site &existing : guards) {
                if (existing.slot == ins.a &&
                    existing.name == ins.b) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                guards.push_back(
                    {static_cast<uint32_t>(ins.a),
                     static_cast<uint32_t>(ins.b)});
        }

        uint32_t w_slot_count = 0;
        auto w_alloc = [&]() {
            return -8 * static_cast<int>(++w_slot_count);
        };
        const int w_ts = w_alloc();
        const int w_def = w_alloc();
        const int w_args = w_alloc();
        const int w_argc = w_alloc();
        const int w_orig_rdi = w_alloc();
        const int w_orig_rsi = w_alloc();
        const int w_out = w_alloc();
        const int w_raw_base =
            -8 * static_cast<int>(w_slot_count + raw_arg_count);
        const int w_frame_size =
            (8 * static_cast<int>(w_slot_count + raw_arg_count) + 15) & ~15;

        const asmjit::Label wrapper_fail = a.new_label();
        const asmjit::Label wrapper_epilogue = a.new_label();
        const asmjit::Label wrapper_tail_loop = a.new_label();
        const asmjit::Label wrapper_status_ready = a.new_label();

        /* Boxed recursive entry wrapper: validate boxed arguments, enforce
         * the self-binding guard, unbox into a raw i64 array, call the
         * internal unboxed entry, then box and coerce the result. */
        a.push(rbp);
        a.mov(rbp, rsp);
        a.sub(rsp, w_frame_size);
#if defined(_WIN32)
        frame_store(w_ts, rcx);
        frame_store(w_def, rdx);
        frame_store(w_args, r8);
        frame_store(w_argc, r9);
        frame_store(w_orig_rdi, rdi);
        frame_store(w_orig_rsi, rsi);
#else
        frame_store(w_ts, rdi);
        frame_store(w_def, rsi);
        frame_store(w_args, rdx);
        frame_store(w_argc, rcx);
        frame_store(w_orig_rdi, rdi);
        frame_store(w_orig_rsi, rsi);
#endif
        a.cmp(dword_ptr(rbp, w_argc), asmjit::imm(ir.nparams));
        a.jne(fallback_label);
        if (ir.nparams > 0) {
            a.mov(r11, qword_ptr(rbp, w_args));
            a.test(r11, r11);
            a.jz(fallback_label);
        }
        if (flattened_method) {
            a.mov(rdi, qword_ptr(rbp, w_args));
            a.mov(rdi, qword_ptr(rdi, 0));
            a.test(rdi, rdi);
            a.jz(fallback_label);
            a.mov(rsi, asmjit::imm(
                           static_cast<uint64_t>(
                               reinterpret_cast<uintptr_t>(&ir))));
            a.lea(rdx, ptr(rbp, w_raw_base));
            call_addr(fn_address(&ski_jit_scalar_method_receiver));
            a.test(eax, eax);
            a.jz(fallback_label);
        }
        for (uint32_t i = flattened_method ? 1u : 0u;
             i < ir.nparams; ++i) {
            const uint32_t flat =
                flattened_method ? method_fields + i - 1 : i;
            a.mov(r11, qword_ptr(rbp, w_args));
            a.mov(r11, qword_ptr(r11, static_cast<int>(i) * 8));
            a.test(r11, r11);
            a.jz(fallback_label);
            a.cmp(dword_ptr(r11, 0),
                  asmjit::imm(
                      scalar_expected_value_type(plan.params[flat].kind)));
            a.jne(fallback_label);
        }
        for (const guard_site &guard : guards) {
            a.mov(rdi, qword_ptr(rbp, w_def));
            a.mov(rsi, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(edx, asmjit::imm(guard.slot));
            a.mov(ecx, asmjit::imm(guard.name));
            call_addr(fn_address(&ski_jit_scalar_self_guard));
            a.test(eax, eax);
            a.jz(fallback_label);
        }
        for (const jit_scalar_direct_site &site : direct_sites) {
            a.mov(rdi, qword_ptr(rbp, w_def));
            a.mov(rsi, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(edx, asmjit::imm(site.load_slot));
            a.mov(ecx, asmjit::imm(site.name_index));
            a.mov(r8, asmjit::imm(site.signature));
            call_addr(fn_address(&ski_jit_scalar_direct_guard));
            a.test(eax, eax);
            a.jz(fallback_label);
        }
        for (uint32_t i = flattened_method ? 1u : 0u;
             i < ir.nparams; ++i) {
            const uint32_t flat =
                flattened_method ? method_fields + i - 1 : i;
            a.mov(r11, qword_ptr(rbp, w_args));
            a.mov(r11, qword_ptr(r11, static_cast<int>(i) * 8));
            switch (plan.params[flat].kind) {
                case SK::Int:
                    a.mov(rax, qword_ptr(
                                    r11, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    break;
                case SK::Float:
                    a.mov(rax, qword_ptr(
                                    r11, static_cast<int>(
                                             offsetof(float_value_t, value))));
                    break;
                case SK::Bool:
                    a.movzx(eax, byte_ptr(
                                     r11, static_cast<int>(
                                              offsetof(bool_value_t, value))));
                    break;
                case SK::Char:
                    a.mov(eax, dword_ptr(
                                   r11, static_cast<int>(
                                            offsetof(char_value_t, value))));
                    break;
                case SK::Byte:
                    a.mov(eax, dword_ptr(
                                   r11, static_cast<int>(
                                            offsetof(byte_value_t, value))));
                    break;
                default:
                    return nullptr;
            }
            frame_store(w_raw_base + static_cast<int>(flat) * 8, rax);
        }
        if (ir.nparams > 0) {
            a.mov(rdi, qword_ptr(rbp, w_args));
            a.mov(rsi, asmjit::imm(ir.nparams));
            call_addr(fn_address(&ski_jit_drop_slots));
        }
        a.mov(rdi, qword_ptr(rbp, w_ts));
        a.mov(rsi, qword_ptr(rbp, w_def));
        a.lea(rdx, ptr(rbp, w_raw_base));
        a.lea(rcx, ptr(rbp, w_out));
        a.call(internal_entry);
        a.cmp(eax, asmjit::imm(2));
        a.jne(wrapper_status_ready);
        a.bind(wrapper_tail_loop);
        a.mov(rdi, qword_ptr(rbp, w_ts));
        call_addr(fn_address(&ski_jit_scalar_tail_take));
        a.test(rax, rax);
        a.jz(wrapper_fail);
        a.mov(r11, qword_ptr(rax, tail_def_off));
        a.mov(r10, qword_ptr(rax, tail_entry_off));
        a.mov(rdi, qword_ptr(rbp, w_ts));
        a.mov(rsi, r11);
        a.lea(rdx, ptr(rax, tail_args_off));
        a.lea(rcx, ptr(rbp, w_out));
        a.call(r10);
        a.cmp(eax, asmjit::imm(2));
        a.je(wrapper_tail_loop);
        a.bind(wrapper_status_ready);
        a.test(eax, eax);
        a.jz(wrapper_fail);
        a.mov(rsi, qword_ptr(rbp, w_out));
        a.mov(edi, asmjit::imm(
                       static_cast<int>(plan.return_kind)));
        call_addr(fn_address(&ski_jit_scalar_box));
        a.test(rax, rax);
        a.jz(wrapper_epilogue);
        frame_store(w_out, rax);
        if (ir.checks_return_type && !ir.returns_exact) {
            const asmjit::Label ret_done = a.new_label();
            a.mov(rdi, qword_ptr(rbp, w_def));
            a.test(rdi, rdi);
            a.jz(ret_done);
            a.lea(rsi, ptr(rbp, w_out));
            call_addr(fn_address(&ski_jit_coerce_return));
            a.bind(ret_done);
        }
        a.mov(rax, qword_ptr(rbp, w_out));
        a.jmp(wrapper_epilogue);

        a.bind(wrapper_fail);
        a.xor_(eax, eax);
        a.bind(wrapper_epilogue);
        a.mov(rdi, qword_ptr(rbp, w_orig_rdi));
        a.mov(rsi, qword_ptr(rbp, w_orig_rsi));
        a.mov(rsp, rbp);
        a.pop(rbp);
        a.ret();

        a.bind(fallback_label);
#if defined(_WIN32)
        a.mov(rcx, qword_ptr(rbp, w_ts));
        a.mov(rdx, qword_ptr(rbp, w_def));
        a.mov(r8, qword_ptr(rbp, w_args));
        a.mov(r9, qword_ptr(rbp, w_argc));
        a.mov(rdi, qword_ptr(rbp, w_orig_rdi));
        a.mov(rsi, qword_ptr(rbp, w_orig_rsi));
#else
        a.mov(rdi, qword_ptr(rbp, w_ts));
        a.mov(rsi, qword_ptr(rbp, w_def));
        a.mov(rdx, qword_ptr(rbp, w_args));
        a.mov(rcx, qword_ptr(rbp, w_argc));
#endif
        a.mov(rsp, rbp);
        a.pop(rbp);
        a.mov(r11, asmjit::imm(
                       static_cast<uint64_t>(
                           reinterpret_cast<uintptr_t>(fallback_entry))));
        a.jmp(r11);

        /* Internal unboxed entry:
         *   int entry(thread_state *ts, function_def *def,
         *             uint64_t *raw_args, uint64_t *out)
         * The custom register convention is rdi/rsi/rdx/rcx on every x86
         * host; helper calls already use the SysV register convention on
         * Windows as well. */
        a.bind(internal_entry);
        a.push(rbp);
        a.mov(rbp, rsp);
        a.sub(rsp, frame_size);
        frame_store(-kTsOff, rdi);
        frame_store(-kDefOff, rsi);
        frame_store(-kScalarOutOff, rcx);
        a.mov(qword_ptr(rbp, -kResultOff), asmjit::imm(0));
        a.mov(qword_ptr(rbp, -kStatusOff), asmjit::imm(0));
        a.mov(qword_ptr(rbp, -kRootMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
        a.mov(qword_ptr(rbp, -kCellMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
        a.mov(qword_ptr(rbp, -kHandlerMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
        a.xor_(eax, eax);
        for (uint32_t i = 0; i < value_count; ++i)
            a.mov(qword_ptr(rbp, value_off(i)), rax);
        for (uint32_t i = 0; i < nparams; ++i) {
            a.mov(rax, qword_ptr(rdx, static_cast<int>(i) * 8));
            frame_store(param_off(i), rax);
        }
        a.mov(rdi, qword_ptr(rbp, -kTsOff));
        a.mov(rsi, qword_ptr(rbp, -kDefOff));
        a.xor_(edx, edx);
        a.xor_(ecx, ecx);
        a.lea(r8, ptr(rbp, -values_low));
        a.xor_(r9d, r9d);
        call_addr(fn_address(&ski_jit_enter_frame));
        a.test(eax, eax);
        a.jz(abort_label);
        for (size_t i = 0; i < direct_sites.size(); ++i) {
            const jit_scalar_direct_site &site = direct_sites[i];
            a.mov(rdi, qword_ptr(rbp, -kDefOff));
            a.mov(rsi, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(edx, asmjit::imm(site.load_slot));
            a.mov(ecx, asmjit::imm(site.name_index));
            a.mov(r8, asmjit::imm(site.signature));
            a.lea(r9, ptr(rbp, direct_def_off(i)));
            call_addr(fn_address(&ski_jit_scalar_direct_resolve));
            a.test(rax, rax);
            a.jz(abort_label);
            frame_store(direct_entry_off(i), rax);
        }
    } else {
        /* Entry guard: validate argument count and scalar kinds without
         * disturbing the incoming ABI registers, then jump to the generic
         * compiled entry if anything does not match. */
#if defined(_WIN32)
        a.cmp(r9d, asmjit::imm(nparams));
#else
        a.cmp(ecx, asmjit::imm(nparams));
#endif
        a.jne(fallback_label);
        if (nparams > 0) {
#if defined(_WIN32)
            a.test(r8, r8);
            a.jz(fallback_label);
#else
            a.test(rdx, rdx);
            a.jz(fallback_label);
#endif
        }
        for (uint32_t i = 0; i < nparams; ++i) {
#if defined(_WIN32)
            a.mov(r11, qword_ptr(r8, static_cast<int>(i) * 8));
#else
            a.mov(r11, qword_ptr(rdx, static_cast<int>(i) * 8));
#endif
            a.test(r11, r11);
            a.jz(fallback_label);
            a.cmp(dword_ptr(r11, 0),
                  asmjit::imm(
                      scalar_expected_value_type(plan.params[i].kind)));
            a.jne(fallback_label);
        }

        /* Prologue. */
        a.push(rbp);
        a.mov(rbp, rsp);
        a.sub(rsp, frame_size);
#if defined(_WIN32)
        a.mov(qword_ptr(rbp, -kSavedRdiOff), rdi);
        a.mov(qword_ptr(rbp, -kSavedRsiOff), rsi);
        a.mov(qword_ptr(rbp, -kTsOff), rcx);
        a.mov(qword_ptr(rbp, -kDefOff), rdx);
#else
        a.mov(qword_ptr(rbp, -kTsOff), rdi);
        a.mov(qword_ptr(rbp, -kDefOff), rsi);
#endif
        a.mov(qword_ptr(rbp, -kResultOff), asmjit::imm(0));
        a.mov(qword_ptr(rbp, -kStatusOff), asmjit::imm(0));
        a.mov(qword_ptr(rbp, -kRootMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
        a.mov(qword_ptr(rbp, -kCellMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));
        a.mov(qword_ptr(rbp, -kHandlerMarkOff),
              asmjit::imm(static_cast<int64_t>(-1)));

        a.xor_(eax, eax);
        for (uint32_t i = 0; i < value_count; ++i)
            a.mov(qword_ptr(rbp, value_off(i)), rax);
        for (uint32_t i = 0; i < nparams; ++i) {
            const SK kind = plan.params[i].kind;
#if defined(_WIN32)
            a.mov(r11, qword_ptr(r8, static_cast<int>(i) * 8));
#else
            a.mov(r11, qword_ptr(rdx, static_cast<int>(i) * 8));
#endif
            switch (kind) {
                case SK::Int:
                    a.mov(rax, qword_ptr(
                                    r11, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    break;
                case SK::Float:
                    a.mov(rax, qword_ptr(
                                    r11, static_cast<int>(
                                             offsetof(float_value_t, value))));
                    break;
                case SK::Bool:
                    a.movzx(eax, byte_ptr(
                                     r11, static_cast<int>(
                                              offsetof(bool_value_t, value))));
                    break;
                case SK::Char:
                    a.mov(eax, dword_ptr(
                                   r11, static_cast<int>(
                                            offsetof(char_value_t, value))));
                    break;
                case SK::Byte:
                    a.mov(eax, dword_ptr(
                                   r11, static_cast<int>(
                                            offsetof(byte_value_t, value))));
                    break;
                default:
                    return nullptr;
            }
            frame_store(param_off(i), rax);
        }

        a.mov(rdi, qword_ptr(rbp, -kTsOff));
        a.mov(rsi, qword_ptr(rbp, -kDefOff));
#if defined(_WIN32)
        a.mov(rdx, r8);
        a.mov(rcx, r9);
#endif
        a.lea(r8, ptr(rbp, -values_low));
        a.xor_(r9d, r9d);
        call_addr(fn_address(&ski_jit_enter_frame));
        a.test(eax, eax);
        a.jz(abort_label);
    }

    auto load_operand = [&](const Gp &reg, bool is_const, uint64_t bits,
                            int off) {
        if (is_const)
            a.mov(reg, asmjit::imm(bits));
        else
            a.mov(reg, qword_ptr(rbp, off));
    };

    auto invert_cond = [](CondCode cond) -> CondCode {
        switch (cond) {
            case CondCode::kE: return CondCode::kNE;
            case CondCode::kNE: return CondCode::kE;
            case CondCode::kG: return CondCode::kLE;
            case CondCode::kLE: return CondCode::kG;
            case CondCode::kL: return CondCode::kGE;
            case CondCode::kGE: return CondCode::kL;
            case CondCode::kA: return CondCode::kBE;
            case CondCode::kBE: return CondCode::kA;
            case CondCode::kAE: return CondCode::kB;
            case CondCode::kB: return CondCode::kAE;
            default: return CondCode::kNE;
        }
    };

    auto signed_cond_for_code = [](int code) -> CondCode {
        switch (code) {
            case 1: return CondCode::kG;
            case 2: return CondCode::kL;
            case 3: return CondCode::kNE;
            case 4: return CondCode::kE;
            case 5: return CondCode::kGE;
            case 6: return CondCode::kLE;
            default: return CondCode::kNE;
        }
    };

    auto compare_code_for_op = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::CmpGt: return 1;
            case ski::bc::Op::CmpLt: return 2;
            case ski::bc::Op::CmpNe: return 3;
            case ski::bc::Op::CmpEq: return 4;
            case ski::bc::Op::CmpGe: return 5;
            case ski::bc::Op::CmpLe: return 6;
            default: return 0;
        }
    };

    auto emit_compare_to_reg = [&](int code, SK lhs_kind, SK rhs_kind,
                                   int lhs_off, int rhs_off) {
        (void)lhs_kind;
        (void)rhs_kind;
        if (lhs_kind == SK::Float || rhs_kind == SK::Float) {
            a.mov(rax, qword_ptr(rbp, lhs_off));
            a.mov(r10, qword_ptr(rbp, rhs_off));
            a.movq(xmm0, rax);
            a.movq(xmm1, r10);
            switch (code) {
                case 1:
                    a.ucomisd(xmm0, xmm1);
                    a.set(CondCode::kA, al);
                    a.movzx(eax, al);
                    break;
                case 2:
                    a.ucomisd(xmm1, xmm0);
                    a.set(CondCode::kA, al);
                    a.movzx(eax, al);
                    break;
                case 3:
                    a.ucomisd(xmm0, xmm1);
                    a.set(CondCode::kNE, al);
                    a.movzx(eax, al);
                    a.set(CondCode::kP, cl);
                    a.movzx(ecx, cl);
                    a.or_(eax, ecx);
                    break;
                case 4:
                    a.ucomisd(xmm0, xmm1);
                    a.set(CondCode::kE, al);
                    a.movzx(eax, al);
                    a.set(CondCode::kNP, cl);
                    a.movzx(ecx, cl);
                    a.and_(eax, ecx);
                    break;
                case 5:
                    a.ucomisd(xmm0, xmm1);
                    a.set(CondCode::kAE, al);
                    a.movzx(eax, al);
                    break;
                case 6:
                    a.ucomisd(xmm1, xmm0);
                    a.set(CondCode::kAE, al);
                    a.movzx(eax, al);
                    break;
                default:
                    a.xor_(eax, eax);
                    break;
            }
            return;
        }
        a.mov(rax, qword_ptr(rbp, lhs_off));
        a.mov(r10, qword_ptr(rbp, rhs_off));
        a.cmp(rax, r10);
        a.set(signed_cond_for_code(code), al);
        a.movzx(eax, al);
    };

    auto emit_binary = [&](char op, SK lhs_kind, SK rhs_kind, SK result_kind,
                           bool lhs_const, int lhs_off, uint64_t lhs_bits,
                           bool rhs_const, int rhs_off, uint64_t rhs_bits,
                           int dest1, int dest2,
                           const ski::bc::SourceLoc &loc) {
        const int packed =
            (static_cast<int>(static_cast<unsigned char>(op))) |
            (static_cast<int>(lhs_kind) << 8) |
            (static_cast<int>(rhs_kind) << 16) |
            (static_cast<int>(result_kind) << 24);
        auto store_result = [&](const Gp &reg) {
            if (dest1 != -1)
                a.mov(qword_ptr(rbp, dest1), reg);
            if (dest2 != -1)
                a.mov(qword_ptr(rbp, dest2), reg);
        };
        auto emit_slow = [&]() {
            load_operand(rdi, lhs_const, lhs_bits, lhs_off);
            load_operand(rsi, rhs_const, rhs_bits, rhs_off);
            a.lea(rdx, ptr(rbp, scratch_off(0)));
            a.mov(ecx, asmjit::imm(packed));
            a.mov(r8d, asmjit::imm(loc.line));
            a.mov(r9d, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_scalar_binary_bits));
            a.test(eax, eax);
            a.jz(abort_label);
            a.mov(rax, qword_ptr(rbp, scratch_off(0)));
            store_result(rax);
        };
        const bool same_kind = lhs_kind == rhs_kind;
        const bool fast_int =
            same_kind && lhs_kind == SK::Int && result_kind == SK::Int;
        const bool fast_byte =
            same_kind && lhs_kind == SK::Byte && result_kind == SK::Byte;
        const bool fast_float = same_kind && lhs_kind == SK::Float &&
                                result_kind == SK::Float &&
                                op != '%';
        if (!fast_int && !fast_byte && !fast_float) {
            emit_slow();
            return;
        }
        asmjit::Label slow;
        asmjit::Label done;
        bool may_fail = false;
        if (fast_int) {
            may_fail = op == '+' || op == '-' || op == '*' || op == '/' ||
                       op == '%' || op == 's' || op == 'r' || op == 'z';
        } else if (fast_byte) {
            may_fail = op == '/' || op == '%' || op == 's' || op == 'r' ||
                       op == 'z';
        } else {
            may_fail = op == '/';
        }
        if (may_fail) {
            slow = a.new_label();
            done = a.new_label();
        }
        load_operand(rax, lhs_const, lhs_bits, lhs_off);
        load_operand(r10, rhs_const, rhs_bits, rhs_off);
        if (fast_int) {
            switch (op) {
                case '+':
                    a.add(rax, r10);
                    a.jo(slow);
                    break;
                case '-':
                    a.sub(rax, r10);
                    a.jo(slow);
                    break;
                case '*':
                    a.imul(rax, r10);
                    a.jo(slow);
                    break;
                case '&':
                    a.and_(rax, r10);
                    break;
                case '|':
                    a.or_(rax, r10);
                    break;
                case '^':
                    a.xor_(rax, r10);
                    break;
                case 's':
                case 'r':
                case 'z':
                    a.mov(rcx, r10);
                    a.cmp(rcx, asmjit::imm(64));
                    a.jae(slow);
                    if (op == 's')
                        a.shl(rax, cl);
                    else if (op == 'r')
                        a.sar(rax, cl);
                    else
                        a.shr(rax, cl);
                    break;
                case '/': {
                    a.test(r10, r10);
                    a.jz(slow);
                    const asmjit::Label div_ok = a.new_label();
                    a.cmp(r10, asmjit::imm(-1));
                    a.jne(div_ok);
                    a.mov(r11, asmjit::imm(
                                   static_cast<int64_t>(
                                       std::numeric_limits<long long>::min())));
                    a.cmp(rax, r11);
                    a.je(slow);
                    a.bind(div_ok);
                    a.cqo(rdx, rax);
                    a.idiv(rdx, rax, r10);
                    break;
                }
                case '%': {
                    a.test(r10, r10);
                    a.jz(slow);
                    a.cmp(r10, asmjit::imm(-1));
                    a.je(slow);
                    a.cqo(rdx, rax);
                    a.idiv(rdx, rax, r10);
                    a.mov(rax, rdx);
                    break;
                }
                default:
                    return;
            }
        } else if (fast_byte) {
            switch (op) {
                case '+':
                    a.add(rax, r10);
                    a.and_(rax, asmjit::imm(255));
                    break;
                case '-':
                    a.sub(rax, r10);
                    a.and_(rax, asmjit::imm(255));
                    break;
                case '*':
                    a.imul(rax, r10);
                    a.and_(rax, asmjit::imm(255));
                    break;
                case '&':
                    a.and_(rax, r10);
                    break;
                case '|':
                    a.or_(rax, r10);
                    break;
                case '^':
                    a.xor_(rax, r10);
                    break;
                case 's':
                case 'r':
                case 'z':
                    a.mov(rcx, r10);
                    a.cmp(rcx, asmjit::imm(8));
                    a.jae(slow);
                    if (op == 's') {
                        a.shl(rax, cl);
                        a.and_(rax, asmjit::imm(255));
                    } else {
                        a.shr(rax, cl);
                    }
                    break;
                case '/':
                    a.test(r10, r10);
                    a.jz(slow);
                    a.xor_(edx, edx);
                    a.div(rdx, rax, r10);
                    a.and_(rax, asmjit::imm(255));
                    break;
                case '%':
                    a.test(r10, r10);
                    a.jz(slow);
                    a.xor_(edx, edx);
                    a.div(rdx, rax, r10);
                    a.mov(rax, rdx);
                    a.and_(rax, asmjit::imm(255));
                    break;
                default:
                    return;
            }
        } else {
            a.movq(xmm0, rax);
            a.movq(xmm1, r10);
            switch (op) {
                case '+':
                    a.addsd(xmm0, xmm1);
                    break;
                case '-':
                    a.subsd(xmm0, xmm1);
                    break;
                case '*':
                    a.mulsd(xmm0, xmm1);
                    break;
                case '/': {
                    a.xorpd(xmm2, xmm2);
                    a.ucomisd(xmm1, xmm2);
                    a.je(slow);
                    a.divsd(xmm0, xmm1);
                    break;
                }
                default:
                    return;
            }
            a.movq(rax, xmm0);
        }
        store_result(rax);
        if (may_fail) {
            a.jmp(done);
            a.bind(slow);
            emit_slow();
            a.bind(done);
        }
    };

    auto emit_neg = [&](SK kind, int off,
                        const ski::bc::SourceLoc &loc) {
        a.mov(rax, qword_ptr(rbp, off));
        if (kind == SK::Float) {
            a.mov(r10, asmjit::imm(uint64_t(1) << 63));
            a.xor_(rax, r10);
            frame_store(off, rax);
            return;
        }
        if (kind == SK::Byte) {
            a.neg(rax);
            a.and_(rax, asmjit::imm(255));
            frame_store(off, rax);
            return;
        }
        const asmjit::Label slow = a.new_label();
        const asmjit::Label done = a.new_label();
        a.neg(rax);
        a.jo(slow);
        frame_store(off, rax);
        a.jmp(done);
        a.bind(slow);
        a.mov(rdi, qword_ptr(rbp, off));
        a.lea(rsi, ptr(rbp, scratch_off(0)));
        a.mov(edx, asmjit::imm(static_cast<int>(kind)));
        a.mov(ecx, asmjit::imm(loc.line));
        a.mov(r8d, asmjit::imm(loc.column));
        call_addr(fn_address(&ski_jit_scalar_negate_bits));
        a.test(eax, eax);
        a.jz(abort_label);
        a.mov(rax, qword_ptr(rbp, scratch_off(0)));
        frame_store(off, rax);
        a.bind(done);
    };

    auto emit_jump_if_truthy = [&](SK kind, int off, bool jump_true,
                                   const asmjit::Label &target) {
        if (kind == SK::Char) {
            if (jump_true)
                a.jmp(target);
            return;
        }
        if (kind == SK::Float) {
            a.mov(rax, qword_ptr(rbp, off));
            a.movq(xmm0, rax);
            a.xorpd(xmm1, xmm1);
            a.ucomisd(xmm0, xmm1);
            if (jump_true) {
                a.jne(target);
                a.jp(target);
            } else {
                const asmjit::Label skip = a.new_label();
                a.jp(skip);
                a.je(target);
                a.bind(skip);
            }
            return;
        }
        a.cmp(qword_ptr(rbp, off), asmjit::imm(0));
        if (jump_true)
            a.jne(target);
        else
            a.je(target);
    };

    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
    auto emit_scalar_x86_0 = [&](std::size_t pc,
                             const ski::bc::Instr &ins,
                             ski::bc::Op op,
                             const ski::bc::ScalarOpInfo &info,
                             int depth,
                             const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)ins; (void)op; (void)info; (void)depth;
        (void)loc;
        switch (op) {
            case ski::bc::Op::Nop:
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
                break;
            case ski::bc::Op::LoadNull:
                a.xor_(eax, eax);
                frame_store(stack_off(depth), rax);
                break;
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::LoadName: {
                if (!recursive)
                    return -1;
                const uint8_t call_flags = static_cast<uint8_t>(
                    ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                 ski::bc::kInstrFlagScalarDirectCall));
                if (call_flags != ski::bc::kInstrFlagScalarSelfCall &&
                    call_flags != ski::bc::kInstrFlagScalarDirectCall)
                    return -1;
                a.xor_(eax, eax);
                frame_store(stack_off(depth), rax);
                break;
            }
            case ski::bc::Op::GetIndexBaseCached: {
                const SK kind = info.result_kind;
                if (kind == SK::None)
                    return -1;
                if (flattened_method) {
                    if (ins.b >= ir.index_ops.size())
                        return -1;
                    const ski::bc::IndexDesc &desc =
                        ir.index_ops[ins.b];
                    if (desc.base_kind !=
                            ski::bc::IndexBaseKind::Param ||
                        desc.base_index != 0 ||
                        desc.fields.size() != 1 || !desc.fields[0] ||
                        (!desc.slices.empty() && desc.slices[0]) ||
                        desc.field_hint < 1 ||
                        desc.field_hint > method_fields)
                        return -1;
                    frame_load(rax, param_off(desc.field_hint - 1));
                    frame_store(stack_off(depth), rax);
                    break;
                }
                a.mov(rdi, asmjit::imm(static_cast<uint64_t>(
                              reinterpret_cast<uintptr_t>(&ir))));
                a.mov(esi, asmjit::imm(ins.b));
                a.mov(edx, asmjit::imm(static_cast<int>(kind)));
                a.lea(rcx, ptr(rbp, stack_off(depth)));
                a.mov(r8d, asmjit::imm(loc.line));
                a.mov(r9d, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_scalar_index_global_bits));
                a.test(eax, eax);
                a.jz(abort_label);
                break;
            }
            case ski::bc::Op::Call: {
                if (!recursive)
                    return -1;
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call)
                    return -1;
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1)
                    return -1;
                int direct_site = -1;
                if (self_call) {
                    if (argc != nparams)
                        return -1;
                } else {
                    if (pc >= direct_site_at_pc.size())
                        return -1;
                    direct_site = direct_site_at_pc[pc];
                    if (direct_site < 0 ||
                        static_cast<size_t>(pc) >= code_size)
                        return -1;
                    if (argc !=
                        direct_sites[static_cast<size_t>(direct_site)]
                            .desc->scalar_param_kinds.size())
                        return -1;
                }
                for (uint32_t i = 0; i < argc; ++i) {
                    const int arg_depth =
                        depth - static_cast<int>(argc) +
                        static_cast<int>(i);
                    frame_load(rax, stack_off(arg_depth));
                    frame_store(scratch_off(i), rax);
                }
                a.mov(r10, qword_ptr(rbp, -kTsOff));
                a.mov(r11, qword_ptr(
                               r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_line_slot))));
                a.mov(dword_ptr(r11, 0), asmjit::imm(loc.line));
                a.mov(r11, qword_ptr(
                               r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_column_slot))));
                a.mov(dword_ptr(r11, 0), asmjit::imm(loc.column));
                const asmjit::Label call_tail_loop = a.new_label();
                const asmjit::Label call_resolved = a.new_label();
                a.mov(rdi, qword_ptr(rbp, -kTsOff));
                if (self_call) {
                    a.mov(rsi, qword_ptr(rbp, -kDefOff));
                    a.lea(rdx, ptr(rbp, scratch_off(0)));
                    a.lea(rcx, ptr(rbp, scratch_off(out_scratch_index)));
                    a.call(internal_entry);
                } else {
                    const size_t si = static_cast<size_t>(direct_site);
                    a.mov(rsi, qword_ptr(rbp, direct_def_off(si)));
                    a.lea(rdx, ptr(rbp, scratch_off(0)));
                    a.lea(rcx, ptr(rbp, scratch_off(out_scratch_index)));
                    a.mov(r10, qword_ptr(rbp, direct_entry_off(si)));
                    a.call(r10);
                }
                a.cmp(eax, asmjit::imm(2));
                a.jne(call_resolved);
                a.bind(call_tail_loop);
                a.mov(rdi, qword_ptr(rbp, -kTsOff));
                call_addr(fn_address(&ski_jit_scalar_tail_take));
                a.test(rax, rax);
                a.jz(abort_label);
                a.mov(r11, qword_ptr(rax, tail_def_off));
                a.mov(r10, qword_ptr(rax, tail_entry_off));
                a.mov(rdi, qword_ptr(rbp, -kTsOff));
                a.mov(rsi, r11);
                a.lea(rdx, ptr(rax, tail_args_off));
                a.lea(rcx, ptr(rbp, scratch_off(out_scratch_index)));
                a.call(r10);
                a.cmp(eax, asmjit::imm(2));
                a.je(call_tail_loop);
                a.bind(call_resolved);
                a.test(eax, eax);
                a.jz(abort_label);
                frame_load(rax, scratch_off(out_scratch_index));
                frame_store(stack_off(depth -
                                      static_cast<int>(argc) - 1),
                            rax);
                break;
            }
            case ski::bc::Op::TailCall: {
                if (!recursive)
                    return -1;
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call)
                    return -1;
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1)
                    return -1;
                if (self_call) {
                    if (argc != nparams)
                        return -1;
                    for (uint32_t i = 0; i < argc; ++i) {
                        const int arg_depth =
                            depth - static_cast<int>(argc) +
                            static_cast<int>(i);
                        frame_load(rax, stack_off(arg_depth));
                        frame_store(param_off(i), rax);
                    }
                    a.xor_(eax, eax);
                    for (uint32_t i = 0; i < nslots; ++i)
                        frame_store(slot_off(i), rax);
                    if (code_size > 0)
                        a.jmp(labels[0]);
                    break;
                }
                if (pc >= direct_site_at_pc.size())
                    return -1;
                const int direct_site = direct_site_at_pc[pc];
                if (direct_site < 0)
                    return -1;
                const size_t si = static_cast<size_t>(direct_site);
                if (argc !=
                    direct_sites[si].desc->scalar_param_kinds.size())
                    return -1;
                a.mov(r10, qword_ptr(rbp, -kTsOff));
                a.mov(r11, qword_ptr(
                               r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_line_slot))));
                a.mov(dword_ptr(r11, 0), asmjit::imm(loc.line));
                a.mov(r11, qword_ptr(
                               r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_column_slot))));
                a.mov(dword_ptr(r11, 0), asmjit::imm(loc.column));
                a.mov(rdi, qword_ptr(rbp, -kTsOff));
                a.mov(rsi, qword_ptr(rbp, direct_entry_off(si)));
                a.mov(rdx, qword_ptr(rbp, direct_def_off(si)));
                if (argc > 0)
                    a.lea(rcx, ptr(rbp,
                                   stack_off(depth - static_cast<int>(argc))));
                else
                    a.xor_(ecx, ecx);
                a.mov(r8d, asmjit::imm(argc));
                call_addr(fn_address(&ski_jit_scalar_tail_request));
                a.mov(qword_ptr(rbp, -kStatusOff), asmjit::imm(2));
                a.jmp(epilogue_label);
                break;
            }
            case ski::bc::Op::LoadConst: {
                uint64_t bits = 0;
                if (info.result_kind != SK::None &&
                    !scalar_constant_bits(ir.consts[ins.b],
                                          info.result_kind, bits))
                    return -1;
                a.mov(rax, asmjit::imm(bits));
                frame_store(stack_off(depth), rax);
                break;
            }
            case ski::bc::Op::LoadParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                frame_load(rax, param_off(mapped));
                frame_store(stack_off(depth), rax);
                break;
            }
            case ski::bc::Op::StoreParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                frame_load(rax, stack_off(depth - 1));
                frame_store(param_off(mapped), rax);
                break;
            }
            case ski::bc::Op::CompoundParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                emit_binary(static_cast<char>(ins.flags & 0x7f),
                            plan.params[mapped].kind, info.rhs_kind,
                            info.result_kind, false, param_off(mapped), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 1), param_off(mapped), loc);
                break;
            }
            case ski::bc::Op::IncDecParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                const SK kind = plan.params[mapped].kind;
                const int value_off = stack_off(depth);
                const bool prefix = (ins.flags & 1) != 0;
                const uint64_t one =
                    kind == SK::Float ? ([]() {
                        const double d = 1.0;
                        uint64_t bits = 0;
                        std::memcpy(&bits, &d, sizeof(bits));
                        return bits;
                    })()
                                      : uint64_t(1);
                if (!prefix) {
                    frame_load(rax, param_off(mapped));
                    frame_store(value_off, rax);
                }
                emit_binary(ins.a ? '+' : '-', kind, kind, kind, false,
                            param_off(mapped), 0, true, -1, one,
                            param_off(mapped), prefix ? value_off : -1, loc);
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_scalar_x86_1 = [&](std::size_t pc,
                             const ski::bc::Instr &ins,
                             ski::bc::Op op,
                             const ski::bc::ScalarOpInfo &info,
                             int depth,
                             const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)ins; (void)op; (void)info; (void)depth;
        (void)loc;
        switch (op) {
            case ski::bc::Op::LoadSlot:
                frame_load(rax, slot_off(ins.b));
                frame_store(stack_off(depth), rax);
                break;
            case ski::bc::Op::StoreSlot:
                frame_load(rax, stack_off(depth - 1));
                frame_store(slot_off(ins.b), rax);
                break;
            case ski::bc::Op::DefineSlot:
                frame_load(rax, stack_off(depth - 1));
                frame_store(slot_off(ins.b), rax);
                a.xor_(eax, eax);
                frame_store(stack_off(depth - 1), rax);
                break;
            case ski::bc::Op::ClearSlot:
                a.xor_(eax, eax);
                frame_store(slot_off(ins.b), rax);
                break;
            case ski::bc::Op::CompoundSlot:
                emit_binary(static_cast<char>(ins.flags & 0x7f),
                            plan.slots[ins.b].kind, info.rhs_kind,
                            info.result_kind, false, slot_off(ins.b), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 1), slot_off(ins.b), loc);
                break;
            case ski::bc::Op::IncDecSlot: {
                const SK kind = plan.slots[ins.b].kind;
                const int value_off = stack_off(depth);
                const bool prefix = (ins.flags & 1) != 0;
                const uint64_t one =
                    kind == SK::Float ? ([]() {
                        const double d = 1.0;
                        uint64_t bits = 0;
                        std::memcpy(&bits, &d, sizeof(bits));
                        return bits;
                    })()
                                      : uint64_t(1);
                if (!prefix) {
                    frame_load(rax, slot_off(ins.b));
                    frame_store(value_off, rax);
                }
                emit_binary(ins.a ? '+' : '-', kind, kind, kind, false,
                            slot_off(ins.b), 0, true, -1, one,
                            slot_off(ins.b), prefix ? value_off : -1, loc);
                break;
            }
            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                const char binop = slot_op_char(
                    static_cast<uint8_t>(ins.flags & 0x7f));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, slot_off(left), 0,
                            false, slot_off(right), 0, stack_off(depth),
                            slot_off(dest), loc);
                break;
            }
            case ski::bc::Op::BinarySlotConst: {
                uint64_t bits = 0;
                if (!scalar_constant_bits(ir.consts[ins.b],
                                          info.rhs_kind, bits))
                    return -1;
                const char binop = slot_op_char(
                    static_cast<uint8_t>(ins.flags & 0x7f));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, slot_off(ins.a), 0,
                            true, -1, bits, stack_off(depth),
                            slot_off(ins.a), loc);
                break;
            }
            case ski::bc::Op::Pop:
                break;
            case ski::bc::Op::Dup:
                frame_load(rax, stack_off(depth - 1));
                frame_store(stack_off(depth), rax);
                break;
            case ski::bc::Op::Swap:
                frame_load(rax, stack_off(depth - 2));
                frame_load(r10, stack_off(depth - 1));
                frame_store(stack_off(depth - 2), r10);
                frame_store(stack_off(depth - 1), rax);
                break;
            case ski::bc::Op::Neg:
                emit_neg(info.lhs_kind, stack_off(depth - 1), loc);
                break;
            case ski::bc::Op::BitNot:
                frame_load(rax, stack_off(depth - 1));
                a.not_(rax);
                if (info.result_kind == SK::Byte)
                    a.and_(rax, asmjit::imm(255));
                frame_store(stack_off(depth - 1), rax);
                break;
            case ski::bc::Op::Not: {
                const SK kind = info.lhs_kind;
                if (kind == SK::Char) {
                    a.xor_(eax, eax);
                } else if (kind == SK::Float) {
                    frame_load(rax, stack_off(depth - 1));
                    a.movq(xmm0, rax);
                    a.xorpd(xmm1, xmm1);
                    a.ucomisd(xmm0, xmm1);
                    a.set(CondCode::kE, al);
                    a.movzx(eax, al);
                    a.set(CondCode::kNP, cl);
                    a.movzx(ecx, cl);
                    a.and_(eax, ecx);
                } else {
                    a.cmp(qword_ptr(rbp, stack_off(depth - 1)),
                          asmjit::imm(0));
                    a.set(CondCode::kE, al);
                    a.movzx(eax, al);
                }
                frame_store(stack_off(depth - 1), rax);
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
                const char binop =
                    slot_op_char(static_cast<uint8_t>(op));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, stack_off(depth - 2), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 2), -1, loc);
                break;
            }
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe: {
                emit_compare_to_reg(compare_code_for_op(op),
                                    info.lhs_kind, info.rhs_kind,
                                    stack_off(depth - 2),
                                    stack_off(depth - 1));
                frame_store(stack_off(depth - 2), rax);
                break;
            }
            case ski::bc::Op::CmpJump: {
                const int code = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                const asmjit::Label target = target_label(ins.b);
                if (info.lhs_kind == SK::Float ||
                    info.rhs_kind == SK::Float) {
                    emit_compare_to_reg(code, info.lhs_kind,
                                        info.rhs_kind,
                                        stack_off(depth - 2),
                                        stack_off(depth - 1));
                    a.test(eax, eax);
                    if (jump_true)
                        a.jnz(target);
                    else
                        a.jz(target);
                } else {
                    frame_load(rax, stack_off(depth - 2));
                    frame_load(r10, stack_off(depth - 1));
                    a.cmp(rax, r10);
                    CondCode cond = signed_cond_for_code(code);
                    if (!jump_true)
                        cond = invert_cond(cond);
                    a.j(cond, target);
                }
                break;
            }
            case ski::bc::Op::Jump:
                a.jmp(target_label(ins.b));
                break;
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue: {
                const bool jump_true = op == ski::bc::Op::JumpIfTrue;
                emit_jump_if_truthy(info.lhs_kind, stack_off(depth - 1),
                                    jump_true, target_label(ins.b));
                break;
            }
            case ski::bc::Op::Return: {
                if (recursive) {
                    frame_load(rax, stack_off(depth - 1));
                    a.mov(r10, qword_ptr(rbp, -kScalarOutOff));
                    a.mov(qword_ptr(r10, 0), rax);
                    a.mov(qword_ptr(rbp, -kStatusOff), asmjit::imm(1));
                    a.jmp(epilogue_label);
                    break;
                }
                frame_load(rsi, stack_off(depth - 1));
                a.mov(edi, asmjit::imm(static_cast<int>(info.lhs_kind)));
                call_addr(fn_address(&ski_jit_scalar_box));
                a.test(rax, rax);
                a.jz(abort_label);
                a.mov(qword_ptr(rbp, -kResultOff), rax);
                a.jmp(epilogue_label);
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    /* Map each bytecode opcode to its bounded lowering chunk. */
    auto scalar_x86_emit_group = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::Nop:
                return 0;
            case ski::bc::Op::PushScope:
                return 0;
            case ski::bc::Op::PopScope:
                return 0;
            case ski::bc::Op::LoadNull:
                return 0;
            case ski::bc::Op::LoadGlobal:
                return 0;
            case ski::bc::Op::LoadName:
                return 0;
            case ski::bc::Op::GetIndexBaseCached:
                return 0;
            case ski::bc::Op::Call:
                return 0;
            case ski::bc::Op::TailCall:
                return 0;
            case ski::bc::Op::LoadConst:
                return 0;
            case ski::bc::Op::LoadParam:
                return 0;
            case ski::bc::Op::StoreParam:
                return 0;
            case ski::bc::Op::CompoundParam:
                return 0;
            case ski::bc::Op::IncDecParam:
                return 0;
            case ski::bc::Op::LoadSlot:
                return 1;
            case ski::bc::Op::StoreSlot:
                return 1;
            case ski::bc::Op::DefineSlot:
                return 1;
            case ski::bc::Op::ClearSlot:
                return 1;
            case ski::bc::Op::CompoundSlot:
                return 1;
            case ski::bc::Op::IncDecSlot:
                return 1;
            case ski::bc::Op::BinarySlots:
                return 1;
            case ski::bc::Op::BinarySlotConst:
                return 1;
            case ski::bc::Op::Pop:
                return 1;
            case ski::bc::Op::Dup:
                return 1;
            case ski::bc::Op::Swap:
                return 1;
            case ski::bc::Op::Neg:
                return 1;
            case ski::bc::Op::BitNot:
                return 1;
            case ski::bc::Op::Not:
                return 1;
            case ski::bc::Op::Add:
                return 1;
            case ski::bc::Op::Sub:
                return 1;
            case ski::bc::Op::Mul:
                return 1;
            case ski::bc::Op::Div:
                return 1;
            case ski::bc::Op::Mod:
                return 1;
            case ski::bc::Op::BitAnd:
                return 1;
            case ski::bc::Op::BitOr:
                return 1;
            case ski::bc::Op::BitXor:
                return 1;
            case ski::bc::Op::Shl:
                return 1;
            case ski::bc::Op::Shr:
                return 1;
            case ski::bc::Op::Ushr:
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
            case ski::bc::Op::CmpJump:
                return 1;
            case ski::bc::Op::Jump:
                return 1;
            case ski::bc::Op::JumpIfFalse:
                return 1;
            case ski::bc::Op::JumpIfTrue:
                return 1;
            case ski::bc::Op::Return:
                return 1;

            default:
                return -1;
        }
    };

    for (std::size_t pc = 0; pc < code_size; ++pc) {
        a.bind(labels[pc]);
        if (poll_at[pc]) {
            const asmjit::Label poll_ok = a.new_label();
            a.mov(r10, qword_ptr(rbp, -kTsOff));
            a.mov(rax, qword_ptr(
                           r10, static_cast<int>(offsetof(
                                    ski::jit::thread_state,
                                    poll_countdown))));
            a.sub(rax, asmjit::imm(1));
            a.mov(qword_ptr(r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        poll_countdown))),
                  rax);
            a.jnz(poll_ok);
            a.mov(qword_ptr(r10, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        poll_countdown))),
                  asmjit::imm(32));
            a.mov(rdi, r10);
            call_addr(fn_address(&ski_jit_poll));
            a.test(eax, eax);
            a.jnz(abort_label);
            a.bind(poll_ok);
        }
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::ScalarOpInfo &info = plan.ops[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc{};
        const int depth = ir.stack_depth[pc];

        switch (scalar_x86_emit_group(op)) {
            case 0: {
                const int emit_result =
                    emit_scalar_x86_0(pc, ins, op, info, depth, loc);
                if (emit_result < 0)
                    return nullptr;
                break;
            }
            case 1: {
                const int emit_result =
                    emit_scalar_x86_1(pc, ins, op, info, depth, loc);
                if (emit_result < 0)
                    return nullptr;
                break;
            }
            default:
                return nullptr;
                }

    }

    a.bind(end_label);
    if (recursive) {
        a.jmp(abort_label);
    } else {
        call_addr(fn_address(&ski_jit_null));
        a.mov(qword_ptr(rbp, -kResultOff), rax);
        a.jmp(epilogue_label);
    }

    a.bind(epilogue_label);
    if (recursive) {
        a.mov(rdi, qword_ptr(rbp, -kTsOff));
        a.lea(rsi, ptr(rbp, -values_low));
        a.xor_(edx, edx);
        a.mov(rcx, asmjit::imm(static_cast<int64_t>(-1)));
        call_addr(fn_address(&ski_jit_finish_frame));
        a.mov(eax, dword_ptr(rbp, -kStatusOff));
        a.mov(rsp, rbp);
        a.pop(rbp);
        a.ret();
    } else {
        if (ir.checks_return_type && !ir.returns_exact) {
            const asmjit::Label ret_done = a.new_label();
            a.mov(rdi, qword_ptr(rbp, -kDefOff));
            a.test(rdi, rdi);
            a.jz(ret_done);
            a.lea(rsi, ptr(rbp, -kResultOff));
            call_addr(fn_address(&ski_jit_coerce_return));
            a.bind(ret_done);
        }
        a.mov(rdi, qword_ptr(rbp, -kTsOff));
        a.lea(rsi, ptr(rbp, -values_low));
        a.xor_(edx, edx);
        a.mov(rcx, asmjit::imm(static_cast<int64_t>(-1)));
        call_addr(fn_address(&ski_jit_finish_frame));
        a.mov(rax, qword_ptr(rbp, -kResultOff));
#if defined(_WIN32)
        a.mov(rdi, qword_ptr(rbp, -kSavedRdiOff));
        a.mov(rsi, qword_ptr(rbp, -kSavedRsiOff));
#endif
        a.mov(rsp, rbp);
        a.pop(rbp);
        a.ret();
    }

    a.bind(abort_label);
    if (recursive) {
        a.mov(qword_ptr(rbp, -kStatusOff), asmjit::imm(0));
        a.jmp(epilogue_label);
    } else {
        a.mov(qword_ptr(rbp, -kResultOff), asmjit::imm(0));
        a.jmp(epilogue_label);
    }

    if (!recursive) {
        a.bind(fallback_label);
        a.mov(r11, asmjit::imm(
                       static_cast<uint64_t>(
                           reinterpret_cast<uintptr_t>(fallback_entry))));
        a.jmp(r11);
    }

    if (dump) {
        std::fprintf(stderr, "[jit] scalar compile %s\n%s\n",
                     ir.name.empty() ? "<anonymous>" : ir.name.c_str(),
                     logger.data());
    }

    void (*entry)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(runtime_state().mutex);
        asmjit::Error err = rt.add(&entry, &code);
        if (err != asmjit::kErrorOk)
            return nullptr;
    }
    const uint64_t internal_offset =
        code.label_offset_from_base(internal_entry);
    JitCode *result = new JitCode;
    result->ir = &ir;
    result->runtime = &rt;
    result->entry = entry;
    result->scalar_internal = static_cast<void *>(
        reinterpret_cast<uint8_t *>(entry) + internal_offset);
    result->size = code.code_size();
    result->top_level = false;
    return result;
}

#else // AArch64

namespace {

/* The A64 backend starts with the helper-call lowering of the common
 * instruction set; calls keep the generic invoke path and the remaining
 * opcodes fall back to the VM until they are ported. */
bool can_compile_a64(const ski::bc::BytecodeIr &ir) {
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Nop:
            case ski::bc::Op::LoadNull:
            case ski::bc::Op::LoadConst:
            case ski::bc::Op::LoadParam:
            case ski::bc::Op::StoreParam:
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::StoreGlobal:
            case ski::bc::Op::CompoundGlobal:
            case ski::bc::Op::IncDecGlobal:
            case ski::bc::Op::LoadName:
            case ski::bc::Op::StoreName:
            case ski::bc::Op::CompoundName:
            case ski::bc::Op::IncDecName:
            case ski::bc::Op::DefineName:
            case ski::bc::Op::CheckRedefine:
            case ski::bc::Op::LoadSlot:
            case ski::bc::Op::DefineSlot:
            case ski::bc::Op::StoreSlot:
            case ski::bc::Op::CompoundSlot:
            case ski::bc::Op::IncDecSlot:
            case ski::bc::Op::LoadUpvalue:
            case ski::bc::Op::StoreUpvalue:
            case ski::bc::Op::CompoundUpvalue:
            case ski::bc::Op::IncDecUpvalue:
            case ski::bc::Op::CompoundParam:
            case ski::bc::Op::IncDecParam:
            case ski::bc::Op::ClearSlot:
            case ski::bc::Op::BinarySlots:
            case ski::bc::Op::BinarySlotConst:
            case ski::bc::Op::NewList:
            case ski::bc::Op::NewDict:
            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum:
            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetField:
            case ski::bc::Op::GetFieldName:
            case ski::bc::Op::GetFieldOrEnum:
            case ski::bc::Op::GetIndexBaseCached:
            case ski::bc::Op::GetIndexCached:
            case ski::bc::Op::AssignIndex:
            case ski::bc::Op::CompoundIndex:
            case ski::bc::Op::IncDecIndex:
            case ski::bc::Op::Neg:
            case ski::bc::Op::Not:
            case ski::bc::Op::BitNot:
            case ski::bc::Op::Dup:
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe:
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
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::Jump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
            case ski::bc::Op::Swap:
            case ski::bc::Op::IsType:
            case ski::bc::Op::Pop:
            case ski::bc::Op::IterNew:
            case ski::bc::Op::IterNext:
            case ski::bc::Op::IterEnd:
                break;
            case ski::bc::Op::Call:
                break;
            case ski::bc::Op::Closure:
            case ski::bc::Op::BindFunc:
            case ski::bc::Op::BindTypeArgs:
            case ski::bc::Op::BindName:
            case ski::bc::Op::Import:
            case ski::bc::Op::RuntimeError:
            case ski::bc::Op::SwitchCheck:
            case ski::bc::Op::CaseMatch:
            case ski::bc::Op::MatchBegin:
            case ski::bc::Op::MatchTest:
            case ski::bc::Op::MatchBind:
            case ski::bc::Op::DeferPush:
            case ski::bc::Op::ListAppendSelf:
            case ski::bc::Op::ListConcatSelf:
            case ski::bc::Op::StringAppendSelf:
            case ski::bc::Op::TailCall:
            case ski::bc::Op::CallMethod:
            case ski::bc::Op::CallSpread:
            case ski::bc::Op::StoreBack:
            case ski::bc::Op::StoreResultBack:
            case ski::bc::Op::StoreBackPlace:
            case ski::bc::Op::StoreResultBackPlace:
            case ski::bc::Op::Fail:
            case ski::bc::Op::Pass:
            case ski::bc::Op::Recover:
            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler:
            case ski::bc::Op::PopHandler:
            case ski::bc::Op::PopHandlers:
            case ski::bc::Op::EnterHandlerBody:
            case ski::bc::Op::LeaveHandlerBody:
            case ski::bc::Op::CheckResult:
            case ski::bc::Op::Return:
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
                break;
            default:
                return false;
        }
    }
    return true;
}

} // namespace

JitCode *compile_generic(const ski::bc::BytecodeIr &ir, bool top_level,
                         bool pattern_frame) {
    if (!available() || !can_compile(ir, top_level, pattern_frame))
        return nullptr;
    for (const ski::bc::CallDesc &desc : ir.call_descs) {
        if (!desc.method_name.empty())
            return nullptr; /* method spread calls stay on the VM path */
    }
    if (pattern_frame || !can_compile_a64(ir))
        return nullptr;
    if (ir.call_method_ic.size() < ir.code.size())
        ir.call_method_ic.resize(ir.code.size());
    if (ir.call_ic.size() < ir.code.size())
        ir.call_ic.resize(ir.code.size());
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ir.code[pc].op);
        if (op != ski::bc::Op::Call && op != ski::bc::Op::CallMethod)
            continue;
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc();
        if (op == ski::bc::Op::Call) {
            ir.call_ic[pc].line = loc.line;
            ir.call_ic[pc].column = loc.column;
        } else {
            ir.call_method_ic[pc].line = loc.line;
            ir.call_method_ic[pc].column = loc.column;
        }
    }
    if (ir.member_ic.size() < ir.consts.size())
        ir.member_ic.resize(ir.consts.size());
    if (ir.index_write_ic.size() < ir.index_ops.size())
        ir.index_write_ic.resize(ir.index_ops.size());
    if (ir.global_ic.size() < ir.code.size())
        ir.global_ic.resize(ir.code.size());

    using namespace asmjit::a64;

    asmjit::JitRuntime &rt = runtime_state().runtime;
    asmjit::CodeHolder code;
    if (code.init(rt.environment(), rt.cpu_features()) != asmjit::kErrorOk)
        return nullptr;

    asmjit::StringLogger logger;
    const bool dump = read_bool_env("SKI_JIT_DUMP", false);
    if (dump)
        code.set_logger(&logger);

    Assembler a(&code);

    std::vector<asmjit::Label> labels(ir.code.size());
    for (asmjit::Label &label : labels)
        label = a.new_label();
    const asmjit::Label end_label = a.new_label();
    const asmjit::Label abort_label = a.new_label();
    const asmjit::Label epilogue_label = a.new_label();

    /* Bytecode targets of PUSH_*_HANDLER, used by the abort trampoline. */
    std::vector<uint32_t> handler_targets;
    std::vector<int> handler_depths;
    std::vector<asmjit::Label> handler_dispatch;
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::PushFailHandler &&
            op != ski::bc::Op::PushRecoverHandler)
            continue;
        if (std::find(handler_targets.begin(), handler_targets.end(),
                      ins.b) != handler_targets.end())
            continue;
        handler_targets.push_back(ins.b);
        handler_depths.push_back(
            pc < ir.stack_depth.size() ? ir.stack_depth[pc] + 1 : 0);
        handler_dispatch.push_back(a.new_label());
    }

    std::vector<bool> poll_at(labels.size(), false);
    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Jump:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
                if (ins.b < labels.size() && ins.b <= pc)
                    poll_at[ins.b] = true;
                break;
            case ski::bc::Op::TailCall:
                if (!ir.code.empty())
                    poll_at[0] = true;
                break;
            default:
                break;
        }
    }

    const uint32_t iter_count = static_cast<uint32_t>(ir.iters.size());
    const int iter_stride = 32;
    const int iter_bytes = static_cast<int>(iter_count) * iter_stride;
    uint32_t store_back_scratch = 0;
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::StoreBackPlace &&
            op != ski::bc::Op::StoreResultBackPlace)
            continue;
        if (ins.b >= ir.store_back_descs.size())
            continue;
        uint32_t index_desc = ir.store_back_descs[ins.b].index_desc;
        if (index_desc >= ir.index_ops.size())
            continue;
        uint32_t needed = static_cast<uint32_t>(
            ir.index_ops[index_desc].fields.size()) + 1;
        if (needed > store_back_scratch)
            store_back_scratch = needed;
    }
    const uint32_t value_count =
        ir.nparams + static_cast<uint32_t>(ir.slots.size()) +
        ir.max_stack + iter_count + store_back_scratch;
    const int values_low =
        kHeaderSize + iter_bytes + static_cast<int>(value_count) * 8;
    const int frame_size = (values_low + 15) & ~15;
    const bool simple_prologue =
        !ir.may_need_type_env && !ir.has_closures &&
        !ir.uses_names && !ir.uses_handlers && !ir.uses_defers;
    const bool simple_epilogue =
        !ir.uses_defers && !ir.has_closures &&
        !ir.uses_handlers && !ir.may_need_type_env;

    auto value_off = [&](uint32_t index) -> int {
        return -values_low + static_cast<int>(index) * 8;
    };
    auto param_off = [&](uint32_t index) -> int {
        return value_off(index);
    };
    auto slot_off = [&](uint32_t index) -> int {
        return value_off(ir.nparams + index);
    };
    auto stack_off = [&](int depth) -> int {
        return value_off(ir.nparams +
                         static_cast<uint32_t>(ir.slots.size()) +
                         static_cast<uint32_t>(depth));
    };
    auto iter_state_off = [&](uint32_t index) -> int {
        return -(kHeaderSize + static_cast<int>(index) * iter_stride + 8);
    };
    auto target_label = [&](uint32_t target) -> asmjit::Label {
        return target < labels.size() ? labels[target] : end_label;
    };
    auto call_addr = [&](uint64_t address) {
        a.mov(x16, asmjit::imm(address));
        a.blr(x16);
    };
    /* asmjit rejects (and silently drops) out-of-range encodings: the
     * LDR/STR signed imm9 only spans [-256, 255], SUB imm12 only 4095, and
     * ADD has no negative immediate at all, so frame addresses must go
     * through address_of() rather than add/sub with a raw offset. */
    auto address_of = [&](const Gp &reg, int off) {
        const uint64_t magnitude =
            static_cast<uint64_t>(-static_cast<int64_t>(off));
        if (magnitude <= 4095) {
            a.sub(reg, x29, asmjit::imm(magnitude));
        } else {
            a.mov(x16, asmjit::imm(magnitude));
            a.sub(reg, x29, x16);
        }
    };
    auto frame_load = [&](const Gp &reg, int off) {
        if (off >= -256) {
            a.ldr(reg, ptr(x29, off));
        } else {
            address_of(x15, off);
            a.ldr(reg, ptr(x15, 0));
        }
    };
    auto frame_store = [&](int off, const Gp &reg) {
        if (off >= -256) {
            a.str(reg, ptr(x29, off));
        } else {
            address_of(x15, off);
            a.str(reg, ptr(x15, 0));
        }
    };
    auto value_load = [&](const Gp &reg, int depth) {
        frame_load(reg, stack_off(depth));
    };
    auto value_store = [&](int depth, const Gp &reg) {
        frame_store(stack_off(depth), reg);
    };
    auto clear_slot = [&](int depth) {
        frame_store(stack_off(depth), xzr);
    };
    auto check_abort = [&](const Gp &reg) { a.cbz(reg, abort_label); };
    auto slot_accepts_int_fast_path = [&](uint32_t index) {
        if (index >= ir.slots.size())
            return false;
        const ski::bc::SlotDesc &slot = ir.slots[index];
        if (slot.is_const)
            return false;
        if (slot.type.kind == TYPE_ANY)
            return true;
        return slot.type.kind == TYPE_INT && !slot.type.nullable &&
               slot.type.arity == 0 && slot.type.detail == nullptr;
    };

    /* Prologue: keep the AAPCS64 frame record, then the JIT frame header and
     * value slots at fixed negative offsets from x29. */
    a.sub(sp, sp, 16);
    a.stp(x29, x30, ptr(sp, 0));
    a.mov(x29, sp);
    for (int remaining = frame_size; remaining > 0;) {
        const int chunk = std::min(remaining, 4080);
        a.sub(sp, sp, asmjit::imm(chunk));
        remaining -= chunk;
    }

    frame_store(-kTsOff, x0);
    frame_store(-kDefOff, x1);

    a.str(xzr, ptr(x29, -kResultOff));
    a.str(xzr, ptr(x29, -kStatusOff));
    a.mov(x9, asmjit::imm(static_cast<int64_t>(-1)));
    frame_store(-kRootMarkOff, x9);
    frame_store(-kCellMarkOff, x9);
    frame_store(-kHandlerMarkOff, x9);
    if (ir.may_need_type_env)
        frame_store(-kTypeEnvMarkOff, x9);

    for (uint32_t i = 0; i < value_count; ++i)
        frame_store(value_off(i), xzr);
    for (uint32_t i = 0; i < iter_count * 4; ++i)
        frame_store(-(kHeaderSize + 8 + static_cast<int>(i) * 8), xzr);
    for (uint32_t i = 0; i < ir.nparams; ++i) {
        a.ldr(x9, ptr(x2, static_cast<int>(i) * 8));
        frame_store(param_off(i), x9);
    }

    frame_load(x0, -kTsOff);
    frame_load(x1, -kDefOff);
    /* x2 (args) and x3 (argc) still hold the incoming arguments; the fifth
     * parameter is the optional type environment mark. */
    if (simple_prologue) {
        address_of(x4, -values_low);
        a.mov(x5, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_enter_frame));
    } else {
        if (ir.may_need_type_env)
            a.sub(x4, x29, kTypeEnvMarkOff);
        else
            a.mov(x4, xzr);
        call_addr(fn_address(&ski_jit_enter));
    }
    a.cbz(w0, abort_label);
    if ((ir.has_closures || ir.uses_names ||
         ir.uses_handlers) &&
        !top_level) {
        frame_load(x0, -kDefOff);
        call_addr(fn_address(&ski_jit_push_frame_scope));
        frame_load(x0, -kTsOff);
        call_addr(fn_address(&ski_jit_frame_scope_pushed));
    }
    if (ir.has_closures || ir.uses_defers) {
        frame_load(x0, -kTsOff);
        call_addr(fn_address(&ski_jit_push_cell_mark));
        frame_store(-kCellMarkOff, x0);
    }
    if (ir.uses_handlers) {
        frame_load(x0, -kTsOff);
        call_addr(fn_address(&ski_jit_push_handler_mark));
        frame_store(-kHandlerMarkOff, x0);
    }
    if (ir.uses_defers) {
        frame_load(x0, -kTsOff);
        call_addr(fn_address(&ski_jit_enter_defer_frame));
    }
    if (simple_prologue) {
        frame_load(x9, -kTsOff);
        a.ldr(x0, ptr(x9, static_cast<int>(offsetof(
                                  ski::jit::thread_state,
                                  frame_root_mark))));
        frame_store(-kRootMarkOff, x0);
    } else {
        frame_load(x0, -kTsOff);
        address_of(x1, -values_low);
        a.mov(x2, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_push_roots));
        frame_store(-kRootMarkOff, x0);
    }
    a.b(ir.code.empty() ? end_label : labels[0]);
    const std::vector<uint8_t> cmp_targets =
        jit_collect_branch_targets(ir);
    const std::vector<uint8_t> discard_results =
        jit_collect_discard_results(ir, cmp_targets);
    const std::vector<JitSlotCopyElision> slot_copy_elisions =
        jit_detect_slot_copy_elisions(ir, cmp_targets);
    JitFusedGlobalCall active_fused_global;
    JitFusedMethodCall active_fused_method;
    JitFusedGlobalLiteralCall active_fused_global_literal;

    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
    auto emit_generic_a64_0 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Nop:
                break;

            case ski::bc::Op::LoadNull:
                call_addr(fn_address(&ski_jit_null));
                value_store(depth, x0);
                break;

            case ski::bc::Op::LoadConst: {
                const ski::bc::Constant &constant = ir.consts[ins.b];
                const value_t *value = constant.value.get();
                bool shared_singleton = false;
                if (value) {
                    if (value->type == T_int)
                        shared_singleton =
                            ((const int_value_t *)value)->interned;
                    else if (value->type == T_bool ||
                             value->type == T_null)
                        shared_singleton = true;
                }
                if (shared_singleton) {
                    a.mov(x0, asmjit::imm(fn_address(value)));
                    value_store(depth, x0);
                } else if (value && value->type == T_int) {
                    a.mov(x0, asmjit::imm(
                                  ((const int_value_t *)value)->value));
                    call_addr(fn_address(&ski_jit_int));
                    value_store(depth, x0);
                } else {
                    a.mov(x0, asmjit::imm(fn_address(value)));
                    call_addr(fn_address(&ski_jit_dup));
                    value_store(depth, x0);
                    check_abort(x0);
                }
                break;
            }

            case ski::bc::Op::LoadParam: {
                const asmjit::Label slow_load = a.new_label();
                const asmjit::Label interned_load = a.new_label();
                const asmjit::Label load_done = a.new_label();
                frame_load(x9, param_off(ins.b));
                a.cbz(x9, slow_load);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, slow_load);
                a.ldrb(w10, ptr(x9, static_cast<int>(
                                           offsetof(int_value_t, interned))));
                a.cbnz(w10, interned_load);
                a.ldr(x0, ptr(x9, static_cast<int>(
                                     offsetof(int_value_t, value))));
                call_addr(fn_address(&ski_jit_int));
                value_store(depth, x0);
                check_abort(x0);
                a.b(load_done);
                a.bind(interned_load);
                value_store(depth, x9);
                a.b(load_done);
                a.bind(slow_load);
                frame_load(x0, param_off(ins.b));
                call_addr(fn_address(&ski_jit_dup));
                value_store(depth, x0);
                check_abort(x0);
                a.bind(load_done);
                break;
            }

            case ski::bc::Op::StoreParam: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                address_of(x2, param_off(ins.b));
                value_load(x3, value_depth);
                a.mov(x4, asmjit::imm((ins.b == 0 && ir.is_method &&
                                      !ir.inout_receiver)
                                         ? 1
                                         : 0));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                   ? fn_address(
                                         &ski_jit_store_param_exact_consumed)
                                   : fn_address(
                                         &ski_jit_store_param_consumed));
                    clear_slot(value_depth);
                    check_abort(x0);
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                   ? fn_address(&ski_jit_store_param_exact)
                                   : fn_address(&ski_jit_store_param));
                    clear_slot(value_depth);
                    value_store(value_depth, x0);
                    check_abort(x0);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::LoadGlobal: {
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label hit = a.new_label();
                const asmjit::Label do_dup = a.new_label();
                const asmjit::Label interned = a.new_label();
                frame_load(x9, -kTsOff);
                a.ldr(x9, ptr(x9, static_cast<int>(offsetof(
                                          ski::jit::thread_state, ctx))));
                a.mov(x10, asmjit::imm(cache_addr));
                a.ldr(x11, ptr(x9, static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_scope_raw))));
                a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                          ski::bc::GlobalAccessCacheEntry,
                                          owner))));
                a.cmp(x11, x12);
                a.b(CondCode::kNE, slow);
                a.ldr(x11, ptr(x9, static_cast<int>(
                                          offsetof(eval_context, scopes) +
                                          offsetof(scope_context,
                                                   global_generation))));
                a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                          ski::bc::GlobalAccessCacheEntry,
                                          generation))));
                a.cmp(x11, x12);
                a.b(CondCode::kNE, slow);
                a.ldr(x11, ptr(x10, static_cast<int>(offsetof(
                                          ski::bc::GlobalAccessCacheEntry,
                                          symbol))));
                a.cbz(x11, slow);
                a.ldrb(w12, ptr(x11, static_cast<int>(offsetof(
                                          struct symbol,
                                          is_uninitialized))));
                a.cbnz(w12, slow);
                a.ldr(x11, ptr(x11, static_cast<int>(offsetof(
                                          struct symbol, val))));
                a.cbz(x11, slow);
                a.ldr(w12, ptr(x11, 0));
                a.cmp(w12, asmjit::imm(T_int));
                a.b(CondCode::kNE, do_dup);
                a.ldrb(w12, ptr(x11, static_cast<int>(offsetof(
                                          int_value_t, interned))));
                a.cbnz(w12, interned);
                a.ldr(x0, ptr(x11, static_cast<int>(offsetof(
                                          int_value_t, value))));
                call_addr(fn_address(&ski_jit_int));
                a.b(hit);
                a.bind(do_dup);
                a.mov(x0, x11);
                call_addr(fn_address(&ski_jit_dup));
                a.b(hit);
                a.bind(interned);
                a.mov(x0, x11);
                a.b(hit);
                a.bind(slow);
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.a));
                a.mov(x2, asmjit::imm(ins.b));
                a.mov(x3, asmjit::imm(cache_addr));
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_global_cached));
                a.bind(hit);
                check_abort(x0);
                value_store(depth, x0);
                break;
            }

            case ski::bc::Op::LoadName:
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(loc.line));
                a.mov(x3, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_name));
                value_store(depth, x0);
                check_abort(x0);
                break;

            case ski::bc::Op::StoreName: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_name_exact_consumed)
                                  : fn_address(&ski_jit_store_name_consumed));
                    clear_slot(value_depth);
                    check_abort(x0);
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_name_exact)
                                  : fn_address(&ski_jit_store_name));
                    clear_slot(value_depth);
                    value_store(value_depth, x0);
                    check_abort(x0);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::CompoundName: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                a.mov(x3, asmjit::imm(ins.flags));
                a.mov(x4, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_compound_name_consumed)
                              : fn_address(&ski_jit_compound_name));
                clear_slot(value_depth);
                if (!discard_result)
                    value_store(value_depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_1 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::IncDecName: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                a.mov(x3, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(x4, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_name_consumed)
                              : fn_address(&ski_jit_incdec_name));
                if (discard_result)
                    clear_slot(depth);
                else
                    value_store(depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::CheckRedefine:
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_check_redefine));
                a.cbz(w0, abort_label);
                break;

            case ski::bc::Op::DefineName: {
                const int value_depth = depth - 1;
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                a.mov(x3, asmjit::imm(pack_loc(loc)));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                               ? fn_address(&ski_jit_define_name_exact)
                               : fn_address(&ski_jit_define_name));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::IterNew: {
                const int value_depth = depth - 1;
                const uint32_t desc_index = ins.a;
                address_of(
                    x0, stack_off(static_cast<int>(ir.max_stack) +
                                  static_cast<int>(desc_index)));
                address_of(x1, iter_state_off(desc_index));
                a.mov(x2, asmjit::imm(
                              fn_address(&ir.iters[desc_index])));
                value_load(x3, value_depth);
                a.mov(x4, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_iter_new));
                clear_slot(value_depth);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::IterNext: {
                const uint32_t desc_index = ins.a;
                const ski::bc::IterDesc &desc = ir.iters[desc_index];
                address_of(
                    x0, stack_off(static_cast<int>(ir.max_stack) +
                                  static_cast<int>(desc_index)));
                address_of(x1, iter_state_off(desc_index));
                address_of(x2, slot_off(desc.key_slot));
                if (desc.two_vars)
                    address_of(x3, slot_off(desc.value_slot));
                else
                    a.mov(x3, xzr);
                a.mov(x4, asmjit::imm(fn_address(&desc)));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_iter_next));
                a.tbnz(w0, 31, abort_label);
                a.cbnz(w0, target_label(ins.b));
                break;
            }

            case ski::bc::Op::IterEnd:
                address_of(
                    x0, stack_off(static_cast<int>(ir.max_stack) +
                                  static_cast<int>(ins.a)));
                address_of(x1, iter_state_off(ins.a));
                call_addr(fn_address(&ski_jit_iter_end));
                break;

            case ski::bc::Op::StoreGlobal: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label result = a.new_label();
                if (discard_result) {
                    const asmjit::Label store_done = a.new_label();
                    const asmjit::Label free_old = a.new_label();
                    const asmjit::Label type_ok = a.new_label();
                    value_load(x2, value_depth);
                    a.cbz(x2, slow);
                    a.ldr(w3, ptr(x2, 0));
                    a.cmp(w3, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    frame_load(x9, -kTsOff);
                    a.ldr(x9, ptr(x9, static_cast<int>(offsetof(
                                              ski::jit::thread_state,
                                              ctx))));
                    a.mov(x10, asmjit::imm(cache_addr));
                    a.ldr(x11, ptr(x9, static_cast<int>(
                                              offsetof(eval_context,
                                                       scopes) +
                                              offsetof(scope_context,
                                                       global_scope_raw))));
                    a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              owner))));
                    a.cmp(x11, x12);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(
                                              offsetof(eval_context,
                                                       scopes) +
                                              offsetof(scope_context,
                                                       global_generation))));
                    a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              generation))));
                    a.cmp(x11, x12);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x10, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              symbol))));
                    a.cbz(x11, slow);
                    a.ldrb(w12, ptr(x11, static_cast<int>(offsetof(
                                              struct symbol, is_const))));
                    a.cbnz(w12, slow);
                    a.ldr(w12, ptr(x11, static_cast<int>(
                                              offsetof(struct symbol, type) +
                                              offsetof(struct type_constraint,
                                                       kind))));
                    a.cmp(w12, asmjit::imm(TYPE_ANY));
                    a.b(CondCode::kEQ, type_ok);
                    a.cmp(w12, asmjit::imm(TYPE_INT));
                    a.b(CondCode::kNE, slow);
                    a.bind(type_ok);
                    a.ldr(x12, ptr(x11, static_cast<int>(offsetof(
                                              struct symbol, val))));
                    a.cbz(x12, store_done);
                    a.cmp(x12, x2);
                    a.b(CondCode::kEQ, store_done);
                    a.ldr(w13, ptr(x12, 0));
                    a.cmp(w13, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldrb(w13, ptr(x12, static_cast<int>(offsetof(
                                              int_value_t, interned))));
                    a.cbnz(w13, store_done);
                    a.bind(free_old);
                    a.mov(x0, x12);
                    call_addr(fn_address(&ski_jit_free));
                    value_load(x2, value_depth);
                    a.mov(x10, asmjit::imm(cache_addr));
                    a.ldr(x11, ptr(x10, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              symbol))));
                    a.bind(store_done);
                    a.str(x2, ptr(x11, static_cast<int>(offsetof(
                                              struct symbol, val))));
                    a.mov(x0, asmjit::imm(1));
                    a.b(result);
                }
                a.bind(slow);
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.a));
                a.mov(x2, asmjit::imm(ins.b));
                value_load(x3, value_depth);
                a.mov(x4, asmjit::imm(cache_addr));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                if (discard_result) {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_global_exact_consumed_cached)
                                  : fn_address(
                                        &ski_jit_store_global_consumed_cached));
                } else {
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(
                                        &ski_jit_store_global_exact_cached)
                                  : fn_address(
                                        &ski_jit_store_global_cached));
                }
                a.bind(result);
                clear_slot(value_depth);
                if (discard_result) {
                    check_abort(x0);
                } else {
                    value_store(value_depth, x0);
                    check_abort(x0);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::CompoundGlobal: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const char op = static_cast<char>(
                    ins.flags & ~ski::bc::kInstrFlagBinaryAssign);
                const ski::bc::GlobalAccessCacheEntry &cache =
                    ir.global_ic[pc];
                const uint64_t cache_addr = fn_address(&cache);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label result = a.new_label();
                if (op == '+' || op == '-') {
                    const asmjit::Label type_ok = a.new_label();
                    const asmjit::Label try_rhs = a.new_label();
                    const asmjit::Label reuse_old_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    value_load(x9, value_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    frame_load(x10, -kTsOff);
                    a.ldr(x10, ptr(x10, static_cast<int>(
                                              offsetof(
                                                  ski::jit::thread_state,
                                                  ctx))));
                    a.mov(x11, asmjit::imm(cache_addr));
                    a.ldr(x12, ptr(x10, static_cast<int>(
                                              offsetof(eval_context,
                                                       scopes) +
                                              offsetof(scope_context,
                                                       global_scope_raw))));
                    a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              owner))));
                    a.cmp(x12, x14);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x10, static_cast<int>(
                                              offsetof(eval_context,
                                                       scopes) +
                                              offsetof(scope_context,
                                                       global_generation))));
                    a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              generation))));
                    a.cmp(x12, x14);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              symbol))));
                    a.cbz(x12, slow);
                    a.ldrb(w14, ptr(x12, static_cast<int>(offsetof(
                                              struct symbol, is_const))));
                    a.cbnz(w14, slow);
                    a.ldr(w14, ptr(x12, static_cast<int>(
                                              offsetof(struct symbol, type) +
                                              offsetof(struct type_constraint,
                                                       kind))));
                    a.cmp(w14, asmjit::imm(TYPE_ANY));
                    a.b(CondCode::kEQ, type_ok);
                    a.cmp(w14, asmjit::imm(TYPE_INT));
                    a.b(CondCode::kNE, slow);
                    a.bind(type_ok);
                    a.ldr(x13, ptr(x12, static_cast<int>(offsetof(
                                              struct symbol, val))));
                    a.cbz(x13, slow);
                    a.ldr(w14, ptr(x13, 0));
                    a.cmp(w14, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x14, ptr(x9, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    a.ldr(x15, ptr(x13, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    if (op == '+')
                        a.adds(x15, x15, x14);
                    else
                        a.subs(x15, x15, x14);
                    a.b(CondCode::kVS, slow);
                    frame_store(-kStatusOff, x15);
                    a.ldrb(w14, ptr(x13, static_cast<int>(
                                              offsetof(int_value_t,
                                                       interned))));
                    a.cbnz(w14, try_rhs);
                    a.str(x15, ptr(x13, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    a.cmp(x9, x13);
                    a.b(CondCode::kEQ, reuse_old_ready);
                    a.ldrb(w14, ptr(x9, static_cast<int>(
                                              offsetof(int_value_t,
                                                       interned))));
                    a.cbnz(w14, reuse_old_ready);
                    frame_store(-kResultOff, x13);
                    a.mov(x0, x9);
                    call_addr(fn_address(&ski_jit_free));
                    frame_load(x0, -kResultOff);
                    a.b(hit);
                    a.bind(reuse_old_ready);
                    a.mov(x0, x13);
                    a.b(hit);
                    a.bind(try_rhs);
                    a.ldrb(w14, ptr(x9, static_cast<int>(
                                              offsetof(int_value_t,
                                                       interned))));
                    a.cbnz(w14, alloc_new);
                    a.str(x15, ptr(x9, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    a.str(x9, ptr(x12, static_cast<int>(
                                              offsetof(struct symbol, val))));
                    a.mov(x0, x9);
                    a.b(hit);
                    a.bind(alloc_new);
                    a.mov(x0, x15);
                    call_addr(fn_address(&ski_jit_int));
                    a.mov(x10, asmjit::imm(cache_addr));
                    a.ldr(x10, ptr(x10, static_cast<int>(offsetof(
                                              ski::bc::GlobalAccessCacheEntry,
                                              symbol))));
                    a.str(x0, ptr(x10, static_cast<int>(
                                              offsetof(struct symbol, val))));
                    a.bind(hit);
                    if (!discard_result) {
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                  offsetof(int_value_t,
                                                           interned))));
                        a.cbnz(w10, same_result);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                    }
                    a.b(result);
                }
                a.bind(slow);
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(static_cast<uint32_t>(ins.a) |
                                      (static_cast<uint32_t>(ins.flags)
                                       << 16)));
                a.mov(x2, asmjit::imm(ins.b));
                value_load(x3, value_depth);
                a.mov(x4, asmjit::imm(cache_addr));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(
                                    &ski_jit_compound_global_consumed_cached)
                              : fn_address(
                                    &ski_jit_compound_global_cached));
                a.bind(result);
                clear_slot(value_depth);
                if (!discard_result)
                    value_store(value_depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_2 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::IncDecGlobal: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.a));
                a.mov(x2, asmjit::imm(ins.b));
                a.mov(x3, asmjit::imm((ins.flags & 2) ? 1 : -1));
                a.mov(x4, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_global_consumed)
                              : fn_address(&ski_jit_incdec_global));
                if (discard_result)
                    clear_slot(depth);
                else
                    value_store(depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::LoadUpvalue:
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(loc.line));
                a.mov(x3, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_upvalue));
                value_store(depth, x0);
                check_abort(x0);
                break;

            case ski::bc::Op::StoreUpvalue: {
                const int value_depth = depth - 1;
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                 ? fn_address(&ski_jit_store_upvalue_exact)
                                 : fn_address(&ski_jit_store_upvalue));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::CompoundUpvalue: {
                const int value_depth = depth - 1;
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(ins.flags));
                value_load(x3, value_depth);
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_compound_upvalue));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::IncDecUpvalue:
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                a.mov(x3, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_incdec_upvalue));
                value_store(depth, x0);
                check_abort(x0);
                break;

            case ski::bc::Op::LoadSlot: {
                const asmjit::Label slow = a.new_label();
                const asmjit::Label interned = a.new_label();
                const asmjit::Label alloc_big = a.new_label();
                const asmjit::Label alloc_slow = a.new_label();
                const asmjit::Label alloc_done = a.new_label();
                const asmjit::Label done = a.new_label();
                frame_load(x9, slot_off(ins.b));
                a.cbz(x9, slow);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, slow);
                a.ldr(x11, ptr(x9, static_cast<int>(
                                         offsetof(int_value_t, value))));
                a.ldrb(w10, ptr(x9, static_cast<int>(
                                           offsetof(int_value_t, interned))));
                a.cbnz(w10, interned);
                a.add(x10, x11, asmjit::imm(512));
                a.mov(x12, asmjit::imm(kSmallIntMax - kSmallIntMin + 1));
                a.cmp(x10, x12);
                a.b(CondCode::kHS, alloc_big);
                a.mov(x12,
                      asmjit::imm(fn_address(&g_small_int_values)));
                a.ldr(x12, ptr(x12));
                a.cbz(x12, alloc_slow);
                a.add(x10, x10, x10, asmjit::a64::lsl(1));
                a.add(x0, x12, x10, asmjit::a64::lsl(3));
                a.b(alloc_done);
                a.bind(alloc_big);
                frame_load(x12, -kTsOff);
                a.ldr(x12, ptr(x12, static_cast<int>(offsetof(
                                          ski::jit::thread_state,
                                          free_int_head_slot))));
                a.ldr(x13, ptr(x12));
                a.cbz(x13, alloc_slow);
                a.ldr(x14, ptr(x13, static_cast<int>(
                                     offsetof(int_value_t, value))));
                a.str(x14, ptr(x12));
                frame_load(x12, -kTsOff);
                a.ldr(x12, ptr(x12, static_cast<int>(offsetof(
                                          ski::jit::thread_state,
                                          free_int_count_slot))));
                a.ldr(x14, ptr(x12));
                a.sub(x14, x14, asmjit::imm(1));
                a.str(x14, ptr(x12));
                a.str(x11, ptr(x13, static_cast<int>(
                                     offsetof(int_value_t, value))));
                a.mov(x0, x13);
                a.b(alloc_done);
                a.bind(alloc_slow);
                a.mov(x0, x11);
                call_addr(fn_address(&ski_jit_int));
                a.bind(alloc_done);
                value_store(depth, x0);
                a.b(done);
                a.bind(interned);
                value_store(depth, x9);
                a.b(done);
                a.bind(slow);
                frame_load(x0, slot_off(ins.b));
                a.mov(x1, asmjit::imm(loc.line));
                a.mov(x2, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_slot));
                value_store(depth, x0);
                check_abort(x0);
                a.bind(done);
                break;
            }

            case ski::bc::Op::DefineSlot: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    (ins.flags & ski::bc::kInstrFlagStoreExact) == 0 &&
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                const asmjit::Label slow = a.new_label();
                const asmjit::Label done = a.new_label();
                if (int_fast) {
                    value_load(x9, value_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    frame_load(x11, slot_off(ins.b));
                    a.cbnz(x11, slow);
                    frame_store(slot_off(ins.b), x9);
                    clear_slot(value_depth);
                    if (!discard_result) {
                        call_addr(fn_address(&ski_jit_null));
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                    a.b(done);
                }
                a.bind(slow);
                a.mov(x0, asmjit::imm(fn_address(&ir.slots[ins.b])));
                value_load(x1, value_depth);
                address_of(x2, slot_off(ins.b));
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                               ? fn_address(&ski_jit_define_slot_exact)
                               : fn_address(&ski_jit_define_slot));
                clear_slot(value_depth);
                check_abort(x0);
                if (!discard_result)
                    value_store(value_depth, x0);
                a.bind(done);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::StoreSlot: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                if (int_fast) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label old_done = a.new_label();
                    const asmjit::Label free_slow = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    const asmjit::Label done = a.new_label();
                    value_load(x9, value_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    frame_store(-kStatusOff, x11);
                    frame_store(-kResultOff, x9);
                    frame_load(x9, slot_off(ins.b));
                    a.cbz(x9, old_done);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, interned))));
                    a.cbnz(w10, old_done);
                    frame_load(x12, -kTsOff);
                    a.ldr(x12, ptr(x12, static_cast<int>(offsetof(
                                              ski::jit::thread_state,
                                              free_int_count_slot))));
                    a.ldr(x13, ptr(x12));
                    a.mov(x14, asmjit::imm(kMaxFreeInts));
                    a.cmp(x13, x14);
                    a.b(CondCode::kHS, free_slow);
                    frame_load(x14, -kTsOff);
                    a.ldr(x14, ptr(x14, static_cast<int>(offsetof(
                                             ski::jit::thread_state,
                                             free_int_head_slot))));
                    a.ldr(x15, ptr(x14));
                    a.str(x15, ptr(x9, static_cast<int>(
                                         offsetof(int_value_t, value))));
                    a.str(x9, ptr(x14));
                    a.add(x13, x13, asmjit::imm(1));
                    a.str(x13, ptr(x12));
                    a.b(old_done);
                    a.bind(free_slow);
                    a.mov(x0, x9);
                    call_addr(fn_address(&ski_jit_free));
                    a.bind(old_done);
                    frame_load(x9, -kResultOff);
                    frame_store(slot_off(ins.b), x9);
                    if (discard_result) {
                        clear_slot(value_depth);
                        a.b(done);
                    } else {
                        a.mov(x0, x9);
                        a.ldrb(w10, ptr(x9, static_cast<int>(
                                                   offsetof(int_value_t,
                                                            interned))));
                        a.cbnz(w10, same_result);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.b(done);
                    }
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    value_load(x1, value_depth);
                    address_of(x2, slot_off(ins.b));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr((ins.flags &
                               ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_slot_exact)
                                  : fn_address(&ski_jit_store_slot));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(value_depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        clear_slot(value_depth);
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                } else {
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    value_load(x1, value_depth);
                    address_of(x2, slot_off(ins.b));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr((ins.flags &
                               ski::bc::kInstrFlagStoreExact) != 0
                                  ? fn_address(&ski_jit_store_slot_exact)
                                  : fn_address(&ski_jit_store_slot));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(value_depth);
                    } else {
                        clear_slot(value_depth);
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_3 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundSlot: {
                const int value_depth = depth - 1;
                const char op = static_cast<char>(
                    ins.flags & ~ski::bc::kInstrFlagBinaryAssign);
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b) &&
                    (op == '+' || op == '-');
                if (int_fast) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label done = a.new_label();
                    value_load(x9, value_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    frame_load(x12, slot_off(ins.b));
                    a.cbz(x12, slow);
                    a.ldr(w10, ptr(x12, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x13, ptr(x12, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    if (op == '+')
                        a.adds(x14, x13, x11);
                    else
                        a.subs(x14, x13, x11);
                    a.b(CondCode::kVS, slow);
                    frame_store(-kStatusOff, x14);
                    const asmjit::Label try_right = a.new_label();
                    const asmjit::Label left_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label replace_done = a.new_label();
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t,
                                                        interned))));
                    a.cbnz(w10, try_right);
                    a.str(x14, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, value))));
                    a.cmp(x9, x12);
                    a.b(CondCode::kEQ, left_ready);
                    a.ldrb(w10, ptr(x12, static_cast<int>(
                                                offsetof(int_value_t,
                                                         interned))));
                    a.cbnz(w10, left_ready);
                    a.mov(x0, x12);
                    call_addr(fn_address(&ski_jit_free));
                    frame_load(x0, stack_off(value_depth));
                    a.b(replace_done);
                    a.bind(left_ready);
                    a.mov(x0, x9);
                    a.b(replace_done);
                    a.bind(try_right);
                    a.ldrb(w10, ptr(x12, static_cast<int>(
                                                offsetof(int_value_t,
                                                         interned))));
                    a.cbnz(w10, alloc_new);
                    a.str(x14, ptr(x12, static_cast<int>(
                                                offsetof(int_value_t,
                                                         value))));
                    a.mov(x0, x12);
                    a.b(replace_done);
                    a.bind(alloc_new);
                    a.mov(x0, x14);
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    frame_store(slot_off(ins.b), x0);
                    if (discard_result) {
                        clear_slot(value_depth);
                        a.b(done);
                    } else {
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                 offsetof(int_value_t,
                                                          interned))));
                        a.cbnz(w10, done);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.b(done);
                    }
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    value_load(x1, value_depth);
                    address_of(x2, slot_off(ins.b));
                    a.mov(x3, asmjit::imm(ins.flags));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_compound_slot));
                    clear_slot(value_depth);
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        a.bind(done);
                    } else {
                        a.bind(done);
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                } else {
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    value_load(x1, value_depth);
                    address_of(x2, slot_off(ins.b));
                    a.mov(x3, asmjit::imm(ins.flags));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_compound_slot));
                    clear_slot(value_depth);
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                    } else {
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::IncDecSlot: {
                const bool prefix = (ins.flags & 1) != 0;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    ins.b < ir.slots.size() &&
                    slot_accepts_int_fast_path(ins.b);
                if (int_fast) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    const asmjit::Label done = a.new_label();
                    frame_load(x9, slot_off(ins.b));
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    if (ins.a)
                        a.adds(x12, x11, asmjit::imm(1));
                    else
                        a.subs(x12, x11, asmjit::imm(1));
                    a.b(CondCode::kVS, slow);
                    frame_store(-kStatusOff, x12);
                    if (discard_result) {
                        const asmjit::Label replace_alloc =
                            a.new_label();
                        const asmjit::Label replace_store =
                            a.new_label();
                        a.ldrb(w10, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      int_value_t,
                                                      interned))));
                        a.cbnz(w10, replace_alloc);
                        a.str(x12, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      int_value_t,
                                                      value))));
                        a.mov(x0, x9);
                        a.b(replace_store);
                        a.bind(replace_alloc);
                        a.mov(x0, x12);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(replace_store);
                        frame_store(slot_off(ins.b), x0);
                        clear_slot(depth);
                        a.b(done);
                    } else if (!prefix) {
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        frame_load(x9, slot_off(ins.b));
                        frame_store(slot_off(ins.b), x0);
                        value_store(depth, x9);
                        a.b(done);
                    } else {
                        const asmjit::Label replace_alloc =
                            a.new_label();
                        const asmjit::Label replace_store =
                            a.new_label();
                        a.ldrb(w10, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      int_value_t,
                                                      interned))));
                        a.cbnz(w10, replace_alloc);
                        a.str(x12, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      int_value_t,
                                                      value))));
                        a.mov(x0, x9);
                        a.b(replace_store);
                        a.bind(replace_alloc);
                        a.mov(x0, x12);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(replace_store);
                        frame_store(slot_off(ins.b), x0);
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                   offsetof(int_value_t,
                                                            interned))));
                        a.cbnz(w10, same_result);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        value_store(depth, x0);
                        a.b(done);
                    }
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    address_of(x1, slot_off(ins.b));
                    a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                    a.mov(x3, asmjit::imm(prefix ? 1 : 0));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_incdec_slot));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                } else {
                    a.mov(x0, asmjit::imm(
                                  fn_address(&ir.slots[ins.b])));
                    address_of(x1, slot_off(ins.b));
                    a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                    a.mov(x3, asmjit::imm(prefix ? 1 : 0));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_incdec_slot));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_4 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CompoundParam: {
                const int value_depth = depth - 1;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                address_of(x3, param_off(ins.b));
                a.mov(x4, asmjit::imm(ins.flags));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_compound_param_consumed)
                              : fn_address(&ski_jit_compound_param));
                clear_slot(value_depth);
                if (!discard_result)
                    value_store(value_depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::IncDecParam: {
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                frame_load(x0, -kDefOff);
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                a.mov(x3, asmjit::imm((ins.flags & 1) ? 1 : 0));
                address_of(x4, param_off(ins.b));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(discard_result
                              ? fn_address(&ski_jit_incdec_param_consumed)
                              : fn_address(&ski_jit_incdec_param));
                if (discard_result)
                    clear_slot(depth);
                else
                    value_store(depth, x0);
                check_abort(x0);
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::ClearSlot: {
                const bool plain_clear =
                    !ir.has_closures && !ir.uses_defers &&
                    !ir.uses_handlers;
                if (!plain_clear) {
                    frame_load(x0, -kTsOff);
                    address_of(x1, slot_off(ins.b));
                    call_addr(fn_address(&ski_jit_clear_slot));
                    break;
                }
                const asmjit::Label skip = a.new_label();
                const asmjit::Label free_it = a.new_label();
                frame_load(x9, slot_off(ins.b));
                a.cbz(x9, skip);
                frame_store(slot_off(ins.b), xzr);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, free_it);
                a.ldrb(w10, ptr(x9, static_cast<int>(
                                         offsetof(int_value_t, interned))));
                a.cbnz(w10, skip);
                a.bind(free_it);
                a.mov(x0, x9);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                break;
            }

            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                const char op = slot_op_char(ins.flags);
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    left < ir.slots.size() &&
                    right < ir.slots.size() &&
                    slot_accepts_int_fast_path(dest) &&
                    (op == '+' || op == '-');
                if (int_fast) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label old_done = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    const asmjit::Label done = a.new_label();
                    frame_load(x9, slot_off(left));
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    frame_load(x11, slot_off(right));
                    a.cbz(x11, slow);
                    a.ldr(w10, ptr(x11, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    a.ldr(x13, ptr(x11, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    if (op == '+')
                        a.adds(x14, x12, x13);
                    else
                        a.subs(x14, x12, x13);
                    a.b(CondCode::kVS, slow);
                    frame_store(-kStatusOff, x14);
                    frame_load(x0, slot_off(dest));
                    a.cbz(x0, old_done);
                    a.ldr(w10, ptr(x0, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    asmjit::Label replace_alloc = a.new_label();
                    asmjit::Label replace_done = a.new_label();
                    a.bind(old_done);
                    a.cbz(x0, replace_alloc);
                    a.ldrb(w10, ptr(x0, static_cast<int>(
                                               offsetof(int_value_t,
                                                        interned))));
                    a.cbnz(w10, replace_alloc);
                    a.str(x14, ptr(x0, static_cast<int>(
                                               offsetof(int_value_t,
                                                        value))));
                    a.b(replace_done);
                    a.bind(replace_alloc);
                    frame_load(x0, -kStatusOff);
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    frame_store(slot_off(dest), x0);
                    if (discard_result) {
                        clear_slot(depth);
                        a.b(done);
                    } else {
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                   offsetof(int_value_t,
                                                            interned))));
                        a.cbnz(w10, same_result);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        a.b(done);
                    }
                    a.bind(slow);
                    frame_load(x0, slot_off(left));
                    frame_load(x1, slot_off(right));
                    address_of(x2, slot_off(dest));
                    a.mov(x3, asmjit::imm(
                                  fn_address(&ir.slots[dest])));
                    a.mov(x4, asmjit::imm(op));
                    a.mov(x5, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                } else {
                    frame_load(x0, slot_off(left));
                    frame_load(x1, slot_off(right));
                    address_of(x2, slot_off(dest));
                    a.mov(x3, asmjit::imm(
                                  fn_address(&ir.slots[dest])));
                    a.mov(x4, asmjit::imm(op));
                    a.mov(x5, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            case ski::bc::Op::BinarySlotConst: {
                const uint32_t dest = ins.a;
                const char op = slot_op_char(ins.flags);
                const ski::bc::Constant &constant = ir.consts[ins.b];
                const value_t *constant_value = constant.value.get();
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                const bool int_fast =
                    dest < ir.slots.size() &&
                    slot_accepts_int_fast_path(dest) &&
                    (op == '+' || op == '-') && constant_value &&
                    constant_value->type == T_int;
                if (int_fast) {
                    const long long rhs =
                        ((const int_value_t *)constant_value)->value;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label same_result = a.new_label();
                    const asmjit::Label done = a.new_label();
                    frame_load(x9, slot_off(dest));
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    if (rhs != 0) {
                        a.mov(x13, asmjit::imm(rhs));
                        if (op == '+')
                            a.adds(x14, x12, x13);
                        else
                            a.subs(x14, x12, x13);
                        a.b(CondCode::kVS, slow);
                    } else {
                        a.mov(x14, x12);
                    }
                    frame_store(-kStatusOff, x14);
                    const asmjit::Label old_interned = a.new_label();
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, interned))));
                    a.cbnz(w10, old_interned);
                    a.str(x14, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, value))));
                    if (discard_result) {
                        clear_slot(depth);
                        a.b(done);
                    } else {
                        a.mov(x0, x14);
                        call_addr(fn_address(&ski_jit_int));
                        value_store(depth, x0);
                        a.b(done);
                    }
                    a.bind(old_interned);
                    a.mov(x0, x14);
                    call_addr(fn_address(&ski_jit_int));
                    frame_store(slot_off(dest), x0);
                    if (discard_result) {
                        clear_slot(depth);
                        a.b(done);
                    } else {
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                   offsetof(int_value_t,
                                                            interned))));
                        a.cbnz(w10, same_result);
                        frame_load(x0, -kStatusOff);
                        call_addr(fn_address(&ski_jit_int));
                        a.bind(same_result);
                        value_store(depth, x0);
                        a.b(done);
                    }
                    a.bind(slow);
                    frame_load(x0, slot_off(dest));
                    a.mov(x1, asmjit::imm(fn_address(
                                  ir.consts[ins.b].value.get())));
                    address_of(x2, slot_off(dest));
                    a.mov(x3, asmjit::imm(
                                  fn_address(&ir.slots[dest])));
                    a.mov(x4, asmjit::imm(op));
                    a.mov(x5, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary_const));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                        a.bind(done);
                    } else {
                        a.bind(done);
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                } else {
                    frame_load(x0, slot_off(dest));
                    a.mov(x1, asmjit::imm(fn_address(
                                  ir.consts[ins.b].value.get())));
                    address_of(x2, slot_off(dest));
                    a.mov(x3, asmjit::imm(
                                  fn_address(&ir.slots[dest])));
                    a.mov(x4, asmjit::imm(op));
                    a.mov(x5, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(&ski_jit_slot_binary_const));
                    if (discard_result) {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                        clear_slot(depth);
                    } else {
                        value_store(depth, x0);
                        check_abort(x0);
                    }
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_5 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::NewList: {
                const int count = static_cast<int>(ins.b);
                const int first = depth - count;
                address_of(x0, stack_off(first));
                a.mov(x1, asmjit::imm(count));
                a.mov(x2, asmjit::imm(
                              static_cast<uint32_t>(ins.flags & 1)));
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_new_list));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                value_store(first, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::NewDict: {
                const int count = static_cast<int>(ins.b);
                const int first = depth - count * 2;
                address_of(x0, stack_off(first));
                a.mov(x1, asmjit::imm(count));
                a.mov(x2, asmjit::imm(loc.line));
                a.mov(x3, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_new_dict));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                value_store(first, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::NewStruct:
            case ski::bc::Op::NewEnum: {
                const ski::bc::ConstructDesc &desc =
                    ir.constructs[ins.b];
                const int count = static_cast<int>(desc.fields.size());
                const int first = depth - count;
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                address_of(x1, stack_off(first));
                if (static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::NewEnum)
                    call_addr(fn_address(&ski_jit_new_enum));
                else
                    call_addr(fn_address(&ski_jit_new_struct));
                for (int i = first; i < depth; ++i)
                    clear_slot(i);
                value_store(first, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::GetIndex:
            case ski::bc::Op::GetField: {
                const int container_depth = depth - 2;
                const int index_depth = depth - 1;
                value_load(x0, container_depth);
                value_load(x1, index_depth);
                a.mov(x2, asmjit::imm(
                              static_cast<int>(ins.op) ==
                                      static_cast<int>(
                                          ski::bc::Op::GetField)
                                  ? 1
                                  : 0));
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_index));
                clear_slot(container_depth);
                clear_slot(index_depth);
                value_store(container_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::GetFieldName: {
                const int value_depth = depth - 1;
                const std::string &name = ir.consts[ins.b].name;
                value_load(x0, value_depth);
                a.mov(x1, asmjit::imm(fn_address(name.c_str())));
                if (ins.b < ir.member_ic.size()) {
                    a.mov(x2, asmjit::imm(fn_address(
                                  &ir.member_ic[ins.b])));
                } else {
                    a.mov(x2, xzr);
                }
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_field_cached));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::GetFieldOrEnum: {
                const ski::bc::FieldOrEnumDesc &desc =
                    ir.field_or_enum[ins.b];
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                a.mov(x1, asmjit::imm(loc.line));
                a.mov(x2, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_field_or_enum));
                value_store(depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::GetIndexBaseCached: {
                const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
                const bool const_key = desc.const_key != UINT32_MAX;
                const int key_depth = depth - 1;
                const int result_depth = const_key ? depth : key_depth;
                const bool inline_field =
                    const_key && desc.fields.size() == 1 &&
                    desc.fields[0] &&
                    (desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                     desc.base_kind == ski::bc::IndexBaseKind::Param) &&
                    desc.read_cache < ir.index_read_ic.size();
                if (inline_field) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const ski::bc::IndexReadCacheEntry &cache =
                        ir.index_read_ic[desc.read_cache];
                    address_of(x9,
                               desc.base_kind ==
                                       ski::bc::IndexBaseKind::Slot
                                   ? slot_off(desc.base_index)
                                   : param_off(desc.base_index));
                    a.ldr(x10, ptr(x9, 0));
                    a.cbz(x10, slow);
                    a.ldr(w11, ptr(x10, 0));
                    a.cmp(w11, asmjit::imm(T_struct));
                    a.b(CondCode::kNE, slow);
                    a.mov(x9, asmjit::imm(fn_address(&cache)));
                    a.ldr(x11, ptr(x10, static_cast<int>(
                                              offsetof(struct_value_t, def))));
                    a.ldr(x12, ptr(x9, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              field_owner))));
                    a.cmp(x11, x12);
                    a.b(CondCode::kNE, slow);
                    a.ldrb(w11, ptr(x10, static_cast<int>(
                                               offsetof(struct_value_t,
                                                        readonly))));
                    a.cbnz(w11, slow);
                    a.ldr(x13, ptr(x10, static_cast<int>(offsetof(
                                               struct_value_t,
                                               payload_raw))));
                    a.cbz(x13, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              field_payload))));
                    a.cmp(x13, x11);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x13, static_cast<int>(
                                              offsetof(struct_payload, id))));
                    a.ldr(x12, ptr(x9, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              field_payload_id))));
                    a.cmp(x11, x12);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              field_slot))));
                    a.cbz(x11, slow);
                    a.ldr(x11, ptr(x11, 0));
                    a.cbz(x11, slow);
                    a.ldr(w12, ptr(x11, 0));
                    a.cmp(w12, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldrb(w12, ptr(x11, static_cast<int>(
                                              offsetof(int_value_t,
                                                       interned))));
                    a.mov(x0, x11);
                    a.cbnz(w12, hit);
                    call_addr(fn_address(&ski_jit_dup));
                    check_abort(x0);
                    a.b(hit);

                    a.bind(slow);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    address_of(x1,
                               desc.base_kind ==
                                       ski::bc::IndexBaseKind::Slot
                                   ? slot_off(desc.base_index)
                                   : param_off(desc.base_index));
                    a.mov(x2, asmjit::imm(fn_address(
                                  ir.consts[desc.const_key].value.get())));
                    a.mov(x3, asmjit::imm(fn_address(&cache)));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(
                        &ski_jit_get_index_base_cached));
                    check_abort(x0);
                    a.bind(hit);
                    value_store(result_depth, x0);
                    break;
                }
                const bool inline_dict =
                    const_key && desc.fields.size() == 1 &&
                    !desc.fields[0] &&
                    (desc.base_kind == ski::bc::IndexBaseKind::Slot ||
                     desc.base_kind == ski::bc::IndexBaseKind::Param ||
                     desc.base_kind == ski::bc::IndexBaseKind::Global) &&
                    desc.read_cache < ir.index_read_ic.size() &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value;
                if (inline_dict) {
                    const bool inline_list =
                        ir.consts[desc.const_key].value->type == T_int;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label hit = a.new_label();
                    const asmjit::Label interned = a.new_label();
                    const asmjit::Label list_path = a.new_label();
                    const ski::bc::IndexReadCacheEntry &cache =
                        ir.index_read_ic[desc.read_cache];
                    const uint64_t cache_addr = fn_address(&cache);
                    if (desc.base_kind ==
                        ski::bc::IndexBaseKind::Global) {
                        frame_load(x12, -kTsOff);
                        a.ldr(x12, ptr(x12, static_cast<int>(offsetof(
                                                  ski::jit::thread_state,
                                                  ctx))));
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x13, ptr(x12, static_cast<int>(
                                                  offsetof(eval_context,
                                                           scopes) +
                                                  offsetof(scope_context,
                                                           global_scope_raw))));
                        a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  global_owner))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x12, static_cast<int>(
                                                  offsetof(eval_context,
                                                           scopes) +
                                                  offsetof(scope_context,
                                                           global_generation))));
                        a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  global_generation))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  global_symbol))));
                        a.cbz(x13, slow);
                        a.ldrb(w14, ptr(x13, static_cast<int>(offsetof(
                                                  struct symbol,
                                                  is_uninitialized))));
                        a.cbnz(w14, slow);
                        a.ldr(x9, ptr(x13, static_cast<int>(offsetof(
                                                  struct symbol, val))));
                        a.cbz(x9, slow);
                    } else {
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        frame_load(x9, base_off);
                        a.cbz(x9, slow);
                    }
                    if (inline_list) {
                        a.ldr(w13, ptr(x9, 0));
                        a.cmp(w13, asmjit::imm(T_list));
                        a.b(CondCode::kEQ, list_path);
                    }
                    a.ldr(w13, ptr(x9, 0));
                    a.cmp(w13, asmjit::imm(T_dict));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x10, ptr(x9, static_cast<int>(offsetof(
                                              struct dict_value_t,
                                              payload_raw))));
                    a.cbz(x10, slow);
                    a.mov(x11, asmjit::imm(cache_addr));
                    a.ldr(x13, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              dict_payload))));
                    a.cmp(x10, x13);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x13, ptr(x10, static_cast<int>(offsetof(
                                              struct dict_payload, id))));
                    a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              dict_payload_id))));
                    a.cmp(x13, x14);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x13, ptr(x10, static_cast<int>(
                                              offsetof(struct dict_payload,
                                                       items) +
                                              offsetof(dict_item_list,
                                                       version))));
                    a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              dict_version))));
                    a.cmp(x13, x14);
                    a.b(CondCode::kNE, slow);
                    a.ldr(x13, ptr(x11, static_cast<int>(offsetof(
                                              ski::bc::IndexReadCacheEntry,
                                              dict_slot))));
                    a.cbz(x13, slow);
                    a.ldr(x12, ptr(x13, 0));
                    a.cbz(x12, slow);
                    a.ldr(w13, ptr(x12, 0));
                    a.cmp(w13, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldrb(w13, ptr(x12, static_cast<int>(offsetof(
                                              int_value_t, interned))));
                    a.cbnz(w13, interned);
                    a.mov(x0, x12);
                    call_addr(fn_address(&ski_jit_dup));
                    check_abort(x0);
                    a.b(hit);
                    a.bind(interned);
                    a.mov(x0, x12);
                    a.b(hit);
                    if (inline_list) {
                        a.bind(list_path);
                        a.ldr(x10, ptr(x9, static_cast<int>(offsetof(
                                                  struct list_value_t,
                                                  payload_raw))));
                        a.cbz(x10, slow);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x13, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  list_payload))));
                        a.cmp(x10, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x10, static_cast<int>(offsetof(
                                                  struct list_payload,
                                                  id))));
                        a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  list_payload_id))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x10, static_cast<int>(
                                                  offsetof(
                                                      struct list_payload,
                                                      items) +
                                                  offsetof(list_item_list,
                                                           version))));
                        a.ldr(x14, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  list_version))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x11, static_cast<int>(offsetof(
                                                  ski::bc::IndexReadCacheEntry,
                                                  list_slot))));
                        a.cbz(x13, slow);
                        a.ldr(x12, ptr(x13, 0));
                        a.cbz(x12, slow);
                        a.ldr(w13, ptr(x12, 0));
                        a.cmp(w13, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w13, ptr(x12, static_cast<int>(offsetof(
                                                  int_value_t,
                                                  interned))));
                        a.cbnz(w13, interned);
                        a.mov(x0, x12);
                        call_addr(fn_address(&ski_jit_dup));
                        check_abort(x0);
                        a.b(hit);
                    }

                    a.bind(slow);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    if (desc.base_kind ==
                        ski::bc::IndexBaseKind::Global) {
                        a.mov(x1, xzr);
                    } else {
                        address_of(x1,
                                   desc.base_kind ==
                                           ski::bc::IndexBaseKind::Slot
                                       ? slot_off(desc.base_index)
                                       : param_off(desc.base_index));
                    }
                    a.mov(x2, asmjit::imm(fn_address(
                                  ir.consts[desc.const_key].value.get())));
                    a.mov(x3, asmjit::imm(cache_addr));
                    a.mov(x4, asmjit::imm(pack_loc(loc)));
                    call_addr(fn_address(
                        &ski_jit_get_index_base_cached));
                    check_abort(x0);
                    a.bind(hit);
                    value_store(result_depth, x0);
                    break;
                }
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        address_of(x1, slot_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        address_of(x1, param_off(desc.base_index));
                        break;
                    default:
                        a.mov(x1, xzr);
                        break;
                }
                if (const_key)
                    a.mov(x2, asmjit::imm(fn_address(
                                  ir.consts[desc.const_key].value.get())));
                else
                    value_load(x2, key_depth);
                if (desc.read_cache < ir.index_read_ic.size())
                    a.mov(x3, asmjit::imm(fn_address(
                                  &ir.index_read_ic[desc.read_cache])));
                else
                    a.mov(x3, xzr);
                a.mov(x4, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_get_index_base_cached));
                if (!const_key)
                    clear_slot(key_depth);
                value_store(result_depth, x0);
                check_abort(x0);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_6 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::GetIndexCached: {
                const int container_depth = depth - 2;
                const int index_depth = depth - 1;
                value_load(x0, container_depth);
                value_load(x1, index_depth);
                a.mov(x2, asmjit::imm(
                              fn_address(&ir.index_read_ic[ins.b])));
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_get_index_cached));
                clear_slot(container_depth);
                clear_slot(index_depth);
                value_store(container_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::AssignIndex:
            case ski::bc::Op::CompoundIndex:
            case ski::bc::Op::IncDecIndex: {
                const ski::bc::IndexDesc &desc = ir.index_ops[ins.b];
                const bool assign =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::AssignIndex;
                const bool discard_result =
                    pc < discard_results.size() && discard_results[pc];
                if (assign && desc.const_key != UINT32_MAX) {
                    const int value_depth = depth - 1;
                    const char *const_key_name =
                        desc.const_key < ir.consts.size() &&
                                ir.consts[desc.const_key].value &&
                                ir.consts[desc.const_key].value->type ==
                                    T_string
                            ? ((const struct string_value_t *)
                                   ir.consts[desc.const_key].value.get())
                                  ->value
                            : nullptr;
                    const uint64_t write_loc =
                        pack_write_loc(ir, desc, loc);
                    const bool inline_struct_write =
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param) &&
                        const_key_name && const_key_name[0] != '_' &&
                        (write_loc &
                         ski::jit::internal::
                             kJitWriteLocationConstBit) == 0;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label result = a.new_label();
                    if (inline_struct_write) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        const asmjit::Label old_ok = a.new_label();
                        frame_load(x0, base_off);
                        a.cbz(x0, slow);
                        value_load(x2, value_depth);
                        a.cbz(x2, slow);
                        a.ldr(w10, ptr(x0, 0));
                        a.cmp(w10, asmjit::imm(T_struct));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w10, ptr(x0, static_cast<int>(
                                                  offsetof(
                                                      struct struct_value_t,
                                                      readonly))));
                        a.cbnz(w10, slow);
                        a.mov(x9, asmjit::imm(fn_address(&cache)));
                        a.ldr(x10, ptr(x0, static_cast<int>(offsetof(
                                                  struct struct_value_t,
                                                  def))));
                        a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_owner))));
                        a.cmp(x10, x11);
                        a.b(CondCode::kNE, slow);
                        a.ldr(w10, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_variant))));
                        a.cmn(w10, asmjit::imm(1));
                        a.b(CondCode::kNE, slow);
                        a.ldr(w10, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field))));
                        a.cmp(w10, asmjit::imm(0));
                        a.b(CondCode::kLT, slow);
                        a.ldrb(w10, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_fast))));
                        a.cmp(w10, asmjit::imm(1));
                        a.b(CondCode::kNE, slow);
                        a.ldr(w10, ptr(x2, 0));
                        a.cmp(w10, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        a.ldr(x10, ptr(x0, static_cast<int>(offsetof(
                                                  struct struct_value_t,
                                                  payload_raw))));
                        a.cbz(x10, slow);
                        a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_payload))));
                        a.cmp(x10, x11);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                                  struct_payload, id))));
                        a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_payload_id))));
                        a.cmp(x12, x11);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x11, ptr(x9, static_cast<int>(offsetof(
                                                  ski::bc::IndexWriteCacheEntry,
                                                  field_slot))));
                        a.cbz(x11, slow);
                        a.ldr(x11, ptr(x11, 0));
                        a.cbz(x11, old_ok);
                        a.ldr(w12, ptr(x11, 0));
                        a.cmp(w12, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        a.bind(old_ok);
                        a.mov(x1, x9);
                        a.mov(x3, asmjit::imm(write_loc));
                        call_addr(
                            discard_result
                                ? fn_address(
                                      &ski_jit_assign_struct_field_cached_consumed)
                                : fn_address(
                                      &ski_jit_assign_struct_field_cached));
                        a.b(result);
                    } else if (
                        discard_result &&
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && !desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Global) &&
                        (write_loc &
                         ski::jit::internal::
                             kJitWriteLocationConstBit) == 0) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr = fn_address(&cache);
                        const asmjit::Label store_done =
                            a.new_label();
                        const asmjit::Label free_old = a.new_label();
                        const asmjit::Label list_path =
                            a.new_label();
                        const asmjit::Label list_store_done =
                            a.new_label();
                        const asmjit::Label list_free_old =
                            a.new_label();
                        const bool key_is_int =
                            desc.const_key < ir.consts.size() &&
                            ir.consts[desc.const_key].value &&
                            ir.consts[desc.const_key].value->type ==
                                T_int;
                        value_load(x2, value_depth);
                        a.cbz(x2, slow);
                        a.ldr(w13, ptr(x2, 0));
                        a.cmp(w13, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        if (desc.base_kind ==
                            ski::bc::IndexBaseKind::Global) {
                            frame_load(x12, -kTsOff);
                            a.ldr(x12, ptr(x12, static_cast<int>(
                                                      offsetof(
                                                          ski::jit::thread_state,
                                                          ctx))));
                            a.mov(x11, asmjit::imm(cache_addr));
                            a.ldr(x13, ptr(x12, static_cast<int>(
                                                      offsetof(
                                                          eval_context,
                                                          scopes) +
                                                      offsetof(
                                                          scope_context,
                                                          global_scope_raw))));
                            a.ldr(x14, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          global_owner))));
                            a.cmp(x13, x14);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x13, ptr(x12, static_cast<int>(
                                                      offsetof(
                                                          eval_context,
                                                          scopes) +
                                                      offsetof(
                                                          scope_context,
                                                          global_generation))));
                            a.ldr(x14, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          global_generation))));
                            a.cmp(x13, x14);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          global_symbol))));
                            a.cbz(x13, slow);
                            a.ldrb(w14, ptr(x13, static_cast<int>(
                                                      offsetof(
                                                          struct symbol,
                                                          is_uninitialized))));
                            a.cbnz(w14, slow);
                            a.ldrb(w14, ptr(x13, static_cast<int>(
                                                      offsetof(
                                                          struct symbol,
                                                          is_const))));
                            a.cbnz(w14, slow);
                            a.ldr(x9, ptr(x13, static_cast<int>(
                                                      offsetof(
                                                          struct symbol,
                                                          val))));
                            a.cbz(x9, slow);
                        } else {
                            const int base_off =
                                desc.base_kind ==
                                        ski::bc::IndexBaseKind::Slot
                                    ? slot_off(desc.base_index)
                                    : param_off(desc.base_index);
                            frame_load(x9, base_off);
                            a.cbz(x9, slow);
                        }
                        if (key_is_int) {
                            a.ldr(w13, ptr(x9, 0));
                            a.cmp(w13, asmjit::imm(T_list));
                            a.b(CondCode::kEQ, list_path);
                        }
                        a.ldr(w13, ptr(x9, 0));
                        a.cmp(w13, asmjit::imm(T_dict));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w13, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      struct dict_value_t,
                                                      readonly))));
                        a.cbnz(w13, slow);
                        a.ldr(x10, ptr(x9, static_cast<int>(
                                                  offsetof(
                                                      struct dict_value_t,
                                                      payload_raw))));
                        a.cbz(x10, slow);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      dict_payload))));
                        a.cmp(x10, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x10, static_cast<int>(
                                                  offsetof(
                                                      struct dict_payload,
                                                      id))));
                        a.ldr(x14, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      dict_payload_id))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x10, static_cast<int>(
                                                  offsetof(
                                                      struct dict_payload,
                                                      items) +
                                                  offsetof(
                                                      dict_item_list,
                                                      version))));
                        a.ldr(x14, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      dict_version))));
                        a.cmp(x13, x14);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      dict_slot))));
                        a.cbz(x13, slow);
                        a.ldr(x12, ptr(x13, 0));
                        a.cbz(x12, store_done);
                        a.cmp(x12, x2);
                        a.b(CondCode::kEQ, store_done);
                        a.ldr(w14, ptr(x12, 0));
                        a.cmp(w14, asmjit::imm(T_int));
                        a.b(CondCode::kNE, free_old);
                        a.ldrb(w14, ptr(x12, static_cast<int>(
                                                  offsetof(
                                                      int_value_t,
                                                      interned))));
                        a.cbnz(w14, store_done);
                        a.bind(free_old);
                        a.mov(x0, x12);
                        call_addr(fn_address(&ski_jit_free));
                        value_load(x2, value_depth);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      dict_slot))));
                        a.bind(store_done);
                        a.str(x2, ptr(x13, 0));
                        a.mov(x0, asmjit::imm(1));
                        a.b(result);
                        if (key_is_int) {
                            a.bind(list_path);
                            a.ldrb(w13, ptr(x9, static_cast<int>(
                                                      offsetof(
                                                          struct list_value_t,
                                                          readonly))));
                            a.cbnz(w13, slow);
                            a.ldr(x10, ptr(x9, static_cast<int>(
                                                      offsetof(
                                                          struct list_value_t,
                                                          payload_raw))));
                            a.cbz(x10, slow);
                            a.mov(x11, asmjit::imm(cache_addr));
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          list_payload))));
                            a.cmp(x10, x13);
                            a.b(CondCode::kNE, slow);
                            a.ldrb(w13, ptr(x10, static_cast<int>(
                                                      offsetof(
                                                          struct list_payload,
                                                          frozen))));
                            a.cbnz(w13, slow);
                            a.ldr(x13, ptr(x10, static_cast<int>(
                                                      offsetof(
                                                          struct list_payload,
                                                          id))));
                            a.ldr(x14, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          list_payload_id))));
                            a.cmp(x13, x14);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x13, ptr(x10, static_cast<int>(
                                                      offsetof(
                                                          struct list_payload,
                                                          items) +
                                                      offsetof(
                                                          list_item_list,
                                                          version))));
                            a.ldr(x14, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          list_version))));
                            a.cmp(x13, x14);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          list_slot))));
                            a.cbz(x13, slow);
                            a.ldr(x12, ptr(x13, 0));
                            a.cbz(x12, list_store_done);
                            a.cmp(x12, x2);
                            a.b(CondCode::kEQ, list_store_done);
                            a.ldr(w14, ptr(x12, 0));
                            a.cmp(w14, asmjit::imm(T_int));
                            a.b(CondCode::kNE, list_free_old);
                            a.ldrb(w14, ptr(x12, static_cast<int>(
                                                      offsetof(
                                                          int_value_t,
                                                          interned))));
                            a.cbnz(w14, list_store_done);
                            a.bind(list_free_old);
                            a.mov(x0, x12);
                            call_addr(fn_address(&ski_jit_free));
                            value_load(x2, value_depth);
                            a.mov(x11, asmjit::imm(cache_addr));
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                      offsetof(
                                                          ski::bc::IndexWriteCacheEntry,
                                                          list_slot))));
                            a.bind(list_store_done);
                            a.str(x2, ptr(x13, 0));
                            a.mov(x0, asmjit::imm(1));
                            a.b(result);
                        }
                    }
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    a.mov(x1, asmjit::imm(
                                  ir.consts[desc.const_key].value.get()));
                    value_load(x2, value_depth);
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            address_of(x9, slot_off(desc.base_index));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            address_of(x9, param_off(desc.base_index));
                            break;
                        default:
                            a.mov(x9, xzr);
                            break;
                    }
                    a.mov(x3, x9);
                    if (ins.b < ir.index_write_ic.size())
                        a.mov(x4, asmjit::imm(fn_address(
                                      &ir.index_write_ic[ins.b])));
                    else
                        a.mov(x4, xzr);
                    a.mov(x5, asmjit::imm(write_loc));
                    const bool exact_const =
                        assign &&
                        (ins.flags & ski::bc::kInstrFlagStoreExact) != 0;
                    call_addr(discard_result
                                  ? fn_address(
                                        exact_const
                                            ? &ski_jit_assign_index_const_consumed_exact
                                            : &ski_jit_assign_index_const_consumed)
                                  : fn_address(
                                        exact_const
                                            ? &ski_jit_assign_index_const_exact
                                            : &ski_jit_assign_index_const));
                    a.bind(result);
                    clear_slot(value_depth);
                    if (discard_result) {
                        check_abort(x0);
                    } else {
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                    skip_next_pc = discard_results[pc];
                    break;
                }
                if (desc.const_key != UINT32_MAX) {
                    const bool compound =
                        static_cast<ski::bc::Op>(ins.op) ==
                        ski::bc::Op::CompoundIndex;
                    const int value_depth =
                        compound ? depth - 1 : depth;
                    const uint64_t write_loc =
                        pack_write_loc(ir, desc, loc);
                    const bool base_is_const =
                        (write_loc &
                         ski::jit::internal::kJitWriteLocationConstBit) != 0;
                    const uint16_t meta_flags =
                        compound
                            ? static_cast<uint16_t>(
                                  (ins.flags & 0x7fu) |
                                  (discard_result ? 0u : 0x80u) |
                                  (base_is_const ? 0x100u : 0u))
                            : static_cast<uint16_t>(
                                  ((ins.flags & 1) ? 1u : 0u) |
                                  (ins.a ? 2u : 0u) |
                                  (discard_result ? 0u : 4u) |
                                  (base_is_const ? 8u : 0u));
                    const uint64_t meta =
                        ski::jit::internal::pack_index_meta_loc(
                            loc.line, loc.column, meta_flags);
                    const uint64_t read_loc =
                        desc.has_read_loc ? pack_loc(desc.read_loc) : 0;
                    const value_t *key_ptr =
                        desc.const_key < ir.consts.size() &&
                                ir.consts[desc.const_key].value
                            ? ir.consts[desc.const_key].value.get()
                            : nullptr;
                    const char *key_name =
                        key_ptr && key_ptr->type == T_string
                            ? ((const struct string_value_t *)key_ptr)->value
                            : nullptr;
                    const bool inline_field =
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param) &&
                        key_name && key_name[0] != '_' &&
                        (!compound || (ins.flags & 0x7f) != 'P') &&
                        !base_is_const;
                    const bool inline_index_compound =
                        compound && discard_result &&
                        ins.b < ir.index_write_ic.size() &&
                        desc.fields.size() == 1 && !desc.fields[0] &&
                        (desc.slices.empty() || !desc.slices[0]) &&
                        (desc.base_kind ==
                             ski::bc::IndexBaseKind::Slot ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Param ||
                         desc.base_kind ==
                             ski::bc::IndexBaseKind::Global) &&
                        ((ins.flags & 0x7fu) == '+' ||
                         (ins.flags & 0x7fu) == '-') &&
                        !base_is_const;
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label result = a.new_label();
                    if (inline_field) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const int base_off =
                            desc.base_kind ==
                                    ski::bc::IndexBaseKind::Slot
                                ? slot_off(desc.base_index)
                                : param_off(desc.base_index);
                        if (compound) {
                            value_load(x2, value_depth);
                            a.cbz(x2, slow);
                            a.ldr(w3, ptr(x2, 0));
                            a.cmp(w3, asmjit::imm(T_int));
                            a.b(CondCode::kNE, slow);
                        }
                        frame_load(x0, base_off);
                        a.cbz(x0, slow);
                        a.ldr(w3, ptr(x0, 0));
                        a.cmp(w3, asmjit::imm(T_struct));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w3, ptr(x0, static_cast<int>(
                                                  offsetof(
                                                      struct struct_value_t,
                                                      readonly))));
                        a.cbnz(w3, slow);
                        a.ldr(x10, ptr(x0, static_cast<int>(
                                                  offsetof(
                                                      struct struct_value_t,
                                                      payload_raw))));
                        a.cbz(x10, slow);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x12, ptr(x0, static_cast<int>(
                                                  offsetof(
                                                      struct struct_value_t,
                                                      def))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_owner))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(w12, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_variant))));
                        a.cmn(w12, asmjit::imm(1));
                        a.b(CondCode::kNE, slow);
                        a.ldr(w12, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field))));
                        a.cmp(w12, asmjit::imm(0));
                        a.b(CondCode::kLT, slow);
                        a.ldrb(w12, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_fast))));
                        a.cmp(w12, asmjit::imm(1));
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_payload))));
                        a.cmp(x10, x12);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(
                                                  offsetof(
                                                      struct_payload, id))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_payload_id))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                  offsetof(
                                                      ski::bc::IndexWriteCacheEntry,
                                                      field_slot))));
                        a.cbz(x12, slow);
                        a.ldr(x13, ptr(x12, 0));
                        a.cbz(x13, slow);
                        a.ldr(w14, ptr(x13, 0));
                        a.cmp(w14, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        if (compound) {
                            a.mov(x1, asmjit::imm(cache_addr));
                            a.mov(x3, asmjit::imm(meta));
                            a.mov(x4, asmjit::imm(read_loc));
                            call_addr(fn_address(
                                &ski_jit_compound_struct_field_cached));
                        } else {
                            a.mov(x1, asmjit::imm(cache_addr));
                            a.mov(x2, asmjit::imm(meta));
                            call_addr(fn_address(
                                &ski_jit_incdec_struct_field_cached));
                        }
                        a.b(result);
                    } else if (inline_index_compound) {
                        const ski::bc::IndexWriteCacheEntry &cache =
                            ir.index_write_ic[ins.b];
                        const uint64_t cache_addr =
                            fn_address(&cache);
                        const asmjit::Label done = a.new_label();
                        const asmjit::Label dict_path = a.new_label();
                        const asmjit::Label list_path = a.new_label();
                        const asmjit::Label mutated = a.new_label();
                        value_load(x2, value_depth);
                        a.cbz(x2, slow);
                        a.ldr(w3, ptr(x2, 0));
                        a.cmp(w3, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        if (desc.base_kind ==
                            ski::bc::IndexBaseKind::Global) {
                            frame_load(x0, -kTsOff);
                            a.ldr(x0, ptr(x0, static_cast<int>(
                                                    offsetof(
                                                        ski::jit::thread_state,
                                                        ctx))));
                            a.mov(x11, asmjit::imm(cache_addr));
                            a.ldr(x12, ptr(x0, static_cast<int>(
                                                    offsetof(
                                                        eval_context,
                                                        scopes) +
                                                    offsetof(
                                                        scope_context,
                                                        global_scope_raw))));
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                    offsetof(
                                                        ski::bc::IndexWriteCacheEntry,
                                                        global_owner))));
                            a.cmp(x12, x13);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x12, ptr(x0, static_cast<int>(
                                                    offsetof(
                                                        eval_context,
                                                        scopes) +
                                                    offsetof(
                                                        scope_context,
                                                        global_generation))));
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                    offsetof(
                                                        ski::bc::IndexWriteCacheEntry,
                                                        global_generation))));
                            a.cmp(x12, x13);
                            a.b(CondCode::kNE, slow);
                            a.ldr(x13, ptr(x11, static_cast<int>(
                                                    offsetof(
                                                        ski::bc::IndexWriteCacheEntry,
                                                        global_symbol))));
                            a.cbz(x13, slow);
                            a.ldrb(w14, ptr(x13, static_cast<int>(
                                                      offsetof(
                                                          struct symbol,
                                                          is_uninitialized))));
                            a.cbnz(w14, slow);
                            a.ldrb(w14, ptr(x13, static_cast<int>(
                                                      offsetof(
                                                          struct symbol,
                                                          is_const))));
                            a.cbnz(w14, slow);
                            a.ldr(x9, ptr(x13, static_cast<int>(
                                                    offsetof(
                                                        struct symbol,
                                                        val))));
                            a.cbz(x9, slow);
                        } else {
                            const int base_off =
                                desc.base_kind ==
                                        ski::bc::IndexBaseKind::Slot
                                    ? slot_off(desc.base_index)
                                    : param_off(desc.base_index);
                            frame_load(x9, base_off);
                            a.cbz(x9, slow);
                        }
                        a.ldr(w3, ptr(x9, 0));
                        a.cmp(w3, asmjit::imm(T_dict));
                        a.b(CondCode::kEQ, dict_path);
                        if (key_ptr && key_ptr->type == T_int) {
                            a.cmp(w3, asmjit::imm(T_list));
                            a.b(CondCode::kEQ, list_path);
                        }
                        a.b(slow);
                        a.bind(dict_path);
                        a.ldrb(w3, ptr(x9, static_cast<int>(
                                                offsetof(
                                                    struct dict_value_t,
                                                    readonly))));
                        a.cbnz(w3, slow);
                        a.ldr(x10, ptr(x9, static_cast<int>(
                                                offsetof(
                                                    struct dict_value_t,
                                                    payload_raw))));
                        a.cbz(x10, slow);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    dict_payload))));
                        a.cmp(x10, x12);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(
                                                offsetof(
                                                    struct dict_payload,
                                                    id))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    dict_payload_id))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(
                                                offsetof(
                                                    struct dict_payload,
                                                    items) +
                                                offsetof(
                                                    dict_item_list,
                                                    version))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    dict_version))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    dict_slot))));
                        a.cbz(x12, slow);
                        a.ldr(x13, ptr(x12, 0));
                        a.cbz(x13, slow);
                        a.ldr(w3, ptr(x13, 0));
                        a.cmp(w3, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w3, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    interned))));
                        a.cbnz(w3, slow);
                        a.ldr(x14, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    value))));
                        a.ldr(x15, ptr(x2, static_cast<int>(
                                               offsetof(
                                                   int_value_t,
                                                   value))));
                        if ((ins.flags & 0x7fu) == '+')
                            a.adds(x14, x14, x15);
                        else
                            a.subs(x14, x14, x15);
                        a.b(CondCode::kVS, slow);
                        a.str(x14, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    value))));
                        a.b(mutated);
                        a.bind(list_path);
                        a.ldrb(w3, ptr(x9, static_cast<int>(
                                                offsetof(
                                                    struct list_value_t,
                                                    readonly))));
                        a.cbnz(w3, slow);
                        a.ldr(x10, ptr(x9, static_cast<int>(
                                                offsetof(
                                                    struct list_value_t,
                                                    payload_raw))));
                        a.cbz(x10, slow);
                        a.mov(x11, asmjit::imm(cache_addr));
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    list_payload))));
                        a.cmp(x10, x12);
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w3, ptr(x10, static_cast<int>(
                                                offsetof(
                                                    struct list_payload,
                                                    frozen))));
                        a.cbnz(w3, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(
                                                offsetof(
                                                    struct list_payload,
                                                    id))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    list_payload_id))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x10, static_cast<int>(
                                                offsetof(
                                                    struct list_payload,
                                                    items) +
                                                offsetof(
                                                    list_item_list,
                                                    version))));
                        a.ldr(x13, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    list_version))));
                        a.cmp(x12, x13);
                        a.b(CondCode::kNE, slow);
                        a.ldr(x12, ptr(x11, static_cast<int>(
                                                offsetof(
                                                    ski::bc::IndexWriteCacheEntry,
                                                    list_slot))));
                        a.cbz(x12, slow);
                        a.ldr(x13, ptr(x12, 0));
                        a.cbz(x13, slow);
                        a.ldr(w3, ptr(x13, 0));
                        a.cmp(w3, asmjit::imm(T_int));
                        a.b(CondCode::kNE, slow);
                        a.ldrb(w3, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    interned))));
                        a.cbnz(w3, slow);
                        a.ldr(x14, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    value))));
                        a.ldr(x15, ptr(x2, static_cast<int>(
                                               offsetof(
                                                   int_value_t,
                                                   value))));
                        if ((ins.flags & 0x7fu) == '+')
                            a.adds(x14, x14, x15);
                        else
                            a.subs(x14, x14, x15);
                        a.b(CondCode::kVS, slow);
                        a.str(x14, ptr(x13, static_cast<int>(
                                                offsetof(
                                                    int_value_t,
                                                    value))));
                        a.bind(mutated);
                        a.cmp(x13, x2);
                        a.b(CondCode::kEQ, done);
                        a.ldrb(w3, ptr(x2, static_cast<int>(
                                               offsetof(
                                                   int_value_t,
                                                   interned))));
                        a.cbnz(w3, done);
                        a.mov(x0, x2);
                        call_addr(fn_address(&ski_jit_free));
                        a.bind(done);
                        a.mov(x0, asmjit::imm(1));
                        a.b(result);
                    }
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    a.mov(x1, asmjit::imm(fn_address(key_ptr)));
                    if (compound) {
                        value_load(x2, value_depth);
                        switch (desc.base_kind) {
                            case ski::bc::IndexBaseKind::Slot:
                                address_of(x3, slot_off(desc.base_index));
                                break;
                            case ski::bc::IndexBaseKind::Param:
                                address_of(x3, param_off(desc.base_index));
                                break;
                            case ski::bc::IndexBaseKind::Upvalue:
                                frame_load(x3, -kDefOff);
                                break;
                            default:
                                a.mov(x3, xzr);
                                break;
                        }
                        if (ins.b < ir.index_write_ic.size())
                            a.mov(x4, asmjit::imm(fn_address(
                                          &ir.index_write_ic[ins.b])));
                        else
                            a.mov(x4, xzr);
                        a.mov(x5, asmjit::imm(meta));
                        call_addr(fn_address(
                            &ski_jit_compound_index_const_cached));
                    } else {
                        switch (desc.base_kind) {
                            case ski::bc::IndexBaseKind::Slot:
                                address_of(x2, slot_off(desc.base_index));
                                break;
                            case ski::bc::IndexBaseKind::Param:
                                address_of(x2, param_off(desc.base_index));
                                break;
                            case ski::bc::IndexBaseKind::Upvalue:
                                frame_load(x2, -kDefOff);
                                break;
                            default:
                                a.mov(x2, xzr);
                                break;
                        }
                        if (ins.b < ir.index_write_ic.size())
                            a.mov(x3, asmjit::imm(fn_address(
                                          &ir.index_write_ic[ins.b])));
                        else
                            a.mov(x3, xzr);
                        a.mov(x4, asmjit::imm(meta));
                        call_addr(fn_address(
                            &ski_jit_incdec_index_const_cached));
                    }
                    a.bind(result);
                    if (compound)
                        clear_slot(value_depth);
                    if (discard_result) {
                        check_abort(x0);
                    } else {
                        value_store(value_depth, x0);
                        check_abort(x0);
                    }
                    skip_next_pc = discard_results[pc];
                    break;
                }
                const int count = static_cast<int>(desc.fields.size());
                const bool compound =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::CompoundIndex;
                /* Assign/compound leave the result below the indices; incdec
                 * reuses the first index slot. */
                const int value_depth =
                    assign || compound ? depth - count - 1 : depth - count;
                const int indices_start = depth - count;
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                address_of(x1, stack_off(indices_start));
                if (assign) {
                    value_load(x2, value_depth);
                } else if (static_cast<ski::bc::Op>(ins.op) ==
                           ski::bc::Op::CompoundIndex) {
                    value_load(x2, value_depth);
                } else {
                    a.mov(x2, asmjit::imm(ins.a ? 1 : -1));
                }
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        address_of(x9, slot_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        address_of(x9, param_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        frame_load(x9, -kDefOff);
                        break;
                    default:
                        a.mov(x9, xzr);
                        break;
                }
                if (assign) {
                    const bool exact =
                        (ins.flags & ski::bc::kInstrFlagStoreExact) != 0;
                    a.mov(x3, x9);
                    a.mov(x4, asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(discard_result
                                  ? fn_address(
                                        exact
                                            ? &ski_jit_assign_index_consumed_exact
                                            : &ski_jit_assign_index_consumed)
                                  : fn_address(
                                        exact
                                            ? &ski_jit_assign_index_exact
                                            : &ski_jit_assign_index));
                } else if (static_cast<ski::bc::Op>(ins.op) ==
                           ski::bc::Op::CompoundIndex) {
                    a.mov(x3, x9);
                    a.mov(x4, asmjit::imm(ins.flags));
                    a.mov(x5, asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(&ski_jit_compound_index));
                } else {
                    a.mov(x3, asmjit::imm((ins.flags & 1) ? 1 : 0));
                    a.mov(x4, x9);
                    a.mov(x5, asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(&ski_jit_incdec_index));
                }
                for (int i = value_depth; i < depth; ++i)
                    clear_slot(i);
                if (discard_result) {
                    if (assign) {
                        check_abort(x0);
                    } else {
                        check_abort(x0);
                        call_addr(fn_address(&ski_jit_free));
                    }
                } else {
                    value_store(value_depth, x0);
                    check_abort(x0);
                }
                skip_next_pc = discard_results[pc];
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_7 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Neg:
            case ski::bc::Op::Not:
            case ski::bc::Op::BitNot: {
                const int value_depth = depth - 1;
                value_load(x0, value_depth);
                a.mov(x1, asmjit::imm(loc.line));
                a.mov(x2, asmjit::imm(loc.column));
                const ski::bc::Op unary =
                    static_cast<ski::bc::Op>(ins.op);
                const uint64_t address =
                    unary == ski::bc::Op::Neg
                        ? fn_address(&ski_jit_neg)
                        : unary == ski::bc::Op::Not
                              ? fn_address(&ski_jit_not)
                              : fn_address(&ski_jit_bitnot);
                call_addr(address);
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::Dup:
                value_load(x0, depth - 1);
                call_addr(fn_address(&ski_jit_dup));
                value_store(depth, x0);
                check_abort(x0);
                break;

            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe: {
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                int op = 4;
                switch (static_cast<ski::bc::Op>(ins.op)) {
                    case ski::bc::Op::CmpGt: op = 1; break;
                    case ski::bc::Op::CmpLt: op = 2; break;
                    case ski::bc::Op::CmpNe: op = 3; break;
                    case ski::bc::Op::CmpEq: op = 4; break;
                    case ski::bc::Op::CmpGe: op = 5; break;
                    case ski::bc::Op::CmpLe: op = 6; break;
                    default: break;
                }
                a.mov(x0, asmjit::imm(op));
                value_load(x1, left_depth);
                value_load(x2, right_depth);
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_compare_value));
                clear_slot(left_depth);
                clear_slot(right_depth);
                value_store(left_depth, x0);
                check_abort(x0);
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
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                const char op = slot_op_char(ins.op);
                const ski::bc::ScalarOpInfo *scalar_info =
                    ir.scalar_plan.eligible &&
                            pc < ir.scalar_plan.ops.size()
                        ? &ir.scalar_plan.ops[pc]
                        : nullptr;
                const int binary_arg =
                    scalar_info
                        ? ((int)op |
                           ((int)scalar_info->lhs_kind << 8) |
                           ((int)scalar_info->rhs_kind << 16) |
                           ((int)scalar_info->result_kind << 24))
                        : (int)op;
                const uint64_t binary_fn =
                    scalar_info ? fn_address(&ski_jit_scalar_binary)
                                : fn_address(&ski_jit_binary);
                const bool int_fast_path =
                    op == '+' || op == '-' || op == '*' || op == '&' ||
                    op == '|' || op == '^' || op == 's' || op == 'r' ||
                    op == 'z';
                if (int_fast_path) {
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label done = a.new_label();
                    value_load(x9, left_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    value_load(x11, right_depth);
                    a.cbz(x11, slow);
                    a.ldr(w10, ptr(x11, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    a.ldr(x13, ptr(x11, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    if (op == '+') {
                        a.adds(x14, x12, x13);
                        a.b(CondCode::kVS, slow);
                    } else if (op == '-') {
                        a.subs(x14, x12, x13);
                        a.b(CondCode::kVS, slow);
                    } else if (op == '*') {
                        a.mul(x14, x12, x13);
                        a.smulh(x15, x12, x13);
                        a.asr(x16, x14, asmjit::imm(63));
                        a.cmp(x15, x16);
                        a.b(CondCode::kNE, slow);
                    } else if (op == '&') {
                        a.and_(x14, x12, x13);
                    } else if (op == '|') {
                        a.orr(x14, x12, x13);
                    } else if (op == '^') {
                        a.eor(x14, x12, x13);
                    } else {
                        a.cmp(x13, asmjit::imm(64));
                        a.b(CondCode::kHS, slow);
                        if (op == 's')
                            a.lsl(x14, x12, x13);
                        else if (op == 'r')
                            a.asr(x14, x12, x13);
                        else
                            a.lsr(x14, x12, x13);
                    }
                    const asmjit::Label try_right = a.new_label();
                    const asmjit::Label left_ready = a.new_label();
                    const asmjit::Label alloc_new = a.new_label();
                    const asmjit::Label replace_done = a.new_label();
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t,
                                                        interned))));
                    a.cbnz(w10, try_right);
                    a.str(x14, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, value))));
                    a.cmp(x9, x11);
                    a.b(CondCode::kEQ, left_ready);
                    a.ldrb(w10, ptr(x11, static_cast<int>(
                                                offsetof(int_value_t,
                                                         interned))));
                    a.cbnz(w10, left_ready);
                    a.mov(x0, x11);
                    call_addr(fn_address(&ski_jit_free));
                    frame_load(x0, stack_off(left_depth));
                    a.b(replace_done);
                    a.bind(left_ready);
                    a.mov(x0, x9);
                    a.b(replace_done);
                    a.bind(try_right);
                    a.ldrb(w10, ptr(x11, static_cast<int>(
                                                offsetof(int_value_t,
                                                         interned))));
                    a.cbnz(w10, alloc_new);
                    a.str(x14, ptr(x11, static_cast<int>(
                                                offsetof(int_value_t,
                                                         value))));
                    a.mov(x0, x11);
                    a.b(replace_done);
                    a.bind(alloc_new);
                    a.mov(x0, x14);
                    call_addr(fn_address(&ski_jit_int));
                    a.bind(replace_done);
                    clear_slot(right_depth);
                    value_store(left_depth, x0);
                    check_abort(x0);
                    a.b(done);
                    a.bind(slow);
                    if (active_fused_global.valid) {
                        const asmjit::Label owned_ready =
                            a.new_label();
                        const int callee_depth =
                            active_fused_global.stack_depth;
                        value_load(x9, callee_depth);
                        a.cbnz(x9, owned_ready);
                        frame_load(x0, -kBorrowedCalleeOff);
                        call_addr(fn_address(&ski_jit_dup));
                        check_abort(x0);
                        value_store(callee_depth, x0);
                        a.bind(owned_ready);
                    }
                    value_load(x0, left_depth);
                    value_load(x1, right_depth);
                    a.mov(x2, asmjit::imm(binary_arg));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr(binary_fn);
                    clear_slot(right_depth);
                    value_store(left_depth, x0);
                    check_abort(x0);
                    a.bind(done);
                } else {
                    value_load(x0, left_depth);
                    value_load(x1, right_depth);
                    a.mov(x2, asmjit::imm(binary_arg));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr(binary_fn);
                    clear_slot(right_depth);
                    value_store(left_depth, x0);
                    check_abort(x0);
                }
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_8 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CmpJump: {
                const int left_depth = depth - 2;
                const int right_depth = depth - 1;
                const int op = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                const bool int_fast_path = op >= 1 && op <= 6;
                if (int_fast_path) {
                    CondCode cond = CondCode::kNE;
                    switch (op) {
                        case 1: cond = CondCode::kGT; break;
                        case 2: cond = CondCode::kLT; break;
                        case 3: cond = CondCode::kNE; break;
                        case 4: cond = CondCode::kEQ; break;
                        case 5: cond = CondCode::kGE; break;
                        case 6: cond = CondCode::kLE; break;
                        default: break;
                    }
                    const asmjit::Label slow = a.new_label();
                    const asmjit::Label left_freed = a.new_label();
                    const asmjit::Label right_freed = a.new_label();
                    const asmjit::Label done = a.new_label();
                    value_load(x9, left_depth);
                    a.cbz(x9, slow);
                    a.ldr(w10, ptr(x9, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    value_load(x11, right_depth);
                    a.cbz(x11, slow);
                    a.ldr(w10, ptr(x11, 0));
                    a.cmp(w10, asmjit::imm(T_int));
                    a.b(CondCode::kNE, slow);
                    a.ldr(x12, ptr(x9, static_cast<int>(
                                             offsetof(int_value_t, value))));
                    a.ldr(x13, ptr(x11, static_cast<int>(
                                              offsetof(int_value_t, value))));
                    a.cmp(x12, x13);
                    a.cset(w14, cond);
                    frame_store(-kStatusOff, x14);
                    frame_load(x9, stack_off(left_depth));
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, interned))));
                    a.cbnz(w10, left_freed);
                    a.mov(x0, x9);
                    call_addr(fn_address(&ski_jit_free));
                    a.bind(left_freed);
                    clear_slot(left_depth);
                    frame_load(x9, stack_off(right_depth));
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                               offsetof(int_value_t, interned))));
                    a.cbnz(w10, right_freed);
                    a.mov(x0, x9);
                    call_addr(fn_address(&ski_jit_free));
                    a.bind(right_freed);
                    clear_slot(right_depth);
                    frame_load(x9, -kStatusOff);
                    if (jump_true)
                        a.cbnz(w9, target_label(ins.b));
                    else
                        a.cbz(w9, target_label(ins.b));
                    a.b(done);
                    a.bind(slow);
                    a.mov(x0, asmjit::imm(op));
                    value_load(x1, left_depth);
                    value_load(x2, right_depth);
                    a.sub(x3, x29, kStatusOff);
                    a.mov(x4, asmjit::imm(loc.line));
                    a.mov(x5, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_compare));
                    clear_slot(left_depth);
                    clear_slot(right_depth);
                    a.ldr(w9, ptr(x29, -kStatusOff));
                    a.cbz(w9, abort_label);
                    if (jump_true)
                        a.cbnz(w0, target_label(ins.b));
                    else
                        a.cbz(w0, target_label(ins.b));
                    a.bind(done);
                } else {
                    a.mov(x0, asmjit::imm(op));
                    value_load(x1, left_depth);
                    value_load(x2, right_depth);
                    a.sub(x3, x29, kStatusOff);
                    a.mov(x4, asmjit::imm(loc.line));
                    a.mov(x5, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_compare));
                    clear_slot(left_depth);
                    clear_slot(right_depth);
                    a.ldr(w9, ptr(x29, -kStatusOff));
                    a.cbz(w9, abort_label);
                    if (jump_true)
                        a.cbnz(w0, target_label(ins.b));
                    else
                        a.cbz(w0, target_label(ins.b));
                }
                break;
            }

            case ski::bc::Op::Jump:
                a.b(target_label(ins.b));
                break;

            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue: {
                const int value_depth = depth - 1;
                const bool jump_true =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::JumpIfTrue;
                const asmjit::Label slow = a.new_label();
                const asmjit::Label check_bool = a.new_label();
                const asmjit::Label check_null = a.new_label();
                const asmjit::Label have = a.new_label();
                const asmjit::Label done = a.new_label();
                frame_load(x9, stack_off(value_depth));
                a.cbz(x9, slow);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, check_bool);
                a.ldr(x11, ptr(x9, static_cast<int>(
                                          offsetof(int_value_t, value))));
                a.cmp(x11, xzr);
                a.cset(w12, CondCode::kNE);
                a.ldrb(w10, ptr(x9, static_cast<int>(
                                          offsetof(int_value_t, interned))));
                a.cbnz(w10, have);
                frame_store(-kStatusOff, x12);
                a.mov(x0, x9);
                call_addr(fn_address(&ski_jit_free));
                frame_load(x12, -kStatusOff);
                a.b(have);
                a.bind(check_bool);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_bool));
                a.b(CondCode::kNE, check_null);
                a.ldrb(w12, ptr(x9, static_cast<int>(
                                          offsetof(bool_value_t, value))));
                a.b(have);
                a.bind(check_null);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_null));
                a.b(CondCode::kNE, slow);
                a.mov(x12, xzr);
                a.bind(have);
                clear_slot(value_depth);
                if (jump_true)
                    a.cbnz(w12, target_label(ins.b));
                else
                    a.cbz(w12, target_label(ins.b));
                a.b(done);
                a.bind(slow);
                a.mov(x0, x9);
                call_addr(fn_address(&ski_jit_truthy));
                clear_slot(value_depth);
                if (jump_true)
                    a.cbnz(w0, target_label(ins.b));
                else
                    a.cbz(w0, target_label(ins.b));
                a.bind(done);
                break;
            }

            case ski::bc::Op::Swap: {
                frame_load(x9, stack_off(depth - 1));
                frame_load(x10, stack_off(depth - 2));
                frame_store(stack_off(depth - 1), x10);
                frame_store(stack_off(depth - 2), x9);
                break;
            }

            case ski::bc::Op::IsType: {
                const int value_depth = depth - 1;
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, value_depth);
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_is_type));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::Pop: {
                const int value_depth = depth - 1;
                const asmjit::Label skip = a.new_label();
                const asmjit::Label do_free = a.new_label();
                frame_load(x9, stack_off(value_depth));
                a.cbz(x9, skip);
                a.ldr(w10, ptr(x9, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, do_free);
                a.ldrb(w10, ptr(x9, static_cast<int>(
                                         offsetof(int_value_t, interned))));
                a.cbnz(w10, skip);
                a.bind(do_free);
                a.mov(x0, x9);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                clear_slot(value_depth);
                break;
            }

            case ski::bc::Op::Call: {
                const int argc = static_cast<int>(ins.b);
                const int callee_depth = depth - argc - 1;
                const ski::bc::CallDesc *call_desc =
                    (ins.flags & (8 | 16)) &&
                            ins.a < ir.call_descs.size()
                        ? &ir.call_descs[ins.a]
                        : nullptr;
                const ski::bc::CallDesc *type_arg_desc =
                    (ins.flags & 8) ? call_desc : nullptr;
                const uint64_t direct_static_args =
                    (ins.flags & 16) && call_desc ? call_desc->static_args
                                                   : 0;
                if (ins.flags & 4) {
                    /* Compiler-recognized direct async builtin: consume the
                     * callee/args and return the underlying task value. */
                    value_load(x0, callee_depth);
                    address_of(x1, stack_off(depth - argc));
                    a.mov(x2, asmjit::imm(argc));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_invoke_raw));
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    value_store(callee_depth, x0);
                    check_abort(x0);
                    break;
                }
                const asmjit::Label slow_call = a.new_label();
                const asmjit::Label call_done = a.new_label();

                frame_load(x10, -kTsOff);
                a.mov(x11, asmjit::imm(fn_address(&ir.call_ic[pc])));
                a.str(x11, ptr(x10, static_cast<int>(offsetof(
                                       ski::jit::thread_state,
                                       pending_direct_cache))));
                value_load(x0, callee_depth);
                address_of(x1, stack_off(depth - argc));
                a.mov(x2, asmjit::imm(argc));
                frame_load(x3, -kTsOff);
                a.mov(x4, asmjit::imm(direct_static_args));
                if (type_arg_desc)
                    a.mov(x5, asmjit::imm(
                                  fn_address(&type_arg_desc->type_args)));
                else
                    a.mov(x5, xzr);
                call_addr(fn_address(&ski_jit_direct_call));
                a.mov(x10, asmjit::imm(fn_address(
                              &ski_jit_method_fallback_marker)));
                a.cmp(x0, x10);
                a.b(CondCode::kEQ, slow_call);
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(callee_depth, x0);
                check_abort(x0);
                a.b(call_done);

                a.bind(slow_call);
                value_load(x0, callee_depth);
                address_of(x1, stack_off(depth - argc));
                a.mov(x2, asmjit::imm(argc));
                a.mov(x3, asmjit::imm(loc.line));
                a.mov(x4, asmjit::imm(loc.column));
                if (type_arg_desc) {
                    a.mov(x5, asmjit::imm(
                                  fn_address(&type_arg_desc->type_args)));
                    call_addr(fn_address(&ski_jit_invoke_typed));
                } else {
                    call_addr(fn_address(&ski_jit_invoke));
                }
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(callee_depth, x0);
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_control_needs_unwind));
                a.cbnz(w0, abort_label);
                value_load(x0, callee_depth);
                check_abort(x0);

                a.bind(call_done);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_9 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::Closure: {
                frame_load(x0, -kTsOff);
                frame_load(x1, -kDefOff);
                a.mov(x2, asmjit::imm(fn_address(&ir)));
                a.mov(x3, asmjit::imm(ins.b));
                address_of(x4, -values_low);
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_closure));
                value_store(depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::BindFunc: {
                const int value_depth = depth - 1;
                frame_load(x0, -kTsOff);
                value_load(x1, value_depth);
                a.mov(x2, asmjit::imm(fn_address(&ir)));
                a.mov(x3, asmjit::imm(ins.b));
                a.mov(x4, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_bind_func));
                clear_slot(value_depth);
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::BindName: {
                const int value_depth = depth - 1;
                const std::string &name = ir.consts[ins.b].name;
                frame_load(x0, -kTsOff);
                value_load(x1, value_depth);
                if (ins.a != UINT16_MAX)
                    address_of(x2, slot_off(ins.a));
                else
                    a.mov(x2, xzr);
                a.mov(x3, asmjit::imm(fn_address(name.c_str())));
                a.mov(x4, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_bind_name));
                clear_slot(value_depth);
                a.cbz(w0, abort_label);
                break;
            }

            case ski::bc::Op::BindTypeArgs: {
                const int value_depth = depth - 1;
                value_load(x0, value_depth);
                a.mov(x1, asmjit::imm(
                              fn_address(&ir.call_descs[ins.b].type_args)));
                call_addr(fn_address(&ski_jit_bind_type_args));
                value_store(value_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::ListAppendSelf: {
                const int argc = static_cast<int>(ins.a);
                const int callee_depth = depth - argc - 2;
                value_load(x0, callee_depth);
                value_load(x1, callee_depth + 1);
                address_of(x2, stack_off(depth - argc));
                a.mov(x3, asmjit::imm(argc));
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_list_append_self));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(callee_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::ListConcatSelf: {
                const int left_depth = depth - 2;
                value_load(x0, left_depth);
                value_load(x1, left_depth + 1);
                a.mov(x2, asmjit::imm(loc.line));
                a.mov(x3, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_list_concat_self));
                clear_slot(left_depth);
                clear_slot(left_depth + 1);
                value_store(left_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::StringAppendSelf: {
                const int left_depth = depth - 2;
                value_load(x0, left_depth);
                value_load(x1, left_depth + 1);
                a.mov(x2, asmjit::imm(loc.line));
                a.mov(x3, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_string_append_self));
                clear_slot(left_depth);
                clear_slot(left_depth + 1);
                value_store(left_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::Import:
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.a));
                if (!ir.slots.empty())
                    address_of(x2, slot_off(0));
                else
                    a.mov(x2, xzr);
                a.mov(x3, asmjit::imm(ins.b));
                a.mov(x4, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_import));
                value_store(depth, x0);
                check_abort(x0);
                break;

            case ski::bc::Op::RuntimeError: {
                const std::string &message = ir.consts[ins.b].name;
                a.mov(x0, asmjit::imm(fn_address(message.c_str())));
                a.mov(x1, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_runtime_error));
                a.b(abort_label);
                break;
            }

            case ski::bc::Op::SwitchCheck:
                value_load(x0, depth - 1);
                call_addr(fn_address(&ski_jit_switch_check));
                a.cbz(w0, abort_label);
                break;

            case ski::bc::Op::CaseMatch: {
                const int values_depth = depth - 1;
                const int subject_depth = depth - 2;
                value_load(x0, subject_depth);
                value_load(x1, values_depth);
                call_addr(fn_address(&ski_jit_case_match));
                clear_slot(values_depth);
                value_store(values_depth, x0);
                check_abort(x0);
                break;
            }

            case ski::bc::Op::MatchBegin:
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, depth - 1);
                call_addr(fn_address(&ski_jit_match_begin));
                a.cmp(w0, asmjit::imm(0));
                a.b(CondCode::kLE, abort_label);
                break;

            case ski::bc::Op::MatchTest:
            case ski::bc::Op::MatchBind: {
                const bool is_test =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::MatchTest;
                const int subject_depth = depth - 1;
                a.mov(x0, asmjit::imm(fn_address(&ir)));
                a.mov(x1, asmjit::imm(ins.b));
                value_load(x2, subject_depth);
                address_of(x3, value_off(ir.nparams));
                a.mov(x4, asmjit::imm(ins.flags));
                if (is_test) {
                    call_addr(fn_address(&ski_jit_match_test));
                    clear_slot(subject_depth);
                    value_store(subject_depth, x0);
                    check_abort(x0);
                } else {
                    call_addr(fn_address(&ski_jit_match_bind));
                    clear_slot(subject_depth);
                    a.tbnz(w0, 31, abort_label);
                }
                break;
            }

            case ski::bc::Op::DeferPush:
                frame_load(x0, -kTsOff);
                a.mov(x1, asmjit::imm(fn_address(&ir)));
                a.mov(x2, asmjit::imm(ins.b));
                address_of(x3, -values_low);
                frame_load(x4, -kDefOff);
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_defer_push));
                a.cbz(w0, abort_label);
                break;

            case ski::bc::Op::CallSpread: {
                const ski::bc::CallDesc &desc = ir.call_descs[ins.b];
                const int count = static_cast<int>(desc.spread.size());
                const int args_start = depth - count;
                const int callee_depth = args_start - 1;
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                address_of(x1, stack_off(args_start));
                a.mov(x2, asmjit::imm(count));
                value_load(x3, callee_depth);
                call_addr(fn_address(&ski_jit_call_spread));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(callee_depth, x0);
                check_abort(x0);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_10 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::CallMethod: {
                const int argc = static_cast<int>(ins.a);
                const int receiver_depth = depth - argc - 1;
                const std::string &method_name = ir.consts[ins.b].name;
                const asmjit::Label slow_method = a.new_label();
                const asmjit::Label method_done = a.new_label();
                value_load(x0, receiver_depth);
                a.mov(x1, asmjit::imm(fn_address(method_name.c_str())));
                address_of(x2, stack_off(depth - argc));
                a.mov(x3, asmjit::imm(argc));
                a.mov(x4, asmjit::imm(fn_address(&ir.call_method_ic[pc])));
                frame_load(x5, -kTsOff);
                frame_load(x9, -kTsOff);
                a.mov(w10, asmjit::imm((ins.flags & 1) ? 1 : 0));
                a.strb(w10, ptr(x9, static_cast<int>(offsetof(
                                  ski::jit::thread_state,
                                  store_back_expected))));
                call_addr(fn_address(&ski_jit_invoke_method_cached));
                a.mov(x10, asmjit::imm(
                              fn_address(&ski_jit_method_fallback_marker)));
                a.cmp(x0, x10);
                a.b(CondCode::kEQ, slow_method);
                for (int i = receiver_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(receiver_depth, x0);
                check_abort(x0);
                a.b(method_done);

                a.bind(slow_method);
                value_load(x0, receiver_depth);
                a.mov(x1, asmjit::imm(fn_address(method_name.c_str())));
                address_of(x2, stack_off(depth - argc));
                a.mov(x3, asmjit::imm(argc));
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                a.mov(x6, asmjit::imm((ins.flags & 1) ? 1 : 0));
                call_addr(fn_address(&ski_jit_invoke_method));
                for (int i = receiver_depth; i < depth; ++i)
                    clear_slot(i);
                value_store(receiver_depth, x0);
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_control_needs_unwind));
                a.cbnz(w0, abort_label);
                value_load(x0, receiver_depth);
                check_abort(x0);

                a.bind(method_done);
                break;
            }

            case ski::bc::Op::TailCall: {
                const int argc = static_cast<int>(ins.b);
                const int callee_depth = depth - argc - 1;
                const asmjit::Label slow_tail = a.new_label();

                /* Defers must run after the callee returns; leave the frame
                 * first via a regular call plus epilogue. */
                if (ir.uses_defers) {
                    value_load(x0, callee_depth);
                    address_of(x1, stack_off(depth - argc));
                    a.mov(x2, asmjit::imm(argc));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr(fn_address(&ski_jit_invoke));
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    frame_store(-kResultOff, x0);
                    check_abort(x0);
                    a.b(epilogue_label);
                    break;
                }

                /* Reuse the frame for self tail calls without active
                 * iterators. */
                if (ir.iters.empty()) {
                    frame_load(x0, -kTsOff);
                    frame_load(x1, -kDefOff);
                    value_load(x2, callee_depth);
                    address_of(x3, -values_low);
                    address_of(x4, stack_off(depth - argc));
                    a.mov(x5, asmjit::imm(argc));
                    call_addr(fn_address(&ski_jit_tail_self));
                    a.cbz(w0, slow_tail);
                    for (int i = callee_depth; i < depth; ++i)
                        clear_slot(i);
                    a.b(ir.code.empty() ? end_label : labels[0]);
                }

                a.bind(slow_tail);
                frame_load(x0, -kTsOff);
                value_load(x1, callee_depth);
                address_of(x2, stack_off(depth - argc));
                a.mov(x3, asmjit::imm(argc));
                call_addr(fn_address(&ski_jit_tail_request));
                for (int i = callee_depth; i < depth; ++i)
                    clear_slot(i);
                a.str(xzr, ptr(x29, -kResultOff));
                a.b(epilogue_label);
                break;
            }

            case ski::bc::Op::StoreBack:
            case ski::bc::Op::StoreResultBack: {
                const bool from_result =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::StoreResultBack;
                if (!from_result && ins.flags != 2) {
                    const int exact =
                        (ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                            ? 1
                            : 0;
                    if (ins.flags == 1) {
                        a.mov(x0, asmjit::imm(fn_address(&ir)));
                        a.mov(x1, asmjit::imm(ins.b));
                        address_of(x2, param_off(ins.b));
                        a.mov(x3, asmjit::imm(pack_loc(loc)));
                        a.mov(x4, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_param));
                    } else if (ins.flags == 0) {
                        a.mov(x0, asmjit::imm(
                                      fn_address(&ir.slots[ins.b])));
                        address_of(x1, slot_off(ins.b));
                        a.mov(x2, asmjit::imm(pack_loc(loc)));
                        a.mov(x3, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_slot));
                    } else if (ins.flags == 3) {
                        a.mov(x0, asmjit::imm(fn_address(&ir)));
                        a.mov(x1, asmjit::imm(ins.a));
                        a.mov(x2, asmjit::imm(ins.b));
                        a.mov(x3, asmjit::imm(loc.line));
                        a.mov(x4, asmjit::imm(loc.column));
                        a.mov(x5, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_global));
                    } else {
                        a.mov(x0, asmjit::imm(fn_address(&ir)));
                        a.mov(x1, asmjit::imm(ins.b));
                        a.mov(x2, asmjit::imm(loc.line));
                        a.mov(x3, asmjit::imm(loc.column));
                        a.mov(x4, asmjit::imm(exact));
                        call_addr(
                            fn_address(&ski_jit_store_back_name));
                    }
                    check_abort(x0);
                    break;
                }
                asmjit::Label skip = a.new_label();
                if (from_result) {
                    value_load(x0, depth - 1);
                    call_addr(fn_address(&ski_jit_dup));
                } else {
                    call_addr(fn_address(&ski_jit_take_inout_self));
                    a.cbz(x0, skip);
                }
                a.mov(x9, x0);
                if (ins.flags == 1) {
                    a.mov(x0, asmjit::imm(fn_address(&ir)));
                    a.mov(x1, asmjit::imm(ins.b));
                    address_of(x2, param_off(ins.b));
                    a.mov(x3, x9);
                    a.mov(x4, asmjit::imm(0));
                    a.mov(x5, asmjit::imm(pack_loc(loc)));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                               ? fn_address(&ski_jit_store_param_exact)
                               : fn_address(&ski_jit_store_param_consumed));
                } else if (ins.flags == 0) {
                    a.mov(x0, asmjit::imm(fn_address(&ir.slots[ins.b])));
                    a.mov(x1, x9);
                    address_of(x2, slot_off(ins.b));
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                              ? fn_address(&ski_jit_store_slot_exact)
                              : fn_address(&ski_jit_store_slot_consumed));
                } else if (ins.flags == 2) {
                    frame_load(x0, -kDefOff);
                    a.mov(x1, asmjit::imm(ins.b));
                    a.mov(x2, x9);
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                 ? fn_address(&ski_jit_store_upvalue_exact)
                                 : fn_address(&ski_jit_store_upvalue));
                } else if (ins.flags == 3) {
                    a.mov(x0, asmjit::imm(fn_address(&ir)));
                    a.mov(x1, asmjit::imm(ins.a));
                    a.mov(x2, asmjit::imm(ins.b));
                    a.mov(x3, x9);
                    a.mov(x4, asmjit::imm(loc.line));
                    a.mov(x5, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                                ? fn_address(&ski_jit_store_global_exact)
                                : fn_address(&ski_jit_store_global));
                } else {
                    a.mov(x0, asmjit::imm(fn_address(&ir)));
                    a.mov(x1, asmjit::imm(ins.b));
                    a.mov(x2, x9);
                    a.mov(x3, asmjit::imm(loc.line));
                    a.mov(x4, asmjit::imm(loc.column));
                    call_addr((ins.flags & ski::bc::kInstrFlagStoreExact) != 0
                              ? fn_address(&ski_jit_store_name_exact)
                              : fn_address(&ski_jit_store_name));
                }
                check_abort(x0);
                call_addr(fn_address(&ski_jit_free));
                a.bind(skip);
                break;
            }

            case ski::bc::Op::StoreBackPlace: {
                const ski::bc::StoreBackDesc &place =
                    ir.store_back_descs[ins.b];
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[place.index_desc];
                const int count = static_cast<int>(desc.fields.size());
                const int saved_depth = depth;
                const int value_depth = saved_depth;
                const int indices_start = saved_depth + 1;
                const int call_depth = saved_depth + count + 1;
                const bool inline_const_place =
                    place.index_slots.empty() &&
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value &&
                    desc.fields.size() == 1;
                if (inline_const_place) {
                    asmjit::Label skip = a.new_label();
                    const value_t *key =
                        ir.consts[desc.const_key].value.get();
                    call_addr(fn_address(&ski_jit_take_inout_self));
                    a.cbz(x0, skip);
                    frame_store(stack_off(value_depth), x0);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    a.mov(x1, asmjit::imm(fn_address(key)));
                    frame_load(x2, stack_off(value_depth));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            address_of(x3, slot_off(desc.base_index));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            address_of(x3, param_off(desc.base_index));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            frame_load(x3, -kDefOff);
                            break;
                        default:
                            a.mov(x3, xzr);
                            break;
                    }
                    if (place.index_desc < ir.index_write_ic.size())
                        a.mov(x4, asmjit::imm(fn_address(
                                      &ir.index_write_ic[
                                          place.index_desc])));
                    else
                        a.mov(x4, xzr);
                    a.mov(x5, asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(
                        &ski_jit_assign_index_const_consumed));
                    for (int i = value_depth; i < call_depth; ++i)
                        clear_slot(i);
                    check_abort(x0);
                    a.bind(skip);
                    break;
                }
                asmjit::Label skip = a.new_label();
                call_addr(fn_address(&ski_jit_take_inout_self));
                a.cbz(x0, skip);
                frame_store(stack_off(value_depth), x0);
                for (int i = 0; i < count; ++i) {
                    frame_load(x0,
                               slot_off(place.index_slots[(size_t)i]));
                    call_addr(fn_address(&ski_jit_dup));
                    frame_store(stack_off(indices_start + i), x0);
                }
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                address_of(x1, stack_off(indices_start));
                frame_load(x2, stack_off(value_depth));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        address_of(x3, slot_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        address_of(x3, param_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        frame_load(x3, -kDefOff);
                        break;
                    default:
                        a.mov(x3, xzr);
                        break;
                }
                a.mov(x4, asmjit::imm(pack_write_loc(ir, desc, loc)));
                call_addr(fn_address(&ski_jit_assign_index));
                for (int i = value_depth; i < call_depth; ++i)
                    clear_slot(i);
                frame_store(stack_off(value_depth), x0);
                check_abort(x0);
                call_addr(fn_address(&ski_jit_free));
                clear_slot(value_depth);
                a.bind(skip);
                break;
            }

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_11 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::StoreResultBackPlace: {
                const ski::bc::StoreBackDesc &place =
                    ir.store_back_descs[ins.b];
                const ski::bc::IndexDesc &desc =
                    ir.index_ops[place.index_desc];
                const int count = static_cast<int>(desc.fields.size());
                const int saved_depth = depth;
                const int value_depth = saved_depth;
                const int indices_start = saved_depth + 1;
                const int call_depth = saved_depth + count + 1;
                const bool inline_const_place =
                    place.index_slots.empty() &&
                    desc.const_key != UINT32_MAX &&
                    desc.const_key < ir.consts.size() &&
                    ir.consts[desc.const_key].value &&
                    desc.fields.size() == 1;
                if (inline_const_place) {
                    const value_t *key =
                        ir.consts[desc.const_key].value.get();
                    value_load(x0, saved_depth - 1);
                    call_addr(fn_address(&ski_jit_dup));
                    frame_store(stack_off(value_depth), x0);
                    a.mov(x0, asmjit::imm(fn_address(&desc)));
                    a.mov(x1, asmjit::imm(fn_address(key)));
                    frame_load(x2, stack_off(value_depth));
                    switch (desc.base_kind) {
                        case ski::bc::IndexBaseKind::Slot:
                            address_of(x3, slot_off(desc.base_index));
                            break;
                        case ski::bc::IndexBaseKind::Param:
                            address_of(x3, param_off(desc.base_index));
                            break;
                        case ski::bc::IndexBaseKind::Upvalue:
                            frame_load(x3, -kDefOff);
                            break;
                        default:
                            a.mov(x3, xzr);
                            break;
                    }
                    if (place.index_desc < ir.index_write_ic.size())
                        a.mov(x4, asmjit::imm(fn_address(
                                      &ir.index_write_ic[
                                          place.index_desc])));
                    else
                        a.mov(x4, xzr);
                    a.mov(x5, asmjit::imm(pack_write_loc(ir, desc, loc)));
                    call_addr(fn_address(
                        &ski_jit_assign_index_const_consumed));
                    for (int i = value_depth; i < call_depth; ++i)
                        clear_slot(i);
                    check_abort(x0);
                    break;
                }
                value_load(x0, saved_depth - 1);
                call_addr(fn_address(&ski_jit_dup));
                frame_store(stack_off(value_depth), x0);
                for (int i = 0; i < count; ++i) {
                    frame_load(x0,
                               slot_off(place.index_slots[(size_t)i]));
                    call_addr(fn_address(&ski_jit_dup));
                    frame_store(stack_off(indices_start + i), x0);
                }
                a.mov(x0, asmjit::imm(fn_address(&desc)));
                address_of(x1, stack_off(indices_start));
                frame_load(x2, stack_off(value_depth));
                switch (desc.base_kind) {
                    case ski::bc::IndexBaseKind::Slot:
                        address_of(x3, slot_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Param:
                        address_of(x3, param_off(desc.base_index));
                        break;
                    case ski::bc::IndexBaseKind::Upvalue:
                        frame_load(x3, -kDefOff);
                        break;
                    default:
                        a.mov(x3, xzr);
                        break;
                }
                a.mov(x4, asmjit::imm(pack_write_loc(ir, desc, loc)));
                call_addr(fn_address(&ski_jit_assign_index));
                for (int i = value_depth; i < call_depth; ++i)
                    clear_slot(i);
                frame_store(stack_off(value_depth), x0);
                check_abort(x0);
                call_addr(fn_address(&ski_jit_free));
                clear_slot(value_depth);
                break;
            }

            case ski::bc::Op::Fail: {
                const int value_depth = depth - 1;
                value_load(x0, value_depth);
                a.mov(x1, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_fail));
                clear_slot(value_depth);
                a.b(abort_label);
                break;
            }

            case ski::bc::Op::Pass: {
                const int value_depth = depth - 1;
                frame_load(x0, -kTsOff);
                value_load(x1, value_depth);
                a.mov(x2, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_pass));
                clear_slot(value_depth);
                a.b(abort_label);
                break;
            }

            case ski::bc::Op::Recover: {
                const int value_depth = depth - 1;
                frame_load(x9, -kTsOff);
                a.mov(x0, x9);
                value_load(x1, value_depth);
                a.ldr(x2, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      frame_handler_mark))));
                a.mov(x3, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_recover));
                clear_slot(value_depth);
                a.b(abort_label);
                break;
            }

            case ski::bc::Op::PushFailHandler:
            case ski::bc::Op::PushRecoverHandler: {
                const bool fail =
                    static_cast<ski::bc::Op>(ins.op) ==
                    ski::bc::Op::PushFailHandler;
                frame_load(x0, -kTsOff);
                a.mov(x1, asmjit::imm(fail ? 0 : 1));
                a.mov(x2, asmjit::imm(ins.b));
                a.mov(x3, asmjit::imm(depth));
                a.mov(x4, asmjit::imm(ins.flags));
                a.mov(x5, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_push_handler));
                a.cbz(w0, abort_label);
                break;
            }

            case ski::bc::Op::PopHandler: {
                frame_load(x9, -kTsOff);
                a.mov(x0, x9);
                a.ldr(x1, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      frame_handler_mark))));
                call_addr(fn_address(&ski_jit_pop_handler));
                break;
            }

            case ski::bc::Op::PopHandlers:
                frame_load(x0, -kTsOff);
                a.mov(x1, asmjit::imm(ins.a));
                a.mov(x2, asmjit::imm(ins.flags));
                call_addr(fn_address(&ski_jit_pop_handlers));
                break;

            case ski::bc::Op::EnterHandlerBody:
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_enter_handler_body));
                break;

            case ski::bc::Op::LeaveHandlerBody:
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_leave_handler_body));
                break;

            case ski::bc::Op::CheckResult: {
                const int value_depth = depth - 1;
                frame_load(x0, -kTsOff);
                address_of(x1, stack_off(value_depth));
                a.mov(x2, asmjit::imm(pack_loc(loc)));
                call_addr(fn_address(&ski_jit_check_result));
                a.cbnz(w0, abort_label);
                break;
            }

            case ski::bc::Op::Return: {
                const int value_depth = depth - 1;
                frame_load(x9, stack_off(value_depth));
                frame_store(-kResultOff, x9);
                clear_slot(value_depth);
                if (ir.inout_receiver && !ir.suppress_inout_capture) {
                    const bool can_move_self =
                        !ir.has_closures && !ir.uses_defers &&
                        !ir.uses_handlers;
                    frame_load(x0, -kTsOff);
                    frame_load(x1, -kDefOff);
                    if (can_move_self)
                        address_of(x2, param_off(0));
                    else
                        frame_load(x2, param_off(0));
                    a.mov(x3, x9);
                    if (can_move_self)
                        call_addr(
                            fn_address(&ski_jit_capture_inout_self_move));
                    else
                        call_addr(fn_address(&ski_jit_capture_inout_self));
                }
                a.b(epilogue_label);
                break;
            }

            case ski::bc::Op::PushScope:
                if (ir.uses_names || ir.uses_handlers)
                    call_addr(fn_address(&ski_jit_push_scope));
                if (ir.uses_defers) {
                    frame_load(x0, -kTsOff);
                    call_addr(fn_address(&ski_jit_push_defer_scope));
                }
                break;

            default:
                return false;
        }
        return true;
    };
    auto emit_generic_a64_12 = [&](std::size_t pc,
                              const ski::bc::Instr &ins,
                              ski::bc::Op op,
                              int depth,
                              const ski::bc::SourceLoc &loc,
                              std::size_t &skip_next_pc) -> bool {
        (void)pc; (void)ins; (void)op; (void)depth; (void)loc;
        (void)skip_next_pc;
        switch (op) {
            case ski::bc::Op::PopScope:
                if (ir.uses_defers) {
                    frame_load(x0, -kTsOff);
                    call_addr(fn_address(&ski_jit_pop_defer_scope));
                }
                if (ir.uses_names || ir.uses_handlers) {
                    frame_load(x0, -kTsOff);
                    call_addr(fn_address(&ski_jit_pop_scope));
                }
                break;

            default:
                return false;
        }
        return true;
    };
    /* Map each bytecode opcode to its bounded lowering chunk. */
    auto generic_a64_emit_group = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::Nop:
                return 0;
            case ski::bc::Op::LoadNull:
                return 0;
            case ski::bc::Op::LoadConst:
                return 0;
            case ski::bc::Op::LoadParam:
                return 0;
            case ski::bc::Op::StoreParam:
                return 0;
            case ski::bc::Op::LoadGlobal:
                return 0;
            case ski::bc::Op::LoadName:
                return 0;
            case ski::bc::Op::StoreName:
                return 0;
            case ski::bc::Op::CompoundName:
                return 0;
            case ski::bc::Op::IncDecName:
                return 1;
            case ski::bc::Op::CheckRedefine:
                return 1;
            case ski::bc::Op::DefineName:
                return 1;
            case ski::bc::Op::IterNew:
                return 1;
            case ski::bc::Op::IterNext:
                return 1;
            case ski::bc::Op::IterEnd:
                return 1;
            case ski::bc::Op::StoreGlobal:
                return 1;
            case ski::bc::Op::CompoundGlobal:
                return 1;
            case ski::bc::Op::IncDecGlobal:
                return 2;
            case ski::bc::Op::LoadUpvalue:
                return 2;
            case ski::bc::Op::StoreUpvalue:
                return 2;
            case ski::bc::Op::CompoundUpvalue:
                return 2;
            case ski::bc::Op::IncDecUpvalue:
                return 2;
            case ski::bc::Op::LoadSlot:
                return 2;
            case ski::bc::Op::DefineSlot:
                return 2;
            case ski::bc::Op::StoreSlot:
                return 2;
            case ski::bc::Op::CompoundSlot:
                return 3;
            case ski::bc::Op::IncDecSlot:
                return 3;
            case ski::bc::Op::CompoundParam:
                return 4;
            case ski::bc::Op::IncDecParam:
                return 4;
            case ski::bc::Op::ClearSlot:
                return 4;
            case ski::bc::Op::BinarySlots:
                return 4;
            case ski::bc::Op::BinarySlotConst:
                return 4;
            case ski::bc::Op::NewList:
                return 5;
            case ski::bc::Op::NewDict:
                return 5;
            case ski::bc::Op::NewStruct:
                return 5;
            case ski::bc::Op::NewEnum:
                return 5;
            case ski::bc::Op::GetIndex:
                return 5;
            case ski::bc::Op::GetField:
                return 5;
            case ski::bc::Op::GetFieldName:
                return 5;
            case ski::bc::Op::GetFieldOrEnum:
                return 5;
            case ski::bc::Op::GetIndexBaseCached:
                return 5;
            case ski::bc::Op::GetIndexCached:
                return 6;
            case ski::bc::Op::AssignIndex:
                return 6;
            case ski::bc::Op::CompoundIndex:
                return 6;
            case ski::bc::Op::IncDecIndex:
                return 6;
            case ski::bc::Op::Neg:
                return 7;
            case ski::bc::Op::Not:
                return 7;
            case ski::bc::Op::BitNot:
                return 7;
            case ski::bc::Op::Dup:
                return 7;
            case ski::bc::Op::CmpEq:
                return 7;
            case ski::bc::Op::CmpNe:
                return 7;
            case ski::bc::Op::CmpLt:
                return 7;
            case ski::bc::Op::CmpLe:
                return 7;
            case ski::bc::Op::CmpGt:
                return 7;
            case ski::bc::Op::CmpGe:
                return 7;
            case ski::bc::Op::Add:
                return 7;
            case ski::bc::Op::Sub:
                return 7;
            case ski::bc::Op::Mul:
                return 7;
            case ski::bc::Op::Div:
                return 7;
            case ski::bc::Op::Mod:
                return 7;
            case ski::bc::Op::BitAnd:
                return 7;
            case ski::bc::Op::BitOr:
                return 7;
            case ski::bc::Op::BitXor:
                return 7;
            case ski::bc::Op::Shl:
                return 7;
            case ski::bc::Op::Shr:
                return 7;
            case ski::bc::Op::Ushr:
                return 7;
            case ski::bc::Op::CmpJump:
                return 8;
            case ski::bc::Op::Jump:
                return 8;
            case ski::bc::Op::JumpIfFalse:
                return 8;
            case ski::bc::Op::JumpIfTrue:
                return 8;
            case ski::bc::Op::Swap:
                return 8;
            case ski::bc::Op::IsType:
                return 8;
            case ski::bc::Op::Pop:
                return 8;
            case ski::bc::Op::Call:
                return 8;
            case ski::bc::Op::Closure:
                return 9;
            case ski::bc::Op::BindFunc:
                return 9;
            case ski::bc::Op::BindName:
                return 9;
            case ski::bc::Op::BindTypeArgs:
                return 9;
            case ski::bc::Op::ListAppendSelf:
                return 9;
            case ski::bc::Op::ListConcatSelf:
                return 9;
            case ski::bc::Op::StringAppendSelf:
                return 9;
            case ski::bc::Op::Import:
                return 9;
            case ski::bc::Op::RuntimeError:
                return 9;
            case ski::bc::Op::SwitchCheck:
                return 9;
            case ski::bc::Op::CaseMatch:
                return 9;
            case ski::bc::Op::MatchBegin:
                return 9;
            case ski::bc::Op::MatchTest:
                return 9;
            case ski::bc::Op::MatchBind:
                return 9;
            case ski::bc::Op::DeferPush:
                return 9;
            case ski::bc::Op::CallSpread:
                return 9;
            case ski::bc::Op::CallMethod:
                return 10;
            case ski::bc::Op::TailCall:
                return 10;
            case ski::bc::Op::StoreBack:
                return 10;
            case ski::bc::Op::StoreResultBack:
                return 10;
            case ski::bc::Op::StoreBackPlace:
                return 10;
            case ski::bc::Op::StoreResultBackPlace:
                return 11;
            case ski::bc::Op::Fail:
                return 11;
            case ski::bc::Op::Pass:
                return 11;
            case ski::bc::Op::Recover:
                return 11;
            case ski::bc::Op::PushFailHandler:
                return 11;
            case ski::bc::Op::PushRecoverHandler:
                return 11;
            case ski::bc::Op::PopHandler:
                return 11;
            case ski::bc::Op::PopHandlers:
                return 11;
            case ski::bc::Op::EnterHandlerBody:
                return 11;
            case ski::bc::Op::LeaveHandlerBody:
                return 11;
            case ski::bc::Op::CheckResult:
                return 11;
            case ski::bc::Op::Return:
                return 11;
            case ski::bc::Op::PushScope:
                return 11;
            case ski::bc::Op::PopScope:
                return 12;

            default:
                return -1;
        }
    };

    /* Fused-instruction / slot-copy paths are kept in separate
     * helpers to bound the outer compile function's debug scopes. */
    auto run_generic_a64_prelude_0 = [&](std::size_t &pc) {
        (void)pc;
            const JitSlotCopyElision &elision = slot_copy_elisions[pc];
            const ski::bc::SourceLoc loc_src =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc_def =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc_load =
                pc + 3 < ir.locs.size() ? ir.locs[pc + 3]
                                           : ski::bc::SourceLoc();
            const bool exact =
                (ir.code[pc + 1].flags &
                 ski::bc::kInstrFlagStoreExact) != 0;
            const int slot_depth = ir.stack_depth[pc];
            const asmjit::Label slow = a.new_label();
            const asmjit::Label interned = a.new_label();
            const asmjit::Label done = a.new_label();
            frame_load(x0, slot_off(elision.src_slot));
            a.cbz(x0, slow);
            frame_load(x9, slot_off(elision.tmp_slot));
            a.cbnz(x9, slow);
            a.ldr(w10, ptr(x0, 0));
            a.cmp(w10, asmjit::imm(T_int));
            a.b(CondCode::kNE, slow);
            a.ldrb(w10, ptr(x0, static_cast<int>(
                                      offsetof(int_value_t, interned))));
            a.cbnz(w10, interned);
            a.ldr(x0, ptr(x0, static_cast<int>(
                                    offsetof(int_value_t, value))));
            call_addr(fn_address(&ski_jit_int));
            value_store(slot_depth, x0);
            check_abort(x0);
            a.b(done);
            a.bind(interned);
            value_store(slot_depth, x0);
            a.b(done);
            a.bind(slow);
            frame_load(x0, slot_off(elision.src_slot));
            a.mov(x1, asmjit::imm(loc_src.line));
            a.mov(x2, asmjit::imm(loc_src.column));
            call_addr(fn_address(&ski_jit_load_slot));
            value_store(slot_depth, x0);
            check_abort(x0);
            a.mov(x0, asmjit::imm(
                          fn_address(&ir.slots[elision.tmp_slot])));
            value_load(x1, slot_depth);
            address_of(x2, slot_off(elision.tmp_slot));
            a.mov(x3, asmjit::imm(loc_def.line));
            a.mov(x4, asmjit::imm(loc_def.column));
            call_addr(fn_address(
                exact ? &ski_jit_define_slot_exact
                      : &ski_jit_define_slot));
            clear_slot(slot_depth);
            check_abort(x0);
            frame_load(x0, slot_off(elision.tmp_slot));
            a.mov(x1, asmjit::imm(loc_load.line));
            a.mov(x2, asmjit::imm(loc_load.column));
            call_addr(fn_address(&ski_jit_load_slot));
            value_store(slot_depth, x0);
            check_abort(x0);
            a.bind(done);
            pc += 3;
    };
    auto run_generic_a64_prelude_1 = [&](const ski::bc::Instr &ins, int depth) {
        (void)ins; (void)depth;
            const value_t *value = ir.consts[ins.b].value.get();
            a.mov(x0, asmjit::imm(fn_address(value)));
            value_store(depth, x0);
    };
    auto run_generic_a64_prelude_2 = [&](std::size_t &pc, int depth) {
        (void)pc; (void)depth;
            const ski::bc::SourceLoc call_loc =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const int argc = static_cast<int>(active_fused_global.argc);
            const int callee_depth = active_fused_global.stack_depth;
            const int args_depth = callee_depth + 1;
            const int call_depth = depth;
            const asmjit::Label slow_call = a.new_label();
            const asmjit::Label call_done = a.new_label();
            const asmjit::Label owned_call = a.new_label();
            frame_load(x10, -kTsOff);
            a.mov(x11, asmjit::imm(fn_address(&ir.call_ic[pc])));
            a.str(x11, ptr(x10, static_cast<int>(offsetof(
                                          ski::jit::thread_state,
                                          pending_direct_cache))));
            frame_load(x9, stack_off(callee_depth));
            a.cbnz(x9, owned_call);
            frame_load(x0, -kBorrowedCalleeOff);
            address_of(x1, stack_off(args_depth));
            a.mov(x2, asmjit::imm(argc));
            frame_load(x3, -kTsOff);
            a.mov(x4, asmjit::imm(active_fused_global.static_args));
            address_of(x5, stack_off(callee_depth));
            call_addr(fn_address(&ski_jit_global_call));
            a.mov(x10, asmjit::imm(fn_address(
                              &ski_jit_method_fallback_marker)));
            a.cmp(x0, x10);
            a.b(CondCode::kEQ, slow_call);
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            value_store(callee_depth, x0);
            check_abort(x0);
            a.b(call_done);

            a.bind(owned_call);
            value_load(x0, callee_depth);
            address_of(x1, stack_off(args_depth));
            a.mov(x2, asmjit::imm(argc));
            frame_load(x3, -kTsOff);
            a.mov(x4, asmjit::imm(active_fused_global.static_args));
            a.mov(x5, xzr);
            call_addr(fn_address(&ski_jit_direct_call));
            a.mov(x10, asmjit::imm(fn_address(
                              &ski_jit_method_fallback_marker)));
            a.cmp(x0, x10);
            a.b(CondCode::kEQ, slow_call);
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            value_store(callee_depth, x0);
            check_abort(x0);
            a.b(call_done);

            a.bind(slow_call);
            value_load(x0, callee_depth);
            address_of(x1, stack_off(args_depth));
            a.mov(x2, asmjit::imm(argc));
            a.mov(x3, asmjit::imm(call_loc.line));
            a.mov(x4, asmjit::imm(call_loc.column));
            call_addr(fn_address(&ski_jit_invoke));
            for (int i = callee_depth; i < call_depth; ++i)
                clear_slot(i);
            value_store(callee_depth, x0);
            frame_load(x0, -kTsOff);
            call_addr(fn_address(&ski_jit_control_needs_unwind));
            a.cbnz(w0, abort_label);
            value_load(x0, callee_depth);
            check_abort(x0);

            a.bind(call_done);
            active_fused_global.valid = false;
    };
    auto run_generic_a64_prelude_3 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth) {
        (void)pc; (void)ins; (void)loc; (void)depth;
            const std::string &method_name = ir.consts[ins.b].name;
            const int argc = static_cast<int>(active_fused_method.argc);
            const int receiver_depth = active_fused_method.stack_depth;
            const int args_depth = receiver_depth + 1;
            const int call_depth = depth;
            const asmjit::Label slow_method = a.new_label();
            const asmjit::Label method_done = a.new_label();
            frame_load(x9, -kTsOff);
            a.mov(w10, asmjit::imm((ins.flags & 1) ? 1 : 0));
            a.strb(w10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      store_back_expected))));
            frame_load(x0, -kBorrowedCalleeOff);
            a.mov(x1, asmjit::imm(fn_address(method_name.c_str())));
            address_of(x2, stack_off(args_depth));
            a.mov(x3, asmjit::imm(argc));
            a.mov(x4, asmjit::imm(fn_address(
                              &ir.call_method_ic[pc])));
            frame_load(x5, -kTsOff);
            {
                /* Registered callbacks use the native ABI; call them via the
                 * JIT-ABI wrapper where generated helper calls disagree
                 * (Windows). */
#if defined(_WIN32)
                const ski::jit::invoke_method_cached_borrowed_fn direct =
                    nullptr;
#else
                const ski::jit::invoke_method_cached_borrowed_fn direct =
                    ski::jit::invoke_method_cached_borrowed();
#endif
                if (direct)
                    call_addr(fn_address(direct));
                else
                    call_addr(fn_address(
                        &ski_jit_invoke_method_cached_borrowed));
            }
            a.mov(x10, asmjit::imm(fn_address(
                              &ski_jit_method_fallback_marker)));
            a.cmp(x0, x10);
            a.b(CondCode::kEQ, slow_method);
            for (int i = receiver_depth; i < call_depth; ++i)
                clear_slot(i);
            value_store(receiver_depth, x0);
            check_abort(x0);
            a.b(method_done);

            a.bind(slow_method);
            value_load(x0, receiver_depth);
            a.mov(x1, asmjit::imm(fn_address(method_name.c_str())));
            address_of(x2, stack_off(depth - argc));
            a.mov(x3, asmjit::imm(argc));
            a.mov(x4, asmjit::imm(loc.line));
            a.mov(x5, asmjit::imm(loc.column));
            a.mov(x6, asmjit::imm((ins.flags & 1) ? 1 : 0));
            call_addr(fn_address(&ski_jit_invoke_method));
            for (int i = receiver_depth; i < call_depth; ++i)
                clear_slot(i);
            value_store(receiver_depth, x0);
            frame_load(x0, -kTsOff);
            call_addr(fn_address(&ski_jit_control_needs_unwind));
            a.cbnz(w0, abort_label);
            value_load(x0, receiver_depth);
            check_abort(x0);

            a.bind(method_done);
            active_fused_method.valid = false;
    };
    auto run_generic_a64_prelude_4 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc) {
        (void)pc; (void)loc;
            const uint32_t raw_count =
                active_fused_global_literal.raw_count;
            const uint32_t count_flags =
                (active_fused_global_literal.count << 2) |
                (active_fused_global_literal.is_dict ? 2u : 0u) |
                (active_fused_global_literal.frozen ? 1u : 0u) |
                (active_fused_global_literal.borrow_dict_keys
                     ? 0x80000000u
                     : 0u);
            const int callee_depth =
                active_fused_global_literal.stack_depth;
            const int items_depth = callee_depth + 1;
            const ski::bc::SourceLoc call_loc =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            frame_load(x10, -kTsOff);
            a.mov(x11, asmjit::imm(fn_address(
                              &ir.call_ic[
                                  active_fused_global_literal.call_pc])));
            a.str(x11, ptr(x10, static_cast<int>(offsetof(
                                          ski::jit::thread_state,
                                          pending_direct_cache))));
            frame_load(x0, -kBorrowedCalleeOff);
            address_of(x1, stack_off(items_depth));
            a.mov(x2, asmjit::imm(count_flags));
            frame_load(x3, -kTsOff);
            a.mov(x4, asmjit::imm(pack_loc(loc)));
            a.mov(x5, asmjit::imm(pack_loc(call_loc)));
            call_addr(fn_address(&ski_jit_global_literal_call));
            for (int i = callee_depth;
                 i < callee_depth + 1 + static_cast<int>(raw_count); ++i)
                clear_slot(i);
            value_store(callee_depth, x0);
            check_abort(x0);
            pc += 1;
            active_fused_global_literal.valid = false;
    };
    auto run_generic_a64_prelude_5 = [&](std::size_t &pc, const JitFusedCmp &fused_cmp) {
        (void)pc; (void)fused_cmp;
            const int d = fused_cmp.stack_depth;
            const ski::bc::SourceLoc loc0 =
                pc < ir.locs.size() ? ir.locs[pc]
                                       : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc1 =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const ski::bc::SourceLoc loc2 =
                pc + 2 < ir.locs.size() ? ir.locs[pc + 2]
                                           : ski::bc::SourceLoc();
            const asmjit::Label slow = a.new_label();
            const asmjit::Label done = a.new_label();
            auto load_fast = [&](const JitCmpOperand &operand,
                                 const Gp &ptr_reg, const Gp &value_reg) {
                if (operand.kind == JitCmpOperand::ConstInt) {
                    a.mov(value_reg, asmjit::imm(operand.value));
                    return;
                }
                frame_load(ptr_reg,
                           operand.kind == JitCmpOperand::Slot
                               ? slot_off(operand.index)
                               : param_off(operand.index));
                a.cbz(ptr_reg, slow);
                a.ldr(w10, ptr(ptr_reg, 0));
                a.cmp(w10, asmjit::imm(T_int));
                a.b(CondCode::kNE, slow);
                a.ldr(value_reg,
                      ptr(ptr_reg, static_cast<int>(
                                       offsetof(int_value_t, value))));
            };
            load_fast(fused_cmp.left, x9, x12);
            load_fast(fused_cmp.right, x11, x13);
            clear_slot(d);
            clear_slot(d + 1);
            a.cmp(x12, x13);
            CondCode cond = CondCode::kNE;
            CondCode inverse = CondCode::kEQ;
            switch (fused_cmp.op) {
                case 1:
                    cond = CondCode::kGT;
                    inverse = CondCode::kLE;
                    break;
                case 2:
                    cond = CondCode::kLT;
                    inverse = CondCode::kGE;
                    break;
                case 3:
                    cond = CondCode::kNE;
                    inverse = CondCode::kEQ;
                    break;
                case 4:
                    cond = CondCode::kEQ;
                    inverse = CondCode::kNE;
                    break;
                case 5:
                    cond = CondCode::kGE;
                    inverse = CondCode::kLT;
                    break;
                case 6:
                    cond = CondCode::kLE;
                    inverse = CondCode::kGT;
                    break;
                default:
                    break;
            }
            a.b(fused_cmp.jump_true ? cond : inverse,
                target_label(fused_cmp.target));
            a.b(done);

            a.bind(slow);
            auto load_slow = [&](const JitCmpOperand &operand,
                                 const ski::bc::SourceLoc &src_loc,
                                 int target_depth) {
                switch (operand.kind) {
                    case JitCmpOperand::ConstInt:
                        a.mov(x0, asmjit::imm(operand.value));
                        call_addr(fn_address(&ski_jit_int));
                        value_store(target_depth, x0);
                        break;
                    case JitCmpOperand::Slot:
                        frame_load(x0, slot_off(operand.index));
                        a.mov(x1, asmjit::imm(src_loc.line));
                        a.mov(x2, asmjit::imm(src_loc.column));
                        call_addr(fn_address(&ski_jit_load_slot));
                        value_store(target_depth, x0);
                        check_abort(x0);
                        break;
                    case JitCmpOperand::Param:
                        frame_load(x0, param_off(operand.index));
                        call_addr(fn_address(&ski_jit_dup));
                        value_store(target_depth, x0);
                        check_abort(x0);
                        break;
                }
            };
            load_slow(fused_cmp.left, loc0, d);
            load_slow(fused_cmp.right, loc1, d + 1);
            a.mov(x0, asmjit::imm(fused_cmp.op));
            value_load(x1, d);
            value_load(x2, d + 1);
            a.sub(x3, x29, kStatusOff);
            a.mov(x4, asmjit::imm(loc2.line));
            a.mov(x5, asmjit::imm(loc2.column));
            call_addr(fn_address(&ski_jit_compare));
            clear_slot(d);
            clear_slot(d + 1);
            a.ldr(w9, ptr(x29, -kStatusOff));
            a.cbz(w9, abort_label);
            if (fused_cmp.jump_true)
                a.cbnz(w0, target_label(fused_cmp.target));
            else
                a.cbz(w0, target_label(fused_cmp.target));
            a.bind(done);
            pc += 2;
    };
    auto run_generic_a64_prelude_6 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc, const JitFusedTruthy &fused_truthy) {
        (void)pc; (void)loc; (void)fused_truthy;
            const int d = fused_truthy.stack_depth;
            const asmjit::Label slow = a.new_label();
            const asmjit::Label check_bool = a.new_label();
            const asmjit::Label check_null = a.new_label();
            const asmjit::Label have = a.new_label();
            const asmjit::Label done = a.new_label();
            frame_load(x9,
                       fused_truthy.operand.kind == JitCmpOperand::Slot
                           ? slot_off(fused_truthy.operand.index)
                           : param_off(fused_truthy.operand.index));
            a.cbz(x9, slow);
            a.ldr(w10, ptr(x9, 0));
            a.cmp(w10, asmjit::imm(T_int));
            a.b(CondCode::kNE, check_bool);
            a.ldr(x11, ptr(x9, static_cast<int>(
                                      offsetof(int_value_t, value))));
            a.cmp(x11, xzr);
            a.cset(w12, CondCode::kNE);
            a.ldrb(w10, ptr(x9, static_cast<int>(
                                      offsetof(int_value_t, interned))));
            a.cbnz(w10, have);
            frame_store(-kStatusOff, x12);
            a.mov(x0, x9);
            call_addr(fn_address(&ski_jit_free));
            frame_load(x12, -kStatusOff);
            a.b(have);
            a.bind(check_bool);
            a.ldr(w10, ptr(x9, 0));
            a.cmp(w10, asmjit::imm(T_bool));
            a.b(CondCode::kNE, check_null);
            a.ldrb(w12, ptr(x9, static_cast<int>(
                                      offsetof(bool_value_t, value))));
            a.b(have);
            a.bind(check_null);
            a.ldr(w10, ptr(x9, 0));
            a.cmp(w10, asmjit::imm(T_null));
            a.b(CondCode::kNE, slow);
            a.mov(x12, xzr);
            a.bind(have);
            clear_slot(d);
            if (fused_truthy.jump_true)
                a.cbnz(w12, target_label(fused_truthy.target));
            else
                a.cbz(w12, target_label(fused_truthy.target));
            a.b(done);

            a.bind(slow);
            if (fused_truthy.operand.kind == JitCmpOperand::Slot) {
                frame_load(x0, slot_off(fused_truthy.operand.index));
                a.mov(x1, asmjit::imm(loc.line));
                a.mov(x2, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_load_slot));
            } else {
                frame_load(x0, param_off(fused_truthy.operand.index));
                call_addr(fn_address(&ski_jit_dup));
            }
            value_store(d, x0);
            check_abort(x0);
            call_addr(fn_address(&ski_jit_truthy));
            clear_slot(d);
            if (fused_truthy.jump_true)
                a.cbnz(w0, target_label(fused_truthy.target));
            else
                a.cbz(w0, target_label(fused_truthy.target));
            a.bind(done);
            pc += 1;
    };
    auto run_generic_a64_prelude_7 = [&](std::size_t &pc, const ski::bc::SourceLoc &loc, const JitFusedLiteralCall &fused_literal) {
        (void)pc; (void)loc; (void)fused_literal;
            const ski::bc::SourceLoc call_loc =
                pc + 1 < ir.locs.size() ? ir.locs[pc + 1]
                                           : ski::bc::SourceLoc();
            const uint32_t count_flags =
                (fused_literal.count << 2) |
                (fused_literal.is_dict ? 2u : 0u) |
                (fused_literal.frozen ? 1u : 0u);
            frame_load(x10, -kTsOff);
            a.mov(x11, asmjit::imm(fn_address(
                              &ir.call_ic[fused_literal.call_pc])));
            a.str(x11, ptr(x10, static_cast<int>(offsetof(
                                          ski::jit::thread_state,
                                          pending_direct_cache))));
            value_load(x0, fused_literal.callee_depth);
            address_of(x1, stack_off(fused_literal.stack_depth -
                                     static_cast<int>(
                                         fused_literal.raw_count)));
            a.mov(x2, asmjit::imm(count_flags));
            frame_load(x3, -kTsOff);
            a.mov(x4, asmjit::imm(pack_loc(loc)));
            a.mov(x5, asmjit::imm(pack_loc(call_loc)));
            call_addr(fn_address(&ski_jit_literal_call));
            for (int i = fused_literal.callee_depth;
                 i < fused_literal.stack_depth; ++i)
                clear_slot(i);
            value_store(fused_literal.callee_depth, x0);
            check_abort(x0);
            pc += 1;
    };
    auto run_generic_a64_prelude_8 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth, const JitFusedGlobalCall &fused_global) {
        (void)pc; (void)ins; (void)loc; (void)depth; (void)fused_global;
            const ski::bc::GlobalAccessCacheEntry &cache =
                ir.global_ic[pc];
            const uint64_t cache_addr = fn_address(&cache);
            const asmjit::Label slow = a.new_label();
            const asmjit::Label hit = a.new_label();
            frame_load(x9, -kTsOff);
            a.ldr(x9, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state, ctx))));
            a.mov(x10, asmjit::imm(cache_addr));
            a.ldr(x11, ptr(x9, static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_scope_raw))));
            a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      owner))));
            a.cmp(x11, x12);
            a.b(CondCode::kNE, slow);
            a.ldr(x11, ptr(x9, static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_generation))));
            a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      generation))));
            a.cmp(x11, x12);
            a.b(CondCode::kNE, slow);
            a.ldr(x11, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      symbol))));
            a.cbz(x11, slow);
            a.ldrb(w12, ptr(x11, static_cast<int>(offsetof(
                                      struct symbol, is_uninitialized))));
            a.cbnz(w12, slow);
            a.ldr(x11, ptr(x11, static_cast<int>(offsetof(
                                      struct symbol, val))));
            a.cbz(x11, slow);
            frame_store(-kBorrowedCalleeOff, x11);
            a.b(hit);
            a.bind(slow);
            a.mov(x0, asmjit::imm(fn_address(&ir)));
            a.mov(x1, asmjit::imm(ins.a));
            a.mov(x2, asmjit::imm(ins.b));
            a.mov(x3, asmjit::imm(cache_addr));
            a.mov(x4, asmjit::imm(loc.line));
            a.mov(x5, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_global_borrowed));
            frame_store(-kBorrowedCalleeOff, x0);
            a.bind(hit);
            frame_load(x0, -kBorrowedCalleeOff);
            check_abort(x0);
            clear_slot(depth);
            active_fused_global = fused_global;
    };
    auto run_generic_a64_prelude_9 = [&](std::size_t &pc, const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, const JitFusedGlobalLiteralCall &fused_global_literal) {
        (void)pc; (void)ins; (void)loc; (void)fused_global_literal;
            const ski::bc::GlobalAccessCacheEntry &cache =
                ir.global_ic[pc];
            const uint64_t cache_addr = fn_address(&cache);
            const asmjit::Label slow = a.new_label();
            const asmjit::Label hit = a.new_label();
            frame_load(x9, -kTsOff);
            a.ldr(x9, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state, ctx))));
            a.mov(x10, asmjit::imm(cache_addr));
            a.ldr(x11, ptr(x9, static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_scope_raw))));
            a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      owner))));
            a.cmp(x11, x12);
            a.b(CondCode::kNE, slow);
            a.ldr(x11, ptr(x9, static_cast<int>(
                                      offsetof(eval_context, scopes) +
                                      offsetof(scope_context,
                                               global_generation))));
            a.ldr(x12, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      generation))));
            a.cmp(x11, x12);
            a.b(CondCode::kNE, slow);
            a.ldr(x11, ptr(x10, static_cast<int>(offsetof(
                                      ski::bc::GlobalAccessCacheEntry,
                                      symbol))));
            a.cbz(x11, slow);
            a.ldrb(w12, ptr(x11, static_cast<int>(offsetof(
                                      struct symbol, is_uninitialized))));
            a.cbnz(w12, slow);
            a.ldr(x11, ptr(x11, static_cast<int>(offsetof(
                                      struct symbol, val))));
            a.cbz(x11, slow);
            frame_store(-kBorrowedCalleeOff, x11);
            a.b(hit);
            a.bind(slow);
            a.mov(x0, asmjit::imm(fn_address(&ir)));
            a.mov(x1, asmjit::imm(ins.a));
            a.mov(x2, asmjit::imm(ins.b));
            a.mov(x3, asmjit::imm(cache_addr));
            a.mov(x4, asmjit::imm(loc.line));
            a.mov(x5, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_global_borrowed));
            frame_store(-kBorrowedCalleeOff, x0);
            a.bind(hit);
            frame_load(x0, -kBorrowedCalleeOff);
            check_abort(x0);
            active_fused_global_literal = fused_global_literal;
    };
    auto run_generic_a64_prelude_10 = [&](const ski::bc::Instr &ins, const ski::bc::SourceLoc &loc, int depth, const JitFusedMethodCall &fused_method) {
        (void)ins; (void)loc; (void)depth; (void)fused_method;
            const asmjit::Label missing = a.new_label();
            const asmjit::Label ready = a.new_label();
            frame_load(x9, slot_off(ins.b));
            clear_slot(depth);
            a.cbz(x9, missing);
            frame_store(-kBorrowedCalleeOff, x9);
            a.b(ready);
            a.bind(missing);
            a.mov(x0, xzr);
            a.mov(x1, asmjit::imm(loc.line));
            a.mov(x2, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_load_slot));
            a.b(abort_label);
            a.bind(ready);
            active_fused_method = fused_method;
    };

    for (size_t pc = 0; pc < ir.code.size(); ++pc) {
        a.bind(labels[pc]);
        if (poll_at[pc]) {
            const asmjit::Label poll_ok = a.new_label();
            frame_load(x9, -kTsOff);
            a.ldr(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.sub(x10, x10, asmjit::imm(1));
            a.str(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.cbnz(x10, poll_ok);
            a.mov(x10, asmjit::imm(32));
            a.str(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.mov(x0, x9);
            call_addr(fn_address(&ski_jit_poll));
            a.cbnz(w0, abort_label);
            a.bind(poll_ok);
        }
        if (pc < slot_copy_elisions.size() &&
            slot_copy_elisions[pc].src_slot != UINT32_MAX) {
            run_generic_a64_prelude_0(pc);
            continue;
        }
        const int depth = ir.stack_depth[pc];
        if (depth < 0)
            continue;

        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc();
        if (active_fused_global_literal.valid &&
            active_fused_global_literal.borrow_dict_keys &&
            pc >= active_fused_global_literal.item_start_pc &&
            pc < active_fused_global_literal.literal_pc &&
            ((pc - active_fused_global_literal.item_start_pc) % 2u) == 0) {
            run_generic_a64_prelude_1(ins, depth);
            continue;
        }
        if (active_fused_global.valid &&
            pc == active_fused_global.call_pc) {
            run_generic_a64_prelude_2(pc, depth);
            continue;
        }
        if (active_fused_method.valid &&
            pc == active_fused_method.call_pc) {
            run_generic_a64_prelude_3(pc, ins, loc, depth);
            continue;
        }
        if (active_fused_global_literal.valid &&
            pc == active_fused_global_literal.literal_pc) {
            run_generic_a64_prelude_4(pc, loc);
            continue;
        }
        const JitFusedCmp fused_cmp =
            jit_detect_fused_cmp(ir, pc, cmp_targets);
        if (fused_cmp.valid) {
            run_generic_a64_prelude_5(pc, fused_cmp);
            continue;
        }
        const JitFusedTruthy fused_truthy =
            jit_detect_fused_truthy(ir, pc, cmp_targets);
        if (fused_truthy.valid) {
            run_generic_a64_prelude_6(pc, loc, fused_truthy);
            continue;
        }
        const JitFusedLiteralCall fused_literal =
            jit_detect_fused_literal_call(ir, pc, cmp_targets);
        if (fused_literal.valid) {
            run_generic_a64_prelude_7(pc, loc, fused_literal);
            continue;
        }
        const JitFusedGlobalCall fused_global =
            jit_detect_fused_global_call(ir, pc, cmp_targets);
        if (fused_global.valid) {
            run_generic_a64_prelude_8(pc, ins, loc, depth, fused_global);
            continue;
        }
        const JitFusedGlobalLiteralCall fused_global_literal =
            jit_detect_fused_global_literal_call(ir, pc, cmp_targets);
        if (fused_global_literal.valid) {
            run_generic_a64_prelude_9(pc, ins, loc, fused_global_literal);
            continue;
        }
        const JitFusedMethodCall fused_method =
            jit_detect_fused_method_call(ir, pc, cmp_targets);
        if (fused_method.valid) {
            run_generic_a64_prelude_10(ins, loc, depth, fused_method);
            continue;
        }
        size_t skip_next_pc = 0;
        const ski::bc::Op op =
            static_cast<ski::bc::Op>(ins.op);
        switch (generic_a64_emit_group(op)) {
            case 0:
                emit_generic_a64_0(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 1:
                emit_generic_a64_1(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 2:
                emit_generic_a64_2(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 3:
                emit_generic_a64_3(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 4:
                emit_generic_a64_4(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 5:
                emit_generic_a64_5(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 6:
                emit_generic_a64_6(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 7:
                emit_generic_a64_7(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 8:
                emit_generic_a64_8(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 9:
                emit_generic_a64_9(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 10:
                emit_generic_a64_10(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 11:
                emit_generic_a64_11(pc, ins, op, depth, loc, skip_next_pc);
                break;
            case 12:
                emit_generic_a64_12(pc, ins, op, depth, loc, skip_next_pc);
                break;
            default:
                a.b(abort_label);
                break;
                }

        if (skip_next_pc)
            pc += skip_next_pc;
    }

    a.bind(end_label);
    if (top_level) {
        const int final_depth =
            ir.stack_depth.size() > ir.code.size()
                ? ir.stack_depth[ir.code.size()]
                : -1;
        if (final_depth > 0) {
            const int value_depth = final_depth - 1;
            frame_load(x9, stack_off(value_depth));
            frame_store(-kResultOff, x9);
            clear_slot(value_depth);
        } else {
            call_addr(fn_address(&ski_jit_null));
            frame_store(-kResultOff, x0);
        }
    } else {
        call_addr(fn_address(&ski_jit_null));
        frame_store(-kResultOff, x0);
    }
    a.b(epilogue_label);

    a.bind(abort_label);
    if (ir.uses_handlers) {
        const asmjit::Label no_handler = a.new_label();
        frame_load(x0, -kTsOff);
        a.ldr(x1, ptr(x0, static_cast<int>(offsetof(
                              ski::jit::thread_state,
                              frame_handler_mark))));
        call_addr(fn_address(&ski_jit_unwind));
        a.mov(x9, asmjit::imm(static_cast<int64_t>(-1)));
        a.cmp(x0, x9);
        a.b(CondCode::kEQ, no_handler);
        for (size_t i = 0; i < handler_targets.size(); ++i) {
            a.mov(x9, asmjit::imm(handler_targets[i]));
            a.cmp(x0, x9);
            a.b(CondCode::kEQ, handler_dispatch[i]);
        }
        a.b(no_handler);

        for (size_t i = 0; i < handler_targets.size(); ++i) {
            a.bind(handler_dispatch[i]);
            const uint32_t target = handler_targets[i];
            const int target_depth = handler_depths[i];
            const int start = target_depth - 1;
            if (target < labels.size() && start >= 0 &&
                start < static_cast<int>(ir.max_stack)) {
                const uint32_t count =
                    ir.max_stack - static_cast<uint32_t>(start);
                address_of(x0, stack_off(start));
                a.mov(x1, asmjit::imm(count));
                call_addr(fn_address(&ski_jit_drop_slots));
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_take_unwind_value));
                frame_store(stack_off(start), x0);
            } else {
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_take_unwind_value));
                call_addr(fn_address(&ski_jit_free));
            }
            a.b(target_label(target));
        }
        a.bind(no_handler);
    }
    a.str(xzr, ptr(x29, -kResultOff));

    a.bind(epilogue_label);
    if (ir.uses_defers) {
        const asmjit::Label defer_done = a.new_label();
        frame_load(x0, -kTsOff);
        call_addr(fn_address(&ski_jit_run_frame_defers));
        a.cbz(w0, defer_done);
        a.str(xzr, ptr(x29, -kResultOff));
        a.bind(defer_done);
    }
    if (ir.checks_return_type && !ir.returns_exact) {
        const asmjit::Label ret_done = a.new_label();
        frame_load(x0, -kDefOff);
        a.cbz(x0, ret_done);
        a.sub(x1, x29, kResultOff);
        call_addr(fn_address(&ski_jit_coerce_return));
        a.bind(ret_done);
    }
    if (ir.may_need_type_env) {
        const asmjit::Label env_done = a.new_label();
        frame_load(x0, -kTypeEnvMarkOff);
        a.mov(x9, asmjit::imm(static_cast<int64_t>(-1)));
        a.cmp(x0, x9);
        a.b(CondCode::kEQ, env_done);
        call_addr(fn_address(&ski_jit_type_env_restore));
        a.bind(env_done);
    }
    if (!simple_epilogue) {
        frame_load(x0, -kTsOff);
        frame_load(x1, -kRootMarkOff);
        call_addr(fn_address(&ski_jit_pop_roots));
    }
    if (ir.has_closures || ir.uses_defers) {
        frame_load(x0, -kTsOff);
        frame_load(x1, -kCellMarkOff);
        call_addr(fn_address(&ski_jit_close_cells));
    }
    if (ir.uses_handlers) {
        frame_load(x0, -kTsOff);
        a.ldr(x1, ptr(x0, static_cast<int>(offsetof(
                               ski::jit::thread_state, frame_handler_mark))));
        call_addr(fn_address(ski_jit_discard_handlers));
    }
    if (simple_epilogue) {
        frame_load(x0, -kTsOff);
        address_of(x1, -values_low);
        a.mov(x2, asmjit::imm(value_count));
        frame_load(x3, -kRootMarkOff);
        call_addr(fn_address(&ski_jit_finish_frame));
    } else {
        frame_load(x0, -kTsOff);
        address_of(x1, -values_low);
        a.mov(x2, asmjit::imm(value_count));
        call_addr(fn_address(&ski_jit_cleanup));
    }
    frame_load(x0, -kResultOff);
    a.mov(sp, x29);
    a.ldp(x29, x30, ptr(sp, 0));
    a.add(sp, sp, 16);
    a.ret(x30);

    if (dump) {
        std::fprintf(stderr, "[jit] compile %s\n%s\n",
                     ir.name.empty() ? "<anonymous>" : ir.name.c_str(),
                     logger.data());
    }

    void (*entry)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(runtime_state().mutex);
        asmjit::Error err = rt.add(&entry, &code);
        if (err != asmjit::kErrorOk) {
            if (read_bool_env("SKI_JIT_DEBUG", false))
                std::fprintf(stderr, "[jit] asmjit error: %s\n",
                             asmjit::stringify_error(err));
            return nullptr;
        }
    }

    JitCode *result = new JitCode;
    result->ir = &ir;
    result->runtime = &rt;
    result->entry = entry;
    result->size = code.code_size();
    result->top_level = top_level;
    return result;
}

/* AArch64 counterpart of the dedicated unboxed scalar JIT entry. */
JitCode *compile_scalar(const ski::bc::BytecodeIr &ir,
                        void (*fallback_entry)()) {
    using namespace asmjit::a64;
    using SK = ski::bc::ScalarKind;
    if (!can_compile_scalar(ir, false, false))
        return nullptr;
    const ski::bc::ScalarPlan &plan = ir.scalar_plan;

    asmjit::JitRuntime &rt = runtime_state().runtime;
    asmjit::CodeHolder code;
    if (code.init(rt.environment(), rt.cpu_features()) != asmjit::kErrorOk)
        return nullptr;
    asmjit::StringLogger logger;
    const bool dump = read_bool_env("SKI_JIT_DUMP", false);
    if (dump)
        code.set_logger(&logger);
    Assembler a(&code);

    const std::size_t code_size = ir.code.size();
    std::vector<asmjit::Label> labels(code_size);
    for (asmjit::Label &label : labels)
        label = a.new_label();
    const asmjit::Label end_label = a.new_label();
    const asmjit::Label abort_label = a.new_label();
    const asmjit::Label epilogue_label = a.new_label();
    const asmjit::Label fallback_label = a.new_label();

    std::vector<bool> poll_at(code_size, false);
    for (std::size_t pc = 0; pc < code_size; ++pc) {
        const ski::bc::Instr &ins = ir.code[pc];
        switch (static_cast<ski::bc::Op>(ins.op)) {
            case ski::bc::Op::Jump:
            case ski::bc::Op::CmpJump:
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue:
                if (ins.b < labels.size() && ins.b <= pc)
                    poll_at[ins.b] = true;
                break;
            case ski::bc::Op::TailCall:
                if (!ir.code.empty())
                    poll_at[0] = true;
                break;
            default:
                break;
        }
    }

    std::vector<jit_scalar_direct_site> direct_sites;
    if (!analyze_jit_scalar_direct_sites(ir, direct_sites))
        return nullptr;
    bool has_self_calls = false;
    for (const ski::bc::Instr &ins : ir.code) {
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        if (op != ski::bc::Op::LoadGlobal && op != ski::bc::Op::LoadName &&
            op != ski::bc::Op::Call && op != ski::bc::Op::TailCall)
            continue;
        if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0) {
            has_self_calls = true;
            break;
        }
    }
    /* Every scalar function gets the boxed wrapper plus the internal unboxed
     * ABI so direct scalar callers can invoke it without boxing. */
    const bool recursive = true;
    const asmjit::Label internal_entry = a.new_label();

    uint32_t method_fields = 0;
    const bool flattened_method =
        ski::bc::scalar_plan_flattened_method(
            ir, plan, method_fields);
    const uint32_t nparams = static_cast<uint32_t>(plan.params.size());
    const uint32_t nslots =
        static_cast<uint32_t>(ir.slots.size());
    const uint32_t max_stack = ir.max_stack;
    const uint32_t raw_arg_count = nparams > 0 ? nparams : 1;
    uint32_t max_call_args = nparams;
    for (const jit_scalar_direct_site &site : direct_sites) {
        const uint32_t param_count =
            static_cast<uint32_t>(site.desc->scalar_param_kinds.size());
        if (param_count > max_call_args)
            max_call_args = param_count;
    }
    const bool has_calls = has_self_calls || !direct_sites.empty();
    const uint32_t scratch_count =
        has_calls ? max_call_args + 1 : kScalarScratchSlots;
    const uint32_t out_scratch_index = has_calls ? max_call_args : 0;
    const uint32_t direct_base_index =
        nparams + nslots + max_stack + scratch_count;
    const uint32_t value_count = nparams + nslots + max_stack +
                                 scratch_count +
                                 static_cast<uint32_t>(direct_sites.size()) * 2;
    if (value_count > 512)
        return nullptr;
    const int values_low = kHeaderSize + static_cast<int>(value_count) * 8;
    const int frame_size = (values_low + 15) & ~15;

    auto value_off = [&](uint32_t index) -> int {
        return -values_low + static_cast<int>(index) * 8;
    };
    auto param_off = [&](uint32_t index) -> int {
        return value_off(index);
    };
    auto ir_param_index = [&](uint32_t ir_index) -> uint32_t {
        if (!flattened_method)
            return ir_index;
        if (ir_index == 0 || ir_index >= ir.nparams)
            return UINT32_MAX;
        return method_fields + ir_index - 1;
    };
    auto slot_off = [&](uint32_t index) -> int {
        return value_off(nparams + index);
    };
    auto stack_off = [&](int depth) -> int {
        return value_off(nparams + nslots + static_cast<uint32_t>(depth));
    };
    auto scratch_off = [&](uint32_t index) -> int {
        return value_off(nparams + nslots + max_stack + index);
    };
    auto direct_entry_off = [&](size_t index) -> int {
        return value_off(direct_base_index +
                         static_cast<uint32_t>(index) * 2);
    };
    auto direct_def_off = [&](size_t index) -> int {
        return value_off(direct_base_index +
                         static_cast<uint32_t>(index) * 2 + 1);
    };
    std::vector<int> direct_site_at_pc(code_size, -1);
    for (size_t i = 0; i < direct_sites.size(); ++i)
        direct_site_at_pc[direct_sites[i].call_pc] = static_cast<int>(i);
    const int tail_entry_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, entry));
    const int tail_def_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, def));
    const int tail_args_off = static_cast<int>(
        offsetof(ski::jit::scalar_tail_request, args));
    auto target_label = [&](uint32_t target) -> asmjit::Label {
        return target < labels.size() ? labels[target] : end_label;
    };
    auto call_addr = [&](uint64_t address) {
        a.mov(x16, asmjit::imm(address));
        a.blr(x16);
    };
    auto address_of = [&](const Gp &reg, int off) {
        const uint64_t magnitude =
            static_cast<uint64_t>(-static_cast<int64_t>(off));
        if (magnitude <= 4095) {
            a.sub(reg, x29, asmjit::imm(magnitude));
        } else {
            a.mov(x16, asmjit::imm(magnitude));
            a.sub(reg, x29, x16);
        }
    };
    auto frame_load = [&](const Gp &reg, int off) {
        if (off >= -256) {
            a.ldr(reg, ptr(x29, off));
        } else {
            address_of(x15, off);
            a.ldr(reg, ptr(x15, 0));
        }
    };
    auto frame_store = [&](int off, const Gp &reg) {
        if (off >= -256) {
            a.str(reg, ptr(x29, off));
        } else {
            address_of(x15, off);
            a.str(reg, ptr(x15, 0));
        }
    };
    auto w_load = [&](const Gp &reg, int off) {
        if (off >= -256) {
            a.ldr(reg, ptr(x29, off));
        } else {
            address_of(x14, off);
            a.ldr(reg, ptr(x14, 0));
        }
    };
    auto w_store = [&](int off, const Gp &reg) {
        if (off >= -256) {
            a.str(reg, ptr(x29, off));
        } else {
            address_of(x14, off);
            a.str(reg, ptr(x14, 0));
        }
    };
    auto w_addr = [&](const Gp &reg, int off) {
        const uint64_t magnitude =
            static_cast<uint64_t>(-static_cast<int64_t>(off));
        if (magnitude <= 4095) {
            a.sub(reg, x29, asmjit::imm(magnitude));
        } else {
            a.mov(x16, asmjit::imm(magnitude));
            a.sub(reg, x29, x16);
        }
    };

    if (recursive) {
        struct guard_site {
            uint32_t slot = 0;
            uint32_t name = 0;
        };
        std::vector<guard_site> guards;
        for (const ski::bc::Instr &ins : ir.code) {
            const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
            if (op != ski::bc::Op::LoadGlobal &&
                op != ski::bc::Op::LoadName)
                continue;
            if ((ins.flags & ski::bc::kInstrFlagScalarSelfCall) == 0)
                continue;
            if (ins.b >= ir.consts.size())
                return nullptr;
            bool duplicate = false;
            for (const guard_site &existing : guards) {
                if (existing.slot == ins.a &&
                    existing.name == ins.b) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                guards.push_back(
                    {static_cast<uint32_t>(ins.a),
                     static_cast<uint32_t>(ins.b)});
        }

        uint32_t w_slot_count = 0;
        auto w_alloc = [&]() {
            return -8 * static_cast<int>(++w_slot_count);
        };
        const int w_ts = w_alloc();
        const int w_def = w_alloc();
        const int w_args = w_alloc();
        const int w_argc = w_alloc();
        const int w_out = w_alloc();
        const int w_raw_base =
            -8 * static_cast<int>(w_slot_count + raw_arg_count);
        const int w_frame_size =
            (8 * static_cast<int>(w_slot_count + raw_arg_count) + 15) & ~15;

        const asmjit::Label wrapper_fail = a.new_label();
        const asmjit::Label wrapper_epilogue = a.new_label();
        const asmjit::Label wrapper_tail_loop = a.new_label();
        const asmjit::Label wrapper_status_ready = a.new_label();

        /* Boxed recursive entry wrapper. */
        a.sub(sp, sp, 16);
        a.stp(x29, x30, ptr(sp, 0));
        a.mov(x29, sp);
        for (int remaining = w_frame_size; remaining > 0;) {
            const int chunk = std::min(remaining, 4080);
            a.sub(sp, sp, asmjit::imm(chunk));
            remaining -= chunk;
        }
        w_store(w_ts, x0);
        w_store(w_def, x1);
        w_store(w_args, x2);
        w_store(w_argc, x3);
        w_load(x9, w_argc);
        a.cmp(x9, asmjit::imm(ir.nparams));
        a.b(CondCode::kNE, fallback_label);
        if (ir.nparams > 0) {
            w_load(x9, w_args);
            a.cbz(x9, fallback_label);
        }
        if (flattened_method) {
            w_load(x9, w_args);
            a.ldr(x0, ptr(x9, 0));
            a.cbz(x0, fallback_label);
            a.mov(x1, asmjit::imm(
                           static_cast<uint64_t>(
                               reinterpret_cast<uintptr_t>(&ir))));
            w_addr(x2, w_raw_base);
            call_addr(fn_address(&ski_jit_scalar_method_receiver));
            a.cbz(w0, fallback_label);
        }
        for (uint32_t i = flattened_method ? 1u : 0u;
             i < ir.nparams; ++i) {
            const uint32_t flat =
                flattened_method ? method_fields + i - 1 : i;
            w_load(x9, w_args);
            a.ldr(x10, ptr(x9, static_cast<int>(i) * 8));
            a.cbz(x10, fallback_label);
            a.ldr(w11, ptr(x10, 0));
            a.cmp(w11, asmjit::imm(
                           scalar_expected_value_type(
                               plan.params[flat].kind)));
            a.b(CondCode::kNE, fallback_label);
        }
        for (const guard_site &guard : guards) {
            w_load(x0, w_def);
            a.mov(x1, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(x2, asmjit::imm(guard.slot));
            a.mov(x3, asmjit::imm(guard.name));
            call_addr(fn_address(&ski_jit_scalar_self_guard));
            a.cbz(w0, fallback_label);
        }
        for (const jit_scalar_direct_site &site : direct_sites) {
            w_load(x0, w_def);
            a.mov(x1, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(x2, asmjit::imm(site.load_slot));
            a.mov(x3, asmjit::imm(site.name_index));
            a.mov(x4, asmjit::imm(site.signature));
            call_addr(fn_address(&ski_jit_scalar_direct_guard));
            a.cbz(w0, fallback_label);
        }
        for (uint32_t i = flattened_method ? 1u : 0u;
             i < ir.nparams; ++i) {
            const uint32_t flat =
                flattened_method ? method_fields + i - 1 : i;
            w_load(x9, w_args);
            a.ldr(x10, ptr(x9, static_cast<int>(i) * 8));
            switch (plan.params[flat].kind) {
                case SK::Int:
                    a.ldr(x10, ptr(x10, static_cast<int>(
                                            offsetof(int_value_t, value))));
                    break;
                case SK::Float:
                    a.ldr(x10, ptr(x10, static_cast<int>(
                                            offsetof(float_value_t, value))));
                    break;
                case SK::Bool:
                    a.ldrb(w10, ptr(x10, static_cast<int>(
                                             offsetof(bool_value_t, value))));
                    break;
                case SK::Char:
                    a.ldr(w10, ptr(x10, static_cast<int>(
                                            offsetof(char_value_t, value))));
                    break;
                case SK::Byte:
                    a.ldr(w10, ptr(x10, static_cast<int>(
                                            offsetof(byte_value_t, value))));
                    break;
                default:
                    return nullptr;
            }
            w_store(w_raw_base + static_cast<int>(flat) * 8, x10);
        }
        if (ir.nparams > 0) {
            w_load(x0, w_args);
            a.mov(x1, asmjit::imm(ir.nparams));
            call_addr(fn_address(&ski_jit_drop_slots));
        }
        w_load(x0, w_ts);
        w_load(x1, w_def);
        w_addr(x2, w_raw_base);
        w_addr(x3, w_out);
        a.bl(internal_entry);
        a.cmp(w0, asmjit::imm(2));
        a.b(CondCode::kNE, wrapper_status_ready);
        a.bind(wrapper_tail_loop);
        w_load(x0, w_ts);
        call_addr(fn_address(&ski_jit_scalar_tail_take));
        a.cbz(x0, wrapper_fail);
        a.mov(x9, x0);
        w_load(x0, w_ts);
        a.ldr(x1, ptr(x9, tail_def_off));
        a.add(x2, x9, asmjit::imm(tail_args_off));
        w_addr(x3, w_out);
        a.ldr(x9, ptr(x9, tail_entry_off));
        a.blr(x9);
        a.cmp(w0, asmjit::imm(2));
        a.b(CondCode::kEQ, wrapper_tail_loop);
        a.bind(wrapper_status_ready);
        a.cbz(w0, wrapper_fail);
        w_load(x1, w_out);
        a.mov(x0, asmjit::imm(
                       static_cast<int>(plan.return_kind)));
        call_addr(fn_address(&ski_jit_scalar_box));
        a.cbz(x0, wrapper_epilogue);
        w_store(w_out, x0);
        if (ir.checks_return_type && !ir.returns_exact) {
            const asmjit::Label ret_done = a.new_label();
            w_load(x0, w_def);
            a.cbz(x0, ret_done);
            w_addr(x1, w_out);
            call_addr(fn_address(&ski_jit_coerce_return));
            a.bind(ret_done);
        }
        w_load(x0, w_out);
        a.b(wrapper_epilogue);

        a.bind(wrapper_fail);
        a.mov(x0, xzr);
        a.bind(wrapper_epilogue);
        a.mov(sp, x29);
        a.ldp(x29, x30, ptr(sp, 0));
        a.add(sp, sp, 16);
        a.ret(x30);

        a.bind(fallback_label);
        w_load(x0, w_ts);
        w_load(x1, w_def);
        w_load(x2, w_args);
        w_load(x3, w_argc);
        a.mov(x16, asmjit::imm(
                       static_cast<uint64_t>(
                           reinterpret_cast<uintptr_t>(fallback_entry))));
        a.mov(sp, x29);
        a.ldp(x29, x30, ptr(sp, 0));
        a.add(sp, sp, 16);
        a.br(x16);

        /* Internal unboxed entry:
         *   int entry(thread_state *ts, function_def *def,
         *             uint64_t *raw_args, uint64_t *out) */
        a.bind(internal_entry);
        a.sub(sp, sp, 16);
        a.stp(x29, x30, ptr(sp, 0));
        a.mov(x29, sp);
        for (int remaining = frame_size; remaining > 0;) {
            const int chunk = std::min(remaining, 4080);
            a.sub(sp, sp, asmjit::imm(chunk));
            remaining -= chunk;
        }
        frame_store(-kTsOff, x0);
        frame_store(-kDefOff, x1);
        frame_store(-kScalarOutOff, x3);
        a.str(xzr, ptr(x29, -kResultOff));
        a.str(xzr, ptr(x29, -kStatusOff));
        a.mov(x9, asmjit::imm(static_cast<int64_t>(-1)));
        frame_store(-kRootMarkOff, x9);
        frame_store(-kCellMarkOff, x9);
        frame_store(-kHandlerMarkOff, x9);
        for (uint32_t i = 0; i < value_count; ++i)
            frame_store(value_off(i), xzr);
        for (uint32_t i = 0; i < nparams; ++i) {
            a.ldr(x10, ptr(x2, static_cast<int>(i) * 8));
            frame_store(param_off(i), x10);
        }
        frame_load(x0, -kTsOff);
        frame_load(x1, -kDefOff);
        a.mov(x2, xzr);
        a.mov(x3, xzr);
        address_of(x4, -values_low);
        a.mov(x5, xzr);
        call_addr(fn_address(&ski_jit_enter_frame));
        a.cbz(w0, abort_label);
        for (size_t i = 0; i < direct_sites.size(); ++i) {
            const jit_scalar_direct_site &site = direct_sites[i];
            frame_load(x0, -kDefOff);
            a.mov(x1, asmjit::imm(static_cast<uint64_t>(
                            reinterpret_cast<uintptr_t>(&ir))));
            a.mov(x2, asmjit::imm(site.load_slot));
            a.mov(x3, asmjit::imm(site.name_index));
            a.mov(x4, asmjit::imm(site.signature));
            w_addr(x5, direct_def_off(i));
            call_addr(fn_address(&ski_jit_scalar_direct_resolve));
            a.cbz(x0, abort_label);
            frame_store(direct_entry_off(i), x0);
        }
    } else {
        /* Entry guard. */
        a.cmp(x3, asmjit::imm(nparams));
        a.b(CondCode::kNE, fallback_label);
        if (nparams > 0)
            a.cbz(x2, fallback_label);
        for (uint32_t i = 0; i < nparams; ++i) {
            a.ldr(x9, ptr(x2, static_cast<int>(i) * 8));
            a.cbz(x9, fallback_label);
            a.ldr(w10, ptr(x9, 0));
            a.cmp(w10, asmjit::imm(
                           scalar_expected_value_type(
                               plan.params[i].kind)));
            a.b(CondCode::kNE, fallback_label);
        }

        /* Prologue. */
        a.sub(sp, sp, 16);
        a.stp(x29, x30, ptr(sp, 0));
        a.mov(x29, sp);
        for (int remaining = frame_size; remaining > 0;) {
            const int chunk = std::min(remaining, 4080);
            a.sub(sp, sp, asmjit::imm(chunk));
            remaining -= chunk;
        }
        frame_store(-kTsOff, x0);
        frame_store(-kDefOff, x1);
        a.str(xzr, ptr(x29, -kResultOff));
        a.str(xzr, ptr(x29, -kStatusOff));
        a.mov(x9, asmjit::imm(static_cast<int64_t>(-1)));
        frame_store(-kRootMarkOff, x9);
        frame_store(-kCellMarkOff, x9);
        frame_store(-kHandlerMarkOff, x9);
        for (uint32_t i = 0; i < value_count; ++i)
            frame_store(value_off(i), xzr);
        for (uint32_t i = 0; i < nparams; ++i) {
            const SK kind = plan.params[i].kind;
            a.ldr(x9, ptr(x2, static_cast<int>(i) * 8));
            switch (kind) {
                case SK::Int:
                    a.ldr(x10, ptr(x9, static_cast<int>(
                                           offsetof(int_value_t, value))));
                    break;
                case SK::Float:
                    a.ldr(x10, ptr(x9, static_cast<int>(
                                           offsetof(float_value_t, value))));
                    break;
                case SK::Bool:
                    a.ldrb(w10, ptr(x9, static_cast<int>(
                                          offsetof(bool_value_t, value))));
                    break;
                case SK::Char:
                    a.ldr(w10, ptr(x9, static_cast<int>(
                                          offsetof(char_value_t, value))));
                    break;
                case SK::Byte:
                    a.ldr(w10, ptr(x9, static_cast<int>(
                                          offsetof(byte_value_t, value))));
                    break;
                default:
                    return nullptr;
            }
            frame_store(param_off(i), x10);
        }
        frame_load(x0, -kTsOff);
        frame_load(x1, -kDefOff);
        address_of(x4, -values_low);
        a.mov(x5, xzr);
        call_addr(fn_address(&ski_jit_enter_frame));
        a.cbz(w0, abort_label);
    }

    auto load_operand = [&](const Gp &reg, bool is_const, uint64_t bits,
                            int off) {
        if (is_const)
            a.mov(reg, asmjit::imm(bits));
        else
            frame_load(reg, off);
    };

    auto invert_cond = [](CondCode cond) -> CondCode {
        switch (cond) {
            case CondCode::kEQ: return CondCode::kNE;
            case CondCode::kNE: return CondCode::kEQ;
            case CondCode::kGT: return CondCode::kLE;
            case CondCode::kLE: return CondCode::kGT;
            case CondCode::kLT: return CondCode::kGE;
            case CondCode::kGE: return CondCode::kLT;
            case CondCode::kHI: return CondCode::kLS;
            case CondCode::kLS: return CondCode::kHI;
            case CondCode::kHS: return CondCode::kLO;
            case CondCode::kLO: return CondCode::kHS;
            default: return CondCode::kNE;
        }
    };

    auto signed_cond_for_code = [](int code) -> CondCode {
        switch (code) {
            case 1: return CondCode::kGT;
            case 2: return CondCode::kLT;
            case 3: return CondCode::kNE;
            case 4: return CondCode::kEQ;
            case 5: return CondCode::kGE;
            case 6: return CondCode::kLE;
            default: return CondCode::kNE;
        }
    };

    auto compare_code_for_op = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::CmpGt: return 1;
            case ski::bc::Op::CmpLt: return 2;
            case ski::bc::Op::CmpNe: return 3;
            case ski::bc::Op::CmpEq: return 4;
            case ski::bc::Op::CmpGe: return 5;
            case ski::bc::Op::CmpLe: return 6;
            default: return 0;
        }
    };

    auto emit_compare_to_reg = [&](int code, SK lhs_kind, SK rhs_kind,
                                   int lhs_off, int rhs_off) {
        frame_load(x9, lhs_off);
        frame_load(x10, rhs_off);
        if (lhs_kind == SK::Float || rhs_kind == SK::Float) {
            a.fmov(d0, x9);
            a.fmov(d1, x10);
            switch (code) {
                case 1:
                    a.fcmp(d0, d1);
                    a.cset(w9, CondCode::kGT);
                    break;
                case 2:
                    a.fcmp(d1, d0);
                    a.cset(w9, CondCode::kGT);
                    break;
                case 3:
                    a.fcmp(d0, d1);
                    a.cset(w9, CondCode::kNE);
                    break;
                case 4:
                    a.fcmp(d0, d1);
                    a.cset(w9, CondCode::kEQ);
                    break;
                case 5:
                    a.fcmp(d0, d1);
                    a.cset(w9, CondCode::kGE);
                    break;
                case 6:
                    a.fcmp(d1, d0);
                    a.cset(w9, CondCode::kGE);
                    break;
                default:
                    a.mov(x9, xzr);
                    break;
            }
            return;
        }
        a.cmp(x9, x10);
        a.cset(w9, signed_cond_for_code(code));
    };

    auto emit_binary = [&](char op, SK lhs_kind, SK rhs_kind, SK result_kind,
                           bool lhs_const, int lhs_off, uint64_t lhs_bits,
                           bool rhs_const, int rhs_off, uint64_t rhs_bits,
                           int dest1, int dest2,
                           const ski::bc::SourceLoc &loc) {
        const int packed =
            (static_cast<int>(static_cast<unsigned char>(op))) |
            (static_cast<int>(lhs_kind) << 8) |
            (static_cast<int>(rhs_kind) << 16) |
            (static_cast<int>(result_kind) << 24);
        auto store_result = [&](const Gp &reg) {
            if (dest1 != -1)
                frame_store(dest1, reg);
            if (dest2 != -1)
                frame_store(dest2, reg);
        };
        auto emit_slow = [&]() {
            load_operand(x0, lhs_const, lhs_bits, lhs_off);
            load_operand(x1, rhs_const, rhs_bits, rhs_off);
            address_of(x2, scratch_off(0));
            a.mov(x3, asmjit::imm(packed));
            a.mov(x4, asmjit::imm(loc.line));
            a.mov(x5, asmjit::imm(loc.column));
            call_addr(fn_address(&ski_jit_scalar_binary_bits));
            a.cbz(w0, abort_label);
            frame_load(x9, scratch_off(0));
            store_result(x9);
        };
        const bool same_kind = lhs_kind == rhs_kind;
        const bool fast_int =
            same_kind && lhs_kind == SK::Int && result_kind == SK::Int;
        const bool fast_byte =
            same_kind && lhs_kind == SK::Byte && result_kind == SK::Byte;
        const bool fast_float = same_kind && lhs_kind == SK::Float &&
                                result_kind == SK::Float &&
                                op != '%';
        if (!fast_int && !fast_byte && !fast_float) {
            emit_slow();
            return;
        }
        asmjit::Label slow;
        asmjit::Label done;
        bool may_fail = false;
        if (fast_int) {
            may_fail = op == '+' || op == '-' || op == '*' || op == '/' ||
                       op == '%' || op == 's' || op == 'r' || op == 'z';
        } else if (fast_byte) {
            may_fail = op == '/' || op == '%' || op == 's' || op == 'r' ||
                       op == 'z';
        } else {
            may_fail = op == '/';
        }
        if (may_fail) {
            slow = a.new_label();
            done = a.new_label();
        }
        load_operand(x9, lhs_const, lhs_bits, lhs_off);
        load_operand(x10, rhs_const, rhs_bits, rhs_off);
        if (fast_int) {
            switch (op) {
                case '+':
                    a.adds(x11, x9, x10);
                    a.b(CondCode::kVS, slow);
                    a.mov(x9, x11);
                    break;
                case '-':
                    a.subs(x11, x9, x10);
                    a.b(CondCode::kVS, slow);
                    a.mov(x9, x11);
                    break;
                case '*':
                    a.mul(x11, x9, x10);
                    a.smulh(x12, x9, x10);
                    a.asr(x13, x11, asmjit::imm(63));
                    a.cmp(x12, x13);
                    a.b(CondCode::kNE, slow);
                    a.mov(x9, x11);
                    break;
                case '&':
                    a.and_(x9, x9, x10);
                    break;
                case '|':
                    a.orr(x9, x9, x10);
                    break;
                case '^':
                    a.eor(x9, x9, x10);
                    break;
                case 's':
                case 'r':
                case 'z':
                    a.cmp(x10, asmjit::imm(64));
                    a.b(CondCode::kHS, slow);
                    if (op == 's')
                        a.lsl(x9, x9, x10);
                    else if (op == 'r')
                        a.asr(x9, x9, x10);
                    else
                        a.lsr(x9, x9, x10);
                    break;
                case '/':
                case '%':
                    a.cbz(x10, slow);
                    a.mov(x11, asmjit::imm(-1));
                    a.cmp(x10, x11);
                    a.b(CondCode::kEQ, slow);
                    a.sdiv(x11, x9, x10);
                    if (op == '/')
                        a.mov(x9, x11);
                    else
                        a.msub(x9, x11, x10, x9);
                    break;
                default:
                    return;
            }
        } else if (fast_byte) {
            switch (op) {
                case '+':
                    a.add(x9, x9, x10);
                    a.and_(x9, x9, asmjit::imm(255));
                    break;
                case '-':
                    a.sub(x9, x9, x10);
                    a.and_(x9, x9, asmjit::imm(255));
                    break;
                case '*':
                    a.mul(x9, x9, x10);
                    a.and_(x9, x9, asmjit::imm(255));
                    break;
                case '&':
                    a.and_(x9, x9, x10);
                    break;
                case '|':
                    a.orr(x9, x9, x10);
                    break;
                case '^':
                    a.eor(x9, x9, x10);
                    break;
                case 's':
                case 'r':
                case 'z':
                    a.cmp(x10, asmjit::imm(8));
                    a.b(CondCode::kHS, slow);
                    if (op == 's') {
                        a.lsl(x9, x9, x10);
                        a.and_(x9, x9, asmjit::imm(255));
                    } else {
                        a.lsr(x9, x9, x10);
                    }
                    break;
                case '/':
                case '%':
                    a.cbz(x10, slow);
                    a.sdiv(x11, x9, x10);
                    if (op == '/')
                        a.mov(x9, x11);
                    else
                        a.msub(x9, x11, x10, x9);
                    a.and_(x9, x9, asmjit::imm(255));
                    break;
                default:
                    return;
            }
        } else {
            a.fmov(d0, x9);
            a.fmov(d1, x10);
            switch (op) {
                case '+':
                    a.fadd(d0, d0, d1);
                    break;
                case '-':
                    a.fsub(d0, d0, d1);
                    break;
                case '*':
                    a.fmul(d0, d0, d1);
                    break;
                case '/':
                    a.mov(x11, xzr);
                    a.fmov(d2, x11);
                    a.fcmp(d1, d2);
                    a.b(CondCode::kEQ, slow);
                    a.fdiv(d0, d0, d1);
                    break;
                default:
                    return;
            }
            a.fmov(x9, d0);
        }
        store_result(x9);
        if (may_fail) {
            a.b(done);
            a.bind(slow);
            emit_slow();
            a.bind(done);
        }
    };

    auto emit_neg = [&](SK kind, int off,
                        const ski::bc::SourceLoc &loc) {
        frame_load(x9, off);
        if (kind == SK::Float) {
            a.fmov(d0, x9);
            a.fneg(d0, d0);
            a.fmov(x9, d0);
            frame_store(off, x9);
            return;
        }
        if (kind == SK::Byte) {
            a.neg(x9, x9);
            a.and_(x9, x9, asmjit::imm(255));
            frame_store(off, x9);
            return;
        }
        const asmjit::Label slow = a.new_label();
        const asmjit::Label done = a.new_label();
        a.negs(x11, x9);
        a.b(CondCode::kVS, slow);
        a.mov(x9, x11);
        frame_store(off, x9);
        a.b(done);
        a.bind(slow);
        frame_load(x0, off);
        address_of(x1, scratch_off(0));
        a.mov(x2, asmjit::imm(static_cast<int>(kind)));
        a.mov(x3, asmjit::imm(loc.line));
        a.mov(x4, asmjit::imm(loc.column));
        call_addr(fn_address(&ski_jit_scalar_negate_bits));
        a.cbz(w0, abort_label);
        frame_load(x9, scratch_off(0));
        frame_store(off, x9);
        a.bind(done);
    };

    auto emit_jump_if_truthy = [&](SK kind, int off, bool jump_true,
                                   const asmjit::Label &target) {
        if (kind == SK::Char) {
            if (jump_true)
                a.b(target);
            return;
        }
        if (kind == SK::Float) {
            frame_load(x9, off);
            a.fmov(d0, x9);
            a.mov(x11, xzr);
            a.fmov(d2, x11);
            a.fcmp(d0, d2);
            if (jump_true)
                a.b(CondCode::kNE, target);
            else
                a.b(CondCode::kEQ, target);
            return;
        }
        frame_load(x9, off);
        a.cmp(x9, asmjit::imm(0));
        if (jump_true)
            a.b(CondCode::kNE, target);
        else
            a.b(CondCode::kEQ, target);
    };

    /* Opcode lowering is split into separate lambdas so debug
     * variable tracking stays bounded without compiler flags. */
    auto emit_scalar_a64_0 = [&](std::size_t pc,
                             const ski::bc::Instr &ins,
                             ski::bc::Op op,
                             const ski::bc::ScalarOpInfo &info,
                             int depth,
                             const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)ins; (void)op; (void)info; (void)depth;
        (void)loc;
        switch (op) {
            case ski::bc::Op::Nop:
            case ski::bc::Op::PushScope:
            case ski::bc::Op::PopScope:
                break;
            case ski::bc::Op::LoadNull:
                frame_store(stack_off(depth), xzr);
                break;
            case ski::bc::Op::LoadGlobal:
            case ski::bc::Op::LoadName: {
                if (!recursive)
                    return -1;
                const uint8_t call_flags = static_cast<uint8_t>(
                    ins.flags & (ski::bc::kInstrFlagScalarSelfCall |
                                 ski::bc::kInstrFlagScalarDirectCall));
                if (call_flags != ski::bc::kInstrFlagScalarSelfCall &&
                    call_flags != ski::bc::kInstrFlagScalarDirectCall)
                    return -1;
                frame_store(stack_off(depth), xzr);
                break;
            }
            case ski::bc::Op::GetIndexBaseCached: {
                const SK kind = info.result_kind;
                if (kind == SK::None)
                    return -1;
                if (flattened_method) {
                    if (ins.b >= ir.index_ops.size())
                        return -1;
                    const ski::bc::IndexDesc &desc =
                        ir.index_ops[ins.b];
                    if (desc.base_kind !=
                            ski::bc::IndexBaseKind::Param ||
                        desc.base_index != 0 ||
                        desc.fields.size() != 1 || !desc.fields[0] ||
                        (!desc.slices.empty() && desc.slices[0]) ||
                        desc.field_hint < 1 ||
                        desc.field_hint > method_fields)
                        return -1;
                    frame_load(x9, param_off(desc.field_hint - 1));
                    frame_store(stack_off(depth), x9);
                    break;
                }
                a.mov(x0, asmjit::imm(static_cast<uint64_t>(
                             reinterpret_cast<uintptr_t>(&ir))));
                a.mov(x1, asmjit::imm(ins.b));
                a.mov(x2, asmjit::imm(static_cast<int>(kind)));
                address_of(x3, stack_off(depth));
                a.mov(x4, asmjit::imm(loc.line));
                a.mov(x5, asmjit::imm(loc.column));
                call_addr(fn_address(&ski_jit_scalar_index_global_bits));
                a.cbz(w0, abort_label);
                break;
            }
            case ski::bc::Op::Call: {
                if (!recursive)
                    return -1;
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call)
                    return -1;
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1)
                    return -1;
                int direct_site = -1;
                if (self_call) {
                    if (argc != nparams)
                        return -1;
                } else {
                    if (pc >= direct_site_at_pc.size())
                        return -1;
                    direct_site = direct_site_at_pc[pc];
                    if (direct_site < 0)
                        return -1;
                    if (argc !=
                        direct_sites[static_cast<size_t>(direct_site)]
                            .desc->scalar_param_kinds.size())
                        return -1;
                }
                for (uint32_t i = 0; i < argc; ++i) {
                    const int arg_depth =
                        depth - static_cast<int>(argc) +
                        static_cast<int>(i);
                    frame_load(x10, stack_off(arg_depth));
                    frame_store(scratch_off(i), x10);
                }
                frame_load(x9, -kTsOff);
                a.ldr(x10, ptr(
                                x9, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_line_slot))));
                a.mov(x11, asmjit::imm(loc.line));
                a.str(w11, ptr(x10, 0));
                a.ldr(x10, ptr(
                                x9, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_column_slot))));
                a.mov(x11, asmjit::imm(loc.column));
                a.str(w11, ptr(x10, 0));
                const asmjit::Label call_tail_loop = a.new_label();
                const asmjit::Label call_resolved = a.new_label();
                frame_load(x0, -kTsOff);
                if (self_call) {
                    frame_load(x1, -kDefOff);
                    address_of(x2, scratch_off(0));
                    address_of(x3, scratch_off(out_scratch_index));
                    a.bl(internal_entry);
                } else {
                    const size_t si = static_cast<size_t>(direct_site);
                    frame_load(x1, direct_def_off(si));
                    w_addr(x2, scratch_off(0));
                    w_addr(x3, scratch_off(out_scratch_index));
                    frame_load(x9, direct_entry_off(si));
                    a.blr(x9);
                }
                a.cmp(w0, asmjit::imm(2));
                a.b(CondCode::kNE, call_resolved);
                a.bind(call_tail_loop);
                frame_load(x0, -kTsOff);
                call_addr(fn_address(&ski_jit_scalar_tail_take));
                a.cbz(x0, abort_label);
                a.mov(x9, x0);
                frame_load(x0, -kTsOff);
                a.ldr(x1, ptr(x9, tail_def_off));
                a.add(x2, x9, asmjit::imm(tail_args_off));
                address_of(x3, scratch_off(out_scratch_index));
                a.ldr(x9, ptr(x9, tail_entry_off));
                a.blr(x9);
                a.cmp(w0, asmjit::imm(2));
                a.b(CondCode::kEQ, call_tail_loop);
                a.bind(call_resolved);
                a.cbz(w0, abort_label);
                frame_load(x10, scratch_off(out_scratch_index));
                frame_store(stack_off(depth -
                                      static_cast<int>(argc) - 1),
                            x10);
                break;
            }
            case ski::bc::Op::TailCall: {
                if (!recursive)
                    return -1;
                const bool self_call =
                    (ins.flags & ski::bc::kInstrFlagScalarSelfCall) != 0;
                const bool direct_call =
                    (ins.flags & ski::bc::kInstrFlagScalarDirectCall) != 0;
                if (self_call == direct_call)
                    return -1;
                const uint32_t argc = ins.b;
                if (depth < static_cast<int>(argc) + 1)
                    return -1;
                if (self_call) {
                    if (argc != nparams)
                        return -1;
                    for (uint32_t i = 0; i < argc; ++i) {
                        const int arg_depth =
                            depth - static_cast<int>(argc) +
                            static_cast<int>(i);
                        frame_load(x10, stack_off(arg_depth));
                        frame_store(param_off(i), x10);
                    }
                    for (uint32_t i = 0; i < nslots; ++i)
                        frame_store(slot_off(i), xzr);
                    if (code_size > 0)
                        a.b(labels[0]);
                    break;
                }
                if (pc >= direct_site_at_pc.size())
                    return -1;
                const int direct_site = direct_site_at_pc[pc];
                if (direct_site < 0)
                    return -1;
                const size_t si = static_cast<size_t>(direct_site);
                if (argc !=
                    direct_sites[si].desc->scalar_param_kinds.size())
                    return -1;
                frame_load(x9, -kTsOff);
                a.ldr(x10, ptr(
                                x9, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_line_slot))));
                a.mov(x11, asmjit::imm(loc.line));
                a.str(w11, ptr(x10, 0));
                a.ldr(x10, ptr(
                                x9, static_cast<int>(offsetof(
                                        ski::jit::thread_state,
                                        error_column_slot))));
                a.mov(x11, asmjit::imm(loc.column));
                a.str(w11, ptr(x10, 0));
                frame_load(x0, -kTsOff);
                frame_load(x1, direct_entry_off(si));
                frame_load(x2, direct_def_off(si));
                if (argc > 0)
                    address_of(
                        x3, stack_off(depth - static_cast<int>(argc)));
                else
                    a.mov(x3, xzr);
                a.mov(x4, asmjit::imm(argc));
                call_addr(fn_address(&ski_jit_scalar_tail_request));
                a.mov(x9, asmjit::imm(2));
                frame_store(-kStatusOff, x9);
                a.b(epilogue_label);
                break;
            }
            case ski::bc::Op::LoadConst: {
                uint64_t bits = 0;
                if (info.result_kind != SK::None &&
                    !scalar_constant_bits(ir.consts[ins.b],
                                          info.result_kind, bits))
                    return -1;
                a.mov(x9, asmjit::imm(bits));
                frame_store(stack_off(depth), x9);
                break;
            }
            case ski::bc::Op::LoadParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                frame_load(x9, param_off(mapped));
                frame_store(stack_off(depth), x9);
                break;
            }
            case ski::bc::Op::StoreParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                frame_load(x9, stack_off(depth - 1));
                frame_store(param_off(mapped), x9);
                break;
            }
            case ski::bc::Op::CompoundParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                emit_binary(static_cast<char>(ins.flags & 0x7f),
                            plan.params[mapped].kind, info.rhs_kind,
                            info.result_kind, false, param_off(mapped), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 1), param_off(mapped), loc);
                break;
            }
            case ski::bc::Op::IncDecParam: {
                const uint32_t mapped = ir_param_index(ins.b);
                if (mapped == UINT32_MAX)
                    return -1;
                const SK kind = plan.params[mapped].kind;
                const int value_off = stack_off(depth);
                const bool prefix = (ins.flags & 1) != 0;
                const uint64_t one =
                    kind == SK::Float ? ([]() {
                        const double d = 1.0;
                        uint64_t bits = 0;
                        std::memcpy(&bits, &d, sizeof(bits));
                        return bits;
                    })()
                                      : uint64_t(1);
                if (!prefix) {
                    frame_load(x9, param_off(mapped));
                    frame_store(value_off, x9);
                }
                emit_binary(ins.a ? '+' : '-', kind, kind, kind, false,
                            param_off(mapped), 0, true, -1, one,
                            param_off(mapped), prefix ? value_off : -1, loc);
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    auto emit_scalar_a64_1 = [&](std::size_t pc,
                             const ski::bc::Instr &ins,
                             ski::bc::Op op,
                             const ski::bc::ScalarOpInfo &info,
                             int depth,
                             const ski::bc::SourceLoc &loc) -> int {
        (void)pc; (void)ins; (void)op; (void)info; (void)depth;
        (void)loc;
        switch (op) {
            case ski::bc::Op::LoadSlot:
                frame_load(x9, slot_off(ins.b));
                frame_store(stack_off(depth), x9);
                break;
            case ski::bc::Op::StoreSlot:
                frame_load(x9, stack_off(depth - 1));
                frame_store(slot_off(ins.b), x9);
                break;
            case ski::bc::Op::DefineSlot:
                frame_load(x9, stack_off(depth - 1));
                frame_store(slot_off(ins.b), x9);
                frame_store(stack_off(depth - 1), xzr);
                break;
            case ski::bc::Op::ClearSlot:
                frame_store(slot_off(ins.b), xzr);
                break;
            case ski::bc::Op::CompoundSlot:
                emit_binary(static_cast<char>(ins.flags & 0x7f),
                            plan.slots[ins.b].kind, info.rhs_kind,
                            info.result_kind, false, slot_off(ins.b), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 1), slot_off(ins.b), loc);
                break;
            case ski::bc::Op::IncDecSlot: {
                const SK kind = plan.slots[ins.b].kind;
                const int value_off = stack_off(depth);
                const bool prefix = (ins.flags & 1) != 0;
                const uint64_t one =
                    kind == SK::Float ? ([]() {
                        const double d = 1.0;
                        uint64_t bits = 0;
                        std::memcpy(&bits, &d, sizeof(bits));
                        return bits;
                    })()
                                      : uint64_t(1);
                if (!prefix) {
                    frame_load(x9, slot_off(ins.b));
                    frame_store(value_off, x9);
                }
                emit_binary(ins.a ? '+' : '-', kind, kind, kind, false,
                            slot_off(ins.b), 0, true, -1, one,
                            slot_off(ins.b), prefix ? value_off : -1, loc);
                break;
            }
            case ski::bc::Op::BinarySlots: {
                const uint32_t left = ins.a;
                const uint32_t right = ins.b & 0xffffu;
                const uint32_t dest = ins.b >> 16;
                const char binop = slot_op_char(
                    static_cast<uint8_t>(ins.flags & 0x7f));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, slot_off(left), 0,
                            false, slot_off(right), 0, stack_off(depth),
                            slot_off(dest), loc);
                break;
            }
            case ski::bc::Op::BinarySlotConst: {
                uint64_t bits = 0;
                if (!scalar_constant_bits(ir.consts[ins.b],
                                          info.rhs_kind, bits))
                    return -1;
                const char binop = slot_op_char(
                    static_cast<uint8_t>(ins.flags & 0x7f));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, slot_off(ins.a), 0,
                            true, -1, bits, stack_off(depth),
                            slot_off(ins.a), loc);
                break;
            }
            case ski::bc::Op::Pop:
                break;
            case ski::bc::Op::Dup:
                frame_load(x9, stack_off(depth - 1));
                frame_store(stack_off(depth), x9);
                break;
            case ski::bc::Op::Swap:
                frame_load(x9, stack_off(depth - 2));
                frame_load(x10, stack_off(depth - 1));
                frame_store(stack_off(depth - 2), x10);
                frame_store(stack_off(depth - 1), x9);
                break;
            case ski::bc::Op::Neg:
                emit_neg(info.lhs_kind, stack_off(depth - 1), loc);
                break;
            case ski::bc::Op::BitNot:
                frame_load(x9, stack_off(depth - 1));
                a.mvn_(x9, x9);
                if (info.result_kind == SK::Byte)
                    a.and_(x9, x9, asmjit::imm(255));
                frame_store(stack_off(depth - 1), x9);
                break;
            case ski::bc::Op::Not: {
                const SK kind = info.lhs_kind;
                if (kind == SK::Char) {
                    a.mov(x9, xzr);
                } else if (kind == SK::Float) {
                    frame_load(x9, stack_off(depth - 1));
                    a.fmov(d0, x9);
                    a.mov(x11, xzr);
                    a.fmov(d2, x11);
                    a.fcmp(d0, d2);
                    a.cset(w9, CondCode::kEQ);
                } else {
                    frame_load(x9, stack_off(depth - 1));
                    a.cmp(x9, asmjit::imm(0));
                    a.cset(w9, CondCode::kEQ);
                }
                frame_store(stack_off(depth - 1), x9);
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
                const char binop =
                    slot_op_char(static_cast<uint8_t>(op));
                emit_binary(binop, info.lhs_kind, info.rhs_kind,
                            info.result_kind, false, stack_off(depth - 2), 0,
                            false, stack_off(depth - 1), 0,
                            stack_off(depth - 2), -1, loc);
                break;
            }
            case ski::bc::Op::CmpEq:
            case ski::bc::Op::CmpNe:
            case ski::bc::Op::CmpLt:
            case ski::bc::Op::CmpLe:
            case ski::bc::Op::CmpGt:
            case ski::bc::Op::CmpGe: {
                emit_compare_to_reg(compare_code_for_op(op),
                                    info.lhs_kind, info.rhs_kind,
                                    stack_off(depth - 2),
                                    stack_off(depth - 1));
                frame_store(stack_off(depth - 2), x9);
                break;
            }
            case ski::bc::Op::CmpJump: {
                const int code = ins.flags & 0x7f;
                const bool jump_true = (ins.flags & 0x80) != 0;
                const asmjit::Label target = target_label(ins.b);
                if (info.lhs_kind == SK::Float ||
                    info.rhs_kind == SK::Float) {
                    emit_compare_to_reg(code, info.lhs_kind,
                                        info.rhs_kind,
                                        stack_off(depth - 2),
                                        stack_off(depth - 1));
                    if (jump_true)
                        a.cbnz(x9, target);
                    else
                        a.cbz(x9, target);
                } else {
                    frame_load(x9, stack_off(depth - 2));
                    frame_load(x10, stack_off(depth - 1));
                    a.cmp(x9, x10);
                    CondCode cond = signed_cond_for_code(code);
                    if (!jump_true)
                        cond = invert_cond(cond);
                    a.b(cond, target);
                }
                break;
            }
            case ski::bc::Op::Jump:
                a.b(target_label(ins.b));
                break;
            case ski::bc::Op::JumpIfFalse:
            case ski::bc::Op::JumpIfTrue: {
                const bool jump_true = op == ski::bc::Op::JumpIfTrue;
                emit_jump_if_truthy(info.lhs_kind, stack_off(depth - 1),
                                    jump_true, target_label(ins.b));
                break;
            }
            case ski::bc::Op::Return: {
                if (recursive) {
                    frame_load(x10, stack_off(depth - 1));
                    frame_load(x11, -kScalarOutOff);
                    a.str(x10, ptr(x11, 0));
                    a.mov(x9, asmjit::imm(1));
                    frame_store(-kStatusOff, x9);
                    a.b(epilogue_label);
                    break;
                }
                frame_load(x1, stack_off(depth - 1));
                a.mov(x0, asmjit::imm(static_cast<int>(info.lhs_kind)));
                call_addr(fn_address(&ski_jit_scalar_box));
                a.cbz(x0, abort_label);
                frame_store(-kResultOff, x0);
                a.b(epilogue_label);
                break;
            }
            default:
                return 0;
        }
        return 1;
    };
    /* Map each bytecode opcode to its bounded lowering chunk. */
    auto scalar_a64_emit_group = [](ski::bc::Op op) -> int {
        switch (op) {
            case ski::bc::Op::Nop:
                return 0;
            case ski::bc::Op::PushScope:
                return 0;
            case ski::bc::Op::PopScope:
                return 0;
            case ski::bc::Op::LoadNull:
                return 0;
            case ski::bc::Op::LoadGlobal:
                return 0;
            case ski::bc::Op::LoadName:
                return 0;
            case ski::bc::Op::GetIndexBaseCached:
                return 0;
            case ski::bc::Op::Call:
                return 0;
            case ski::bc::Op::TailCall:
                return 0;
            case ski::bc::Op::LoadConst:
                return 0;
            case ski::bc::Op::LoadParam:
                return 0;
            case ski::bc::Op::StoreParam:
                return 0;
            case ski::bc::Op::CompoundParam:
                return 0;
            case ski::bc::Op::IncDecParam:
                return 0;
            case ski::bc::Op::LoadSlot:
                return 1;
            case ski::bc::Op::StoreSlot:
                return 1;
            case ski::bc::Op::DefineSlot:
                return 1;
            case ski::bc::Op::ClearSlot:
                return 1;
            case ski::bc::Op::CompoundSlot:
                return 1;
            case ski::bc::Op::IncDecSlot:
                return 1;
            case ski::bc::Op::BinarySlots:
                return 1;
            case ski::bc::Op::BinarySlotConst:
                return 1;
            case ski::bc::Op::Pop:
                return 1;
            case ski::bc::Op::Dup:
                return 1;
            case ski::bc::Op::Swap:
                return 1;
            case ski::bc::Op::Neg:
                return 1;
            case ski::bc::Op::BitNot:
                return 1;
            case ski::bc::Op::Not:
                return 1;
            case ski::bc::Op::Add:
                return 1;
            case ski::bc::Op::Sub:
                return 1;
            case ski::bc::Op::Mul:
                return 1;
            case ski::bc::Op::Div:
                return 1;
            case ski::bc::Op::Mod:
                return 1;
            case ski::bc::Op::BitAnd:
                return 1;
            case ski::bc::Op::BitOr:
                return 1;
            case ski::bc::Op::BitXor:
                return 1;
            case ski::bc::Op::Shl:
                return 1;
            case ski::bc::Op::Shr:
                return 1;
            case ski::bc::Op::Ushr:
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
            case ski::bc::Op::CmpJump:
                return 1;
            case ski::bc::Op::Jump:
                return 1;
            case ski::bc::Op::JumpIfFalse:
                return 1;
            case ski::bc::Op::JumpIfTrue:
                return 1;
            case ski::bc::Op::Return:
                return 1;

            default:
                return -1;
        }
    };

    for (std::size_t pc = 0; pc < code_size; ++pc) {
        a.bind(labels[pc]);
        if (poll_at[pc]) {
            const asmjit::Label poll_ok = a.new_label();
            frame_load(x9, -kTsOff);
            a.ldr(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.sub(x10, x10, asmjit::imm(1));
            a.str(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.cbnz(x10, poll_ok);
            a.mov(x10, asmjit::imm(32));
            a.str(x10, ptr(x9, static_cast<int>(offsetof(
                                      ski::jit::thread_state,
                                      poll_countdown))));
            a.mov(x0, x9);
            call_addr(fn_address(&ski_jit_poll));
            a.cbnz(w0, abort_label);
            a.bind(poll_ok);
        }
        const ski::bc::Instr &ins = ir.code[pc];
        const ski::bc::ScalarOpInfo &info = plan.ops[pc];
        const ski::bc::Op op = static_cast<ski::bc::Op>(ins.op);
        const ski::bc::SourceLoc loc =
            pc < ir.locs.size() ? ir.locs[pc] : ski::bc::SourceLoc{};
        const int depth = ir.stack_depth[pc];

        switch (scalar_a64_emit_group(op)) {
            case 0: {
                const int emit_result =
                    emit_scalar_a64_0(pc, ins, op, info, depth, loc);
                if (emit_result < 0)
                    return nullptr;
                break;
            }
            case 1: {
                const int emit_result =
                    emit_scalar_a64_1(pc, ins, op, info, depth, loc);
                if (emit_result < 0)
                    return nullptr;
                break;
            }
            default:
                return nullptr;
                }

    }

    a.bind(end_label);
    if (recursive) {
        a.b(abort_label);
    } else {
        call_addr(fn_address(&ski_jit_null));
        frame_store(-kResultOff, x0);
        a.b(epilogue_label);
    }

    a.bind(epilogue_label);
    if (recursive) {
        frame_load(x0, -kTsOff);
        address_of(x1, -values_low);
        a.mov(x2, asmjit::imm(0));
        a.mov(x3, asmjit::imm(static_cast<int64_t>(-1)));
        call_addr(fn_address(&ski_jit_finish_frame));
        frame_load(x0, -kStatusOff);
        a.mov(sp, x29);
        a.ldp(x29, x30, ptr(sp, 0));
        a.add(sp, sp, 16);
        a.ret(x30);
    } else {
        if (ir.checks_return_type && !ir.returns_exact) {
            const asmjit::Label ret_done = a.new_label();
            frame_load(x0, -kDefOff);
            a.cbz(x0, ret_done);
            a.sub(x1, x29, kResultOff);
            call_addr(fn_address(&ski_jit_coerce_return));
            a.bind(ret_done);
        }
        frame_load(x0, -kTsOff);
        address_of(x1, -values_low);
        a.mov(x2, asmjit::imm(0));
        a.mov(x3, asmjit::imm(static_cast<int64_t>(-1)));
        call_addr(fn_address(&ski_jit_finish_frame));
        frame_load(x0, -kResultOff);
        a.mov(sp, x29);
        a.ldp(x29, x30, ptr(sp, 0));
        a.add(sp, sp, 16);
        a.ret(x30);
    }

    a.bind(abort_label);
    if (recursive) {
        frame_store(-kStatusOff, xzr);
        a.b(epilogue_label);
    } else {
        a.str(xzr, ptr(x29, -kResultOff));
        a.b(epilogue_label);
    }

    if (!recursive) {
        a.bind(fallback_label);
        a.mov(x16, asmjit::imm(
                       static_cast<uint64_t>(
                           reinterpret_cast<uintptr_t>(fallback_entry))));
        a.br(x16);
    }

    if (dump) {
        std::fprintf(stderr, "[jit] scalar compile %s\n%s\n",
                     ir.name.empty() ? "<anonymous>" : ir.name.c_str(),
                     logger.data());
    }

    void (*entry)() = nullptr;
    {
        std::lock_guard<std::mutex> lock(runtime_state().mutex);
        asmjit::Error err = rt.add(&entry, &code);
        if (err != asmjit::kErrorOk)
            return nullptr;
    }
    const uint64_t internal_offset =
        code.label_offset_from_base(internal_entry);
    JitCode *result = new JitCode;
    result->ir = &ir;
    result->runtime = &rt;
    result->entry = entry;
    result->scalar_internal = static_cast<void *>(
        reinterpret_cast<uint8_t *>(entry) + internal_offset);
    result->size = code.code_size();
    result->top_level = false;
    return result;
}

#endif // __aarch64__

JitCode *compile(const ski::bc::BytecodeIr &ir, bool top_level,
                 bool pattern_frame) {
    if (jit_scalar_fastpath_enabled() &&
        can_compile_scalar(ir, top_level, pattern_frame) &&
        can_compile(ir, top_level, pattern_frame)) {
        JitCode *generic = compile_generic(ir, top_level, pattern_frame);
        if (!generic)
            return nullptr;
        JitCode *scalar = compile_scalar(ir, generic->entry);
        if (scalar) {
            scalar->fallback_entry = generic->entry;
            scalar->size += generic->size;
            delete generic;
            return scalar;
        }
        return generic;
    }
    return compile_generic(ir, top_level, pattern_frame);
}

value_t *enter(JitCode *code, thread_state *ts, function_def *def,
               value_t **args, uint32_t argc) {
    if (!code || !code->entry || !ts)
        return nullptr;
    using Entry = value_t *(*)(thread_state *, function_def *, value_t **,
                               uint32_t);
    Entry entry = reinterpret_cast<Entry>(code->entry);
    return entry(ts, def, args, argc);
}

void *entry(JitCode *code) {
    return code ? reinterpret_cast<void *>(code->entry) : nullptr;
}

void *scalar_internal_entry(JitCode *code) {
    return code ? code->scalar_internal : nullptr;
}

void release(JitCode *code) {
    if (!code)
        return;
    {
        std::lock_guard<std::mutex> lock(runtime_state().mutex);
        if (code->runtime && code->entry)
            code->runtime->release(code->entry);
        if (code->runtime && code->fallback_entry)
            code->runtime->release(code->fallback_entry);
    }
    delete code;
}

} // namespace jit
} // namespace ski
