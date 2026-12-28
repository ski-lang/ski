#include "package.h"
#include "package_impl.h"
#include "embedded_includes.h"
#include "package_internal.h"

#include "ast.h"
#include "binding_registry.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval.h"
#include "eval_context.h"
#include "file_lock.h"
#include "modfile.h"
#include "parser.hpp"
#include "parser_lock.h"
#include "path.h"
#include "platform.h"
#include "repl.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "source_encoding.h"
#include "startup_profile.h"
#include "stdio_stream.h"
#include "symbol.h"
#include "typecheck.h"
#include "unicode_ident.h"
#include "user_macros.h"
#include "valuetype.h"
#include "vm.h"
#include "vm_internal.h"
#include "bytecode_ir_store.h"
#include "image_store.h"
#include "native_provider.h"

#include <algorithm>
#include <chrono>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

extern FILE *yyin;
extern int indent_count;
extern int yychar;
extern YYSTYPE yylval;
extern int yynerrs;
void parser_begin_nested_parse();
void parser_end_nested_parse();
extern SKI_THREAD_LOCAL bool g_include_collect;
extern SKI_THREAD_LOCAL bool g_macro_only_parse;
extern SKI_THREAD_LOCAL bool g_include_invalid;
extern SKI_THREAD_LOCAL std::vector<struct ast *> g_include_statements;
extern SKI_THREAD_LOCAL int g_include_function_depth;

