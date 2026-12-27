#include "compiler.h"

#include "ast.h"
#include "ast_analysis.h"
#include "value_runtime.h"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

using ski::bc::SourceLoc;
using ski::ast_analysis::AstWalkAction;

struct defer_declaration_site {
    std::string name;
    SourceLoc loc;
};

SKI_THREAD_LOCAL int defer_error_line = 0;
SKI_THREAD_LOCAL int defer_error_column = 0;

static SourceLoc defer_node_loc(const struct ast *node) {
    SourceLoc loc;
    if (node) {
        loc.line = node->line > 0 ? node->line : 1;
        loc.column = node->column > 0 ? node->column : 1;
    }
    return loc;
}

static bool defer_loc_after(const SourceLoc &later,
                            const SourceLoc &earlier) {
    return later.line > earlier.line ||
           (later.line == earlier.line && later.column > earlier.column);
}

static void collect_defer_declaration_sites(
    const struct ast *node,
    std::vector<defer_declaration_site> &sites) {
    if (!node)
        return;
    auto record = [&](const char *name) {
        if (name && *name)
            sites.push_back({name, defer_node_loc(node)});
    };
    switch (node->nodetype) {
        case 'D': {
            struct symdef *def = (struct symdef *)node;
            record(def->name);
            collect_defer_declaration_sites(def->v, sites);
            return;
        }
        case 'Z': {
            struct funcdef *def = (struct funcdef *)node;
            record(def->name);
            /* Nested function body is a separate scope. */
            return;
        }
        case 'F': {
            struct forinloop *loop = (struct forinloop *)node;
            record(loop->name);
            record(loop->value_name);
            collect_defer_declaration_sites(loop->iterable, sites);
            collect_defer_declaration_sites(loop->body, sites);
            return;
        }
        case 'o': {
            struct on_error_node *handler =
                (struct on_error_node *)node;
            record(handler->name);
            collect_defer_declaration_sites(handler->call, sites);
            collect_defer_declaration_sites(handler->body, sites);
            return;
        }
        case '7': {
            struct match_node *match = (struct match_node *)node;
            collect_defer_declaration_sites(match->expr, sites);
            for (struct match_arm *arm =
                     (struct match_arm *)match->arms;
                 arm; arm = (struct match_arm *)arm->next) {
                if (arm->pattern) {
                    std::vector<std::string> bindings;
                    ski::ast_analysis::collect_pattern_bindings(arm->pattern,
                                                       bindings);
                    for (const std::string &name : bindings)
                        sites.push_back({name, defer_node_loc(
                                                    (struct ast *)arm)});
                }
                collect_defer_declaration_sites(arm->guard, sites);
                collect_defer_declaration_sites(arm->body, sites);
            }
            return;
        }
        case NODE_DESTRUCTURE: {
            struct destructure_node *d =
                (struct destructure_node *)node;
            std::vector<std::string> bindings;
            ski::ast_analysis::collect_pattern_bindings(d->pattern, bindings);
            for (const std::string &name : bindings)
                sites.push_back({name, defer_node_loc(node)});
            collect_defer_declaration_sites(d->value, sites);
            return;
        }
        case 'J': {
            struct import_node *imp = (struct import_node *)node;
            if (imp->selections) {
                for (const struct import_selection *sel = imp->selections;
                     sel; sel = sel->next)
                    record(sel->alias ? sel->alias : sel->name);
                return;
            }
            record(imp->alias ? imp->alias
                              : import_binding_name(imp->path));
            return;
        }
        case 'Y':
        case 'H':
        case 't':
        case '<':
        case '>':
        case 'K':
            return;
        case 'X':
            collect_defer_declaration_sites(
                ((struct nscope *)node)->ast, sites);
            return;
        case 'L':
            collect_defer_declaration_sites(node->l, sites);
            collect_defer_declaration_sites(node->r, sites);
            return;
        case 'I':
        case 'T': {
            struct flow *f = (struct flow *)node;
            collect_defer_declaration_sites(f->cond, sites);
            collect_defer_declaration_sites(f->tl, sites);
            collect_defer_declaration_sites(f->el, sites);
            return;
        }
        case 'W': {
            struct flow *f = (struct flow *)node;
            collect_defer_declaration_sites(f->cond, sites);
            collect_defer_declaration_sites(f->tl, sites);
            return;
        }
        case 'E': {
            struct flow *f = (struct flow *)node;
            collect_defer_declaration_sites(f->tl, sites);
            collect_defer_declaration_sites(f->cond, sites);
            return;
        }
        case 'P': {
            struct forloop *f = (struct forloop *)node;
            collect_defer_declaration_sites(f->init, sites);
            collect_defer_declaration_sites(f->cond, sites);
            collect_defer_declaration_sites(f->step, sites);
            collect_defer_declaration_sites(f->body, sites);
            return;
        }
        case 'S': {
            struct switch_node *s = (struct switch_node *)node;
            collect_defer_declaration_sites(s->expr, sites);
            for (struct case_node *c = (struct case_node *)s->cases; c;
                 c = (struct case_node *)c->next) {
                collect_defer_declaration_sites(c->values, sites);
                collect_defer_declaration_sites(c->body, sites);
            }
            return;
        }
        case 'R':
            collect_defer_declaration_sites(((struct fnret *)node)->v,
                                            sites);
            return;
        case 'C': {
            struct ufncall *call = (struct ufncall *)node;
            collect_defer_declaration_sites(call->callee, sites);
            collect_defer_declaration_sites(call->args, sites);
            return;
        }
        case '=': {
            struct symasgn *asgn = (struct symasgn *)node;
            collect_defer_declaration_sites(asgn->target, sites);
            collect_defer_declaration_sites(asgn->v, sites);
            return;
        }
        case 'a': {
            struct compound_asgn *asgn = (struct compound_asgn *)node;
            collect_defer_declaration_sites(asgn->target, sites);
            collect_defer_declaration_sites(asgn->v, sites);
            return;
        }
        case 'U':
            collect_defer_declaration_sites(
                ((struct incdec_node *)node)->target, sites);
            return;
        case 'u':
        case 'v':
        case 'p':
            collect_defer_declaration_sites(
                ((struct control_stmt *)node)->value, sites);
            return;
        case 'b':
        case 'w':
            collect_defer_declaration_sites(node->l, sites);
            return;
        case 'g':
            collect_defer_declaration_sites(
                ((struct label_node *)node)->stmt, sites);
            return;
        case NODE_FUNCTION_BODY:
            collect_defer_declaration_sites(node->l, sites);
            return;
        case NODE_GOTO:
            return;
        case 'l':
        case NODE_TUPLE: {
            for (struct list_node *item = (struct list_node *)node; item;
                 item = (struct list_node *)item->next)
                collect_defer_declaration_sites(item->value, sites);
            return;
        }
        case 'd': {
            for (struct dict_node *entry = (struct dict_node *)node;
                 entry;
                 entry = (struct dict_node *)entry->next) {
                collect_defer_declaration_sites(entry->key, sites);
                collect_defer_declaration_sites(entry->value, sites);
            }
            return;
        }
        case 'k':
            collect_defer_declaration_sites(
                ((struct is_node *)node)->value, sites);
            return;
        case 'x':
            collect_defer_declaration_sites(
                ((struct spread_node *)node)->value, sites);
            return;
        case 'y':
        case '?': {
            struct struct_init *init =
                node->nodetype == 'y'
                    ? ((struct struct_lit_node *)node)->fields
                    : ((struct enum_lit_node *)node)->fields;
            for (; init; init = init->next)
                collect_defer_declaration_sites(init->value, sites);
            return;
        }
        case 'n':
            collect_defer_declaration_sites(node->l, sites);
            return;
        case NODE_CAST:
            collect_defer_declaration_sites(
                ((struct cast_node *)node)->value, sites);
            return;
        case 'N':
        case 'V':
        case 'B':
        case 'O':
        case '#':
        case NODE_INCLUDE:
        case NODE_EXPORT_NAME:
            return;
        default:
            collect_defer_declaration_sites(node->l, sites);
            collect_defer_declaration_sites(node->r, sites);
            return;
    }
}

