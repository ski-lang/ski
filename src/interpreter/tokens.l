%option noyywrap nodefault yylineno noinput nounistd
%x STRING
%x CHARLIT
%x BLOCK_COMMENT
%x RAWSTRING
%s LABEL_RESCAN

%{
#ifndef YY_NO_UNISTD_H
#define YY_NO_UNISTD_H
#endif
#ifdef _WIN32
#include <io.h>
#ifndef isatty
#define isatty _isatty
#endif
#ifndef fileno
#define fileno _fileno
#endif
#else
#include <unistd.h>
#endif

#include <cerrno>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "ast.h"
#include "diagnostics.h"
#include "parser.hpp"
#include "repl.h"
#include "unicode.h"
#include "unicode_ident.h"
#include "user_macros.h"

int indent_count = 0;

/* True while the lexer scans one token only to classify what follows a
 * block expression.  Diagnostics are deferred to the real scan. */
static bool token_lookahead = false;

static std::string string_buffer;

/* Location of the opening quote of the string currently being scanned. */
static int string_start_line = 1;
static int string_start_column = 1;

static std::string char_buffer;
static int char_start_line = 1;
static int char_start_column = 1;
static bool char_literal_is_byte = false;

static int last_token = 0;
static int prev_token = 0;
static int last_token_end_column = 0;
int last_token_line = 0;
int prev_token_line = 0;
static bool declaration_header = false;
static bool extern_header = false;
/* Set after `->`; the next `{` (possibly after newlines/comments) starts a
 * lambda body block instead of a dict literal.  Any other token cancels it. */
static bool lambda_brace_pending = false;

/* Generic `<...>` compatibility: the parser records which names are generic
 * declarations/functions; the lexer rewrites generic angle payloads to the
 * existing bracket tokens so both syntaxes share the same parser/AST path. */
extern bool ski_parser_is_generic_decl_name(const char *name);
extern bool ski_parser_is_generic_function_name(const char *name);
static int generic_angle_depth = 0;
static std::string last_name_text;
/* Declaration names observed while scanning the current source.  The parser
 * reports completed declarations only after their whole body is parsed, which
 * is too late for self-recursive generic bodies such as `struct Node<T>` with
 * `next: Node<T>?`; register the name as soon as the header `<` is seen. */
static std::unordered_set<std::string> lexer_generic_decl_names;

struct brace_frame {
    bool is_dict;
    bool empty;
    bool is_declaration;
    bool macro_call_block;
    bool do_block;
    bool on_error_block;
    bool statement_body;
};

/* Set when ')' closes an argument list whose following `{` is an expression
 * block: macro call arguments, or the `on error(e)` handler parameter list. */
static bool just_closed_macro_call_args = false;
static bool pending_on_error_args = false;
static bool on_error_args_open = false;
static bool just_closed_on_error_args = false;

enum class block_expr_kind { None, MacroCall, DoBlock, OnError };
static block_expr_kind pending_block_expr = block_expr_kind::None;

/*
 * Tracks the lexical kind of every currently open brace.  The kind is only
 * consulted when the brace turns out to be empty; non-empty braces use the
 * normal '{' ... '}' path and let the parser decide from their contents.
 */
static std::vector<brace_frame> brace_stack;

/* True once a non-newline token has been emitted on the current physical line.
 * Bare labels are only recognized as the first token on a line. */
static bool line_has_token = false;

/* Lexer state shared by body-brace placement and statement separators.
 * Header/Else allow a body `{` on the next line; ControlBodyEnd makes the
 * following newline peek for `else` before acting as a statement separator. */
enum class pending_body_state { None, Header, Else, ControlBodyEnd };
static pending_body_state pending_body = pending_body_state::None;

/* A line read ahead by the newline lookahead but not yet handed to flex. */
static std::string pending_input_line;
static bool pending_input_line_valid = false;

/* Parenthesis depth of a header whose closing `)` was the last code token. */
static int header_paren_depth = 0;

/*
 * Base indentation of each pending `func` signature.  The matching body `{`
 * sits at the same indentation as the `func` token, while braces inside a
 * parameter default sit deeper.  A stack is needed for lambdas nested in
 * parameter lists.
 */
static std::vector<int> func_signature_indents;

/*
 * Recognize the unparenthesized `for NAME in exp { ... }` header so the
 * opening brace can be classified as a loop body instead of a dict/struct
 * literal.  Only the token sequence is tracked here; the parser still owns
 * all validation.
 */
enum for_header_state {
    FOR_HEADER_NONE,
    FOR_HEADER_SEEN,
    FOR_HEADER_ONE,
    FOR_HEADER_COMMA,
    FOR_HEADER_TWO
};

static enum for_header_state for_header = FOR_HEADER_NONE;
static bool for_paren_header = false;
static bool expect_paren_for_head = false;
static bool for_body_pending = false;
static bool for_operand_started = false;
static int for_body_indent = 0;

static void reset_for_header_state() {
    for_header = FOR_HEADER_NONE;
    for_paren_header = false;
    expect_paren_for_head = false;
    for_body_pending = false;
    for_operand_started = false;
}

/*
 * `in` is a contextual keyword: only the NAME right after a for-loop
 * variable list is the separator.  A member name such as `obj.in` stays an
 * ordinary identifier.
 */
static bool contextual_in_separator = false;

/*
 * Keep the package-declaration shape visible to brace classification after
 * `package` becomes an ordinary NAME token.
 */
static bool contextual_package_name = false;
static bool last_token_package_name = false;
static bool prev_token_package_name = false;

static void note_for_header_token(int tok) {
    if (expect_paren_for_head) {
        expect_paren_for_head = false;
        for_paren_header = tok != SKI_TOK_LET && tok != SKI_TOK_EOL;
    }
    if (for_body_pending && tok != SKI_TOK_EOL && !contextual_in_separator)
        for_operand_started = true;
}

static void report_same_line_error(const char *message) {
    if (token_lookahead)
        return;
    diag_set_location(g_token_line, g_token_column);
    yyerror("syntax error %s", message);
}

/*
 * No-parenthesis headers such as `if x { ... }` need the first opening
 * brace at the header's indentation to be recognized as the body.  A stack
 * is used so a match expression inside an if condition can still consume
 * its own brace before the outer if body.
 */
struct header_context {
    int kind;
    int indent;
};

static std::vector<header_context> header_stack;
static int pending_header_kind = 0;
static int pending_header_indent = 0;
static bool pending_header_skip = false;
static bool c_for_pending = false;
static int c_for_indent = 0;
static bool pending_for_skip = false;

static bool token_is_in_name(const char *text, int len) {
    return len == 2 && std::memcmp(text, "in", 2) == 0;
}

static bool token_is_package_name(const char *text, int len) {
    return len == 7 && std::memcmp(text, "package", 7) == 0;
}

static void note_contextual_declaration_name(const char *text, int len) {
    contextual_package_name =
        last_token != '.' && token_is_package_name(text, len);
}

/* Statement-leading `import` / `package` stay keywords; elsewhere they are
 * ordinary identifiers. */
static bool statement_start_token(int tok) {
    switch (tok) {
        case 0:
        case ';':
        case '{':
        case '}':
        case SKI_TOK_EOL:
        case SKI_TOK_BODY_LBRACE:
        case SKI_TOK_EMPTY_BLOCK_CLOSE:
        case SKI_TOK_EMPTY_DICT_CLOSE:
        case SKI_TOK_LABEL:
            return true;
        default:
            return false;
    }
}

/* `launch` / `wait` / `await` are contextual at the start of an expression.
 * They stay ordinary identifiers in declaration names and after `.`. */
static bool expression_start_token(int tok) {
    if (statement_start_token(tok))
        return true;
    switch (tok) {
        case '=':
        case SKI_TOK_PLUS_ASSIGN:
        case SKI_TOK_MINUS_ASSIGN:
        case SKI_TOK_MUL_ASSIGN:
        case SKI_TOK_DIV_ASSIGN:
        case SKI_TOK_MOD_ASSIGN:
        case SKI_TOK_AND_ASSIGN:
        case SKI_TOK_OR_ASSIGN:
        case SKI_TOK_XOR_ASSIGN:
        case SKI_TOK_SHL_ASSIGN:
        case SKI_TOK_SHR_ASSIGN:
        case SKI_TOK_USHR_ASSIGN:
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '^':
        case '&':
        case '|':
        case '~':
        case '!':
        case SKI_TOK_LOGAND:
        case SKI_TOK_LOGOR:
        case SKI_TOK_SHL:
        case SKI_TOK_SHR:
        case SKI_TOK_USHR:
        case SKI_TOK_PIPE:
        case SKI_TOK_CMP:
        case SKI_TOK_IS:
        case SKI_TOK_AS:
        case SKI_TOK_AND:
        case SKI_TOK_OR:
        case SKI_TOK_NOT:
        case SKI_TOK_IN:
        case SKI_TOK_NOT_IN:
        case '?':
        case ':':
        case ',':
        case '(':
        case '[':
        case SKI_TOK_GENERIC_OPEN:
        case '{':
        case SKI_TOK_HEADER_LPAREN:
        case SKI_TOK_DO_WHILE_LPAREN:
        case SKI_TOK_RARROW:
        case SKI_TOK_ARROW:
        case SKI_TOK_IF:
        case SKI_TOK_WHILE:
        case SKI_TOK_FOR:
        case SKI_TOK_MATCH:
        case SKI_TOK_CASE:
        case SKI_TOK_DEFAULT:
        case SKI_TOK_RETURN:
        case SKI_TOK_YIELD:
        case SKI_TOK_DEFER:
        case SKI_TOK_LAUNCH:
        case SKI_TOK_AWAIT:
            return true;
        default:
            return false;
    }
}

/* Tokens that can end an expression or pattern.  A following `on error` is a
 * handler suffix, and a following `as` is a cast / alias / pattern binding. */
static bool expression_end_token(int tok) {
    switch (tok) {
        case SKI_TOK_NAME:
        case SKI_TOK_POSTFIX_MACRO_NAME:
        case SKI_TOK_BUILTIN:
        case SKI_TOK_INT:
        case SKI_TOK_FLOAT:
        case SKI_TOK_XSTRING:
        case SKI_TOK_CHAR:
        case SKI_TOK_BYTE_CHAR:
        case SKI_TOK_TRUE:
        case SKI_TOK_FALSE:
        case SKI_TOK_NULLVAL:
        case SKI_TOK_MACRO_BANG:
        case SKI_TOK_MACRO_ARG_EXPAND:
        case SKI_TOK_MACRO_BLOCK_STMT:
        case ')':
        case ']':
        case '}':
        case SKI_TOK_EMPTY_BLOCK_CLOSE:
        case SKI_TOK_EMPTY_DICT_CLOSE:
            return true;
        default:
            return false;
    }
}

static void note_contextual_in_name(const char *text, int len) {
    contextual_in_separator =
        token_is_in_name(text, len) &&
        (for_header == FOR_HEADER_ONE || for_header == FOR_HEADER_TWO ||
         for_paren_header);
    if (!contextual_in_separator)
        return;
    for_body_pending = true;
    for_operand_started = false;
    for_body_indent = indent_count;
    c_for_pending = false;
    for_paren_header = false;
}
static bool pending_for_paren = false;
static bool pending_do_while_skip = false;
static bool pending_do_while_paren = false;
static bool pending_match_skip = false;
static bool pending_match_paren = false;
static int pending_match_indent = 0;
static int pending_decl_kind = 0;
static bool pending_decl_skip = false;
/* Parenthesis nesting inside a parenthesized macro invocation.  `type(...)`
 * is a type-fragment marker only here, so ordinary calls to a value named
 * `type` keep their normal identifier spelling. */
static int macro_arg_depth = 0;
static std::vector<int> do_stack;
/* Between a syntax error and the EOL that ends its recovery line, discarded
 * tokens must not rebuild the pending state we just cleared. */
static bool lexer_recovering_from_error = false;

/*
 * A `do { ... }` block expression has been accepted by the parser.  Release
 * the do-while bookkeeping so a later `while` at the same indent is not
 * mistaken for its tail.
 */
void ski_lexer_finish_do_expression() {
    if (!do_stack.empty() && do_stack.back() == indent_count)
        do_stack.pop_back();
}

void ski_lexer_abort_pending_do() {
    do_stack.clear();
}

/*
 * A syntax error abandons the statement.  Reset every lexer bit of pending
 * state that can swallow newlines or wait for a closer, otherwise the parser
 * keeps reading the user's next line as a continuation (`...>` in the REPL).
 * Until the recovery EOL arrives, tokens discarded by Bison must not rebuild
 * that state.  A line already read ahead for `else` detection is deliberately
 * kept: it is still the next input line and will be replayed by
 * read_input_line().
 */
void ski_lexer_abort_pending_construct() {
    const bool already_recovering = lexer_recovering_from_error;
    lexer_recovering_from_error = true;
    indent_count = 0;
    do_stack.clear();
    brace_stack.clear();
    header_stack.clear();
    func_signature_indents.clear();
    pending_body = pending_body_state::None;
    reset_for_header_state();
    pending_header_kind = 0;
    pending_header_indent = 0;
    pending_header_skip = false;
    c_for_pending = false;
    pending_for_skip = false;
    pending_for_paren = false;
    pending_do_while_skip = false;
    pending_do_while_paren = false;
    pending_match_skip = false;
    pending_match_paren = false;
    pending_match_indent = 0;
    pending_decl_kind = 0;
    pending_decl_skip = false;
    header_paren_depth = 0;
    macro_arg_depth = 0;
    declaration_header = false;
    extern_header = false;
    lambda_brace_pending = false;
    just_closed_macro_call_args = false;
    just_closed_on_error_args = false;
    pending_on_error_args = false;
    on_error_args_open = false;
    pending_block_expr = block_expr_kind::None;
    contextual_package_name = false;
    last_token_package_name = false;
    prev_token_package_name = false;
    /* Reset angle state once when an error starts recovery.  Recovery also
     * calls this for each discarded token to clear pending headers; resetting
     * the angle depth on every such token would break valid `<...>` syntax on
     * the next REPL line after a syntax error.  The depth is cleared again at
     * the recovery EOL below. */
    if (!already_recovering)
        generic_angle_depth = 0;
}

/* How a `while` token relates to a preceding `do`. */
enum class while_kind { Normal, DoWhile };

static while_kind classify_while() {
    if (!do_stack.empty() && do_stack.back() == indent_count) {
        do_stack.pop_back();
        /* A `while` on the next line still closes this do-while in scripts;
         * `ski fmt` rewrites it to the compact same-line form. */
        return while_kind::DoWhile;
    }
    return while_kind::Normal;
}

static void start_header_context(int kind) {
    if (pending_header_kind != 0)
        header_stack.push_back(
            header_context{pending_header_kind, pending_header_indent});
    pending_header_kind = kind;
    pending_header_indent = indent_count;
    pending_header_skip = true;
}

static void note_header_context_token(int tok) {
    if (pending_header_skip) {
        pending_header_skip = false;
    } else if (pending_header_kind != 0) {
        if (tok != '(' && tok != SKI_TOK_EOL)
            header_stack.push_back(
                header_context{pending_header_kind, pending_header_indent});
        pending_header_kind = 0;
    }

    if (pending_for_skip) {
        pending_for_skip = false;
    } else if (pending_for_paren) {
        if (tok == '(')
            c_for_pending = false;
        pending_for_paren = false;
    }

    if (pending_do_while_skip) {
        pending_do_while_skip = false;
    } else {
        pending_do_while_paren = false;
    }

    if (pending_match_skip) {
        pending_match_skip = false;
    } else if (pending_match_paren) {
        if (tok != ':' && tok != ',' && tok != '}')
            header_stack.push_back(
                header_context{SKI_TOK_MATCH, pending_match_indent});
        pending_match_paren = false;
    }

    if (pending_decl_skip) {
        pending_decl_skip = false;
    } else if (pending_decl_kind != 0) {
        if (tok != ':' && tok != ',' && tok != '}' && tok != ';' &&
            tok != SKI_TOK_EOL) {
            if (pending_decl_kind == SKI_TOK_EXTERN)
                extern_header = true;
            else
                declaration_header = true;
        }
        pending_decl_kind = 0;
    }

    if (tok == SKI_TOK_EOL) {
        header_stack.clear();
        c_for_pending = false;
    } else if (tok == ';') {
        while (!header_stack.empty() &&
               header_stack.back().indent >= indent_count)
            header_stack.pop_back();
    } else if (tok == '}') {
        while (!header_stack.empty() &&
               header_stack.back().indent > indent_count)
            header_stack.pop_back();
        while (!do_stack.empty() && do_stack.back() > indent_count)
            do_stack.pop_back();
    }
}

static void note_for_name_token() {
    if (for_header == FOR_HEADER_SEEN)
        for_header = FOR_HEADER_ONE;
    else if (for_header == FOR_HEADER_COMMA)
        for_header = FOR_HEADER_TWO;
    else if (for_header != FOR_HEADER_NONE)
        for_header = FOR_HEADER_NONE;
}

static void note_function_signature_token(int tok) {
    while (!func_signature_indents.empty() &&
           func_signature_indents.back() > indent_count)
        func_signature_indents.pop_back();
    if (func_signature_indents.empty())
        return;
    if (tok == SKI_TOK_EOL) {
        func_signature_indents.clear();
    } else if ((tok == ';' || tok == ',' || tok == '=' ||
                tok == SKI_TOK_RARROW) &&
               func_signature_indents.back() == indent_count) {
        func_signature_indents.pop_back();
    }
}


/*
 * Everything the scanner mutates while producing one token, except flex's
 * input buffer and `yylineno` (which `yyless(0)` rewinds for us).  The
 * lookahead below snapshots this state, scans the following token, then puts
 * the token back and restores the snapshot.  A synthetic `;` can therefore be
 * inserted before the real token without duplicating any parser-facing token
 * or disturbing parser actions that inspect lexer state.
 */
struct lexer_state_snapshot {
    int indent;
    int stdin_eof;
    int last_token;
    int prev_token;
    int last_token_end_column;
    int last_token_line;
    int prev_token_line;
    bool declaration_header;
    bool extern_header;
    bool line_has_token;
    pending_body_state pending_body;
    std::string pending_input_line;
    bool pending_input_line_valid;
    int header_paren_depth;
    enum for_header_state for_header_value;
    bool for_paren_header;
    bool expect_paren_for_head;
    bool for_body_pending;
    bool for_operand_started;
    int for_body_indent;
    bool lambda_brace_pending;
    std::vector<header_context> headers;
    int pending_header_kind;
    int pending_header_indent;
    bool pending_header_skip;
    bool c_for_pending;
    int c_for_indent;
    bool pending_for_skip;
    bool pending_for_paren;
    bool pending_do_while_skip;
    bool pending_do_while_paren;
    bool pending_match_skip;
    bool pending_match_paren;
    int pending_match_indent;
    int pending_decl_kind;
    bool pending_decl_skip;
    int macro_arg_depth;
    std::vector<int> do_indents;
    std::vector<int> func_signature_indents;
    std::vector<brace_frame> braces;
    std::string strings;
    int string_line;
    int string_column;
    std::string chars;
    int char_line;
    int char_column;
    bool contextual_package_name;
    bool last_token_package_name;
    bool prev_token_package_name;
    bool contextual_in_separator;
    bool just_closed_macro_args;
    bool pending_on_error_args;
    bool on_error_args_open;
    bool just_closed_on_error_args;
    block_expr_kind pending_block_expr;
    int condition;
    int token_line;
    int token_column;
    int generic_angle_depth;
    std::string last_name_text;
};

static lexer_state_snapshot capture_lexer_state() {
    lexer_state_snapshot s;
    s.indent = indent_count;
    s.stdin_eof = g_stdin_eof;
    s.last_token = last_token;
    s.prev_token = prev_token;
    s.last_token_end_column = last_token_end_column;
    s.last_token_line = last_token_line;
    s.prev_token_line = prev_token_line;
    s.declaration_header = declaration_header;
    s.extern_header = extern_header;
    s.line_has_token = line_has_token;
    s.pending_body = pending_body;
    s.pending_input_line = pending_input_line;
    s.pending_input_line_valid = pending_input_line_valid;
    s.header_paren_depth = header_paren_depth;
    s.for_header_value = for_header;
    s.for_paren_header = for_paren_header;
    s.expect_paren_for_head = expect_paren_for_head;
    s.for_body_pending = for_body_pending;
    s.for_operand_started = for_operand_started;
    s.for_body_indent = for_body_indent;
    s.lambda_brace_pending = lambda_brace_pending;
    s.headers = header_stack;
    s.pending_header_kind = pending_header_kind;
    s.pending_header_indent = pending_header_indent;
    s.pending_header_skip = pending_header_skip;
    s.c_for_pending = c_for_pending;
    s.c_for_indent = c_for_indent;
    s.pending_for_skip = pending_for_skip;
    s.pending_for_paren = pending_for_paren;
    s.pending_do_while_skip = pending_do_while_skip;
    s.pending_do_while_paren = pending_do_while_paren;
    s.pending_match_skip = pending_match_skip;
    s.pending_match_paren = pending_match_paren;
    s.pending_match_indent = pending_match_indent;
    s.pending_decl_kind = pending_decl_kind;
    s.pending_decl_skip = pending_decl_skip;
    s.macro_arg_depth = macro_arg_depth;
    s.do_indents = do_stack;
    s.func_signature_indents = func_signature_indents;
    s.braces = brace_stack;
    s.strings = string_buffer;
    s.string_line = string_start_line;
    s.string_column = string_start_column;
    s.chars = char_buffer;
    s.char_line = char_start_line;
    s.char_column = char_start_column;
    s.contextual_package_name = contextual_package_name;
    s.last_token_package_name = last_token_package_name;
    s.prev_token_package_name = prev_token_package_name;
    s.contextual_in_separator = contextual_in_separator;
    s.just_closed_macro_args = just_closed_macro_call_args;
    s.pending_on_error_args = pending_on_error_args;
    s.on_error_args_open = on_error_args_open;
    s.just_closed_on_error_args = just_closed_on_error_args;
    s.pending_block_expr = pending_block_expr;
    s.condition = YY_START;
    s.token_line = g_token_line;
    s.token_column = g_token_column;
    s.generic_angle_depth = generic_angle_depth;
    s.last_name_text = last_name_text;
    return s;
}

static void restore_lexer_state(const lexer_state_snapshot &s) {
    indent_count = s.indent;
    g_stdin_eof = s.stdin_eof;
    last_token = s.last_token;
    prev_token = s.prev_token;
    last_token_end_column = s.last_token_end_column;
    last_token_line = s.last_token_line;
    prev_token_line = s.prev_token_line;
    declaration_header = s.declaration_header;
    extern_header = s.extern_header;
    line_has_token = s.line_has_token;
    pending_body = s.pending_body;
    pending_input_line = s.pending_input_line;
    pending_input_line_valid = s.pending_input_line_valid;
    header_paren_depth = s.header_paren_depth;
    for_header = s.for_header_value;
    for_paren_header = s.for_paren_header;
    expect_paren_for_head = s.expect_paren_for_head;
    for_body_pending = s.for_body_pending;
    for_operand_started = s.for_operand_started;
    for_body_indent = s.for_body_indent;
    lambda_brace_pending = s.lambda_brace_pending;
    header_stack = s.headers;
    pending_header_kind = s.pending_header_kind;
    pending_header_indent = s.pending_header_indent;
    pending_header_skip = s.pending_header_skip;
    c_for_pending = s.c_for_pending;
    c_for_indent = s.c_for_indent;
    pending_for_skip = s.pending_for_skip;
    pending_for_paren = s.pending_for_paren;
    pending_do_while_skip = s.pending_do_while_skip;
    pending_do_while_paren = s.pending_do_while_paren;
    pending_match_skip = s.pending_match_skip;
    pending_match_paren = s.pending_match_paren;
    pending_match_indent = s.pending_match_indent;
    pending_decl_kind = s.pending_decl_kind;
    pending_decl_skip = s.pending_decl_skip;
    macro_arg_depth = s.macro_arg_depth;
    do_stack = s.do_indents;
    func_signature_indents = s.func_signature_indents;
    brace_stack = s.braces;
    string_buffer = s.strings;
    string_start_line = s.string_line;
    string_start_column = s.string_column;
    char_buffer = s.chars;
    char_start_line = s.char_line;
    char_start_column = s.char_column;
    contextual_package_name = s.contextual_package_name;
    last_token_package_name = s.last_token_package_name;
    prev_token_package_name = s.prev_token_package_name;
    contextual_in_separator = s.contextual_in_separator;
    just_closed_macro_call_args = s.just_closed_macro_args;
    pending_on_error_args = s.pending_on_error_args;
    on_error_args_open = s.on_error_args_open;
    just_closed_on_error_args = s.just_closed_on_error_args;
    pending_block_expr = s.pending_block_expr;
    g_token_line = s.token_line;
    g_token_column = s.token_column;
    generic_angle_depth = s.generic_angle_depth;
    last_name_text = s.last_name_text;
    BEGIN(s.condition);
}

/* True when the token after a block expression can continue that expression.
 * A `}` that closes an enclosing dict/struct literal also continues it; one
 * that closes a statement body does not. */
static bool block_follow_continues_expression(int tok, block_expr_kind kind) {
    if (tok == 0 || tok == ';')
        return true;
    if (tok == SKI_TOK_IS || tok == SKI_TOK_AS || tok == SKI_TOK_ON)
        return true;
    if (kind == block_expr_kind::DoBlock && tok == SKI_TOK_WHILE)
        return true;

    switch (tok) {
        case '.':
        case SKI_TOK_QUESTION_DOT:
        case '?':
        case ':':
        case ',':
        case SKI_TOK_COLONCOLON:
        case '(':
        case ')':
        case '[':
        case ']':
        case SKI_TOK_MACRO_BANG:
        case SKI_TOK_CMP:
        case '=':
        case SKI_TOK_PLUS_ASSIGN:
        case SKI_TOK_MINUS_ASSIGN:
        case SKI_TOK_MUL_ASSIGN:
        case SKI_TOK_DIV_ASSIGN:
        case SKI_TOK_MOD_ASSIGN:
        case SKI_TOK_AND_ASSIGN:
        case SKI_TOK_OR_ASSIGN:
        case SKI_TOK_XOR_ASSIGN:
        case SKI_TOK_SHL_ASSIGN:
        case SKI_TOK_SHR_ASSIGN:
        case SKI_TOK_USHR_ASSIGN:
        case SKI_TOK_LOGAND:
        case SKI_TOK_LOGOR:
        case SKI_TOK_AND:
        case SKI_TOK_OR:
        case SKI_TOK_IN:
        case SKI_TOK_NOT_IN:
        case SKI_TOK_SHL:
        case SKI_TOK_SHR:
        case SKI_TOK_USHR:
        case SKI_TOK_PIPE:
        case SKI_TOK_INC:
        case SKI_TOK_DEC:
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '&':
        case '|':
        case '^':
            return true;
        default:
            break;
    }

    if (tok == '}' || tok == SKI_TOK_EMPTY_BLOCK_CLOSE ||
        tok == SKI_TOK_EMPTY_DICT_CLOSE)
        return brace_stack.empty() || brace_stack.back().is_dict;

    return false;
}

/* Flex emits unput() only when its input is allowed; forward declare it for
 * the lookahead wrapper below. */
static void yyunput(int c, char *buf_ptr);

/* Push one already-scanned lookahead token back into the flex buffer.  The
 * scanner state has been restored to just before that token, so unput() in
 * reverse order makes the next raw scan reproduce it exactly. */
static void push_back_lookahead_text(const char *text, int length) {
    if (!text || length <= 0)
        return;
    for (int i = 0; i < length; ++i)
        if (text[i] == '\n' && yylineno > 1)
            --yylineno;
    diag_scan_rewind(text, length);
    for (int i = length - 1; i >= 0; --i) {
        unsigned char c = (unsigned char)text[i];
        if (c != 0)
            unput(c);
    }
}

/* Tokens whose semantic value is an owned heap string.  The block-expression
 * lookahead wrapper scans one token ahead and then restores yylval, so it must
 * release that lookahead string itself; the text is pushed back and scanned
 * again by the parser. */
static bool token_has_string_value(int tok) {
    switch (tok) {
        case SKI_TOK_NAME:
        case SKI_TOK_XSTRING:
        case SKI_TOK_LABEL:
        case SKI_TOK_POSTFIX_MACRO_NAME:
        case SKI_TOK_MACRO_ARG_EXPAND:
        case SKI_TOK_MACRO_BLOCK_STMT:
        case SKI_TOK_PLACEHOLDER:
            return true;
        default:
            return false;
    }
}

int ski_yylex_raw(void);

/* Parser-facing scanner: inject the separator required by `scope: line ';'`
 * after a trailing block.  Macro calls always allow the separator to be
 * omitted; `do { ... }` and `on error(e) { ... }` only do so at the interactive
 * top level, where an ordinary expression may omit its final `;`. */
int yylex(void) {
    YYSTYPE close_val = yylval;
    YYLTYPE close_loc = yylloc;
    int tok = ski_yylex_raw();
    if (pending_block_expr == block_expr_kind::None)
        return tok;

    block_expr_kind kind = pending_block_expr;
    pending_block_expr = block_expr_kind::None;
    lexer_state_snapshot before = capture_lexer_state();

    token_lookahead = true;
    int follow = ski_yylex_raw();
    const char *follow_start = follow != 0 ? yytext : NULL;
    char *follow_str =
        token_has_string_value(follow) ? yylval.str : nullptr;
    bool postfix_follow = false;
    if ((follow == SKI_TOK_NAME ||
         follow == SKI_TOK_POSTFIX_MACRO_NAME) &&
        kind == block_expr_kind::MacroCall &&
        yylval.str && macro_name_is_postfix(yylval.str)) {
        /* `} catch!(...)`: only a declared postfix macro may continue the
         * preceding macro-call block without an inserted separator.  Look one
         * token further so a plain `catch` expression is not mistaken for a
         * postfix call. */
        int follow2 = ski_yylex_raw();
        if (token_has_string_value(follow2) && yylval.str) {
            std::free(yylval.str);
            yylval.str = nullptr;
        }
        postfix_follow = follow2 == SKI_TOK_MACRO_BANG;
    }
    /* Push back the whole lookahead span, including whitespace and the
     * optional second token.  Pushing back token texts separately would lose
     * the `!` in `} catch!(...)`.  The closing brace itself has already been
     * returned to the parser and must not be scanned a second time. */
    std::string lookahead_text;
    if (follow_start) {
        const char *last_end = yytext + yyleng;
        lookahead_text.assign(follow_start,
                              (size_t)(last_end - follow_start));
    }
    token_lookahead = false;
    restore_lexer_state(before);

    /* Classify against the state right after the block expression closed.
     * The brace stack must be restored first: scanning the lookahead token may
     * have popped the enclosing brace that determines whether `}` continues
     * the expression. */
    const bool need_semicolon =
        !postfix_follow &&
        !block_follow_continues_expression(follow, kind) &&
        (kind == block_expr_kind::MacroCall || g_interactive);
    if (!lookahead_text.empty())
        push_back_lookahead_text(lookahead_text.c_str(),
                                 (int)lookahead_text.size());
    if (need_semicolon)
        unput(';');

    if (follow_str)
        std::free(follow_str);
    yylval = close_val;
    yylloc = close_loc;
    return tok;
}

/*
 * Decide whether a `?` that is followed by an ambiguous operator (`+` / `-`)
 * belongs to a ternary.  Scans to the end of the statement looking for a
 * matching ':' at the same bracket depth, then pushes the scanned text back.
 * The text is rebuilt from each token's own text plus the gap before it, so it
 * never relies on buffer pointers spanning lines.
 */
static void append_question_gap(std::string &text, int from_line,
                                int from_column, const char *from_ptr,
                                int to_line, int to_column,
                                const char *to_ptr) {
    if (from_line == to_line && from_ptr && to_ptr && to_ptr >= from_ptr) {
        text.append(from_ptr, (size_t)(to_ptr - from_ptr));
        return;
    }
    const int lines = to_line - from_line;
    for (int i = 0; i < lines; ++i)
        text.push_back('\n');
    int spaces = 0;
    if (lines > 0)
        spaces = to_column > 0 ? to_column - 1 : 0;
    else if (to_column > from_column)
        spaces = to_column - from_column;
    text.append((size_t)spaces, ' ');
}

/* Look one token ahead after a generic angle opens.  Unknown/imported generic
 * type names are allowed in type-like positions and before a recognizable
 * continuation token; ordinary comparisons (`a < b > c`) are rejected. */
static bool angle_lookahead_is_generic() {
    YYSTYPE saved_val = yylval;
    YYLTYPE saved_loc = yylloc;
    lexer_state_snapshot before = capture_lexer_state();

    int previous_line = yylloc.last_line;
    int previous_column = yylloc.last_column;
    const char *previous_ptr = yytext + yyleng;
    std::string text;
    int depth = 1;
    bool closed = false;

    auto raw_allowed = [](const std::string &raw) {
        if (raw == "->" || raw == ".")
            return true;
        if (raw.empty() || raw == "&&" || raw == "||" || raw == "==" ||
            raw == "!=" || raw == "<>" || raw == "?.")
            return false;
        for (char ch : raw) {
            unsigned char c = (unsigned char)ch;
            if (std::isalnum(c) || c == '_' || c >= 0x80 ||
                c == '.' || c == ',' || c == '|' || c == '&' ||
                c == '?' || c == '(' || c == ')' || c == '#' ||
                c == '[' || c == ']' || c == ':')
                continue;
            if (c == '=' && raw == "=")
                continue;
            return false;
        }
        return true;
    };

    token_lookahead = true;
    for (;;) {
        int tok = ski_yylex_raw();
        if (tok == 0)
            break;
        append_question_gap(text, previous_line, previous_column,
                            previous_ptr, yylloc.first_line,
                            yylloc.first_column, yytext);
        text.append(yytext, (size_t)yyleng);
        previous_line = yylloc.last_line;
        previous_column = yylloc.last_column;
        previous_ptr = yytext + yyleng;
        std::string raw(yytext, (size_t)yyleng);
        if (token_has_string_value(tok) && yylval.str) {
            std::free(yylval.str);
            yylval.str = nullptr;
        }
        if (tok == SKI_TOK_EOL)
            continue;
        if (raw == "<" &&
            (tok == SKI_TOK_CMP || tok == SKI_TOK_GENERIC_OPEN)) {
            ++depth;
            continue;
        }
        int closes = 0;
        while (closes < (int)raw.size() && raw[(size_t)closes] == '>')
            ++closes;
        if (closes > 0) {
            bool valid = true;
            for (int i = closes; i < (int)raw.size(); ++i) {
                if (raw[(size_t)i] != '=' || i != (int)raw.size() - 1)
                    valid = false;
            }
            if (!valid)
                break;
            depth -= closes;
            if (depth <= 0) {
                if (depth < 0) {
                    depth = 1;
                    break;
                }
                closed = true;
                const bool trailing_eq =
                    closes < (int)raw.size() && raw.back() == '=';
                if (!trailing_eq) {
                    int next_tok = ski_yylex_raw();
                    if (next_tok != 0) {
                        append_question_gap(text, previous_line,
                                            previous_column, previous_ptr,
                                            yylloc.first_line,
                                            yylloc.first_column, yytext);
                        text.append(yytext, (size_t)yyleng);
                        std::string next_raw(yytext, (size_t)yyleng);
                        if (token_has_string_value(next_tok) &&
                            yylval.str) {
                            std::free(yylval.str);
                            yylval.str = nullptr;
                        }
                        if (next_tok != SKI_TOK_EOL) {
                            bool cont = next_raw == "(" || next_raw == "{" ||
                                        next_raw == "[" || next_raw == "." ||
                                        next_raw == ")" || next_raw == "]" ||
                                        next_raw == "}" || next_raw == "," ||
                                        next_raw == ";" || next_raw == "=" ||
                                        next_raw == ":" || next_raw == "?" ||
                                        next_raw == "->" || next_raw == "|" ||
                                        next_raw == "&" ||
                                        next_tok == SKI_TOK_CMP;
                            if (!cont)
                                closed = false;
                        }
                    }
                }
                break;
            }
            continue;
        }
        if (tok == SKI_TOK_INT || tok == SKI_TOK_FLOAT ||
            tok == SKI_TOK_XSTRING || tok == SKI_TOK_CHAR ||
            tok == SKI_TOK_TRUE || tok == SKI_TOK_FALSE ||
            tok == SKI_TOK_NULLVAL || !raw_allowed(raw)) {
            depth = 1;
            break;
        }
        if (text.size() > 1024) {
            depth = 1;
            break;
        }
    }
    token_lookahead = false;
    restore_lexer_state(before);
    if (!text.empty())
        push_back_lookahead_text(text.c_str(), (int)text.size());
    yylval = saved_val;
    yylloc = saved_loc;
    return closed;
}

static bool question_starts_ternary(void) {
    constexpr std::size_t kMaxQuestionLookahead = 1024;
    YYSTYPE saved_val = yylval;
    YYLTYPE saved_loc = yylloc;
    lexer_state_snapshot before = capture_lexer_state();

    int previous_line = saved_loc.last_line;
    int previous_column = saved_loc.last_column;
    const char *previous_ptr = yytext + yyleng;

    std::string text;
    std::vector<int> pending(1, 0);
    int depth = 0;
    bool ternary = false;

    token_lookahead = true;
    for (;;) {
        int tok = ski_yylex_raw();
        if (tok == 0)
            break;
        append_question_gap(text, previous_line, previous_column,
                            previous_ptr, yylloc.first_line,
                            yylloc.first_column, yytext);
        text.append(yytext, (size_t)yyleng);
        previous_line = yylloc.last_line;
        previous_column = yylloc.last_column;
        previous_ptr = yytext + yyleng;

        if (token_has_string_value(tok) && yylval.str) {
            std::free(yylval.str);
            yylval.str = nullptr;
        }
        if (text.size() > kMaxQuestionLookahead)
            break;

        if (tok == '(' || tok == '[' || tok == '{') {
            ++depth;
            if ((int)pending.size() <= depth)
                pending.push_back(0);
        } else if (tok == ')' || tok == ']' || tok == '}') {
            if (depth == 0)
                break;
            --depth;
        } else if (tok == '?') {
            ++pending[(size_t)depth];
        } else if (tok == ':') {
            if (pending[(size_t)depth] > 0)
                --pending[(size_t)depth];
            else if (depth == 0) {
                ternary = true;
                break;
            }
        } else if (tok == ';' && depth == 0) {
            break;
        }
    }
    token_lookahead = false;
    restore_lexer_state(before);
    if (!text.empty())
        push_back_lookahead_text(text.c_str(), (int)text.size());
    yylval = saved_val;
    yylloc = saved_loc;
    return ternary;
}

/*
 * Consume a `<...>` generic argument payload up to (but not including) its
 * matching closing angle token.  Called from a parser mid-rule action so the
 * payload can use type syntax instead of expression grammar.  Normal lexer
 * rules run for every token, keeping scanner state consistent.  Returns false
 * on end of input.
 */
bool ski_consume_generic_payload(void) {
    int depth = 0;
    token_lookahead = true;
    for (;;) {
        lexer_state_snapshot before = capture_lexer_state();
        int tok = ski_yylex_raw();
        if (tok == 0) {
            token_lookahead = false;
            restore_lexer_state(before);
            return false;
        }
        if (tok == SKI_TOK_GENERIC_OPEN) {
            ++depth;
        } else if (tok == SKI_TOK_GENERIC_CLOSE) {
            if (depth == 0) {
                std::string close_text(yytext, (size_t)yyleng);
                restore_lexer_state(before);
                push_back_lookahead_text(close_text.c_str(),
                                         (int)close_text.size());
                token_lookahead = false;
                return true;
            }
            --depth;
        }
        if (token_has_string_value(tok) && yylval.str) {
            std::free(yylval.str);
            yylval.str = nullptr;
        }
    }
}

/*
 * Consume one macro call argument up to (but not including) the closing ')'.
 * The text is returned token by token with single-space separators, which is
 * enough to re-parse it as a type.  Returns false on end of input.
 */
bool ski_capture_macro_arg(std::string &text, bool &template_syntax) {
    int depth = 0;
    text.clear();
    template_syntax = false;
    token_lookahead = true;
    for (;;) {
        lexer_state_snapshot before = capture_lexer_state();
        int tok = ski_yylex_raw();
        if (tok == 0) {
            token_lookahead = false;
            restore_lexer_state(before);
            return false;
        }
        if (tok == ')' && depth == 0) {
            restore_lexer_state(before);
            push_back_lookahead_text(")", 1);
            token_lookahead = false;
            return true;
        }
        if (tok == ',' && depth == 0) {
            restore_lexer_state(before);
            push_back_lookahead_text(",", 1);
            token_lookahead = false;
            return true;
        }
        if (tok == '(' || tok == '[' || tok == '{')
            ++depth;
        else if ((tok == ')' || tok == ']' || tok == '}') && depth > 0)
            --depth;
        text.append(yytext, (std::size_t)yyleng);
        text.push_back(' ');
        if (tok == SKI_TOK_ELLIPSIS || tok == SKI_TOK_MACRO_ARG_EXPAND ||
            tok == SKI_TOK_MACRO_EACH) {
            template_syntax = true;
        } else if (tok == SKI_TOK_NAME && yylval.str) {
            const std::size_t param_len =
                sizeof(USER_MACRO_PARAM_PREFIX) - 1;
            if (std::strncmp(yylval.str, USER_MACRO_PARAM_PREFIX,
                             param_len) == 0 &&
                std::strcmp(yylval.str + param_len, "join") == 0)
                template_syntax = true;
            else if (std::strncmp(
                         yylval.str, USER_MACRO_STRINGIFY_PREFIX,
                         sizeof(USER_MACRO_STRINGIFY_PREFIX) - 1) == 0)
                template_syntax = true;
            else if (std::strncmp(yylval.str, USER_MACRO_PASTE_PREFIX,
                                  sizeof(USER_MACRO_PASTE_PREFIX) - 1) == 0)
                template_syntax = true;
        }
        if (token_has_string_value(tok) && yylval.str) {
            std::free(yylval.str);
            yylval.str = nullptr;
        }
    }
}

/* Flex generates the raw scanner; yylex() above wraps it. */
#define yylex ski_yylex_raw

#define YYRET(tok) do { int yyret_tok = (tok); if (yyret_tok == SKI_TOK_EOL) { if (lexer_recovering_from_error) { generic_angle_depth = 0; } lexer_recovering_from_error = false; } else if (lexer_recovering_from_error) ski_lexer_abort_pending_construct(); if (yyret_tok != ')') { just_closed_macro_call_args = false; just_closed_on_error_args = false; } if (yyret_tok != SKI_TOK_ON && yyret_tok != SKI_TOK_ERROR && yyret_tok != '(') pending_on_error_args = false; if (yyret_tok != SKI_TOK_EOL && yyret_tok != ')' && yyret_tok != '}' && yyret_tok != SKI_TOK_EMPTY_BLOCK_CLOSE && yyret_tok != SKI_TOK_ELSE) pending_body = pending_body_state::None; note_for_header_token(yyret_tok); note_header_context_token(yyret_tok); note_function_signature_token(yyret_tok); note_token(yyret_tok); if (yyret_tok != SKI_TOK_EOL) { prev_token_line = last_token_line; last_token_line = g_token_line; last_token_end_column = yylloc.last_column; } prev_token = last_token; last_token = yyret_tok; line_has_token = (yyret_tok != SKI_TOK_EOL); if (yyret_tok == SKI_TOK_RARROW) lambda_brace_pending = true; else if (yyret_tok != SKI_TOK_EOL && yyret_tok != '{' && yyret_tok != SKI_TOK_BODY_LBRACE) lambda_brace_pending = false; prev_token_package_name = last_token_package_name; last_token_package_name = contextual_package_name; contextual_package_name = false; contextual_in_separator = false; if (yyret_tok == SKI_TOK_NAME && yylval.str) last_name_text = yylval.str; return yyret_tok; } while (0)


static bool generic_angle_open_here() {
    return last_token == SKI_TOK_NAME && !last_name_text.empty() &&
           (prev_token == SKI_TOK_FUNC || prev_token == SKI_TOK_STRUCT ||
            prev_token == SKI_TOK_ENUM || prev_token == SKI_TOK_PROTOCOL ||
            lexer_generic_decl_names.count(last_name_text) != 0 ||
            ski_parser_is_generic_decl_name(last_name_text.c_str()) ||
            ski_parser_is_generic_function_name(last_name_text.c_str()));
}


/* After '.', keywords and builtin names are ordinary member names. */
#define MEMBER_NAME_AFTER_DOT()                                   \
    do {                                                            \
        if (last_token == '.' || last_token == SKI_TOK_QUESTION_DOT) { \
            int member_tok = make_name_token(yytext, yyleng);       \
            if (member_tok == 0)                                    \
                return 0;                                           \
            note_for_name_token();                                  \
            YYRET(member_tok);                                      \
        }                                                           \
    } while (0)

/* A reserved word immediately followed by `!` is a macro callee name, so the
 * following bang can be lexed by the ordinary MACRO_BANG rule. */
#define MACRO_CALLEE_NAME()                                         \
    do {                                                            \
        int macro_tok = make_name_token(yytext, yyleng);            \
        if (macro_tok == 0)                                         \
            return 0;                                               \
        note_for_name_token();                                      \
        YYRET(macro_tok);                                           \
    } while (0)

/* Like MACRO_CALLEE_NAME(), but a built-in alias after an expression becomes a
 * postfix callee so expansion can report a precise receiver diagnostic. */
#define MACRO_CALLEE_OR_POSTFIX_NAME()                              \
    do {                                                            \
        int macro_tok = make_name_token(yytext, yyleng);            \
        if (macro_tok == 0)                                         \
            return 0;                                               \
        note_for_name_token();                                      \
        if (macro_tok == SKI_TOK_NAME && yylval.str &&            \
            expression_end_token(last_token) &&                     \
            macro_name_is_defined(yylval.str))                      \
            YYRET(SKI_TOK_POSTFIX_MACRO_NAME);                    \
        YYRET(macro_tok);                                           \
    } while (0)

static int make_name_token(const char *text, int len);

static char *dup_lex_text(const char *text, std::size_t len) {
    char *copy = (char *)std::malloc(len + 1);
    if (!copy) {
        yyerror("out of space");
        return NULL;
    }
    std::memcpy(copy, text, len);
    copy[len] = '\0';
    return copy;
}

/* Keep a contextual keyword's spelling usable as an ordinary identifier. */
static int contextual_name_token() {
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_contextual_declaration_name(yytext, yyleng);
    note_contextual_in_name(yytext, yyleng);
    note_for_name_token();
    return tok;
}

/* Emit a task keyword only where an expression may start; otherwise keep the
 * spelling as an ordinary identifier.  The caller owns YYRET so the token
 * reaches yylex rather than just this helper. */
static int contextual_task_token(int keyword) {
    if (expression_start_token(last_token))
        return keyword;
    return contextual_name_token();
}

/* `ref` stays a keyword only for `ref(x)`, `ref Point { ... }` and the `ref T`
 * type prefix.  A bare `ref` is an ordinary identifier. */
static int contextual_ref_token() {
    if (expression_start_token(last_token) || last_token == SKI_TOK_REF ||
        last_token == SKI_TOK_WEAK ||
        (last_token == SKI_TOK_NAME &&
         (prev_token == '[' || prev_token == SKI_TOK_GENERIC_OPEN ||
          prev_token == ',')))
        return SKI_TOK_REF;
    return contextual_name_token();
}

/* `weak` only prefixes a type; elsewhere it is an ordinary identifier. */
static int contextual_weak_token() {
    if (expression_start_token(last_token) || last_token == SKI_TOK_REF ||
        last_token == SKI_TOK_WEAK ||
        (last_token == SKI_TOK_NAME &&
         (prev_token == '[' || prev_token == SKI_TOK_GENERIC_OPEN ||
          prev_token == ',')))
        return SKI_TOK_WEAK;
    return contextual_name_token();
}

/* `not` is a contextual prefix operator where an expression may start.  It
 * stays an ordinary identifier in declarations (`let not = 1`), member
 * positions (`obj.not`) and operand positions such as `f(not)`. */
static int contextual_not_token() {
    if (expression_start_token(last_token))
        return SKI_TOK_NOT;
    return contextual_name_token();
}

/* `and` / `or` are contextual binary operators after an expression. */
static int contextual_and_token() {
    if (expression_end_token(last_token))
        return SKI_TOK_AND;
    return contextual_name_token();
}

static int contextual_or_token() {
    if (expression_end_token(last_token))
        return SKI_TOK_OR;
    return contextual_name_token();
}

/* `is` is a contextual type-test operator in `expr is T` and `case is T`.
 * Its spelling stays an ordinary identifier elsewhere, including macro names. */
static int contextual_is_token() {
    if (expression_end_token(last_token) || expression_start_token(last_token))
        return SKI_TOK_IS;
    return contextual_name_token();
}

#define YY_USER_ACTION do {                                              \
    diag_scan_token(yytext, yyleng);                                     \
    yylloc.first_line = g_token_line;                                    \
    yylloc.first_column = g_token_column;                                \
    yylloc.last_line = g_token_line;                                     \
    yylloc.last_column = g_token_column + yyleng;                        \
} while (0);

