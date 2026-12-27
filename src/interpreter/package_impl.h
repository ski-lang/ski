#ifndef SKI_PACKAGE_IMPL_H
#define SKI_PACKAGE_IMPL_H

#include "package.h"
#include "package_internal.h"
#include "valuetype.h"

#include <filesystem>
#include <string>
#include <unordered_set>
#include <vector>

namespace ski {
namespace package_impl {

namespace fs = std::filesystem;

using ski::package_internal::absolute_dir;
using ski::package_internal::canonical_file;
using ski::package_internal::find_enclosing_module;
using ski::package_internal::has_module_manifest;
using ski::package_internal::is_identifier;
using ski::package_internal::is_module_manifest_name;
using ski::package_internal::is_reserved_main_package;
using ski::package_internal::is_source_extension;
using ski::package_internal::load_module_manifest;
using ski::package_internal::module_export_spec;
using ski::package_internal::module_manifest;
using ski::package_internal::module_manifest_path;
using ski::package_internal::normalize_dir;
using ski::package_internal::path_from_utf8;
using ski::package_internal::path_relative_dotted;
using ski::package_internal::path_to_utf8;
using ski::package_internal::path_within_root;
using ski::package_internal::relative_import_allowed;
using ski::package_internal::resolve_package_at;
using ski::package_internal::resolve_package_file;
using ski::package_internal::resolved_package;
using ski::package_internal::split_dotted;
using ski::package_internal::validate_package_parts;

struct package_load_context {
    std::string expected_name;
    value_t *result;
};

enum import_kind {
    IMPORT_ABSOLUTE,
    IMPORT_RELATIVE,
    IMPORT_PROJECT
};

struct import_spec {
    import_kind kind;
    int up_levels;
    std::string dotted;
};

/* Thread-local loading state shared by the package implementation units. */
extern SKI_THREAD_LOCAL std::string main_source_path;
extern SKI_THREAD_LOCAL fs::path main_directory;
extern SKI_THREAD_LOCAL std::vector<std::string> search_roots;
extern SKI_THREAD_LOCAL std::string import_base;
extern SKI_THREAD_LOCAL fs::path project_root;
extern SKI_THREAD_LOCAL bool project_root_resolved;
extern SKI_THREAD_LOCAL std::vector<package_load_context> load_stack;
extern SKI_THREAD_LOCAL std::vector<std::string> loading_paths;
extern SKI_THREAD_LOCAL std::vector<std::string> include_stack;
extern SKI_THREAD_LOCAL std::unordered_set<std::string> include_once_paths;
extern SKI_THREAD_LOCAL std::vector<std::string> macro_loading_keys;

/* Shared helpers defined in package.cpp. */
const char *find_embedded_source(const std::string &dotted);
fs::path ensure_project_root();
std::string package_cache_key(const std::string &canonical_path);
bool is_loading(const std::string &key);
bool finalize_package_identity(resolved_package &resolved,
                               std::string &error);
bool parse_import_spec(const char *raw, import_spec &spec, std::string &error);
value_t *dict_lookup_string(const dict_value_t *dict,
                            const std::string &key);
value_t *import_resolved(const std::string &dotted,
                         resolved_package &resolved,
                         std::string *package_out, std::string &error);
value_t *import_package_exact(const std::string &dotted,
                              resolved_package &resolved,
                              std::string *package_out,
                              std::string &error);

/* Loader/evaluator helpers defined in package_eval.cpp. */
bool load_package_file(const resolved_package &resolved,
                       const std::string &expected_name, value_t *&result,
                       std::string &error);
bool load_child_packages(const std::string &dotted,
                         const fs::path &package_file,
                         value_t *namespace_value, std::string &error);
value_t *import_embedded_package(const std::string &dotted,
                                 const char *source, std::string &error);
bool parse_package_source(const std::string &source_text,
                          const std::string &source_name,
                          const std::string &expected_name,
                          const std::string &package_name,
                          const std::string &module_name,
                          const std::string &base_dir, value_t *&result,
                          std::string &error, bool check_types = true);
bool evaluate_include_source_impl(const char *path, std::string &error);
bool parse_worker_source_impl(const std::string &path, std::string &error);
bool parse_package_macros(const std::string &source_text,
                          const std::string &source_name,
                          const std::string &package_name,
                          const std::string &module_name,
                          const std::string &base_dir, const std::string &key,
                          std::string &error);
bool resolve_macro_export_source(const char *path, const char *base_dir,
                                 std::string &source, std::string &source_name,
                                 std::string &key, std::string &package_name,
                                 std::string &module_name, std::string &error);

/* Module/external import helpers defined in package_external.cpp. */
value_t *import_module_root(const std::string &module_name,
                            const fs::path &root, std::string &error);
value_t *import_module_public_package(const std::string &module_name,
                                      const std::string &alias,
                                      const fs::path &root,
                                      std::string *package_out,
                                      std::string &error);
bool resolve_module_public_package(const std::string &module_name,
                                   const std::string &alias,
                                   const fs::path &root,
                                   resolved_package &target,
                                   std::string &package_path,
                                   std::string &error);
bool find_external_require(const std::string &project_root,
                           const std::string &path, std::string &module,
                           std::string &version, std::string &subpath,
                           std::string &error);
bool resolve_external_subpackage(const std::string &module_name,
                                 const fs::path &root,
                                 const std::string &subpath,
                                 std::string &dotted,
                                 resolved_package &target,
                                 std::string &error);
std::vector<std::string> split_external_path(const std::string &path);
value_t *import_external_module(const std::string &path,
                                std::string *package_out,
                                std::string &error);

} // namespace package_impl
} // namespace ski

#endif
