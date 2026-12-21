#include "user_macros_internal.h"

#include "diagnostics.h"
#include "error_report.h"
#include "repl_ui.h"
#include "symbol.h"
#include "structeval.h"
#include "unicode.h"
#include "unicode_ident.h"

#include <cstring>

namespace ski {
namespace user_macros_internal {

bool placeholder_of(const char *name, std::string *out){
    if (!name || std::strncmp(name, USER_MACRO_PARAM_PREFIX,
                              kParamPrefixLen) != 0)
        return false;
    if (out)
        *out = name + kParamPrefixLen;
    return true;
}

bool expand_placeholder_of(const char *name, std::string *out){
    if (!name || std::strncmp(name, USER_MACRO_EXPAND_PREFIX,
                              kExpandPrefixLen) != 0)
        return false;
    if (out)
        *out = name + kExpandPrefixLen;
    return true;
}

bool macro_arg_index_of(const char *name, std::string *out){
    if (!name || std::strncmp(name, USER_MACRO_ARG_PREFIX,
                              kArgPrefixLen) != 0)
        return false;
    if (out)
        *out = name + kArgPrefixLen;
    return true;
}

bool parse_macro_arg_index(const std::string &text, std::size_t *index){
    if (text.empty() || (text.size() > 1 && text[0] == '0'))
        return false;
    std::size_t value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9')
            return false;
        if (value > (SIZE_MAX - (std::size_t)(ch - '0')) / 10)
            return false;
        value = value * 10 + (std::size_t)(ch - '0');
    }
    if (value == 0)
        return false;
    *index = value - 1;
    return true;
}

bool is_expand_node(const struct ast *node, std::string *name){
    return node && node->nodetype == 'N' &&
           expand_placeholder_of(((const struct symref *)node)->name, name);
}

bool is_internal_name(const char *name){
    if (!name)
        return false;
    if (name[0] == '#')
        return true;
    return placeholder_of(name, NULL) || expand_placeholder_of(name, NULL) ||
           macro_arg_index_of(name, NULL);
}

std::string hygienic_name(int id, const char *name){
    return "#m" + std::to_string(id) + "_" + (name ? name : "");
}

struct type_constraint *dup_type(const struct type_constraint *type) {
    if (!type)
        return NULL;
    struct type_constraint *copy = (struct type_constraint *)std::malloc(
        sizeof(struct type_constraint));
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    *copy = copy_type_constraint(type);
    return copy;
}

void mark_used(expansion_state &state, const std::string &name){
    if (state.used)
        state.used->insert(name);
}

const param_value *find_fragment(const expansion_state &state,
                                 const std::string &name) {
    for (auto scope = state.loop_scopes.rbegin();
         scope != state.loop_scopes.rend(); ++scope) {
        auto it = scope->find(name);
        if (it != scope->end())
            return &it->second;
    }
    auto it = state.values.find(name);
    return it == state.values.end() ? nullptr : &it->second;
}

void report_at(int line, int column, const char *message, const char *detail){
    diag_set_location(line > 0 ? line : 0, column > 0 ? column : 0);
    const bool attach = g_related_scope && !g_related_scope->items.empty();
    if (attach)
        runtime_error_set_related(g_related_scope->items);
    if (detail)
        yyerror("%s: %s", message, detail);
    else
        yyerror("%s", message);
    if (attach)
        runtime_error_clear_related();
}

void report_at_numbered(int line, int column, const char *prefix, std::size_t number, const char *suffix){
    std::string message =
        std::string(prefix) + std::to_string(number) + suffix;
    report_at(line, column, message.c_str());
}

void report_at_arg_text(int line, int column, const char *prefix, const std::string &text, const char *suffix){
    std::string message = std::string(prefix) + text + suffix;
    report_at(line, column, message.c_str());
}

bool paste_placeholder_of(const char *name, std::string *left, std::string *right){
    if (!name || std::strncmp(name, USER_MACRO_PASTE_PREFIX,
                              kPastePrefixLen) != 0)
        return false;
    const char *start = name + kPastePrefixLen;
    const char *sep = std::strchr(start, kPasteSep);
    if (!sep)
        return false;
    if (left)
        *left = std::string(start, sep);
    if (right)
        *right = sep + 1;
    return true;
}

bool paste_operand_name(const std::string &operand, expansion_state &state,
                        int line, int column, std::string *out) {
    std::string param_name;
    if (!placeholder_of(operand.c_str(), &param_name)) {
        *out = operand;
        return true;
    }
    auto it = state.values.find(param_name);
    if (it == state.values.end()) {
        report_at(line, column, "unknown macro placeholder",
                  param_name.c_str());
        state.failed = true;
        return false;
    }
    if (it->second.kind != user_macro_param_kind::ident) {
        report_at(line, column,
                  "identifier paste requires an ident fragment",
                  param_name.c_str());
        state.failed = true;
        return false;
    }
    mark_used(state, param_name);
    *out = it->second.ident;
    return true;
}

/* Resolve `#a ## suffix` / `#a ## #b` into one call-site spelling.  The result
 * is deliberately not hygienically renamed: it is an explicitly generated
 * call-site name, just like a plain `ident` fragment. */
bool resolve_paste_name(const char *encoded, expansion_state &state, int line, int column, std::string *out){
    std::string left;
    std::string right;
    if (!paste_placeholder_of(encoded, &left, &right)) {
        state.failed = true;
        return false;
    }
    std::string left_name;
    std::string right_name;
    const std::string left_param = USER_MACRO_PARAM_PREFIX + left;
    if (!paste_operand_name(left_param, state, line, column, &left_name) ||
        !paste_operand_name(right, state, line, column, &right_name))
        return false;

    std::string combined = left_name + right_name;
    std::string normalized;
    std::string error;
    if (!normalize_nfc(combined, normalized, error) ||
        !unicode_ident::is_identifier(normalized)) {
        report_at(line, column, "identifier paste produced an invalid name",
                  combined.c_str());
        state.failed = true;
        return false;
    }
    for (const std::string &keyword : ski::repl_ui::keywords()) {
        if (normalized == keyword) {
            report_at(line, column, "identifier paste produced a keyword",
                      normalized.c_str());
            state.failed = true;
            return false;
        }
    }
    *out = normalized;
    return true;
}

bool stringify_placeholder_of(const char *name, std::string *param){
    if (!name || std::strncmp(name, USER_MACRO_STRINGIFY_PREFIX,
                              kStringifyPrefixLen) != 0)
        return false;
    if (param)
        *param = name + kStringifyPrefixLen;
    return true;
}

/* Resolve `#(n)` to the call-site spelling of an ident fragment.  Unlike paste,
 * the result is a string literal and never participates in name resolution. */
bool resolve_stringify_ident(const char *encoded, expansion_state &state, int line, int column, std::string *out){
    std::string param_name;
    if (!stringify_placeholder_of(encoded, &param_name)) {
        state.failed = true;
        return false;
    }
    auto it = state.values.find(param_name);
    if (it == state.values.end()) {
        report_at(line, column, "unknown macro placeholder",
                  param_name.c_str());
        state.failed = true;
        return false;
    }
    if (it->second.kind != user_macro_param_kind::ident) {
        report_at(line, column,
                  "macro stringify requires an ident fragment",
                  param_name.c_str());
        state.failed = true;
        return false;
    }
    mark_used(state, param_name);
    *out = it->second.ident;
    return true;
}
bool type_name_from_arg(const struct ast *arg, std::string &out) {
    if (!arg)
        return false;
    if (arg->nodetype == 'N') {
        const char *name = ((const struct symref *)arg)->name;
        if (!name || is_internal_name(name))
            return false;
        out = name;
        return true;
    }
    if (arg->nodetype == 'j') {
        std::string base;
        if (!type_name_from_arg(arg->l, base))
            return false;
        const struct ast *field = arg->r;
        if (!field || field->nodetype != 'V')
            return false;
        const struct val *literal = (const struct val *)field;
        if (!literal->val || literal->val->type != T_string)
            return false;
        const char *name =
            ((const struct string_value_t *)literal->val)->value;
        if (!name || is_internal_name(name))
            return false;
        out = base + "." + name;
        return true;
    }
    return false;
}

struct type_constraint *builtin_type_from_functype(int functype) {
    switch (functype) {
        case B_int: return new_type_constraint(TYPE_INT);
        case B_float: return new_type_constraint(TYPE_FLOAT);
        case B_bool: return new_type_constraint(TYPE_BOOL);
        case B_str: return new_type_constraint(TYPE_STRING);
        case B_char: return new_type_constraint(TYPE_CHAR);
        case B_byte: return new_type_constraint(TYPE_BYTE);
        case B_list: return new_type_constraint(TYPE_LIST);
        case B_dict: return new_type_constraint(TYPE_DICT);
        case B_tuple: return new_type_constraint(TYPE_TUPLE);
        case B_pair: return new_type_constraint(TYPE_PAIR);
        default: return NULL;
    }
}

/* Convert a call-site macro argument into an owned type_constraint.  Only
 * plain and qualified type names are accepted; expressions, spreads and
 * internal placeholder names are rejected here rather than leaking into the
 * type namespace. */
struct type_constraint *type_from_arg(const struct ast *arg, int line, int column){
    if (arg && arg->nodetype == 'V') {
        const struct val *literal = (const struct val *)arg;
        if (literal->val && literal->val->type == T_builtin) {
            struct type_constraint *type = builtin_type_from_functype(
                ((const struct builtin_value_t *)literal->val)->functype);
            if (type)
                return type;
        }
    }
    std::string name;
    if (type_name_from_arg(arg, name)) {
        enum type_constraint_kind kind;
        if (type_constraint_kind_for_builtin_name(name.c_str(), kind))
            return new_type_constraint(kind);
        return new_named_type_constraint(name.c_str(),
                                         diag_current_source_name().c_str());
    }
    report_at(line, column, "type fragment expects a type name");
    return NULL;
}

bool macro_type_placeholder(const struct type_constraint *type,
                            std::string *param) {
    if (!type)
        return false;
    return placeholder_of(type->name, param);
}

bool macro_type_arg_index(const struct type_constraint *type,
                          std::string *text) {
    if (!type)
        return false;
    return macro_arg_index_of(type->name, text);
}

bool invalid_template_generic_args(const struct generic_type_arg *args, const char *error){
    (void)args;
    return error != NULL;
}

const positional_arg *find_positional_arg(expansion_state &state,
                                          std::size_t index, int line,
                                          int column) {
    if (index >= state.positional.size()) {
        report_at_numbered(line, column, "macro argument placeholder #",
                           index + 1, " is out of range");
        state.failed = true;
        return NULL;
    }
    return &state.positional[index];
}

/* Resolve placeholders inside a dotted type path such as `#a.#b`.
 * Returns 1 when a segment was substituted, 0 when nothing changed and -1
 * after reporting an error. */
static int substitute_type_path(const std::string &name,
                                expansion_state &state, int line,
                                int column, std::string &out) {
    if (name.find('.') == std::string::npos)
        return 0;
    out.clear();
    bool changed = false;
    std::size_t begin = 0;
    while (true) {
        const std::size_t end = name.find('.', begin);
        const std::string segment = name.substr(
            begin, end == std::string::npos ? std::string::npos : end - begin);
        std::string param;
        std::string arg_text;
        if (placeholder_of(segment.c_str(), &param)) {
            const param_value *found = find_fragment(state, param);
            if (!found) {
                report_at(line, column, "unknown macro placeholder",
                          param.c_str());
                state.failed = true;
                return -1;
            }
            if (found->kind != user_macro_param_kind::ident) {
                report_at(line, column,
                          "macro fragment cannot name a type path segment",
                          param.c_str());
                state.failed = true;
                return -1;
            }
            mark_used(state, param);
            out += found->ident;
            changed = true;
        } else if (macro_arg_index_of(segment.c_str(), &arg_text)) {
            if (state.preserve_arg_placeholders) {
                out += segment;
            } else if (!state.block_clone) {
                report_at_arg_text(line, column,
                                   "macro argument placeholder #", arg_text,
                                   " is only valid in a macro block");
                state.failed = true;
                return -1;
            } else {
                std::size_t index = 0;
                if (!parse_macro_arg_index(arg_text, &index)) {
                    report_at_arg_text(
                        line, column, "invalid macro argument placeholder #",
                        arg_text, "");
                    state.failed = true;
                    return -1;
                }
                const positional_arg *arg =
                    find_positional_arg(state, index, line, column);
                if (!arg)
                    return -1;
                if (arg->value->kind != user_macro_param_kind::ident) {
                    report_at_numbered(line, column, "macro argument #",
                                       index + 1,
                                       " cannot name a type path segment");
                    state.failed = true;
                    return -1;
                }
                mark_used(state, arg->name);
                out += arg->value->ident;
                changed = true;
            }
        } else {
            out += segment;
        }
        if (end == std::string::npos)
            break;
        out += '.';
        begin = end + 1;
    }
    return changed ? 1 : 0;
}

/* Replace `#T` nodes anywhere inside an interned type graph with the
 * call-site type.  Generic arguments are captured in the graph rather than in
 * the flat constraint, so nested forms such as `Box[list[#T]]` need recursive
 * substitution before typechecking sees the expanded AST. */
const ski::typecheck::TypeNode *substitute_type_node(
    const ski::typecheck::TypeNode *node, expansion_state &state, int line,
    int column, bool &changed) {
    if (!node)
        return ski::typecheck::type_any();
    std::string qualified;
    const int qualified_status =
        substitute_type_path(node->name, state, line, column, qualified);
    if (qualified_status < 0)
        return ski::typecheck::type_any();
    if (qualified_status > 0) {
        changed = true;
        struct type_constraint *named = new_named_type_constraint(
            qualified.c_str(), diag_current_source_name().c_str());
        named->nullable = node->nullable;
        const ski::typecheck::TypeNode *result =
            ski::typecheck::type_from_constraint(named);
        free_type_constraint(named);
        return result;
    }
    std::string param_name;
    std::string arg_text;
    if (macro_arg_index_of(node->name.c_str(), &arg_text)) {
        if (state.preserve_arg_placeholders)
            return node;
        if (!state.block_clone) {
            report_at_arg_text(line, column, "macro argument placeholder #",
                               arg_text, " is only valid in a macro block");
            state.failed = true;
            return ski::typecheck::type_any();
        }
        std::size_t index = 0;
        if (!parse_macro_arg_index(arg_text, &index)) {
            report_at_arg_text(line, column,
                               "invalid macro argument placeholder #", arg_text,
                               "");
            state.failed = true;
            return ski::typecheck::type_any();
        }
        const positional_arg *arg = find_positional_arg(state, index, line,
                                                        column);
        if (!arg)
            return ski::typecheck::type_any();
        if (arg->value->kind != user_macro_param_kind::type ||
            !arg->value->type) {
            report_at_numbered(line, column, "macro argument #", index + 1,
                               " cannot be used as a type");
            state.failed = true;
            return ski::typecheck::type_any();
        }
        mark_used(state, arg->name);
        changed = true;
        const ski::typecheck::TypeNode *substituted =
            ski::typecheck::type_from_constraint(arg->value->type);
        return node->nullable ? ski::typecheck::type_nullable(substituted)
                              : substituted;
    }
    std::string stringified;
    if (stringify_placeholder_of(node->name.c_str(), &stringified)) {
        report_at(line, column,
                  "macro stringify cannot be used as a type or name",
                  stringified.c_str());
        state.failed = true;
        return ski::typecheck::type_any();
    }
    std::string paste_left;
    std::string paste_right;
    if (paste_placeholder_of(node->name.c_str(), &paste_left,
                             &paste_right)) {
        if (state.block_clone || state.preserve_arg_placeholders) {
            report_at(line, column,
                      "identifier paste is not valid in a macro block; use #N");
            state.failed = true;
            return ski::typecheck::type_any();
        }
        std::string pasted;
        if (!resolve_paste_name(node->name.c_str(), state, line, column,
                                &pasted))
            return ski::typecheck::type_any();
        changed = true;
        struct type_constraint *named = new_named_type_constraint(
            pasted.c_str(), diag_current_source_name().c_str());
        named->nullable = node->nullable;
        const ski::typecheck::TypeNode *result =
            ski::typecheck::type_from_constraint(named);
        free_type_constraint(named);
        return result;
    }
    if ((state.block_clone || state.preserve_arg_placeholders) &&
        placeholder_of(node->name.c_str(), &param_name)) {
        report_at_arg_text(line, column, "named macro placeholder #",
                           param_name,
                           " is not valid in a macro block; use #N");
        state.failed = true;
        return ski::typecheck::type_any();
    }
    if (placeholder_of(node->name.c_str(), &param_name)) {
        auto it = state.values.find(param_name);
        if (it == state.values.end()) {
            report_at(line, column, "unknown macro placeholder",
                      param_name.c_str());
            state.failed = true;
            return ski::typecheck::type_any();
        }
        if (it->second.kind != user_macro_param_kind::type ||
            !it->second.type) {
            report_at(line, column, "macro fragment cannot be used here",
                      param_name.c_str());
            state.failed = true;
            return ski::typecheck::type_any();
        }
        mark_used(state, param_name);
        changed = true;
        const ski::typecheck::TypeNode *substituted =
            ski::typecheck::type_from_constraint(it->second.type);
        return node->nullable
                   ? ski::typecheck::type_nullable(substituted)
                   : substituted;
    }

    bool nested = false;
    std::vector<const ski::typecheck::TypeNode *> args;
    args.reserve(node->args.size());
    for (const ski::typecheck::TypeNode *arg : node->args)
        args.push_back(substitute_type_node(arg, state, line, column, nested));
    const ski::typecheck::TypeNode *rest =
        node->rest ? substitute_type_node(node->rest, state, line, column,
                                          nested)
                   : NULL;
    changed = changed || nested;
    if (!nested)
        return node;
    return ski::typecheck::type_rebuild(node, args, rest);
}

/* Replace `#T` type placeholders with the call-site constraint.  Literal
 * template types are duplicated unchanged, so their source string still
 * resolves at the macro definition point. */
struct type_constraint *substitute_type(const struct type_constraint *type, expansion_state &state, int line, int column){
    if (!type)
        return NULL;
    std::string qualified;
    const int qualified_status = substitute_type_path(
        type->name ? type->name : "", state, line, column, qualified);
    if (qualified_status < 0)
        return new_type_constraint(TYPE_ANY);
    if (qualified_status > 0) {
        struct type_constraint *named = new_named_type_constraint(
            qualified.c_str(), diag_current_source_name().c_str());
        named->nullable = type->nullable;
        return named;
    }
    std::string param_name;
    std::string arg_text;
    if (macro_type_arg_index(type, &arg_text)) {
        if (state.preserve_arg_placeholders)
            return dup_type(type);
        if (!state.block_clone) {
            report_at_arg_text(line, column, "macro argument placeholder #",
                               arg_text, " is only valid in a macro block");
            state.failed = true;
            return new_type_constraint(TYPE_ANY);
        }
        std::size_t index = 0;
        if (!parse_macro_arg_index(arg_text, &index)) {
            report_at_arg_text(line, column,
                               "invalid macro argument placeholder #", arg_text,
                               "");
            state.failed = true;
            return new_type_constraint(TYPE_ANY);
        }
        const positional_arg *arg = find_positional_arg(state, index, line,
                                                        column);
        if (!arg)
            return new_type_constraint(TYPE_ANY);
        if (arg->value->kind != user_macro_param_kind::type ||
            !arg->value->type) {
            report_at_numbered(line, column, "macro argument #", index + 1,
                               " cannot be used as a type");
            state.failed = true;
            return new_type_constraint(TYPE_ANY);
        }
        mark_used(state, arg->name);
        struct type_constraint *copy = dup_type(arg->value->type);
        if (type->kind == TYPE_REF || type->kind == TYPE_WEAK)
            copy = ski::typecheck::type_apply_prefix(type->kind, copy);
        if (type->nullable && copy && !copy->nullable)
            copy = ski::typecheck::type_apply_nullable(copy);
        return copy;
    }
    if ((state.block_clone || state.preserve_arg_placeholders) &&
        placeholder_of(type->name, &param_name)) {
        report_at_arg_text(line, column, "named macro placeholder #",
                           param_name,
                           " is not valid in a macro block; use #N");
        state.failed = true;
        return new_type_constraint(TYPE_ANY);
    }
    if (macro_type_placeholder(type, &param_name)) {
        auto it = state.values.find(param_name);
        if (it == state.values.end()) {
            report_at(line, column, "unknown macro placeholder",
                      param_name.c_str());
            state.failed = true;
            return new_type_constraint(TYPE_ANY);
        }
        if (it->second.kind != user_macro_param_kind::type ||
            !it->second.type) {
            report_at(line, column, "macro fragment cannot be used here",
                      param_name.c_str());
            state.failed = true;
            return new_type_constraint(TYPE_ANY);
        }
        mark_used(state, param_name);
        struct type_constraint *copy = dup_type(it->second.type);
        if (type->kind == TYPE_REF || type->kind == TYPE_WEAK)
            copy = ski::typecheck::type_apply_prefix(type->kind, copy);
        if (type->nullable && copy && !copy->nullable)
            copy = ski::typecheck::type_apply_nullable(copy);
        return copy;
    }

    bool changed = false;
    const ski::typecheck::TypeNode *node =
        ski::typecheck::type_from_constraint(type);
    const ski::typecheck::TypeNode *rebuilt =
        substitute_type_node(node, state, line, column, changed);
    if (!changed)
        return dup_type(type);
    return ski::typecheck::type_constraint_from_node(rebuilt);
}

struct generic_type_arg *substitute_generic_type_args(const struct generic_type_arg *args, expansion_state &state, int line, int column){
    struct generic_type_arg *head = NULL;
    struct generic_type_arg *tail = NULL;
    for (const struct generic_type_arg *arg = args; arg; arg = arg->next) {
        struct generic_type_arg *copy = newgenerictypearg(
            substitute_type(arg->type, state, line, column));
        if (tail)
            tail->next = copy;
        else
            head = copy;
        tail = copy;
    }
    return head;
}

} // namespace user_macros_internal
} // namespace ski