// 当 stdin 不是终端（管道、IDE 运行窗口等）时，内核不会处理退格，
// 需要自己按行读出并删除 \b / 0x7f 前的一个字符。
static std::string input_line;
static size_t input_pos = 0;

// 内存输入时 input_line 直接指向源缓冲区，不再为每一行复制一份。
static bool input_line_is_view = false;
static const char *input_line_view = NULL;
static size_t input_line_view_size = 0;

// 内嵌包、include 和已被完整读入的脚本可以直接从内存扫描，避免为了
// 传给 flex 而先写入 tmpfile。data 必须活到本次解析结束。
static const char *input_memory = NULL;
static size_t input_memory_size = 0;
static size_t input_memory_pos = 0;

static const char *active_input_data() {
    return input_line_is_view ? input_line_view : input_line.data();
}

static size_t active_input_size() {
    return input_line_is_view ? input_line_view_size : input_line.size();
}

enum input_status {
    INPUT_LINE,       // 读到完整的一行（含 \n）
    INPUT_PARTIAL,    // 读到 EOF，但还有一行没有换行符
    INPUT_EOF,        // 真正的输入结束
    INPUT_INTERRUPTED // 被 Ctrl-C 打断
};

static void strip_utf8_bom_once() {
    static bool checked = false;
    if (checked)
        return;
    checked = true;
    if (input_line.size() >= 3 &&
        (unsigned char)input_line[0] == 0xEF &&
        (unsigned char)input_line[1] == 0xBB &&
        (unsigned char)input_line[2] == 0xBF) {
        input_line.erase(0, 3);
    }
}

