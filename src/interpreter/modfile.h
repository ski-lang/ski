#ifndef SKI_MODFILE_H
#define SKI_MODFILE_H

#include <string>
#include <vector>

namespace ski {
namespace modfile {

struct require_spec {
    std::string path;
    std::string version;
    bool indirect = false;
};

struct mod_file {
    std::string module;
    std::vector<require_spec> requirements;
};

struct sum_update {
    std::string path;
    std::string version;
    std::string hash;
};

/* Nearest ancestor containing ski.mod or .skiroot.
 * Returns an empty string when neither marker exists. */
std::string find_root(const std::string &start);
bool exists(const std::string &root);

/* A missing ski.mod is an empty file, not an error. */
bool load(const std::string &root, mod_file &out, std::string &error);
bool save(const std::string &root, const mod_file &mod, std::string &error);
bool upsert_require(const std::string &root, const std::string &path,
                    const std::string &version, bool indirect,
                    std::string &error);

bool add_sum(const std::string &root, const std::string &path,
             const std::string &version, const std::string &hash,
             std::string &error);
/* Apply all checksum updates and write ski.sum once. */
bool update_sums(const std::string &root,
                 const std::vector<sum_update> &updates, std::string &error);
bool find_sum(const std::string &root, const std::string &path,
              const std::string &version, std::string &hash,
              std::string &error);
/* Like find_sum, but a missing ski.sum or entry is reported via `found`
 * instead of an error. */
bool find_sum_entry(const std::string &root, const std::string &path,
                    const std::string &version, bool &found,
                    std::string &hash, std::string &error);
bool verify_cached_module(const std::string &root, const std::string &path,
                          const std::string &version, std::string &error);

bool is_valid_module_path(const std::string &path);
bool is_valid_version(const std::string &version);
bool is_valid_package_subpath(const std::string &subpath);

/* Semantic-version helpers shared by `ski get` and the module resolver. */
bool parse_semver(const std::string &version, std::vector<long long> &numbers,
                  bool &prerelease);
int compare_semver(const std::string &a, const std::string &b);
bool has_version_suffix(const std::string &path);
std::string module_name_from_path(const std::string &path);

std::string cache_dir();
std::string cache_path(const std::string &path, const std::string &version);
/* os-arch-compiler key used for native build directories and AOT artifacts. */
const char *native_platform_key();

/* Native build artifacts live beside the source cache, never inside it, so
 * `dirhash` and `ski.sum` still describe source only. */
std::string native_build_dir(const std::string &path,
                             const std::string &version);
std::string native_library_name(const std::string &output);

bool dirhash(const std::string &directory, std::string &hash,
             std::string &error);

}  // namespace modfile
}  // namespace ski

#endif
