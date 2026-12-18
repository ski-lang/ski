#ifndef _EVAL_H_
#define _EVAL_H_
#include "ast.h"
#include "vm_eval.h"

#include <memory>
#include <string>
#include <vector>

struct scope_t;

/* Explicit type arguments of a generic call (f[int](...)), in source
 * order.  Empty or absent for ordinary calls. */
using call_type_args =
    std::vector<std::shared_ptr<const struct type_constraint>>;

struct value_t *eval(struct ast *);
struct value_t *call_value_args(
    struct value_t *callee, std::vector<struct value_t *> args);
/* Same, carrying the explicit type arguments of the call site. */
struct value_t *call_value_args_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    call_type_args type_args);
/* `launch callee(args)`; evaluates args left-to-right on a new fiber. */
struct value_t *launch_value(struct value_t *callee, struct ast *args_ast,
                             bool observed = false,
                             const call_type_args *type_args = nullptr);
/* Compiler-recognized direct async builtin call: invoke the raw
 * task-returning builtin without starting an outer fiber. */
struct value_t *raw_async_value(struct value_t *callee, struct ast *args_ast,
                                const call_type_args *type_args = nullptr);
struct value_t *call_value_args_raw(
    struct value_t *callee, std::vector<struct value_t *> args);
/* Same, carrying explicit type arguments for the callee frame. */
struct value_t *call_value_args_raw_typed(
    struct value_t *callee, std::vector<struct value_t *> args,
    call_type_args type_args);

/* Suppress and record runtime errors until eval_capture_end. */
void eval_capture_begin(struct eval_capture_snapshot &snapshot);
/* Restore the previous state and return any fail or runtime error. */
struct eval_capture_result eval_capture_end(
    const struct eval_capture_snapshot &snapshot);
/* Raise a structured error through the normal fail control flow.
   Takes ownership of `error`. */
void eval_raise(struct value_t *error);
/* Request an uncatchable generator close unwind. */
void eval_request_close();

void eval_pushscope();
void eval_push_isolated_scope();
void eval_push_closure_scope(const std::shared_ptr<struct scope_t> &parent);
void eval_popscope();
void eval_begin_root_defers();
void eval_run_root_defers();

bool eval_control_pending();
void eval_finish_statement_control();

#endif