struct source_line_span {
    const char *data;
    std::size_t size;
    bool complete;
    bool valid;
};

/* One physical source line, with the UTF-8 BOM removed only on the first line.
 * `consume` advances the memory cursor; peeking leaves it untouched. */
static source_line_span next_memory_line_span(bool consume) {
    source_line_span span = {NULL, 0, false, false};
    if (input_memory == NULL || input_memory_pos >= input_memory_size)
        return span;
    const char *start = input_memory + input_memory_pos;
    const void *newline = std::memchr(start, '\n',
                                      input_memory_size - input_memory_pos);
    const std::size_t raw_size =
        newline ? static_cast<std::size_t>(
                      static_cast<const char *>(newline) - start) + 1
                : input_memory_size - input_memory_pos;
    std::size_t size = raw_size;
    if (start == input_memory && size >= 3 &&
        (unsigned char)start[0] == 0xEF &&
        (unsigned char)start[1] == 0xBB &&
        (unsigned char)start[2] == 0xBF) {
        start += 3;
        size -= 3;
    }
    if (consume)
        input_memory_pos += raw_size;
    span.data = start;
    span.size = size;
    span.complete = newline != NULL;
    span.valid = true;
    return span;
}

/* Plain FILE input shared by normal scanning and newline lookahead. */
static input_status read_plain_file_line(std::string &line, bool allow_editing) {
    line.clear();
    for (;;) {
        if (g_interrupted) {
            std::clearerr(yyin);
            return INPUT_INTERRUPTED;
        }

        errno = 0;
        int c = std::fgetc(yyin);
        if (c == EOF) {
            if (g_interrupted) {
                std::clearerr(yyin);
                return INPUT_INTERRUPTED;
            }
#ifdef EINTR
            if (std::ferror(yyin) && errno == EINTR) {
                std::clearerr(yyin);
                g_interrupted = 1;
                return INPUT_INTERRUPTED;
            }
#endif
            return line.empty() ? INPUT_EOF : INPUT_PARTIAL;
        }
        if (c == '\n') {
            line.push_back('\n');
            return INPUT_LINE;
        }
        if (allow_editing && (c == '\b' || c == 0x7f)) {
            if (!line.empty())
                line.pop_back();
            continue;
        }
        line.push_back(static_cast<char>(c));
    }
}

