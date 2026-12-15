#include "user_macros.h"
#include "user_macros_internal.h"

#include "builtin_ids.h"
#include "diagnostics.h"
#include "error_report.h"
#include "log_levels.h"
#include "macros.h"
#include "repl_ui.h"
#include "static_type.h"
#include "structeval.h"
#include "unicode.h"
#include "unicode_ident.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

thread_local bool g_resolve_imported_macros = true;

namespace ski {
namespace user_macros_internal {
thread_local const related_scope *g_related_scope = NULL;
} // namespace user_macros_internal
} // namespace ski

namespace {

using namespace ski::user_macros_internal;


struct macro_entry {
    std::string name;
    user_macro_template body;
    /* Imported bindings are lower priority than same-file definitions. */
    bool imported = false;
};

/* An exported template carries the macro table visible at its definition
 * point.  Calls inside an exported template resolve against that snapshot
 * when the template is imported, so helpers from the defining package (and
 * macros that package imported itself) travel with the export. */
struct exported_macro_entry {
    user_macro_template body;
    std::vector<user_macro_template> env;
};

thread_local std::vector<macro_entry> g_macros;
thread_local std::vector<std::vector<macro_entry>> g_saved_macros;
thread_local std::unordered_map<std::string,
                                std::unordered_map<std::string,
                                                   exported_macro_entry>>
    g_exported_macros;
thread_local std::string g_export_key;
thread_local bool g_template_mode = false;
/* Macro calls written inside a call-site trailing block must stay deferred
 * until the enclosing macro expands; otherwise they would see `#N` before
 * that macro's argument table exists. */
thread_local int g_defer_block_calls = 0;
thread_local int g_next_expansion_id = 1;
thread_local int g_expansion_depth = 0;






bool macro_callee_path(const struct ast *callee, std::string *path);

/* Errors raised while expanding a template are reported at the call site.
 * Attach the macro definition point so lint and LSP can show both locations.
 * Definition-time validation reports at the definition point already and
 * deliberately leaves this scope inactive. */



void collect_declared(const struct ast *node,
                      std::unordered_set<std::string> &names) {
    if (!node)
        return;
    switch (node->nodetype) {
        case 'D': {
            const char *name = ((const struct symdef *)node)->name;
            if (name && !placeholder_of(name, NULL))
                names.insert(name);
            collect_declared(((const struct symdef *)node)->v, names);
            break;
        }
        case 'Z': {
            const struct funcdef *func = (const struct funcdef *)node;
            if (func->name && !placeholder_of(func->name, NULL))
                names.insert(func->name);
            for (const struct symlist *param = func->sl; param;
                 param = param->next) {
                const char *name = param->sym ? param->sym->name : NULL;
                if (name && !placeholder_of(name, NULL))
                    names.insert(name);
            }
            collect_declared(func->ast, names);
            break;
        }
        case 'F': {
            const struct forinloop *loop = (const struct forinloop *)node;
            if (loop->name && !placeholder_of(loop->name, NULL))
                names.insert(loop->name);
            if (loop->value_name && !placeholder_of(loop->value_name, NULL))
                names.insert(loop->value_name);
            collect_declared(loop->iterable, names);
            collect_declared(loop->body, names);
            break;
        }
        case 'o': {
            const struct on_error_node *handler =
                (const struct on_error_node *)node;
            if (handler->name && !placeholder_of(handler->name, NULL))
                names.insert(handler->name);
            collect_declared(handler->call, names);
            collect_declared(handler->body, names);
            break;
        }
        case 'g': {
            const struct label_node *label = (const struct label_node *)node;
            if (label->name && !placeholder_of(label->name, NULL))
                names.insert(label->name);
            collect_declared(label->stmt, names);
            break;
        }
        case NODE_GOTO:
        case 'B':
        case 'O':
            break;
        case 'C': {
            const struct ufncall *call = (const struct ufncall *)node;
            collect_declared(call->callee, names);
            collect_declared(call->args, names);
            break;
        }
        case 'y': {
            const struct struct_lit_node *lit =
                (const struct struct_lit_node *)node;
            collect_declared((const struct ast *)lit->fields, names);
            break;
        }
        case NODE_ENUM_LITERAL: {
            const struct enum_lit_node *lit =
                (const struct enum_lit_node *)node;
            collect_declared((const struct ast *)lit->fields, names);
            break;
        }
        case 'i': {
            const struct struct_init *field = (const struct struct_init *)node;
            collect_declared(field->value, names);
            collect_declared((const struct ast *)field->next, names);
            break;
        }
        case 'L':
        case NODE_TUPLE:
            collect_declared(node->l, names);
            collect_declared(node->r, names);
            break;
        case 'l':
            collect_declared(node->l, names);
            collect_declared(node->r, names);
            break;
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
        case 'j':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case NODE_FUNCTION_BODY:
        case NODE_OPTIONAL_CHAIN:
        case NODE_REF_TARGET:
            collect_declared(node->l, names);
            collect_declared(node->r, names);
            break;
        default:
            break;
    }
}


macro_entry *find_macro(const char *name) {
    if (!name)
        return NULL;
    for (auto &item : g_macros)
        if (item.name == name)
            return &item;
    return NULL;
}

void collect_macro_calls(const struct ast *node,
                         std::vector<std::string> &out) {
    if (!node)
        return;
    if (node->nodetype == NODE_USER_MACRO_CALL) {
        const struct user_macro_call_node *call =
            (const struct user_macro_call_node *)node;
        std::string name;
        if (macro_callee_path(call->callee, &name))
            out.push_back(name);
        collect_macro_calls(call->receiver, out);
        collect_macro_calls(call->callee, out);
        collect_macro_calls(call->args, out);
        collect_macro_calls(call->block, out);
        return;
    }
    switch (node->nodetype) {
        case 'C': {
            const struct ufncall *call = (const struct ufncall *)node;
            collect_macro_calls(call->callee, out);
            collect_macro_calls(call->args, out);
            break;
        }
        case 'y': {
            const struct struct_lit_node *lit =
                (const struct struct_lit_node *)node;
            collect_macro_calls((const struct ast *)lit->fields, out);
            break;
        }
        case NODE_ENUM_LITERAL: {
            const struct enum_lit_node *lit =
                (const struct enum_lit_node *)node;
            collect_macro_calls((const struct ast *)lit->fields, out);
            break;
        }
        case 'i': {
            const struct struct_init *field = (const struct struct_init *)node;
            collect_macro_calls(field->value, out);
            collect_macro_calls((const struct ast *)field->next, out);
            break;
        }
        case 'L':
        case NODE_TUPLE:
        case 'l':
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
        case 'j':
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
        case 'G':
            collect_macro_calls(node->l, out);
            collect_macro_calls(node->r, out);
            break;
        case NODE_BRACKET_APPLY: {
            const struct bracket_apply_node *apply =
                (const struct bracket_apply_node *)node;
            collect_macro_calls(apply->base, out);
            collect_macro_calls(apply->suffix_value, out);
            break;
        }
        case '=': {
            const struct symasgn *asgn = (const struct symasgn *)node;
            collect_macro_calls(asgn->target, out);
            collect_macro_calls(asgn->v, out);
            break;
        }
        case 'a': {
            const struct compound_asgn *asgn =
                (const struct compound_asgn *)node;
            collect_macro_calls(asgn->target, out);
            collect_macro_calls(asgn->v, out);
            break;
        }
        case 'U':
            collect_macro_calls(((const struct incdec_node *)node)->target,
                                out);
            break;
        case 'D':
            collect_macro_calls(((const struct symdef *)node)->v, out);
            break;
        case 'R':
            collect_macro_calls(((const struct fnret *)node)->v, out);
            break;
        case 'X':
            collect_macro_calls(((const struct nscope *)node)->ast, out);
            break;
        case 'd': {
            const struct dict_node *dict = (const struct dict_node *)node;
            collect_macro_calls(dict->key, out);
            collect_macro_calls(dict->value, out);
            collect_macro_calls(dict->next, out);
            break;
        }
        case 'I':
        case 'W':
        case 'E':
        case 'T': {
            const struct flow *flow_node = (const struct flow *)node;
            collect_macro_calls(flow_node->cond, out);
            collect_macro_calls(flow_node->tl, out);
            collect_macro_calls(flow_node->el, out);
            break;
        }
        case 'P': {
            const struct forloop *loop = (const struct forloop *)node;
            collect_macro_calls(loop->init, out);
            collect_macro_calls(loop->cond, out);
            collect_macro_calls(loop->step, out);
            collect_macro_calls(loop->body, out);
            break;
        }
        case 'F': {
            const struct forinloop *loop = (const struct forinloop *)node;
            collect_macro_calls(loop->iterable, out);
            collect_macro_calls(loop->body, out);
            break;
        }
        case 'S': {
            const struct switch_node *sw = (const struct switch_node *)node;
            collect_macro_calls(sw->expr, out);
            collect_macro_calls(sw->cases, out);
            break;
        }
        case 'c': {
            const struct case_node *case_node = (const struct case_node *)node;
            collect_macro_calls(case_node->values, out);
            collect_macro_calls(case_node->body, out);
            collect_macro_calls(case_node->next, out);
            break;
        }
        case 'o': {
            const struct on_error_node *handler =
                (const struct on_error_node *)node;
            collect_macro_calls(handler->call, out);
            collect_macro_calls(handler->body, out);
            break;
        }
        case 'k':
            collect_macro_calls(((const struct is_node *)node)->value, out);
            break;
        case NODE_CAST:
            collect_macro_calls(((const struct cast_node *)node)->value, out);
            break;
        case 'x':
            collect_macro_calls(((const struct spread_node *)node)->value,
                                out);
            break;
        case 'Z': {
            const struct funcdef *func = (const struct funcdef *)node;
            for (const struct symlist *param = func->sl; param;
                 param = param->next) {
                struct symlist *mutable_param = (struct symlist *)param;
                collect_macro_calls(symlist_default_ast(mutable_param), out);
                collect_macro_calls(symlist_pattern_ast(mutable_param), out);
            }
            collect_macro_calls(func->ast, out);
            break;
        }
        case 'g':
            collect_macro_calls(((const struct label_node *)node)->stmt, out);
            break;
        case 'M':
        case '!':
        case '~':
        case 'b':
        case 'w':
        case 'n':
            collect_macro_calls(((const struct control_stmt *)node)->value,
                                out);
            break;
        default:
            break;
    }
}

bool macro_reaches(macro_entry *entry, const std::string &target,
                   std::unordered_set<std::string> &visited) {
    if (!entry || !visited.insert(entry->name).second)
        return false;
    std::vector<std::string> calls;
    collect_macro_calls(entry->body.body, calls);
    for (const std::string &call : calls) {
        if (call == target)
            return true;
        if (macro_reaches(find_macro(call.c_str()), target, visited))
            return true;
    }
    return false;
}

/* `self` can differ from entry->name for imported macros: a template keeps
 * the defining package's names while the local binding uses an alias. */
bool check_macro_cycle(const macro_entry &entry, const std::string &self,
                       int line, int column) {
    std::vector<std::string> calls;
    collect_macro_calls(entry.body.body, calls);
    std::unordered_set<std::string> visited;
    for (const std::string &call : calls) {
        if (call == entry.name)
            continue;
        if (call == self ||
            macro_reaches(find_macro(call.c_str()), entry.name, visited) ||
            macro_reaches(find_macro(call.c_str()), self, visited)) {
            report_at(line, column,
                      "recursive user macro calls are not allowed");
            return false;
        }
    }
    return true;
}

/* User macros may be registered under dotted canonical names, for example
 * `std.log.log`.  A dotted call is a 'j' node whose right side is a string
 * literal, so walk it back into a single canonical path. */
bool macro_callee_path(const struct ast *callee, std::string *path) {
    if (!callee)
        return false;
    if (callee->nodetype == 'N') {
        const struct symref *ref = (const struct symref *)callee;
        if (!ref->name || is_internal_name(ref->name))
            return false;
        if (path)
            *path = ref->name;
        return true;
    }
    if (callee->nodetype != 'j')
        return false;
    std::string base;
    if (!macro_callee_path(callee->l, &base))
        return false;
    const struct val *field = (const struct val *)callee->r;
    if (!field || field->nodetype != 'V' || !field->val ||
        field->val->type != T_string)
        return false;
    if (path)
        *path = base + "." + ((const string_value_t *)field->val)->value;
    return true;
}

void collect_args(const struct ast *node, std::vector<struct ast *> &out) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        collect_args(node->l, out);
        collect_args(node->r, out);
        return;
    }
    out.push_back((struct ast *)node);
}

