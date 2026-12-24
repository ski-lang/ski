#include "package.h"
#include "package_impl.h"
#include "package_internal.h"

#include "ast.h"
#include "binding_registry.h"
#include "diagnostics.h"
#include "dict.h"
#include "eval.h"
#include "eval_context.h"
#include "file_lock.h"
#include "image_store.h"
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

#include <algorithm>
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

namespace ski {
namespace package_impl {

bool resolve_module_target(const fs::path &root,
                           const std::string &package_path,
                           resolved_package &resolved,
                           std::string &error) {
    return resolve_package_at(root, package_path, resolved, error);
}

value_t *import_module_root(const std::string &module_name,
                            const fs::path &root, std::string &error) {
    const std::string key = canonical_file(root);
    if (is_loading(key)) {
        error = "cyclic module import: " + module_name;
        return NULL;
    }
    const std::string hidden = package_cache_key(key);
    if (value_t *cached = lookup_global_symbol(hidden.c_str()))
        return dupval(cached);

    const module_manifest *manifest = load_module_manifest(root, error);
    if (!manifest)
        return NULL;
    if (manifest->name != module_name) {
        error = "module name '" + manifest->name +
                "' does not match import path '" + module_name + "'";
        return NULL;
    }

    loading_paths.push_back(key);
    struct dict_value_t *namespace_value = newdictval();
    namespace_value->payload->is_namespace = true;
    for (const module_export_spec &spec : manifest->exports) {
        std::string package_path = spec.path;
        std::string symbol;
        if (!spec.is_package) {
            size_t dot = package_path.rfind('.');
            if (dot == std::string::npos) {
                error = "invalid module export path: " + spec.path;
                freeval((value_t *)namespace_value);
                loading_paths.pop_back();
                return NULL;
            }
            symbol = package_path.substr(dot + 1);
            package_path.resize(dot);
        }

        resolved_package target;
        std::string target_error;
        if (!resolve_module_target(root, package_path, target, target_error)) {
            error = "module " + module_name + " export '" + spec.alias +
                    "': " + target_error;
            freeval((value_t *)namespace_value);
            loading_paths.pop_back();
            return NULL;
        }
        value_t *package_namespace = import_package_exact(
            module_name + "." + package_path, target, nullptr, target_error);
        if (!package_namespace) {
            error = "module " + module_name + " export '" + spec.alias +
                    "': " + target_error;
            freeval((value_t *)namespace_value);
            loading_paths.pop_back();
            return NULL;
        }

        if (spec.is_package) {
            if (dict_lookup_string(namespace_value, spec.alias)) {
                error = "duplicate module export alias '" + spec.alias + "'";
                freeval(package_namespace);
                freeval((value_t *)namespace_value);
                loading_paths.pop_back();
                return NULL;
            }
            namespace_value->payload->items.push_back(std::make_pair(
                newstrval(spec.alias.c_str()), package_namespace));
            continue;
        }

        value_t *exported = dict_lookup_string(
            (const dict_value_t *)package_namespace, symbol);
        if (!exported) {
            error = "module " + module_name + " export '" + spec.alias +
                    "': package '" + package_path + "' does not export '" +
                    symbol + "'";
            freeval(package_namespace);
            freeval((value_t *)namespace_value);
            loading_paths.pop_back();
            return NULL;
        }
        if (dict_lookup_string(namespace_value, spec.alias)) {
            error = "duplicate module export alias '" + spec.alias + "'";
            freeval(package_namespace);
            freeval((value_t *)namespace_value);
            loading_paths.pop_back();
            return NULL;
        }
        namespace_value->payload->items.push_back(std::make_pair(
            newstrval(spec.alias.c_str()), dupval(exported)));
        freeval(package_namespace);
    }
    loading_paths.pop_back();

    save_global_symbol(hidden.c_str(), (value_t *)namespace_value);
    return dupval((value_t *)namespace_value);
}

bool resolve_module_public_package(const std::string &module_name,
                                   const std::string &alias,
                                   const fs::path &root,
                                   resolved_package &target,
                                   std::string &package_path,
                                   std::string &error) {
    const module_manifest *manifest = load_module_manifest(root, error);
    if (!manifest)
        return false;
    for (const module_export_spec &spec : manifest->exports) {
        if (!spec.is_package || spec.alias != alias)
            continue;
        std::string target_error;
        if (!resolve_module_target(root, spec.path, target, target_error)) {
            error = "module " + module_name + " package '" + alias +
                    "': " + target_error;
            return false;
        }
        package_path = spec.path;
        return true;
    }
    error = "module " + module_name + " does not export package '" + alias +
            "'";
    return false;
}

value_t *import_module_public_package(const std::string &module_name,
                                      const std::string &alias,
                                      const fs::path &root,
                                      std::string *package_out,
                                      std::string &error) {
    resolved_package target;
    std::string package_path;
    if (!resolve_module_public_package(module_name, alias, root, target,
                                       package_path, error))
        return NULL;
    std::string target_error;
    value_t *result = import_package_exact(
        module_name + "." + package_path, target, package_out, target_error);
    if (!result)
        error = "module " + module_name + " package '" + alias +
                "': " + target_error;
    return result;
}

std::vector<std::string> split_external_path(const std::string &path) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        size_t slash = path.find('/', start);
        parts.push_back(path.substr(start, slash == std::string::npos
                                                ? std::string::npos
                                                : slash - start));
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return parts;
}

bool require_matches_import(const std::string &require_path,
                            const std::string &import_path) {
    if (import_path == require_path)
        return true;
    if (import_path.size() <= require_path.size() ||
        !import_path.starts_with(require_path) ||
        import_path[require_path.size()] != '/')
        return false;
    /* A /vN segment after a require path is part of a versioned module path,
     * not a package below that module. */
    std::size_t next_slash = import_path.find('/', require_path.size() + 1);
    std::string first = import_path.substr(
        require_path.size() + 1,
        next_slash == std::string::npos ? std::string::npos
                                        : next_slash - require_path.size() - 1);
    return !ski::modfile::has_version_suffix(first);
}

bool find_external_require(const std::string &project_root,
                           const std::string &path, std::string &module,
                           std::string &version, std::string &subpath,
                           std::string &error) {
    ski::modfile::mod_file mod;
    if (!ski::modfile::load(project_root, mod, error))
        return false;

    const ski::modfile::require_spec *best = NULL;
    for (const ski::modfile::require_spec &spec : mod.requirements) {
        if (require_matches_import(spec.path, path) &&
            (!best || spec.path.size() > best->path.size()))
            best = &spec;
    }
    if (!best) {
        std::vector<std::string> parts = split_external_path(path);
        std::string suggestion;
        const std::size_t count = std::min<std::size_t>(3, parts.size());
        for (std::size_t i = 0; i < count; ++i) {
            if (i)
                suggestion += "/";
            suggestion += parts[i];
        }
        error = "external module not required: " + path +
                "; run 'ski get " + suggestion + "'";
        return false;
    }

    module = best->path;
    version = best->version;
    subpath = path.size() == module.size()
                  ? std::string()
                  : path.substr(module.size() + 1);
    if (!ski::modfile::is_valid_package_subpath(subpath)) {
        error = "invalid external package path: " + path;
        return false;
    }
    return true;
}

bool resolve_external_subpackage(const std::string &module_name,
                                 const fs::path &root,
                                 const std::string &subpath,
                                 std::string &dotted,
                                 resolved_package &target,
                                 std::string &error) {
    std::vector<std::string> parts = split_external_path(subpath);
    if (parts.empty()) {
        error = "empty external package path";
        return false;
    }

    resolved_package ignored;
    std::string package_path;
    if (!resolve_module_public_package(module_name, parts[0], root, ignored,
                                       package_path, error))
        return false;

    dotted = package_path;
    for (std::size_t i = 1; i < parts.size(); ++i)
        dotted += "." + parts[i];
    std::string resolve_error;
    if (!resolve_module_target(root, dotted, target, resolve_error)) {
        error = "external package not found: " + subpath + "\n  " +
                resolve_error;
        return false;
    }
    return true;
}

value_t *import_external_module(const std::string &path,
                                std::string *package_out, std::string &error) {
    if (path.empty()) {
        error = "empty external import path";
        return NULL;
    }
    if (ski::bc::store::image_active()) {
        /* Map an external import path onto a package carried by the image.
         * Try every slash boundary because the module path itself may contain
         * several path segments and an optional /vN suffix. */
        std::vector<std::string> parts = split_external_path(path);
        for (std::size_t boundary = parts.size(); boundary > 0;
             --boundary) {
            std::string module_path;
            for (std::size_t i = 0; i < boundary; ++i) {
                if (!module_path.empty())
                    module_path += "/";
                module_path += parts[i];
            }
            const std::string module_name =
                ski::modfile::module_name_from_path(module_path);
            std::string dotted = module_name;
            for (std::size_t i = boundary; i < parts.size(); ++i)
                dotted += "." + parts[i];
            if (!ski::bc::store::find_image_module(dotted))
                continue;
            resolved_package resolved;
            resolved.key = "image:" + dotted;
            resolved.package = dotted;
            resolved.module = ski::bc::store::image_enclosing_module(dotted);
            return import_package_exact(dotted, resolved, package_out, error);
        }
    }
    const std::string project_root = path_to_utf8(ensure_project_root());
    std::string module;
    std::string version;
    std::string subpath;
    if (!find_external_require(project_root, path, module, version, subpath,
                               error))
        return NULL;

    /* Keep the cache alive while this process reads module files. */
    if (!acquire_runtime_cache_lock(error))
        return NULL;

    /* No implicit network access: the cache and checksum must already exist. */
    if (!ski::modfile::verify_cached_module(project_root, module, version,
                                              error))
        return NULL;

    const fs::path root = path_from_utf8(
        ski::modfile::cache_path(module, version));
    if (!has_module_manifest(root)) {
        error = "external module is missing module.ski: " + module;
        return NULL;
    }

    const std::string module_name =
        ski::modfile::module_name_from_path(module);
    if (subpath.empty())
        return import_module_root(module_name, root, error);

    std::string dotted;
    resolved_package resolved;
    if (!resolve_external_subpackage(module_name, root, subpath, dotted,
                                     resolved, error))
        return NULL;
    return import_package_exact(module_name + "." + dotted, resolved,
                                package_out, error);
}

} // namespace package_impl
} // namespace ski