static bool validate_defer_body(const struct ast *body,
                                std::string &error);

static void validate_defer_members(struct struct_member *member,
                                   std::string &error, bool &ok) {
    for (; member && ok; member = member->next) {
        if (!member->func || member->func->nodetype != 'Z')
            continue;
        struct funcdef *def = (struct funcdef *)member->func;
        if (!validate_defer_body(def->ast, error))
            ok = false;
    }
}

static bool validate_defer_body(const struct ast *body,
                                std::string &error) {
    if (!body)
        return true;

    std::vector<defer_declaration_site> sites;
    collect_defer_declaration_sites(body, sites);

    bool ok = true;
    auto enter = [&](const struct ast *node) {
        if (!ok)
            return AstWalkAction::Stop;
        switch (node->nodetype) {
            case 'n': {
                std::unordered_set<std::string> referenced;
                ski::ast_analysis::collect_referenced_names(node->l,
                                                              referenced);
                std::vector<std::string> later;
                for (const std::string &name : referenced) {
                    if (name.empty())
                        continue;
                    for (const defer_declaration_site &site : sites) {
                        if (site.name != name)
                            continue;
                        if (defer_loc_after(site.loc, defer_node_loc(node))) {
                            later.push_back(name);
                            break;
                        }
                    }
                }
                if (!later.empty()) {
                    std::sort(later.begin(), later.end());
                    defer_error_line =
                        node->line > 0 ? node->line : 1;
                    defer_error_column =
                        node->column > 0 ? node->column : 1;
                    error = "defer at ";
                    error += std::to_string(defer_error_line);
                    error += ":";
                    error += std::to_string(defer_error_column);
                    error += " references ";
                    error += later[0];
                    for (size_t i = 1; i < later.size(); ++i) {
                        error += (i + 1 == later.size()) ? " and " : ", ";
                        error += later[i];
                    }
                    error += " before its declaration";
                    ok = false;
                    return AstWalkAction::Stop;
                }
                return AstWalkAction::Continue;
            }
            case 'Z': {
                struct funcdef *def = (struct funcdef *)node;
                if (!validate_defer_body(def->ast, error))
                    ok = false;
                return ok ? AstWalkAction::SkipChildren
                          : AstWalkAction::Stop;
            }
            case 'Y': {
                struct struct_node *decl = (struct struct_node *)node;
                validate_defer_members(decl->members, error, ok);
                return ok ? AstWalkAction::SkipChildren
                          : AstWalkAction::Stop;
            }
            case 'H': {
                struct impl_node *impl = (struct impl_node *)node;
                validate_defer_members(impl->methods, error, ok);
                return ok ? AstWalkAction::SkipChildren
                          : AstWalkAction::Stop;
            }
            case 'K': {
                struct package_node *package = (struct package_node *)node;
                if (!validate_defer_body(package->body, error))
                    ok = false;
                return ok ? AstWalkAction::SkipChildren
                          : AstWalkAction::Stop;
            }
            case 't':
            case '<':
            case '>':
            case 'J':
                return AstWalkAction::SkipChildren;
            default:
                return AstWalkAction::Continue;
        }
    };

    ski::ast_analysis::walk_ast(body, enter);
    return ok;
}

} // namespace

bool ski_validate_defer_references(struct ast *statement,
                                     std::string &error,
                                     int *error_line,
                                     int *error_column) {
    defer_error_line = 0;
    defer_error_column = 0;
    if (error_line)
        *error_line = 0;
    if (error_column)
        *error_column = 0;
    if (!statement)
        return true;
    bool ok = false;
    switch (statement->nodetype) {
        case 'Z': {
            struct funcdef *def = (struct funcdef *)statement;
            ok = validate_defer_body(def->ast, error);
            break;
        }
        case 'Y': {
            struct struct_node *decl = (struct struct_node *)statement;
            ok = true;
            validate_defer_members(decl->members, error, ok);
            break;
        }
        case 'H': {
            struct impl_node *impl = (struct impl_node *)statement;
            ok = true;
            validate_defer_members(impl->methods, error, ok);
            break;
        }
        case 'K': {
            struct package_node *package =
                (struct package_node *)statement;
            ok = validate_defer_body(package->body, error);
            break;
        }
        default:
            ok = validate_defer_body(statement, error);
            break;
    }
    if (!ok) {
        if (error_line)
            *error_line = defer_error_line;
        if (error_column)
            *error_column = defer_error_column;
    }
    return ok;
}