void free_list_nodes(struct ast *node) {
    if (!node || node->nodetype != 'L')
        return;
    if (node->l && node->l->nodetype == 'L')
        free_list_nodes(node->l);
    if (node->r && node->r->nodetype == 'L')
        free_list_nodes(node->r);
    node->l = NULL;
    node->r = NULL;
    treefree(node);
}

void free_param_values(std::unordered_map<std::string, param_value> &values) {
    for (auto &entry : values) {
        treefree(entry.second.expr);
        for (struct ast *item : entry.second.exprs)
            treefree(item);
        treefree(entry.second.block);
        free_type_constraint(entry.second.type);
    }
    values.clear();
}

struct ast *expand_macro_impl(struct ast *receiver, struct ast *callee,
                              struct ast *args, struct ast *block,
                              int line, int column, bool generator);

bool constraint_contains(const user_macro_param &param,
                         const std::string &value) {
    return std::find(param.constraints.begin(), param.constraints.end(),
                     value) != param.constraints.end();
}

bool ident_value_allowed(const user_macro_param &param,
                         const std::string &ident) {
    if (param.constraints.empty())
        return true;
    return constraint_contains(param, ident);
}

bool is_expr_literal(const struct ast *node) {
    if (!node)
        return false;
    if (node->nodetype == 'V' || node->nodetype == NODE_ENUM_LITERAL)
        return true;
    if (node->nodetype == 'l') {
        const struct list_node *list = (const struct list_node *)node;
        return (!list->value || is_expr_literal(list->value)) &&
               (!list->next || is_expr_literal(list->next));
    }
    if (node->nodetype == 'd') {
        const struct dict_node *dict = (const struct dict_node *)node;
        return (!dict->key || is_expr_literal(dict->key)) &&
               (!dict->value || is_expr_literal(dict->value)) &&
               (!dict->next || is_expr_literal(dict->next));
    }
    if (node->nodetype == NODE_TUPLE) {
        const struct list_node *tuple = (const struct list_node *)node;
        return (!tuple->value || is_expr_literal(tuple->value)) &&
               (!tuple->next || is_expr_literal(tuple->next));
    }
    return false;
}

