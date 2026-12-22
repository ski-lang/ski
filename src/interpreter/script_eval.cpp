#include "script_eval.h"

#include "diag_collect.h"
#include "diagnostics.h"
#include "eval.h"
#include "eval_context.h"
#include "package.h"
#include "parser_lock.h"
#include "repl.h"
#include "runtime_state.h"
#include "typecheck.h"
#include "valuetype.h"

#include "parser.hpp"

#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

extern FILE *yyin;
extern int indent_count;
extern int yychar;
extern YYSTYPE yylval;
extern int yynerrs;
void parser_begin_nested_parse();
void parser_end_nested_parse();

bool script_eval(const std::string &source,
                 const script_eval_options &options,
                 struct value_t *&result, std::string &error) {
    result = NULL;
    error.clear();
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)source;
    (void)options;
    error = "source script evaluation is not available in this runtime";
    return false;
#else
    std::unique_lock<std::recursive_timed_mutex> parse_gate(
        package_parse_gate(), std::defer_lock);
    if (!parse_gate.try_lock_for(std::chrono::milliseconds(10000))) {
        error = "script eval parser is busy";
        return false;
    }
    std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
    parser_lock_depth_guard depth_guard;

    const int saved_char = yychar;
    const YYSTYPE saved_lval = yylval;
    const int saved_errs = yynerrs;
    FILE *const saved_yyin = yyin;
    const int saved_indent = indent_count;
    scanner_checkpoint *const scan_cp = scanner_checkpoint_save();
    diag_source_checkpoint diag_cp;
    diag_save_source(diag_cp);

    const bool saved_interactive = g_interactive;
    const int saved_runtime_errors =
        active_eval_context().runtime_error_count;
    const bool saved_invalid = g_statement_invalid;
    const int errors_before = diag_error_count();
    const std::string saved_import_base =
        package_current_import_base();

    g_interactive = false;
    g_statement_invalid = false;
    ++g_package_loading;
    if (!options.base_dir.empty())
        package_set_import_base(options.base_dir);

    std::string parse_source = source;
    size_t last = parse_source.find_last_not_of(" \t\r\n");
    if (last == std::string::npos) {
        parse_source.push_back('\n');
    } else {
        char tail = parse_source[last];
        if (tail != ';' && tail != '}')
            parse_source.insert(last + 1, ";");
        if (parse_source.empty() || parse_source.back() != '\n')
            parse_source.push_back('\n');
    }

    parser_begin_nested_parse();
    reset_scanner_state_memory(parse_source.data(), parse_source.size());
    diag_start_source();
    diag_set_source_name(options.source_name);
    diag_set_package_name(options.package_name);
    diag_set_module_name(options.module_name);

    std::vector<diagnostic_record> diagnostics;
    if (options.collect_diagnostics)
        diag_collect_begin(true);

    if (options.isolated_scope)
        eval_push_isolated_scope();

    eval_context &context = active_eval_context();
    const bool saved_collect = context.collect_eval_statement_result;
    struct value_t *const saved_result = context.eval_statement_result;
    context.eval_statement_result = NULL;
    context.collect_eval_statement_result = true;

    ski::typecheck::suppress_scope typecheck_scope(!options.typecheck);
#ifdef SKI_NO_SOURCE_FALLBACK
    yyerror("source script evaluation is not available in this runtime");
    const int status = 1;
#else
    const int status = yyparse();
#endif
    if (options.collect_diagnostics)
        diagnostics = diag_collect_end();

    if (options.isolated_scope)
        eval_popscope();
    parser_end_nested_parse();

    const bool ok =
        status == 0 && diag_error_count() == errors_before &&
        context.runtime_error_count == saved_runtime_errors &&
        !g_interrupted;
    if (ok) {
        result = context.eval_statement_result;
        context.eval_statement_result = NULL;
        if (!result)
            result = newnull();
    } else {
        freeval(context.eval_statement_result);
        context.eval_statement_result = NULL;
        for (const diagnostic_record &record : diagnostics) {
            if (record.severity != DiagnosticSeverity::Error)
                continue;
            std::string text = record.message;
            if (!record.category.empty())
                text = record.category + ": " + text;
            if (!record.source.empty() && record.line > 0) {
                error = record.source + ":" + std::to_string(record.line) +
                        ":" + std::to_string(record.column) + ": " + text;
            } else {
                error = text;
            }
            break;
        }
        if (error.empty())
            error = "script evaluation failed";
    }
    context.collect_eval_statement_result = saved_collect;
    context.eval_statement_result = saved_result;

    scanner_checkpoint_restore(scan_cp);
    yyin = saved_yyin;
    indent_count = saved_indent;
    diag_restore_source(diag_cp);
    yychar = saved_char;
    yylval = saved_lval;
    yynerrs = saved_errs;
    package_set_import_base(saved_import_base);
    g_interactive = saved_interactive;
    --g_package_loading;
    context.runtime_error_count = saved_runtime_errors;
    g_statement_invalid = saved_invalid;

    return ok;
#endif
}