namespace ski {
namespace package_impl {

bool namespace_has_key(value_t *namespace_value, const std::string &key) {
    if (!namespace_value || namespace_value->type != T_dict)
        return false;
    struct dict_value_t *dict = (struct dict_value_t *)namespace_value;
    for (auto &entry : dict->payload->items) {
        if (entry.first && entry.first->type == T_string &&
            std::strcmp(((struct string_value_t *)entry.first)->value,
                        key.c_str()) == 0)
            return true;
    }
    return false;
}

bool load_child_packages(const std::string &dotted,
                         const fs::path &package_file,
                         value_t *namespace_value, std::string &error) {
    if (!namespace_value || namespace_value->type != T_dict) {
        error = "package namespace is not a dict";
        return false;
    }

    fs::path child_root = package_file.parent_path() / package_file.stem();
    std::error_code ec;
    if (!fs::is_directory(child_root, ec))
        return true;

    std::vector<std::string> children;
    fs::directory_iterator it(child_root, ec);
    fs::directory_iterator end;
    if (ec) {
        error = "cannot scan package directory: " + ec.message();
        return false;
    }

    for (; it != end; it.increment(ec)) {
        if (ec) {
            error = "cannot scan package directory: " + ec.message();
            return false;
        }
        if (!it->is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        if (!is_source_extension(it->path()))
            continue;
        std::string child = path_to_utf8(it->path().stem());
        if (!is_identifier(child))
            continue;
        children.push_back(child);
    }
    std::sort(children.begin(), children.end());

    struct dict_value_t *dict = (struct dict_value_t *)namespace_value;
    for (const std::string &child : children) {
        if (namespace_has_key(namespace_value, child)) {
            error = "package export conflicts with child package: " + child;
            return false;
        }

        resolved_package child_resolved;
        if (!resolve_package_file(child_root, child, child_resolved))
            continue;

        std::string child_path = dotted + "." + child;
        value_t *child_namespace =
            import_resolved(child_path, child_resolved, nullptr, error);
        if (!child_namespace)
            return false;

        dict->payload->items.push_back(
            std::make_pair(newstrval(child.c_str()), child_namespace));
    }
    return true;
}

#ifndef SKI_NO_SOURCE_FALLBACK
void restore_parser_globals(int saved_char, const YYSTYPE &saved_lval,
                            int saved_errs) {
    yychar = saved_char;
    yylval = saved_lval;
    yynerrs = saved_errs;
}
#endif

bool evaluate_include_source_impl(const char *path, std::string &error) {
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)path;
    error = "include is not available in this runtime";
    return false;
#else
    if (!path || !*path) {
        error = "empty include path";
        return false;
    }

    /* Embedded packages can splice declarations from other embedded
     * fragments.  Their paths are package-root relative and never touch the
     * filesystem. */
    const std::string current_source = diag_current_source_name();
    std::string embedded_package;
    if (!current_source.empty() && current_source.front() == '<') {
        const std::size_t close = current_source.find('>');
        const std::string content = current_source.substr(
            1, close == std::string::npos ? std::string::npos : close - 1);
        const std::size_t slash = content.find('/');
        embedded_package = content.substr(0, slash);
    }
    const bool embedded = !embedded_package.empty();

    std::string canonical;
    std::string source_name;
    std::string source_text;
    if (embedded) {
        std::string relative = path;
        std::replace(relative.begin(), relative.end(), '\\', '/');
        while (relative.rfind("./", 0) == 0)
            relative.erase(0, 2);
        if (relative.empty() || relative.front() == '/' ||
            relative == ".." || relative.rfind("../", 0) == 0) {
            error = "include file not found: " + std::string(path);
            return false;
        }
        const auto *entry =
            ski::package_internal::find_embedded_include(embedded_package,
                                                         relative);
        if (!entry) {
            error = "include file not found: " + std::string(path);
            return false;
        }
        canonical = "\x01embedded:" + embedded_package + "/" + relative;
        source_name = "<" + embedded_package + "/" + relative + ">";
        source_text = entry->source;
    } else {
        fs::path requested = path_from_utf8(path);
        if (requested.is_relative()) {
            const std::string &source = current_source;
            fs::path base = source.empty()
                                ? path_from_utf8(thread_cwd())
                                : path_from_utf8(source).parent_path();
            requested = base / requested;
        }
        std::error_code ec;
        if (!fs::is_regular_file(requested, ec)) {
            error = "include file not found: " + std::string(path);
            return false;
        }
        canonical = canonical_file(requested);
        source_name = canonical;
    }
    const std::string key = diag_current_package_name() + '\x1f' +
                            diag_current_module_name() + '\x1f' + canonical;
    if (include_once_paths.contains(key))
        return true;
    if (std::find(include_stack.begin(), include_stack.end(), canonical) !=
        include_stack.end()) {
        error = "cyclic include: " + source_name;
        return false;
    }
    if (include_stack.size() >= 64) {
        error = "include depth limit exceeded";
        return false;
    }

    if (!embedded &&
        !load_source_file(canonical, source_encoding_get(), source_text,
                          error)) {
        error = "cannot load include file " + canonical + ": " + error;
        return false;
    }

    std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
    parser_lock_depth_guard depth_guard;

    int saved_char = yychar;
    YYSTYPE saved_lval = yylval;
    int saved_errs = yynerrs;
    FILE *saved_yyin = yyin;
    int saved_indent = indent_count;
    scanner_checkpoint *scan_cp = scanner_checkpoint_save();
    diag_source_checkpoint diag_cp;
    diag_save_source(diag_cp);

    bool saved_interactive = g_interactive;
    bool saved_invalid = g_statement_invalid;
    int saved_runtime_errors = active_eval_context().runtime_error_count;
    int errors_before = diag_error_count();
    std::string saved_import_base = import_base;
    int saved_function_depth = g_include_function_depth;

    include_stack.push_back(canonical);
    g_include_collect = true;
    g_include_invalid = false;
    g_include_statements.clear();
    g_include_function_depth = 0;
    g_interactive = false;
    g_statement_invalid = false;
    parser_begin_nested_parse();
    indent_count = 0;
    reset_scanner_state_memory(source_text.data(), source_text.size());
    diag_start_source();
    diag_set_source_name(source_name);
    if (!embedded) {
        import_base = normalize_dir(
            path_to_utf8(path_from_utf8(canonical).parent_path()));
    }

#ifdef SKI_NO_SOURCE_FALLBACK
    int status = 1;
    error = "include is not available in this runtime";
#else
    int status = yyparse();
#endif
    parser_end_nested_parse();
    g_include_collect = false;

    bool ok = status == 0 && !g_include_invalid &&
              diag_error_count() == errors_before;
    if (ok) {
        for (struct ast *statement : g_include_statements) {
            struct value_t *value = ski_vm_eval_statement(statement);
            freeval(value);
            if (diag_error_count() != errors_before) {
                ok = false;
                break;
            }
        }
    }
    for (struct ast *statement : g_include_statements)
        treefree(statement);
    g_include_statements.clear();
    if (ok)
        include_once_paths.insert(key);
    else if (error.empty())
        error = "include failed";

    import_base = saved_import_base;
    indent_count = saved_indent;
    yyin = saved_yyin;
    g_include_function_depth = saved_function_depth;
    scanner_checkpoint_restore(scan_cp);
    diag_restore_source(diag_cp);
    restore_parser_globals(saved_char, saved_lval, saved_errs);
    g_interactive = saved_interactive;
    g_statement_invalid = saved_invalid;
    active_eval_context().runtime_error_count = saved_runtime_errors;

    include_stack.pop_back();
    return ok;
#endif
}

bool embedded_typecheck_enabled() {
    const char *value = std::getenv("SKI_TYPECHECK_EMBEDDED");
    if (!value || !*value)
        return false;
    return std::strcmp(value, "0") != 0 && std::strcmp(value, "false") != 0;
}

bool parse_package_source(const std::string &source_text,
                          const std::string &source_name,
                          const std::string &expected_name,
                          const std::string &package_name,
                          const std::string &module_name,
                          const std::string &base_dir, value_t *&result,
                          std::string &error, bool check_types) {
    ski::startup_profile::span_scope parse_span("parse ", package_name);
    ski::typecheck::suppress_scope typecheck_scope(
        !check_types && !embedded_typecheck_enabled());
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)source_text;
    (void)source_name;
    (void)expected_name;
    (void)module_name;
    (void)base_dir;
#endif
#ifndef SKI_NO_SOURCE_FALLBACK
    std::lock_guard<std::recursive_timed_mutex> parse_gate(
        package_parse_gate());
    std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
    parser_lock_depth_guard depth_guard;

