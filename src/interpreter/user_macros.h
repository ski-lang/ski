#ifndef SKI_USER_MACROS_H
#define SKI_USER_MACROS_H

#include "ast.h"

#include <string>
#include <vector>

namespace ski {
namespace typecheck {
struct TypeNode;
}
}

/* False for syntax-only tools (for example formatter validation) that must
 * not resolve or load imported packages. */
extern SKI_THREAD_LOCAL bool g_resolve_imported_macros;

/* Names written as `#name` in a template body are encoded as ordinary NAME
 * tokens with this non-lexable prefix.  This lets every existing grammar slot
 * that accepts an identifier accept a placeholder without duplicating rules. */
#define USER_MACRO_PARAM_PREFIX "\001macroparam:"
/* `#name...` in an argument list is lexed separately so expansion can splice
 * a whole expression sequence rather than produce one invalid expression. */
#define USER_MACRO_EXPAND_PREFIX "\001macroexpand:"
/* `#N` in a macro call's trailing block is encoded as an ordinary NAME token
 * with this prefix so existing grammar slots accept it without new rules.
 * It is resolved positionally against that call's arguments, never by name. */
#define USER_MACRO_ARG_PREFIX "\001macroarg:"
/* `#a ## suffix` is encoded as a NAME with this prefix so existing name slots
 * accept it.  The payload is `<left><SEP><right>`, where a right operand that
 * is itself an ident fragment carries USER_MACRO_PARAM_PREFIX. */
#define USER_MACRO_PASTE_PREFIX "\001macropaste:"
#define USER_MACRO_PASTE_SEP "\001"
/* `#(n)` is encoded as a NAME with this prefix; expansion turns it into a
 * string literal containing the call-site spelling of an `ident` fragment. */
#define USER_MACRO_STRINGIFY_PREFIX "\001macrostringify:"

enum class user_macro_param_kind {
    expr,
    ident,
    expr_list,
    block,
    type,
};

struct user_macro_param {
    user_macro_param_kind kind;
    std::string name;
    /* Call-site constraints inside `[...]`, interpreted by `kind`:
     *   ident: allowed identifier spellings
     *   expr:  expression forms such as `lvalue`, `const`, `literal`
     * Checked when the fragment is bound, before expansion. */
    std::vector<std::string> constraints;
    /* Type-fragment constraints, parsed with the ordinary type grammar and
     * matched structurally (comma-separated entries are alternatives). */
    std::vector<const ski::typecheck::TypeNode *> type_constraints;
    int line = 0;
    int column = 0;
};

struct user_macro_template {
    std::string name;
    std::string source;
    std::vector<user_macro_param> params;
    struct ast *body = NULL;
    int line = 0;
    int column = 0;
    /* A postfix macro is called after an expression.  Its template may bind
     * that expression with the implicit `#recv` fragment. */
    bool postfix = false;
};

void user_macros_reset();
/* Reinstalls the built-in `std.log.log!` / `std.log.log_to!` templates.
 * Called by reset so every parse starts with the logging macros available. */
void user_macros_install_builtin_log();
void user_macros_push();
void user_macros_pop();
void user_macros_set_template_mode(bool enabled);
bool user_macros_template_mode();
void user_macros_set_defer_block_calls(bool enabled);
bool user_macro_arg_placeholder(const char *name, std::string *digits);
bool user_macros_in_placeholder_context();
bool user_macro_callee_is_defined(struct ast *callee);
/* First declared fragment kind of the macro named by `callee`. */
bool user_macro_first_param_kind(struct ast *callee, int &kind);
/* All declared fragment kinds of the macro named by `callee`. */
bool user_macro_param_kinds(struct ast *callee, std::vector<int> &kinds);
/* True when `name` resolves to a user-defined macro, regardless of whether it
 * was declared as prefix-only or postfix. */
bool user_macro_is_defined(const char *name);
/* True when `name` resolves to a macro declared with `postfix macro`. */
bool user_macro_is_postfix(const char *name);
/* True when `name` resolves to any macro visible by default: a user macro or
 * a built-in macro path / default bare alias. */
bool macro_name_is_defined(const char *name);
/* True when `name` resolves to a postfix-capable macro, including built-in
 * postfix aliases such as `catch!`. */
bool macro_name_is_postfix(const char *name);

/* Cross-package macro exports.  The export key is the canonical source path
 * of the package being parsed; it is set only for the nested parse that reads
 * exported templates, never for ordinary evaluation. */
void user_macros_set_export_key(const char *key);
std::string user_macros_export_key();
void user_macros_clear_exports();
bool user_macros_has_exports(const char *key);
bool user_macro_import_exported(const char *key, const char *name,
                                const char *alias, int line, int column);

/* Implemented by the parser, which owns the parameter list of the macro
 * declaration currently being parsed.  The lexer uses it to distinguish a
 * block fragment statement from an ordinary placeholder expression. */
bool macro_param_is_block(const char *name);

bool user_macro_define(const char *name,
                       const std::vector<user_macro_param> &params,
                       struct ast *body, int line, int column,
                       bool postfix = false);

/* Read-only view of user macros visible on the current thread, for check-only
 * tools such as LSP completion and hover. */
struct user_macro_info {
    std::string name;
    std::string signature;
    std::string source;
    int line = 0;
    int column = 0;
    bool imported = false;
};

std::vector<user_macro_info> user_macros_snapshot();

struct ast *expand_macro(struct ast *callee, struct ast *args,
                         struct ast *block, int line, int column,
                         bool generator);
/* `receiver` is the expression on the left of a postfix macro call.  It is
 * bound to `#recv` in the macro template and is not an ordinary argument. */
struct ast *expand_postfix_macro(struct ast *receiver, struct ast *callee,
                                 struct ast *args, struct ast *block,
                                 int line, int column, bool generator);
struct ast *expand_deferred_macro(struct ast *call);

#endif
