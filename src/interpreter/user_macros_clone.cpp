#include "user_macros_internal.h"

#include "diagnostics.h"
#include "unicode.h"

#include <cstring>

namespace ski {
namespace user_macros_internal {

char *copy_string(const char *text) {
    if (!text)
        return NULL;
    const std::size_t len = std::strlen(text) + 1;
    char *copy = (char *)std::malloc(len);
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    std::memcpy(copy, text, len);
    return copy;
}

template <typename T>
static T *copy_node(const T *source) {
    T *copy = (T *)ast_node_alloc(sizeof(T));
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    std::memcpy(copy, source, sizeof(T));
    return copy;
}

struct ast *clone_node(const struct ast *node, expansion_state &state,
                       clone_context context);

expansion_state fragment_state_for(const expansion_state &state,
                                   bool block_clone) {
    expansion_state fragment = state;
    fragment.expansion_id = 0;
    fragment.declared.clear();
    /* Fragment values always come from the call site, even when cloned while
     * substituting a placeholder in the template body. */
    fragment.template_body = false;
    fragment.block_clone = block_clone;
    return fragment;
}


struct ast *substitute_positional_arg(const positional_arg &arg,
                                      std::size_t index,
                                      expansion_state &state,
                                      clone_context context, int line,
                                      int column) {
    if (!arg.value)
        return NULL;
    mark_used(state, arg.name);
    if (arg.value->kind == user_macro_param_kind::ident) {
        if (context == clone_context::stmt) {
            report_at_numbered(line, column, "macro argument #", index + 1,
                               " cannot be used as a statement");
            state.failed = true;
            return newref(copy_string(arg.value->ident.c_str()));
        }
        struct ast *result = newref(copy_string(arg.value->ident.c_str()));
        result->line = line;
        result->column = column;
        return result;
    }
    if (arg.value->kind == user_macro_param_kind::expr ||
        arg.value->kind == user_macro_param_kind::expr_list) {
        if (context == clone_context::name || context == clone_context::stmt) {
            report_at_numbered(line, column, "macro argument #", index + 1,
                               " cannot be used as a name");
            state.failed = true;
            return newref(copy_string(""));
        }
        struct ast *source = arg.value->kind == user_macro_param_kind::expr
                                 ? arg.value->expr
                                 : arg.value->exprs[arg.list_index];
        expansion_state fragment = fragment_state_for(state);
        return clone_node(source, fragment, clone_context::expr);
    }
    report_at_numbered(line, column, "macro argument #", index + 1,
                       " cannot be used as a value");
    state.failed = true;
    return newref(copy_string(""));
}

std::string resolve_placeholder_or_name(const char *name, expansion_state &state,
                                        clone_context context, int line,
                                        int column,
                                        std::string *resolved_source = nullptr) {
    std::string param_name;
    std::string arg_text;
    if (macro_arg_index_of(name, &arg_text)) {
        if (state.preserve_arg_placeholders)
            return arg_text;
        if (!state.block_clone) {
            report_at_arg_text(line, column, "macro argument placeholder #",
                               arg_text, " is only valid in a macro block");
            state.failed = true;
            return arg_text;
        }
        std::size_t index = 0;
        if (!parse_macro_arg_index(arg_text, &index)) {
            report_at_arg_text(line, column,
                               "invalid macro argument placeholder #", arg_text,
                               "");
            state.failed = true;
            return arg_text;
        }
        const positional_arg *arg = find_positional_arg(state, index, line,
                                                        column);
        if (!arg)
            return arg_text;
        mark_used(state, arg->name);
        if (arg->value->kind == user_macro_param_kind::ident)
            return arg->value->ident;
        report_at_numbered(line, column, "macro argument #", index + 1,
                           " cannot be used as a name");
        state.failed = true;
        return arg_text;
    }
    std::string stringified;
    if (stringify_placeholder_of(name, &stringified)) {
        report_at(line, column,
                  "macro stringify cannot be used as a type or name",
                  stringified.c_str());
        state.failed = true;
        return stringified;
    }
    std::string paste_left;
    std::string paste_right;
    if (paste_placeholder_of(name, &paste_left, &paste_right)) {
        if (state.block_clone || state.preserve_arg_placeholders) {
            report_at(line, column,
                      "identifier paste is not valid in a macro block; use #N");
            state.failed = true;
            return paste_left;
        }
        std::string pasted;
        if (!resolve_paste_name(name, state, line, column, &pasted))
            return paste_left;
        return pasted;
    }
    if ((state.block_clone || state.preserve_arg_placeholders) &&
        placeholder_of(name, &param_name)) {
        report_at_arg_text(line, column, "named macro placeholder #",
                           param_name,
                           " is not valid in a macro block; use #N");
        state.failed = true;
        return param_name;
    }
    if (placeholder_of(name, &param_name)) {
        const param_value *found = find_fragment(state, param_name);
        if (!found) {
            report_at(line, column, "unknown macro placeholder",
                      param_name.c_str());
            state.failed = true;
            return param_name;
        }
        const param_value &value = *found;
        mark_used(state, param_name);
        if (value.kind == user_macro_param_kind::ident)
            return value.ident;
        if (value.kind == user_macro_param_kind::type &&
            (context == clone_context::name ||
             context == clone_context::member_base)) {
            if (state.validate_only)
                return param_name;
            if (value.type && value.type->kind == TYPE_NAMED &&
                value.type->name) {
                if (resolved_source && value.type->source)
                    *resolved_source = value.type->source;
                return value.type->name;
            }
        }
        if (context == clone_context::name ||
            context == clone_context::stmt ||
            context == clone_context::member_base) {
            report_at(line, column, "macro fragment cannot be used here",
                      param_name.c_str());
            state.failed = true;
            return param_name;
        }
        return name ? name : "";
    }
    if (state.expansion_id > 0 &&
        state.declared.contains(name ? name : ""))
        return hygienic_name(state.expansion_id, name);
    return name ? name : "";
}

/* True when `node` is a macro template's `#join(values, ',')` argument
 * splice.  The parser represents `#join` as a placeholder call. */
static bool is_join_call(const struct ast *node) {
    if (!node || node->nodetype != 'C')
        return false;
    const struct ufncall *call = (const struct ufncall *)node;
    if (!call->callee || call->callee->nodetype != 'N')
        return false;
    const char *name = ((const struct symref *)call->callee)->name;
    return name &&
           std::strcmp(name, USER_MACRO_PARAM_PREFIX "join") == 0;
}

static struct ast *make_join_arg_chain(const std::vector<struct ast *> &items) {
    struct ast *head = NULL;
    struct ast **tail = &head;
    for (struct ast *item : items) {
        if (!item)
            continue;
        *tail = newast('L', item, NULL);
        tail = &(*tail)->r;
    }
    return head;
}

/* Build a parser-shaped statement sequence: the last statement is a direct
 * child rather than a trailing empty 'L', so a block's final expression
 * value is preserved. */
static struct ast *make_statement_chain(const std::vector<struct ast *> &items) {
    struct ast *head = NULL;
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        if (!*it)
            continue;
        head = head ? newast('L', *it, head) : *it;
    }
    return head;
}

static void collect_bare_args(const struct ast *node,
                             std::vector<const struct ast *> &out) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        collect_bare_args(node->l, out);
        collect_bare_args(node->r, out);
        return;
    }
    out.push_back(node);
}