    int saved_char = yychar;
    YYSTYPE saved_lval = yylval;
    int saved_errs = yynerrs;
    scanner_checkpoint *scan_cp = scanner_checkpoint_save();
#endif
    diag_source_checkpoint diag_cp;
    diag_save_source(diag_cp);

    bool saved_interactive = g_interactive;
    int saved_runtime_errors = active_eval_context().runtime_error_count;
    bool saved_invalid = g_statement_invalid;
    int errors_before = diag_error_count();
    std::string saved_import_base = import_base;

    /* Nested parses usually pass the current import_base back in; it already
     * has the form this function would produce. */
    if (!base_dir.empty() && base_dir != import_base)
        import_base = normalize_dir(base_dir);
    g_interactive = false;
    g_statement_invalid = false;
    ++g_package_loading;
#ifndef SKI_NO_SOURCE_FALLBACK
    parser_begin_nested_parse();
    reset_scanner_state_memory(source_text.data(), source_text.size());
#endif
    diag_start_source();
    diag_set_source_name(source_name);
    diag_set_package_name(package_name);
    diag_set_module_name(module_name);
    eval_push_isolated_scope();

    package_load_context context;
    context.expected_name = expected_name;
    context.result = NULL;
    load_stack.push_back(context);

    namespace store = ski::bc::store;
    const bool embedded =
        source_name.size() > 2 && source_name.front() == '<';
    /* Embedded std sources are normally left alone.  Image builds opt in so
     * the modules an application actually uses can travel as BytecodeIr. */
    bool cache_std = false;
    if (embedded) {
        const char *value = std::getenv("SKI_BC_CACHE_STD");
        cache_std = value && *value && std::strcmp(value, "0") != 0 &&
                    std::strcmp(value, "false") != 0;
    }
    const bool cacheable = !embedded || cache_std;
    const store::cache_mode cache =
        cacheable ? store::current_cache_mode() : store::cache_mode::off;
    store::artifact_header cache_header;
    std::string cache_path;
    bool cache_hit = false;
    if (cache != store::cache_mode::off) {
        const std::string cache_version = embedded ? "std" : "dev";
        std::string cache_error;
        bool header_ok = false;
        if (embedded) {
            store::apply_runtime_profile(cache_header);
            cache_header.typecheck_mode =
                (std::uint32_t)ski::typecheck::mode();
            cache_header.dep_closure_hash = store::std_fingerprint();
            header_ok = true;
        } else {
            const std::filesystem::path directory =
                base_dir.empty()
                    ? std::filesystem::path(source_name).parent_path()
                    : std::filesystem::path(base_dir);
            header_ok = store::module_header(
                directory.string(), (std::uint32_t)ski::typecheck::mode(),
                cache_header, cache_error);
        }
        if (header_ok) {
            cache_path = store::artifact_path(
                package_name, cache_version,
                store::artifact_key(cache_header));
        }
    }
    auto load_cached_payload =
        [&](const store::image_module *module,
            std::string_view payload) -> bool {
#ifdef SKI_NATIVE_AOT_RUNTIME
        (void)payload;
        ski::aot::native_provider *provider =
            ski::aot::active_native_provider();
        ski::aot::native_metadata_function metadata;
        if (!module || !module->has_native_code_id || !provider) {
            yyerror("native-AOT runtime cannot execute a non-native cached "
                    "package body");
            return false;
        }
        ski::ipc::CodeId id;
        id.bytes = module->native_code_id;
        if (!provider->find_metadata(id, metadata) || !metadata.ir) {
            yyerror("application image module has no native metadata");
            return false;
        }
        bool native_handled = false;
        value_t *value = ski::aot::execute_native_proto(
            *metadata.ir, nullptr, 0, true, native_handled);
        if (!native_handled) {
            yyerror("native-AOT runtime cannot execute a non-native cached "
                    "package body");
            return false;
        }
#else
        (void)module;
        std::shared_ptr<ski::bc::BytecodeIr> cached_proto;
        std::string decode_error;
        if (!ski_vm_decode_proto_payload(payload, cached_proto,
                                        decode_error))
            return false;
        bool native_handled = false;
        value_t *value = ski::aot::execute_native_proto(
            *cached_proto, nullptr, 0, true, native_handled);
        if (!native_handled) {
            value = ski_vm_execute_proto(*cached_proto);
        }
#endif
        if (!value)
            return false;
        if (load_stack.back().result)
            freeval(value);
        else
            load_stack.back().result = value;
        return true;
    };
    /* Direct parses (for example the container adapter) bypass package
     * import, so consult the active image here as well. */
    if (embedded && store::image_active()) {
        const store::image_module *module =
            store::find_image_module(package_name);
        if (module && !module->payload.empty())
            cache_hit = load_cached_payload(module, module->payload);
    }
    if (!cache_hit && !cache_path.empty()) {
        std::vector<std::pair<store::Section, std::string>> sections;
        store::artifact_header loaded;
        std::string cache_error;
        const auto read_start = std::chrono::steady_clock::now();
        const bool artifact_read =
            store::read_artifact(cache_path, cache_header, loaded, sections,
                                 cache_error);
        const double read_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - read_start).count();
        std::uintmax_t artifact_bytes = 0;
        if (artifact_read) {
            std::error_code size_error;
            artifact_bytes =
                std::filesystem::file_size(cache_path, size_error);
            if (size_error)
                artifact_bytes = 0;
        }
        ski::startup_profile::cache_note_read(
            artifact_read, (std::size_t)artifact_bytes, read_ms);
        if (artifact_read) {
            const std::string *payload = nullptr;
            for (const auto &section : sections) {
                if (section.first == store::Section::Protos) {
                    payload = &section.second;
                    break;
                }
            }
            if (payload) {
                const store::image_module *cached_module = nullptr;
                if (store::image_active()) {
                    const store::image_module *found =
                        store::find_image_module(package_name);
                    if (found && !found->payload.empty())
                        cached_module = found;
                }
                cache_hit = load_cached_payload(cached_module, *payload);
            }
        }
    }
    const bool cache_write =
        cache == store::cache_mode::readwrite && !cache_hit &&
        !cache_path.empty();
    if (cache_write) {
        store::cache_slot slot;
        slot.write = true;
        slot.path = cache_path;
        slot.header = cache_header;
        store::push_cache_slot(std::move(slot));
    }

#ifdef SKI_NO_SOURCE_FALLBACK
    int status = 0;
    if (!cache_hit) {
        error = "source package loading is not available in this runtime";
        status = 1;
    }
#else
    int status = cache_hit ? 0 : yyparse();
    parser_end_nested_parse();
#endif
    result = load_stack.back().result;
    load_stack.pop_back();

