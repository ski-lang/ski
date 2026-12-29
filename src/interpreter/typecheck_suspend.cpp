#include "typecheck_suspend.h"

#include "ast.h"
#include "ast_analysis.h"
#include "builtin_ids.h"
#include "builtin_suspend.h"
#include "diagnostics.h"
#include "typecheck.h"
#include "typecheck_mode.h"
#include "typecheck_types.h"
#include "valuetype.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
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
    bool direct_write_receiver = false;
    bool may_write_receiver = false;
    int direct_line = 0;
    int direct_column = 0;
    std::unordered_set<std::string> calls;
    std::unordered_set<int> call_targets;
    std::unordered_set<std::string> receiver_calls;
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
    if (name == "wait") {
        if (call->task_wait)
            return true;
        std::string path;
        if (callee_path(call->callee, path) &&
            (path == "std.task.wait" || path == "task.wait"))
            return true;
    }
    static const std::string kAsyncSuffix = "_async";
    if (name.size() > kAsyncSuffix.size() &&
        name.compare(name.size() - kAsyncSuffix.size(),
                     kAsyncSuffix.size(), kAsyncSuffix) == 0)
        return true;
    /* Builtin suspension metadata (shared with the registry). */
    std::string path;
    if (callee_path(call->callee, path) && builtin_path_may_suspend(path))
        return true;
    return false;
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
    ski::ast_analysis::walk_ast(
        node,
        [&](const struct ast *current) -> AstWalkAction {
            if (!current)
                return AstWalkAction::Continue;
            switch (current->nodetype) {
                case 'D': {
                    const struct symdef *def =
                        (const struct symdef *)current;
                    if (def->name && *def->name && def->v &&
                        def->v->nodetype == 'Z')
                        names.emplace(
                            (const struct funcdef *)def->v, def->name);
                    break;
                }
                case 'H': {
                    const struct impl_node *impl =
                        (const struct impl_node *)current;
                    for (const struct struct_member *member =
                             impl->methods;
                         member; member = member->next) {
                        if (member->func &&
                            member->func->nodetype == 'Z' &&
                            member->name && *member->name)
                            names.emplace(
                                (const struct funcdef *)member->func,
                                member->name);
                    }
                    break;
                }
                case 'Y': {
                    const struct struct_node *structure =
                        (const struct struct_node *)current;
                    for (const struct struct_member *member =
                             structure->members;
                         member; member = member->next) {
                        if (member->func &&
                            member->func->nodetype == 'Z' &&
                            member->name && *member->name)
                            names.emplace(
                                (const struct funcdef *)member->func,
                                member->name);
                    }
                    break;
                }
                case 'Z': {
                    const struct funcdef *def =
                        (const struct funcdef *)current;
                    if (def->name && *def->name)
                        names.emplace(def, def->name);
                    break;
                }
                default:
                    break;
            }
            return AstWalkAction::Continue;
        });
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

void collect_target_ref_groups(
    const struct ast *target, const suspend_function &info,
    const std::unordered_set<std::string> &ref_fields,
    std::unordered_set<std::string> &groups) {
    if (!target)
        return;
    if (target->nodetype == NODE_REF_TARGET) {
        std::string group;
        if (is_ref_target_expr(target->l, info, ref_fields, group))
            groups.insert(group);
        return;
    }
    if (target->nodetype == 'j') {
        std::string field;
        if (ref_field_name(target, field) && ref_fields.contains(field)) {
            groups.insert("field:" + field);
            return;
        }
        collect_target_ref_groups(target->l, info, ref_fields, groups);
        return;
    }
    if (target->nodetype == 'G' || target->nodetype == 'j' ||
        target->nodetype == NODE_GENERIC_APPLY ||
        target->nodetype == NODE_CAST) {
        collect_target_ref_groups(target->l, info, ref_fields, groups);
    }
}

