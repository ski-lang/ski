#ifndef SKI_EVAL_CONTEXT_H
#define SKI_EVAL_CONTEXT_H

#include "scopestack.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

struct ast;
struct type_constraint;

/*
 * Runtime type-parameter environment of one call frame.  Bindings map a
 * generic parameter name (for example T) to the constraint it stands for in
 * this frame; they are plain C++ data and never participate in GC.  A frame
 * is pushed for every call so an inner function cannot see an outer
 * function's parameters; an empty frame means "unknown, keep erased".
 */
struct type_env_binding {
    std::string name;
    std::shared_ptr<const struct type_constraint> type;
};

struct type_env_frame {
    std::vector<type_env_binding> bindings;
};

void type_env_push(const struct value_t *receiver = nullptr,
                   const struct function_code *code = nullptr,
                   const std::vector<std::shared_ptr<
                       const struct type_constraint>> *explicit_args =
                       nullptr);
void type_env_pop();
std::size_t type_env_depth();
void type_env_truncate(std::size_t depth);
/* Innermost frame only; null when unbound. */
std::shared_ptr<const struct type_constraint> type_env_lookup(
    const char *name);

struct type_env_guard {
    explicit type_env_guard(
        const struct value_t *receiver = nullptr,
        const struct function_code *code = nullptr,
        const std::vector<std::shared_ptr<const struct type_constraint>>
            *explicit_args = nullptr) {
        type_env_push(receiver, code, explicit_args);
    }
    ~type_env_guard() { type_env_pop(); }
    type_env_guard(const type_env_guard &) = delete;
    type_env_guard &operator=(const type_env_guard &) = delete;
};

enum eval_control_kind {
    EVAL_CONTROL_NONE,
    EVAL_CONTROL_FAIL,
    EVAL_CONTROL_RECOVER,
    /* Internal, non-catchable unwind used by generator.close. */
    EVAL_CONTROL_CLOSE
};

struct eval_context {
    scope_context scopes;
    eval_control_kind control = EVAL_CONTROL_NONE;
    value_t *control_value = NULL;
    int handler_depth = 0;
    const char *pending_label = NULL;
    int runtime_error_count = 0;
    /* VM frame depth; kept separate from the AST call-depth counter. */
    int vm_call_depth = 0;
    /* Pending VM defer records across the current fiber's VM frames. */
    int vm_defer_count = 0;
    bool capture_errors = false;
    bool has_captured_error = false;
    std::string captured_error;
    std::string captured_source;
    int captured_line = 0;
    int captured_column = 0;
    std::vector<error_frame> captured_trace;
    std::vector<std::vector<struct ast *>> defer_stack;
    /* Per-call type-parameter environments, innermost last. */
    std::vector<type_env_frame> type_envs;
    size_t gc_root_mark = 0;
    /* Optional capture of the last top-level expression result (script eval). */
    bool collect_eval_statement_result = false;
    struct value_t *eval_statement_result = nullptr;

    eval_context();
    eval_context(const eval_context &) = delete;
    eval_context &operator=(const eval_context &) = delete;
    ~eval_context();
};

eval_context &active_eval_context();
void set_active_eval_context(eval_context *context);

#endif
