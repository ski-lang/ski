#include "package.h"
#include "package_std.h"

#include "std_namespace.h"

#include "dict.h"
#include "diagnostics.h"
#include "package.h"
#include "parser_lock.h"
#include "scopestack.h"
#include "startup_profile.h"
#include "symbol.h"
#include "valuetype.h"

#include "std_modules_source.inc"

#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

extern FILE *yyin;

struct std_module_entry {
    std::string name;
    bool script = false;
};

bool std_feature_known(const std::string &name) {
    static const std::set<std::string> known = {
        "SKI_ENABLE_FFI", "SKI_ENABLE_DB", "SKI_ENABLE_TLS",
        "SKI_ENABLE_NET", "SKI_ENABLE_HTTP", "SKI_ENABLE_HTTP_SERVER",
        "SKI_ENABLE_WEBSOCKET", "SKI_ENABLE_THREADS",
        "SKI_ENABLE_PROCESS", "SKI_ENABLE_TENSOR", "SKI_ENABLE_CACHE",
        "SKI_ENABLE_KV"};
    return known.count(name) != 0;
}

bool std_feature_enabled(const std::string &name) {
    static const std::set<std::string> features = [] {
        std::set<std::string> enabled;
#ifdef SKI_ENABLE_FFI
        enabled.insert("SKI_ENABLE_FFI");
#endif
#ifdef SKI_ENABLE_DB
        enabled.insert("SKI_ENABLE_DB");
#endif
#ifdef SKI_ENABLE_TLS
        enabled.insert("SKI_ENABLE_TLS");
#endif
#ifdef SKI_ENABLE_NET
        enabled.insert("SKI_ENABLE_NET");
#endif
#ifdef SKI_ENABLE_HTTP
        enabled.insert("SKI_ENABLE_HTTP");
#endif
#ifdef SKI_ENABLE_HTTP_SERVER
        enabled.insert("SKI_ENABLE_HTTP_SERVER");
#endif
#ifdef SKI_ENABLE_WEBSOCKET
        enabled.insert("SKI_ENABLE_WEBSOCKET");
#endif
#ifdef SKI_ENABLE_THREADS
        enabled.insert("SKI_ENABLE_THREADS");
#endif
#ifdef SKI_ENABLE_PROCESS
        enabled.insert("SKI_ENABLE_PROCESS");
#endif
#ifdef SKI_ENABLE_TENSOR
        enabled.insert("SKI_ENABLE_TENSOR");
#endif
#ifdef SKI_ENABLE_CACHE
        enabled.insert("SKI_ENABLE_CACHE");
#endif
#ifdef SKI_ENABLE_KV
        enabled.insert("SKI_ENABLE_KV");
#endif
        return enabled;
    }();
    return features.count(name) != 0;
}

bool parse_std_modules(std::vector<std_module_entry> &entries,
                       std::string &error) {
    std::string text(kStdModulesSource);
    std::set<std::string> seen;
    std::size_t pos = 0;
    int line_number = 0;
    while (pos <= text.size()) {
        std::size_t end = text.find('\n', pos);
        std::string line = end == std::string::npos
                               ? text.substr(pos)
                               : text.substr(pos, end - pos);
        ++line_number;
        pos = end == std::string::npos ? text.size() + 1 : end + 1;

        std::size_t comment = line.find('#');
        if (comment != std::string::npos)
            line.resize(comment);
        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start < line.size()) {
            while (start < line.size() &&
                   std::isspace((unsigned char)line[start]))
                ++start;
            if (start >= line.size())
                break;
            std::size_t stop = start;
            while (stop < line.size() &&
                   !std::isspace((unsigned char)line[stop]))
                ++stop;
            parts.push_back(line.substr(start, stop - start));
            start = stop;
        }
        if (parts.empty())
            continue;
        for (std::string &part : parts) {
            if (!part.empty() && part.back() == ';')
                part.pop_back();
        }
        if (parts.size() < 4 || parts[0] != "module" || parts[2] != "=") {
            error = "invalid std module manifest entry at line " +
                    std::to_string(line_number);
            return false;
        }
        std_module_entry entry;
        entry.name = parts[1];
        if (!seen.insert(entry.name).second) {
            error = "duplicate std module '" + entry.name + "' at line " +
                    std::to_string(line_number);
            return false;
        }
        if (parts[3] == "native") {
            entry.script = false;
        } else if (parts[3] == "script") {
            entry.script = true;
        } else {
            error = "invalid std module kind '" + parts[3] + "' at line " +
                    std::to_string(line_number);
            return false;
        }
        if (parts.size() > 4) {
            if (parts.size() != 6 || parts[4] != "if") {
                error = "invalid std module condition at line " +
                        std::to_string(line_number);
                return false;
            }
            if (!std_feature_known(parts[5])) {
                error = "unknown std module condition '" + parts[5] +
                        "' at line " + std::to_string(line_number);
                return false;
            }
            if (!std_feature_enabled(parts[5]))
                continue;
        }
        entries.push_back(entry);
    }
    return true;
}