    if (cache_write) {
        if (store::cache_slot *slot = store::active_cache_slot()) {
            if (status == 0 && result && !slot->pending.empty()) {
                if (store::artifact_sink *sink =
                        store::active_artifact_sink()) {
                    /* Image builds collect the BytecodeIr in memory instead of
                     * writing and rescanning .skibc files. */
                    (*sink)(package_name, embedded ? "std" : "dev",
                            diag_current_source_name(), slot->header,
                            std::move(slot->pending));
                } else {
                    std::vector<std::pair<store::Section, std::string>>
                        sections;
                    sections.emplace_back(store::Section::Protos,
                                          std::move(slot->pending));
                    std::string artifact;
                    std::string cache_error;
                    if (store::encode_artifact(slot->header, sections,
                                               artifact, cache_error)) {
                        file_lock artifact_lock;
                        std::string lock_error;
                        if (acquire_module_lock(package_name, "dev",
                                                artifact_lock,
                                                lock_mode::exclusive,
                                                lock_error)) {
                            const auto write_start =
                                std::chrono::steady_clock::now();
                            const bool written = store::write_artifact(
                                slot->path, artifact, cache_error);
                            const double write_ms =
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() -
                                    write_start)
                                    .count();
                            if (written)
                                ski::startup_profile::cache_note_write(
                                    artifact.size(), write_ms);
                        }
                    }
                }
            }
        }
        store::pop_cache_slot();
    }

    eval_popscope();

