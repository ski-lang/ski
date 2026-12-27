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

SKI_THREAD_LOCAL bool g_resolve_imported_macros = true;

namespace ski {
namespace user_macros_internal {
SKI_THREAD_LOCAL const related_scope *g_related_scope = NULL;
} // namespace user_macros_internal
} // namespace ski

namespace {

using namespace ski::user_macros_internal;


/* An exported template carries the macro table visible at its definition
 * point.  Calls inside an exported template resolve against that snapshot
 * when the template is imported, so helpers from the defining package (and
 * macros that package imported itself) travel with the export. */







/* Errors raised while expanding a template are reported at the call site.
 * Attach the macro definition point so lint and LSP can show both locations.
 * Definition-time validation reports at the definition point already and
 * deliberately leaves this scope inactive. */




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
    if (!param.constraints.empty()) {
        text += "[";
        for (std::size_t i = 0; i < param.constraints.size(); ++i) {
            if (i != 0)
                text += ", ";
            text += param.constraints[i];
        }
        text += "]";
    } else if (!param.type_constraints.empty()) {
        text += "[";
        for (std::size_t i = 0; i < param.type_constraints.size(); ++i) {
            if (i != 0)
                text += ", ";
            text += ski::typecheck::type_display(
                param.type_constraints[i]);
        }
        text += "]";
    }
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

bool user_macros_template_mode() {
    return g_template_mode;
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

bool user_macro_param_kinds(struct ast *callee, std::vector<int> &kinds) {
    std::string name;
    if (!macro_callee_path(callee, &name))
        return false;
    macro_entry *entry = find_macro(name.c_str());
    if (!entry)
        return false;
    kinds.clear();
    for (const user_macro_param &param : entry->body.params)
        kinds.push_back((int)param.kind);
    return true;
}

bool user_macro_first_param_kind(struct ast *callee, int &kind) {
    std::vector<int> kinds;
    if (!user_macro_param_kinds(callee, kinds) || kinds.empty())
        return false;
    kind = kinds.front();
    return true;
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
        if ((!param.constraints.empty() ||
             !param.type_constraints.empty()) &&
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
        for (const ski::typecheck::TypeNode *value :
             param.type_constraints) {
            const char *display =
                ski::typecheck::type_display(value);
            if (!allowed.insert(display).second) {
                report_at(param.line, param.column,
                          "duplicate macro constraint value", display);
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
