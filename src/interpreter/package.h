#ifndef SKI_PACKAGE_H
#define SKI_PACKAGE_H

#include <string>
#include <vector>

struct value_t;
struct scope_t;
struct ast;

/* Prefix stored in an import AST node for quoted external module paths. */
#define SKI_EXTERNAL_IMPORT_PREFIX "\x02"

/* Optional `native { ... }` block of a module.ski manifest. */
struct module_native_spec {
    bool present = false;
    std::vector<std::string> sources;
    std::vector<std::string> includes;
    std::vector<std::string> defines;
    std::vector<std::string> libs;
    std::string output;
};

/* Read the native build declaration of an already downloaded module. */
bool load_cached_module_native(const std::string &path,
                               const std::string &version,
                               module_native_spec &out, std::string &error);

/* Configure package search roots before parsing the entry source. */
void package_configure(const std::string &source_path,
                       const std::vector<std::string> &cli_dirs);

/* Install the default root-scope `std` binding and seed its import cache.
 * Safe to call more than once in the same scope context. */
void package_install_default_std();

/* Add only native-backed public aliases from lib/std/modules.ski to an
 * already-built native std namespace.  Static tools use this without loading
 * script packages. */
bool package_install_std_native_aliases(struct value_t *root,
                                        std::string &error);

/* Add empty module entries for script modules so static tools can list
 * `std.<script-module>` without loading its source. */
bool package_install_std_script_placeholders(struct value_t *root,
                                             std::string &error);

/* Compile enabled embedded std script modules referenced by `source` so image
 * builds can pack lazily loaded `std.<module>` namespaces into the image and
 * provider. */
bool package_preload_std_script_modules(const std::string &source,
                                        std::string &error);

/* True while an imported package file is being parsed/evaluated. */
bool package_is_loading();

/* Directory used as the lexical base for . and .. imports in the file
 * currently being parsed. */
const std::string &package_current_import_base();

/* Set the lexical base used by relative imports during a nested script eval. */
void package_set_import_base(const std::string &dir);

/* Load a package path and return a new namespace value.  base_dir is the
 * lexical directory captured for relative imports. */
value_t *package_import(const char *dotted_path, const char *base_dir,
                        std::string *package_out, std::string &error);

/* Parse and evaluate a declaration-only include file in the current
 * package/module scope; package/module declarations and executable statements
 * are rejected. */
bool evaluate_include_source(const char *path, std::string &error);

/* Resolve an external import against ski.mod and, when cached, its manifest.
 * This never downloads or evaluates the module. */
bool package_validate_external_import(const char *path, std::string &error);

/* Parse a package's source in macro-only mode to populate the exported user
 * macro table.  No package code is evaluated.  `key_out` receives the stable
 * export key used for later macro imports. */
bool package_load_exported_macros(const char *path, const char *base_dir,
                                  std::string *key_out, std::string &error);

/* Resolve the package-cache key used by package_import for a transferable
 * import.  Returns false for native modules and std submodules, which do not
 * use the package cache. */
bool package_import_cache_key(const char *dotted_path, const char *base_dir,
                              std::string &key, std::string &error);

/* Seed a package-cache entry in the current scope.  Takes ownership of
 * `namespace_value`. */
void package_seed_import(const std::string &key, value_t *namespace_value);

/* Seed an import by its source-level path/base so child imports can skip
 * filesystem resolution.  Takes ownership of `namespace_value`. */
void package_seed_import_path(const char *dotted_path, const char *base_dir,
                              value_t *namespace_value);

/* Release thread-local seeded imports. */
void package_clear_import_seeds();

/* Parse a worker entry script in the current eval context.  Parser globals
 * are saved/restored so a worker can parse while the creating thread is
 * suspended inside its own parse/eval statement. */
bool parse_worker_source(const std::string &path, std::string &error);

/* Build a dictionary from exported symbols in `scope`. */
value_t *package_build_namespace(scope_t *scope, std::string &error);

/* Publish the namespace produced by a package block.  A file entry script's
 * package must be `main`; imported packages must match their folder name and
 * may not be named `main`.  stdin/REPL have no package identity and may use
 * any temporary package name. */
bool package_publish(const char *name, value_t *namespace_value,
                     std::string &error);

#endif
