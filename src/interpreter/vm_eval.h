#ifndef SKI_VM_EVAL_H
#define SKI_VM_EVAL_H

#include "eval_context.h"
#include "pattern.h"
#include "valuetype.h"

#include <memory>
#include <string>
#include <vector>

struct scope_t;
struct symlist;

/*
 * Narrow evaluator interface used by the bytecode executor.  The
 * value/control wrappers are implemented by vm_eval_runtime.cpp, which sits
 * below the AST layer; only ski_vm_call_value_args remains in
 * vm_bridge.cpp because it needs the evaluator call path.
 */

struct eval_capture_snapshot {
    bool capture_errors = false;
    bool has_captured_error = false;
    std::string captured_error;
    std::string captured_source;
    int captured_line = 0;
    int captured_column = 0;
    std::vector<error_frame> captured_trace;
    int runtime_error_count = 0;
};

struct eval_capture_result {
    bool failed = false;
    struct value_t *error = NULL;
};

void ski_vm_eval_capture_begin(struct eval_capture_snapshot &snapshot);
struct eval_capture_result ski_vm_eval_capture_end(
    const struct eval_capture_snapshot &snapshot);
void ski_vm_eval_raise(struct value_t *error);
void ski_vm_eval_pushscope();
void ski_vm_eval_push_isolated_scope();
void ski_vm_eval_push_closure_scope(
    const std::shared_ptr<struct scope_t> &parent);
void ski_vm_eval_popscope();
void set_eval_control(enum eval_control_kind kind, struct value_t *value);
struct value_t *take_eval_control(enum eval_control_kind kind);

struct value_t *ski_vm_call_value_args(
    struct value_t *callee, std::vector<struct value_t *> args);
/* Same, but the callee frame receives the explicit type arguments of the
 * call site (f[int](...)). */
struct value_t *ski_vm_call_value_args_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args);
struct value_t *ski_vm_call_value_args_raw(
    struct value_t *callee, std::vector<struct value_t *> args);
/* Raw invoke carrying explicit type arguments for the callee frame. */
struct value_t *ski_vm_call_value_args_raw_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    std::vector<std::shared_ptr<const struct type_constraint>> type_args);
/*
 * Try a JIT call from the generic evaluator path.  Returns true when the JIT
 * consumed `args`; `*out` then holds the result.  On false, args are untouched.
 */
bool ski_vm_try_jit_call_args(
    struct value_t *callee, std::vector<struct value_t *> &args,
    struct value_t **out,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args = nullptr,
    uint64_t static_args = 0);
struct value_t *ski_vm_read_member_value(
    struct value_t *container, struct value_t *index,
    bool field_access = false);

struct value_t *ski_vm_assign_symbol_value(
    const char *name, struct value_t *value);
struct value_t *ski_vm_compound_symbol_value(
    const char *name, int op, struct value_t *value);
struct value_t *ski_vm_increment_symbol_value(
    const char *name, int delta, bool prefix);
struct value_t *ski_vm_assign_symbol_direct(
    struct symbol *sym, struct value_t *value);
struct value_t *ski_vm_compound_symbol_direct(
    struct symbol *sym, int op, struct value_t *value);
struct value_t *ski_vm_increment_symbol_direct(
    struct symbol *sym, int delta, bool prefix);

struct value_t *ski_vm_assign_index_symbol(
    struct symbol *base, const char *base_name,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, const std::vector<bool> &slices,
    struct value_t *value);
struct value_t *ski_vm_compound_index_symbol(
    struct symbol *base, const char *base_name, int op,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields, struct value_t *value);
struct value_t *ski_vm_increment_index_symbol(
    struct symbol *base, const char *base_name, int delta, bool prefix,
    std::vector<struct value_t *> &indices,
    const std::vector<bool> &fields);

struct value_t *ski_vm_take_eval_control(enum eval_control_kind kind);
bool ski_vm_switch_value_supported(const struct value_t *value);
struct value_t *ski_vm_do_compare(
    int op, struct value_t *left, struct value_t *right);
struct value_t *ski_vm_apply_binary_value(
    int op, struct value_t *left, struct value_t *right);
const char *ski_vm_import_binding_name(const char *path);

struct value_t *ski_vm_default_value_for_type(
    const struct type_constraint *type);
bool ski_vm_validate_function_params(
    const char *name, struct symlist *params);

namespace ski {
namespace bc {
struct BytecodeIr;
}
} // namespace ski

bool ski_vm_match_exhaustive(const ski::bc::BytecodeIr &proto,
                             uint32_t arms_index, struct value_t *subject);
bool ski_vm_match_pattern(const ski::bc::BytecodeIr &proto,
                          uint32_t pattern_index, struct value_t *subject,
                          std::vector<struct pattern_binding> &bindings);

#endif
