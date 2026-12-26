#ifndef SKI_VM_H
#define SKI_VM_H

#include "pattern.h"
#include "valuetype.h"
#include "bytecode.h"
#include "ipc_native_protocol.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

struct ast;
struct function_code;
struct function_def;

struct thread_transfer_function;
struct thread_transfer_heap;
struct thread_transfer_heap_node;
struct thread_transfer_container;
struct thread_transfer_value;

struct thread_transfer_field {
    std::string name;
    std::shared_ptr<thread_transfer_value> value;
};

/* One value captured by a BytecodeIr-backed thread entry or a transferred
 * function.  `Data` values are owned data-only snapshots; `Function` values
 * point at another prepared BytecodeIr payload.  `Container` values hold nested
 * transfer values so containers may mix data, functions, heaps and
 * namespaces. */
struct thread_transfer_value {
    enum class Kind { Null, Data, Namespace, Function, Heap, Container };
    Kind kind = Kind::Null;
    std::shared_ptr<struct value_t> data;
    std::vector<thread_transfer_field> fields;
    std::shared_ptr<struct thread_transfer_function> function;
    std::shared_ptr<struct thread_transfer_heap> heap;
    std::shared_ptr<struct thread_transfer_container> container;
};

struct thread_transfer_container {
    enum class Kind { List, Dict, Set, Deque };
    Kind kind = Kind::List;
    std::vector<thread_transfer_value> items;
    std::vector<std::pair<thread_transfer_value, thread_transfer_value>>
        entries;
    uint64_t capacity = 0;
};

struct thread_transfer_heap_node {
    thread_transfer_value value;
    uint32_t rank = 0;
    uint32_t left = UINT32_MAX;
    uint32_t right = UINT32_MAX;
};

struct thread_transfer_heap {
    thread_transfer_value less;
    std::vector<thread_transfer_heap_node> nodes;
    uint32_t root = UINT32_MAX;
    uint64_t size = 0;
};

/* A function prepared in the parent thread and reconstructed in the child. */
struct thread_transfer_function {
    std::string name;
    ski::bc::BytecodeIrPtr proto;
    /* Parallel to proto->upvalues. */
    std::vector<thread_transfer_value> captures;
    /* Parallel to proto->upvalues: parent-frame slot index or UINT32_MAX. */
    std::vector<uint32_t> upvalue_slots;
    /* Parallel to proto->nparams; null entries mean the parameter is
     * required.  Defaults travel as compiled Protos and are evaluated where
     * the function is called. */
    std::vector<ski::bc::BytecodeIrPtr> defaults;
    /* Optional compiled parameter-pattern set, parallel to the symlist. */
    ski::bc::BytecodeIrPtr pattern_proto;
    std::vector<uint32_t> pattern_roots;
    /* Runtime-only hint: this function value is attached as a type method
     * even when the cached BytecodeIr predates method registration. */
    bool is_method_hint = false;
};

struct thread_transfer_module {
    std::string key;
    std::string path;
    std::string base;
    thread_transfer_value value;
};

struct thread_transfer_type_field {
    std::string name;
    struct type_constraint type;
    bool has_default = false;
    bool implicit_default = false;
    bool type_omitted = false;
    uint32_t default_index = UINT32_MAX;
    std::shared_ptr<struct thread_transfer_function> default_function;
};

struct thread_transfer_type_variant {
    std::string name;
    std::vector<thread_transfer_type_field> fields;
};

struct thread_transfer_type {
    bool is_enum = false;
    std::string source;
    std::string package;
    std::string module;
    std::string name;
    bool exported = false;
    std::vector<std::string> generic_params;
    std::vector<std::string> generic_defaults;
    std::vector<std::string> generic_constraints;
    std::vector<thread_transfer_type_field> fields;
    std::vector<thread_transfer_type_variant> variants;
    std::vector<std::pair<std::string,
                          std::shared_ptr<struct thread_transfer_function>>>
        methods;
    std::vector<uint32_t> method_indices;
};

/* Opaque memo table used while materializing one transfer graph. */
struct thread_transfer_context;

enum class ParamPatternResult {
    Matched,
    NotMatched,
    Unsupported
};

/* Enabled by default; --no-vm or SKI_VM=0 selects the AST backend. */
bool ski_vm_enabled();
/*
 * Turn the VM on or off.  This only affects work that has not been compiled
 * yet: functions with a cached BytecodeIr continue to run through the VM even
 * after the VM is disabled, because their source AST may already be gone.
 */
void ski_vm_set_enabled(bool enabled);

/* Enable/disable VM statistics and print the final report. */
void ski_vm_set_stats(bool enabled);
void ski_vm_stats_report();
void ski_vm_stats_merge_thread();

