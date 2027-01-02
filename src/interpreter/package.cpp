#include "package.h"

#include "image_store.h"
#include "package_impl.h"
#include "package_internal.h"
#include "package_std.h"

#include "std_namespace.h"

#include "binding_registry.h"

#include "ast.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval.h"
#include "eval_context.h"
#include "file_lock.h"
#include "modfile.h"
#ifndef SKI_NO_SOURCE_FALLBACK
#include "parser.hpp"
#endif
#include "parser_lock.h"
#include "path.h"
#include "platform.h"
#include "repl.h"
#include "runtime_state.h"
#include "scopestack.h"
#include "source_encoding.h"
#include "startup_profile.h"
#include "std_layers.h"
#include "stdio_stream.h"
#include "symbol.h"
#include "typecheck.h"
#include "unicode_ident.h"
#include "user_macros.h"
#include "valuetype.h"

#ifndef SKI_NO_SOURCE_FALLBACK
#include "std_server_source.inc"
#include "std_cache_source.inc"
#include "std_kv_source.inc"
#include "std_metrics_source.inc"
#ifdef SKI_ENABLE_TENSOR
#include "std_array_source.inc"
#endif
#include "std_inplace_source.inc"
#include "std_path_source.inc"
#include "std_dict_key_source.inc"
#include "std_ops_source.inc"
#include "std_traits_source.inc"
#include "std_ipc_source.inc"
#include "std_rpc_source.inc"
#ifdef SKI_ENABLE_TENSOR
#include "std_complex_source.inc"
#include "std_grad_source.inc"
#include "std_matrix_source.inc"
#include "std_linalg_source.inc"
#include "std_vector_source.inc"
#include "std_nn_source.inc"
#include "std_train_source.inc"
#endif
#include "std_config_source.inc"
#include "std_test_source.inc"
#include "std_syntax_source.inc"
#define SKI_EMBEDDED_SOURCE(symbol) symbol
#else
/* CLI-free runtimes load std modules from the application image.  Keep the
 * embedded package names for import resolution/image lookup, but omit the
 * embedded script text from the binary. */
#define SKI_EMBEDDED_SOURCE(symbol) nullptr
#endif

#include <chrono>

#include <algorithm>
#include <cctype>
#include <cerrno>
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

#ifndef SKI_NO_SOURCE_FALLBACK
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
#endif

using ski::package_internal::find_enclosing_module;
using ski::package_internal::is_identifier;
using ski::package_internal::is_reserved_main_package;
using ski::package_internal::path_relative_dotted;
using ski::package_internal::path_within_root;
using ski::package_internal::relative_import_allowed;
using ski::package_internal::resolve_package_at;
using ski::package_internal::resolve_package_file;
using ski::package_internal::resolved_package;
using ski::package_internal::split_dotted;
using ski::package_internal::validate_package_parts;
using ski::package_internal::absolute_dir;
using ski::package_internal::canonical_file;
using ski::package_internal::has_module_manifest;
using ski::package_internal::is_module_manifest_name;
using ski::package_internal::is_source_extension;
using ski::package_internal::module_manifest;
using ski::package_internal::module_export_spec;
using ski::package_internal::load_module_manifest;
using ski::package_internal::module_manifest_path;
using ski::package_internal::normalize_dir;
using ski::package_internal::path_from_utf8;
using ski::package_internal::path_to_utf8;

