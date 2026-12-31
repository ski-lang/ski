#ifndef SKI_AOT_PROVIDER_H
#define SKI_AOT_PROVIDER_H

#include <cstdint>

/*
 * Versioned helper table passed from the runtime to a native code provider.
 * Values stay opaque pointers here so generated code never depends on the
 * runtime's value layout or C++ ABI.
 *
 * Ownership contract:
 *   make_int/make_float/make_bool/dup_value/null_value -> owned result
 *   int_value/binary_op/unary_op/compare_values/truthy -> borrow arguments
 *   binary_op/unary_op take the source operator character ('+', '-', ...)
 *   compare_values returns 1 (true), 0 (false) or -1 (invalid operands)
 *   truthy returns 1 or 0
 *   release_value -> consumes one owned value
 */
struct ski_aot_helpers {
    std::uint64_t version;
    void *(*make_int)(long long);
    long long (*int_value)(void *);
    void *(*binary_op)(long long, void *, void *);
    void (*release_value)(void *);
    void *(*dup_value)(void *);
    void *(*unary_op)(long long, void *);
    long long (*compare_values)(long long, void *, void *);
    void *(*null_value)();
    void *(*make_float)(double);
    void *(*make_bool)(long long);
    long long (*truthy)(void *);
    void *(*call_value)(void *, void **, long long);
    void *(*get_index)(void *, void *, long long, long long, long long);
    void *(*new_list)(void **, long long, long long);
    void *(*new_dict)(void **, long long);
    void *(*make_string)(const char *, long long);
    void *(*load_upvalue)(long long);
    void *(*store_upvalue)(long long, void *);
    void *(*compound_upvalue)(long long, long long, void *);
    void *(*incdec_upvalue)(long long, long long, long long);
    long long (*is_type)(long long, void *);
    void *(*load_global)(long long, void *);
    void *(*store_global)(long long, void *, void *);
    void *(*define_decl)(long long, void *, long long, long long);
    void *(*make_builtin)(long long);
    long long (*case_match)(void *, void *);
    void *(*assign_index_const)(long long, void *, void *);
    void (*push_scope)(void *);
    void (*pop_scope)(void *);
    long long (*iter_length)(void *, long long);
    void *(*iter_item)(void *, long long, long long, long long);
    void (*iter_fail)();
    void *(*call_spread)(void *, void **, long long, const unsigned char *);
    void *(*frame_new)(void **, long long, long long);
    void (*frame_free)(void *);
    void *(*frame_param)(void *, long long);
    void (*frame_set_param)(void *, long long, void *);
    void *(*frame_slot)(void *, long long);
    void (*frame_set_slot)(void *, long long, void *);
    void (*frame_clear_slot)(void *, long long);
    void *(*frame_param_address)(void *, long long);
    void *(*frame_slot_address)(void *, long long);
    void (*defer_push)(void *, long long);
    void (*defer_run_all)(void *);
    long long (*match_pattern)(void *, long long, void *, long long,
                               long long);
    void (*pop_all_scopes)(void *);
    void (*runtime_fail)(void *);
    void (*bind_name)(void *, void *);
    void (*handler_push)(void *, long long);
    void (*handler_pop)(void *);
    void (*handler_clear)(void *);
    void (*handler_fail)(void *, long long);
    void *(*call_value_checked)(void *, void **, long long, void **, long long,
                                long long);
    void (*rethrow_unwind)(void *, void *, long long);
    void *(*make_closure)(void *, long long);
    void *(*make_control)(long long, void *);
    void *(*compound_index_const)(long long, void *, long long, void *);
    void *(*incdec_index_const)(long long, void *, long long, long long);
    void (*inout_publish)(void *);
    void *(*inout_take)();
    void (*inout_store)(void *, long long, long long, long long, void *);
    void *(*declare_struct)(long long);
    void *(*new_construct)(long long, void **, long long, long long);
    void *(*declare_enum)(long long);
    void *(*declare_protocol)(long long);
    void *(*declare_impl)(long long);
    long long (*check_redefine)(void *);
    void (*bind_func)(void *, void *, long long);
    void *(*declare_package)(long long);
    void *(*import_module)(long long, long long);
    void *(*get_field_or_enum)(long long);
    void *(*call_method_value)(void *, void *, void **, long long);
    void *(*store_back_place)(long long, void *, void *);
    void *(*store_back_place_global)(long long, long long, void *, void *);
    void *(*fiber_yield)(void *);
    long long (*fiber_yield_control)();
    void *(*list_append_self)(void *, void *, void **, long long);
    void *(*bind_type_args)(void *, long long);
    void *(*index_write)(long long, long long, void *, void **, long long,
                         long long, long long, long long, void *);
    void *(*call_spread_method)(void *, void *, void **, long long,
                                const unsigned char *, long long, void **);
    void *(*export_name)(void *);
    void (*set_inout_target)(void *);
    void (*clear_inout_target)();
    void *(*global_address)(long long, void *);
    void *(*upvalue_address)(long long);
    void (*set_inout_place)(void *, long long);
    void (*clear_inout_place)();
    /* Method call with a following StoreBack: `&self` receivers get a
     * caller-owned inout token. */
    void *(*call_method_value_wb)(void *, void *, void **, long long);
    /* Call carrying launch / awaited / raw-async flags. */
    void *(*call_value_launch)(void *, void **, long long, long long);
    /* Normalize a fail/pass/recover operand into an error value. */
    void *(*normalize_error_value)(void *, long long);
    /* Report a parameter pattern that did not match. */
    void (*param_pattern_fail)();
    void *(*make_char)(long long);
    void *(*make_byte)(long long);
    void *(*call_method_value_checked)(void *, void *, void **, long long,
                                       long long, void **);
    void *(*iter_begin)(void *, long long);
    long long (*iter_next)(void *, void **, void **);
    void (*iter_end)(void *);
    void (*handler_push_flags)(void *, long long, long long);
    void *(*take_failure_value)();
    void *(*call_spread_ex)(void *, void **, long long,
                            const unsigned char *, long long, long long,
                            void **);
    void *(*slot_store)(void *, long long, void *, long long, long long);
    void *(*param_store)(void *, long long, void *, long long);
    void *(*compound_op)(long long, void *, void *, long long);
    void *(*increment_op)(void *, long long);
    void *(*check_result)(void *, void **);
    void (*set_location)(long long, long long);
    /* Returns non-zero when the request was canceled or the execution
     * budget expired; generated loop backedges branch to error cleanup. */
    long long (*gc_safepoint)(void);
    /* Register borrowed operand-stack values for the duration of a helper
     * call that can re-enter script code and trigger collection. */
    void (*frame_roots_push)(void *, void **, long long);
    void (*frame_roots_pop)(void *);
    void *(*make_bytes)(const char *, long long);
    /* Scalar fast-path guards and unboxing (1 = int, 2 = float, 3 = bool). */
    long long (*value_kind)(void *);
    double (*float_value)(void *);
    long long (*bool_value)(void *);
    /* Shared scalar-contract slow paths.  Return an owned boxed value, or
     * nullptr after reporting a runtime error. */
    void *(*scalar_int_binary)(long long, long long, long long);
    void *(*scalar_float_binary)(long long, double, double);
    void *(*scalar_int_unary)(long long, long long);
    long long (*char_value)(void *);
    long long (*byte_value)(void *);
    void *(*scalar_byte_binary)(long long, long long, long long);
    void *(*scalar_byte_mixed_shift)(long long, long long, long long,
                                     long long);
    /* Guarded direct scalar self-call support: report whether the named
     * global binding currently resolves to the active native function. */
    long long (*scalar_self_guard)(long long, const char *, long long);
    /* Push/pop one diagnostic call frame around an unboxed internal call. */
    long long (*scalar_call_enter)(long long, long long);
    void (*scalar_call_leave)(long long);
    /* Resolve a guarded static scalar direct-call target to its internal
     * unboxed scalar ABI pointer. */
    void *(*scalar_direct_resolve)(long long, const char *, long long,
                                   long long);
    /* Validate a direct-call target (and its reachable scalar call graph). */
    long long (*scalar_direct_guard)(long long, const char *, long long,
                                     long long);
    /* Push one diagnostic frame for a direct scalar call target. */
    long long (*scalar_direct_call_enter)(long long, const char *, long long,
                                          long long, long long);
    /* Unboxed scalar tail-call trampoline: store target ABI + raw arguments,
     * then retrieve the pending target/argument buffer for the next call. */
    void (*scalar_tail_request)(void *, void *, long long);
    void *(*scalar_tail_take_entry)();
    void *(*scalar_tail_args)();
    /* Raw-name helpers avoid constructing temporary string values for
     * compile-time constant global / field / method names. */
    void *(*load_global_named)(long long, const char *, long long);
    void *(*store_global_named)(long long, const char *, long long, void *);
    long long (*check_redefine_named)(const char *, long long);
    void *(*get_field_named)(void *, const char *, long long);
    void *(*call_method_value_checked_named)(void *, const char *, long long,
                                              void **, long long, long long,
                                              void **, long long, long long);
    /* Combined slot operations for generic lowering. */
    void *(*binary_slots)(void *, long long, long long, long long, long long,
                          long long);
    void *(*binary_slot_const)(void *, long long, long long, void *,
                               long long);
    void *(*compound_slot)(void *, long long, long long, void *, long long,
                           long long);
    void *(*incdec_slot)(void *, long long, long long, long long, long long);
    void *(*slot_store_discard)(void *, long long, void *, long long,
                                long long);
    /* Compare two frame operands (slot/param/const) without boxing stack
     * copies; returns 1 (true), 0 (false) or -1 (invalid operands). */
    long long (*compare_frame_values)(void *, long long, long long, void *,
                                      long long, long long, void *, long long);
    /* Read a member/index from borrowed frame operands without boxing
     * stack copies.  Operand kinds: 0 slot, 1 param, 2 const. */
    void *(*get_index_frame_values)(void *, long long, long long, void *,
                                    long long, long long, void *, long long);
    /* Apply a binary operator to borrowed frame operands. */
    void *(*binary_frame_values)(void *, long long, long long, void *,
                                 long long, long long, void *, long long);
    /* Guarded boxed direct-call wrapper: capture the callee binding at the
     * load site, then invoke the native entry (or generic fallback) at the
     * call site without materialising a temporary function value. */
    void (*boxed_direct_prepare)(void *, long long, const char *, long long,
                                 long long);
    void *(*boxed_direct_call_handle)(void *, void **, long long, void **);
    void (*boxed_direct_prepare_frame)(void *, long long, long long,
                                       long long);
    /* Guarded field-index hint from the compiler's static type inference;
     * the runtime verifies the field name at that index before reading. */
    void *(*get_field_hint)(void *, long long, const char *, long long);
    /* Fused LoadSlot/LoadParam/LoadConst + GetFieldName path: read a field
     * from a borrowed frame operand without boxing the container. */
    void *(*get_field_frame_hint)(void *, long long, long long, void *,
                                  long long, const char *, long long);
    /* Arity-specialized boxed direct calls avoid a temporary argument array
     * in generated code for the common 0-3 argument cases. */
    void *(*boxed_direct_call_handle0)(void *, void **);
    void *(*boxed_direct_call_handle1)(void *, void *, void **);
    void *(*boxed_direct_call_handle2)(void *, void *, void *, void **);
    void *(*boxed_direct_call_handle3)(void *, void *, void *, void *,
                                       void **);
    /* Initialize the per-thread fast value/slot state for the current frame
     * and return its opaque descriptor.  Generated code reads the descriptor
     * to emit guarded inline int fast paths; slow paths stay on helpers. */
    void *(*fast_frame_init)(void *);
    /* Resolve a global binding to its value cell for functions whose body
     * cannot rebind globals; returns null when the binding is not int-safe. */
    void *(*fast_global_cell)(long long, const char *, long long);
    /* Borrow a global binding value without duplicating the wrapper. */
    void *(*borrow_global_named)(long long, const char *, long long);
    /* Invoke a borrowed callee with borrowed arguments (0-3 specialized). */
    void *(*borrowed_call_handle0)(void *, void **, long long, long long);
    void *(*borrowed_call_handle1)(void *, void *, void **, long long,
                                   long long);
    void *(*borrowed_call_handle2)(void *, void *, void *, void **, long long,
                                   long long);
    void *(*borrowed_call_handle3)(void *, void *, void *, void *, void **,
                                   long long, long long);
    void *(*borrowed_call_handle)(void *, void **, long long, void **,
                                  long long, long long);
    /* Field read with a per-frame inline-cache entry; slow path validates
     * the static field hint and updates the cache. */
    void *(*get_field_frame_hint_cached)(void *, long long, long long, void *,
                                         long long, const char *, long long,
                                         void *, long long, long long,
                                         long long);
    void *(*fast_field_cache_init)();
    /* No-op fast path for StoreBack when the preceding call produced no
     * inout token. */
    void (*store_back_checked)(void *, long long, long long, long long,
                               long long, long long);
    /* Construct with lazy source-location update on the slow path. */
    void *(*new_construct_checked)(long long, void **, long long, long long,
                                   long long, long long);
    /* Compound assignment on a global binding with exact binary-assign
     * semantics; consumes `value` and returns an owned result. */
    void *(*compound_global_named)(long long, const char *, long long,
                                   long long, void *);
    /* Allocate/enter a native frame and initialize the fast frame state in
     * one helper call.  The state descriptor exposes the frame pointer. */
    void *(*fast_frame_enter)(void **, long long, long long);
    /* Return a diagnostic-stack token that preserves all currently active
     * frames when passed to scalar_call_leave. */
    long long (*scalar_diag_base)();
    /* Constant-key global container read for unboxed scalar functions. */
    long long (*scalar_index_global)(long long, const char *, long long,
                                     long long, const char *, long long,
                                     long long, void *);
    /* Read one scalar field from a readonly value receiver for the shared
     * method scalar fast path. */
    long long (*scalar_receiver_field)(void *, long long, const char *,
                                       long long, long long, void *);
};