bool is_const_expr(const struct ast *node) {
    if (!node)
        return false;
    switch (node->nodetype) {
        case 'V':
        case NODE_ENUM_LITERAL:
            return true;
        case 'M':
        case '!':
        case '~':
            return is_const_expr(node->l);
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
            return is_const_expr(node->l) && is_const_expr(node->r);
        case 'l':
        case NODE_TUPLE: {
            const struct list_node *list = (const struct list_node *)node;
            return (!list->value || is_const_expr(list->value)) &&
                   (!list->next || is_const_expr(list->next));
        }
        case 'd': {
            const struct dict_node *dict = (const struct dict_node *)node;
            return (!dict->key || is_const_expr(dict->key)) &&
                   (!dict->value || is_const_expr(dict->value)) &&
                   (!dict->next || is_const_expr(dict->next));
        }
        default:
            return false;
    }
}

bool is_lvalue_expr(const struct ast *node) {
    if (!node)
        return false;
    if (node->nodetype == 'N' || node->nodetype == NODE_REF_TARGET)
        return true;
    if (node->nodetype == 'G' || node->nodetype == 'j')
        return is_lvalue_expr(node->l);
    return false;
}

bool expr_constraints_accept(const user_macro_param &param,
                             const struct ast *expr) {
    if (param.constraints.empty())
        return true;
    for (const std::string &constraint : param.constraints) {
        if (constraint == "lvalue") {
            if (!is_lvalue_expr(expr))
                return false;
        } else if (constraint == "const") {
            if (!is_const_expr(expr))
                return false;
        } else if (constraint == "literal") {
            if (!is_expr_literal(expr))
                return false;
        } else {
            return false;
        }
    }
    return true;
}