static void append_fragment_exprs(const param_value &value,
                                  expansion_state &state,
                                  clone_context item_context,
                                  std::vector<struct ast *> &out) {
    expansion_state fragment = fragment_state_for(state);
    for (struct ast *item : value.exprs) {
        if (!item)
            continue;
        struct ast *copy = clone_node(item, fragment, item_context);
        if (copy)
            out.push_back(copy);
        if (fragment.failed) {
            state.failed = true;
            break;
        }
    }
}

static void append_list_literal_elements(const struct ast *list,
                                         expansion_state &item_state,
                                         expansion_state &state,
                                         clone_context item_context,
                                         std::vector<struct ast *> &out) {
    if (!list || list->nodetype != 'l')
        return;
    for (const struct list_node *item = (const struct list_node *)list;
         item; item = (const struct list_node *)item->next) {
        if (!item->value)
            continue;
        struct ast *copy = clone_node(item->value, item_state,
                                      item_context);
        if (copy)
            out.push_back(copy);
        if (item_state.failed) {
            state.failed = true;
            break;
        }
    }
}

static void append_spread_expression(struct ast *expression,
                                     std::vector<struct ast *> &out) {
    if (!expression)
        return;
    out.push_back(newspread(expression));
}

static void expand_join_target(const struct ast *target,
                               expansion_state &state,
                               clone_context item_context,
                               bool runtime_spread,
                               std::vector<struct ast *> &out) {
    if (!target)
        return;
    /* A literal list in the template or in a bound expression is flattened
     * statically so each element becomes its own item. */
    if (target->nodetype == 'l') {
        append_list_literal_elements(target, state, state, item_context, out);
        return;
    }
    if (target->nodetype == 'N') {
        const char *raw = ((const struct symref *)target)->name;
        std::string param_name;
        const bool expand_form = expand_placeholder_of(raw, &param_name);
        const bool named_form = !expand_form &&
                                placeholder_of(raw, &param_name);
        const char *fragment_name = NULL;
        if (expand_form || named_form)
            fragment_name = param_name.c_str();
        else if (raw && *raw)
            fragment_name = raw;

        if (fragment_name) {
            const param_value *found = find_fragment(state, fragment_name);
            if (found) {
                mark_used(state, fragment_name);
                if (found->kind == user_macro_param_kind::expr_list) {
                    append_fragment_exprs(*found, state, item_context, out);
                    return;
                }
                if (found->kind == user_macro_param_kind::expr) {
                    const struct ast *expression = found->expr;
                    if (expression && expression->nodetype == 'l') {
                        expansion_state fragment =
                            fragment_state_for(state);
                        append_list_literal_elements(expression, fragment,
                                                     state, item_context,
                                                     out);
                    } else {
                        expansion_state fragment =
                            fragment_state_for(state);
                        struct ast *copy = clone_node(
                            expression, fragment, item_context);
                        if (fragment.failed)
                            state.failed = true;
                        if (runtime_spread)
                            append_spread_expression(copy, out);
                        else if (copy)
                            out.push_back(copy);
                    }
                    return;
                }
                if (found->kind == user_macro_param_kind::ident) {
                    struct ast *copy = newref(
                        copy_string(found->ident.c_str()));
                    if (runtime_spread)
                        append_spread_expression(copy, out);
                    else
                        out.push_back(copy);
                    return;
                }
                if (found->kind == user_macro_param_kind::block) {
                    if (item_context != clone_context::stmt) {
                        report_at(target->line, target->column,
                                  "block fragment must be used as a statement",
                                  fragment_name);
                        state.failed = true;
                        return;
                    }
                    expansion_state fragment = fragment_state_for(state);
                    struct ast *copy = clone_node(found->block, fragment,
                                                  clone_context::stmt);
                    if (fragment.failed)
                        state.failed = true;
                    else if (copy)
                        out.push_back(copy);
                    return;
                }
                report_at(target->line, target->column,
                          "#join target must be an expression or "
                          "expr... fragment");
                state.failed = true;
                return;
            }
            if (expand_form || named_form) {
                report_at(target->line, target->column,
                          "unknown macro placeholder",
                          fragment_name);
                state.failed = true;
                return;
            }
        }
        /* An ordinary expression (for example a runtime list variable) is
         * expanded with the language's call-site spread at runtime in an
         * argument list, or emitted as one expression/item elsewhere. */
        struct ast *copy =
            clone_node(target, state, item_context);
        if (runtime_spread)
            append_spread_expression(copy, out);
        else if (copy)
            out.push_back(copy);
        return;
    }
    struct ast *copy = clone_node(target, state, item_context);
    if (runtime_spread)
        append_spread_expression(copy, out);
    else if (copy)
        out.push_back(copy);
}

static bool join_separator_literal_text(const struct ast *separator,
                                        expansion_state &state,
                                        std::string &text) {
    const struct ast *candidate = separator;
    if (!candidate)
        return false;
    if (candidate->nodetype == 'N') {
        const char *raw = ((const struct symref *)candidate)->name;
        std::string param_name;
        const char *fragment_name = NULL;
        if (expand_placeholder_of(raw, &param_name) ||
            placeholder_of(raw, &param_name))
            fragment_name = param_name.c_str();
        else if (raw && *raw)
            fragment_name = raw;
        if (fragment_name) {
            const param_value *found = find_fragment(state, fragment_name);
            if (found) {
                mark_used(state, fragment_name);
                if (found->kind == user_macro_param_kind::expr)
                    candidate = found->expr;
                else if (found->kind == user_macro_param_kind::ident) {
                    text = found->ident;
                    return true;
                }
            }
        }
    }
    if (!candidate || candidate->nodetype != 'V')
        return false;
    const struct value_t *value = ((const struct val *)candidate)->val;
    if (!value)
        return false;
    if (value->type == T_string) {
        const char *raw =
            ((const struct string_value_t *)value)->value;
        text = raw ? raw : "";
        return true;
    }
    if (value->type == T_char) {
        text.clear();
        return utf8_encode(((const struct char_value_t *)value)->value,
                           text);
    }
    return false;
}

static std::string trim_join_separator(const std::string &raw) {
    std::size_t begin = 0;
    std::size_t end = raw.size();
    while (begin < end &&
           (raw[begin] == ' ' || raw[begin] == '\t' || raw[begin] == '\r'))
        ++begin;
    while (end > begin &&
           (raw[end - 1] == ' ' || raw[end - 1] == '\t' ||
            raw[end - 1] == '\r'))
        --end;
    return raw.substr(begin, end - begin);
}

enum class join_separator_mode { invalid, comma, semicolon, binary };

static const char *const kJoinOperators[] = {
    "+",    "-",    "*",     "/",     "%",     "&",     "|",
    "^",    "<<",   ">>",    ">>>",   "**",    "&&",    "||",
    "|>",   ">",    "<",     "<>",    "!=",    "==",    ">=",
    "<=",   "=",    "+=",    "-=",    "*=",    "/=",    "%=",
    "&=",   "|=",   "^=",    "<<=",   ">>=",   ">>>=",  "**=",
};

static bool is_join_operator(const std::string &text) {
    for (const char *candidate : kJoinOperators) {
        if (text == candidate)
            return true;
    }
    return false;
}