static bool source_line_starts_else(const std::string &line) {
    std::size_t pos = 0;
    while (pos < line.size() &&
           (line[pos] == ' ' || line[pos] == '\t' || line[pos] == '\r'))
        ++pos;
    if (line.compare(pos, 4, "else") != 0)
        return false;
    pos += 4;
    if (pos < line.size()) {
        unsigned char c = (unsigned char)line[pos];
        if (std::isalnum(c) || c == '_' || c >= 0x80)
            return false;
    }
    return true;
}

/* Read the next physical line without changing the scanner state.  File input
 * is buffered locally so flex still receives the line in the usual way. */
static bool peek_next_source_line(std::string &line) {
    if (pending_input_line_valid) {
        line = pending_input_line;
        return true;
    }
    if (input_memory) {
        source_line_span span = next_memory_line_span(false);
        if (!span.valid)
            return false;
        line.assign(span.data, span.size);
        return true;
    }
    if (yyin == NULL)
        return false;
    std::string next;
    input_status st = read_plain_file_line(next, g_interactive);
    if (st != INPUT_LINE && st != INPUT_PARTIAL)
        return false;
    pending_input_line = next;
    pending_input_line_valid = true;
    line = pending_input_line;
    return true;
}

static bool next_source_line_starts_else() {
    std::string line;
    return peek_next_source_line(line) && source_line_starts_else(line);
}

static input_status read_input_line() {
    input_line.clear();
    input_pos = 0;
    input_line_is_view = false;
    input_line_view = NULL;
    input_line_view_size = 0;
    diag_start_input_line();

    if (pending_input_line_valid) {
        input_line = pending_input_line;
        pending_input_line_valid = false;
        bool complete = !input_line.empty() && input_line.back() == '\n';
        if (!input_line.empty())
            diag_record_line(diag_current_line(), input_line);
        return complete ? INPUT_LINE : INPUT_PARTIAL;
    }

    if (input_memory) {
        if (g_interrupted)
            return INPUT_INTERRUPTED;
        source_line_span span = next_memory_line_span(true);
        if (!span.valid)
            return INPUT_EOF;
        input_line_view = span.data;
        input_line_view_size = span.size;
        input_line_is_view = true;
        diag_record_line(diag_current_line(),
                         std::string_view(span.data, span.size));
        return span.complete ? INPUT_LINE : INPUT_PARTIAL;
    }

    if (g_show_prompt && (yyin == NULL || yyin == stdin)) {
        repl_line_status st = repl_read_line(input_line, indent_count > 0);
        if (st == REPL_EOF) {
            input_line.clear();
            input_pos = 0;
            g_stdin_eof = 1;
            return INPUT_EOF;
        }
        if (st == REPL_INTERRUPTED) {
            input_line.clear();
            input_pos = 0;
            std::clearerr(yyin);
            return INPUT_INTERRUPTED;
        }
        input_line.push_back('\n');
        strip_utf8_bom_once();
        diag_record_line(diag_current_line(), input_line);
        return INPUT_LINE;
    }

    input_status st = read_plain_file_line(input_line, g_interactive);
    if (st == INPUT_LINE || st == INPUT_PARTIAL) {
        if (!input_line.empty())
            strip_utf8_bom_once();
        if (!input_line.empty())
            diag_record_line(diag_current_line(), input_line);
    }
    return st;
}

#define YY_INPUT(buf, result, max_size)                     \
    do {                                                    \
        if (g_interrupted) {                                \
            result = YY_NULL;                               \
        } else {                                            \
            if (input_pos >= active_input_size()) {         \
                input_status st = read_input_line();        \
                if (st == INPUT_EOF)                        \
                    g_stdin_eof = 1;                        \
            }                                               \
            const char *data = active_input_data();         \
            const size_t size = active_input_size();        \
            size_t n = size - input_pos;                    \
            if (n > static_cast<size_t>(max_size))          \
                n = static_cast<size_t>(max_size);          \
            std::memcpy(buf, data + input_pos, n);          \
            input_pos += n;                                 \
            result = static_cast<int>(n);                   \
        }                                                   \
    } while (0)

static void append_unescaped(const char *s, int len) {
    for (int i = 0; i < len; ++i) {
        if (s[i] == '\\' && i + 1 < len) {
            ++i;
            switch (s[i]) {
                case 'n': string_buffer += '\n'; break;
                case 't': string_buffer += '\t'; break;
                case 'r': string_buffer += '\r'; break;
                case '\\': string_buffer += '\\'; break;
                case '"': string_buffer += '"'; break;
                case '\'': string_buffer += '\''; break;
                default: string_buffer += s[i]; break;
            }
        } else {
            string_buffer += s[i];
        }
    }
}

static int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_char_literal(const std::string &text, unsigned int &codepoint,
                               std::string &error) {
    size_t pos = 0;
    bool have_value = false;
    unsigned int value = 0;

    while (pos < text.size()) {
        if (have_value) {
            error = "character literal must contain exactly one character";
            return false;
        }

        unsigned char c = (unsigned char)text[pos];
        if (c == '\\') {
            ++pos;
            if (pos >= text.size()) {
                error = "invalid escape in character literal";
                return false;
            }
            char esc = text[pos++];
            switch (esc) {
                case 'n': value = '\n'; break;
                case 't': value = '\t'; break;
                case 'r': value = '\r'; break;
                case '\\': value = '\\'; break;
                case '\'': value = '\''; break;
                case '"': value = '"'; break;
                case '0': value = 0; break;
                case 'u': {
                    if (pos < text.size() && text[pos] == '{') {
                        ++pos;
                        size_t start = pos;
                        while (pos < text.size() && text[pos] != '}')
                            ++pos;
                        if (pos >= text.size() || pos == start) {
                            error = "invalid \\u{...} escape";
                            return false;
                        }
                        std::string hex = text.substr(start, pos - start);
                        ++pos; /* skip '}' */
                        if (hex.size() > 6) {
                            error = "invalid \\u{...} escape";
                            return false;
                        }
                        unsigned int parsed = 0;
                        for (char h : hex) {
                            int digit = hex_digit_value(h);
                            if (digit < 0) {
                                error = "invalid \\u{...} escape";
                                return false;
                            }
                            parsed = (parsed << 4) | (unsigned int)digit;
                        }
                        value = parsed;
                    } else {
                        if (pos + 4 > text.size()) {
                            error = "invalid \\uXXXX escape";
                            return false;
                        }
                        unsigned int parsed = 0;
                        for (int i = 0; i < 4; ++i) {
                            int digit = hex_digit_value(text[pos++]);
                            if (digit < 0) {
                                error = "invalid \\uXXXX escape";
                                return false;
                            }
                            parsed = (parsed << 4) | (unsigned int)digit;
                        }
                        value = parsed;
                    }
                    break;
                }
                default:
                    error = "invalid escape in character literal";
                    return false;
            }
        } else {
            size_t consumed = 0;
            unsigned int decoded = 0;
            if (!utf8_decode_one(text.data() + pos, text.size() - pos,
                                 consumed, decoded)) {
                error = "invalid UTF-8 in character literal";
                return false;
            }
            pos += consumed;
            value = decoded;
        }
        have_value = true;
    }

    if (!have_value) {
        error = "empty character literal";
        return false;
    }
    if (value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) {
        error = "character literal is not a Unicode scalar value";
        return false;
    }

    codepoint = value;
    return true;
}

