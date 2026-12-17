#include "user_macros_internal.h"

#include "diagnostics.h"
#include "macros.h"
#include "typecheck_types.h"

#include <algorithm>

namespace ski {
namespace user_macros_internal {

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
    if (param.type_constraints.empty())
        return true;
    const ski::typecheck::TypeNode *actual =
        ski::typecheck::type_from_constraint(type);
    for (const ski::typecheck::TypeNode *constraint :
         param.type_constraints) {
        if (ski::typecheck::detail::match_type(actual, constraint) ==
            ski::typecheck::detail::MatchResult::Ok)
            return true;
    }
    return false;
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

} // namespace user_macros_internal
} // namespace ski