namespace ski {
namespace package_impl {

namespace fs = std::filesystem;

using ski::package_internal::find_enclosing_module;
using ski::package_internal::is_identifier;
using ski::package_internal::is_reserved_main_package;
using ski::package_internal::path_relative_dotted;
using ski::package_internal::path_within_root;
using ski::package_internal::relative_import_allowed;
using ski::package_internal::resolve_package_at;
using ski::package_internal::resolve_package_file;
using ski::package_internal::resolved_package;
using ski::package_internal::split_dotted;
using ski::package_internal::validate_package_parts;

using ski::package_internal::absolute_dir;
using ski::package_internal::canonical_file;
using ski::package_internal::has_module_manifest;
using ski::package_internal::is_module_manifest_name;
using ski::package_internal::is_source_extension;
using ski::package_internal::module_manifest;
using ski::package_internal::module_export_spec;
using ski::package_internal::load_module_manifest;
using ski::package_internal::module_manifest_path;
using ski::package_internal::normalize_dir;
using ski::package_internal::path_from_utf8;
using ski::package_internal::path_to_utf8;

SKI_THREAD_LOCAL std::string main_source_path;
SKI_THREAD_LOCAL fs::path main_directory;
SKI_THREAD_LOCAL std::vector<std::string> search_roots;
SKI_THREAD_LOCAL std::string import_base;
SKI_THREAD_LOCAL fs::path project_root;
SKI_THREAD_LOCAL bool project_root_resolved = false;
SKI_THREAD_LOCAL std::vector<package_load_context> load_stack;
SKI_THREAD_LOCAL std::vector<std::string> loading_paths;
SKI_THREAD_LOCAL std::vector<std::string> include_stack;
SKI_THREAD_LOCAL std::unordered_set<std::string> include_once_paths;

struct embedded_package_source {
    const char *name;
    const char *source;
};

const embedded_package_source kEmbeddedPackages[] = {
    {"std.server", SKI_EMBEDDED_SOURCE(kStdServerSource)},
    {"std.cache", SKI_EMBEDDED_SOURCE(kStdCacheSource)},
    {"std.kv", SKI_EMBEDDED_SOURCE(kStdKvSource)},
    {"std.metrics", SKI_EMBEDDED_SOURCE(kStdMetricsSource)},
#ifdef SKI_ENABLE_TENSOR
    {"std.array", SKI_EMBEDDED_SOURCE(kStdArraySource)},
#endif
    {"std.inplace", SKI_EMBEDDED_SOURCE(kStdInplaceSource)},
    {"std.path", SKI_EMBEDDED_SOURCE(kStdPathSource)},
    {"std.dict_key", SKI_EMBEDDED_SOURCE(kStdDictKeySource)},
    {"std.ops", SKI_EMBEDDED_SOURCE(kStdOpsSource)},
    {"std.traits", SKI_EMBEDDED_SOURCE(kStdTraitsSource)},
    {"std.ipc", SKI_EMBEDDED_SOURCE(kStdIpcSource)},
    {"std.rpc", SKI_EMBEDDED_SOURCE(kStdRpcSource)},
#ifdef SKI_ENABLE_TENSOR
    {"std.complex", SKI_EMBEDDED_SOURCE(kStdComplexSource)},
    {"std.grad", SKI_EMBEDDED_SOURCE(kStdGradSource)},
    {"std.matrix", SKI_EMBEDDED_SOURCE(kStdMatrixSource)},
    {"std.linalg", SKI_EMBEDDED_SOURCE(kStdLinalgSource)},
    {"std.vector", SKI_EMBEDDED_SOURCE(kStdVectorSource)},
    {"std.nn", SKI_EMBEDDED_SOURCE(kStdNnSource)},
    {"std.train", SKI_EMBEDDED_SOURCE(kStdTrainSource)},
#endif
    {"std.config", SKI_EMBEDDED_SOURCE(kStdConfigSource)},
    {"std.test", SKI_EMBEDDED_SOURCE(kStdTestSource)},
    {"std.syntax", SKI_EMBEDDED_SOURCE(kStdSyntaxSource)},
};

const char *find_embedded_source(const std::string &dotted) {
    /* The module manifest decides which packages exist in this build; a
     * disabled script module must fail like an unknown package. */
    if (const stdlib::std_layer_spec *layer =
            stdlib::find_std_layer(dotted.c_str())) {
        if (!stdlib::std_feature_enabled(layer->feature))
            return NULL;
    }
    for (const auto &entry : kEmbeddedPackages) {
        if (dotted == entry.name)
            return entry.source ? entry.source : "";
    }
    return NULL;
}

fs::path find_project_root(const fs::path &start) {
    const std::string root =
        ski::modfile::find_root(path_to_utf8(start));
    return root.empty() ? start : path_from_utf8(root);
}

fs::path ensure_project_root() {
    if (!project_root_resolved) {
        fs::path start = path_from_utf8(import_base);
        if (start.empty())
            start = path_from_utf8(thread_cwd());
        project_root = find_project_root(start);
        project_root_resolved = true;
    }
    return project_root;
}

std::string package_cache_key(const std::string &canonical_path) {
    return std::string("\x01pkg:") + canonical_path;
}

struct seeded_import_entry {
    std::string path;
    std::string base;
    value_t *namespace_value = nullptr;
};

std::vector<seeded_import_entry> &seeded_import_registry() {
    static SKI_THREAD_LOCAL std::vector<seeded_import_entry> entries;
    return entries;
}

value_t *take_seeded_import(const char *dotted_path, const char *base_dir) {
    if (!dotted_path)
        return NULL;
    std::string base = base_dir ? base_dir : "";
    for (const seeded_import_entry &entry : seeded_import_registry()) {
        if (entry.path == dotted_path && entry.base == base)
            return dupval(entry.namespace_value);
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Module manifest
 * ------------------------------------------------------------------------ */

bool load_cached_module_native_impl(const std::string &path,
                                    const std::string &version,
                                    module_native_spec &out,
                                    std::string &error) {
    const std::string root = ski::modfile::cache_path(path, version);
    const module_manifest *manifest =
        load_module_manifest(ski::path_from_utf8(root), error);
    if (!manifest)
        return false;
    out = manifest->native;
    return true;
}

bool find_module_root_at(const fs::path &search_root,
                         const std::string &dotted, fs::path &root,
                         std::string &name, std::string &error) {
    std::vector<std::string> parts = split_dotted(dotted);
    if (parts.empty()) {
        error = "empty package path";
        return false;
    }
    if (!is_identifier(parts[0])) {
        error = "invalid module path";
        return false;
    }
    /* An application image serves module manifests from memory under a
     * virtual source root; package resolution keeps its path-based shape. */
    if (ski::bc::store::image_active()) {
        if (const ski::bc::store::image_module *module =
                ski::bc::store::find_image_module(parts[0])) {
            if (!module->source.empty()) {
                if (const std::string *path =
                        ski::bc::store::image_source_path(parts[0])) {
                    root = path_from_utf8(*path).parent_path();
                    name = parts[0];
                    return true;
                }
            }
        }
        if (ski::bc::store::image_hermetic())
            return false;
    }
    fs::path candidate = search_root / path_from_utf8(parts[0]);
    if (has_module_manifest(candidate)) {
        root = candidate;
        name = parts[0];
        return true;
    }
    return false;
}

bool find_module_root(const std::string &dotted, fs::path &root,
                      std::string &name, std::string &error) {
    for (const std::string &search_root : search_roots) {
        if (find_module_root_at(path_from_utf8(search_root), dotted, root,
                                name, error))
            return true;
    }
    return false;
}

bool is_loading(const std::string &key) {
    return std::find(loading_paths.begin(), loading_paths.end(), key) !=
           loading_paths.end();
}

bool finalize_package_identity(resolved_package &resolved,
                               std::string &error) {
    /* Image-backed modules already carry their package identity. */
    if (resolved.key.rfind("image:", 0) == 0)
        return true;
    fs::path module_root;
    std::string module_name;
    bool found = false;
    if (!find_enclosing_module(resolved.file, module_root, module_name, found,
                               error))
        return false;

    std::string relative;
    if (found) {
        if (!path_relative_dotted(module_root, resolved.file, relative)) {
            error = "cannot derive package path from " +
                    path_to_utf8(resolved.file);
            return false;
        }
        resolved.package = module_name + "." + relative;
        resolved.module = module_name;
        return true;
    }

    const fs::path root = ensure_project_root();
    if (!path_relative_dotted(root, resolved.file, relative)) {
        error = "ordinary packages must be under project_root: " +
                path_to_utf8(resolved.file);
        return false;
    }
    resolved.package = relative;
    resolved.module.clear();
    return true;
}

value_t *import_resolved(const std::string &dotted,
                         resolved_package &resolved,
                         std::string *package_out,
                         std::string &error) {
    if (!finalize_package_identity(resolved, error))
        return NULL;
    if (package_out)
        *package_out = resolved.package;
    if (is_loading(resolved.key)) {
        error = "cyclic package import: " + resolved.key;
        return NULL;
    }

    std::string hidden = package_cache_key(resolved.key);
    if (value_t *cached = lookup_global_symbol(hidden.c_str()))
        return dupval(cached);

    loading_paths.push_back(resolved.key);

    value_t *namespace_value = NULL;
    bool ok = load_package_file(
        resolved, split_dotted(dotted).back(), namespace_value, error);
    if (ok) {
        ok = load_child_packages(dotted, resolved.file,
                                 namespace_value, error);
    }

    loading_paths.pop_back();

    if (!ok) {
        freeval(namespace_value);
        return NULL;
    }

    save_global_symbol(hidden.c_str(), namespace_value);
    if (namespace_value && namespace_value->type == T_dict)
        ((dict_value_t *)namespace_value)->payload->logical_package =
            resolved.package;
    return dupval(namespace_value);
}

/* Load exactly one package file, without implicitly merging child packages. */
value_t *import_package_exact(const std::string &dotted,
                              resolved_package &resolved,
                              std::string *package_out,
                              std::string &error) {
    if (!finalize_package_identity(resolved, error))
        return NULL;
    if (package_out)
        *package_out = resolved.package;
    if (is_loading(resolved.key)) {
        error = "cyclic package import: " + resolved.key;
        return NULL;
    }
    std::string hidden = package_cache_key(resolved.key);
    if (value_t *cached = lookup_global_symbol(hidden.c_str()))
        return dupval(cached);

    loading_paths.push_back(resolved.key);
    value_t *namespace_value = NULL;
    bool ok = load_package_file(
        resolved, split_dotted(dotted).back(), namespace_value, error);
    loading_paths.pop_back();
    if (!ok) {
        freeval(namespace_value);
        return NULL;
    }
    save_global_symbol(hidden.c_str(), namespace_value);
    if (namespace_value && namespace_value->type == T_dict)
        ((dict_value_t *)namespace_value)->payload->logical_package =
            resolved.package;
    return dupval(namespace_value);
}

bool parse_import_spec(const char *raw, import_spec &spec, std::string &error) {
    std::string path = raw ? raw : "";
    if (path.empty()) {
        error = "empty package path";
        return false;
    }

    size_t pos = 0;
    spec.kind = IMPORT_ABSOLUTE;
    spec.up_levels = 0;

    if (path[pos] == '@') {
        spec.kind = IMPORT_PROJECT;
        ++pos;
    } else if (path[pos] == '.') {
        spec.kind = IMPORT_RELATIVE;
        size_t start = pos;
        while (pos < path.size() && path[pos] == '.')
            ++pos;
        spec.up_levels = (int)(pos - start - 1);
    }

    if (pos >= path.size()) {
        error = "empty package path";
        return false;
    }
    spec.dotted = path.substr(pos);

    std::vector<std::string> parts;
    if (!validate_package_parts(spec.dotted, parts, error))
        return false;
    return true;
}

bool is_std_submodule(const std::string &dotted) {
    return dotted.size() > 4 && dotted.starts_with("std.");
}

value_t *dict_lookup_string(const dict_value_t *dict, const std::string &key) {
    if (!dict)
        return NULL;
    for (const auto &entry : dict->payload->items) {
        if (entry.first->type == T_string &&
            std::strcmp(((const string_value_t *)entry.first)->value,
                        key.c_str()) == 0)
            return entry.second;
    }
    return NULL;
}

value_t *import_std_submodule(const std::string &dotted,
                              const char *base_dir, std::string &error) {
    std::string std_error;
    value_t *root = package_import("std", base_dir, nullptr, std_error);
    if (!root) {
        error = std_error;
        return NULL;
    }

    value_t *current = root;
    size_t start = 4; /* skip "std." */
    while (start <= dotted.size()) {
        size_t end = dotted.find('.', start);
        if (end == std::string::npos)
            end = dotted.size();
        std::string part = dotted.substr(start, end - start);
        value_t *next = NULL;
        if (current->type == T_dict)
            next = dict_lookup_string((const dict_value_t *)current, part);
        if (!next) {
            error = "package not found: " + dotted;
            freeval(root);
            return NULL;
        }
        current = next;
        if (end == dotted.size())
            break;
        start = end + 1;
    }

    value_t *result = dupval(current);
    freeval(root);
    return result;
}

value_t *package_import_impl(const char *dotted_path, const char *base_dir,
                             std::string *package_out, std::string &error) {
    if (dotted_path && dotted_path[0] == '\x02')
        return import_external_module(dotted_path + 1, package_out, error);
    if (value_t *seeded = take_seeded_import(dotted_path, base_dir))
        return seeded;
    import_spec spec;
    if (!parse_import_spec(dotted_path, spec, error))
        return NULL;
    if (is_std_submodule(spec.dotted)) {
        if (const stdlib::std_layer_spec *layer =
                stdlib::find_std_layer(spec.dotted.c_str())) {
            if (!stdlib::std_feature_enabled(layer->feature)) {
                error = "package not found: " + spec.dotted;
                return NULL;
            }
        }
    }
    ski::startup_profile::span_scope import_span("import ", spec.dotted);

    /* `main` is the entry script's package and is never importable. */
    if (is_reserved_main_package(spec.dotted)) {
        error = "package name \"main\" is reserved for the entry script";
        return NULL;
    }

    /*
     * A top-level directory with module.ski is a module boundary.  Imports
     * from outside the module may only use the public namespace or a package
     * alias declared in the manifest; internal packages keep using normal
     * physical imports.
     */
    if ((spec.kind == IMPORT_ABSOLUTE || spec.kind == IMPORT_PROJECT) &&
        spec.dotted != "std") {
        fs::path module_root;
        std::string module_name;
        std::string module_error;
        bool module_found = false;
        if (spec.kind == IMPORT_PROJECT) {
            module_found = find_module_root_at(
                ensure_project_root(), spec.dotted, module_root, module_name,
                module_error);
        } else {
            module_found = find_module_root(spec.dotted, module_root,
                                             module_name, module_error);
        }
        if (module_found) {
            std::vector<std::string> parts = split_dotted(spec.dotted);
            if (parts.size() == 1)
                return import_module_root(module_name, module_root, error);
            if (parts.size() == 2)
                return import_module_public_package(
                    module_name, parts[1], module_root, package_out, error);
            error = "module member is not exported: " + spec.dotted;
            return NULL;
        }
    }

    /* Only a bare `std` refers to the built-in standard library. */
    if (spec.kind == IMPORT_ABSOLUTE && spec.dotted == "std") {
        if (!package_ensure_std_namespace(error))
            return NULL;
        std::string hidden = package_cache_key("builtin:std");
        return dupval(lookup_global_symbol(hidden.c_str()));
    }

    if (spec.kind == IMPORT_ABSOLUTE) {
        if (const char *source = find_embedded_source(spec.dotted)) {
            if (ski::module_registered(spec.dotted)) {
                error = "ambiguous import: " + spec.dotted +
                        " is both a package and a native module";
                return NULL;
            }
            value_t *loaded =
                import_embedded_package(spec.dotted, source, error);
            if (loaded && spec.dotted.size() > 4 &&
                spec.dotted.compare(0, 4, "std.") == 0 &&
                spec.dotted.find('.', 4) == std::string::npos) {
                bind_std_member(spec.dotted.substr(4), loaded);
            }
            return loaded;
        }
    }

    resolved_package resolved;
    if (spec.kind == IMPORT_ABSOLUTE) {
        std::string resolve_error;
        if (!resolve_package_at(main_directory, spec.dotted, resolved,
                                resolve_error)) {
            if (ski::module_registered(spec.dotted))
                return ski::import_module(spec.dotted, error);
            if (is_std_submodule(spec.dotted))
                return import_std_submodule(spec.dotted, base_dir, error);
            error = resolve_error;
            return NULL;
        }
        if (ski::module_registered(spec.dotted)) {
            error = "ambiguous import: " + spec.dotted +
                    " is both a package and a native module";
            return NULL;
        }
    } else {
        fs::path base;
        if (spec.kind == IMPORT_PROJECT) {
            base = ensure_project_root();
        } else {
            std::string lexical_base =
                (base_dir && *base_dir) ? base_dir : import_base;
            if (lexical_base.empty()) {
                error = "no base directory for relative import";
                return NULL;
            }
            base = path_from_utf8(lexical_base);
            for (int i = 0; i < spec.up_levels; ++i) {
                fs::path parent = base.parent_path();
                if (parent.empty() || parent == base) {
                    error = "relative import escapes filesystem root";
                    return NULL;
                }
                base = parent;
            }
            if (!relative_import_allowed(base, error))
                return NULL;
        }

        if (base.empty()) {
            error = "no project root for import";
            return NULL;
        }
        if (!resolve_package_at(base, spec.dotted, resolved, error))
            return NULL;
    }

    return import_resolved(spec.dotted, resolved, package_out, error);
}

} // namespace package_impl
} // namespace ski

using namespace ski::package_impl;

void package_install_default_std() { package_install_default_std_impl(); }

bool package_install_std_native_aliases(value_t *root, std::string &error) {
    return package_install_std_native_aliases_impl(root, error);
}

bool package_install_std_script_placeholders(value_t *root,
                                             std::string &error) {
    return package_install_std_script_placeholders_impl(root, error);
}

bool package_load_exported_macros(const char *path, const char *base_dir,
                                  std::string *key_out, std::string &error) {
#ifdef SKI_NO_SOURCE_FALLBACK
    (void)path;
    (void)base_dir;
    (void)key_out;
    error = "macro imports are not available in this runtime";
    return false;
#else
    std::string source;
    std::string source_name;
    std::string key;
    std::string package_name;
    std::string module_name;
    if (!resolve_macro_export_source(path, base_dir, source, source_name, key,
                                     package_name, module_name, error))
        return false;
    if (key_out)
        *key_out = key;
    if (std::find(macro_loading_keys.begin(), macro_loading_keys.end(), key) !=
        macro_loading_keys.end()) {
        error = "cyclic macro import: " + key;
        return false;
    }
    if (user_macros_has_exports(key.c_str()))
        return true;
    if (!parse_package_macros(source, source_name, package_name, module_name,
                              base_dir ? base_dir : "", key, error))
        return false;
    return true;
#endif
}

bool package_validate_external_import(const char *path, std::string &error) {
    if (!path || path[0] != '\x02')
        return true;
    const std::string project_root = path_to_utf8(ensure_project_root());
    if (project_root.empty() || !ski::modfile::exists(project_root))
        return true;

    std::string module;
    std::string version;
    std::string subpath;
    if (!find_external_require(project_root, path + 1, module, version,
                               subpath, error))
        return false;

    const fs::path root =
        path_from_utf8(ski::modfile::cache_path(module, version));
    std::error_code ec;
    if (!has_module_manifest(root))
        return true;

    const std::string module_name =
        ski::modfile::module_name_from_path(module);
    if (subpath.empty()) {
        const module_manifest *manifest =
            load_module_manifest(root, error);
        return manifest != nullptr;
    }

    std::vector<std::string> parts = split_external_path(subpath);
    if (parts.empty()) {
        error = "empty external package path";
        return false;
    }
    resolved_package ignored;
    std::string package_path;
    return resolve_module_public_package(module_name, parts[0], root, ignored,
                                         package_path, error);
}

bool load_cached_module_native(const std::string &path,
                               const std::string &version,
                               module_native_spec &out, std::string &error) {
    return load_cached_module_native_impl(path, version, out, error);
}

bool evaluate_include_source(const char *path, std::string &error) {
    return evaluate_include_source_impl(path, error);
}

bool parse_worker_source(const std::string &path, std::string &error) {
    return parse_worker_source_impl(path, error);
}

void package_configure(const std::string &source_path,
                       const std::vector<std::string> &cli_dirs) {
    search_roots.clear();
    main_source_path.clear();
    import_base.clear();
    project_root.clear();
    project_root_resolved = false;
    main_directory.clear();

    fs::path source = path_from_utf8(source_path);
    std::error_code ec;

    if (!source_path.empty() && source_path != "-") {
        if (source.is_relative())
            source = fs::absolute(source, ec);
        if (!ec) {
            main_source_path = path_to_utf8(source.lexically_normal());
            fs::path directory = source.parent_path();
            if (!directory.empty()) {
                main_directory =
                    path_from_utf8(absolute_dir(path_to_utf8(directory)));
                search_roots.push_back(path_to_utf8(main_directory));
            }
        }
    }

    if (main_directory.empty()) {
        const std::string cwd = thread_cwd();
        main_directory =
            path_from_utf8(absolute_dir(cwd.empty() ? "." : cwd));
        search_roots.push_back(path_to_utf8(main_directory));
    }

    import_base = path_to_utf8(main_directory);

    for (const std::string &dir : cli_dirs) {
        if (!dir.empty())
            search_roots.push_back(normalize_dir(dir));
    }

    std::string env;
    if (thread_env_get("SKI_PACKAGE_PATH", env) && !env.empty()) {
#ifdef _WIN32
        const char separator = ';';
#else
        const char separator = ':';
#endif
        std::string value = env;
        size_t start = 0;
        for (;;) {
            size_t end = value.find(separator, start);
            std::string dir = end == std::string::npos
                                  ? value.substr(start)
                                  : value.substr(start, end - start);
            if (!dir.empty())
                search_roots.push_back(normalize_dir(dir));
            if (end == std::string::npos)
                break;
            start = end + 1;
        }
    }
}

bool package_is_loading() {
    return !load_stack.empty();
}

const std::string &package_current_import_base() {
    return import_base;
}

void package_set_import_base(const std::string &dir) {
    import_base = dir.empty() ? std::string() : normalize_dir(dir);
}

value_t *package_import(const char *dotted_path, const char *base_dir,
                        std::string *package_out, std::string &error) {
    return package_import_impl(dotted_path, base_dir, package_out, error);
}

bool package_import_cache_key(const char *dotted_path, const char *base_dir,
                              std::string &key, std::string &error) {
    (void)base_dir;
    if (dotted_path && dotted_path[0] == '\x02') {
        const std::string path = dotted_path + 1;
        const std::string project_root = path_to_utf8(ensure_project_root());
        std::string module;
        std::string version;
        std::string subpath;
        if (!find_external_require(project_root, path, module, version,
                                   subpath, error) ||
            !ski::modfile::verify_cached_module(project_root, module, version,
                                                  error))
            return false;
        const fs::path root =
            path_from_utf8(ski::modfile::cache_path(module, version));
        if (subpath.empty()) {
            key = package_cache_key(canonical_file(root));
            return true;
        }
        const std::string module_name =
        ski::modfile::module_name_from_path(module);
        std::string dotted;
        resolved_package resolved;
        if (!resolve_external_subpackage(module_name, root, subpath, dotted,
                                         resolved, error))
            return false;
        key = resolved.key;
        return true;
    }
    import_spec spec;
    if (!parse_import_spec(dotted_path, spec, error))
        return false;
    if (is_reserved_main_package(spec.dotted)) {
        error = "package name \"main\" is reserved for the entry script";
        return false;
    }
    if ((spec.kind == IMPORT_ABSOLUTE || spec.kind == IMPORT_PROJECT) &&
        spec.dotted != "std") {
        fs::path module_root;
        std::string module_name;
        std::string module_error;
        bool module_found = false;
        if (spec.kind == IMPORT_PROJECT) {
            module_found = find_module_root_at(
                ensure_project_root(), spec.dotted, module_root, module_name,
                module_error);
        } else {
            module_found = find_module_root(spec.dotted, module_root,
                                             module_name, module_error);
        }
        if (module_found) {
            std::vector<std::string> parts = split_dotted(spec.dotted);
            if (parts.size() == 1) {
                key = canonical_file(module_root);
                return true;
            }
            if (parts.size() == 2) {
                resolved_package target;
                std::string package_path;
                if (!resolve_module_public_package(
                        module_name, parts[1], module_root, target,
                        package_path, error))
                    return false;
                key = target.key;
                return true;
            }
            error = "module member is not exported: " + spec.dotted;
            return false;
        }
    }
    if (spec.kind == IMPORT_ABSOLUTE && spec.dotted == "std") {
        key = "builtin:std";
        return true;
    }
    if (spec.kind == IMPORT_ABSOLUTE) {
        if (find_embedded_source(spec.dotted)) {
            if (ski::module_registered(spec.dotted)) {
                error = "ambiguous import: " + spec.dotted +
                        " is both a package and a native module";
                return false;
            }
            key = "builtin:" + spec.dotted;
            return true;
        }
    }

    resolved_package resolved;
    if (spec.kind == IMPORT_ABSOLUTE) {
        std::string resolve_error;
        if (!resolve_package_at(main_directory, spec.dotted, resolved,
                                resolve_error)) {
            if (ski::module_registered(spec.dotted)) {
                error = "native module imports cannot be transferred";
                return false;
            }
            if (is_std_submodule(spec.dotted)) {
                error = "std submodule imports cannot be transferred";
                return false;
            }
            error = resolve_error;
            return false;
        }
        if (ski::module_registered(spec.dotted)) {
            error = "ambiguous import: " + spec.dotted +
                    " is both a package and a native module";
            return false;
        }
    } else {
        fs::path base;
        if (spec.kind == IMPORT_PROJECT) {
            base = ensure_project_root();
        } else {
            std::string lexical_base =
                (base_dir && *base_dir) ? base_dir : import_base;
            if (lexical_base.empty()) {
                error = "no base directory for relative import";
                return false;
            }
            base = path_from_utf8(lexical_base);
            for (int i = 0; i < spec.up_levels; ++i) {
                fs::path parent = base.parent_path();
                if (parent.empty() || parent == base) {
                    error = "relative import escapes filesystem root";
                    return false;
                }
                base = parent;
            }
            if (!relative_import_allowed(base, error))
                return false;
        }
        if (base.empty()) {
            error = "no project root for import";
            return false;
        }
        if (!resolve_package_at(base, spec.dotted, resolved, error))
            return false;
    }
    key = resolved.key;
    return true;
}

void package_seed_import(const std::string &key, value_t *namespace_value) {
    std::string hidden = package_cache_key(key);
    save_global_symbol(hidden.c_str(), namespace_value);
}

void package_seed_import_path(const char *dotted_path, const char *base_dir,
                              value_t *namespace_value) {
    if (!dotted_path) {
        freeval(namespace_value);
        return;
    }
    std::string base = base_dir ? base_dir : "";
    for (seeded_import_entry &entry : seeded_import_registry()) {
        if (entry.path == dotted_path && entry.base == base) {
            freeval(entry.namespace_value);
            entry.namespace_value = namespace_value;
            return;
        }
    }
    seeded_import_entry entry;
    entry.path = dotted_path;
    entry.base = std::move(base);
    entry.namespace_value = namespace_value;
    seeded_import_registry().push_back(std::move(entry));
}

void package_clear_import_seeds() {
    for (seeded_import_entry &entry : seeded_import_registry())
        freeval(entry.namespace_value);
    seeded_import_registry().clear();
}

value_t *package_build_namespace(scope_t *scope, std::string &error) {
    if (!scope) {
        error = "missing package scope";
        return NULL;
    }

    struct dict_value_t *dict = newdictval();
    dict->payload->is_namespace = true;
    for (struct symbol *sym : scope->syms.small) {
        if (!sym || !sym->exported || !sym->val)
            continue;
        dict->payload->items.push_back(
            std::make_pair(newstrval(sym->name), dupval(sym->val)));
    }
    return (value_t *)dict;
}

bool package_publish(const char *name, value_t *namespace_value,
                     std::string &error) {
    if (!name || !namespace_value) {
        error = "invalid package namespace";
        return false;
    }

    if (!load_stack.empty()) {
        package_load_context &context = load_stack.back();
        if (std::strcmp(name, "main") == 0) {
            error = "package name \"main\" is reserved for the entry script";
            return false;
        }
        if (context.expected_name != name) {
            error = "package name \"" + std::string(name) +
                    "\" must match folder \"" + context.expected_name + "\"";
            return false;
        }
        if (context.result) {
            error = "multiple package declarations for " + std::string(name);
            return false;
        }
        context.result = namespace_value;
        return true;
    }

    if (!main_source_path.empty() && std::strcmp(name, "main") != 0) {
        error = "entry package must be \"main\"; got \"" +
                std::string(name) + "\"";
        return false;
    }

    if (isrepeated(name)) {
        error = "package name already exists: " + std::string(name);
        return false;
    }

    struct symbol *sym = newsym(name);
    sym->val = namespace_value;
    savesym(sym);
    return true;
}

const char *package_embedded_source(const std::string &dotted) {
    return find_embedded_source(dotted);
}

value_t *package_dict_lookup_string(const struct dict_value_t *dict,
                                    const std::string &key) {
    return dict_lookup_string(dict, key);
}

std::string package_builtin_std_key() {
    return package_cache_key("builtin:std");
}

bool package_parse_source_for_std(
    const std::string &source_text, const std::string &source_name,
    const std::string &expected_name, const std::string &package_name,
    value_t *&result, std::string &error) {
    return parse_package_source(source_text, source_name, expected_name,
                                package_name, "", import_base, result, error,
                                false);
}
