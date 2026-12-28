#include "package_internal.h"

#include "image_store.h"
#include "source_encoding.h"

#include <cctype>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ski {
namespace package_internal {

namespace {

struct module_manifest_cache_entry {
    std::string key;
    bool loaded = false;
    bool ok = false;
    std::string error;
    module_manifest manifest;
};

std::vector<std::shared_ptr<module_manifest_cache_entry>> &
module_manifest_cache() {
    static SKI_THREAD_LOCAL std::vector<
        std::shared_ptr<module_manifest_cache_entry>> entries;
    return entries;
}

enum class manifest_token_kind {
    Ident,
    String,
    Dot,
    LBrace,
    RBrace,
    Semi,
    End
};

struct manifest_token {
    manifest_token_kind kind = manifest_token_kind::End;
    std::string text;
    int line = 1;
    int column = 1;
};

bool manifest_ident_start(unsigned char c) {
    return std::isalpha(c) || c == '_' || c >= 0x80;
}

bool manifest_ident_continue(unsigned char c) {
    return std::isalnum(c) || c == '_' || c >= 0x80;
}

std::vector<manifest_token> lex_module_manifest(const std::string &text,
                                                std::string &error) {
    std::vector<manifest_token> tokens;
    size_t i = 0;
    int line = 1;
    int column = 1;
    auto advance = [&](size_t count) {
        for (size_t n = 0; n < count; ++n) {
            if (i >= text.size())
                return;
            if (text[i] == '\n') {
                ++line;
                column = 1;
            } else {
                ++column;
            }
            ++i;
        }
    };
    while (i < text.size()) {
        unsigned char c = (unsigned char)text[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance(1);
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n')
                advance(1);
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            advance(2);
            while (i + 1 < text.size() &&
                   !(text[i] == '*' && text[i + 1] == '/'))
                advance(1);
            if (i + 1 >= text.size()) {
                error = "unterminated block comment";
                return tokens;
            }
            advance(2);
            continue;
        }
        manifest_token token;
        token.line = line;
        token.column = column;
        if (manifest_ident_start(c)) {
            size_t start = i;
            while (i < text.size() &&
                   manifest_ident_continue((unsigned char)text[i]))
                advance(1);
            token.kind = manifest_token_kind::Ident;
            token.text.assign(text, start, i - start);
            tokens.push_back(std::move(token));
            continue;
        }
        if (c == '"') {
            advance(1);
            std::string value;
            bool closed = false;
            while (i < text.size()) {
                unsigned char d = (unsigned char)text[i];
                if (d == '"') {
                    advance(1);
                    closed = true;
                    break;
                }
                if (d == '\\') {
                    advance(1);
                    if (i >= text.size())
                        break;
                    const char escaped = text[i];
                    advance(1);
                    if (escaped == 'n')
                        value += '\n';
                    else if (escaped == 't')
                        value += '\t';
                    else
                        value += escaped;
                    continue;
                }
                value += (char)d;
                advance(1);
            }
            if (!closed) {
                error = "unterminated string in module manifest";
                return tokens;
            }
            token.kind = manifest_token_kind::String;
            token.text = std::move(value);
            tokens.push_back(std::move(token));
            continue;
        }
        switch (c) {
            case '.': token.kind = manifest_token_kind::Dot; break;
            case '{': token.kind = manifest_token_kind::LBrace; break;
            case '}': token.kind = manifest_token_kind::RBrace; break;
            case ';': token.kind = manifest_token_kind::Semi; break;
            default: {
                error = "unexpected character in module manifest";
                return tokens;
            }
        }
        token.text.assign(1, (char)c);
        tokens.push_back(std::move(token));
        advance(1);
    }
    manifest_token end;
    end.kind = manifest_token_kind::End;
    end.line = line;
    end.column = column;
    tokens.push_back(std::move(end));
    return tokens;
}

bool parse_module_manifest(const fs::path &root,
                           const fs::path &manifest_path,
                           const std::string &text,
                           module_manifest &manifest,
                           std::string &error) {
    std::vector<manifest_token> tokens = lex_module_manifest(text, error);
    if (!error.empty())
        return false;
    size_t pos = 0;
    auto current = [&]() -> const manifest_token & { return tokens[pos]; };
    auto consume = [&]() { ++pos; };
    auto fail = [&](const std::string &message) {
        const manifest_token &token = current();
        error = message + " at " + std::to_string(token.line) + ":" +
                std::to_string(token.column);
        return false;
    };
    auto expect_ident = [&](const char *name) {
        if (current().kind != manifest_token_kind::Ident ||
            current().text != name)
            return fail(std::string("expected '") + name + "'");
        consume();
        return true;
    };
    auto expect = [&](manifest_token_kind kind, const char *name) {
        if (current().kind != kind)
            return fail(std::string("expected '") + name + "'");
        consume();
        return true;
    };

    auto parse_native_block = [&]() {
        consume(); /* native */
        if (!expect(manifest_token_kind::LBrace, "{"))
            return false;
        manifest.native.present = true;
        while (current().kind != manifest_token_kind::RBrace &&
               current().kind != manifest_token_kind::End) {
            if (current().kind != manifest_token_kind::Ident)
                return fail("expected native build directive");
            const std::string directive = current().text;
            consume();
            if (directive == "output") {
                if (current().kind != manifest_token_kind::String)
                    return fail("expected output name string");
                manifest.native.output = current().text;
                consume();
                if (!expect(manifest_token_kind::Semi, ";"))
                    return false;
                continue;
            }
            std::vector<std::string> *target = nullptr;
            if (directive == "sources")
                target = &manifest.native.sources;
            else if (directive == "includes")
                target = &manifest.native.includes;
            else if (directive == "defines")
                target = &manifest.native.defines;
            else if (directive == "libs")
                target = &manifest.native.libs;
            else
                return fail("unknown native build directive '" + directive +
                            "'");
            size_t count = 0;
            while (current().kind == manifest_token_kind::String) {
                target->push_back(current().text);
                consume();
                ++count;
            }
            if (count == 0)
                return fail("expected a string after '" + directive + "'");
            if (!expect(manifest_token_kind::Semi, ";"))
                return false;
        }
        return expect(manifest_token_kind::RBrace, "}");
    };

    manifest.root = root;
    manifest.source_path = path_to_utf8(manifest_path);
    if (!expect_ident("module"))
        return false;
    if (current().kind != manifest_token_kind::Ident)
        return fail("expected module name");
    manifest.name = current().text;
    consume();
    if (!expect(manifest_token_kind::LBrace, "{"))
        return false;

    std::unordered_set<std::string> aliases;
    while (current().kind != manifest_token_kind::RBrace &&
           current().kind != manifest_token_kind::End) {
        if (current().kind == manifest_token_kind::Ident &&
            current().text == "native") {
            if (!parse_native_block())
                return false;
            continue;
        }
        if (!expect_ident("export"))
            return false;
        module_export_spec spec;
        if (current().kind == manifest_token_kind::Ident &&
            current().text == "package") {
            spec.is_package = true;
            consume();
        }
        if (current().kind != manifest_token_kind::Ident)
            return fail("expected export path");
        std::vector<std::string> parts;
        parts.push_back(current().text);
        consume();
        while (current().kind == manifest_token_kind::Dot) {
            consume();
            if (current().kind != manifest_token_kind::Ident)
                return fail("expected name after '.'");
            parts.push_back(current().text);
            consume();
        }
        if (spec.is_package) {
            spec.alias = parts.back();
        } else {
            if (parts.size() < 2)
                return fail("symbol export must be <package>.<symbol>");
            spec.alias = parts.back();
        }
        spec.path = parts[0];
        for (size_t i = 1; i < parts.size(); ++i) {
            spec.path += '.';
            spec.path += parts[i];
        }
        if (current().kind == manifest_token_kind::Ident &&
            current().text == "as") {
            consume();
            if (current().kind != manifest_token_kind::Ident)
                return fail("expected alias after 'as'");
            spec.alias = current().text;
            consume();
        }
        if (!aliases.insert(spec.alias).second) {
            error = "duplicate module export alias '" + spec.alias + "'";
            return false;
        }
        if (!expect(manifest_token_kind::Semi, ";"))
            return false;
        manifest.exports.push_back(std::move(spec));
    }
    if (!expect(manifest_token_kind::RBrace, "}"))
        return false;
    if (current().kind != manifest_token_kind::End)
        return fail("unexpected token after module manifest");
    return true;
}

bool find_nested_module_manifest(const fs::path &root, fs::path &nested) {
    std::error_code ec;
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    fs::recursive_directory_iterator end;
    if (ec)
        return false;
    for (; it != end; it.increment(ec)) {
        if (ec)
            return false;
        if (!it->is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        if (is_module_manifest_name(it->path()) &&
            it->path().parent_path() != root) {
            nested = it->path();
            return true;
        }
    }
    return false;
}

} // namespace

const module_manifest *load_module_manifest(const fs::path &root,
                                            std::string &error) {
    const std::string key = normalize_dir(path_to_utf8(root));
    for (const std::shared_ptr<module_manifest_cache_entry> &entry :
         module_manifest_cache()) {
        if (entry->key == key) {
            if (!entry->ok)
                error = entry->error;
            return entry->ok ? &entry->manifest : nullptr;
        }
    }
    std::shared_ptr<module_manifest_cache_entry> entry =
        std::make_shared<module_manifest_cache_entry>();
    entry->key = key;
    entry->loaded = true;
    const fs::path path = module_manifest_path(root);
    std::string source;
    /* Application image manifests live in memory; their root paths are
     * virtual and never exist on disk. */
    const std::string *image_source = nullptr;
    if (ski::bc::store::image_active())
        image_source =
            ski::bc::store::image_manifest_source(path_to_utf8(root));
    if (image_source) {
        source = *image_source;
    } else if (!load_source_file(path_to_utf8(path), source_encoding_get(),
                                 source, entry->error)) {
        entry->error = "cannot load module manifest " + path_to_utf8(path) +
                       ": " + entry->error;
        module_manifest_cache().push_back(std::move(entry));
        error = module_manifest_cache().back()->error;
        return nullptr;
    }
    entry->ok = parse_module_manifest(root, path, source, entry->manifest,
                                      entry->error);
    if (entry->ok) {
        const std::string directory_name = path_to_utf8(root.filename());
        if (entry->manifest.name != directory_name) {
            entry->ok = false;
            entry->error = "module name '" + entry->manifest.name +
                           "' does not match directory '" + directory_name +
                           "'";
        }
    }
    if (entry->ok && !image_source) {
        std::error_code ec;
        const std::string &module_name = entry->manifest.name;
        fs::path root_package;
        if (module_name != "module") {
            fs::path candidate =
                root / path_from_utf8(module_name + ".ski");
            if (fs::is_regular_file(candidate, ec))
                root_package = candidate;
        }
        fs::path root_index;
        if (fs::is_regular_file(root / "index.ski", ec))
            root_index = root / "index.ski";
        if (!root_package.empty()) {
            entry->ok = false;
            entry->error = "module root cannot contain package file '" +
                           path_to_utf8(root_package.filename()) +
                           "'; move it into a package directory";
        } else if (!root_index.empty()) {
            entry->ok = false;
            entry->error = "module root cannot contain " +
                           path_to_utf8(root_index.filename()) +
                           "; move it into a package directory";
        }
    }
    if (entry->ok && !image_source) {
        fs::path nested;
        if (find_nested_module_manifest(root, nested)) {
            entry->ok = false;
            entry->error = "nested module manifest is not supported: " +
                           path_to_utf8(nested);
        }
    }
    if (!entry->ok)
        entry->error = entry->manifest.source_path + ": " + entry->error;
    const module_manifest *result = entry->ok ? &entry->manifest : nullptr;
    if (!entry->ok)
        error = entry->error;
    module_manifest_cache().push_back(std::move(entry));
    return result;
}

} // namespace package_internal
} // namespace ski