/* Point root `std.<name>` at the loaded script package namespace. */
void bind_std_member(const std::string &name, value_t *namespace_value) {
    if (name.empty() || !namespace_value)
        return;
    const std::string hidden = package_builtin_std_key();
    value_t *root = lookup_global_symbol(hidden.c_str());
    if (!root || root->type != T_dict)
        return;
    dict_value_t *dict = (dict_value_t *)root;
    for (auto &entry : dict->payload->items) {
        if (entry.first->type == T_string &&
            name == ((const string_value_t *)entry.first)->value) {
            freeval(entry.second);
            entry.second = dupval(namespace_value);
            dict_invalidate_index(dict);
            return;
        }
    }
    dict->payload->items.push_back(std::make_pair(
        newstrval(name.c_str()), dupval(namespace_value)));
    dict_invalidate_index(dict);
}

bool package_install_std_native_aliases_impl(value_t *root, std::string &error) {
    std::vector<std_module_entry> entries;
    if (!parse_std_modules(entries, error))
        return false;
    dict_value_t *dict = (dict_value_t *)root;
    for (const std_module_entry &entry : entries) {
        if (entry.script)
            continue;
        value_t *native = package_dict_lookup_string(dict, "_" + entry.name);
        if (!native) {
            error = "std module manifest references missing native std._" +
                    entry.name;
            return false;
        }
        if (!package_dict_lookup_string(dict, entry.name)) {
            value_t *public_module = dupval(native);
            if (public_module && public_module->type == T_dict)
                ((dict_value_t *)public_module)->payload->logical_package =
                    "std." + entry.name;
            dict->payload->items.push_back(std::make_pair(
                newstrval(entry.name.c_str()), public_module));
        }
    }
    return true;
}

std::vector<std::string> scan_script_exports(const char *source) {
    std::vector<std::string> names;
    if (!source)
        return names;
    const char *p = source;
    while (*p) {
        const char *end = p;
        while (*end && *end != '\n')
            ++end;
        const char *q = p;
        while (q < end && std::isspace((unsigned char)*q))
            ++q;
        if (q < end && *q != '#' && !(q + 1 < end && q[0] == '/' && q[1] == '/')) {
            const char *word = q;
            auto starts = [&](const char *text) {
                std::size_t len = std::strlen(text);
                return (std::size_t)(end - word) >= len &&
                       std::memcmp(word, text, len) == 0;
            };
            if (starts("export ")) {
                word += 7;
                while (word < end && std::isspace((unsigned char)*word))
                    ++word;
                if ((std::size_t)(end - word) > 7 &&
                    std::memcmp(word, "native ", 7) == 0) {
                    word += 7;
                    while (word < end && std::isspace((unsigned char)*word))
                        ++word;
                }
                static const char *const kinds[] = {
                    "func ", "let ", "const ", "struct ", "enum ", "proto ",
                    "macro "};
                for (const char *kind : kinds) {
                    std::size_t len = std::strlen(kind);
                    if ((std::size_t)(end - word) <= len ||
                        std::memcmp(word, kind, len) != 0)
                        continue;
                    word += len;
                    if (word + 2 < end && word[0] == 'r' && word[1] == '#')
                        word += 2;
                    if (word >= end ||
                        !(std::isalpha((unsigned char)*word) || *word == '_'))
                        break;
                    const char *name_end = word;
                    while (name_end < end &&
                           (std::isalnum((unsigned char)*name_end) ||
                            *name_end == '_'))
                        ++name_end;
                    names.emplace_back(word, name_end);
                    break;
                }
            }
        }
        p = *end ? end + 1 : end;
    }
    return names;
}

