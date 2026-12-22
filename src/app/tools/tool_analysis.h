#ifndef SKI_TOOL_ANALYSIS_H
#define SKI_TOOL_ANALYSIS_H

#include <string>
#include <vector>

#include "diag_collect.h"
#include "typecheck.h"

struct analysis_options {
    std::string source_name;
    std::string encoding;
    std::vector<std::string> package_dirs;
    ski::typecheck::Mode typecheck_mode = ski::typecheck::Mode::Warn;
    bool keep_going = true;
    bool suppress_text = false;
    /* Syntax-only callers can disable imported macro resolution so they never
     * touch package files. */
    bool resolve_macros = true;
    /* Diagnostic-only callers (lint, format validation) skip symbol and type
     * signature collection that only language-server tooling consumes. */
    bool collect_symbols = true;
    bool collect_types = true;
};

struct analysis_symbol {
    std::string name;
    std::string type;
    bool callable = false;
    bool is_macro = false;
    /* Primary declaration keyword when known (`func`, `let`, `const`, ...). */
    std::string kind;
    /* Ready-to-display declaration, e.g. `func add(a: int): int` or
     * `macro wrap(T: type, v: expr)`. */
    std::string signature;
};

struct analysis_type_member {
    std::string name;
    /* `field`, `method`, `constructor` or `variant`. */
    std::string kind;
    std::string type;
    /* Ready-to-display member declaration, e.g. `func norm(self: Point):
     * float` or `x: float`. */
    std::string signature;
};

struct analysis_type_info {
    std::string name;
    /* `struct`, `enum` or `proto`. */
    std::string kind;
    /* Ready-to-display declaration with generic parameters/constraints. */
    std::string signature;
    std::vector<analysis_type_member> members;
};

struct analysis_result {
    int error_count = 0;
    std::vector<diagnostic_record> diagnostics;
    /* Symbols visible after the check-only parse.  Used by LSP completion and
     * hover; values are copied before the analysis scope is torn down. */
    std::vector<analysis_symbol> symbols;
    /* Type/protocol declarations owned by the analyzed source. */
    std::vector<analysis_type_info> types;
};

/* Analyze decoded UTF-8 source text without executing runtime-effect
 * statements.  The caller is responsible for reading/decoding the file. */
analysis_result analyze_source_text(const std::string &source,
                                    const analysis_options &options);

#endif