static join_separator_mode classify_join_separator(const std::string &text) {
    if (text == ",")
        return join_separator_mode::comma;
    if (text == ";" || text == "\n")
        return join_separator_mode::semicolon;
    if (is_join_operator(text))
        return join_separator_mode::binary;
    return join_separator_mode::invalid;
}

static bool join_operator_is_right_assoc(const std::string &op) {
    return op == "**" || op == "=" || op == "+=" || op == "-=" ||
           op == "*=" || op == "/=" || op == "%=" || op == "&=" ||
           op == "|=" || op == "^=" || op == "<<=" || op == ">>=" ||
           op == ">>>=" || op == "**=";
}

static bool join_operator_is_non_assoc(const std::string &op) {
    return op == "==" || op == "!=" || op == "<>" || op == "<" ||
           op == ">" || op == "<=" || op == ">=";
}

static struct ast *make_join_binary(const std::string &op,
                                    struct ast *left, struct ast *right) {
    if (op.size() == 1) {
        const char c = op[0];
        if (c == '+' || c == '-' || c == '*' || c == '/' || c == '%' ||
            c == '&' || c == '|' || c == '^')
            return newarith(c, left, right);
    }
    if (op == "&&")
        return newast('A', left, right);
    if (op == "||")
        return newast('Q', left, right);
    if (op == "<<")
        return newarith('s', left, right);
    if (op == ">>")
        return newarith('r', left, right);
    if (op == ">>>")
        return newarith(NODE_BINARY_USHR, left, right);
    if (op == "**")
        return newcall(newbuiltin(B_pow_numeric),
                       newast('L', left, newast('L', right, NULL)));
    if (op == "|>") {
        if (right && right->nodetype == 'C') {
            struct ufncall *call = (struct ufncall *)right;
            call->args = newast('L', left, call->args);
            return right;
        }
        return newcall(right, newast('L', left, NULL));
    }
    if (op == ">")
        return newcmp(1, left, right);
    if (op == "<")
        return newcmp(2, left, right);
    if (op == "!=" || op == "<>")
        return newcmp(3, left, right);
    if (op == "==")
        return newcmp(4, left, right);
    if (op == ">=")
        return newcmp(5, left, right);
    if (op == "<=")
        return newcmp(6, left, right);
    if (op == "=")
        return newasgn(left, right);
    if (op == "+=")
        return newcompound(left, '+', right);
    if (op == "-=")
        return newcompound(left, '-', right);
    if (op == "*=")
        return newcompound(left, '*', right);
    if (op == "/=")
        return newcompound(left, '/', right);
    if (op == "%=")
        return newcompound(left, '%', right);
    if (op == "&=")
        return newcompound(left, '&', right);
    if (op == "|=")
        return newcompound(left, '|', right);
    if (op == "^=")
        return newcompound(left, '^', right);
    if (op == "<<=")
        return newcompound(left, 's', right);
    if (op == ">>=")
        return newcompound(left, 'r', right);
    if (op == ">>>=")
        return newcompound(left, 'z', right);
    if (op == "**=")
        return newcompound(left, 'P', right);
    return NULL;
}

static struct ast *fold_join_items(const struct ast *node,
                                   const std::string &separator,
                                   std::vector<struct ast *> &items,
                                   expansion_state &state) {
    if (items.empty()) {
        report_at(node->line, node->column,
                  "#join cannot combine an empty list",
                  separator.c_str());
        state.failed = true;
        return NULL;
    }
    if (items.size() == 1)
        return items[0];
    if (join_operator_is_non_assoc(separator) && items.size() > 2) {
        for (struct ast *item : items)
            treefree(item);
        report_at(node->line, node->column,
                  "#join operator is non-associative",
                  separator.c_str());
        state.failed = true;
        return NULL;
    }
    if (join_operator_is_right_assoc(separator)) {
        struct ast *result = items.back();
        for (std::size_t i = items.size() - 1; i > 0; --i)
            result = make_join_binary(separator, items[i - 1], result);
        return result;
    }
    struct ast *result = items[0];
    for (std::size_t i = 1; i < items.size(); ++i)
        result = make_join_binary(separator, result, items[i]);
    return result;
}

static bool read_join_parts(const struct ast *node,
                            expansion_state &state,
                            const struct ast *&values,
                            const struct ast *&separator) {
    const struct ufncall *call = (const struct ufncall *)node;
    std::vector<const struct ast *> args;
    collect_bare_args(call->args, args);
    if (args.size() != 2) {
        report_at(node->line, node->column,
                  "#join expects (values, separator)");
        state.failed = true;
        return false;
    }
    values = args[0];
    separator = args[1];
    return true;
}

static struct ast *clone_join_validation_fallback(const struct ast *node,
                                                  expansion_state &state,
                                                  clone_context context) {
    const struct ast *values = NULL;
    const struct ast *separator = NULL;
    if (!read_join_parts(node, state, values, separator))
        return NULL;
    std::vector<struct ast *> items;
    const clone_context item_context =
        context == clone_context::stmt ? clone_context::stmt
                                       : clone_context::expr;
    expand_join_target(values, state, item_context, false, items);
    if (state.failed) {
        for (struct ast *item : items)
            treefree(item);
        return NULL;
    }
    if (context == clone_context::stmt) {
        if (items.empty())
            return NULL;
        if (items.size() == 1)
            return items[0];
        return make_statement_chain(items);
    }
    if (items.empty())
        return newnullast();
    for (std::size_t i = 1; i < items.size(); ++i)
        treefree(items[i]);
    return items[0];
}

struct ast *clone_call_args(const struct ast *args, expansion_state &state) {
    std::vector<const struct ast *> nodes;
    collect_bare_args(args, nodes);
    std::vector<struct ast *> cloned;
    for (const struct ast *node : nodes) {
        if (!node)
            continue;
        if (is_join_call(node)) {
            const struct ast *values = NULL;
            const struct ast *separator = NULL;
            if (!read_join_parts(node, state, values, separator))
                break;
            std::string raw;
            if (!join_separator_literal_text(separator, state, raw)) {
                if (!state.validate_only) {
                    report_at(node->line, node->column,
                              "#join separator must be a literal character "
                              "or string");
                    state.failed = true;
                    break;
                }
                std::vector<struct ast *> fallback;
                expand_join_target(values, state, clone_context::expr,
                                   false, fallback);
                if (state.failed) {
                    for (struct ast *item : fallback)
                        treefree(item);
                    break;
                }
                for (struct ast *item : fallback)
                    cloned.push_back(item);
                continue;
            }
            const std::string text = trim_join_separator(raw);
            const join_separator_mode mode =
                classify_join_separator(text);
            if (mode == join_separator_mode::invalid) {
                report_at(node->line, node->column,
                          "#join separator is not valid syntax",
                          text.c_str());
                state.failed = true;
                break;
            }
            std::vector<struct ast *> items;
            expand_join_target(values, state, clone_context::expr,
                               mode == join_separator_mode::comma, items);
            if (state.failed) {
                for (struct ast *item : items)
                    treefree(item);
                break;
            }
            if (items.empty())
                continue;
            if (mode == join_separator_mode::comma) {
                for (struct ast *item : items)
                    cloned.push_back(item);
                continue;
            }
            if (items.size() == 1) {
                cloned.push_back(items[0]);
                continue;
            }
            if (mode == join_separator_mode::binary) {
                struct ast *folded =
                    fold_join_items(node, text, items, state);
                if (state.failed)
                    break;
                if (folded)
                    cloned.push_back(folded);
                continue;
            }
            for (struct ast *item : items)
                treefree(item);
            report_at(node->line, node->column,
                      "#join with ';' cannot splice multiple items into an "
                      "argument list");
            state.failed = true;
            break;
        }
        std::string param_name;
        if (is_expand_node(node, &param_name)) {
            const param_value *found = find_fragment(state, param_name);
            if (!found ||
                found->kind != user_macro_param_kind::expr_list) {
                report_at(node->line, node->column,
                          "expr... placeholder is not valid here",
                          param_name.c_str());
                state.failed = true;
                break;
            }
            mark_used(state, param_name);
            append_fragment_exprs(*found, state, clone_context::expr,
                                  cloned);
            if (state.failed)
                break;
            continue;
        }
        struct ast *copy =
            clone_node(node, state, clone_context::arg);
        if (state.failed) {
            if (copy)
                treefree(copy);
            break;
        }
        if (copy)
            cloned.push_back(copy);
    }
    if (state.failed) {
        for (struct ast *item : cloned)
            treefree(item);
        return NULL;
    }
    return make_join_arg_chain(cloned);
}