bool package_install_std_script_placeholders_impl(value_t *root,
                                          std::string &error) {
    std::vector<std_module_entry> entries;
    if (!parse_std_modules(entries, error))
        return false;
    dict_value_t *dict = (dict_value_t *)root;
    for (const std_module_entry &entry : entries) {
        if (!entry.script || package_dict_lookup_string(dict, entry.name))
            continue;
        dict_value_t *placeholder = newdictval();
        placeholder->payload->is_namespace = true;
        placeholder->payload->logical_package = "std." + entry.name;
        const char *source = package_embedded_source("std." + entry.name);
        for (const std::string &name : scan_script_exports(source)) {
            if (!package_dict_lookup_string(placeholder, name)) {
                dict_append_item(placeholder, newstrval(name.c_str()),
                                 newnull());
            }
        }
        dict->payload->items.push_back(std::make_pair(
            newstrval(entry.name.c_str()), (value_t *)placeholder));
    }
    return true;
}

bool install_std_public_modules(value_t *root, std::string &error) {
    std::vector<std_module_entry> entries;
    if (!parse_std_modules(entries, error))
        return false;
    dict_value_t *dict = (dict_value_t *)root;
    for (const std_module_entry &entry : entries) {
        if (entry.script) {
            if (!package_embedded_source("std." + entry.name)) {
                error = "std module manifest references missing script std." +
                        entry.name;
                return false;
            }
            continue;
        }
        value_t *native = package_dict_lookup_string(dict, "_" + entry.name);
        if (!native) {
            error = "std module manifest references missing native std._" +
                    entry.name;
            return false;
        }
        if (!package_dict_lookup_string(dict, entry.name)) {
            value_t *public_module = dupval(native);
            if (public_module && public_module->type == T_dict)
                ((dict_value_t *)public_module)->payload->logical_package =
                    "std." + entry.name;
            dict->payload->items.push_back(std::make_pair(
                newstrval(entry.name.c_str()), public_module));
        }
    }
    dict->payload->lazy_member = [](const std::string &name) -> value_t * {
        std::string dotted = "std." + name;
        if (!package_embedded_source(dotted))
            return NULL;
        std::string load_error;
        value_t *loaded = package_import(dotted.c_str(), nullptr, nullptr,
                                         load_error);
        if (!loaded) {
            diag_warning(("cannot load " + dotted + ": " + load_error).c_str());
        }
        return loaded;
    };
    return true;
}