bool ast_mentions_name(const struct ast *root, const char *wanted) {
    if (!root || !wanted)
        return false;
    bool found = false;
    ski::ast_analysis::walk_ast(
        root, [&](const struct ast *node) -> AstWalkAction {
            if (found)
                return AstWalkAction::Stop;
            if (node && node->nodetype == 'N') {
                const char *name = ((const struct symref *)node)->name;
                if (name && std::strcmp(name, wanted) == 0) {
                    found = true;
                    return AstWalkAction::Stop;
                }
            }
            return AstWalkAction::Continue;
        });
    return found;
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

void for_each_call_arg(const struct ast *node,
                       const std::function<void(const struct ast *)> &fn) {
    if (!node)
        return;
    if (node->nodetype == 'L') {
        for_each_call_arg(node->l, fn);
        for_each_call_arg(node->r, fn);
        return;
    }
    fn(node);
}

bool call_arguments_may_suspend(
    const struct ufncall *call,
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::unordered_map<const struct funcdef *, int> &by_def,
    const std::vector<suspend_function> &functions) {
    if (!call)
        return false;
    bool suspended = false;
    for_each_call_arg(
        call->args, [&](const struct ast *arg) {
            if (suspended || !arg)
                return;
            if (arg->nodetype == 'Z') {
                const struct funcdef *def =
                    (const struct funcdef *)arg;
                auto found = by_def.find(def);
                if (found != by_def.end() && found->second >= 0 &&
                    static_cast<std::size_t>(found->second) <
                        functions.size()) {
                    const suspend_function &callback =
                        functions[found->second];
                    if (!callback.is_generator && callback.may_suspend)
                        suspended = true;
                }
            } else if (arg->nodetype == 'N') {
                const char *name =
                    ((const struct symref *)arg)->name;
                if (name &&
                    target_may_suspend(by_name, functions, name, -1))
                    suspended = true;
            }
        });
    return suspended;
}

bool call_may_suspend(
    const struct ufncall *call,
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::unordered_map<const struct funcdef *, int> &by_def,
    const std::vector<suspend_function> &functions, int self_index) {
    if (!call)
        return false;
    if (call_is_direct_suspension(call))
        return true;
    if (call->callee && call->callee->nodetype == 'Z') {
        const struct funcdef *def =
            (const struct funcdef *)call->callee;
        auto found = by_def.find(def);
        if (found != by_def.end() && found->second >= 0 &&
            static_cast<std::size_t>(found->second) < functions.size()) {
            const suspend_function &callee = functions[found->second];
            if (!callee.is_generator && callee.may_suspend)
                return true;
        }
    }
    if (call_arguments_may_suspend(call, by_name, by_def, functions))
        return true;
    return target_may_suspend(by_name, functions,
                              callee_name(call->callee), self_index);
}

int find_suspend_site(
    const suspend_function &info,
    const std::unordered_map<std::string, std::vector<int>> &by_name,
    const std::unordered_map<const struct funcdef *, int> &by_def,
    const std::vector<suspend_function> &functions, int self_index,
    int &line, int &column) {
    int found = 0;
    walk_body(
        info.def ? info.def->ast : nullptr,
        [&](const struct ast *node) -> AstWalkAction {
            if (node->nodetype == 'C') {
                const struct ufncall *call =
                    (const struct ufncall *)node;
                if (call_may_suspend(call, by_name, by_def, functions,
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

void warn_suspension(const suspend_function &info, int line, int column,
                     const std::string &message, bool as_error,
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
    if (as_error)
        diag_report(line, column, "type error", message.c_str());
    else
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

struct ref_violation {
    std::string group;
    int line = 0;
    int column = 0;
};

struct ref_group_state {
    /* Bits: 1 = path where the ref has not been used, 2 = used on a path,
     * 4 = used then suspended on a path (armed for a later write). */
    unsigned char mask = 1;
    std::vector<std::pair<int, int>> armed;
};

struct ref_path_state {
    std::unordered_map<std::string, ref_group_state> groups;
};

ref_path_state merge_ref_states(const ref_path_state &a,
                                const ref_path_state &b) {
    ref_path_state out;
    for (const auto &entry : a.groups) {
        const auto other = b.groups.find(entry.first);
        ref_group_state merged;
        merged.mask = entry.second.mask;
        if (other != b.groups.end())
            merged.mask |= other->second.mask;
        for (const auto &site : entry.second.armed) {
            if (std::find(merged.armed.begin(), merged.armed.end(), site) ==
                merged.armed.end())
                merged.armed.push_back(site);
        }
        if (other != b.groups.end()) {
            for (const auto &site : other->second.armed) {
                if (std::find(merged.armed.begin(), merged.armed.end(),
                              site) == merged.armed.end())
                    merged.armed.push_back(site);
            }
        }
        out.groups.emplace(entry.first, std::move(merged));
    }
    for (const auto &entry : b.groups) {
        if (a.groups.contains(entry.first))
            continue;
        out.groups.emplace(entry.first, entry.second);
    }
    return out;
}

struct ref_write_target {
    std::vector<std::string> groups;
    bool read_before = false;
};

struct ref_path_analyzer {
    const suspend_function &info;
    const std::unordered_set<std::string> &ref_fields;
    const std::unordered_map<std::string, std::vector<int>> &by_name;
    const std::unordered_map<const struct funcdef *, int> &by_def;
    const std::vector<suspend_function> &functions;
    int self_index = -1;
    std::unordered_map<const struct ast *, ref_write_target> targets;
    std::unordered_set<std::string> reported;
    std::vector<ref_violation> violations;

    ref_path_analyzer(
        const suspend_function &function_info,
        const std::unordered_set<std::string> &field_names,
        const std::unordered_map<std::string, std::vector<int>> &name_map,
        const std::unordered_map<const struct funcdef *, int> &def_map,
        const std::vector<suspend_function> &all_functions,
        int index)
        : info(function_info), ref_fields(field_names), by_name(name_map),
          by_def(def_map), functions(all_functions), self_index(index) {}

    void register_target(const struct ast *target, bool read_before) {
        if (!target)
            return;
        std::unordered_set<std::string> groups;
        collect_target_ref_groups(target, info, ref_fields, groups);
        if (groups.empty())
            return;
        ref_write_target entry;
        entry.read_before = read_before;
        entry.groups.assign(groups.begin(), groups.end());
        targets.emplace(target, std::move(entry));
    }

    void build_targets() {
        if (!info.def)
            return;
        walk_body(
            info.def->ast,
            [&](const struct ast *node) -> AstWalkAction {
                if (node->nodetype == '=') {
                    register_target(
                        ((const struct symasgn *)node)->target, false);
                } else if (node->nodetype == 'a') {
                    register_target(
                        ((const struct compound_asgn *)node)->target, true);
                } else if (node->nodetype == 'U') {
                    register_target(
                        ((const struct incdec_node *)node)->target, true);
                }
                return AstWalkAction::Continue;
            },
            std::function<void(const struct ast *)>());
    }

    void apply_read(ref_path_state &state, const std::string &group) {
        ref_group_state &entry = state.groups[group];
        const unsigned char in = entry.mask;
        unsigned char out = 0;
        if (in & 1)
            out |= 2;
        if (in & 2)
            out |= 2;
        if (in & 4)
            out |= 4;
        entry.mask = out;
    }

    void apply_write(ref_path_state &state, const std::string &group,
                     int line, int column) {
        ref_group_state &entry = state.groups[group];
        if ((entry.mask & 4) && !reported.contains(group)) {
            ref_violation violation;
            violation.group = group;
            if (!entry.armed.empty()) {
                violation.line = entry.armed.front().first;
                violation.column = entry.armed.front().second;
            } else {
                violation.line = line;
                violation.column = column;
            }
            violations.push_back(std::move(violation));
            reported.insert(group);
        }
        entry.mask = 2;
        entry.armed.clear();
    }

    void apply_suspend(ref_path_state &state, int line, int column) {
        for (auto &entry : state.groups) {
            ref_group_state &group = entry.second;
            const unsigned char in = group.mask;
            unsigned char out = 0;
            if (in & 1)
                out |= 1;
            if (in & 2)
                out |= 4;
            if (in & 4)
                out |= 4;
            if ((in & 2) || (in & 4)) {
                if (group.armed.empty())
                    group.armed.emplace_back(line, column);
            }
            group.mask = out;
        }
    }

    void process_expr(const struct ast *expr, ref_path_state &state) {
        if (!expr || expr->nodetype == 'Z')
            return;
        walk_body(
            expr,
            [&](const struct ast *node) -> AstWalkAction {
                auto target = targets.find(node);
                if (target != targets.end()) {
                    if (target->second.read_before) {
                        for (const std::string &group :
                             target->second.groups)
                            apply_read(state, group);
                    }
                    return AstWalkAction::SkipChildren;
                }
                if (node->nodetype == 'N') {
                    const char *name =
                        ((const struct symref *)node)->name;
                    if (name) {
                        auto alias = info.ref_aliases.find(name);
                        if (alias != info.ref_aliases.end())
                            apply_read(state, alias->second);
                    }
                } else if (node->nodetype == 'j') {
                    std::string field;
                    if (ref_field_name(node, field) &&
                        ref_fields.contains(field))
                        apply_read(state, "field:" + field);
                }
                return AstWalkAction::Continue;
            },
            [&](const struct ast *node) {
                if (node->nodetype == '=' || node->nodetype == 'a' ||
                    node->nodetype == 'U') {
                    const struct ast *target = nullptr;
                    if (node->nodetype == '=')
                        target = ((const struct symasgn *)node)->target;
                    else if (node->nodetype == 'a')
                        target =
                            ((const struct compound_asgn *)node)->target;
                    else
                        target =
                            ((const struct incdec_node *)node)->target;
                    auto found = targets.find(target);
                    if (found != targets.end()) {
                        for (const std::string &group :
                             found->second.groups)
                            apply_write(state, group, node->line,
                                        node->column);
                    }
                } else if (node->nodetype == 'C') {
                    const struct ufncall *call =
                        (const struct ufncall *)node;
                    if (call_may_suspend(call, by_name, by_def,
                                         functions, self_index))
                        apply_suspend(state, node->line, node->column);
                } else if (node->nodetype == 'w') {
                    apply_suspend(state, node->line, node->column);
                }
            });
    }

    int run_loop(
        const std::function<int(ref_path_state &)> &iteration,
        ref_path_state &state, bool allow_zero) {
        const ref_path_state incoming = state;
        ref_path_state exit_state;
        bool has_exit = false;
        if (allow_zero) {
            exit_state = incoming;
            has_exit = true;
        }
        ref_path_state after;
        bool has_after = false;
        {
            ref_path_state first = incoming;
            const int term = iteration(first);
            if (term == 0 || term == 3) {
                after = first;
                has_after = true;
            } else if (term == 2) {
                exit_state = has_exit ? merge_ref_states(exit_state, first)
                                      : first;
                has_exit = true;
            }
        }
        for (int pass = 0; pass < 2 && has_after; ++pass) {
            ref_path_state start =
                merge_ref_states(incoming, after);
            const int term = iteration(start);
            if (term == 0 || term == 3) {
                after = merge_ref_states(after, start);
                has_after = true;
            } else if (term == 2) {
                exit_state = has_exit ? merge_ref_states(exit_state, start)
                                      : start;
                has_exit = true;
            }
        }
        if (has_after) {
            exit_state = has_exit ? merge_ref_states(exit_state, after)
                                  : after;
            has_exit = true;
        }
        if (has_exit)
            state = std::move(exit_state);
        return 0;
    }

    int analyze_if(const struct flow *flow, ref_path_state &state) {
        process_expr(flow->cond, state);
        const ref_path_state base = state;
        ref_path_state then_state = base;
        const int then_term = analyze_stmt(flow->tl, then_state);
        ref_path_state else_state = base;
        const int else_term =
            flow->el ? analyze_stmt(flow->el, else_state) : 0;
        if (then_term == 0 && else_term == 0) {
            state = merge_ref_states(then_state, else_state);
            return 0;
        }
        if (then_term == 0) {
            state = std::move(then_state);
            return 0;
        }
        if (else_term == 0) {
            state = std::move(else_state);
            return 0;
        }
        return then_term;
    }

    int analyze_switch(const struct switch_node *node,
                       ref_path_state &state) {
        process_expr(node->expr, state);
        const ref_path_state base = state;
        bool has_normal = false;
        ref_path_state merged;
        for (const struct case_node *c =
                 (const struct case_node *)node->cases;
             c; c = (const struct case_node *)c->next) {
            ref_path_state branch = base;
            process_expr(c->values, branch);
            if (analyze_stmt(c->body, branch) == 0) {
                merged = has_normal ? merge_ref_states(merged, branch)
                                    : branch;
                has_normal = true;
            }
        }
        if (has_normal)
            state = std::move(merged);
        return 0;
    }

    int analyze_match(const struct match_node *node,
                      ref_path_state &state) {
        process_expr(node->expr, state);
        const ref_path_state base = state;
        bool has_normal = false;
        ref_path_state merged;
        for (const struct match_arm *arm =
                 (const struct match_arm *)node->arms;
             arm; arm = (const struct match_arm *)arm->next) {
            ref_path_state branch = base;
            process_expr(arm->guard, branch);
            if (analyze_stmt(arm->body, branch) == 0) {
                merged = has_normal ? merge_ref_states(merged, branch)
                                    : branch;
                has_normal = true;
            }
        }
        if (has_normal)
            state = std::move(merged);
        return 0;
    }

    int analyze_stmt(const struct ast *node, ref_path_state &state) {
        if (!node)
            return 0;
        switch (node->nodetype) {
            case 'L': {
                const int term = analyze_stmt(node->l, state);
                return term != 0 ? term : analyze_stmt(node->r, state);
            }
            case 'X':
                return analyze_stmt(((const struct nscope *)node)->ast,
                                    state);
            case 'D':
                process_expr(((const struct symdef *)node)->v, state);
                return 0;
            case 'R':
                process_expr(((const struct fnret *)node)->v, state);
                return 1;
            case 'B':
                return 2;
            case 'O':
                return 3;
            case 'I':
            case 'T':
                return analyze_if((const struct flow *)node, state);
            case 'W': {
                const struct flow *flow = (const struct flow *)node;
                process_expr(flow->cond, state);
                return run_loop(
                    [&](ref_path_state &current) {
                        process_expr(flow->cond, current);
                        return analyze_stmt(flow->tl, current);
                    },
                    state, true);
            }
            case 'E': {
                const struct flow *flow = (const struct flow *)node;
                return run_loop(
                    [&](ref_path_state &current) {
                        const int term = analyze_stmt(flow->tl, current);
                        if (term != 0)
                            return term;
                        process_expr(flow->cond, current);
                        return 0;
                    },
                    state, false);
            }
            case 'P': {
                const struct forloop *loop =
                    (const struct forloop *)node;
                const int init_term = analyze_stmt(loop->init, state);
                if (init_term != 0)
                    return init_term;
                return run_loop(
                    [&](ref_path_state &current) {
                        process_expr(loop->cond, current);
                        const int term =
                            analyze_stmt(loop->body, current);
                        if (term != 0)
                            return term;
                        return analyze_stmt(loop->step, current);
                    },
                    state, true);
            }
            case 'F': {
                const struct forinloop *loop =
                    (const struct forinloop *)node;
                process_expr(loop->iterable, state);
                return run_loop(
                    [&](ref_path_state &current) {
                        return analyze_stmt(loop->body, current);
                    },
                    state, true);
            }
            case 'S':
                return analyze_switch((const struct switch_node *)node,
                                      state);
            case NODE_MATCH:
                return analyze_match((const struct match_node *)node,
                                     state);
            case 'o': {
                const struct on_error_node *handler =
                    (const struct on_error_node *)node;
                process_expr(handler->call, state);
                return analyze_stmt(handler->body, state);
            }
            case 'g':
                return analyze_stmt(
                    ((const struct label_node *)node)->stmt, state);
            case NODE_FUNCTION_BODY:
                return analyze_stmt(node->l, state);
            default:
                process_expr(node, state);
                return 0;
        }
    }

    void run() {
        if (!info.def)
            return;
        build_targets();
        ref_path_state state;
        analyze_stmt(info.def->ast, state);
    }
};

} // namespace

void check_suspension_safety(const std::vector<suspend_unit> &items) {
    if (items.empty() || suppressed() || mode() == Mode::Off ||
        mode() == Mode::Loose)
        return;
    std::string setting;
    if (const char *raw = std::getenv("SKI_SUSPEND_LINT")) {
        for (const unsigned char ch : std::string(raw))
            setting.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (setting == "0" || setting == "off" || setting == "false" ||
        setting == "no")
        return;
    const bool as_error = setting == "error" || setting == "strict";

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
                    if (call->callee && call->callee->nodetype == 'Z') {
                        const struct funcdef *target =
                            (const struct funcdef *)call->callee;
                        auto found = by_def.find(target);
                        if (found != by_def.end())
                            info.call_targets.insert(found->second);
                    }
                    for_each_call_arg(
                        call->args, [&](const struct ast *arg) {
                            if (!arg)
                                return;
                            if (arg->nodetype == 'Z') {
                                auto found = by_def.find(
                                    (const struct funcdef *)arg);
                                if (found != by_def.end())
                                    info.call_targets.insert(
                                        found->second);
                            } else if (arg->nodetype == 'N') {
                                const char *name =
                                    ((const struct symref *)arg)->name;
                                if (name && by_name.contains(name))
                                    add_call_name(info, name);
                            }
                        });
                    std::string path;
                    if (callee_path(call->callee, path) &&
                        path.compare(0, 5, "self.") == 0) {
                        const std::string method =
                            callee_name(call->callee);
                        if (!method.empty())
                            info.receiver_calls.insert(method);
                    }
                } else if (node->nodetype == '=') {
                    const struct symasgn *asgn =
                        (const struct symasgn *)node;
                    if (ast_mentions_name(asgn->target, "self"))
                        info.direct_write_receiver = true;
                } else if (node->nodetype == 'a') {
                    const struct compound_asgn *asgn =
                        (const struct compound_asgn *)node;
                    if (ast_mentions_name(asgn->target, "self"))
                        info.direct_write_receiver = true;
                } else if (node->nodetype == 'U') {
                    const struct incdec_node *inc =
                        (const struct incdec_node *)node;
                    if (ast_mentions_name(inc->target, "self"))
                        info.direct_write_receiver = true;
                }
                return AstWalkAction::Continue;
            },
            std::function<void(const struct ast *)>());
        info.may_suspend = info.direct_suspend;
        info.may_write_receiver = info.direct_write_receiver;
    }

    bool changed = true;
    for (int pass = 0; changed && pass < 32; ++pass) {
        changed = false;
        for (std::size_t i = 0; i < functions.size(); ++i) {
            const int index = static_cast<int>(i);
            auto hidden = wrapper_hidden.find(index);
            const bool has_hidden =
                hidden != wrapper_hidden.end() && hidden->second >= 0 &&
                static_cast<std::size_t>(hidden->second) <
                    functions.size();
            if (!functions[i].may_suspend) {
                bool suspend = has_hidden &&
                               functions[hidden->second].may_suspend;
                if (!suspend) {
                    for (int target : functions[i].call_targets) {
                        if (target < 0 ||
                            static_cast<std::size_t>(target) >=
                                functions.size())
                            continue;
                        const suspend_function &callee =
                            functions[target];
                        if (!callee.is_generator && callee.may_suspend) {
                            suspend = true;
                            break;
                        }
                    }
                }
                if (!suspend) {
                    for (const std::string &call : functions[i].calls) {
                        if (target_may_suspend(by_name, functions, call,
                                               index)) {
                            suspend = true;
                            break;
                        }
                    }
                }
                if (suspend) {
                    functions[i].may_suspend = true;
                    changed = true;
                }
            }
            if (!functions[i].may_write_receiver) {
                bool writes = has_hidden &&
                              functions[hidden->second].may_write_receiver;
                if (!writes) {
                    for (const std::string &call :
                         functions[i].receiver_calls) {
                        auto found = by_name.find(call);
                        if (found == by_name.end())
                            continue;
                        for (int target : found->second) {
                            if (target < 0 ||
                                static_cast<std::size_t>(target) >=
                                    functions.size())
                                continue;
                            const suspend_function &method =
                                functions[target];
                            if (method.is_inout &&
                                method.may_write_receiver) {
                                writes = true;
                                break;
                            }
                        }
                        if (writes)
                            break;
                    }
                }
                if (writes) {
                    functions[i].may_write_receiver = true;
                    changed = true;
                }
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
        if (info.is_inout && info.may_suspend &&
            info.may_write_receiver && !internal) {
            if ((line <= 0 || column <= 0) &&
                !find_suspend_site(info, by_name, by_def, functions,
                                   static_cast<int>(i), line, column)) {
                line = info.def->line;
                column = info.def->column;
            }
            std::string message =
                "&self method '" + info.name +
                "' may suspend while holding the receiver snapshot; avoid "
                "crossing await/wait during inout modification or use a "
                "single-owner/lock design";
            warn_suspension(info, line, column, message, as_error,
                            emitted);
        }

        ref_path_analyzer analyzer(info, ref_fields, by_name, by_def,
                                   functions, static_cast<int>(i));
        analyzer.run();
        for (const ref_violation &violation : analyzer.violations) {
            const std::string &group = violation.group;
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
            warn_suspension(info, violation.line, violation.column, message,
                            as_error, emitted);
        }
    }

    /* A held mutex must not cross a suspension point: another fiber could
     * try to take the same lock and deadlock.  Generators are exempt because
     * their yields resume in the same fiber. */
    const bool mutex_as_error = as_error || mode() == Mode::Strict;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        const suspend_function &info = functions[i];
        if (!info.def || info.is_generator)
            continue;
        /* Lock display name and acquisition line, innermost last. */
        std::vector<std::pair<std::string, int>> held;
        walk_body(
            info.def->ast,
            [&](const struct ast *node) -> AstWalkAction {
                if (node->nodetype == 'D') {
                    const struct symdef *def = (const struct symdef *)node;
                    if (def->v && def->v->nodetype == 'C') {
                        const struct ufncall *call =
                            (const struct ufncall *)def->v;
                        if (callee_name(call->callee) == "acquire") {
                            std::string receiver;
                            if (call->callee->l)
                                callee_path(call->callee->l, receiver);
                            held.emplace_back(
                                receiver.empty() ? "mutex" : receiver,
                                node->line);
                        }
                    }
                    return AstWalkAction::Continue;
                }
                if (node->nodetype != 'C')
                    return AstWalkAction::Continue;
                const struct ufncall *call = (const struct ufncall *)node;
                const std::string name = callee_name(call->callee);
                if (name == "acquire")
                    return AstWalkAction::Continue;
                if (name == "release") {
                    if (!held.empty())
                        held.pop_back();
                    return AstWalkAction::Continue;
                }
                if (!held.empty() &&
                    call_may_suspend(call, by_name, by_def, functions,
                                     static_cast<int>(i))) {
                    const std::string &mutex_name = held.back().first;
                    const int acquired = held.back().second;
                    const std::string what =
                        name.empty() ? std::string("this call")
                                     : "'" + name + "'";
                    const std::string message =
                        "mutex '" + mutex_name + "' acquired at line " +
                        std::to_string(acquired) +
                        " is still held while calling " + what +
                        ", which may suspend; release it before await/wait "
                        "(generator functions are exempt)";
                    warn_suspension(info, node->line, node->column, message,
                                    mutex_as_error, emitted);
                    return AstWalkAction::Stop;
                }
                return AstWalkAction::Continue;
            },
            std::function<void(const struct ast *)>());
    }
}

} // namespace detail
} // namespace typecheck
} // namespace ski