static struct ast *clone_list_literal(const struct ast *node,
                                      expansion_state &state) {
    const bool tuple = node->nodetype == NODE_TUPLE;
    std::vector<struct ast *> values;
    for (const struct list_node *item = (const struct list_node *)node;
         item; item = (const struct list_node *)item->next) {
        if (!item->value)
            continue;
        bool spliced = false;
        if (is_join_call(item->value)) {
            const struct ast *target = NULL;
            const struct ast *separator = NULL;
            if (!read_join_parts(item->value, state, target, separator))
                break;
            std::string raw;
            if (join_separator_literal_text(separator, state, raw)) {
                const std::string text = trim_join_separator(raw);
                if (classify_join_separator(text) ==
                    join_separator_mode::comma) {
                    expand_join_target(target, state,
                                       clone_context::expr, false,
                                       values);
                    spliced = true;
                    if (state.failed)
                        break;
                }
            }
        }
        if (spliced)
            continue;
        struct ast *copy =
            clone_node(item->value, state, clone_context::expr);
        if (state.failed) {
            if (copy)
                treefree(copy);
            break;
        }
        if (copy)
            values.push_back(copy);
    }
    if (state.failed) {
        for (struct ast *item : values)
            treefree(item);
        return NULL;
    }
    struct ast *head = NULL;
    for (auto it = values.rbegin(); it != values.rend(); ++it)
        head = newlist(*it, head);
    if (!head)
        head = newlist(NULL, NULL);
    if (tuple)
        head->nodetype = NODE_TUPLE;
    head->line = node->line;
    head->column = node->column;
    return head;
}

/* True when a deferred call is the template repetition form `#each`. */
bool is_each_call(const struct user_macro_call_node *call) {
    if (!call || !call->callee || call->callee->nodetype != 'N')
        return false;
    const char *callee = ((const struct symref *)call->callee)->name;
    return callee &&
           std::strcmp(callee, USER_MACRO_PARAM_PREFIX "each") == 0;
}

void flatten_each_args(const struct ast *args,
                       std::vector<const struct ast *> &out) {
    if (!args)
        return;
    if (args->nodetype == 'L') {
        const struct list_node *list = (const struct list_node *)args;
        flatten_each_args(list->value, out);
        flatten_each_args(list->next, out);
        return;
    }
    out.push_back(args);
}

/*
 * Expand `#each(x, xs) { ... }`: clone the body once per element of the
 * `expr...` fragment `xs`, with the loop variable `x` bound to that element.
 * The result is a statement/argument sequence (a chain of 'L' nodes).
 */
struct ast *expand_each_chain(const struct user_macro_call_node *call,
                              expansion_state &state,
                              clone_context context) {
    std::vector<const struct ast *> args;
    flatten_each_args(call->args, args);
    if (args.size() != 2 || args[0]->nodetype != 'N' ||
        args[1]->nodetype != 'N') {
        report_at(call->line, call->column,
                  "macro repetition expects (name, fragment)");
        state.failed = true;
        return nullptr;
    }
    const std::string loop_name =
        ((const struct symref *)args[0])->name
            ? ((const struct symref *)args[0])->name
            : "";
    const std::string sequence_name =
        ((const struct symref *)args[1])->name
            ? ((const struct symref *)args[1])->name
            : "";
    if (loop_name.empty() || sequence_name.empty() ||
        is_internal_name(loop_name.c_str()) ||
        is_internal_name(sequence_name.c_str())) {
        report_at(call->line, call->column,
                  "macro repetition expects plain names");
        state.failed = true;
        return nullptr;
    }
    if (context != clone_context::stmt && context != clone_context::arg) {
        report_at(call->line, call->column,
                  "macro repetition must be used in a statement or "
                  "argument list");
        state.failed = true;
        return nullptr;
    }
    const param_value *sequence = find_fragment(state, sequence_name);
    if (!sequence || sequence->kind != user_macro_param_kind::expr_list) {
        report_at(call->line, call->column,
                  "macro repetition expects an expr... fragment",
                  sequence_name.c_str());
        state.failed = true;
        return nullptr;
    }
    if (!call->block) {
        report_at(call->line, call->column,
                  "macro repetition requires a block");
        state.failed = true;
        return nullptr;
    }
    mark_used(state, sequence_name);
    const clone_context body_context =
        context == clone_context::stmt ? clone_context::stmt
                                       : clone_context::expr;
    struct ast *result = nullptr;
    struct ast **tail = &result;
    for (struct ast *item : sequence->exprs) {
        param_value value;
        value.kind = user_macro_param_kind::expr;
        value.expr = item;
        state.loop_scopes.push_back({});
        state.loop_scopes.back().emplace(loop_name, std::move(value));
        struct ast *copy = clone_node(call->block, state, body_context);
        state.loop_scopes.pop_back();
        if (!copy)
            return result;
        *tail = newast('L', copy, nullptr);
        tail = &(*tail)->r;
    }
    return result;
}

struct symlist *clone_symlist(const struct symlist *list,
                              expansion_state &state) {
    if (!list)
        return NULL;
    struct symlist *head = NULL;
    struct symlist *tail = NULL;
    for (const struct symlist *item = list; item; item = item->next) {
        const char *raw = item->sym && item->sym->name ? item->sym->name : "";
        std::string name = resolve_placeholder_or_name(
            raw, state, clone_context::name, 0, 0);
        struct symbol *sym = newsym(name.c_str()); /* newsym copies the name */
        struct symlist *copy =
            newsymlist(sym, substitute_type(item->type, state, 0, 0), NULL,
                       item->variadic);
        struct ast *default_value =
            (struct ast *)take_symlist_default_ast((struct symlist *)item);
        if (default_value) {
            set_symlist_default_ast(copy,
                                    clone_node(default_value, state,
                                               clone_context::expr));
            set_symlist_default_ast((struct symlist *)item, default_value);
        }
        struct ast *pattern =
            (struct ast *)symlist_pattern_ast((struct symlist *)item);
        if (pattern) {
            set_symlist_pattern_ast(copy,
                                    clone_node(pattern, state,
                                               clone_context::expr));
            set_symlist_pattern_ast((struct symlist *)item, pattern);
        }
        if (tail)
            tail->next = copy;
        else
            head = copy;
        tail = copy;
    }
    return head;
}

