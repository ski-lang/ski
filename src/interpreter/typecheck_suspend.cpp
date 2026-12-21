#include "typecheck_suspend.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "diagnostics.h"
#include "typecheck.h"
#include "typecheck_mode.h"
#include "typecheck_types.h"
#include "valuetype.h"

#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace typecheck {
namespace detail {
namespace {

using ski::ast_analysis::AstWalkAction;

struct suspend_function {
    const struct funcdef *def = nullptr;
    std::string name;
    std::string source;
    std::string package;
    bool is_inout = false;
    bool is_generator = false;
    bool direct_suspend = false;
    bool may_suspend = false;
    int direct_line = 0;
    int direct_column = 0;
    std::unordered_set<std::string> calls;
    std::unordered_map<std::string, std::string> ref_aliases;
};

bool type_constraint_is_ref(const struct type_constraint *type) {
    return type && (type->kind == TYPE_REF || type->kind == TYPE_WEAK);
}

bool is_ref_wrap_call(const struct ast *node) {
    if (!node || node->nodetype != 'C')
        return false;
    const struct ufncall *call = (const struct ufncall *)node;
    if (!call->callee || call->callee->nodetype != 'V')
        return false;
    const struct val *callee = (const struct val *)call->callee;
    if (!callee->val || callee->val->type != T_builtin)
        return false;
    const int functype =
        ((const struct builtin_value_t *)callee->val)->functype;
    return functype == B_ref_wrap || functype == B_weak_wrap;
}

std::string last_component(const std::string &path) {
    const std::size_t dot = path.rfind('.');
    return dot == std::string::npos ? path : path.substr(dot + 1);
}

bool callee_path(const struct ast *callee, std::string &path) {
    if (!callee)
        return false;
    return flatten_path(callee, path);
}

std::string callee_name(const struct ast *callee) {
    if (!callee)
        return std::string();
    if (callee->nodetype == 'j' && callee->r &&
        callee->r->nodetype == 'V') {
        const struct value_t *value =
            ((const struct val *)callee->r)->val;
        if (value && value->type == T_string)
            return ((const struct string_value_t *)value)->value;
    }
    std::string path;
    if (!callee_path(callee, path))
        return std::string();
    return last_component(path);
}

bool call_is_direct_suspension(const struct ufncall *call) {
    if (!call)
        return false;
    if (call->wait_sugar)
        return true;
    const std::string name = callee_name(call->callee);
    if (name == "wait")
        return true;
    static const std::string kAsyncSuffix = "_async";
    return name.size() > kAsyncSuffix.size() &&
           name.compare(name.size() - kAsyncSuffix.size(),
                        kAsyncSuffix.size(), kAsyncSuffix) == 0;
}

void walk_body(const struct ast *root,
               const std::function<AstWalkAction(const struct ast *)> &enter,
               const std::function<void(const struct ast *)> &leave) {
    if (!root)
        return;
    ski::ast_analysis::walk_ast(
        root,
        [&](const struct ast *node) -> AstWalkAction {
            if (!node)
                return AstWalkAction::Continue;
            /* Nested function/lambda bodies are only executed on a call. */
            if (node != root && node->nodetype == 'Z')
                return AstWalkAction::SkipChildren;
            return enter ? enter(node) : AstWalkAction::Continue;
        },
        leave);
}

void collect_named_defs(
    const struct ast *node,
    std::unordered_map<const struct funcdef *, std::string> &names) {
    if (!node)
        return;
    switch (node->nodetype) {
        case 'L':
            collect_named_defs(node->l, names);
            collect_named_defs(node->r, names);
            return;
        case 'D': {
            const struct symdef *def = (const struct symdef *)node;
            if (def->name && *def->name && def->v &&
                def->v->nodetype == 'Z')
                names.emplace((const struct funcdef *)def->v, def->name);
            return;
        }
        case 'H': {
            const struct impl_node *impl =
                (const struct impl_node *)node;
            for (const struct struct_member *member = impl->methods;
                 member; member = member->next) {
                if (member->func && member->func->nodetype == 'Z' &&
                    member->name && *member->name)
                    names.emplace(
                        (const struct funcdef *)member->func,
                        member->name);
            }
            return;
        }
        case 'Y': {
            const struct struct_node *structure =
                (const struct struct_node *)node;
            for (const struct struct_member *member = structure->members;
                 member; member = member->next) {
                if (member->func && member->func->nodetype == 'Z' &&
                    member->name && *member->name)
                    names.emplace(
                        (const struct funcdef *)member->func,
                        member->name);
            }
            return;
        }
        case 'Z': {
            const struct funcdef *def = (const struct funcdef *)node;
            if (def->name && *def->name)
                names.emplace(def, def->name);
            return;
        }
        case 'K':
            collect_named_defs(
                ((const struct package_node *)node)->body, names);
            return;
        default:
            return;
    }
}

void add_call_name(suspend_function &info, std::string name) {
    if (name.empty())
        return;
    info.calls.insert(std::move(name));
}

bool ref_field_name(const struct ast *callee, std::string &name) {
    if (!callee || callee->nodetype != 'j' || !callee->r ||
        callee->r->nodetype != 'V')
        return false;
    const struct value_t *value =
        ((const struct val *)callee->r)->val;
    if (!value || value->type != T_string)
        return false;
    name = ((const struct string_value_t *)value)->value;
    return true;
}

bool is_ref_target_expr(
    const struct ast *expr,
    const suspend_function &info,
    const std::unordered_set<std::string> &ref_fields,
    std::string &group) {
    if (!expr)
        return false;
    if (expr->nodetype == 'N') {
        const char *name = ((const struct symref *)expr)->name;
        if (!name || !*name)
            return false;
        auto found = info.ref_aliases.find(name);
        if (found == info.ref_aliases.end())
            return false;
        group = found->second;
        return true;
    }
    if (expr->nodetype == 'j') {
        std::string field;
        if (!ref_field_name(expr, field) || !ref_fields.contains(field))
            return false;
        group = "field:" + field;
        return true;
    }
    return false;
}

void collect_ref_groups(suspend_function &info,
                        const std::unordered_set<std::string> &ref_fields) {
    if (!info.def)
        return;
    for (struct symlist *item = info.def->sl; item; item = item->next) {
        const char *name =
            item->sym && item->sym->name ? item->sym->name : "";
        if (!name || !*name || std::strcmp(name, "self") == 0)
            continue;
        if (type_constraint_is_ref(item->type))
            info.ref_aliases.emplace(name, name);
    }
    walk_body(
        info.def->ast,
        [&](const struct ast *node) -> AstWalkAction {
            if (node->nodetype != 'D')
                return AstWalkAction::Continue;
            const struct symdef *def = (const struct symdef *)node;
            const char *name = def->name ? def->name : "";
            if (!name || !*name || std::strcmp(name, "self") == 0)
                return AstWalkAction::Continue;
            std::string group;
            if (is_ref_target_expr(def->v, info, ref_fields, group)) {
                info.ref_aliases[name] = group;
            } else if (type_constraint_is_ref(def->type) ||
                       is_ref_wrap_call(def->v)) {
                info.ref_aliases[name] = name;
            }
            return AstWalkAction::Continue;
        },
        std::function<void(const struct ast *)>());
}

bool target_may_suspend(
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::vector<suspend_function> &functions,
    const std::string &name, int self_index) {
    if (name.empty())
        return false;
    auto found = by_name.find(name);
    if (found == by_name.end())
        return false;
    for (int target : found->second) {
        if (target < 0 ||
            static_cast<std::size_t>(target) >= functions.size())
            continue;
        const suspend_function &callee = functions[target];
        if (callee.is_generator)
            continue;
        if (callee.may_suspend)
            return true;
        if (target == self_index && callee.may_suspend)
            return true;
    }
    return false;
}

bool call_may_suspend(
    const struct ufncall *call,
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::vector<suspend_function> &functions, int self_index) {
    if (!call)
        return false;
    if (call_is_direct_suspension(call))
        return true;
    return target_may_suspend(by_name, functions,
                              callee_name(call->callee), self_index);
}

int find_suspend_site(
    const suspend_function &info,
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::vector<suspend_function> &functions, int self_index,
    int &line, int &column) {
    int found = 0;
    walk_body(
        info.def ? info.def->ast : nullptr,
        [&](const struct ast *node) -> AstWalkAction {
            if (node->nodetype == 'C') {
                const struct ufncall *call =
                    (const struct ufncall *)node;
                if (call_may_suspend(call, by_name, functions,
                                     self_index)) {
                    line = node->line;
                    column = node->column;
                    found = 1;
                    return AstWalkAction::Stop;
                }
            } else if (node->nodetype == 'w') {
                line = node->line;
                column = node->column;
                found = 1;
                return AstWalkAction::Stop;
            }
            return AstWalkAction::Continue;
        },
        std::function<void(const struct ast *)>());
    return found;
}

struct ref_event {
    std::size_t order = 0;
    bool suspension = false;
    int line = 0;
    int column = 0;
};

void warn_suspension(const suspend_function &info, int line, int column,
                     const std::string &message,
                     std::unordered_set<std::string> &emitted) {
    std::string key = std::to_string(line);
    key += ':';
    key += std::to_string(column);
    key += ':';
    key += message;
    if (!emitted.insert(key).second)
        return;
    const std::string saved_source = diag_current_source_name();
    const std::string saved_package = diag_current_package_name();
    diag_set_source_name(info.source);
    diag_set_package_name(info.package);
    diag_report_warning(line, column, "type warning", message.c_str());
    diag_set_source_name(saved_source);
    diag_set_package_name(saved_package);
}

void collect_ref_fields(const struct ast *node,
                        std::unordered_set<std::string> &fields) {
    if (!node)
        return;
    ski::ast_analysis::walk_ast(
        node,
        [&](const struct ast *current) -> AstWalkAction {
            if (!current)
                return AstWalkAction::Continue;
            if (current->nodetype == 'Y') {
                const struct struct_node *structure =
                    (const struct struct_node *)current;
                for (const struct struct_member *member =
                         structure->members;
                     member; member = member->next) {
                    if (member->nodetype != 'm' && member->name &&
                        *member->name &&
                        type_constraint_is_ref(member->type))
                        fields.insert(member->name);
                }
            } else if (current->nodetype == NODE_ENUM_VARIANT) {
                const struct enum_variant *variant =
                    (const struct enum_variant *)current;
                for (const struct struct_member *member =
                         variant->fields;
                     member; member = member->next) {
                    if (member->nodetype != 'm' && member->name &&
                        *member->name &&
                        type_constraint_is_ref(member->type))
                        fields.insert(member->name);
                }
            }
            return AstWalkAction::Continue;
        });
}

std::string hidden_body_key(const std::string &name) {
    static const std::string prefix = "$body$";
    if (name.compare(0, prefix.size(), prefix) != 0)
        return std::string();
    const std::string rest = name.substr(prefix.size());
    std::vector<std::string> parts;
    std::size_t begin = 0;
    while (begin <= rest.size()) {
        const std::size_t split = rest.find('$', begin);
        if (split == std::string::npos) {
            parts.push_back(rest.substr(begin));
            break;
        }
        parts.push_back(rest.substr(begin, split - begin));
        begin = split + 1;
    }
    if (parts.size() < 5)
        return std::string();
    const std::size_t count = parts.size();
    return parts[count - 4] + ":" + parts[count - 3] + ":" +
           parts[count - 2];
}

} // namespace

void check_suspension_safety(const std::vector<suspend_unit> &items) {
    if (items.empty() || suppressed() || mode() == Mode::Off ||
        mode() == Mode::Loose)
        return;

    std::unordered_map<const struct funcdef *, std::string> names;
    for (const suspend_unit &item : items) {
        if (item.node)
            collect_named_defs(item.node, names);
    }
    std::unordered_set<std::string> ref_fields;
    for (const suspend_unit &item : items) {
        if (item.node)
            collect_ref_fields(item.node, ref_fields);
    }

    std::vector<suspend_function> functions;
    std::unordered_map<const struct funcdef *, int> by_def;
    for (const suspend_unit &item : items) {
        if (!item.node)
            continue;
        ski::ast_analysis::walk_ast(
            item.node,
            [&](const struct ast *node) -> AstWalkAction {
                if (!node || node->nodetype != 'Z')
                    return AstWalkAction::Continue;
                const struct funcdef *def =
                    (const struct funcdef *)node;
                if (by_def.contains(def))
                    return AstWalkAction::Continue;
                suspend_function info;
                info.def = def;
                info.source = item.source;
                info.package = item.package;
                auto named = names.find(def);
                if (named != names.end())
                    info.name = named->second;
                else if (def->name && *def->name)
                    info.name = def->name;
                else
                    info.name = "<lambda>";
                info.is_inout = def->sl && def->sl->inout_receiver;
                info.is_generator = def->is_generator != 0;
                collect_ref_groups(info, ref_fields);
                by_def.emplace(def, static_cast<int>(functions.size()));
                functions.push_back(std::move(info));
                return AstWalkAction::Continue;
            });
    }

    std::unordered_map<std::string, std::vector<int>> by_name;
    for (std::size_t i = 0; i < functions.size(); ++i)
        by_name[functions[i].name].push_back(static_cast<int>(i));

    std::unordered_map<std::string, int> hidden_by_key;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const std::string key = hidden_body_key(functions[i].name);
        if (!key.empty())
            hidden_by_key.emplace(key, static_cast<int>(i));
    }
    std::unordered_map<int, int> wrapper_hidden;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const suspend_function &info = functions[i];
        if (!info.def || (!info.name.empty() && info.name[0] == '$'))
            continue;
        const std::string key = info.name + ":" +
                                std::to_string(info.def->line) + ":" +
                                std::to_string(info.def->column);
        auto hidden = hidden_by_key.find(key);
        if (hidden != hidden_by_key.end() &&
            hidden->second != static_cast<int>(i))
            wrapper_hidden.emplace(static_cast<int>(i), hidden->second);
    }

    for (std::size_t i = 0; i < functions.size(); ++i) {
        suspend_function &info = functions[i];
        walk_body(
            info.def ? info.def->ast : nullptr,
            [&](const struct ast *node) -> AstWalkAction {
                if (node->nodetype == 'C') {
                    const struct ufncall *call =
                        (const struct ufncall *)node;
                    if (call_is_direct_suspension(call) &&
                        !info.direct_suspend) {
                        info.direct_suspend = true;
                        info.direct_line = node->line;
                        info.direct_column = node->column;
                    }
                    add_call_name(info, callee_name(call->callee));
                }
                return AstWalkAction::Continue;
            },
            std::function<void(const struct ast *)>());
        info.may_suspend = info.direct_suspend;
    }

    bool changed = true;
    for (int pass = 0; changed && pass < 32; ++pass) {
        changed = false;
        for (std::size_t i = 0; i < functions.size(); ++i) {
            if (functions[i].may_suspend)
                continue;
            auto hidden = wrapper_hidden.find(static_cast<int>(i));
            if (hidden != wrapper_hidden.end() &&
                hidden->second >= 0 &&
                static_cast<std::size_t>(hidden->second) < functions.size() &&
                functions[hidden->second].may_suspend) {
                functions[i].may_suspend = true;
                changed = true;
                continue;
            }
            for (const std::string &call : functions[i].calls) {
                if (!target_may_suspend(
                        by_name, functions, call,
                        static_cast<int>(i)))
                    continue;
                functions[i].may_suspend = true;
                changed = true;
                break;
            }
        }
    }

    std::unordered_set<std::string> emitted;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        suspend_function &info = functions[i];
        if (!info.def)
            continue;
        /* Internal lowered helper names are implementation details; the
         * user-visible method wrapper carries the diagnostic when it is
         * itself inout. */
        const bool internal = info.name.empty() || info.name[0] == '$';
        int line = info.direct_line;
        int column = info.direct_column;
        if (info.is_inout && info.may_suspend && !internal) {
            if ((line <= 0 || column <= 0) &&
                !find_suspend_site(info, by_name, functions,
                                   static_cast<int>(i), line, column)) {
                line = info.def->line;
                column = info.def->column;
            }
            std::string message =
                "&self method '" + info.name +
                "' may suspend while holding the receiver snapshot; avoid "
                "crossing await/wait during inout modification or use a "
                "single-owner/lock design";
            warn_suspension(info, line, column, message, emitted);
        }

        std::unordered_map<std::string, std::vector<ref_event>> uses;
        std::vector<ref_event> suspensions;
        std::size_t order = 0;
        walk_body(
            info.def->ast,
            [&](const struct ast *node) -> AstWalkAction {
                if (node->nodetype == 'N') {
                    const char *name =
                        ((const struct symref *)node)->name;
                    if (name) {
                        auto alias = info.ref_aliases.find(name);
                        if (alias != info.ref_aliases.end())
                            uses[alias->second].push_back(
                                {order++, false, node->line,
                                 node->column});
                    }
                } else if (node->nodetype == 'j') {
                    std::string field;
                    if (ref_field_name(node, field) &&
                        ref_fields.contains(field))
                        uses["field:" + field].push_back(
                            {order++, false, node->line, node->column});
                }
                return AstWalkAction::Continue;
            },
            [&](const struct ast *node) {
                if (node->nodetype == 'C') {
                    const struct ufncall *call =
                        (const struct ufncall *)node;
                    if (call_may_suspend(
                            call, by_name, functions,
                            static_cast<int>(i))) {
                        suspensions.push_back(
                            {order++, true, node->line, node->column});
                    }
                } else if (node->nodetype == 'w') {
                    suspensions.push_back(
                        {order++, true, node->line, node->column});
                }
            });
        for (const auto &entry : uses) {
            const std::string &group = entry.first;
            const std::vector<ref_event> &group_uses = entry.second;
            int suspend_line = 0;
            int suspend_column = 0;
            for (const ref_event &suspension : suspensions) {
                bool before = false;
                bool after = false;
                for (const ref_event &use : group_uses) {
                    if (use.order < suspension.order)
                        before = true;
                    else if (use.order > suspension.order)
                        after = true;
                    if (before && after)
                        break;
                }
                if (before && after) {
                    suspend_line = suspension.line;
                    suspend_column = suspension.column;
                    break;
                }
            }
            if (suspend_line <= 0 || suspend_column <= 0)
                continue;
            static const std::string kFieldPrefix = "field:";
            const bool field_group =
                group.compare(0, kFieldPrefix.size(), kFieldPrefix) == 0;
            const std::string display =
                field_group ? group.substr(kFieldPrefix.size()) : group;
            std::string message =
                std::string("ref ") + (field_group ? "field '" : "variable '") +
                display +
                "' is used across a suspension point; avoid read-modify-write "
                "across await/wait or protect it with a lock/single owner";
            warn_suspension(info, suspend_line, suspend_column, message,
                            emitted);
        }
    }
}

} // namespace detail
} // namespace typecheck
} // namespace ski