static bool parse_byte_literal(const std::string &text, unsigned int &byte_value,
                               std::string &error) {
    size_t pos = 0;
    bool have_value = false;
    unsigned int value = 0;

    while (pos < text.size()) {
        if (have_value) {
            error = "byte literal must contain exactly one character";
            return false;
        }
        unsigned char c = (unsigned char)text[pos];
        if (c == '\\') {
            ++pos;
            if (pos >= text.size()) {
                error = "invalid escape in byte literal";
                return false;
            }
            char esc = text[pos++];
            switch (esc) {
                case 'n': value = '\n'; break;
                case 't': value = '\t'; break;
                case 'r': value = '\r'; break;
                case '0': value = 0; break;
                case '\\': value = '\\'; break;
                case '\'': value = '\''; break;
                case '"': value = '"'; break;
                default:
                    error = "invalid escape in byte literal";
                    return false;
            }
        } else {
            if (c > 0x7F) {
                error = "byte literal is not an ASCII character";
                return false;
            }
            value = c;
            ++pos;
        }
        have_value = true;
    }

    if (!have_value) {
        error = "empty byte literal";
        return false;
    }
    byte_value = value;
    return true;
}

static bool ascii_name(const char *text, int len) {
    for (int i = 0; i < len; ++i) {
        if ((unsigned char)text[i] >= 0x80)
            return false;
    }
    return true;
}

/* Numeric literals may contain underscores between digits.  Parsing always
 * happens on a copy with the separators removed. */
static std::string strip_numeric_underscores(const char *text, int len) {
    std::string out;
    out.reserve((size_t)len);
    for (int i = 0; i < len; ++i) {
        if (text[i] != '_')
            out.push_back(text[i]);
    }
    return out;
}

static int lex_decimal_integer(const char *text, int len) {
    std::string clean = strip_numeric_underscores(text, len);
    errno = 0;
    long long value = std::strtoll(clean.c_str(), NULL, 10);
    if (errno == ERANGE) {
        yylval.d = std::strtod(clean.c_str(), NULL);
        return SKI_TOK_FLOAT;
    }
    yylval.i = value;
    return SKI_TOK_INT;
}

static int lex_prefixed_integer(const char *text, int len, int base,
                                const char *kind) {
    std::string clean = strip_numeric_underscores(text, len);
    errno = 0;
    unsigned long long value = std::strtoull(clean.c_str() + 2, NULL, base);
    if (errno == ERANGE || value > (unsigned long long)LLONG_MAX) {
        diag_report_lexical(g_token_line, g_token_column,
                            "%s integer literal out of range", kind);
        yylval.i = 0;
        return SKI_TOK_INT;
    }
    yylval.i = (long long)value;
    return SKI_TOK_INT;
}

static int lex_float(const char *text, int len) {
    std::string clean = strip_numeric_underscores(text, len);
    yylval.d = std::strtod(clean.c_str(), NULL);
    return SKI_TOK_FLOAT;
}

/* Copy a token of explicit byte length into yylval.str, NFC-normalizing
 * non-ASCII identifiers. */
static int make_name_token(const char *text, int len) {
    std::string name;
    if (ascii_name(text, len)) {
        name.assign(text, (size_t)len);
    } else {
        std::string error;
        if (!normalize_nfc(std::string(text, (size_t)len), name, error)) {
            diag_report_lexical(g_token_line, g_token_column,
                                "identifier normalization failed: %s",
                                error.c_str());
            return 0;
        }
        unicode_ident::scan_result scanned =
            unicode_ident::scan_identifier(name.data(), name.size());
        if (!scanned.valid) {
            diag_report_lexical(g_token_line, g_token_column,
                                "identifier is not valid after NFC normalization");
            return 0;
        }
    }

    char *raw = (char *)std::malloc(name.size() + 1);
    if (!raw) {
        yyerror("out of space");
        return 0;
    }
    std::memcpy(raw, name.data(), name.size());
    raw[name.size()] = '\0';
    yylval.str = raw;
    return SKI_TOK_NAME;
}

/* Copy the full placeholder lexeme ("$", "$1"-"$9", or an invalid form that
 * the parser will diagnose) into yylval.str. */
static int make_placeholder_token() {
    char *raw = (char *)std::malloc((size_t)yyleng + 1);
    if (!raw) {
        yyerror("out of space");
        return 0;
    }
    std::memcpy(raw, yytext, (size_t)yyleng);
    raw[yyleng] = '\0';
    yylval.str = raw;
    return SKI_TOK_PLACEHOLDER;
}

/* Encode `#name` as an ordinary NAME with a prefix that cannot be written in
 * source.  Every grammar slot that accepts an identifier then accepts a macro
 * placeholder without needing a parallel grammar rule. */
static int make_macro_param_token(const char *prefix, int suffix_len) {
    int tok = make_name_token(yytext + 1, yyleng - suffix_len);
    if (tok == 0)
        return 0;
    const std::size_t prefix_len = std::strlen(prefix);
    const std::size_t name_len = std::strlen(yylval.str);
    char *raw = (char *)std::malloc(prefix_len + name_len + 1);
    if (!raw) {
        std::free(yylval.str);
        yyerror("out of space");
        return 0;
    }
    std::memcpy(raw, prefix, prefix_len);
    std::memcpy(raw + prefix_len, yylval.str, name_len + 1);
    std::free(yylval.str);
    yylval.str = raw;
    return tok;
}

static int make_macro_param_token() {
    return make_macro_param_token(USER_MACRO_PARAM_PREFIX, 1);
}

static int make_macro_expand_token() {
    return make_macro_param_token(USER_MACRO_EXPAND_PREFIX, 4);
}

/* Encode `#N` as an ordinary NAME with a reserved prefix.  Unlike `#name`,
 * the digits are not a valid identifier, so copy them verbatim rather than
 * routing through make_name_token. */
static int make_macro_arg_token() {
    const std::size_t prefix_len = std::strlen(USER_MACRO_ARG_PREFIX);
    const std::size_t digits_len = (std::size_t)yyleng - 1;
    char *raw = (char *)std::malloc(prefix_len + digits_len + 1);
    if (!raw) {
        yyerror("out of space");
        return 0;
    }
    std::memcpy(raw, USER_MACRO_ARG_PREFIX, prefix_len);
    std::memcpy(raw + prefix_len, yytext + 1, digits_len);
    raw[prefix_len + digits_len] = '\0';
    yylval.str = raw;
    return SKI_TOK_NAME;
}

/* Encode `#a ## suffix` (or `#a ## #b`) as one NAME.  Both identifiers are
 * normalized with make_name_token; the parser sees an ordinary name token and
 * the macro expander resolves the concatenation. */
static int make_macro_paste_token(bool right_is_param) {
    std::string_view text(yytext, (std::size_t)yyleng);
    const std::size_t paste = text.find("##");
    if (paste == std::string_view::npos) {
        yyerror("invalid identifier paste");
        return 0;
    }
    std::size_t left_start = 1;
    std::size_t left_end = paste;
    while (left_end > left_start &&
           (yytext[left_end - 1] == ' ' || yytext[left_end - 1] == '\t'))
        --left_end;
    std::size_t right_start = paste + 2;
    while (right_start < text.size() &&
           (yytext[right_start] == ' ' || yytext[right_start] == '\t'))
        ++right_start;
    if (right_is_param) {
        if (right_start >= text.size() || yytext[right_start] != '#') {
            yyerror("invalid identifier paste");
            return 0;
        }
        ++right_start;
    }
    std::size_t right_end = text.size();
    while (right_end > right_start &&
           (yytext[right_end - 1] == ' ' || yytext[right_end - 1] == '\t'))
        --right_end;

    int left_tok = make_name_token(yytext + left_start,
                                   (int)(left_end - left_start));
    if (left_tok == 0)
        return 0;
    std::string left(yylval.str);
    std::free(yylval.str);
    int right_tok = make_name_token(yytext + right_start,
                                    (int)(right_end - right_start));
    if (right_tok == 0)
        return 0;
    std::string right(yylval.str);
    std::free(yylval.str);
    (void)left_tok;
    (void)right_tok;

    std::string raw = std::string(USER_MACRO_PASTE_PREFIX) + left +
                      USER_MACRO_PASTE_SEP;
    if (right_is_param)
        raw += USER_MACRO_PARAM_PREFIX;
    raw += right;
    yylval.str = (char *)std::malloc(raw.size() + 1);
    if (!yylval.str) {
        yyerror("out of space");
        return 0;
    }
    std::memcpy(yylval.str, raw.data(), raw.size() + 1);
    note_for_name_token();
    return SKI_TOK_NAME;
}

/* Encode `#(n)` as a NAME with a reserved prefix.  Only ident fragments are
 * stringified, so the payload is the normalized parameter name. */
static int make_macro_stringify_token() {
    std::string_view text(yytext, (std::size_t)yyleng);
    const std::size_t open = text.find('(');
    const std::size_t close = text.find(')',
                                        open == std::string_view::npos
                                            ? 0 : open + 1);
    if (open == std::string_view::npos || close == std::string_view::npos) {
        yyerror("invalid macro stringify syntax");
        return 0;
    }
    std::size_t name_start = open + 1;
    std::size_t name_end = close;
    while (name_start < name_end &&
           (yytext[name_start] == ' ' || yytext[name_start] == '\t'))
        ++name_start;
    while (name_end > name_start &&
           (yytext[name_end - 1] == ' ' || yytext[name_end - 1] == '\t'))
        --name_end;
    int name_tok = make_name_token(yytext + name_start,
                                   (int)(name_end - name_start));
    if (name_tok == 0)
        return 0;
    (void)name_tok;
    std::string name(yylval.str);
    std::free(yylval.str);

    const std::size_t prefix_len = std::strlen(USER_MACRO_STRINGIFY_PREFIX);
    char *raw = (char *)std::malloc(prefix_len + name.size() + 1);
    if (!raw) {
        yyerror("out of space");
        return 0;
    }
    std::memcpy(raw, USER_MACRO_STRINGIFY_PREFIX, prefix_len);
    std::memcpy(raw + prefix_len, name.data(), name.size() + 1);
    yylval.str = raw;
    note_for_name_token();
    return SKI_TOK_NAME;
}

/*
 * Decide whether an opening brace introduces a block body.  Only syntactic
 * positions that always require a body are treated as blocks; everything else
 * is treated as a dict when the brace is empty.  For non-empty braces this
 * choice is irrelevant because the closing brace stays a normal '}'.
 */
static bool brace_starts_block() {
    if (last_token == SKI_TOK_LABEL)
        return true;
    if (!func_signature_indents.empty() &&
        func_signature_indents.back() == indent_count)
        return true;
    if (last_token == SKI_TOK_NAME && prev_token_package_name)
        return true;
    if (declaration_header || extern_header)
        return true;
    if (last_token == ')' || last_token == SKI_TOK_ELSE || last_token == SKI_TOK_DO ||
        last_token == SKI_TOK_ARROW ||
        last_token == SKI_TOK_MACRO_BANG)
        return true;
    switch (last_token) {
        case 0:
        case ';':
        case '}':
        case '{':
        case SKI_TOK_BODY_LBRACE:
        case SKI_TOK_EOL:
        case SKI_TOK_EMPTY_BLOCK_CLOSE:
        case SKI_TOK_EMPTY_DICT_CLOSE:
            if (brace_stack.empty())
                return false;
            return !brace_stack.back().is_dict &&
                   !brace_stack.back().is_declaration;
        default:
            break;
    }
    return false;
}

static bool reserved_name(const char *text, int len) {
    static const char *const words[] = {
        "if",       "else",     "while",    "do",       "for",
        "struct",   "extern",   "enum",     "impl",     "proto",
        "switch",   "match",    "case",     "default",  "let",
        "const",    "func",     "yield",    "defer",    "macro",
        "return",   "break",    "continue",
        "goto",
        "null",     "true",     "false",
        "int",      "float",    "bool",     "str",      "char",
        "byte",
    };
    for (const char *word : words) {
        size_t word_len = std::strlen(word);
        if (word_len == (size_t)len &&
            std::memcmp(word, text, word_len) == 0)
            return true;
    }
    return false;
}

/* True when a NAME that is followed by ':' starts a statement label. */
static bool label_allowed(const char *text, int len) {
    if (line_has_token)
        return false;
    if (reserved_name(text, len))
        return false;
    if (!brace_stack.empty()) {
        const brace_frame &frame = brace_stack.back();
        if (frame.is_dict || frame.is_declaration)
            return false;
    }
    switch (last_token) {
        case 0:
        case ';':
        case '{':
        case '}':
        case ')':
        case SKI_TOK_BODY_LBRACE:
        case SKI_TOK_EMPTY_BLOCK_CLOSE:
        case SKI_TOK_EMPTY_DICT_CLOSE:
        case SKI_TOK_EOL:
        case SKI_TOK_ELSE:
        case SKI_TOK_DO:
        case SKI_TOK_ARROW:
        case SKI_TOK_LABEL:
            return true;
        default:
            return false;
    }
}

/*
 * Any real token between braces makes the innermost brace non-empty.
 * Comments, whitespace and newlines never reach this function.
 */
static void note_token(int tok) {
    if (brace_stack.empty())
        return;
    if (tok == '{' || tok == '}' || tok == SKI_TOK_BODY_LBRACE ||
        tok == SKI_TOK_EMPTY_DICT_CLOSE || tok == SKI_TOK_EMPTY_BLOCK_CLOSE ||
        tok == SKI_TOK_EOL)
        return;
    brace_stack.back().empty = false;
}

%}

DIGITS [0-9](_?[0-9])*
HEX_DIGITS [0-9A-Fa-f](_?[0-9A-Fa-f])*
BIN_DIGITS [01](_?[01])*
OCT_DIGITS [0-7](_?[0-7])*

EXP ([Ee][-+]?{DIGITS})

ASCII_NAME [A-Za-z_][A-Za-z0-9_]*
HSPACE [ \t]*

UTF8_2 [\xC2-\xDF][\x80-\xBF]
UTF8_3 [\xE0-\xEF][\x80-\xBF]{2}
UTF8_4 [\xF0-\xF4][\x80-\xBF]{3}
UTF8_SEQ ({UTF8_2}|{UTF8_3}|{UTF8_4})