struct ast *clone_pair(const struct ast *node, expansion_state &state,
                       clone_context context) {
    struct ast *l = clone_node(node->l, state, context);
    struct ast *r = clone_node(node->r, state, context);
    const int op = node->nodetype;
    const bool arithmetic = op == '+' || op == '-' || op == '*' ||
                            op == '/' || op == '%';
    const bool comparison = op >= '1' && op <= '6';
    struct ast *copy = arithmetic    ? newarith(op, l, r)
                       : comparison ? newcmp(op - '0', l, r)
                                    : newast(op, l, r);
    copy->line = node->line;
    copy->column = node->column;
    return copy;
}

struct ast *clone_control(const struct control_stmt *node,
                          expansion_state &state) {
    /* Some control-shaped nodes (`M`, `!`, `~`) are originally full `ast`
     * nodes whose child is `l`; traversals may still read `r`.  Always clone
     * them as a full `ast` so the result is safe for every AST walker. */
    struct ast *copy =
        (struct ast *)ast_node_alloc(sizeof(struct ast));
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    copy->nodetype = node->nodetype;
    copy->line = node->line;
    copy->column = node->column;
    copy->l = clone_node(node->value, state, clone_context::expr);
    copy->r = NULL;
    return copy;
}

static bool clone_template_guard(const struct ast *node,
                                 expansion_state &state) {
    /* G3 boundary: a template cannot introduce declarations.  Anonymous
     * function expressions are ordinary expressions and remain allowed. */
    if (state.template_body &&
        (node->nodetype == 'Y' || node->nodetype == 'H' ||
         node->nodetype == 't' || node->nodetype == NODE_ENUM_DECL ||
         (node->nodetype == 'Z' &&
          ((const struct funcdef *)node)->name != NULL))) {
        const struct funcdef *func = node->nodetype == 'Z'
                                         ? (const struct funcdef *)node
                                         : NULL;
        if (func && func->generic_params)
            report_at(node->line, node->column,
                      "macro template cannot generate generic syntax");
        else
            report_at(node->line, node->column,
                      "macro template cannot generate declarations");
        state.failed = true;
        return false;
    }

    /* Literal generic applications are ordinary template syntax: their type
     * arguments were captured by the parser at the definition point.  Type
     * fragments may now appear inside those arguments and are substituted as
     * ordinary type positions; parser errors captured in the AST still fail. */
    if (state.template_body && node->nodetype == 'y') {
        const struct struct_lit_node *lit =
            (const struct struct_lit_node *)node;
        auto blocked = [](const char *name) {
            if (!is_internal_name(name))
                return false;
            std::string param;
            std::string arg_text;
            return !placeholder_of(name, &param) &&
                   !macro_arg_index_of(name, &arg_text);
        };
        if (blocked(lit->name)) {
            report_at(node->line, node->column,
                      "type fragment cannot be used as a value or name");
            state.failed = true;
            return false;
        }
        if (invalid_template_generic_args(lit->type_args,
                                          lit->type_args_error)) {
            report_at(node->line, node->column,
                      "macro template cannot generate generic syntax");
            state.failed = true;
            return false;
        }
    }
    if (state.template_body && node->nodetype == NODE_ENUM_LITERAL) {
        const struct enum_lit_node *lit =
            (const struct enum_lit_node *)node;
        auto blocked = [](const char *name) {
            if (!is_internal_name(name))
                return false;
            std::string param;
            std::string arg_text;
            /* A placeholder is resolved by the clone itself. */
            return !placeholder_of(name, &param) &&
                   !macro_arg_index_of(name, &arg_text);
        };
        if (blocked(lit->name) || blocked(lit->variant)) {
            report_at(node->line, node->column,
                      "type fragment cannot be used as a value or name");
            state.failed = true;
            return false;
        }
        if (invalid_template_generic_args(lit->type_args,
                                          lit->type_args_error)) {
            report_at(node->line, node->column,
                      "macro template cannot generate generic syntax");
            state.failed = true;
            return false;
        }
    }
    return true;
}

static struct ast *clone_symbol_ref(const struct ast *node,
                                    expansion_state &state,
                                    clone_context context) {
    const struct symref *ref = (const struct symref *)node;
    std::string param_name;
    if (expand_placeholder_of(ref->name, &param_name)) {
        report_at(node->line, node->column,
                  "expr... fragment must be used in an argument list",
                  param_name.c_str());
        state.failed = true;
        return newref(copy_string(param_name.c_str()));
    }
    std::string stringified;
    if (stringify_placeholder_of(ref->name, &stringified)) {
        std::string text;
        if (state.block_clone || state.preserve_arg_placeholders) {
            report_at(node->line, node->column,
                      "macro stringify is not valid in a macro block; "
                      "use #N");
            state.failed = true;
            return newref(copy_string(stringified.c_str()));
        }
        if (!resolve_stringify_ident(ref->name, state, node->line,
                                     node->column, &text))
            return newref(copy_string(stringified.c_str()));
        struct value_t *value = newstrval(text.c_str());
        if (!value) {
            yyerror("out of space");
            state.failed = true;
            return newref(copy_string(stringified.c_str()));
        }
        struct ast *result = newvalnode(value);
        result->line = node->line;
        result->column = node->column;
        return result;
    }
    std::string paste_left;
    std::string paste_right;
    if (paste_placeholder_of(ref->name, &paste_left, &paste_right)) {
        if (state.block_clone || state.preserve_arg_placeholders) {
            report_at(node->line, node->column,
                      "identifier paste is not valid in a macro block; "
                      "use #N");
            state.failed = true;
            return newref(copy_string(paste_left.c_str()));
        }
        std::string pasted;
        if (!resolve_paste_name(ref->name, state, node->line,
                                node->column, &pasted))
            return newref(copy_string(paste_left.c_str()));
        struct ast *result =
            newref(copy_string(pasted.c_str()));
        result->line = node->line;
        result->column = node->column;
        return result;
    }
    std::string arg_text;
    if (macro_arg_index_of(ref->name, &arg_text)) {
        if (state.preserve_arg_placeholders) {
            struct ast *result =
                newref(copy_string(ref->name));
            result->line = node->line;
            result->column = node->column;
            return result;
        }
        if (!state.block_clone) {
            report_at_arg_text(node->line, node->column,
                               "macro argument placeholder #", arg_text,
                               " is only valid in a macro block");
            state.failed = true;
            return newref(copy_string(arg_text.c_str()));
        }
        std::size_t index = 0;
        if (!parse_macro_arg_index(arg_text, &index)) {
            report_at_arg_text(node->line, node->column,
                               "invalid macro argument placeholder #",
                               arg_text, "");
            state.failed = true;
            return newref(copy_string(arg_text.c_str()));
        }
        const positional_arg *arg =
            find_positional_arg(state, index, node->line, node->column);
        if (!arg)
            return newref(copy_string(arg_text.c_str()));
        return substitute_positional_arg(*arg, index, state, context,
                                         node->line, node->column);
    }
    if ((state.block_clone || state.preserve_arg_placeholders) &&
        placeholder_of(ref->name, &param_name)) {
        report_at_arg_text(node->line, node->column,
                           "named macro placeholder #", param_name,
                           " is not valid in a macro block; use #N");
        state.failed = true;
        return newref(copy_string(param_name.c_str()));
    }
    if (placeholder_of(ref->name, &param_name)) {
        const param_value *found = find_fragment(state, param_name);
        if (!found) {
            report_at(node->line, node->column,
                      "unknown macro placeholder", param_name.c_str());
            state.failed = true;
            return newref(copy_string(param_name.c_str()));
        }
        const param_value &value = *found;
        mark_used(state, param_name);
        switch (value.kind) {
            case user_macro_param_kind::ident: {
                struct ast *result =
                    newref(copy_string(value.ident.c_str()));
                result->line = node->line;
                result->column = node->column;
                return result;
            }
            case user_macro_param_kind::expr: {
                expansion_state fragment = fragment_state_for(state);
                struct ast *result = clone_node(
                    value.expr, fragment, clone_context::expr);
                return result;
            }
            case user_macro_param_kind::block: {
                if (context != clone_context::stmt) {
                    report_at(node->line, node->column,
                              "block fragment must be used as a statement",
                              param_name.c_str());
                    state.failed = true;
                    return newref(copy_string(param_name.c_str()));
                }
                expansion_state fragment = fragment_state_for(state);
                return clone_node(value.block, fragment,
                                  clone_context::stmt);
            }
            case user_macro_param_kind::expr_list:
                report_at(node->line, node->column,
                          "expr... fragment must be used in an argument list",
                          param_name.c_str());
                state.failed = true;
                return newref(copy_string(param_name.c_str()));
            case user_macro_param_kind::type:
                /* A simple named type is a valid name in name-like slots. */
                if ((context == clone_context::name ||
                     context == clone_context::member_base) &&
                    state.validate_only) {
                    /* Definition-time validation binds type parameters to
                     * `any`; the real check runs at expansion. */
                    mark_used(state, param_name);
                    return newref(copy_string(param_name.c_str()));
                }
                if ((context == clone_context::name ||
                     context == clone_context::member_base) &&
                    value.type && value.type->kind == TYPE_NAMED &&
                    value.type->name) {
                    mark_used(state, param_name);
                    struct ast *named =
                        newref(copy_string(value.type->name));
                    named->line = node->line;
                    named->column = node->column;
                    return named;
                }
                report_at(node->line, node->column,
                          "type fragment cannot be used as a value or name",
                          param_name.c_str());
                state.failed = true;
                return newref(copy_string(param_name.c_str()));
        }
    }
    std::string name = resolve_placeholder_or_name(
        ref->name, state, context, node->line, node->column);
    struct ast *result = newref(copy_string(name.c_str()));
    result->line = node->line;
    result->column = node->column;
    return result;
}

