#include "user_macros_internal.h"

namespace ski {
namespace user_macros_internal {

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
        case NODE_GENERIC_APPLY:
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


} // namespace user_macros_internal
} // namespace ski