UNICODE_NAME ([A-Za-z_]|{UTF8_SEQ})([A-Za-z0-9_]|{UTF8_SEQ})*
DOTTED_ASCII_NAME {ASCII_NAME}("."{ASCII_NAME})+
DOTTED_UNICODE_NAME {UNICODE_NAME}("."{UNICODE_NAME})+
TASK_KEYWORD_NEXT ([A-Za-z_]|{UTF8_SEQ}|\(|\[|\{|[0-9]|\"|\')
REF_PREFIX_NEXT ([A-Za-z_]|{UTF8_SEQ}|\(|#)
TYPE_PREFIX_NEXT ([A-Za-z_]|{UTF8_SEQ}|#)
/* A `?` followed by one of these may start an expression, so it is a ternary
 * candidate; otherwise it is the nullable-type suffix.  Keywords that
 * continue the preceding expression (`on`, `in`, `as`, `is`) and `->` are
 * excluded first.  This is a one-token heuristic: a `?` inside a ternary's
 * true branch is resolved from the token that follows it. */
NOT_IDENT [^A-Za-z0-9_]
EXPR_CONT_TAIL (("on"|"in"|"as"|"is"){NOT_IDENT}|"->")
EXPR_START_NEXT ([A-Za-z_]|{UTF8_SEQ}|[0-9]|\"|\'|\(|\[|\{|-|\!|~|\+|"$"|\.|"#")
NOT_NEXT ([A-Za-z_]|{UTF8_SEQ}|[0-9]|\"|\'|\(|\[|\{|-|\!|~|\+|"$"|"#")
/* Whitespace and comments between `?` and the token that decides its role. */
WS_OR_COMMENT ([ \t\r\n]|"/*"([^*]|"*"+[^*/])*"*"+"/"|"//"[^\n]*)
/* Operators that can both continue an expression and start a ternary branch. */
PLUS_NOT_INC "+"[^+]
MINUS_NOT_DEC_OR_ARROW "-"[^>-]


%%

^"#!"[^\n]*\n? { }

"?." { YYRET(SKI_TOK_QUESTION_DOT); }
"?"/{WS_OR_COMMENT}*{EXPR_CONT_TAIL} { YYRET(SKI_TOK_TYPE_QUESTION); }
"?"/{WS_OR_COMMENT}*"[" {
    if (token_lookahead)
        YYRET('?');
    YYRET(question_starts_ternary() ? '?' : (int)SKI_TOK_TYPE_QUESTION);
}
"?"/{WS_OR_COMMENT}*"(" {
    if (token_lookahead)
        YYRET('?');
    YYRET(question_starts_ternary() ? '?' : (int)SKI_TOK_TYPE_QUESTION);
}
"?"/{WS_OR_COMMENT}*{MINUS_NOT_DEC_OR_ARROW} {
    if (token_lookahead)
        YYRET('?');
    YYRET(question_starts_ternary() ? '?' : (int)SKI_TOK_TYPE_QUESTION);
}
"?"/{WS_OR_COMMENT}*{PLUS_NOT_INC} {
    if (token_lookahead)
        YYRET('?');
    YYRET(question_starts_ternary() ? '?' : (int)SKI_TOK_TYPE_QUESTION);
}
"?"/{WS_OR_COMMENT}*{EXPR_START_NEXT} { YYRET('?'); }
"?" { YYRET(SKI_TOK_TYPE_QUESTION); }
"++" { YYRET(SKI_TOK_INC); }
"--" { YYRET(SKI_TOK_DEC); }
"**=" { YYRET(SKI_TOK_POW_ASSIGN); }
"**" { YYRET(SKI_TOK_POW); }

"+=" { YYRET(SKI_TOK_PLUS_ASSIGN); }
"-=" { YYRET(SKI_TOK_MINUS_ASSIGN); }
"*=" { YYRET(SKI_TOK_MUL_ASSIGN); }
"/=" { YYRET(SKI_TOK_DIV_ASSIGN); }
"%=" { YYRET(SKI_TOK_MOD_ASSIGN); }
"&=" { YYRET(SKI_TOK_AND_ASSIGN); }
"|=" { YYRET(SKI_TOK_OR_ASSIGN); }
"|>" { YYRET(SKI_TOK_PIPE); }
"^=" { YYRET(SKI_TOK_XOR_ASSIGN); }
"<<=" { YYRET(SKI_TOK_SHL_ASSIGN); }
">>=" {
    if (generic_angle_depth > 0) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    YYRET(SKI_TOK_SHR_ASSIGN);
  }
">>>=" {
    if (generic_angle_depth > 0) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    YYRET(SKI_TOK_USHR_ASSIGN);
  }

 /*
  * A bang attached to a macro-callee name is always a macro invocation marker:
  * `name!(...)`, `name! { ... }`, `name! x`, or bare `name!`.  Keeping it
  * distinct preserves unary `!` precedence and leaves `!=` untouched.
  */
"!" {
    if ((last_token == SKI_TOK_NAME ||
         last_token == SKI_TOK_POSTFIX_MACRO_NAME) &&
        last_token_line == g_token_line &&
        last_token_end_column == yylloc.first_column)
        YYRET(SKI_TOK_MACRO_BANG);
    YYRET('!');
}

"+" |
"-" |
"*" |
"/" |
"%" |
"=" |
"," |
":" |
";" |
"&" |
"|" |
"^" |
"~" |
"@" {
    if (yytext[0] == ';') {
        declaration_header = false;
        extern_header = false;
        if (!for_body_pending || indent_count <= for_body_indent)
            reset_for_header_state();
    } else if (yytext[0] == ',') {
        if (for_header == FOR_HEADER_ONE)
            for_header = FOR_HEADER_COMMA;
        else if (for_header != FOR_HEADER_NONE)
            for_header = FOR_HEADER_NONE;
    } else if ((yytext[0] == '=' || yytext[0] == ';') &&
               for_paren_header) {
        /* A C-style for header has already left the for-in variable list. */
        for_paren_header = false;
    }
    if (yytext[0] == '=' && for_header != FOR_HEADER_NONE)
        for_header = FOR_HEADER_NONE;
    /* After a nullable suffix `&` can only be the expression operator; the
     * type grammar would otherwise read it as an intersection. */
    if (yytext[0] == '&' && last_token == SKI_TOK_TYPE_QUESTION)
        YYRET(SKI_TOK_AMP_EXPR);
    YYRET(yytext[0]);
}

"$"[1-9] {
    int tok = make_placeholder_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"$"[0-9]+ {
    int tok = make_placeholder_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"${"[0-9]*"}"? {
    int tok = make_placeholder_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"$" {
    int tok = make_placeholder_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"#"{HSPACE}"("{HSPACE}{UNICODE_NAME}{HSPACE}")" {
    int tok = make_macro_stringify_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"#"{UNICODE_NAME}{HSPACE}"##"{HSPACE}{UNICODE_NAME} {
    int tok = make_macro_paste_token(false);
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"#"{UNICODE_NAME}{HSPACE}"##"{HSPACE}"#"{UNICODE_NAME} {
    int tok = make_macro_paste_token(true);
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"#"[0-9]+ {
    int tok = make_macro_arg_token();
    if (tok == 0)
        return 0;
    YYRET(tok);
}

"#each"/{HSPACE}"(" {
    YYRET(SKI_TOK_MACRO_EACH);
}

"#?" { YYRET(SKI_TOK_MACRO_TYPE_QUESTION); }

"#"{ASCII_NAME}"..." {
    int tok = make_macro_expand_token();
    if (tok == 0)
        return 0;
    YYRET(SKI_TOK_MACRO_ARG_EXPAND);
}

"#"{UNICODE_NAME}"..." {
    int tok = make_macro_expand_token();
    if (tok == 0)
        return 0;
    YYRET(SKI_TOK_MACRO_ARG_EXPAND);
}

"#"{ASCII_NAME} {
    int tok = make_macro_param_token();
    if (tok == 0)
        return 0;
    note_for_name_token();
    if (macro_param_is_block(yytext + 1))
        tok = SKI_TOK_MACRO_BLOCK_STMT;
    YYRET(tok);
}

"#"{UNICODE_NAME} {
    int tok = make_macro_param_token();
    if (tok == 0)
        return 0;
    note_for_name_token();
    if (macro_param_is_block(yytext + 1))
        tok = SKI_TOK_MACRO_BLOCK_STMT;
    YYRET(tok);
}

"..." { YYRET(SKI_TOK_ELLIPSIS); }

".." { YYRET(SKI_TOK_DOTDOT); }

"=>" { YYRET(SKI_TOK_ARROW); }
"->" { YYRET(SKI_TOK_RARROW); }

"::" { YYRET(SKI_TOK_COLONCOLON); }

"&&" { YYRET(SKI_TOK_LOGAND); }
"||" { YYRET(SKI_TOK_LOGOR); }
"<<" { YYRET(SKI_TOK_SHL); }
">>" {
    if (generic_angle_depth > 0) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    YYRET(SKI_TOK_SHR);
  }
">>>" {
    if (generic_angle_depth > 0) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    YYRET(SKI_TOK_USHR);
  }

"{" {
    int prev_line = last_token_line;
    if (!brace_stack.empty())
        brace_stack.back().empty = false;
    bool macro_call_block =
        last_token == SKI_TOK_MACRO_BANG || just_closed_macro_call_args;
    bool do_block = last_token == SKI_TOK_DO;
    bool on_error_block = just_closed_on_error_args;
    just_closed_macro_call_args = false;
    just_closed_on_error_args = false;
    bool declaration_body =
        declaration_header || extern_header ||
        (last_token == SKI_TOK_NAME && prev_token_package_name);
    bool function_body =
        !func_signature_indents.empty() &&
        func_signature_indents.back() == indent_count;
    if (function_body)
        func_signature_indents.pop_back();
    if (lambda_brace_pending) {
        lambda_brace_pending = false;
        if (!func_signature_indents.empty() &&
            func_signature_indents.back() == indent_count)
            func_signature_indents.pop_back();
        for_header = FOR_HEADER_NONE;
        declaration_header = false;
        extern_header = false;
        brace_stack.push_back(
            brace_frame{false, true, false, false, false, false, false});
        indent_count++;
        YYRET(SKI_TOK_BODY_LBRACE);
    }
    bool header_body = false;
    if (!header_stack.empty() &&
        header_stack.back().indent == indent_count) {
        header_body = true;
        header_stack.pop_back();
    }
    bool c_for_body = !header_body && c_for_pending &&
                      indent_count == c_for_indent;
    if (c_for_body)
        c_for_pending = false;
    bool for_body = !header_body && !c_for_body &&
                    for_body_pending && for_operand_started &&
                    indent_count == for_body_indent;
    bool body_token = header_body || c_for_body || for_body;
    bool body_brace =
        brace_starts_block() || body_token || function_body;
    bool header_brace =
        body_token || declaration_body || function_body ||
        last_token == ')' ||
        last_token == SKI_TOK_ELSE || last_token == SKI_TOK_DO ||
        last_token == SKI_TOK_ARROW;
    bool statement_body =
        (pending_body == pending_body_state::Header ||
         pending_body == pending_body_state::Else) &&
        !function_body && !declaration_body && !macro_call_block &&
        !do_block && !on_error_block;
    /* A complete header, declaration, `else` or `do` may take its body brace
     * on the next line in scripts; `fmt` rewrites to compact form.  Control
     * headers without parentheses stay compact. */
    if (header_brace && prev_line != 0 && g_token_line != prev_line &&
        pending_body != pending_body_state::Header &&
        pending_body != pending_body_state::Else &&
        !declaration_body && !function_body && last_token != SKI_TOK_DO)
        report_same_line_error(
            "opening brace must be on the same line as its header");
    for_header = FOR_HEADER_NONE;
    declaration_header = false;
    extern_header = false;
    if (body_token) {
        if (for_body)
            for_body_pending = false;
        brace_stack.push_back(
            brace_frame{false, true, false, false, false, false, true});
        indent_count++;
        YYRET(SKI_TOK_BODY_LBRACE);
    }
    if (for_body_pending && indent_count < for_body_indent)
        for_body_pending = false;
    brace_stack.push_back(
        brace_frame{!body_brace, true,
                    declaration_body && !body_token && !function_body,
                    macro_call_block && !body_token && !function_body,
                    do_block && !body_token && !function_body,
                    on_error_block && !body_token && !function_body,
                    statement_body});
    indent_count++;
    YYRET('{');
}

"}" {
    if (indent_count > 0) indent_count--;
    for_header = FOR_HEADER_NONE;
    declaration_header = false;
    extern_header = false;
    if (for_body_pending && indent_count < for_body_indent)
        for_body_pending = false;
    int tok = '}';
    if (!brace_stack.empty()) {
        brace_frame frame = brace_stack.back();
        brace_stack.pop_back();
        if (frame.statement_body && !g_show_prompt)
            pending_body = pending_body_state::ControlBodyEnd;
        if (frame.empty)
            tok = frame.is_dict ? SKI_TOK_EMPTY_DICT_CLOSE : SKI_TOK_EMPTY_BLOCK_CLOSE;
        if (frame.macro_call_block)
            pending_block_expr = block_expr_kind::MacroCall;
        else if (frame.do_block)
            pending_block_expr = block_expr_kind::DoBlock;
        else if (frame.on_error_block)
            pending_block_expr = block_expr_kind::OnError;
    }
    YYRET(tok);
}
"[" {
    indent_count++;
    YYRET('[');
}
"]" {
    if (indent_count > 0) indent_count--;
    YYRET(']');
}
"(" {
    if (pending_on_error_args &&
        (last_token == SKI_TOK_ON || last_token == SKI_TOK_ERROR)) {
        pending_on_error_args = false;
        on_error_args_open = true;
    }
    if (last_token == SKI_TOK_MACRO_BANG)
        macro_arg_depth = 1;
    else if (macro_arg_depth > 0)
        ++macro_arg_depth;
    if (pending_match_paren) {
        header_stack.push_back(
            header_context{SKI_TOK_MATCH, pending_match_indent});
        pending_match_paren = false;
        pending_match_skip = false;
        header_paren_depth = 1;
        indent_count++;
        YYRET(SKI_TOK_HEADER_LPAREN);
    }
    if (pending_do_while_paren) {
        pending_do_while_paren = false;
        pending_do_while_skip = false;
        indent_count++;
        YYRET(SKI_TOK_DO_WHILE_LPAREN);
    }
    if (pending_header_kind != 0) {
        pending_header_kind = 0;
        pending_header_skip = false;
        header_paren_depth = 1;
        indent_count++;
        YYRET(SKI_TOK_HEADER_LPAREN);
    }
    if (pending_for_paren) {
        pending_for_paren = false;
        pending_for_skip = false;
        c_for_pending = false;
        for_header = FOR_HEADER_NONE;
        expect_paren_for_head = true;
        header_paren_depth = 1;
        indent_count++;
        YYRET(SKI_TOK_HEADER_LPAREN);
    }
    if (for_header != FOR_HEADER_NONE)
        for_header = FOR_HEADER_NONE;
    if (header_paren_depth > 0)
        ++header_paren_depth;
    indent_count++;
    YYRET('(');
}
")" {
    bool closed_macro_args = macro_arg_depth > 0 && --macro_arg_depth == 0;
    if (closed_macro_args)
        just_closed_macro_call_args = true;
    if (on_error_args_open) {
        on_error_args_open = false;
        just_closed_on_error_args = true;
    }
    if (header_paren_depth > 0 && --header_paren_depth == 0)
        pending_body = pending_body_state::Header;
    if (indent_count > 0) indent_count--;
    YYRET(')');
}

">" {
    if (generic_angle_depth > 0) {
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    yylval.fn = 1;
    YYRET(SKI_TOK_CMP);
  }
"<" {
    if (generic_angle_depth > 0) {
        ++generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_OPEN);
    }
    bool known_open = generic_angle_open_here();
    if (!known_open && !token_lookahead && last_token == SKI_TOK_NAME &&
        !last_name_text.empty()) {
        bool adjacent = yylloc.first_column == last_token_end_column;
        bool upper = !last_name_text.empty() &&
                     std::isupper((unsigned char)last_name_text[0]);
        known_open = (adjacent || upper) && angle_lookahead_is_generic();
    }
    if (known_open) {
        lexer_generic_decl_names.insert(last_name_text);
        generic_angle_depth = 1;
        YYRET(SKI_TOK_GENERIC_OPEN);
    }
    yylval.fn = 2;
    YYRET(SKI_TOK_CMP);
  }
"<>" {
    if (generic_angle_depth > 0 || generic_angle_open_here()) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        generic_angle_depth = 1;
        YYRET(SKI_TOK_GENERIC_OPEN);
    }
    yylval.fn = 3;
    YYRET(SKI_TOK_CMP);
  }
"!=" { yylval.fn = 3; YYRET(SKI_TOK_CMP); }
"==" { yylval.fn = 4; YYRET(SKI_TOK_CMP); }
">=" {
    if (generic_angle_depth > 0) {
        diag_scan_rewind(yytext + 1, yyleng - 1);
        yyless(1);
        yylloc.last_column = yylloc.first_column + 1;
        --generic_angle_depth;
        YYRET(SKI_TOK_GENERIC_CLOSE);
    }
    yylval.fn = 5;
    YYRET(SKI_TOK_CMP);
  }
"<=" { yylval.fn = 6; YYRET(SKI_TOK_CMP); }

"if" { MEMBER_NAME_AFTER_DOT();
    start_header_context(SKI_TOK_IF);
    YYRET(SKI_TOK_IF);
}
"else" { MEMBER_NAME_AFTER_DOT();
    /* A newline after a control body is swallowed in scripts, so `else` may
     * start on the next line; `ski fmt` rewrites it to compact K&R form. */
    pending_body = pending_body_state::Else;
    YYRET(SKI_TOK_ELSE);
}
"while" { MEMBER_NAME_AFTER_DOT();
    while_kind kind = classify_while();
    if (kind != while_kind::Normal) {
        pending_do_while_paren = true;
        pending_do_while_skip = true;
    } else {
        start_header_context(SKI_TOK_WHILE);
    }
    YYRET(SKI_TOK_WHILE);
}
"do" { MEMBER_NAME_AFTER_DOT();
    do_stack.push_back(indent_count);
    YYRET(SKI_TOK_DO);
}
"for" { MEMBER_NAME_AFTER_DOT();
    if (!declaration_header) {
        for_header = FOR_HEADER_SEEN;
        c_for_pending = true;
        c_for_indent = indent_count;
        pending_for_paren = true;
        pending_for_skip = true;
    }
    YYRET(SKI_TOK_FOR);
}
"struct" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_STRUCT;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_STRUCT);
}
"extern" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_EXTERN;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_EXTERN);
}
"enum" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_ENUM;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_ENUM);
}
"impl" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_IMPL;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_IMPL);
}
"ref"/"!" { MACRO_CALLEE_NAME(); }
"ref"/[ \t]*"as"[^A-Za-z0-9_] {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_name_token());
  }
"ref"/[ \t]*{REF_PREFIX_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_ref_token());
}
"ref" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"weak"/"!" { MACRO_CALLEE_NAME(); }
"weak"/[ \t]*"as"[^A-Za-z0-9_] {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_name_token());
  }
"weak"/[ \t]*"(" {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_weak_token());
  }
"weak"/[ \t]*{TYPE_PREFIX_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_weak_token());
  }
"weak" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"switch" { MEMBER_NAME_AFTER_DOT();
    start_header_context(SKI_TOK_SWITCH);
    YYRET(SKI_TOK_SWITCH);
}
"match" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        if (pending_header_kind != 0) {
            header_stack.push_back(
                header_context{pending_header_kind, pending_header_indent});
            pending_header_kind = 0;
        }
        pending_match_indent = indent_count;
        pending_match_paren = true;
        pending_match_skip = true;
    }
    YYRET(SKI_TOK_MATCH);
}
"case" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_CASE); }
"default" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_DEFAULT); }
"let" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_LET); }
"const" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_CONST); }
"func" { MEMBER_NAME_AFTER_DOT();
    if (func_signature_indents.empty() ||
        func_signature_indents.back() < indent_count)
        func_signature_indents.push_back(indent_count);
    YYRET(SKI_TOK_FUNC);
}
"macro" { MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_MACRO;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_MACRO);
}
 /* `postfix` is a contextual macro modifier.  The trailing context makes it a
  * keyword only directly before `macro`; otherwise it remains an ordinary
  * identifier through the generic NAME rule. */