/*
 * Execute a top-level statement through the VM.  Falls back to eval() when
 * the VM is disabled or the statement cannot be compiled safely.
 */
struct value_t *ski_vm_eval_statement(struct ast *statement);

/* Entry statement recording for application images.  While a record is
 * active, every top-level statement BytecodeIr compiled for the entry script is
 * appended in execution order. */
void ski_vm_begin_statement_record(std::vector<std::string> &records);
void ski_vm_end_statement_record();
bool ski_vm_statement_record_active();
bool ski_vm_record_statement(struct ast *statement);
/* Keep a nested evaluation from appending its own BytecodeIr to the record. */
void ski_vm_statement_record_suspend();
void ski_vm_statement_record_resume();

/*
 * Try to execute a function body through the VM.  The caller must already
 * have pushed the function scope and bound the parameters.
 *
 * Returns false if the body could not be compiled and the caller should use
 * the AST interpreter instead.  Returns true when the VM ran; `out` then
 * contains the body result/control value (possibly NULL after an error).
 */
bool ski_vm_try_execute_function_body(
    const ski::intrusive_ptr<function_def> &def, struct value_t *&out);

/*
 * True when bytecode compilation rejected the function body with a source
 * error.  The compiler has already reported it, so callers must not retry the
 * body through the AST interpreter.
 */
bool ski_vm_function_had_semantic_error(const function_code *code);

/*
 * Compile a generator body before the generator value is created, so source
 * errors (for example goto inside a generator) surface at the call site
 * instead of on the first iteration.  Returns false after a semantic error
 * has been reported.
 */
bool ski_vm_prepare_generator_body(
    const ski::intrusive_ptr<function_def> &def);

/*
 * Best-effort compile of methods reachable from a value into shared bytecode
 * caches before the value is handed to an AST-mode worker thread.  Custom key
 * methods are mandatory; other method failures are ignored so unused methods
 * do not block transfer.
 */
bool ski_vm_prepare_value_methods(const struct value_t *value);

/* Try to evaluate one default-parameter expression in the current scope.
 * `args` holds the already-bound values of parameters before `index`. */
bool ski_vm_try_eval_default(const ski::intrusive_ptr<function_def> &def,
                               int index,
                               const std::vector<struct value_t *> &args,
                               struct value_t *&out);

/*
 * Match one destructuring parameter using its compiled descriptor.
 *
 * `Unsupported` means the pattern has not been compiled (or compilation
 * failed); the caller should fall back to the AST matcher.  `NotMatched`
 * leaves any partial bindings in `bindings`; the caller owns and frees them.
 */
ParamPatternResult ski_vm_match_parameter_pattern(
    const ski::intrusive_ptr<function_def> &def, int index,
    struct value_t *value, std::vector<pattern_binding> &bindings);

/* Drop cached bytecode before a function_code is freed. */
void ski_vm_forget_function_code(struct function_code *code);
/* Clear VM-side function caches before runtime/type teardown. */
void ski_vm_shutdown();

/*
 * Prepare an immutable BytecodeIr for a thread entry function.
 * The function must be a synchronous, one-parameter function whose body can
 * run without the parent's global scope.  Captured upvalues are carried by
 * value and re-bound in the child runtime.
 */
bool ski_vm_prepare_thread_proto(
    const struct value_t *function, ski::bc::BytecodeIrPtr &proto,
    std::string &error);

/* Prepare a function value for transfer as a child-side function.  Bodies
 * must not contain nested functions, defers, default/pattern/variadic
 * parameters, or methods. */
bool ski_vm_prepare_thread_helper(
    const struct value_t *function, ski::bc::BytecodeIrPtr &proto,
    std::string &error);

/* Materialize a prepared transfer graph in the current (child) thread. */
std::shared_ptr<thread_transfer_context>
ski_vm_thread_transfer_context_create();
bool ski_vm_materialize_thread_value(
    const std::shared_ptr<thread_transfer_context> &context,
    const struct thread_transfer_value &value, struct value_t *&out,
    std::string &error);

/* Attach transferred methods and field defaults to registered types. */
bool ski_vm_apply_thread_types(
    const std::shared_ptr<thread_transfer_context> &context,
    const std::vector<struct thread_transfer_type> &types,
    std::string &error);

/* Collect free-variable names actually read by a function value's nested
 * closures.  Only names loaded through upvalue opcodes are reported so a
 * worker does not have to transfer unused enclosing bindings. */
void ski_vm_collect_nested_upvalue_names(
    const std::shared_ptr<struct function_code> &code,
    std::vector<std::string> &names);