bool type_constraints_accept(const user_macro_param &param,
                             const struct type_constraint *type) {
    if (param.constraints.empty())
        return true;
    const char *name = type_constraint_name(type);
    return name && constraint_contains(param, name);
}

struct ast *expand_user_macro(macro_entry *entry, struct ast *receiver,
                              struct ast *args, struct ast *block,
                              int line, int column) {
    const user_macro_template &macro = entry->body;
    related_scope related(&macro);
    expansion_state state;
    state.macro = &macro;
    state.expansion_id = g_next_expansion_id++;
    state.call_line = line;
    state.call_column = column;
    /* Call-site fragments keep their own names, so clone them without the
     * template's hygiene renaming state. */
    expansion_state fragment_state = fragment_state_for(state);

    if (receiver) {
        param_value value;
        value.kind = user_macro_param_kind::expr;
        value.expr = clone_node(receiver, fragment_state,
                                clone_context::expr);
        state.values["recv"] = std::move(value);
        treefree(receiver);
        receiver = NULL;
    }

    std::vector<struct ast *> arg_values;
    collect_args(args, arg_values);
    const bool expects_block = !macro.params.empty() &&
        macro.params.back().kind == user_macro_param_kind::block;
    const std::size_t positional = macro.params.size() -
        (expects_block ? 1 : 0);
    const bool variadic = positional > 0 &&
        macro.params[positional - 1].kind ==
            user_macro_param_kind::expr_list;

    bool ok = true;
    if (expects_block) {
        if (!block) {
            report_at(line, column, "macro expects a block argument",
                      macro.name.c_str());
            ok = false;
        }
    } else if (block) {
        report_at(line, column, "macro does not accept a block",
                  macro.name.c_str());
        ok = false;
        treefree(block);
        block = NULL;
    }

    const std::size_t required = variadic ? positional - 1 : positional;
    if (variadic) {
        if (arg_values.size() < required) {
            report_at(line, column, "macro expects more expression arguments",
                      macro.name.c_str());
            ok = false;
        }
    } else if (arg_values.size() != required) {
        report_at(line, column, "macro expects a different number of arguments",
                  macro.name.c_str());
        ok = false;
    }

    for (std::size_t i = 0; i < macro.params.size() && ok; ++i) {
        const user_macro_param &param = macro.params[i];
        if (param.kind == user_macro_param_kind::block)
            break;
        param_value value;
        value.kind = param.kind;
        if (param.kind == user_macro_param_kind::expr_list) {
            for (std::size_t j = i; j < arg_values.size(); ++j) {
                if (arg_values[j] &&
                    arg_values[j]->nodetype == NODE_MACRO_TYPE_ARG) {
                    report_at(line, column,
                              "type argument cannot be used as an expression");
                    ok = false;
                    break;
                }
                struct ast *copy = clone_node(arg_values[j], fragment_state,
                                              clone_context::expr);
                value.exprs.push_back(copy);
            }
            if (!ok)
                break;
        } else if (i < arg_values.size()) {
            struct ast *arg = arg_values[i];
            if (arg->nodetype == 'x') {
                report_at(line, column,
                          "macro does not accept spread arguments",
                          macro.name.c_str());
                ok = false;
                break;
            }
            if (arg->nodetype == NODE_MACRO_TYPE_ARG) {
                if (param.kind != user_macro_param_kind::type) {
                    report_at(line, column,
                              "type argument requires a type fragment");
                    ok = false;
                    break;
                }
                value.type = macro_type_arg_take(arg);
                treefree(arg);
                arg_values[i] = NULL;
                if (!value.type) {
                    report_at(line, column, "type fragment expects a type name");
                    ok = false;
                    break;
                }
                if (!type_constraints_accept(param, value.type)) {
                    const char *failed_name = type_constraint_name(value.type);
                    std::string detail = failed_name ? failed_name : "";
                    report_at(line, column, "macro type constraint failed",
                              detail.c_str());
                    free_type_constraint(value.type);
                    value.type = NULL;
                    ok = false;
                    break;
                }
            } else if (param.kind == user_macro_param_kind::ident) {
                if (arg->nodetype != 'N' || is_internal_name(
                        ((const struct symref *)arg)->name)) {
                    report_at(line, column,
                              "ident fragment expects a plain identifier",
                              param.name.c_str());
                    ok = false;
                    break;
                }
                value.ident = ((const struct symref *)arg)->name;
                treefree(arg);
                arg_values[i] = NULL;
                if (!ident_value_allowed(param, value.ident)) {
                    report_at(line, column, "unknown macro ident value",
                              value.ident.c_str());
                    ok = false;
                    break;
                }
            } else if (param.kind == user_macro_param_kind::type) {
                value.type = type_from_arg(arg, line, column);
                if (!value.type) {
                    ok = false;
                    break;
                }
                if (!type_constraints_accept(param, value.type)) {
                    const char *failed_name = type_constraint_name(value.type);
                    std::string detail = failed_name ? failed_name : "";
                    report_at(line, column, "macro type constraint failed",
                              detail.c_str());
                    free_type_constraint(value.type);
                    value.type = NULL;
                    treefree(arg);
                    ok = false;
                    break;
                }
                treefree(arg);
                arg_values[i] = NULL;
            } else {
                if (!expr_constraints_accept(param, arg)) {
                    if (constraint_contains(param, "lvalue"))
                        report_at(line, column,
                                  "expr argument must be an lvalue");
                    else if (constraint_contains(param, "const"))
                        report_at(line, column,
                                  "expr argument must be constant");
                    else if (constraint_contains(param, "literal"))
                        report_at(line, column,
                                  "expr argument must be a literal");
                    else
                        report_at(line, column, "macro expr constraint failed",
                                  param.name.c_str());
                    ok = false;
                    break;
                }
                value.expr = clone_node(arg, fragment_state,
                                        clone_context::expr);
            }
        }
        state.values[param.name] = std::move(value);
    }

    if (expects_block && block) {
        param_value value;
        value.kind = user_macro_param_kind::block;
        state.values[macro.params.back().name] = std::move(value);
    }

    if (ok) {
        for (const user_macro_param &param : macro.params) {
            if (param.kind == user_macro_param_kind::block)
                break;
            auto it = state.values.find(param.name);
            if (it == state.values.end())
                continue;
            const param_value &value = it->second;
            if (value.kind == user_macro_param_kind::expr_list) {
                for (std::size_t j = 0; j < value.exprs.size(); ++j)
                    state.positional.push_back({&value, j, param.name});
            } else {
                state.positional.push_back({&value, 0, param.name});
            }
        }
    }

    if (expects_block && block) {
        auto it = state.values.find(macro.params.back().name);
        expansion_state block_state = fragment_state_for(state, true);
        it->second.block = clone_node(block, block_state, clone_context::stmt);
        block = NULL;
    }

    free_list_nodes(args);
    args = NULL;
    if (!ok || state.failed) {
        free_param_values(state.values);
        return NULL;
    }

    collect_declared(macro.body, state.declared);
    state.template_body = true;
    struct ast *result = clone_node(macro.body, state, clone_context::stmt);
    if (state.failed) {
        treefree(result);
        free_param_values(state.values);
        return NULL;
    }
    free_param_values(state.values);
    return result;
}