static struct ast *clone_index_node(const struct ast *node,
                                    expansion_state &state,
                                    clone_context context) {
    (void)context;
    const struct index_node *source =
        (const struct index_node *)node;
    if (state.template_body &&
        invalid_template_generic_args(source->type_args,
                                      source->type_args_error)) {
        report_at(node->line, node->column,
                  "macro template cannot generate generic syntax");
        state.failed = true;
        return NULL;
    }
    struct index_node *copy = copy_node(source);
    copy->l = clone_node(node->l, state, clone_context::expr);
    /* The bracket expression is syntax only for an explicit generic
     * application.  It may contain a `#T` placeholder; cloning it as
     * an expression would reject a valid type argument, so keep the
     * captured type_args and drop the unneeded index expression. */
    copy->r =
        (source->generic_candidate || source->generic_function_value)
            ? NULL
            : clone_node(node->r, state, clone_context::expr);
    copy->type_args = substitute_generic_type_args(
        source->type_args, state, node->line, node->column);
    copy->type_args_error = source->type_args_error
                                ? copy_string(source->type_args_error)
                                : NULL;
    return (struct ast *)copy;
}

struct ast *clone_node(const struct ast *node, expansion_state &state,
                       clone_context context) {
    if (!node)
        return NULL;

    if (!clone_template_guard(node, state))
        return NULL;

    switch (node->nodetype) {
        case 'N':
            return clone_symbol_ref(node, state, context);

        case 'j': {
            /* `obj.field`: the field name is stored as a string literal, so
             * `#a.#b` needs the placeholder resolved explicitly. */
            struct ast *left = clone_node(node->l, state,
                                          clone_context::member_base);
            struct ast *right = NULL;
            const struct ast *source = node->r;
            if (source && source->nodetype == 'V') {
                const struct val *literal = (const struct val *)source;
                const struct value_t *value = literal->val;
                if (value && value->type == T_string) {
                    const char *name =
                        ((const struct string_value_t *)value)->value;
                    std::string param_name;
                    if (placeholder_of(name, &param_name)) {
                        const param_value *found =
                            find_fragment(state, param_name);
                        if (!found) {
                            report_at(node->line, node->column,
                                      "unknown macro placeholder",
                                      param_name.c_str());
                            state.failed = true;
                        } else if (found->kind !=
                                   user_macro_param_kind::ident) {
                            report_at(node->line, node->column,
                                      "macro fragment cannot name a member",
                                      param_name.c_str());
                            state.failed = true;
                        } else {
                            mark_used(state, param_name);
                            right = newstr(found->ident.c_str());
                        }
                    }
                }
            }
            if (!right)
                right = clone_node(node->r, state, context);
            struct ast *copy = newast('j', left, right);
            copy->line = node->line;
            copy->column = node->column;
            return copy;
        }

        case 'V': {
            const struct val *literal = (const struct val *)node;
            struct ast *result = newvalnode(dupval(literal->val));
            result->line = node->line;
            result->column = node->column;
            return result;
        }
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '&':
        case '|':
        case '^':
        case 'A':
        case 'Q':
        case 's':
        case 'r':
        case NODE_BINARY_USHR:
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '0':
        case NODE_FUNCTION_BODY:
        case NODE_OPTIONAL_CHAIN:
        case NODE_REF_TARGET:
            return clone_pair(node, state, clone_context::expr);
        case 'M':
        case '!':
        case '~':
        case 'b':
        case 'w':
        case 'n':
        /* Built-in `fail!` / `recover!` / `pass!` macros expand to these
         * control-flow nodes.  They must be cloneable when a call-site block
         * containing them is spliced into another macro template. */
        case 'u':
        case 'v':
        case 'p':
            return clone_control((const struct control_stmt *)node, state);
        case 'G':
            return clone_index_node(node, state, context);

        case NODE_BRACKET_APPLY: {
            const struct bracket_apply_node *source =
                (const struct bracket_apply_node *)node;
            struct bracket_apply_node *copy = copy_node(source);
            copy->base = clone_node(source->base, state, clone_context::expr);
            copy->suffix_value = clone_node(source->suffix_value, state,
                                            clone_context::expr);
            return (struct ast *)copy;
        }
        case 'L': {
            if (context == clone_context::arg)
                return clone_call_args(node, state);
            const struct list_node *source = (const struct list_node *)node;
            struct list_node *copy = copy_node(source);
            copy->value = clone_node(source->value, state, context);
            copy->next = clone_node(source->next, state, context);
            return (struct ast *)copy;
        }
        case 'C': {
            if (is_join_call(node)) {
                const struct ast *values = NULL;
                const struct ast *separator = NULL;
                if (!read_join_parts(node, state, values, separator))
                    return NULL;
                std::string raw;
                if (!join_separator_literal_text(separator, state, raw)) {
                    if (state.validate_only)
                        return clone_join_validation_fallback(node, state,
                                                              context);
                    report_at(node->line, node->column,
                              "#join separator must be a literal character "
                              "or string");
                    state.failed = true;
                    return NULL;
                }
                const std::string text = trim_join_separator(raw);
                const join_separator_mode mode =
                    classify_join_separator(text);
                if (mode == join_separator_mode::invalid) {
                    report_at(node->line, node->column,
                              "#join separator is not valid syntax",
                              text.c_str());
                    state.failed = true;
                    return NULL;
                }
                const bool statement_context =
                    context == clone_context::stmt;
                std::vector<struct ast *> items;
                expand_join_target(
                    values, state,
                    statement_context ? clone_context::stmt
                                      : clone_context::expr,
                    false, items);
                if (state.failed) {
                    for (struct ast *item : items)
                        treefree(item);
                    return NULL;
                }
                if (statement_context) {
                    if (items.empty())
                        return NULL;
                    if (items.size() == 1)
                        return items[0];
                    if (mode == join_separator_mode::semicolon)
                        return make_statement_chain(items);
                    if (mode == join_separator_mode::binary)
                        return fold_join_items(node, text, items, state);
                    for (struct ast *item : items)
                        treefree(item);
                    report_at(node->line, node->column,
                              "#join with ',' cannot splice multiple "
                              "statements");
                    state.failed = true;
                    return NULL;
                }
                if (items.empty()) {
                    report_at(node->line, node->column,
                              "#join expands to an empty expression");
                    state.failed = true;
                    return NULL;
                }
                if (items.size() == 1)
                    return items[0];
                if (mode == join_separator_mode::binary)
                    return fold_join_items(node, text, items, state);
                for (struct ast *item : items)
                    treefree(item);
                report_at(node->line, node->column,
                          "#join cannot splice multiple values here",
                          text.c_str());
                state.failed = true;
                return NULL;
            }
            const struct ufncall *source = (const struct ufncall *)node;
            struct ufncall *copy = copy_node(source);
            copy->callee = clone_node(source->callee, state,
                                      clone_context::expr);
            copy->args = clone_call_args(source->args, state);
            copy->type_args = substitute_generic_type_args(
                source->type_args, state, node->line, node->column);
            return (struct ast *)copy;
        }
        case '=': {
            const struct symasgn *source = (const struct symasgn *)node;
            struct symasgn *copy = copy_node(source);
            copy->target = clone_node(source->target, state,
                                      clone_context::expr);
            copy->v = clone_node(source->v, state, clone_context::expr);
            return (struct ast *)copy;
        }
        case 'a': {
            const struct compound_asgn *source =
                (const struct compound_asgn *)node;
            struct compound_asgn *copy = copy_node(source);
            copy->target = clone_node(source->target, state,
                                      clone_context::expr);
            copy->v = clone_node(source->v, state, clone_context::expr);
            return (struct ast *)copy;
        }
        case 'U': {
            const struct incdec_node *source =
                (const struct incdec_node *)node;
            struct incdec_node *copy = copy_node(source);
            copy->target = clone_node(source->target, state,
                                      clone_context::expr);
            return (struct ast *)copy;
        }
        case 'D': {
            const struct symdef *source = (const struct symdef *)node;
            struct symdef *copy = copy_node(source);
            std::string name = resolve_placeholder_or_name(
                source->name, state, clone_context::name, node->line,
                node->column);
            copy->name = copy_string(name.c_str());
            copy->v = clone_node(source->v, state, clone_context::expr);
            copy->type = substitute_type(source->type, state, node->line,
                                         node->column);
            return (struct ast *)copy;
        }
        case 'R': {
            const struct fnret *source = (const struct fnret *)node;
            struct fnret *copy = copy_node(source);
            copy->v = clone_node(source->v, state, clone_context::expr);
            return (struct ast *)copy;
        }
        case 'X': {
            const struct nscope *source = (const struct nscope *)node;
            struct nscope *copy = copy_node(source);
            copy->ast = clone_node(source->ast, state, clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'l':
        case NODE_TUPLE:
            return clone_list_literal(node, state);
        case 'd': {
            const struct dict_node *source = (const struct dict_node *)node;
            struct dict_node *copy = copy_node(source);
            copy->key = clone_node(source->key, state, clone_context::expr);
            copy->value = clone_node(source->value, state,
                                     clone_context::expr);
            copy->next = clone_node(source->next, state, clone_context::expr);
            return (struct ast *)copy;
        }
        case 'I':
        case 'W':
        case 'E':
        case 'T': {
            const struct flow *source = (const struct flow *)node;
            struct flow *copy = copy_node(source);
            copy->cond = clone_node(source->cond, state, clone_context::expr);
            copy->tl = clone_node(source->tl, state, clone_context::stmt);
            copy->el = clone_node(source->el, state, clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'P': {
            const struct forloop *source = (const struct forloop *)node;
            struct forloop *copy = copy_node(source);
            copy->init = clone_node(source->init, state, clone_context::stmt);
            copy->cond = clone_node(source->cond, state, clone_context::expr);
            copy->step = clone_node(source->step, state, clone_context::expr);
            copy->body = clone_node(source->body, state, clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'F': {
            const struct forinloop *source = (const struct forinloop *)node;
            struct forinloop *copy = copy_node(source);
            copy->name = copy_string(resolve_placeholder_or_name(
                source->name, state, clone_context::name, node->line,
                node->column).c_str());
            copy->value_name = copy_string(resolve_placeholder_or_name(
                source->value_name, state, clone_context::name, node->line,
                node->column).c_str());
            copy->iterable = clone_node(source->iterable, state,
                                        clone_context::expr);
            copy->body = clone_node(source->body, state,
                                    clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'S': {
            const struct switch_node *source =
                (const struct switch_node *)node;
            struct switch_node *copy = copy_node(source);
            copy->expr = clone_node(source->expr, state, clone_context::expr);
            copy->cases = clone_node(source->cases, state,
                                     clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'c': {
            const struct case_node *source = (const struct case_node *)node;
            struct case_node *copy = copy_node(source);
            copy->values = clone_node(source->values, state,
                                      clone_context::expr);
            copy->body = clone_node(source->body, state,
                                    clone_context::stmt);
            copy->next = clone_node((const struct ast *)source->next, state,
                                    clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'o': {
            const struct on_error_node *source =
                (const struct on_error_node *)node;
            struct on_error_node *copy = copy_node(source);
            copy->call = clone_node(source->call, state, clone_context::expr);
            copy->name = copy_string(resolve_placeholder_or_name(
                source->name, state, clone_context::name, node->line,
                node->column).c_str());
            copy->body = clone_node(source->body, state,
                                    clone_context::stmt);
            return (struct ast *)copy;
        }
        case 'k': {
            const struct is_node *source = (const struct is_node *)node;
            struct is_node *copy = copy_node(source);
            copy->value = clone_node(source->value, state,
                                     clone_context::expr);
            copy->type = substitute_type(source->type, state, node->line,
                                         node->column);
            return (struct ast *)copy;
        }
        case NODE_CAST: {
            const struct cast_node *source = (const struct cast_node *)node;
            struct cast_node *copy = copy_node(source);
            copy->value = clone_node(source->value, state,
                                     clone_context::expr);
            copy->type = substitute_type(source->type, state, node->line,
                                         node->column);
            return (struct ast *)copy;
        }
        case 'x': {
            const struct spread_node *source =
                (const struct spread_node *)node;
            struct spread_node *copy = copy_node(source);
            copy->value = clone_node(source->value, state,
                                     clone_context::expr);
            return (struct ast *)copy;
        }
        case 'Z': {
            const struct funcdef *source = (const struct funcdef *)node;
            struct funcdef *copy = copy_node(source);
            copy->source = source->source ? copy_string(source->source) : NULL;
            copy->package =
                source->package ? copy_string(source->package) : NULL;
            if (source->generic_params) {
                report_at(node->line, node->column,
                          "macro template cannot generate generic syntax");
                state.failed = true;
            }
            copy->name = source->name
                             ? copy_string(resolve_placeholder_or_name(
                                   source->name, state, clone_context::name,
                                   node->line, node->column).c_str())
                             : NULL;
            copy->sl = clone_symlist(source->sl, state);
            copy->ast = clone_node(source->ast, state, clone_context::stmt);
            copy->ret_type = substitute_type(source->ret_type, state,
                                             node->line, node->column);
            copy->method_self_type =
                substitute_type(source->method_self_type, state, node->line,
                                node->column);
            copy->generic_params = NULL;
            copy->moved = 0;
            copy->decorated_generator_source = NULL;
            return (struct ast *)copy;
        }
        case 'g': {
            const struct label_node *source = (const struct label_node *)node;
            struct label_node *copy = copy_node(source);
            copy->name = copy_string(resolve_placeholder_or_name(
                source->name, state, clone_context::name, node->line,
                node->column).c_str());
            copy->stmt = clone_node(source->stmt, state, clone_context::stmt);
            return (struct ast *)copy;
        }
        case NODE_GOTO: {
            const struct goto_node *source = (const struct goto_node *)node;
            struct goto_node *copy = copy_node(source);
            copy->name = copy_string(resolve_placeholder_or_name(
                source->name, state, clone_context::name, node->line,
                node->column).c_str());
            return (struct ast *)copy;
        }
        case 'B':
        case 'O': {
            const struct nbreak *source = (const struct nbreak *)node;
            struct nbreak *copy = copy_node(source);
            copy->label = source->label
                              ? copy_string(resolve_placeholder_or_name(
                                    source->label, state, clone_context::name,
                                    node->line, node->column).c_str())
                              : NULL;
            return (struct ast *)copy;
        }
        case 'y': {
            const struct struct_lit_node *source =
                (const struct struct_lit_node *)node;
            struct struct_lit_node *copy = copy_node(source);
            std::string resolved_source;
            std::string resolved_name =
                source->name
                    ? resolve_placeholder_or_name(
                          source->name, state, clone_context::name,
                          node->line, node->column, &resolved_source)
                    : std::string();
            copy->name =
                source->name ? copy_string(resolved_name.c_str()) : NULL;
            if (!resolved_source.empty())
                copy->source = copy_string(resolved_source.c_str());
            else
                copy->source =
                    source->source ? copy_string(source->source) : NULL;
            copy->type_args = substitute_generic_type_args(
                source->type_args, state, node->line, node->column);
            copy->type_args_error = source->type_args_error
                                        ? copy_string(source->type_args_error)
                                        : NULL;
            /* Checker-produced; a clone must not share ownership. */
            copy->inferred_type_args = NULL;
            copy->fields = (struct struct_init *)clone_node(
                (const struct ast *)source->fields, state,
                clone_context::expr);
            return (struct ast *)copy;
        }
        case NODE_ENUM_LITERAL: {
            const struct enum_lit_node *source =
                (const struct enum_lit_node *)node;
            struct enum_lit_node *copy = copy_node(source);
            copy->name = source->name ? copy_string(source->name) : NULL;
            copy->source = source->source ? copy_string(source->source) : NULL;
            copy->variant =
                source->variant
                    ? copy_string(resolve_placeholder_or_name(
                          source->variant, state, clone_context::name,
                          node->line, node->column).c_str())
                    : NULL;
            copy->type_args = substitute_generic_type_args(
                source->type_args, state, node->line, node->column);
            copy->type_args_error = source->type_args_error
                                        ? copy_string(source->type_args_error)
                                        : NULL;
            /* Checker-produced; a clone must not share ownership. */
            copy->inferred_type_args = NULL;
            copy->fields = (struct struct_init *)clone_node(
                (const struct ast *)source->fields, state,
                clone_context::expr);
            return (struct ast *)copy;
        }
        case 'i': {
            const struct struct_init *source = (const struct struct_init *)node;
            struct struct_init *copy = copy_node(source);
            copy->name = source->name
                             ? copy_string(resolve_placeholder_or_name(
                                   source->name, state, clone_context::name,
                                   node->line, node->column).c_str())
                             : NULL;
            copy->value = clone_node(source->value, state, clone_context::expr);
            copy->next = (struct struct_init *)clone_node(
                (const struct ast *)source->next, state, clone_context::expr);
            return (struct ast *)copy;
        }
        case NODE_MACRO_TYPE_ARG: {
            const struct macro_type_arg_node *source =
                (const struct macro_type_arg_node *)node;
            struct macro_type_arg_node *copy =
                copy_node((struct macro_type_arg_node *)source);
            copy->type = substitute_type(source->type, state, node->line,
                                         node->column);
            return (struct ast *)copy;
        }
        case NODE_USER_MACRO_CALL: {
            const struct user_macro_call_node *source =
                (const struct user_macro_call_node *)node;
            if (is_each_call(source))
                return expand_each_chain(source, state, context);
            if (state.validate_only) {
                const char *callee_name =
                    source->callee && source->callee->nodetype == 'N'
                        ? ((const struct symref *)source->callee)->name
                        : NULL;
                if (callee_name && state.macro &&
                    std::strcmp(callee_name,
                                state.macro->name.c_str()) == 0) {
                    report_at(node->line, node->column,
                              "recursive user macro calls are not allowed");
                    state.failed = true;
                }
                return new_user_macro_call(
                    clone_node(source->receiver, state, clone_context::expr),
                    clone_node(source->callee, state, clone_context::expr),
                    clone_call_args(source->args, state),
                    clone_node(source->block, state, clone_context::stmt),
                    node->line, node->column, source->generator != 0);
            }
            /* Substitute this macro's fragments into the deferred call before
             * expanding the nested macro.  A trailing block belongs to the
             * nested call, so its `#N` references must be left for that call
             * rather than resolved against the enclosing block's arguments. */
            expansion_state nested_state = state;
            nested_state.block_clone = false;
            nested_state.preserve_arg_placeholders = true;
            struct ast *deferred = new_user_macro_call(
                clone_node(source->receiver, state, clone_context::expr),
                clone_node(source->callee, state, clone_context::expr),
                clone_call_args(source->args, state),
                clone_node(source->block, nested_state, clone_context::stmt),
                node->line, node->column, source->generator != 0);
            struct ast *result = expand_deferred_macro(deferred);
            if (!result)
                state.failed = true;
            return result;
        }
        default:
            report_at(node->line, node->column,
                      "macro template contains unsupported syntax");
            state.failed = true;
            return NULL;
    }
}

} // namespace user_macros_internal
} // namespace ski