"postfix"/[ \t]*"macro" {
    MEMBER_NAME_AFTER_DOT();
    YYRET(SKI_TOK_POSTFIX_KW);
}
"yield" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_YIELD); }
"launch"/"!" { MACRO_CALLEE_NAME(); }
"launch"/[ \t]*{TASK_KEYWORD_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_task_token(SKI_TOK_LAUNCH));
}
"launch" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"wait"/"!" { MACRO_CALLEE_OR_POSTFIX_NAME(); }
"wait" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"await"/"!" { MACRO_CALLEE_NAME(); }
"await"/[ \t]*{TASK_KEYWORD_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_task_token(SKI_TOK_AWAIT));
}
"await" {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_name_token());
}
"defer" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_DEFER); }
"include" {
    MEMBER_NAME_AFTER_DOT();
    if (statement_start_token(last_token))
        YYRET(SKI_TOK_INCLUDE);
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_for_name_token();
    YYRET(tok);
}
"return" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_RETURN); }
"break" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_BREAK); }
"continue" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_CONTINUE); }
"fail"/"!" { MACRO_CALLEE_OR_POSTFIX_NAME(); }
"fail" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"is"/"!" { MACRO_CALLEE_NAME(); }
"not"[ \t]+"in"/[^A-Za-z0-9_] {
    MEMBER_NAME_AFTER_DOT();
    if (expression_end_token(last_token))
        YYRET(SKI_TOK_NOT_IN);
    diag_scan_rewind(yytext + 3, yyleng - 3);
    yyless(3);
    yylloc.last_column = yylloc.first_column + 3;
    YYRET(contextual_name_token());
  }
"not"/[ \t]*{NOT_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_not_token());
  }
"and" {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_and_token());
  }
"or" {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_or_token());
  }
"in" {
    MEMBER_NAME_AFTER_DOT();
    note_contextual_in_name(yytext, yyleng);
    bool in_separator = contextual_in_separator;
    note_for_name_token();
    if (in_separator || !expression_end_token(last_token)) {
        int tok = make_name_token(yytext, yyleng);
        if (tok == 0)
            return 0;
        YYRET(tok);
    }
    YYRET(SKI_TOK_IN);
  }
"is"/[ \t]*"as"[^A-Za-z0-9_] {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_name_token());
  }
"is"/[ \t]*"is"[^A-Za-z0-9_] {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_name_token());
  }
"is"/[ \t]*{TYPE_PREFIX_NEXT} {
    MEMBER_NAME_AFTER_DOT();
    YYRET(contextual_is_token());
  }
"is"/[ \t]*\( {
    MEMBER_NAME_AFTER_DOT();
    if (expression_end_token(last_token) || last_token == SKI_TOK_CASE ||
        last_token == '|')
        YYRET(SKI_TOK_IS);
    YYRET(contextual_name_token());
  }
"is" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"goto" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_GOTO); }
"on"/[ \t]*"error" {
    MEMBER_NAME_AFTER_DOT();
    if (expression_end_token(last_token)) {
        pending_on_error_args = true;
        YYRET(SKI_TOK_ON);
    }
    YYRET(contextual_name_token());
  }
"on" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"error" {
    MEMBER_NAME_AFTER_DOT();
    if (last_token == SKI_TOK_ON) {
        pending_on_error_args = true;
        YYRET(SKI_TOK_ERROR);
    }
    YYRET(contextual_name_token());
  }
"recover"/"!" { MACRO_CALLEE_OR_POSTFIX_NAME(); }
"recover" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"pass"/"!" { MACRO_CALLEE_OR_POSTFIX_NAME(); }
"pass" { MEMBER_NAME_AFTER_DOT(); YYRET(contextual_name_token()); }
"package" {
    MEMBER_NAME_AFTER_DOT();
    note_contextual_declaration_name(yytext, yyleng);
    if (statement_start_token(last_token))
        YYRET(SKI_TOK_PACKAGE);
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_for_name_token();
    YYRET(tok);
}
"import" {
    MEMBER_NAME_AFTER_DOT();
    if (statement_start_token(last_token))
        YYRET(SKI_TOK_IMPORT);
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_for_name_token();
    YYRET(tok);
}
"as" {
    MEMBER_NAME_AFTER_DOT();
    if (expression_end_token(last_token))
        YYRET(SKI_TOK_AS);
    YYRET(contextual_name_token());
  }
"null" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_NULLVAL); }
"true" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_TRUE); }
"false" { MEMBER_NAME_AFTER_DOT(); YYRET(SKI_TOK_FALSE); }

    /* Ordinary builtins, including list/dict, are prelude values. */
"int" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_int; YYRET(SKI_TOK_BUILTIN); }
"float" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_float; YYRET(SKI_TOK_BUILTIN); }
"bool" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_bool; YYRET(SKI_TOK_BUILTIN); }
"str" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_str; YYRET(SKI_TOK_BUILTIN); }
"char" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_char; YYRET(SKI_TOK_BUILTIN); }
"byte" { MEMBER_NAME_AFTER_DOT(); yylval.fn = B_byte; YYRET(SKI_TOK_BUILTIN); }
    /* Type introspection names are prelude values in std.type, not keywords. */

<INITIAL>{ASCII_NAME}[ \t]*":" {
    int name_len = yyleng;
    if (name_len > 0 && yytext[name_len - 1] == ':')
        --name_len;
    while (name_len > 0 &&
           (yytext[name_len - 1] == ' ' || yytext[name_len - 1] == '\t'))
        --name_len;
    if (!label_allowed(yytext, name_len)) {
        diag_scan_rewind(yytext, yyleng);
        yyless(0);
        BEGIN(LABEL_RESCAN);
        int tok = yylex();
        BEGIN(INITIAL);
        return tok;
    }
    int tok = make_name_token(yytext, name_len);
    if (tok == 0)
        return 0;
    YYRET(SKI_TOK_LABEL);
}

<INITIAL>{UNICODE_NAME}[ \t]*":" {
    int name_len = yyleng;
    if (name_len > 0 && yytext[name_len - 1] == ':')
        --name_len;
    while (name_len > 0 &&
           (yytext[name_len - 1] == ' ' || yytext[name_len - 1] == '\t'))
        --name_len;
    if (!label_allowed(yytext, name_len)) {
        diag_scan_rewind(yytext, yyleng);
        yyless(0);
        BEGIN(LABEL_RESCAN);
        int tok = yylex();
        BEGIN(INITIAL);
        return tok;
    }
    int tok = make_name_token(yytext, name_len);
    if (tok == 0)
        return 0;
    YYRET(SKI_TOK_LABEL);
}

"type" {
    MEMBER_NAME_AFTER_DOT();
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_for_name_token();
    YYRET(tok);
}
"proto" {
    MEMBER_NAME_AFTER_DOT();
    if (last_token != '.') {
        pending_decl_kind = SKI_TOK_PROTOCOL;
        pending_decl_skip = true;
    }
    YYRET(SKI_TOK_PROTOCOL);
}
 /* A dotted macro path ending in `!` can be a canonical postfix macro callee,
  * for example `expr std.error.catch!(e) { ... }`.  Consume the `!` with the
  * path, then push it back so the ordinary MACRO_BANG rule still emits it. */
{DOTTED_ASCII_NAME}"!" {
    const char *dot = std::strchr(yytext, '.');
    const int first_len = (int)(dot - yytext);
    if (expression_end_token(last_token)) {
        const std::string path(yytext, (size_t)yyleng - 1);
        if (macro_name_is_postfix(path.c_str())) {
            yylval.str = dup_lex_text(path.c_str(), path.size());
            if (!yylval.str)
                return 0;
            diag_scan_rewind(yytext + path.size(), 1);
            yyless((int)(yyleng - 1));
            yylloc.last_column = yylloc.first_column + (int)path.size();
            YYRET(SKI_TOK_POSTFIX_MACRO_NAME);
        }
    }
    diag_scan_rewind(yytext + first_len, yyleng - first_len);
    yyless(first_len);
    yylloc.last_column = yylloc.first_column + first_len;
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_contextual_declaration_name(yytext, yyleng);
    note_contextual_in_name(yytext, yyleng);
    note_for_name_token();
    YYRET(tok);
}

{DOTTED_UNICODE_NAME}"!" {
    const char *dot = std::strchr(yytext, '.');
    const int first_len = (int)(dot - yytext);
    if (expression_end_token(last_token)) {
        const std::string path(yytext, (size_t)yyleng - 1);
        if (macro_name_is_postfix(path.c_str())) {
            yylval.str = dup_lex_text(path.c_str(), path.size());
            if (!yylval.str)
                return 0;
            diag_scan_rewind(yytext + path.size(), 1);
            yyless((int)(yyleng - 1));
            yylloc.last_column = yylloc.first_column + (int)path.size();
            YYRET(SKI_TOK_POSTFIX_MACRO_NAME);
        }
    }
    diag_scan_rewind(yytext + first_len, yyleng - first_len);
    yyless(first_len);
    yylloc.last_column = yylloc.first_column + first_len;
    unicode_ident::scan_result scanned =
        unicode_ident::scan_identifier(yytext, (size_t)yyleng);
    if (!scanned.valid)
        return 0;
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_contextual_declaration_name(yytext, yyleng);
    note_contextual_in_name(yytext, yyleng);
    note_for_name_token();
    YYRET(tok);
}

 /* A macro name immediately followed by `!` in an expression-end position is
  * a postfix-callee token.  This covers user macros and built-in bare aliases;
  * the parser/expander then diagnoses prefix macros used postfix instead of
  * leaving a generic syntax error. */
{ASCII_NAME}/"!" {
    int tok = contextual_name_token();
    if (tok == 0)
        return 0;
    if (tok == SKI_TOK_NAME && yylval.str &&
        expression_end_token(last_token) &&
        macro_name_is_defined(yylval.str))
        YYRET(SKI_TOK_POSTFIX_MACRO_NAME);
    YYRET(tok);
}