#ifndef SKI_NO_SOURCE_FALLBACK
    scanner_checkpoint_restore(scan_cp);
    restore_parser_globals(saved_char, saved_lval, saved_errs);
#endif
    diag_restore_source(diag_cp);
    import_base = saved_import_base;
    g_interactive = saved_interactive;
    --g_package_loading;
    active_eval_context().runtime_error_count = saved_runtime_errors;
    g_statement_invalid = saved_invalid;

    if (status != 0 || diag_error_count() != errors_before || !result) {
        freeval(result);
        result = NULL;
        if (error.empty())
            error = "package failed to load";
        return false;
    }
    if (result->type == T_dict)
        ((dict_value_t *)result)->payload->logical_package = package_name;
    return true;
}

SKI_THREAD_LOCAL std::vector<std::string> macro_loading_keys;

/* Parse a package purely to collect `export macro` templates.  Unlike
 * parse_package_source, no statement is evaluated and no namespace is built. */
bool parse_package_macros(const std::string &source_text,
                          const std::string &source_name,
                          const std::string &package_name,
                          const std::string &module_name,
                          const std::string &base_dir, const std::string &key,
                          std::string &error) {
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)source_text; (void)source_name; (void)package_name;
    (void)module_name; (void)base_dir; (void)key;
    error = "macro package loading is not available in this runtime";
    return false;
