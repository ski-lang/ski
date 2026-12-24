#include "tool_analysis.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "analysis_mode.h"
#include "ast.h"
#include "diag_collect.h"
#include "diagnostics.h"
#include "eval_context.h"
#include "event_loop.h"
#include "fiber.h"
#include "http.h"
#ifdef SKI_ENABLE_HTTP2
#include "http2.h"
#endif
#include "net.h"
#include "package.h"
#include "platform.h"
#include "process_spawn.h"
#include "refvalue.h"
#include "repl.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "source_encoding.h"
#include "static_type.h"
#include "structtype.h"
#include "symbol.h"
#include "task.h"
#include "typecheck.h"
#include "typecheck_state.h"
#include "user_macros.h"
#include "valuetype.h"
#include "vm.h"

extern FILE *yyin;
extern int yyparse();

namespace {

std::string strip_outer_parens(std::string text) {
    for (;;) {
        if (text.size() < 2 || text.front() != '(' || text.back() != ')')
            break;
        int depth = 0;
        bool wrapped = true;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '(') {
                ++depth;
            } else if (text[i] == ')') {
                --depth;
                if (depth == 0 && i + 1 < text.size()) {
                    wrapped = false;
                    break;
                }
            }
        }
        if (!wrapped || depth != 0)
            break;
        text = text.substr(1, text.size() - 2);
    }
    return text;
}

std::string format_constraint_type(const struct type_constraint *type) {
    if (!type)
        return "any";
    if (type->display && *type->display)
        return type->display;
    return ski::typecheck::type_display(
        ski::typecheck::type_from_constraint(type));
}

std::string format_generic_params(
    const std::vector<std::string> &params,
    const std::vector<std::string> &constraints) {
    if (params.empty())
        return std::string();
    std::string text = "[";
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (i != 0)
            text += ", ";
        text += params[i];
        if (i >= constraints.size())
            continue;
        std::string constraint = constraints[i];
        if (constraint.empty() || constraint == "any")
            continue;
        constraint = strip_outer_parens(constraint);
        if (constraint.empty() || constraint == "any")
            continue;
        text += ": ";
        text += constraint;
    }
    text += "]";
    return text;
}

const struct function_code *function_code_from_value(
    const struct value_t *value) {
    if (!value || value->type != T_func)
        return nullptr;
    const struct func_value_t *func = (const struct func_value_t *)value;
    if (!func->def || !func->def->code)
        return nullptr;
    return func->def->code.get();
}

std::string function_signature(const std::string &name,
                               const struct function_code *code,
                               const std::string &owner_type = std::string(),
                               bool constructor = false) {
    if (!code)
        return "func " + name;
    std::string out = "func " + name;
    out += format_generic_params(code->generic_params,
                                 code->generic_constraints);
    out += "(";
    bool first = true;
    std::size_t index = 0;
    for (struct symlist *item = code->sl; item;
         item = item->next, ++index) {
        if (!first)
            out += ", ";
        first = false;
        const std::string pname =
            item->sym && item->sym->name ? item->sym->name : "";
        const ski::typecheck::TypeNode *inferred =
            index < code->inferred_param_types.size()
                ? static_cast<const ski::typecheck::TypeNode *>(
                      code->inferred_param_types[index])
                : nullptr;
        std::string type_text;
        if (item->type)
            type_text = format_constraint_type(item->type);
        else if (inferred)
            type_text = inferred->display;
        else
            type_text = "any";
        if (item->variadic) {
            out += "...";
            if (!pname.empty() && pname[0] != '#')
                out += pname;
            out += ": ";
            out += type_text;
            continue;
        }
        if (pname == "self") {
            if (item->inout_receiver) {
                out += "&self";
                continue;
            }
            out += "self";
            if (!owner_type.empty()) {
                const bool explicit_type =
                    item->type &&
                    !ski::typecheck::type_is_any(
                        ski::typecheck::type_from_constraint(item->type));
                out += ": ";
                out += explicit_type ? type_text : owner_type;
            } else if (item->type || inferred) {
                out += ": ";
                out += type_text;
            }
            continue;
        }
        if (pname.empty() || pname[0] == '#')
            out += "_";
        else
            out += pname;
        out += ": ";
        out += type_text;
    }
    out += ")";
    std::string result;
    if (constructor && !owner_type.empty())
        result = owner_type;
    else if (code->ret_type)
        result = format_constraint_type(code->ret_type.get());
    else if (code->inferred_ret_type)
        result = format_constraint_type(code->inferred_ret_type.get());
    else if (code->is_generator)
        result = "generator[any]";
    else
        result = "any";
    out += ": ";
    out += result;
    return out;
}