struct ast *expand_macro_impl(struct ast *receiver, struct ast *callee,
                              struct ast *args, struct ast *block,
                              int line, int column, bool generator) {
    if (g_expansion_depth > 64) {
        yyerror("macro expansion nesting is too deep");
        treefree(receiver);
        treefree(callee);
        treefree(args);
        treefree(block);
        return NULL;
    }
    ++g_expansion_depth;
    std::string name;
    if (macro_callee_path(callee, &name)) {
        macro_entry *entry = find_macro(name.c_str());
        if (entry) {
            if (receiver && !entry->body.postfix) {
                yyerror("macro %s is not a postfix macro", name.c_str());
                treefree(receiver);
                treefree(callee);
                treefree(args);
                treefree(block);
                --g_expansion_depth;
                return NULL;
            }
            if (!receiver && entry->body.postfix) {
                yyerror("postfix macro %s requires a receiver", name.c_str());
                treefree(callee);
                treefree(args);
                treefree(block);
                --g_expansion_depth;
                return NULL;
            }
            struct ast *result = expand_user_macro(entry, receiver, args,
                                                   block, line, column);
            treefree(callee);
            --g_expansion_depth;
            return result;
        }
    }
    struct ast *result = expand_builtin_macro(receiver, callee, args, block,
                                              line, column, generator);
    --g_expansion_depth;
    return result;
}

} // namespace

const char *macro_kind_spelling(user_macro_param_kind kind) {
    switch (kind) {
        case user_macro_param_kind::expr: return "expr";
        case user_macro_param_kind::ident: return "ident";
        case user_macro_param_kind::expr_list: return "expr...";
        case user_macro_param_kind::block: return "block";
        case user_macro_param_kind::type: return "type";
    }
    return "expr";
}