#else
    ski::typecheck::suppress_scope typecheck_scope(true);
    std::lock_guard<std::recursive_timed_mutex> parse_gate(
        package_parse_gate());
    std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
    parser_lock_depth_guard depth_guard;

    int saved_char = yychar;
    YYSTYPE saved_lval = yylval;
    int saved_errs = yynerrs;
    FILE *saved_yyin = yyin;
    int saved_indent = indent_count;
    scanner_checkpoint *scan_cp = scanner_checkpoint_save();
    diag_source_checkpoint diag_cp;
    diag_save_source(diag_cp);

    bool saved_interactive = g_interactive;
    bool saved_invalid = g_statement_invalid;
    bool saved_macro_only = g_macro_only_parse;
    bool saved_include_collect = g_include_collect;
    int saved_include_depth = g_include_function_depth;
    int saved_runtime_errors = active_eval_context().runtime_error_count;
    int errors_before = diag_error_count();
    std::string saved_import_base = import_base;
    std::string saved_export_key = user_macros_export_key();

    macro_loading_keys.push_back(key);
    g_macro_only_parse = true;
    g_include_collect = false;
    g_include_function_depth = 0;
    g_interactive = false;
    g_statement_invalid = false;
    if (!base_dir.empty() && base_dir != import_base)
        import_base = normalize_dir(base_dir);
    ++g_package_loading;
    parser_begin_nested_parse();
    user_macros_set_export_key(key.c_str());
    indent_count = 0;
    reset_scanner_state_memory(source_text.data(), source_text.size());
    diag_start_source();
    diag_set_source_name(source_name);
    diag_set_package_name(package_name);
    diag_set_module_name(module_name);

#ifdef SKI_NO_SOURCE_FALLBACK
    int status = 1;
    error = "macro source parsing is not available in this runtime";
#else
    int status = yyparse();
#endif

    user_macros_set_export_key(saved_export_key.empty()
                                   ? NULL
                                   : saved_export_key.c_str());
    parser_end_nested_parse();
    --g_package_loading;
    macro_loading_keys.pop_back();
    g_macro_only_parse = saved_macro_only;
    g_include_collect = saved_include_collect;
    g_include_function_depth = saved_include_depth;
    indent_count = saved_indent;
    yyin = saved_yyin;
    import_base = saved_import_base;
    g_interactive = saved_interactive;
    g_statement_invalid = saved_invalid;
    active_eval_context().runtime_error_count = saved_runtime_errors;
    scanner_checkpoint_restore(scan_cp);
    diag_restore_source(diag_cp);
    restore_parser_globals(saved_char, saved_lval, saved_errs);

    if (status != 0 || diag_error_count() != errors_before) {
        if (error.empty())
            error = "failed to parse macro exports from " + source_name;
        return false;
    }
    return true;
#endif
}

bool resolve_macro_export_source(const char *path, const char *base_dir,
                                 std::string &source, std::string &source_name,
                                 std::string &key, std::string &package_name,
                                 std::string &module_name,
                                 std::string &error) {
    if (!path || !*path) {
        error = "empty macro import path";
        return false;
    }
    if (path[0] == '\x02') {
        error = "macro import from external modules is not supported";
        return false;
    }
    import_spec spec;
    if (!parse_import_spec(path, spec, error))
        return false;

    if (spec.kind == IMPORT_ABSOLUTE) {
        if (const char *embedded = find_embedded_source(spec.dotted)) {
            key = "builtin:" + spec.dotted;
            source = embedded;
            source_name = "<" + spec.dotted + ">";
            package_name = spec.dotted;
            module_name.clear();
            return true;
        }
    }

    fs::path base;
    if (spec.kind == IMPORT_PROJECT) {
        base = ensure_project_root();
    } else if (spec.kind == IMPORT_RELATIVE) {
        std::string lexical_base =
            (base_dir && *base_dir) ? base_dir : import_base;
        if (lexical_base.empty()) {
            error = "no base directory for relative macro import";
            return false;
        }
        base = path_from_utf8(lexical_base);
        for (int i = 0; i < spec.up_levels; ++i) {
            fs::path parent = base.parent_path();
            if (parent.empty() || parent == base) {
                error = "relative macro import escapes filesystem root";
                return false;
            }
            base = parent;
        }
        if (!relative_import_allowed(base, error))
            return false;
    } else {
        base = main_directory;
    }

    resolved_package resolved;
    if (!resolve_package_at(base, spec.dotted, resolved, error))
        return false;
    if (!finalize_package_identity(resolved, error))
        return false;

    key = resolved.key;
    source_name = path_to_utf8(resolved.file);
    package_name = resolved.package;
    module_name = resolved.module;
    if (!load_source_file(source_name, source_encoding_get(), source, error)) {
        error = "cannot load macro package " + source_name + ": " + error;
        return false;
    }
    return true;
}