inline constexpr std::uint64_t kSkiAotHelpersVersion = 85;

/* One registered native function.  `entry` has the signature
 *   void *(*)(struct ski_aot_helpers *, void **args)
 * where args is the evaluated parameter array. */
struct ski_aot_entry {
    std::uint64_t bytecode_ir_hash;
    const char *name;
    void *entry;
    /* Internal unboxed scalar ABI for scalar-plan functions, or null. */
    void *scalar_abi;
    /* 128-bit code identity assigned at AOT build time.  Stored as two
     * little-endian 64-bit words so generated LLVM IR needs no byte array
     * escaping.  Find by bytecode_ir_hash remains available for legacy callers. */
    std::uint64_t code_id_low;
    std::uint64_t code_id_high;
};

/* Exported by a provider library as `ski_aot_entry_table`. */
struct ski_aot_entry_table {
    std::uint64_t version;
    std::uint64_t count;
    const struct ski_aot_entry *entries;
};

inline constexpr std::uint64_t kSkiAotEntryTableVersion = 3;
inline constexpr const char *kSkiAotEntryTableSymbol =
    "ski_aot_entry_table";
inline constexpr std::uint64_t kSkiAotManifestVersion = 1;
inline constexpr const char *kSkiAotManifestSymbol = "ski_aot_manifest";

/* Exported by a provider alongside the entry table.  `data` is the
 * canonical manifest byte string used to derive the provider id. */
struct ski_aot_manifest {
    std::uint64_t version;
    const std::uint8_t *data;
    std::uint64_t size;
};

#endif
