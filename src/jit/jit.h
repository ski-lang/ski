#ifndef SKI_JIT_H
#define SKI_JIT_H

#include "bytecode.h"
#include "diagnostics.h"
#include "gc.h"
#include "valuetype.h"
#include "vm_eval.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

struct eval_context;
struct function_def;

namespace ski {
namespace jit {

/*
 * Opaque compiled representation of one BytecodeIr.  Owned by the VM bridge's
 * per-function cache; release() unmaps the executable code.
 */
struct JitCode;

/*
 * Pending unboxed scalar tail-call request.  Generated scalar code stores the
 * resolved target entry/definition and raw arguments here before unwinding its
 * frame; a caller-side tail loop consumes it and invokes the next target
 * without growing the native stack.
 */
struct scalar_tail_request {
    void *entry = nullptr;
    function_def *def = nullptr;
    uint64_t args[16] = {};
    uint32_t argc = 0;
    bool pending = false;
};

/*
 * Per-call state passed to generated code.  The struct lives on the caller's
 * C++ stack for the duration of the JIT call, so it is also used by nested
 * JIT entries.
 */
struct thread_state {
    thread_state() {
        saves.reserve(16);
        package_restore_stack.reserve(4);
        source_restore_stack.reserve(4);
        handlers.reserve(4);
        defer_scopes.reserve(4);
        pending_out_tokens.reserve(16);
        diag_hot = diag_current_hot_state();
        error_line_slot = &g_error_line;
        error_column_slot = &g_error_column;
        private_package_slot = &current_private_package;
        gc_stress = gc_stress_enabled();
        free_int_head_slot = &free_int_head;
        free_int_count_slot = &free_int_count;
    }

    eval_context *ctx = nullptr;
    int max_depth = 0;
    int saved_handler_depth = 0;
    int handler_body_depth = 0;
    size_t frame_handler_mark = 0;
    size_t scope_mark = 0;
    /* Scope depth after the frame's own (prologue) scope was pushed. */
    size_t frame_scope_mark = 0;
    value_t *unwind_value = nullptr;
    std::string saved_package;
    std::string saved_source;
    std::string root_module;
    std::string root_source;
    bool root_set = false;
    bool saved_package_valid = false;
    bool saved_source_valid = false;
    bool top_level = false;
    bool tail_call = false;
    bool depth_counted = false;
    bool diag_pushed = false;
    int retained_diag_frames = 0;
    diag_runtime_state *diag_hot = nullptr;
    int *error_line_slot = nullptr;
    int *error_column_slot = nullptr;
    const std::string **private_package_slot = nullptr;
    bool gc_stress = false;
    int_value_t **free_int_head_slot = nullptr;
    size_t *free_int_count_slot = nullptr;
    const function_code *active_simple_code = nullptr;
    const function_def *active_def = nullptr;
    bool simple_fast_eligible = false;
    bool entered = false;
    uint64_t poll_countdown = 32;
    size_t frame_root_mark = static_cast<size_t>(-1);
    uint32_t fast_recursion_depth = 0;
    scalar_tail_request scalar_tail;
    /* Handoff signal: the next unboxed scalar tail target reuses the current
     * diagnostic frame instead of pushing a new one. */
    bool scalar_tail_shared_diag = false;

    /* Nested direct JIT calls reuse this state; save one entry per call.
     * Enter assigns every field, so the default constructor deliberately
     * leaves them uninitialized instead of zeroing the record each call. */
    struct call_save {
        call_save() noexcept {}
        int saved_handler_depth;
        int handler_body_depth;
        size_t frame_handler_mark;
        size_t scope_mark;
        size_t frame_scope_mark;
        size_t frame_defer_mark;
        bool entered;
        bool depth_counted;
        bool diag_pushed;
        bool tail_call;
        bool top_level;
        bool package_valid;
        bool source_valid;
        const std::string *private_package;
        const function_code *active_simple_code;
        const function_def *active_def;
        bool simple_fast_eligible;
        uint32_t fast_recursion_depth;
    };
    std::vector<call_save> saves;
    /* Pending package/source restores only for frames that switch files. */
    std::vector<std::string> package_restore_stack;
    std::vector<std::string> source_restore_stack;

    /*
     * Cells opened by JIT frames on this thread.  Each generated frame keeps
     * a mark (header slot) and closes the cells it created before freeing its
     * frame values.
     */
    std::vector<ski::intrusive_ptr<struct upvalue_cell>> open_cells;

