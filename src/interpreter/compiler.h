#ifndef SKI_COMPILER_H
#define SKI_COMPILER_H

#include "bytecode.h"

#include <memory>
#include <string>
#include <vector>

struct ast;
struct function_code;

/*
 * Compiled destructuring patterns for a function's parameter list.
 *
 * `roots[i]` is the pattern index for parameter `i` in `proto->patterns`,
 * or UINT32_MAX when that parameter has no pattern.  The set is cached on
 * `function_code` so the source AST can be released independently of when
 * the function is first called.
 */
struct compiled_pattern_set {
    ski::bc::BytecodeIrPtr proto;
    std::vector<uint32_t> roots;
    bool failed = false;
};

/*
 * Compile a top-level statement or a function body into bytecode.
 *
 * The compiler has no AST escape hatch.  Unsupported nodes report failure by
 * returning nullptr; the caller then runs the whole statement/function with
 * the AST interpreter.
 */
ski::bc::BytecodeIrPtr ski_compile_statement(struct ast *statement,
                                            const std::string &module,
                                            std::string &error);

/*
 * Reject defers that reference a local declaration that appears later in
 * the same function/block.  This is a source-level check so both the AST
 * and bytecode backends enforce the same declaration-before-use rule.
 */
bool ski_validate_defer_references(struct ast *statement,
                                     std::string &error,
                                     int *error_line = nullptr,
                                     int *error_column = nullptr);

/*
 * Source-level label checks for the AST backend: reject duplicate labels and
 * goto inside generator functions, and warn about labels no goto/break/
 * continue references.  The bytecode compiler performs the same checks while
 * compiling, so callers only run this when the VM is disabled.
 */
void ski_check_function_labels(struct function_code *code,
                                 struct ast *body);

ski::bc::BytecodeIrPtr ski_compile_function_body(struct function_code *code,
                                                 const std::string &module,
                                                 std::string &error);

/* Compile one default-parameter expression in the function's parameter scope. */
ski::bc::BytecodeIrPtr ski_compile_default_expression(
    struct function_code *code, struct ast *expression, int index,
    const std::string &module, std::string &error);

/*
 * Best-effort declaration check for field defaults: compile the expression
 * and reject free-name loads that refer to the receiver or a sibling field.
 * Expressions the compiler cannot handle are left to run-time checking.
 */
bool ski_check_default_references(
    struct function_code *code, struct ast *expression,
    const std::vector<std::string> &forbidden,
    const std::string &module, std::string &error);

/* Compile every destructuring parameter pattern for `code`. */
std::shared_ptr<const compiled_pattern_set>
ski_compile_parameter_patterns(struct function_code *code,
                                 const std::string &module,
                                 std::string &error);

/* Install the frontend entry points consumed by the exec host seam
 * (source_compile.h).  Called by the CLI and embedding entry points; the
 * standalone runtime never installs them. */
void install_frontend_source_hooks();

#endif