std::string protocol_method_signature(const struct method_sig &sig) {
    std::string out = "func " + sig.name + "(";
    for (std::size_t i = 0; i < sig.params.size(); ++i) {
        if (i != 0)
            out += ", ";
        if (i == 0) {
            out += sig.inout_receiver ? "&self" : "self";
            continue;
        }
        out += format_constraint_type(&sig.params[i]);
    }
    out += ")";
    out += ": ";
    out += sig.return_type ? format_constraint_type(sig.return_type.get())
                           : "any";
    return out;
}

void collect_type_decls(const std::string &source,
                        std::vector<analysis_type_info> &out) {
    std::vector<struct_def *> structs;
    std::vector<enum_def *> enums;
    std::vector<protocol_def *> protocols;
    structtype_collect_source_types(source.c_str(), structs, enums,
                                    protocols);

    for (struct_def *def : structs) {
        if (!def)
            continue;
        analysis_type_info info;
        info.name = def->name;
        info.kind = "struct";
        info.signature = "struct " + def->name +
                         format_generic_params(def->generic_params,
                                               def->generic_constraints);
        for (const field_def &field : def->fields) {
            analysis_type_member member;
            member.name = field.name;
            member.kind = "field";
            member.type = format_constraint_type(&field.type);
            member.signature = field.name + ": " + member.type;
            info.members.push_back(std::move(member));
        }
        std::vector<std::string> method_names;
        method_names.reserve(def->methods.size());
        for (const auto &entry : def->methods)
            if (entry.second && entry.second->code)
                method_names.push_back(entry.first);
        std::sort(method_names.begin(), method_names.end());
        for (const std::string &name : method_names) {
            const auto &method = def->methods.at(name);
            const bool has_self =
                method->code->sl && method->code->sl->sym &&
                method->code->sl->sym->name &&
                std::strcmp(method->code->sl->sym->name, "self") == 0;
            const bool constructor =
                name == "new" && !has_self;
            analysis_type_member member;
            member.name = name;
            member.kind = constructor ? "constructor" : "method";
            if (constructor)
                member.type = def->name;
            member.signature = function_signature(
                name, method->code.get(), def->name, constructor);
            info.members.push_back(std::move(member));
        }
        out.push_back(std::move(info));
    }

    for (enum_def *def : enums) {
        if (!def)
            continue;
        analysis_type_info info;
        info.name = def->name;
        info.kind = "enum";
        info.signature = "enum " + def->name +
                         format_generic_params(def->generic_params,
                                               def->generic_constraints);
        for (const variant_def &variant : def->variants) {
            analysis_type_member member;
            member.name = variant.name;
            member.kind = "variant";
            member.type = def->name;
            member.signature = def->name + "." + variant.name;
            info.members.push_back(std::move(member));
        }
        out.push_back(std::move(info));
    }

    for (protocol_def *def : protocols) {
        if (!def)
            continue;
        analysis_type_info info;
        info.name = def->name;
        info.kind = "proto";
        info.signature = "proto " + def->name +
                         format_generic_params(def->generic_params,
                                               def->generic_constraints);
        for (const method_sig &sig : def->methods) {
            analysis_type_member member;
            member.name = sig.name;
            member.kind = "method";
            auto default_it = def->defaults.find(sig.name);
            if (default_it != def->defaults.end() && default_it->second &&
                default_it->second->code) {
                member.signature = function_signature(
                    sig.name, default_it->second->code.get());
            } else {
                member.signature = protocol_method_signature(sig);
            }
            info.members.push_back(std::move(member));
        }
        out.push_back(std::move(info));
    }
}

struct symbol_table {
    std::vector<analysis_symbol> symbols;
    std::unordered_map<std::string, std::size_t> index;

    analysis_symbol &add_or_merge(analysis_symbol info) {
        auto found = index.find(info.name);
        if (found == index.end()) {
            index.emplace(info.name, symbols.size());
            symbols.push_back(std::move(info));
            return symbols.back();
        }
        analysis_symbol &existing = symbols[found->second];
        if (existing.type.empty())
            existing.type = std::move(info.type);
        if (existing.kind.empty())
            existing.kind = std::move(info.kind);
        if (existing.signature.empty())
            existing.signature = std::move(info.signature);
        existing.callable = existing.callable || info.callable;
        existing.is_macro = existing.is_macro || info.is_macro;
        return existing;
    }
};

void collect_scope_symbols(scope_t *scope, symbol_table &table) {
    if (!scope)
        return;
    for (struct symbol *sym : scope->syms.small) {
        if (!sym || !sym->name || !sym->name[0])
            continue;
        const std::string name(sym->name);
        analysis_symbol info;
        info.name = name;
        if (sym->type.display)
            info.type = sym->type.display;
        info.callable = sym->val &&
                        (sym->val->type == T_func ||
                         sym->val->type == T_builtin ||
                         sym->val->type == T_method ||
                         sym->val->type == T_native);
        if (sym->val && sym->val->type == T_func) {
            if (const struct function_code *code =
                    function_code_from_value(sym->val)) {
                info.kind = "func";
                info.signature = function_signature(name, code);
            }
        }
        table.add_or_merge(std::move(info));
    }
}