    /*
     * Handlers pushed by JIT frames on this thread.  Each frame stores a mark
     * in its header and discards the entries it created on exit.  Captured
     * snapshots are plain state (not values) and are ended in LIFO order.
     */
    struct handler_state {
        int kind = 0; /* 0 = fail, 1 = recover */
        int32_t target = -1;
        int32_t stack_depth = 0;
        size_t scope_depth = 0;
        int body_depth = 0;
        int eval_handler_depth = 0;
        bool capture = false;
        eval_capture_snapshot snapshot;
    };
    std::vector<handler_state> handlers;

    /*
     * Deferred expressions per scope.  A JIT frame records its base depth and
     * runs every scope above it on exit; block PushScope/PopScope add/remove
     * one vector each.
     */
    struct defer_record {
        ski::bc::BytecodeIrPtr proto;
        std::vector<ski::intrusive_ptr<struct upvalue_cell>> upvalues;
    };
    std::vector<std::vector<defer_record>> defer_scopes;
    size_t frame_defer_mark = 0;

    /* Pending trampoline request produced by a non-self TAIL_CALL. */
    value_t *tail_callee = nullptr;
    std::vector<value_t *> tail_args;
    uint32_t tail_argc = 0;
    bool tail_pending = false;

    /* Set by generated CALL code: the call site's explicit type arguments,
     * consumed by the callee prologue. */
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *pending_type_args = nullptr;

    /* Set by generated CALL_METHOD code: the call site will write an
     * `&self` receiver back to its variable. */
    bool store_back_expected = false;

    /* Set by generated CALL code immediately before resolving a direct JIT
     * target; the VM bridge may populate this per-call-site cache. */
    ski::bc::DirectCallCacheEntry *pending_direct_cache = nullptr;