{ASCII_NAME} {
    int tok = make_name_token(yytext, yyleng);
    if (tok == 0)
        return 0;
    note_contextual_declaration_name(yytext, yyleng);
    note_contextual_in_name(yytext, yyleng);
    note_for_name_token();
    YYRET(tok);
}

{UNICODE_NAME}/"!" {
    unicode_ident::scan_result scanned =
        unicode_ident::scan_identifier(yytext, (size_t)yyleng);
    if (!scanned.valid)
        return 0;
    int tok = contextual_name_token();
    if (tok == 0)
        return 0;
    if (tok == SKI_TOK_NAME && yylval.str &&
        expression_end_token(last_token) &&
        macro_name_is_defined(yylval.str))
        YYRET(SKI_TOK_POSTFIX_MACRO_NAME);
    YYRET(tok);
}

{UNICODE_NAME} {
    unicode_ident::scan_result scanned =
        unicode_ident::scan_identifier(yytext, (size_t)yyleng);

    if (scanned.valid) {
        int tok = make_name_token(yytext, yyleng);
        if (tok == 0)
            return 0;
        note_for_name_token();
        YYRET(tok);
    }

    if (scanned.valid_bytes > 0) {
        int keep = (int)scanned.valid_bytes;
        diag_scan_rewind(yytext + keep, yyleng - keep);
        yyless(keep);
        int tok = make_name_token(yytext, keep);
        if (tok == 0)
            return 0;
        note_for_name_token();
        YYRET(tok);
    }

    if (scanned.bad_codepoint != 0)
        diag_report_lexical(g_token_line, g_token_column,
                            "identifier cannot start with U+%04X",
                            (unsigned int)scanned.bad_codepoint);
    else
        diag_report_lexical(g_token_line, g_token_column,
                            "invalid UTF-8 byte 0x%02x in identifier; "
                            "source must be UTF-8 or use --encoding <name>",
                            (unsigned char)yytext[scanned.bad_offset]);

    int bad = (int)scanned.bad_length;
    diag_scan_rewind(yytext + bad, yyleng - bad);
    yyless(bad);
}

0[xX]{HEX_DIGITS} { YYRET(lex_prefixed_integer(yytext, yyleng, 16, "hexadecimal")); }
0[bB]{BIN_DIGITS} { YYRET(lex_prefixed_integer(yytext, yyleng, 2, "binary")); }
0[oO]{OCT_DIGITS} { YYRET(lex_prefixed_integer(yytext, yyleng, 8, "octal")); }

0[xX][0-9A-Za-z_]* {
    diag_report_lexical(g_token_line, g_token_column,
                        "invalid hexadecimal integer literal");
    yylval.i = 0;
    YYRET(SKI_TOK_INT);
}
0[bB][0-9A-Za-z_]* {
    diag_report_lexical(g_token_line, g_token_column,
                        "invalid binary integer literal");
    yylval.i = 0;
    YYRET(SKI_TOK_INT);
}
0[oO][0-9A-Za-z_]* {
    diag_report_lexical(g_token_line, g_token_column,
                        "invalid octal integer literal");
    yylval.i = 0;
    YYRET(SKI_TOK_INT);
}

{DIGITS}".." { yyless((int)(yyleng - 2)); YYRET(lex_decimal_integer(yytext, yyleng)); }
{DIGITS} { YYRET(lex_decimal_integer(yytext, yyleng)); }

({DIGITS}"."({DIGITS})?|"."{DIGITS})({EXP})? { YYRET(lex_float(yytext, yyleng)); }
{DIGITS}{EXP} { YYRET(lex_float(yytext, yyleng)); }

[0-9][0-9A-Za-z_]* {
    diag_report_lexical(g_token_line, g_token_column,
                        "invalid numeric literal");
    yylval.i = 0;
    YYRET(SKI_TOK_INT);
}

"." { YYRET('.'); }

"/*" { BEGIN(BLOCK_COMMENT); }

<BLOCK_COMMENT>{
    "*/" { BEGIN(INITIAL); }
    [^*\r\n]+ {}
    \r?\n {}
    \r {}
    "*" {}
    <<EOF>> {
        diag_report_lexical(g_token_line, g_token_column,
                            "unterminated block comment");
        BEGIN(INITIAL);
        yyterminate();
    }
}

"//".*
[ \t\r] {}

r\" {
    string_start_line = g_token_line;
    string_start_column = g_token_column;
    string_buffer.clear();
    BEGIN(RAWSTRING);
}

<RAWSTRING>{
    \n {
        diag_report_lexical(string_start_line, string_start_column,
                            "unterminated raw string literal");
        string_buffer.clear();
        BEGIN(INITIAL);
        YYRET(SKI_TOK_EOL);
    }
    <<EOF>> {
        diag_report_lexical(string_start_line, string_start_column,
                            "unterminated raw string literal at end of input");
        string_buffer.clear();
        BEGIN(INITIAL);
        yyterminate();
    }
    \"\" { string_buffer += '"'; }
    \" {
        BEGIN(INITIAL);
        size_t len = string_buffer.size();
        yylval.str = (char *)std::malloc(len + 1);
        if (!yylval.str) {
            yyerror("out of space");
            return 0;
        }
        std::memcpy(yylval.str, string_buffer.c_str(), len);
        yylval.str[len] = '\0';
        YYRET(SKI_TOK_XSTRING);
    }
    [^\"\n]+ { string_buffer += yytext; }
}

\" {
    string_start_line = g_token_line;
    string_start_column = g_token_column;
    string_buffer.clear();
    BEGIN(STRING);
}

<STRING>{
    \n {
        diag_report_lexical(string_start_line, string_start_column,
                            "unterminated string literal");
        string_buffer.clear();
        BEGIN(INITIAL);
        YYRET(SKI_TOK_EOL);
    }
    <<EOF>> {
        diag_report_lexical(string_start_line, string_start_column,
                            "unterminated string literal at end of input");
        string_buffer.clear();
        BEGIN(INITIAL);
        yyterminate();
    }
    ([^\\\"\n]|\\.)+ {
        append_unescaped(yytext, (int)yyleng);
    }
    \" {
        BEGIN(INITIAL);
        size_t len = string_buffer.size();
        yylval.str = (char *)std::malloc(len + 1);
        if (!yylval.str) {
            yyerror("out of space");
            return 0;
        }
        std::memcpy(yylval.str, string_buffer.c_str(), len);
        yylval.str[len] = '\0';
        YYRET(SKI_TOK_XSTRING);
    }
    . {
        append_unescaped(yytext, (int)yyleng);
    }
}

"b'" {
    char_start_line = g_token_line;
    char_start_column = g_token_column;
    char_buffer.clear();
    char_literal_is_byte = true;
    BEGIN(CHARLIT);
}

"'" {
    char_start_line = g_token_line;
    char_start_column = g_token_column;
    char_buffer.clear();
    char_literal_is_byte = false;
    BEGIN(CHARLIT);
}

<CHARLIT>{
    \n {
        diag_report_lexical(char_start_line, char_start_column,
                            char_literal_is_byte
                                ? "unterminated byte literal"
                                : "unterminated character literal");
        char_buffer.clear();
        char_literal_is_byte = false;
        BEGIN(INITIAL);
        YYRET(SKI_TOK_EOL);
    }
    <<EOF>> {
        diag_report_lexical(char_start_line, char_start_column,
                            char_literal_is_byte
                                ? "unterminated byte literal at end of input"
                                : "unterminated character literal at end of input");
        char_buffer.clear();
        char_literal_is_byte = false;
        BEGIN(INITIAL);
        yyterminate();
    }
    ([^\\'\n]|\\.)+ {
        char_buffer += yytext;
    }
    ' {
        BEGIN(INITIAL);
        unsigned int codepoint = 0;
        std::string error;
        bool ok = char_literal_is_byte
                      ? parse_byte_literal(char_buffer, codepoint, error)
                      : parse_char_literal(char_buffer, codepoint, error);
        if (!ok) {
            diag_report_lexical(char_start_line, char_start_column, "%s",
                                error.c_str());
            yylval.i = 0;
        } else {
            yylval.i = (long long)codepoint;
        }
        int tok = char_literal_is_byte ? SKI_TOK_BYTE_CHAR : SKI_TOK_CHAR;
        char_buffer.clear();
        char_literal_is_byte = false;
        YYRET(tok);
    }
    . {
        char_buffer += yytext;
    }
}

\n {
    line_has_token = false;
    bool after_control_body = pending_body == pending_body_state::ControlBodyEnd &&
                              !g_show_prompt && indent_count == 0;
    bool body_brace_expected = pending_body == pending_body_state::Header ||
                               pending_body == pending_body_state::Else;
    if (after_control_body)
        pending_body = pending_body_state::None;
    if (indent_count == 0) {
        reset_for_header_state();
        /* A newline after a control body is swallowed only when the next line
         * starts with `else`; otherwise it stays the statement separator.  The
         * lookahead reads the next line but does not scan a token, so nested
         * parses cannot steal a queued token. */
        if (after_control_body) {
            if (!next_source_line_starts_else())
                YYRET(SKI_TOK_EOL);
            /* Otherwise swallow: `else` continues the control statement. */
        } else {
            /*
             * In a script a top-level `do` may still be waiting for its `while`
             * tail, so swallow the newline to preserve the same-line diagnostic.
             * In interactive mode `do {}` is complete at EOL: emit the newline
             * so the block expression is evaluated instead of waiting for a
             * token that will never arrive.
             */
            /* Keep a newline after a complete header available to the body `{`
             * so C-style brace placement stays unambiguous. */
            if (!g_show_prompt && (do_stack.empty() || do_stack.back() != 0) &&
                (body_brace_expected || !header_stack.empty() ||
                 declaration_header || extern_header ||
                 !func_signature_indents.empty() || pending_decl_kind != 0))
                ; /* swallowed: the body brace is scanned next */
            else if (g_show_prompt || do_stack.empty() || do_stack.back() != 0)
                YYRET(SKI_TOK_EOL);
        }
    }
}

. {
    unsigned char c = (unsigned char)yytext[0];
    if (c < 0x80) {
        if (std::isprint(c))
            diag_report_lexical(g_token_line, g_token_column,
                                "unexpected character '%c' (0x%02x)", c, c);
        else
            diag_report_lexical(g_token_line, g_token_column,
                                "unexpected byte 0x%02x", c);
    } else {
        diag_report_lexical(g_token_line, g_token_column,
                            "invalid UTF-8 byte 0x%02x; source must be "
                            "UTF-8 or use --encoding <name>", c);
    }
}

<<EOF>> {
    /* A final statement may omit the trailing newline.  Only a token that
     * needs a terminator gets an implicit EOL: a bare final expression is
     * already accepted at end of input. */
    if (last_token == ';' || last_token == '}' ||
        last_token == SKI_TOK_EMPTY_BLOCK_CLOSE)
        YYRET(SKI_TOK_EOL);
    yyterminate();
}

%%

static void reset_scanner_common() {
    BEGIN(INITIAL);
    string_buffer.clear();
    clear_func_locations();
    input_line.clear();
    input_pos = 0;
    input_line_is_view = false;
    input_line_view = NULL;
    input_line_view_size = 0;
    last_token = 0;
    prev_token = 0;
    last_token_end_column = 0;
    last_token_line = 0;
    prev_token_line = 0;
    generic_angle_depth = 0;
    last_name_text.clear();
    lexer_generic_decl_names.clear();
    declaration_header = false;
    extern_header = false;
    line_has_token = false;
    pending_body = pending_body_state::None;
    header_paren_depth = 0;
    pending_input_line_valid = false;
    pending_input_line.clear();
    func_signature_indents.clear();
    header_stack.clear();
    pending_header_kind = 0;
    pending_header_indent = 0;
    pending_header_skip = false;
    c_for_pending = false;
    c_for_indent = 0;
    pending_for_skip = false;
    pending_for_paren = false;
    pending_do_while_skip = false;
    pending_do_while_paren = false;
    pending_match_skip = false;
    pending_match_paren = false;
    pending_match_indent = 0;
    pending_decl_kind = 0;
    pending_decl_skip = false;
    macro_arg_depth = 0;
    do_stack.clear();
    brace_stack.clear();
    pending_block_expr = block_expr_kind::None;
    just_closed_macro_call_args = false;
    pending_on_error_args = false;
    on_error_args_open = false;
    just_closed_on_error_args = false;
    reset_for_header_state();
    for_body_indent = 0;
    lambda_brace_pending = false;
}

void reset_scanner_state(std::FILE *in) {
    reset_scanner_common();
    input_memory = NULL;
    input_memory_size = 0;
    input_memory_pos = 0;
    std::clearerr(in);
    yyrestart(in);
}

void reset_scanner_state_memory(const char *data, size_t size) {
    reset_scanner_common();
    input_memory = data;
    input_memory_size = size;
    input_memory_pos = 0;
    /* Flush flex's private buffer; YY_INPUT does not read from yyin here. */
    yyrestart(NULL);
}

struct scanner_checkpoint {
    std::FILE *in;
    std::unordered_set<std::string> generic_decl_names;
    const char *memory;
    size_t memory_size;
    size_t memory_pos;
    std::string input;
    bool input_is_view;
    const char *input_view;
    size_t input_view_size;
    size_t position;
    int line;
    lexer_state_snapshot state;
};

scanner_checkpoint *scanner_checkpoint_save() {
    scanner_checkpoint *checkpoint = new scanner_checkpoint;
    checkpoint->in = yyin;
    checkpoint->generic_decl_names = lexer_generic_decl_names;
    checkpoint->memory = input_memory;
    checkpoint->memory_size = input_memory_size;
    checkpoint->memory_pos = input_memory_pos;
    checkpoint->input = input_line;
    checkpoint->input_is_view = input_line_is_view;
    checkpoint->input_view = input_line_view;
    checkpoint->input_view_size = input_line_view_size;
    checkpoint->position = input_pos;
    checkpoint->line = yylineno;
    checkpoint->state = capture_lexer_state();
    return checkpoint;
}

void scanner_checkpoint_restore(scanner_checkpoint *checkpoint) {
    if (!checkpoint)
        return;
    if (checkpoint->memory)
        reset_scanner_state_memory(checkpoint->memory,
                                   checkpoint->memory_size);
    else
        reset_scanner_state(checkpoint->in);
    lexer_generic_decl_names = checkpoint->generic_decl_names;
    input_line = checkpoint->input;
    input_pos = checkpoint->position;
    input_line_is_view = checkpoint->input_is_view;
    input_line_view = checkpoint->input_view;
    input_line_view_size = checkpoint->input_view_size;
    if (checkpoint->memory)
        input_memory_pos = checkpoint->memory_pos;
    yylineno = checkpoint->line;
    restore_lexer_state(checkpoint->state);
    delete checkpoint;
}