/* Serialize a prepared thread payload into a portable byte stream. */
bool ski_vm_serialize_thread_payload(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::string &bytes, std::string &error);

/* Collect the struct/enum metadata required by an in-process thread entry. */
bool ski_vm_collect_thread_types(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types, std::string &error);

/* Fill transferable default parameter values for a captured function. */
bool ski_vm_prepare_function_defaults(
    const ski::intrusive_ptr<struct function_def> &def,
    std::shared_ptr<struct thread_transfer_function> &payload,
    std::string &error);

/* Native-AOT cross-process entry payloads (SKNP Native Entry Protocol entry
 * descriptor).  The native path is used when an active native provider/image
 * is loaded; otherwise callers may use the SKPR Bytecode Entry Transport
 * compatibility path. */
bool ski_vm_native_ipc_available();
/* SKPR Bytecode Entry Transport compatibility policy.  Always false in the
 * native-AOT runtime.  Can be disabled in bytecode/source modes with
 * SKI_IPC_NATIVE_ONLY=1, SKI_IPC_STRICT_NATIVE=1, or
 * SKI_IPC_BYTECODE_FALLBACK=0 (legacy alias: SKI_IPC_PROTO_FALLBACK=0). */
bool ski_vm_skpr_bytecode_entry_allowed();
bool ski_vm_serialize_thread_payload_native(
    const std::shared_ptr<struct thread_transfer_function> &entry,
    const std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    const std::vector<struct thread_transfer_module> &modules,
    std::string &bytes, std::string &error);
bool ski_vm_prepare_native_entry_provider(
    const std::string &entry_bytes, std::shared_ptr<void> &session,
    std::string &error);
bool ski_vm_deserialize_thread_payload_native(
    const std::string &bytes,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error);
/* Propagate the active native provider/image into worker threads. */
struct native_ipc_thread_env {
    void *provider = nullptr;
    const void *image = nullptr;
};
native_ipc_thread_env ski_vm_capture_native_ipc_env();
void ski_vm_install_native_ipc_env(const native_ipc_thread_env &env);
void ski_vm_clear_native_ipc_env();

/* Serialize a data-only Message payload for process IPC. */
bool ski_vm_serialize_message_payload(const struct value_t *value,
                                        std::string &bytes,
                                        std::string &error);
bool ski_vm_deserialize_message_payload(const std::string &bytes,
                                          struct value_t *&value,
                                          std::string &error);
/* Type table for a Message payload, serialized beside it.  The receiver
 * registers these types before decoding the payload value. */
bool ski_vm_serialize_message_types(const struct value_t *value,
                                      std::string &bytes,
                                      std::string &error);
bool ski_vm_register_message_types(
    const std::string &bytes,
    std::vector<struct thread_transfer_type> &types, std::string &error);

/* Streaming native worker protocol helpers. */
struct native_ipc_handle_binding {
    std::string name;
    std::uint32_t kind = 0;
};

bool ski_vm_native_worker_prepare_frames(
    const std::string &entry_bytes,
    const struct value_t *message_payload,
    std::uint32_t request_id,
    std::string &hello_frame,
    std::string &invoke_frame,
    std::string &error,
    const std::vector<native_ipc_handle_binding> *handles = nullptr);
bool ski_vm_native_worker_prepare_invoke(
    const std::string &entry_bytes,
    const struct value_t *message_payload,
    std::uint32_t request_id,
    std::string &invoke_frame,
    std::string &error,
    const std::vector<native_ipc_handle_binding> *handles = nullptr);
bool ski_vm_native_worker_open_providers(
    const std::vector<ski::ipc::ProviderRef> &providers,
    std::shared_ptr<void> &session, std::string &error);
bool ski_vm_native_worker_decode_invoke(
    const ski::ipc::EntryDescriptorMessage &descriptor,
    const ski::ipc::WireValue &message_value,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    struct value_t *&message_payload,
    std::string &error);
bool ski_vm_native_worker_encode_result(
    const struct value_t *value,
    ski::ipc::WireValue &wire,
    std::vector<ski::ipc::TypeDesc> &types,
    std::string &error);
bool ski_vm_native_worker_decode_result_frame(
    const std::string &frame, struct value_t *&envelope,
    std::string &error);

/* Deserialize a thread payload previously produced by
 * ski_vm_serialize_thread_payload. */
bool ski_vm_deserialize_thread_payload(
    const std::string &bytes,
    std::shared_ptr<struct thread_transfer_function> &entry,
    std::vector<std::pair<std::string, thread_transfer_value>> &globals,
    std::vector<struct thread_transfer_module> &modules,
    std::vector<struct thread_transfer_type> &types,
    std::string &error);

#endif