std::string macro_param_signature(const user_macro_param &param) {
    std::string text = param.name + ": " + macro_kind_spelling(param.kind);
    if (param.constraints.empty())
        return text;
    text += "[";
    for (std::size_t i = 0; i < param.constraints.size(); ++i) {
        if (i != 0)
            text += ", ";
        text += param.constraints[i];
    }
    text += "]";
    return text;
}

std::vector<user_macro_info> user_macros_snapshot() {
    std::vector<user_macro_info> result;
    result.reserve(g_macros.size());
    for (const macro_entry &entry : g_macros) {
        user_macro_info info;
        info.name = entry.body.name;
        info.source = entry.body.source;
        info.line = entry.body.line;
        info.column = entry.body.column;
        info.imported = entry.imported;
        std::string params;
        for (const user_macro_param &param : entry.body.params) {
            if (!params.empty())
                params += ", ";
            params += macro_param_signature(param);
        }
        info.signature = std::string(entry.body.postfix ? "postfix macro " : "macro ") +
                         info.name + "(" + params + ")";
        result.push_back(std::move(info));
    }
    return result;
}

void user_macros_reset() {
    g_macros.clear();
    user_macros_install_builtin_log();
}

void user_macros_push() {
    g_saved_macros.push_back(g_macros);
}

void user_macros_pop() {
    if (g_saved_macros.empty()) {
        g_macros.clear();
        return;
    }
    g_macros = std::move(g_saved_macros.back());
    g_saved_macros.pop_back();
}

void user_macros_set_template_mode(bool enabled) {
    g_template_mode = enabled;
}

void user_macros_set_defer_block_calls(bool enabled) {
    if (enabled) {
        ++g_defer_block_calls;
    } else if (g_defer_block_calls > 0) {
        --g_defer_block_calls;
    }
}

bool user_macro_arg_placeholder(const char *name, std::string *digits) {
    return macro_arg_index_of(name, digits);
}

bool user_macros_in_placeholder_context() {
    return g_template_mode || g_defer_block_calls > 0;
}

bool user_macro_callee_is_defined(struct ast *callee) {
    std::string name;
    return macro_callee_path(callee, &name) && find_macro(name.c_str()) != NULL;
}

bool user_macro_is_defined(const char *name) {
    return find_macro(name) != NULL;
}

bool user_macro_is_postfix(const char *name) {
    macro_entry *entry = find_macro(name);
    return entry && entry->body.postfix;
}

bool macro_name_is_defined(const char *name) {
    return user_macro_is_defined(name) || builtin_macro_is_defined(name);
}

bool macro_name_is_postfix(const char *name) {
    return user_macro_is_postfix(name) || builtin_macro_is_postfix(name);
}

void user_macros_set_export_key(const char *key) {
    g_export_key = key ? key : "";
}

std::string user_macros_export_key() {
    return g_export_key;
}

void user_macros_clear_exports() {
    g_exported_macros.clear();
    g_export_key.clear();
}

bool user_macros_has_exports(const char *key) {
    return key && g_exported_macros.contains(key);
}

bool user_macro_import_exported(const char *key, const char *name,
                                const char *alias, int line, int column) {
    if (!key || !name)
        return false;
    auto package = g_exported_macros.find(key);
    if (package == g_exported_macros.end()) {
        report_at(line, column, "package has no macro exports", key);
        return false;
    }
    auto found = package->second.find(name);
    if (found == package->second.end()) {
        report_at(line, column, "macro not exported by package", name);
        return false;
    }

    const exported_macro_entry &exported = found->second;
    /* Helpers visible at the definition point travel with the template.  A
     * macro already bound locally keeps its binding (local > imported). */
    for (const user_macro_template &helper : exported.env) {
        if (find_macro(helper.name.c_str()))
            continue;
        macro_entry entry;
        entry.name = helper.name;
        entry.body = helper;
        entry.imported = true;
        if (!check_macro_cycle(entry, helper.name, line, column))
            return false;
        g_macros.push_back(std::move(entry));
    }

    const char *binding = alias && *alias ? alias : name;
    if (find_macro(binding))
        return true;
    macro_entry imported;
    imported.name = binding;
    imported.body = exported.body;
    imported.imported = true;
    if (!check_macro_cycle(imported, binding, line, column))
        return false;
    imported.body.name = binding;
    g_macros.push_back(std::move(imported));
    return true;
}