bool parse_worker_source_impl(const std::string &path, std::string &error) {
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)path;
    error = "worker source loading is not available in this runtime";
    return false;
#else
    std::unique_lock<std::recursive_timed_mutex> parse_gate(
        package_parse_gate(), std::defer_lock);
    if (!parse_gate.try_lock_for(std::chrono::milliseconds(10000))) {
        error = "worker script parser is busy";
        return false;
    }
    std::string source;
    if (!load_source_file(path, source_encoding_get(), source, error)) {
        error = "cannot load worker script " + path + ": " + error;
        return false;
    }

    std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
    parser_lock_depth_guard depth_guard;

    int saved_char = yychar;
    YYSTYPE saved_lval = yylval;
    int saved_errs = yynerrs;
    FILE *saved_yyin = yyin;
    int saved_indent = indent_count;
    scanner_checkpoint *scan_cp = scanner_checkpoint_save();
    diag_source_checkpoint diag_cp;
    diag_save_source(diag_cp);

    bool saved_interactive = g_interactive;
    int saved_runtime_errors = active_eval_context().runtime_error_count;
    bool saved_invalid = g_statement_invalid;
    int errors_before = diag_error_count();
    std::string saved_import_base = import_base;

    g_interactive = false;
    g_statement_invalid = false;
    ++g_package_loading;
    parser_begin_nested_parse();
    reset_scanner_state_memory(source.data(), source.size());
    diag_start_source();
    diag_set_source_name(path);
    diag_set_package_name("worker");

#ifdef SKI_NO_SOURCE_FALLBACK
    int status = 1;
    error = "worker source parsing is not available in this runtime";
#else
    int status = yyparse();
#endif
    parser_end_nested_parse();

    scanner_checkpoint_restore(scan_cp);
    yyin = saved_yyin;
    indent_count = saved_indent;
    diag_restore_source(diag_cp);
    restore_parser_globals(saved_char, saved_lval, saved_errs);
    import_base = saved_import_base;
    g_interactive = saved_interactive;
    --g_package_loading;
    active_eval_context().runtime_error_count = saved_runtime_errors;
    g_statement_invalid = saved_invalid;

    if (status != 0 || diag_error_count() != errors_before) {
        if (error.empty())
            error = "worker script failed to parse";
        return false;
    }
    return true;
#endif
}

