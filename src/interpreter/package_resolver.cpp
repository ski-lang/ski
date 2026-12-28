#include "package_internal.h"

#include "diagnostics.h"
#include "image_store.h"
#include "unicode_ident.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace ski {
namespace package_internal {

bool is_identifier(const std::string &name) {
    return unicode_ident::is_identifier(name);
}

bool is_reserved_main_package(const std::string &dotted) {
    return dotted == "main" ||
           (dotted.size() > 5 && dotted.starts_with("main."));
}

std::vector<std::string> split_dotted(const std::string &path) {
    std::vector<std::string> parts;
    size_t start = 0;
    for (;;) {
        size_t dot = path.find('.', start);
        if (dot == std::string::npos) {
            parts.push_back(path.substr(start));
            break;
        }
        parts.push_back(path.substr(start, dot - start));
        start = dot + 1;
    }
    return parts;
}

bool validate_package_parts(const std::string &dotted,
                            std::vector<std::string> &parts,
                            std::string &error) {
    parts = split_dotted(dotted);
    for (const std::string &part : parts) {
        if (!is_identifier(part)) {
            error = "invalid package path";
            return false;
        }
    }
    return true;
}

bool resolve_package_file(const fs::path &parent, const std::string &last,
                          resolved_package &resolved) {
    std::error_code ec;
    if (!fs::is_directory(parent, ec))
        return false;
    fs::path file = parent / path_from_utf8(last + ".ski");
    if (ski::bc::store::image_active()) {
        if (const ski::bc::store::image_module *module =
                ski::bc::store::find_image_module_by_source_file(
                    path_to_utf8(file))) {
            resolved.directory = parent;
            resolved.file = fs::path();
            resolved.key = "image:" + module->path;
            resolved.package = module->path;
            resolved.module =
                ski::bc::store::image_enclosing_module(module->path);
            return true;
        }
    }
    if (ski::bc::store::image_hermetic() &&
        ski::bc::store::image_module_prefix(path_to_utf8(parent)).empty())
        return false;
    if (!fs::is_regular_file(file, ec))
        return false;
    resolved.directory = parent;
    resolved.file = file;
    resolved.key = canonical_file(file);
    return true;
}

bool resolve_package_at(const fs::path &base, const std::string &dotted,
                        resolved_package &resolved, std::string &error) {
    std::vector<std::string> parts;
    if (!validate_package_parts(dotted, parts, error))
        return false;

    /* A running application image provides modules without a source tree. */
    if (ski::bc::store::image_active()) {
        std::string qualified = dotted;
        const std::string prefix =
            ski::bc::store::image_module_prefix(path_to_utf8(base));
        if (!prefix.empty())
            qualified = prefix + "." + dotted;
        const auto *image_module =
            ski::bc::store::find_image_module(qualified);
        if (image_module) {
            resolved.key = "image:" + qualified;
            resolved.package = qualified;
            resolved.module =
                ski::bc::store::image_enclosing_module(qualified);
            if (!image_module->payload.empty()) {
                resolved.directory = fs::path();
                resolved.file = fs::path();
                return true;
            }
            if (const std::string *path =
                    ski::bc::store::image_source_path(qualified)) {
                resolved.file = path_from_utf8(*path);
                resolved.directory = resolved.file.parent_path();
                return true;
            }
        }
        if (ski::bc::store::image_hermetic() &&
            dotted.rfind("std.", 0) != 0 && dotted != "std") {
            error = "package " + dotted +
                    " is not in the application image";
            return false;
        }
    }

    fs::path parent = base;
    for (size_t i = 0; i + 1 < parts.size(); ++i)
        parent /= path_from_utf8(parts[i]);

    if (resolve_package_file(parent, parts.back(), resolved))
        return true;

    error = "package not found";
    error += "\n  searched: ";
    error += path_to_utf8(parent / path_from_utf8(parts.back() + ".ski"));
    return false;
}

bool path_relative_dotted(const fs::path &root, const fs::path &file,
                          std::string &dotted) {
    std::error_code ec;
    fs::path canonical_root = fs::weakly_canonical(root, ec);
    if (ec)
        canonical_root = root.lexically_normal();
    ec.clear();
    fs::path canonical_path = fs::weakly_canonical(file, ec);
    if (ec)
        canonical_path = file.lexically_normal();
    fs::path relative = canonical_path.lexically_relative(canonical_root);
    if (relative.empty())
        return false;
    auto first = relative.begin();
    if (first != relative.end() && *first == "..")
        return false;
    relative.replace_extension();
    dotted.clear();
    for (const fs::path &part : relative) {
        const std::string text = path_to_utf8(part);
        if (text.empty() || text == "." || text == ".." ||
            !is_identifier(text))
            return false;
        if (!dotted.empty())
            dotted += ".";
        dotted += text;
    }
    return !dotted.empty();
}

bool find_enclosing_module(const fs::path &file, fs::path &root,
                           std::string &module_name, bool &found,
                           std::string &error) {
    found = false;
    fs::path directory = file.parent_path();
    if (directory.empty())
        return true;
    for (;;) {
        if (has_module_manifest(directory)) {
            const module_manifest *manifest =
                load_module_manifest(directory, error);
            if (!manifest)
                return false;
            root = directory;
            module_name = manifest->name;
            found = true;
            return true;
        }
        fs::path parent = directory.parent_path();
        if (parent.empty() || parent == directory)
            break;
        directory = parent;
    }
    return true;
}

bool path_within_root(const fs::path &root, const fs::path &path) {
    std::error_code ec;
    fs::path canonical_root = fs::weakly_canonical(root, ec);
    if (ec)
        canonical_root = root.lexically_normal();
    ec.clear();
    fs::path canonical_path = fs::weakly_canonical(path, ec);
    if (ec)
        canonical_path = path.lexically_normal();
    fs::path relative = canonical_path.lexically_relative(canonical_root);
    if (relative.empty())
        return false;
    auto first = relative.begin();
    return first == relative.end() || *first != "..";
}

bool relative_import_allowed(const fs::path &base, std::string &error) {
    const std::string &source = diag_current_source_name();
    if (source.empty())
        return true;
    /* Application images already validated their module boundaries when they
     * were built.  Runtime resolution is confined to the image, so avoid
     * walking the build-time source tree on every relative import. */
    if (ski::bc::store::image_active() && ski::bc::store::image_hermetic())
        return true;
    fs::path module_root;
    std::string module_name;
    bool found = false;
    if (!find_enclosing_module(path_from_utf8(source), module_root,
                               module_name, found, error))
        return false;
    if (!found)
        return true;
    if (!path_within_root(module_root, base)) {
        error = "relative import escapes module root";
        return false;
    }
    return true;
}

} // namespace package_internal
} // namespace ski