bool user_macro_define(const char *name,
                       const std::vector<user_macro_param> &params,
                       struct ast *body, int line, int column, bool postfix) {
    if (!name || !*name) {
        report_at(line, column, "macro name must be an identifier");
        treefree(body);
        return false;
    }
    macro_entry *existing = find_macro(name);
    if (existing && !existing->imported) {
        report_at(line, column, "duplicate macro definition", name);
        treefree(body);
        return false;
    }

    user_macro_template macro;
    macro.name = name;
    macro.source = diag_current_source_name();
    macro.params = params;
    macro.body = body;
    macro.line = line;
    macro.column = column;
    macro.postfix = postfix;

    std::unordered_set<std::string> seen;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const user_macro_param &param = params[i];
        if (!seen.insert(param.name).second) {
            report_at(param.line, param.column, "duplicate macro parameter",
                      param.name.c_str());
            treefree(body);
            return false;
        }
        if (param.name == "recv") {
            report_at(param.line, param.column,
                      "macro parameter 'recv' is reserved for postfix receivers",
                      param.name.c_str());
            treefree(body);
            return false;
        }
        if (!param.constraints.empty() &&
            param.kind != user_macro_param_kind::ident &&
            param.kind != user_macro_param_kind::expr &&
            param.kind != user_macro_param_kind::type) {
            report_at(param.line, param.column,
                      "only expr, ident and type parameters support constraints",
                      param.name.c_str());
            treefree(body);
            return false;
        }
        std::unordered_set<std::string> allowed;
        for (const std::string &value : param.constraints) {
            if (!allowed.insert(value).second) {
                report_at(param.line, param.column,
                          "duplicate macro constraint value", value.c_str());
                treefree(body);
                return false;
            }
            if (param.kind == user_macro_param_kind::expr &&
                value != "lvalue" && value != "const" && value != "literal") {
                report_at(param.line, param.column,
                          "unknown macro expr constraint", value.c_str());
                treefree(body);
                return false;
            }
        }
        if (param.kind == user_macro_param_kind::block &&
            i + 1 != params.size()) {
            report_at(param.line, param.column,
                      "block fragment must be the last parameter",
                      param.name.c_str());
            treefree(body);
            return false;
        }
        const bool last_non_block =
            i + 1 == params.size() ||
            (i + 2 == params.size() &&
             params.back().kind == user_macro_param_kind::block);
        if (param.kind == user_macro_param_kind::expr_list && !last_non_block) {
            report_at(param.line, param.column,
                      "expr... fragment must be the last parameter",
                      param.name.c_str());
            treefree(body);
            return false;
        }
    }

    expansion_state validation;
    validation.macro = &macro;
    validation.validate_only = true;
    validation.template_body = true;
    if (macro.postfix) {
        /* `#recv` is implicit, so definition-time validation needs a dummy
         * expression binding just like declared fragments do. */
        param_value receiver;
        receiver.kind = user_macro_param_kind::expr;
        receiver.expr = newnullast();
        validation.values["recv"] = std::move(receiver);
    }
    for (const auto &param : params) {
        param_value value;
        value.kind = param.kind;
        switch (param.kind) {
            case user_macro_param_kind::expr:
                value.expr = newnullast();
                break;
            case user_macro_param_kind::ident:
                value.ident = param.name;
                break;
            case user_macro_param_kind::expr_list:
                value.exprs.push_back(newnullast());
                break;
            case user_macro_param_kind::block:
                value.block = newscope(NULL);
                break;
            case user_macro_param_kind::type:
                value.type = new_type_constraint(TYPE_ANY);
                break;
        }
        validation.values[param.name] = std::move(value);
    }
    collect_declared(body, validation.declared);
    struct ast *validation_copy = clone_node(body, validation,
                                             clone_context::stmt);
    treefree(validation_copy);
    free_param_values(validation.values);
    if (validation.failed) {
        treefree(body);
        return false;
    }
    const bool has_block_param = std::any_of(
        params.begin(), params.end(), [](const user_macro_param &param) {
            return param.kind == user_macro_param_kind::block;
        });
    for (const user_macro_param &param : params) {
        /* Parameters of a block-taking macro may be referenced from the
         * call-site block as `#N`, which definition-time validation cannot
         * see.  Defer that diagnostic instead of producing false positives. */
        if (has_block_param ||
            validation.used->find(param.name) != validation.used->end())
            continue;
        std::string message =
            "unused macro fragment '" + param.name + "'";
        diag_report_warning_with_related(param.line, param.column, "warning",
                                         message.c_str(), {});
    }

    std::vector<std::string> calls;
    collect_macro_calls(body, calls);
    std::unordered_set<std::string> visited;
    for (const std::string &call : calls) {
        if (call == name)
            continue;
        if (macro_reaches(find_macro(call.c_str()), name, visited)) {
            report_at(line, column, "recursive user macro calls are not allowed");
            treefree(body);
            return false;
        }
    }

    /* A same-file definition overrides any imported binding of the same name. */
    std::erase_if(g_macros, [&](const macro_entry &candidate) {
        return candidate.imported &&
               candidate.name == name;
    });
    macro_entry entry;
    entry.name = name;
    entry.body = macro;
    g_macros.push_back(std::move(entry));

    if (!g_export_key.empty()) {
        exported_macro_entry exported;
        exported.body = std::move(macro);
        for (const macro_entry &visible : g_macros) {
            if (visible.name != name)
                exported.env.push_back(visible.body);
        }
        g_exported_macros[g_export_key][name] = std::move(exported);
    }
    return true;
}