bool package_preload_std_script_modules(const std::string &source,
                                        std::string &error) {
    std::vector<std_module_entry> entries;
    if (!parse_std_modules(entries, error))
        return false;
    auto referenced = [&](const std::string &name) {
        const std::string needle = "std." + name;
        enum class ScanState { Code, LineComment, BlockComment, String, Char };
        ScanState state = ScanState::Code;
        for (std::size_t i = 0; i < source.size();) {
            const char c = source[i];
            if (state == ScanState::Code) {
                if (c == '/' && i + 1 < source.size() &&
                    source[i + 1] == '/') {
                    state = ScanState::LineComment;
                    i += 2;
                    continue;
                }
                if (c == '/' && i + 1 < source.size() &&
                    source[i + 1] == '*') {
                    state = ScanState::BlockComment;
                    i += 2;
                    continue;
                }
                if (c == '"') {
                    state = ScanState::String;
                    ++i;
                    continue;
                }
                if (c == '\'') {
                    state = ScanState::Char;
                    ++i;
                    continue;
                }
                if (source.compare(i, needle.size(), needle) == 0) {
                    const std::size_t before = i;
                    const std::size_t after = i + needle.size();
                    const bool before_ok =
                        before == 0 ||
                        !(std::isalnum((unsigned char)source[before - 1]) ||
                          source[before - 1] == '_');
                    const bool after_ok =
                        after >= source.size() ||
                        !(std::isalnum((unsigned char)source[after]) ||
                          source[after] == '_');
                    if (before_ok && after_ok)
                        return true;
                    i = after;
                    continue;
                }
                ++i;
                continue;
            }
            if (state == ScanState::LineComment) {
                if (c == '\n')
                    state = ScanState::Code;
                ++i;
                continue;
            }
            if (state == ScanState::BlockComment) {
                if (c == '*' && i + 1 < source.size() &&
                    source[i + 1] == '/') {
                    state = ScanState::Code;
                    i += 2;
                } else {
                    ++i;
                }
                continue;
            }
            /* String or character literal. */
            if (c == '\\' && i + 1 < source.size()) {
                i += 2;
                continue;
            }
            if ((state == ScanState::String && c == '"') ||
                (state == ScanState::Char && c == '\'')) {
                state = ScanState::Code;
            }
            ++i;
        }
        return false;
    };
    for (const std_module_entry &entry : entries) {
        if (!entry.script || !referenced(entry.name))
            continue;
        const std::string dotted = "std." + entry.name;
        if (!package_embedded_source(dotted.c_str()))
            continue;
        std::string load_error;
        value_t *loaded =
            package_import(dotted.c_str(), nullptr, nullptr, load_error);
        if (!loaded) {
            error = "cannot preload " + dotted + ": " + load_error;
            return false;
        }
        freeval(loaded);
    }
    return true;
}

bool package_ensure_std_namespace(std::string &error) {
    std::string hidden = package_builtin_std_key();
    if (value_t *cached = lookup_global_symbol(hidden.c_str())) {
        if (cached && cached->type != T_null)
            return true;
    }
    value_t *namespace_value = NULL;
    {
        ski::startup_profile::span_scope namespace_span("std_namespace");
        namespace_value = ski::stdlib::build_namespace();
    }
    if (!namespace_value) {
        error = "cannot build the standard library namespace";
        return false;
    }
    save_global_symbol(hidden.c_str(), namespace_value);

    auto parse_adapter = [](const std::string &source,
                            const std::string &source_name,
                            const std::string &expected_name,
                            const std::string &package_name,
                            value_t *&result, std::string &parse_error) {
        return package_parse_source_for_std(
            source, source_name, expected_name, package_name, result,
            parse_error);
    };
    std::string adapter_error;
    {
        ski::startup_profile::span_scope adapter_span("std_adapters");
        if (!ski::stdlib::install_adapters(namespace_value, parse_adapter,
                                             adapter_error)) {
            error = "cannot load std container adapter: " + adapter_error;
            save_global_symbol(hidden.c_str(), newnull());
            return false;
        }
    }
    if (!install_std_public_modules(namespace_value, error)) {
        save_global_symbol(hidden.c_str(), newnull());
        return false;
    }
    return true;
}

void package_install_default_std_impl() {
    if (lookup_root_symbol("std"))
        return;
    /* The adapter parse below may be the first nested parse in the process.
     * Flex only defaults yyin to stdin on the first yylex() call, so pin it
     * here; the scanner checkpoint restore can then put the outer parse back
     * on stdin instead of leaving it at EOF.  `yyin` belongs to the generated
     * scanner's process-global state, so even the null check must hold the
     * parser mutex: another runtime thread may be resetting the scanner. */
#ifndef SKI_NO_SOURCE_FALLBACK
    {
        std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
        if (!yyin)
            yyin = stdin;
    }
#endif
    std::string error;
    if (!package_ensure_std_namespace(error))
        return;
    std::string hidden = package_builtin_std_key();
    value_t *base = lookup_global_symbol(hidden.c_str());
    if (!base || base->type == T_null)
        return;
    /* `base` is owned by the hidden global that package_seed_import replaces;
     * make every copy before the first call can free it. */
    value_t *root_copy = dupval(base);
    value_t *import_copy = dupval(base);
    value_t *path_copy = dupval(base);
    save_root_symbol("std", root_copy);
    package_seed_import("builtin:std", import_copy);
    package_seed_import_path("std", nullptr, path_copy);
}