void collect_typecheck_symbols(const std::string &source,
                               symbol_table &table) {
    const auto it =
        ski::typecheck::detail::g_persistent_bindings.find(source);
    if (it == ski::typecheck::detail::g_persistent_bindings.end())
        return;
    for (const auto &entry : it->second) {
        if (entry.first.empty())
            continue;
        analysis_symbol info;
        info.name = entry.first;
        const ski::typecheck::TypeNode *type = entry.second.type;
        if (type) {
            info.type = type->display;
            info.callable =
                ski::typecheck::type_is_function_signature(type);
        }
        if (entry.second.is_const)
            info.kind = "const";
        else if (info.callable)
            info.kind = "func";
        else if (info.kind.empty())
            info.kind = "let";
        table.add_or_merge(std::move(info));
    }
}

void collect_visible_symbols(const std::string &source, scope_context &scopes,
                             std::vector<analysis_symbol> &symbols) {
    symbol_table table;
    for (const auto &weak : scopes.all_scopes) {
        if (std::shared_ptr<scope_t> scope = weak.lock())
            collect_scope_symbols(scope.get(), table);
    }
    for (std::shared_ptr<scope_t> scope = scopes.current;
         scope; scope = scope->parent)
        collect_scope_symbols(scope.get(), table);
    collect_typecheck_symbols(source, table);
    for (const user_macro_info &macro : user_macros_snapshot()) {
        if (macro.name.empty() || macro.imported)
            continue;
        analysis_symbol info;
        info.name = macro.name;
        info.is_macro = true;
        info.kind = "macro";
        info.signature = macro.signature;
        table.add_or_merge(std::move(info));
    }
    symbols = std::move(table.symbols);
}

void shutdown_analysis_runtime() {
    task_shutdown();
    fiber_shutdown();
#ifdef SKI_ENABLE_HTTP
    http_shutdown();
#endif
#ifdef SKI_ENABLE_HTTP2
    http2_shutdown();
#endif
#ifdef SKI_ENABLE_NET
    net_shutdown();
#endif
    donescope();
    package_clear_import_seeds();
    ref_shutdown();
    ast_thread_shutdown();
    process_spawn_shutdown();
    ski_vm_shutdown();
    structtype_shutdown();
    event_loop_shutdown();
    process_spawn_finish();
}

} // namespace

analysis_result analyze_source_text(const std::string &source,
                                    const analysis_options &options) {
    analysis_result result;

    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = "ski";
    sys_invocation_set({}, options.source_name, executable);

    source_encoding_set(options.encoding);
    package_configure(options.source_name, options.package_dirs);
    ski::typecheck::set_mode(options.typecheck_mode);

    g_interactive = false;
    g_show_prompt = false;
    g_keep_going = options.keep_going;
    g_script_stop = false;
    g_statement_invalid = false;

    diag_reset_errors();
    diag_start_source();
    diag_set_source_name(options.source_name);
    diag_set_package_name("main");
    diag_set_module_name("");
    ski::typecheck::forget_source(options.source_name);
    /* Check this file after it is fully parsed so forward references and
     * mutual recursion see every declaration. */
    ski::typecheck::enable_deferred_checks(options.source_name);

    eval_context context;
    set_active_eval_context(&context);
    initscope();
    reset_scanner_state_memory(source.data(), source.size());
    user_macros_reset();
    user_macros_clear_exports();
    user_macros_set_template_mode(false);
    const bool saved_resolve_macros = g_resolve_imported_macros;
    g_resolve_imported_macros = options.resolve_macros;

    diag_collect_begin(options.suppress_text);
    {
        check_only_guard check_only;
        package_install_default_std();
        const char *preload_std = std::getenv("SKI_IMAGE_PRELOAD_STD");
        if (preload_std && *preload_std &&
            std::strcmp(preload_std, "0") != 0) {
            std::string preload_error;
            if (!package_preload_std_script_modules(source, preload_error))
                yyerror("%s", preload_error.c_str());
        }
        yyparse();
        ski::typecheck::run_deferred_checks();
    }
    result.diagnostics = diag_collect_end();
    g_resolve_imported_macros = saved_resolve_macros;
    result.error_count = diag_error_count() > 0 ? 1 : 0;
    if (options.collect_symbols)
        collect_visible_symbols(options.source_name, context.scopes,
                                result.symbols);
    if (options.collect_types)
        collect_type_decls(options.source_name, result.types);

    shutdown_analysis_runtime();
    set_active_eval_context(NULL);
    drain_finish();
    value_runtime_thread_shutdown();
    return result;
}