namespace {

char *dup_builtin_text(const char *text) {
    const std::size_t size = std::strlen(text) + 1;
    char *copy = (char *)std::malloc(size);
    if (!copy) {
        yyerror("out of space");
        std::exit(0);
    }
    std::memcpy(copy, text, size);
    return copy;
}

struct ast *param_ref(const char *prefix, const char *name) {
    const std::string text = std::string(prefix) + name;
    return newref(dup_builtin_text(text.c_str()));
}

struct ast *arg_list(struct ast *first, struct ast *second) {
    return newast('L', first, second);
}

struct ast *builtin(int id, struct ast *args) {
    return newcall(newbuiltin(id), args);
}

struct ast *member_call(struct ast *base, const char *field,
                        struct ast *args) {
    return newcall(newast('j', base, newstr(field)), args);
}

struct ast *guarded_call(struct ast *enabled, struct ast *body) {
    return newflow('T', enabled, newscope(body), newnullast());
}

std::vector<std::string> log_level_names() {
    std::vector<std::string> names;
    names.reserve(ski::log_levels::level_count);
    for (const ski::log_levels::level_info &level :
         ski::log_levels::levels)
        names.emplace_back(level.name);
    return names;
}

void install_log_macro(const char *name,
                       const std::vector<user_macro_param> &params,
                       struct ast *body) {
    if (find_macro(name))
        return;
    const std::string saved_export = user_macros_export_key();
    user_macros_set_export_key(nullptr);
    user_macro_define(name, params, body, 0, 0);
    user_macros_set_export_key(saved_export.c_str());
}

} // namespace

void user_macros_install_builtin_log() {
    std::vector<user_macro_param> log_params(3);
    log_params[0].kind = user_macro_param_kind::ident;
    log_params[0].name = "level";
    log_params[0].constraints = log_level_names();
    log_params[1].kind = user_macro_param_kind::expr;
    log_params[1].name = "message";
    log_params[2].kind = user_macro_param_kind::expr_list;
    log_params[2].name = "fields";

    struct ast *log_args = arg_list(
        param_ref(USER_MACRO_STRINGIFY_PREFIX, "level"),
        arg_list(param_ref(USER_MACRO_PARAM_PREFIX, "message"),
                 param_ref(USER_MACRO_EXPAND_PREFIX, "fields")));
    struct ast *log_body = guarded_call(
        builtin(B_log_enabled,
                param_ref(USER_MACRO_STRINGIFY_PREFIX, "level")),
        builtin(B_log_emit, log_args));
    install_log_macro("std.log.log", log_params, log_body);

    std::vector<user_macro_param> log_to_params(4);
    log_to_params[0].kind = user_macro_param_kind::expr;
    log_to_params[0].name = "logger";
    log_to_params[1].kind = user_macro_param_kind::ident;
    log_to_params[1].name = "level";
    log_to_params[1].constraints = log_level_names();
    log_to_params[2].kind = user_macro_param_kind::expr;
    log_to_params[2].name = "message";
    log_to_params[3].kind = user_macro_param_kind::expr_list;
    log_to_params[3].name = "fields";

    struct ast *binding = newvar(dup_builtin_text("__log_target"),
                                 param_ref(USER_MACRO_PARAM_PREFIX, "logger"));
    struct ast *to_args = arg_list(
        param_ref(USER_MACRO_STRINGIFY_PREFIX, "level"),
        arg_list(param_ref(USER_MACRO_PARAM_PREFIX, "message"),
                 param_ref(USER_MACRO_EXPAND_PREFIX, "fields")));
    struct ast *to_call = member_call(newref(dup_builtin_text("__log_target")),
                                      "emit", to_args);
    struct ast *to_enabled =
        member_call(newref(dup_builtin_text("__log_target")), "enabled",
                    param_ref(USER_MACRO_STRINGIFY_PREFIX, "level"));
    struct ast *branch = newflow('T', to_enabled, newscope(to_call),
                                 newnullast());
    struct ast *sequence = newast('L', binding, branch);
    install_log_macro("std.log.log_to", log_to_params, newscope(sequence));
}

static struct ast *expand_macro_common(struct ast *receiver,
                                       struct ast *callee, struct ast *args,
                                       struct ast *block, int line, int column,
                                       bool generator) {
    if (g_template_mode || g_defer_block_calls > 0) {
        return new_user_macro_call(receiver, callee, args, block, line,
                                   column, generator);
    }
    return expand_macro_impl(receiver, callee, args, block, line, column,
                             generator);
}

struct ast *expand_macro(struct ast *callee, struct ast *args,
                         struct ast *block, int line, int column,
                         bool generator) {
    return expand_macro_common(NULL, callee, args, block, line, column,
                               generator);
}

struct ast *expand_postfix_macro(struct ast *receiver, struct ast *callee,
                                 struct ast *args, struct ast *block,
                                 int line, int column, bool generator) {
    if (!receiver) {
        yyerror("postfix macro call requires a receiver");
        treefree(callee);
        treefree(args);
        treefree(block);
        return NULL;
    }
    return expand_macro_common(receiver, callee, args, block, line, column,
                               generator);
}

struct ast *expand_deferred_macro(struct ast *call) {
    if (!call || call->nodetype != NODE_USER_MACRO_CALL)
        return call;
    struct user_macro_call_node *node = (struct user_macro_call_node *)call;
    ++g_expansion_depth;
    struct ast *result = expand_macro_impl(node->receiver, node->callee,
                                           node->args, node->block, node->line,
                                           node->column, node->generator != 0);
    --g_expansion_depth;
    ast_node_free(node);
    return result;
}