    /* Per-call receiver write-back tokens for direct JIT method frames that
     * reuse the cached function_def instead of cloning it per invocation. */
    std::vector<std::shared_ptr<struct inout_token>> pending_out_tokens;
};

/*
 * Callback used by generated CALL instructions.  The VM bridge installs an
 * implementation that tries a direct JIT entry first and falls back to the
 * normal VM/evaluator call path.  The callback takes ownership of `callee`
 * and every arg pointer.
 */
using invoke_fn = value_t *(*)(value_t *callee, value_t **args,
                               uint32_t argc);
/* Same, carrying explicit type arguments for the callee frame. */
using invoke_typed_fn = value_t *(*)(
    value_t *callee, value_t **args, uint32_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args);

/*
 * Struct constructor callback.  The VM bridge implements this on top of the
 * interpreter's struct metadata; the JIT only passes the descriptor and the
 * field values (ownership transfers to the callback).
 */
using construct_fn = value_t *(*)(const ski::bc::ConstructDesc &desc,
                                  value_t **fields);
using enum_construct_fn = value_t *(*)(const ski::bc::ConstructDesc &desc,
                                       value_t **fields);

/*
 * Pattern-parameter binder.  Called from the JIT prologue for functions
 * whose parameters use destructuring; it must push the function scope and
 * bind names before the body runs.  Values are borrowed and may be consumed
 * by setting entries to null.
 */
using bind_frame_fn = int (*)(function_def *def, value_t **values,
                              uint32_t argc);

void set_invoke(invoke_fn fn);
invoke_fn invoke();
void set_invoke_typed(invoke_typed_fn fn);
invoke_typed_fn invoke_typed();
void set_raw_invoke(invoke_fn fn);
invoke_fn raw_invoke();
void set_tail_invoke(invoke_fn fn);
invoke_fn tail_invoke();
void set_construct(construct_fn fn);
construct_fn construct();
void set_enum_construct(enum_construct_fn fn);
enum_construct_fn enum_construct();
void set_bind_frame(bind_frame_fn fn);
bind_frame_fn bind_frame();

/*
 * Match/handler support.  `op` is the bytecode opcode number and `index` its
 * operand.  `values` points at the JIT frame's value array so pattern
 * bindings can be installed into their slots.  Returns 1 on success, 0 for a
 * non-matching MatchTest, and -1 after reporting an error.
 */
using match_op_fn = int (*)(const ski::bc::BytecodeIr *proto, int op,
                            uint32_t index, value_t *subject,
                            value_t **values, int flags);
void set_match_op(match_op_fn fn);
match_op_fn match_op();

/*
 * Generator hooks installed by the VM bridge.  `step` advances a generator
 * value and returns false on error; `done` reports exhaustion.
 */
using generator_test_fn = bool (*)(value_t *value);
using generator_step_fn = bool (*)(value_t *value, value_t *&out, bool &done);
void set_generator_test(generator_test_fn fn);
generator_test_fn generator_test();
void set_generator_step(generator_step_fn fn);
generator_step_fn generator_step();

/* Enum construction (field-or-enum resolution) installed by the VM bridge. */
using build_enum_fn = value_t *(
    *)(const char *source, const char *name, const char *variant,
       std::vector<std::pair<std::string, value_t *>> &fields,
       const std::vector<bool> &spread,
       const std::vector<std::shared_ptr<const struct type_constraint>>
           &type_args);
void set_build_enum(build_enum_fn fn);
build_enum_fn build_enum();

/*
 * Runs a scope's deferred expressions (LIFO) installed by the VM bridge.  The
 * callback mirrors the VM's run_defer_scope, including eval-control handling.
 */
using run_defer_scope_fn = void (*)(
    std::vector<thread_state::defer_record> &records);
void set_run_defer_scope(run_defer_scope_fn fn);
run_defer_scope_fn run_defer_scope();

/* Package loading installed by the VM bridge (top-level IMPORT). */
using import_fn = value_t *(*)(const char *path, const char *base,
                               std::string *package_out, std::string &error);
void set_import(import_fn fn);
import_fn import();

/*
 * Fast-path call resolver installed by the VM bridge.  Returns a native entry
 * for an already-compiled callee, or null when the generic invoke path must
 * be used.  It must not consume the callee or its arguments.
 */
using direct_fn = void *(*)(value_t *callee, value_t **args, uint32_t argc,
                            thread_state *ts, function_def **def_out,
                            uint64_t static_args);
void set_direct(direct_fn fn);
direct_fn direct();

/*
 * Resolve and validate a static scalar direct-call target for the JIT scalar
 * ABI.  Installed by the VM bridge; the callback guarantees the target has a
 * compiled internal scalar entry and recursively validates its reachable
 * scalar bindings.  `target_def_out` may be null for pure guard checks.
 */
using scalar_direct_resolve_fn = void *(*)(
    function_def *caller_def, const ski::bc::BytecodeIr *caller_proto,
    uint32_t slot, uint32_t name_index, uint64_t signature,
    function_def **target_def_out);
void set_scalar_direct_resolve(scalar_direct_resolve_fn fn);
scalar_direct_resolve_fn scalar_direct_resolve();

/*
 * Cached method dispatch installed by the VM bridge.  Generated CALL_METHOD
 * sites use this to skip the generic member lookup when the receiver's type
 * and method are already known.  On success it consumes the receiver and the
 * argument pointers; when the generic path must run it returns
 * method_fallback_marker() and leaves them untouched.
 */
using invoke_method_cached_fn = value_t *(
    *)(value_t *receiver, const char *name, value_t **args, uint32_t argc,
       ski::bc::MethodCallCacheEntry *cache, thread_state *ts);
void set_invoke_method_cached(invoke_method_cached_fn fn);
invoke_method_cached_fn invoke_method_cached();
using invoke_method_cached_borrowed_fn = value_t *(
    *)(value_t *receiver, const char *name, value_t **args, uint32_t argc,
       ski::bc::MethodCallCacheEntry *cache, thread_state *ts);
void set_invoke_method_cached_borrowed(
    invoke_method_cached_borrowed_fn fn);
invoke_method_cached_borrowed_fn invoke_method_cached_borrowed();
value_t *method_fallback_marker();

/* True when the runtime switch (SKI_JIT=1) enables the JIT. */
bool available();

/* Compile-time and BytecodeIr-level eligibility check. */
bool can_compile(const ski::bc::BytecodeIr &proto, bool top_level = false,
                 bool pattern_frame = false);

/* True when proto is eligible for the unboxed scalar JIT entry. */
bool can_compile_scalar_proto(const ski::bc::BytecodeIr &proto);

/*
 * Compile one BytecodeIr.  `top_level` selects statement semantics for the
 * implicit end-of-code result (the VM returns the top operand for statements,
 * while a function fallthrough returns null).
 */
JitCode *compile(const ski::bc::BytecodeIr &proto, bool top_level = false,
                 bool pattern_frame = false);

/* Execute a compiled BytecodeIr.  Takes ownership of the argument pointers. */
value_t *enter(JitCode *code, thread_state *ts, function_def *def,
               value_t **args, uint32_t argc);

/* Raw native entry point of compiled code, for direct JIT-to-JIT calls. */
void *entry(JitCode *code);

/* Internal unboxed scalar ABI entry, or null for non-scalar code. */
void *scalar_internal_entry(JitCode *code);

/* Release executable memory and the JitCode object. */
void release(JitCode *code);

} // namespace jit
} // namespace ski

#endif