bool load_package_file(const resolved_package &resolved,
                       const std::string &expected_name, value_t *&result,
                       std::string &error) {
    if (resolved.key.rfind("image:", 0) == 0) {
        const ski::bc::store::application_image *image =
            ski::bc::store::active_image();
        const ski::bc::store::image_module *module =
            ski::bc::store::find_image_module(resolved.package);
        if (!image || !module) {
            error = "application image has no module " + resolved.package;
            return false;
        }
        if (!module->payload.empty()) {
#ifdef SKI_NATIVE_AOT_RUNTIME
            std::shared_ptr<const ski::bc::BytecodeIr> ir;
            ski::aot::native_provider *provider =
                ski::aot::active_native_provider();
            ski::aot::native_metadata_function metadata;
            if (!module->has_native_code_id || !provider) {
                error = "application image module has no native code id: " +
                        resolved.package;
                return false;
            }
            ski::ipc::CodeId id;
            id.bytes = module->native_code_id;
            if (!provider->find_metadata(id, metadata) || !metadata.ir) {
                error = "application image module has no native metadata: " +
                        resolved.package;
                return false;
            }
            ir = metadata.ir;
#else
            std::shared_ptr<ski::bc::BytecodeIr> ir;
            if (!ski_vm_decode_proto_payload(module->payload, ir, error))
                return false;
#endif

            package_load_context context;
            context.expected_name = expected_name;
            context.result = NULL;
            load_stack.push_back(context);
            const std::string saved_package = diag_current_package_name();
            const std::string saved_module = diag_current_module_name();
            const std::string saved_source = diag_current_source_name();
            const std::string saved_import_base = import_base;
            const std::string image_directory =
                ski::bc::store::image_module_directory(resolved.package);
            if (!image_directory.empty())
                import_base = image_directory;
            diag_set_package_name(resolved.package.c_str());
            diag_set_module_name(resolved.module.c_str());
            /* Named types inside the BytecodeIr were compiled under the module's
             * own source identity; restore it so import aliases and struct
             * declarations register against the same module. */
            if (!module->source_name.empty())
                diag_set_source_name(module->source_name);
            eval_push_isolated_scope();
            bool native_handled = false;
            value_t *value = ski::aot::execute_native_proto(
                *ir, nullptr, 0, true, native_handled);
            if (!native_handled) {
#ifdef SKI_NATIVE_AOT_RUNTIME
                yyerror("native-AOT runtime cannot execute a non-native image "
                        "package body");
#else
                value = ski_vm_execute_proto(*ir);
#endif
            }
            eval_popscope();
            result = load_stack.back().result;
            load_stack.pop_back();
            diag_set_package_name(saved_package.c_str());
            diag_set_module_name(saved_module.c_str());
            diag_set_source_name(saved_source);
            import_base = saved_import_base;
            if (!result)
                result = value;
            else if (value && value != result)
                freeval(value);
            if (!result) {
                error = "application image module failed: " + resolved.package;
                return false;
            }
            return true;
        }
        if (resolved.file.empty()) {
            error = "application image module has no payload: " +
                    resolved.package;
            return false;
        }
    }
    const std::string package_path = path_to_utf8(resolved.file);
    std::string source_text;
    const ski::bc::store::image_module *source_module =
        ski::bc::store::image_active() &&
                resolved.key.rfind("image:", 0) == 0
            ? ski::bc::store::find_image_module(resolved.package)
            : nullptr;
    if (source_module && !source_module->source.empty()) {
        source_text = source_module->source;
    } else if (!load_source_file(package_path, source_encoding_get(),
                                 source_text, error)) {
        error = "cannot load package file " + package_path + ": " + error;
        return false;
    }
    return parse_package_source(source_text, package_path, expected_name,
                                resolved.package, resolved.module,
                                path_to_utf8(resolved.directory),
                                result, error);
}

value_t *import_embedded_package(const std::string &dotted,
                                 const char *source, std::string &error) {
    if (!source) {
        error = "embedded package has no source: " + dotted;
        return NULL;
    }
    std::string key = "builtin:" + dotted;
    if (is_loading(key)) {
        error = "cyclic package import: " + key;
        return NULL;
    }
    std::string hidden = package_cache_key(key);
    if (value_t *cached = lookup_global_symbol(hidden.c_str()))
        return dupval(cached);

    /* An application image may carry the embedded std modules it uses as
     * BytecodeIr; prefer those and keep the source as the fallback. */
    if (ski::bc::store::image_active() &&
        ski::bc::store::find_image_module(dotted)) {
        resolved_package resolved;
        resolved.key = "image:" + dotted;
        resolved.package = dotted;
        resolved.module =
            ski::bc::store::image_enclosing_module(dotted);
        if (value_t *value =
                import_resolved(dotted, resolved, nullptr, error))
            return value;
    }
    if (!*source) {
        error = "embedded package is not available in this runtime: " + dotted;
        return NULL;
    }

    loading_paths.push_back(key);
    value_t *namespace_value = NULL;
    bool ok = parse_package_source(
        source, "<" + dotted + ">", split_dotted(dotted).back(), dotted, "",
        import_base, namespace_value, error, false);
    loading_paths.pop_back();

    if (!ok) {
        freeval(namespace_value);
        return NULL;
    }
    save_global_symbol(hidden.c_str(), namespace_value);
    return dupval(namespace_value);
}

} // namespace package_impl
} // namespace ski
