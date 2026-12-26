#include "embed_pack.h"

#include "aot_compile.h"
#include "aot_provider.h"
#include "embed_image.h"
#include "image_store.h"
#include "embed_tool.h"
#include "path.h"
#include "platform.h"
#include "bytecode_ir_store.h"
#include "sha256.h"
#include "ski_engine.h"

#include "ski_engine_header.inc"
#include "ski_license_text.inc"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

#ifndef SKI_BUILD_VERSION
#define SKI_BUILD_VERSION "0.1.0"
#endif
#ifndef SKI_BUILD_CXX
#define SKI_BUILD_CXX ""
#endif
#ifndef SKI_BUILD_TOOLCHAIN
#define SKI_BUILD_TOOLCHAIN ""
#endif

namespace {

std::string unique_suffix() {
    static std::atomic<std::uint64_t> counter{0};
    static const std::uint64_t seed = [] {
        std::random_device random;
        return (std::uint64_t)random() << 32 | (std::uint64_t)random();
    }();
    return std::to_string(seed) + "-" +
           std::to_string(counter.fetch_add(1)) + "-" +
           std::to_string(std::chrono::steady_clock::now()
                              .time_since_epoch()
                              .count());
}

std::string target_os() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "other";
#endif
}

std::string target_arch() {
#if defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    return "x86";
#else
    return "unknown";
#endif
}

std::string target_platform_tag() {
    return target_os() + "-" + target_arch();
}

std::string trim_copy(const std::string &text) {
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const std::size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string slash_path(const std::string &value) {
    std::string out = value;
    for (char &c : out) {
        if (c == '\\')
            c = '/';
    }
    return out;
}

std::string quote_arg(const std::string &value) {
    const std::string converted = slash_path(value);
    std::string quoted = "\"";
    for (char c : converted) {
        if (c == '"')
            quoted += "\\\"";
        else
            quoted += c;
    }
    quoted += "\"";
    return quoted;
}

bool run_capture(const std::string &command, std::string &output,
                 const std::vector<std::pair<std::string, std::string>> &env)
{
    int status = -1;
    if (!platform_run_command(command, env, output, status)) {
        output = "cannot start command: " + command;
        return false;
    }
    if (status != 0) {
        if (output.empty())
            output = "command failed with status " + std::to_string(status);
        return false;
    }
    return true;
}

std::string hex_sha256(const std::string &data) {
    return ski_hex_encode(ski_sha256_bytes(data));
}

std::string json_escape(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out += "\"";
    return out;
}

/* Minimal JSON reader for runtime-manifest.json (objects, arrays, strings,
 * integers, booleans and null; no floating-point fields are accepted). */
struct Json {
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    std::uint64_t number = 0;
    std::string string;
    std::vector<Json> array;
    std::map<std::string, Json> object;

    const Json *get(const std::string &key) const {
        if (type != Type::Object)
            return nullptr;
        auto it = object.find(key);
        return it == object.end() ? nullptr : &it->second;
    }
};

class JsonParser {
  public:
    explicit JsonParser(std::string_view input) : input_(input) {}

    bool parse(Json &out, std::string &error) {
        skip_space();
        if (!parse_value(out, error, 0))
            return false;
        skip_space();
        if (pos_ != input_.size()) {
            error = "trailing data in JSON";
            return false;
        }
        return true;
    }

  private:
    std::string_view input_;
    std::size_t pos_ = 0;

    void skip_space() {
        while (pos_ < input_.size()) {
            const char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
                ++pos_;
            else
                break;
        }
    }

    bool parse_value(Json &out, std::string &error, int depth) {
        if (depth > 64) {
            error = "JSON nesting is too deep";
            return false;
        }
        skip_space();
        if (pos_ >= input_.size()) {
            error = "unexpected end of JSON";
            return false;
        }
        const char c = input_[pos_];
        if (c == '{')
            return parse_object(out, error, depth);
        if (c == '[')
            return parse_array(out, error, depth);
        if (c == '"') {
            out.type = Json::Type::String;
            return parse_string(out.string, error);
        }
        if (c == 't') {
            if (input_.substr(pos_, 4) != "true") {
                error = "invalid JSON literal";
                return false;
            }
            pos_ += 4;
            out.type = Json::Type::Bool;
            out.boolean = true;
            return true;
        }
        if (c == 'f') {
            if (input_.substr(pos_, 5) != "false") {
                error = "invalid JSON literal";
                return false;
            }
            pos_ += 5;
            out.type = Json::Type::Bool;
            out.boolean = false;
            return true;
        }
        if (c == 'n') {
            if (input_.substr(pos_, 4) != "null") {
                error = "invalid JSON literal";
                return false;
            }
            pos_ += 4;
            out.type = Json::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return parse_number(out, error);
        error = "unexpected character in JSON";
        return false;
    }

    bool parse_object(Json &out, std::string &error, int depth) {
        out.type = Json::Type::Object;
        ++pos_;
        skip_space();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            skip_space();
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                error = "expected JSON object key";
                return false;
            }
            std::string key;
            if (!parse_string(key, error))
                return false;
            skip_space();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
                error = "expected ':' in JSON object";
                return false;
            }
            ++pos_;
            Json value;
            if (!parse_value(value, error, depth + 1))
                return false;
            out.object[key] = std::move(value);
            skip_space();
            if (pos_ >= input_.size()) {
                error = "unterminated JSON object";
                return false;
            }
            if (input_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (input_[pos_] != ',') {
                error = "expected ',' in JSON object";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_array(Json &out, std::string &error, int depth) {
        out.type = Json::Type::Array;
        ++pos_;
        skip_space();
        if (pos_ < input_.size() && input_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            Json value;
            if (!parse_value(value, error, depth + 1))
                return false;
            out.array.push_back(std::move(value));
            skip_space();
            if (pos_ >= input_.size()) {
                error = "unterminated JSON array";
                return false;
            }
            if (input_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (input_[pos_] != ',') {
                error = "expected ',' in JSON array";
                return false;
            }
            ++pos_;
        }
    }

    bool parse_string(std::string &out, std::string &error) {
        ++pos_;
        out.clear();
        while (pos_ < input_.size()) {
            const unsigned char c = static_cast<unsigned char>(input_[pos_++]);
            if (c == '"')
                return true;
            if (c < 0x20) {
                error = "control character in JSON string";
                return false;
            }
            if (c != '\\') {
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (pos_ >= input_.size()) {
                error = "unterminated JSON escape";
                return false;
            }
            const char esc = input_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (pos_ + 4 > input_.size()) {
                        error = "truncated JSON unicode escape";
                        return false;
                    }
                    unsigned value = 0;
                    for (int i = 0; i < 4; ++i) {
                        const char h = input_[pos_++];
                        value <<= 4;
                        if (h >= '0' && h <= '9')
                            value |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            value |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            value |= (unsigned)(h - 'A' + 10);
                        else {
                            error = "invalid JSON unicode escape";
                            return false;
                        }
                    }
                    if (value < 0x80) {
                        out.push_back(static_cast<char>(value));
                    } else if (value < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (value >> 6)));
                        out.push_back(static_cast<char>(0x80 | (value & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (value >> 12)));
                        out.push_back(static_cast<char>(
                            0x80 | ((value >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (value & 0x3F)));
                    }
                    break;
                }
                default:
                    error = "invalid JSON escape";
                    return false;
            }
        }
        error = "unterminated JSON string";
        return false;
    }

    bool parse_number(Json &out, std::string &error) {
        std::size_t start = pos_;
        if (input_[pos_] == '-')
            ++pos_;
        if (pos_ >= input_.size() || input_[pos_] < '0' ||
            input_[pos_] > '9') {
            error = "invalid JSON number";
            return false;
        }
        while (pos_ < input_.size() && input_[pos_] >= '0' &&
               input_[pos_] <= '9')
            ++pos_;
        const std::string digits(input_.substr(start, pos_ - start));
        if (digits.empty() || digits[0] == '-' || digits.size() > 18) {
            error = "invalid JSON integer";
            return false;
        }
        std::uint64_t value = 0;
        for (char c : digits) {
            value = value * 10 + (std::uint64_t)(c - '0');
        }
        out.type = Json::Type::Number;
        out.number = value;
        return true;
    }
};

bool get_string(const Json *object, const char *key, std::string &out,
                std::string &error) {
    const Json *value = object ? object->get(key) : nullptr;
    if (!value || value->type != Json::Type::String) {
        error = std::string("runtime manifest field is not a string: ") + key;
        return false;
    }
    out = value->string;
    return true;
}

bool get_uint(const Json *object, const char *key, std::uint64_t &out,
              std::string &error) {
    const Json *value = object ? object->get(key) : nullptr;
    if (!value || value->type != Json::Type::Number) {
        error = std::string("runtime manifest field is not an integer: ") + key;
        return false;
    }
    out = value->number;
    return true;
}

bool get_string_array(const Json *object, const char *key,
                      std::vector<std::string> &out, std::string &error) {
    const Json *value = object ? object->get(key) : nullptr;
    if (!value || value->type != Json::Type::Array) {
        error = std::string("runtime manifest field is not an array: ") + key;
        return false;
    }
    out.clear();
    out.reserve(value->array.size());
    for (const Json &item : value->array) {
        if (item.type != Json::Type::String) {
            error = std::string("runtime manifest array has non-string: ") +
                    key;
            return false;
        }
        out.push_back(item.string);
    }
    return true;
}

struct runtime_payload {
    fs::path dir;
    std::string runtime_version;
    std::uint64_t runtime_abi_hash = 0;
    std::uint64_t bytecode_ir_codec_version = 0;
    std::uint64_t std_fingerprint = 0;
    std::uint64_t helper_table_version = 0;
    std::uint64_t entry_table_version = 0;
    std::uint64_t aot_manifest_version = 0;
    std::string profile;
    std::string os;
    std::string arch;
    std::string platform_tag;
    std::string toolchain;
    std::uint64_t engine_api_version = 0;
    std::map<std::string, std::string> private_files;
    std::vector<std::string> dependencies;
    std::vector<std::string> link_bytecode;
    std::vector<std::string> link_native;
};

bool valid_private_name(const std::string &name) {
    if (name.empty() || name == "." || name == "..")
        return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '\0')
            return false;
    }
    return true;
}

bool load_runtime_payload(const fs::path &dir, const std::string &profile_name,
                          runtime_payload &out, std::string &error) {
    out = runtime_payload{};
    out.dir = dir;
    std::string manifest_bytes;
    if (!platform_read_file(
            (dir / "runtime-manifest.json").string(), manifest_bytes, error)) {
        error = "cannot read runtime-manifest.json: " + error;
        return false;
    }
    Json root;
    JsonParser parser(manifest_bytes);
    if (!parser.parse(root, error) || root.type != Json::Type::Object) {
        error = "runtime-manifest.json is invalid: " + error;
        return false;
    }
    std::uint64_t format_version = 0;
    if (!get_uint(&root, "format_version", format_version, error) ||
        format_version != 1) {
        error = "unsupported runtime payload format_version";
        return false;
    }
    if (!get_string(&root, "runtime_version", out.runtime_version, error) ||
        !get_uint(&root, "runtime_abi_hash", out.runtime_abi_hash, error) ||
        !get_uint(&root, "bytecode_ir_codec_version", out.bytecode_ir_codec_version,
                  error) ||
        !get_uint(&root, "std_fingerprint", out.std_fingerprint, error) ||
        !get_uint(&root, "helper_table_version", out.helper_table_version,
                  error) ||
        !get_uint(&root, "entry_table_version", out.entry_table_version,
                  error) ||
        !get_uint(&root, "aot_manifest_version", out.aot_manifest_version,
                  error) ||
        !get_string(&root, "profile", out.profile, error) ||
        !get_uint(&root, "engine_api_version", out.engine_api_version,
                  error))
        return false;

    const Json *target = root.get("target");
    if (!target || target->type != Json::Type::Object) {
        error = "runtime manifest target is missing";
        return false;
    }
    if (!get_string(target, "os", out.os, error) ||
        !get_string(target, "arch", out.arch, error) ||
        !get_string(target, "platform_tag", out.platform_tag, error) ||
        !get_string(target, "toolchain", out.toolchain, error))
        return false;

    const Json *private_files = root.get("private_files");
    if (!private_files || private_files->type != Json::Type::Array) {
        error = "runtime manifest private_files is missing";
        return false;
    }
    for (const Json &item : private_files->array) {
        if (item.type != Json::Type::Object) {
            error = "runtime manifest private_files entry is not an object";
            return false;
        }
        std::string name;
        std::string hash;
        if (!get_string(&item, "name", name, error) ||
            !get_string(&item, "sha256", hash, error))
            return false;
        if (!valid_private_name(name)) {
            error = "runtime manifest has an invalid private file name: " +
                    name;
            return false;
        }
        if (out.private_files.count(name)) {
            error = "runtime manifest repeats private file: " + name;
            return false;
        }
        std::string data;
        std::string read_error;
        if (!platform_read_file((dir / name).string(), data, read_error)) {
            error = "missing private runtime file '" + name + "': " +
                    read_error;
            return false;
        }
        if (hex_sha256(data) != hash) {
            error = "checksum mismatch for private runtime file: " + name;
            return false;
        }
        out.private_files[name] = hash;
    }

    const Json *deps = root.get("dependencies");
    if (deps && deps->type != Json::Type::Array) {
        error = "runtime manifest dependencies is not an array";
        return false;
    }
    if (deps) {
        for (const Json &item : deps->array) {
            if (item.type != Json::Type::String) {
                error = "runtime manifest dependency entry is not a string";
                return false;
            }
            out.dependencies.push_back(item.string);
        }
    }

    const Json *link = root.get("link");
    if (!link || link->type != Json::Type::Object) {
        error = "runtime manifest link plan is missing";
        return false;
    }
    if (!get_string_array(link, "bytecode", out.link_bytecode, error) ||
        !get_string_array(link, "native", out.link_native, error))
        return false;
    for (const std::vector<std::string> *list :
         {&out.link_bytecode, &out.link_native}) {
        for (const std::string &token : *list) {
            if (token.rfind("private:", 0) == 0) {
                const std::string name = token.substr(8);
                if (!out.private_files.count(name)) {
                    error = "runtime link plan references unknown private file: " +
                            name;
                    return false;
                }
            } else if (token.empty()) {
                error = "runtime link plan has an empty argument";
                return false;
            }
        }
    }
    if (out.profile != profile_name) {
        error = "runtime payload profile is '" + out.profile +
                "', expected '" + profile_name + "'";
        return false;
    }
    return true;
}

void push_candidate(std::vector<fs::path> &candidates, const fs::path &path) {
    for (const fs::path &candidate : candidates) {
        if (candidate == path)
            return;
    }
    candidates.push_back(path);
}

bool find_runtime_payload(const std::string &explicit_runtime,
                          const std::string &profile_name,
                          const std::string &platform_tag, fs::path &out_dir,
                          std::string &error) {
    auto has_manifest = [](const fs::path &dir) -> bool {
        std::error_code ec;
        return fs::is_regular_file(dir / "runtime-manifest.json", ec);
    };
    if (!explicit_runtime.empty()) {
        fs::path path(explicit_runtime);
        std::error_code ec;
        if (fs::is_regular_file(path, ec) &&
            path.filename() == "runtime-manifest.json") {
            path = path.parent_path();
        }
        if (has_manifest(path)) {
            out_dir = path;
            return true;
        }
        fs::path nested =
            path / "private" / "embed" / platform_tag / profile_name;
        if (has_manifest(nested)) {
            out_dir = nested;
            return true;
        }
        nested = path / "lib" / "ski" / "private" / "embed" /
                 platform_tag / profile_name;
        if (has_manifest(nested)) {
            out_dir = nested;
            return true;
        }
        nested = path / platform_tag / profile_name;
        if (has_manifest(nested)) {
            out_dir = nested;
            return true;
        }
        error = "runtime payload not found or missing runtime-manifest.json: " +
                explicit_runtime;
        return false;
    }

    std::vector<fs::path> candidates;
    const std::string executable = platform_executable_path();
    if (!executable.empty()) {
        const fs::path dir = fs::path(executable).parent_path();
        push_candidate(candidates,
                       dir / "embed-runtime" / platform_tag / profile_name);
        push_candidate(candidates,
                       dir / ".." / "lib" / "ski" / "private" / "embed" /
                           platform_tag / profile_name);
        push_candidate(candidates,
                       dir / ".." / "lib64" / "ski" / "private" / "embed" /
                           platform_tag / profile_name);
        push_candidate(candidates,
                       dir / "lib" / "ski" / "private" / "embed" /
                           platform_tag / profile_name);
    }
    std::string env_path;
    if (platform_get_env("SKI_EMBED_RUNTIME_PATH", env_path) &&
        !env_path.empty()) {
        const fs::path root(env_path);
        push_candidate(candidates, root);
        push_candidate(candidates,
                       root / "private" / "embed" / platform_tag /
                           profile_name);
        push_candidate(candidates,
                       root / "lib" / "ski" / "private" / "embed" /
                           platform_tag / profile_name);
        push_candidate(candidates, root / platform_tag / profile_name);
    }
    for (const fs::path &candidate : candidates) {
        if (has_manifest(candidate)) {
            out_dir = candidate;
            return true;
        }
    }
    error = "cannot find a matching embedded runtime payload for " +
            platform_tag + "/" + profile_name +
            " (use --runtime <embed-runtime-payload>)";
    return false;
}

void write_byte_array(std::string &out, const char *name,
                      const std::string &bytes) {
    out += "static const unsigned char ";
    out += name;
    out += "[] = {\n";
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i % 16 == 0)
            out += "    ";
        char buffer[8];
        std::snprintf(buffer, sizeof(buffer), "0x%02x",
                      (unsigned)(unsigned char)bytes[i]);
        out += buffer;
        if (i + 1 != bytes.size())
            out += ", ";
        if (i % 16 == 15)
            out += "\n";
    }
    if (!bytes.empty() && bytes.size() % 16 != 0)
        out += "\n";
    out += "};\n";
}

void write_code_id_array(
    std::string &out, const char *name,
    const std::vector<std::array<std::uint8_t, 16>> &ids) {
    out += "static const unsigned char ";
    out += name;
    out += "[" + std::to_string(ids.size()) + "][16] = {\n";
    for (const auto &id : ids) {
        out += "    {";
        for (std::size_t i = 0; i < id.size(); ++i) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "0x%02x",
                          (unsigned)id[i]);
            out += buffer;
            if (i + 1 != id.size())
                out += ", ";
        }
        out += "},\n";
    }
    out += "};\n";
}

std::string cpp_string_literal(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20 && c < 0x7f) {
                    out.push_back(static_cast<char>(c));
                } else {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\%03o", c);
                    out += buffer;
                }
                break;
        }
    }
    out += "\"";
    return out;
}

std::string generate_binding_source(const std::string &image_bytes,
                                    const ski::bc::store::embed_image &image,
                                    bool native_level,
                                    const ski::aot::native_compile_result *native) {
    std::string out;
    out += "/* Generated by ski embed pack. */\n";
    out += "#include <stddef.h>\n";
    out += "#include <stdint.h>\n\n";
    out += "extern \"C\" {\n";
    out += "typedef struct ski_engine_embedded_native_provider {\n";
    out += "    uint32_t version;\n";
    out += "    const void *entry_table;\n";
    out += "    const void *manifest;\n";
    out += "    const uint8_t (*entry_code_ids)[16];\n";
    out += "    size_t entry_code_count;\n";
    out += "    const uint8_t (*module_code_ids)[16];\n";
    out += "    size_t module_code_count;\n";
    out += "} ski_engine_embedded_native_provider;\n\n";
    out += "typedef struct ski_engine_embedded_image {\n";
    out += "    uint32_t version;\n";
    out += "    uint32_t level;\n";
    out += "    const uint8_t *data;\n";
    out += "    size_t size;\n";
    out += "    const char *default_entry;\n";
    out += "    const char *source_name;\n";
    out += "    const ski_engine_embedded_native_provider *native_provider;\n";
    out += "} ski_engine_embedded_image;\n\n";
    out += "void ski_embed_register_image(const ski_engine_embedded_image *image);\n";
    out += "}\n\n";
    if (native_level) {
        out += "extern \"C\" unsigned char ski_aot_entry_table;\n";
        out += "extern \"C\" unsigned char ski_aot_manifest;\n\n";
    }
    write_byte_array(out, "kEmbeddedImageBytes", image_bytes);
    out += "\n";
    if (native_level && native) {
        if (!native->entry_ids.empty())
            write_code_id_array(out, "kEntryCodeIds", native->entry_ids);
        if (!native->module_ids.empty())
            write_code_id_array(out, "kModuleCodeIds", native->module_ids);
        out += "\n";
        out += "static const ski_engine_embedded_native_provider kProvider = {\n";
        out += "    1u,\n";
        out += "    &ski_aot_entry_table,\n";
        out += "    &ski_aot_manifest,\n";
        if (native->entry_ids.empty())
            out += "    nullptr, 0,\n";
        else
            out += "    kEntryCodeIds, " +
                   std::to_string(native->entry_ids.size()) + "u,\n";
        if (native->module_ids.empty())
            out += "    nullptr, 0,\n";
        else
            out += "    kModuleCodeIds, " +
                   std::to_string(native->module_ids.size()) + "u,\n";
        out += "};\n\n";
    }
    const std::string entry_expr =
        image.entry_name.empty() ? "nullptr"
                                 : cpp_string_literal(image.entry_name);
    const std::string source_expr =
        image.source_name.empty() ? "nullptr"
                                  : cpp_string_literal(image.source_name);
    out += "static const ski_engine_embedded_image kEmbeddedImage = {\n";
    out += "    1u,\n";
    out += native_level ? "    1u,\n" : "    0u,\n";
    out += "    kEmbeddedImageBytes,\n";
    out += "    sizeof(kEmbeddedImageBytes),\n";
    out += "    " + entry_expr + ",\n";
    out += "    " + source_expr + ",\n";
    out += native_level ? "    &kProvider,\n" : "    nullptr,\n";
    out += "};\n\n";
    out += "namespace {\n";
    out += "struct SkiEmbeddedImageRegistrar {\n";
    out += "    SkiEmbeddedImageRegistrar() {\n";
    out += "        ski_embed_register_image(&kEmbeddedImage);\n";
    out += "    }\n";
    out += "};\n";
    out += "SkiEmbeddedImageRegistrar g_ski_embedded_image_registrar;\n";
    out += "} // namespace\n";
    return out;
}

std::string choose_compiler() {
    std::string value;
    if (platform_get_env("SKI_CXX", value) && !value.empty())
        return value;
    if (platform_get_env("CXX", value) && !value.empty())
        return value;
    if (SKI_BUILD_CXX[0] != '\0') {
        std::error_code ec;
        if (fs::is_regular_file(fs::path(SKI_BUILD_CXX), ec))
            return SKI_BUILD_CXX;
    }
    return "c++";
}

bool write_response_file(const fs::path &path,
                         const std::vector<std::string> &args,
                         std::string &error) {
    std::string text;
    for (const std::string &arg : args) {
        const std::string converted = slash_path(arg);
        text += '"';
        for (char c : converted) {
            if (c == '"')
                text += "\\\"";
            else
                text += c;
        }
        text += "\"\n";
    }
    return platform_write_file(path.string(), text, false, error);
}

[[maybe_unused]] bool is_system_library_name(const std::string &name) {
    static const char *const prefixes[] = {
        "libc.so", "libm.so", "libpthread.so", "libdl.so", "librt.so",
        "libresolv.so", "libutil.so", "libanl.so", "libnsl.so",
        "ld-linux", "linux-vdso", "libSystem", "libc++", "libobjc",
    };
    for (const char *prefix : prefixes) {
        if (name.rfind(prefix, 0) == 0)
            return true;
    }
    return false;
}

bool is_shared_library_name(const std::string &name) {
    return name.find(".so") != std::string::npos ||
           (name.size() >= 6 &&
            name.compare(name.size() - 6, 6, ".dylib") == 0) ||
           (name.size() >= 4 &&
            name.compare(name.size() - 4, 4, ".dll") == 0);
}

[[maybe_unused]] bool is_system_library_path(const std::string &path) {
#if defined(__APPLE__)
    return path.rfind("/usr/lib/", 0) == 0 ||
           path.rfind("/System/", 0) == 0;
#else
    (void)path;
    return false;
#endif
}

bool inspect_exports(const fs::path &library, std::string &error,
                     std::vector<std::string> &exports) {
    exports.clear();
#if defined(_WIN32)
    std::string output;
    if (!run_capture("objdump -p " + quote_arg(library.string()), output, {})) {
        error = "cannot inspect DLL exports: " + output;
        return false;
    }
    bool in_names = false;
    std::string line;
    std::istringstream stream(output);
    while (std::getline(stream, line)) {
        if (line.find("[Ordinal/Name Pointer] Table") != std::string::npos) {
            in_names = true;
            continue;
        }
        if (!in_names)
            continue;
        if (line.empty()) {
            if (!exports.empty())
                break;
            continue;
        }
        std::istringstream parts(line);
        std::string token;
        std::string last;
        while (parts >> token)
            last = token;
        if (last.empty() || last == "-----" || last[0] == '-')
            continue;
        if (last.find("Ordinal") != std::string::npos ||
            last.find("Name") != std::string::npos)
            continue;
        bool nameish = !last.empty();
        for (char c : last) {
            if (!(std::isalnum((unsigned char)c) || c == '_' || c == '@' ||
                  c == '?' || c == '$')) {
                nameish = false;
                break;
            }
        }
        if (!nameish)
            continue;
        exports.push_back(last);
    }
#elif defined(__APPLE__)
    std::string output;
    if (!run_capture("nm -gU " + quote_arg(library.string()), output, {})) {
        error = "cannot inspect library exports: " + output;
        return false;
    }
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        line = trim_copy(line);
        if (line.empty())
            continue;
        std::istringstream parts(line);
        std::string token;
        std::string symbol;
        while (parts >> token)
            symbol = token;
        if (symbol.empty())
            continue;
        if (symbol[0] == '_')
            symbol.erase(symbol.begin());
        exports.push_back(symbol);
    }
#else
    std::string output;
    if (!run_capture("nm -D --defined-only " +
                         quote_arg(library.string()),
                     output, {})) {
        error = "cannot inspect library exports: " + output;
        return false;
    }
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        line = trim_copy(line);
        if (line.empty())
            continue;
        std::istringstream parts(line);
        std::string address;
        std::string type;
        std::string symbol;
        if (!(parts >> address >> type >> symbol))
            continue;
        const std::size_t at = symbol.find('@');
        if (at != std::string::npos)
            symbol.resize(at);
        if (type == "A")
            continue;
        exports.push_back(symbol);
    }
#endif
    std::sort(exports.begin(), exports.end());
    exports.erase(std::unique(exports.begin(), exports.end()), exports.end());
    for (const std::string &symbol : exports) {
        if (symbol.rfind("ski_engine_", 0) != 0) {
            error = "final library exports non-API symbol: " + symbol;
            return false;
        }
    }
    for (const char *required :
         {"ski_engine_new", "ski_engine_free", "ski_engine_run_entry",
          "ski_engine_embed_info"}) {
        if (!std::binary_search(exports.begin(), exports.end(),
                                std::string(required))) {
            error = std::string("final library is missing export: ") +
                    required;
            return false;
        }
    }
    return true;
}

#if defined(_WIN32)
bool allowed_windows_system_dll(const std::string &raw_name) {
    std::string name = raw_name;
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    if (name.rfind("api-ms-win-", 0) == 0 ||
        name.rfind("ext-ms-win-", 0) == 0)
        return true;
    static const std::set<std::string> allowed = {
        "advapi32.dll", "bcrypt.dll", "bcryptprimitives.dll", "crypt32.dll",
        "cryptbase.dll", "dbghelp.dll", "iphlpapi.dll", "kernel32.dll",
        "kernelbase.dll", "ntdll.dll", "ole32.dll", "oleaut32.dll",
        "shell32.dll", "shlwapi.dll", "user32.dll", "userenv.dll",
        "ws2_32.dll", "wsock32.dll", "gdi32.dll", "comdlg32.dll",
        "winspool.drv", "synchronization.dll", "psapi.dll", "rpcrt4.dll",
        "secur32.dll", "setupapi.dll", "version.dll", "winmm.dll",
        "imm32.dll", "comctl32.dll", "uxtheme.dll", "dwmapi.dll",
        "netapi32.dll", "msvcrt.dll", "ucrtbase.dll",
    };
    return allowed.count(name) != 0;
}

bool inspect_windows_imports(const fs::path &library, std::string &error) {
    std::string output;
    if (!run_capture("objdump -p " + quote_arg(library.string()), output, {})) {
        error = "cannot inspect DLL imports: " + output;
        return false;
    }
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const std::size_t pos = line.find("DLL Name:");
        if (pos == std::string::npos)
            continue;
        std::string name = trim_copy(line.substr(pos + 9));
        if (name.empty())
            continue;
        if (!allowed_windows_system_dll(name)) {
            error = "Windows embedded runtime imports non-system DLL: " +
                    name;
            return false;
        }
    }
    return true;
}
#endif

struct linked_dependency {
    std::string name;
    std::string source_path;
};

struct dependency_result {
    std::vector<linked_dependency> deps;
    fs::path directory;
};

bool bundle_dependencies(const fs::path &library, const runtime_payload &payload,
                         const fs::path &work_dir, dependency_result &result,
                         std::string &error) {
    result = dependency_result{};
    result.directory = work_dir / "ski";
#if defined(_WIN32)
    (void)library;
    (void)payload;
    if (!inspect_windows_imports(library, error))
        return false;
    return true;
#elif defined(__APPLE__)
    std::error_code ec;
    fs::create_directories(result.directory, ec);
    if (ec) {
        error = "cannot create dependency directory: " + ec.message();
        return false;
    }
    auto run_tool = [&](const std::vector<std::string> &args) -> bool {
        std::string command;
        for (const std::string &arg : args) {
            if (!command.empty())
                command += ' ';
            command += quote_arg(arg);
        }
        int status = -1;
        return platform_run_command_status(command, {}, status) &&
               status == 0;
    };
    auto install_name = [&](const fs::path &current) -> std::string {
        std::string output;
        if (!run_capture("otool -D " + quote_arg(current.string()), output,
                         {}))
            return std::string();
        std::istringstream stream(output);
        std::string line;
        bool first = true;
        while (std::getline(stream, line)) {
            line = trim_copy(line);
            if (line.empty())
                continue;
            if (first) {
                first = false;
                continue;
            }
            return line;
        }
        return std::string();
    };
    auto resolve_dependency = [&](const std::string &dep,
                                  const fs::path &current) -> fs::path {
        if (dep.rfind("@loader_path/", 0) == 0) {
            return current.parent_path() /
                   fs::path(dep.substr(13)).filename();
        }
        const std::string name = fs::path(dep).filename().string();
        if (dep.rfind("@rpath/", 0) == 0 ||
            dep.rfind("@executable_path/", 0) == 0) {
            std::vector<fs::path> candidates;
            candidates.push_back(result.directory / name);
            candidates.push_back(payload.dir / name);
            candidates.push_back(fs::path("/opt/homebrew/lib") / name);
            candidates.push_back(fs::path("/usr/local/lib") / name);
            std::error_code dir_ec;
            const fs::path opt("/opt/homebrew/opt");
            if (fs::is_directory(opt, dir_ec)) {
                for (const fs::directory_entry &entry :
                     fs::directory_iterator(opt, dir_ec)) {
                    if (dir_ec)
                        break;
                    candidates.push_back(entry.path() / "lib" / name);
                }
            }
            for (const fs::path &candidate : candidates) {
                std::error_code probe_ec;
                if (fs::is_regular_file(candidate, probe_ec))
                    return candidate;
            }
            return fs::path();
        }
        if (fs::path(dep).is_absolute())
            return fs::path(dep);
        return fs::path();
    };

    std::vector<fs::path> queue{library};
    std::set<std::string> seen_files;
    std::size_t queue_index = 0;
    while (queue_index < queue.size()) {
        const fs::path current = queue[queue_index++];
        const std::string current_key = fs::absolute(current).string();
        if (!seen_files.insert(current_key).second)
            continue;
        std::string output;
        if (!run_capture("otool -L " + quote_arg(current.string()), output,
                         {})) {
            error = "cannot inspect dylib dependencies: " + output;
            return false;
        }
        const std::string self_name = install_name(current);
        std::istringstream stream(output);
        std::string line;
        bool first = true;
        while (std::getline(stream, line)) {
            line = trim_copy(line);
            if (first) {
                first = false;
                continue;
            }
            if (line.empty())
                continue;
            const std::size_t space = line.find(" (");
            std::string dep = trim_copy(
                space == std::string::npos ? line : line.substr(0, space));
            if (dep.empty() || dep == self_name)
                continue;
            const std::string name = fs::path(dep).filename().string();
            if (name.empty() || is_system_library_name(name) ||
                is_system_library_path(dep))
                continue;
            fs::path source = resolve_dependency(dep, current);
            std::error_code source_ec;
            if (source.empty() || !fs::is_regular_file(source, source_ec)) {
                error = "cannot resolve macOS dependency " + dep +
                        " referenced by " + current.string();
                return false;
            }
            const fs::path destination = result.directory / name;
            std::error_code copy_ec;
            if (!fs::is_regular_file(destination, copy_ec)) {
                fs::copy_file(source, destination,
                              fs::copy_options::overwrite_existing, copy_ec);
                if (copy_ec) {
                    error = "cannot copy dependency " + name + ": " +
                            copy_ec.message();
                    return false;
                }
                result.deps.push_back({name, source.string()});
                queue.push_back(destination);
            }
        }
    }
    /* Rewrite each original dependency edge to @rpath/<basename>.  Re-scan
     * the file list because transitive copies were queued above. */
    for (const fs::path &current : queue) {
        std::string output;
        if (!run_capture("otool -L " + quote_arg(current.string()), output,
                         {}))
            continue;
        const std::string self_name = install_name(current);
        std::istringstream stream(output);
        std::string line;
        bool first = true;
        while (std::getline(stream, line)) {
            line = trim_copy(line);
            if (first) {
                first = false;
                continue;
            }
            if (line.empty())
                continue;
            const std::size_t space = line.find(" (");
            const std::string dep = trim_copy(
                space == std::string::npos ? line : line.substr(0, space));
            if (dep.empty() || dep == self_name ||
                is_system_library_name(fs::path(dep).filename().string()) ||
                is_system_library_path(dep))
                continue;
            const std::string name = fs::path(dep).filename().string();
            const std::string replacement = "@rpath/" + name;
            if (dep != replacement &&
                !run_tool({"install_name_tool", "-change", dep, replacement,
                           current.string()})) {
                error = "cannot rewrite macOS dependency " + dep + " in " +
                        current.string();
                return false;
            }
        }
        if (fs::absolute(current) != fs::absolute(library)) {
            const std::string name = current.filename().string();
            run_tool({"install_name_tool", "-id", "@rpath/" + name,
                      current.string()});
            run_tool({"install_name_tool", "-add_rpath", "@loader_path",
                      current.string()});
        }
        if (!run_tool({"codesign", "--force", "--sign", "-",
                       current.string()})) {
            error = "cannot ad-hoc sign macOS library " + current.string();
            return false;
        }
    }
    return true;
#else
    std::string output;
    const std::vector<std::pair<std::string, std::string>> env = {
        {"LD_LIBRARY_PATH", slash_path(payload.dir.string())}};
    if (!run_capture("ldd " + quote_arg(library.string()), output, env)) {
        error = "cannot inspect shared library dependencies: " + output;
        return false;
    }
    std::istringstream stream(output);
    std::string line;
    while (std::getline(stream, line)) {
        const std::size_t arrow = line.find("=>");
        if (arrow == std::string::npos)
            continue;
        const std::string name = trim_copy(line.substr(0, arrow));
        const std::string rest = trim_copy(line.substr(arrow + 2));
        if (name.empty())
            continue;
        if (rest.rfind("not found", 0) == 0) {
            error = "missing shared library dependency: " + name;
            return false;
        }
        const std::size_t space = rest.find(" (");
        std::string path = space == std::string::npos ? rest
                                                      : rest.substr(0, space);
        path = trim_copy(path);
        if (path.empty() || is_system_library_name(name))
            continue;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            error = "resolved dependency file is missing: " + path;
            return false;
        }
        result.deps.push_back({name, path});
    }
    for (const linked_dependency &dep : result.deps) {
        std::error_code ec;
        fs::create_directories(result.directory, ec);
        if (ec) {
            error = "cannot create dependency directory: " + ec.message();
            return false;
        }
        fs::copy_file(dep.source_path, result.directory / dep.name,
                      fs::copy_options::overwrite_existing, ec);
        if (ec) {
            error = "cannot copy dependency " + dep.name + ": " +
                    ec.message();
            return false;
        }
    }
    return true;
#endif
}

struct output_info {
    std::string product;
    std::string tagged_name;
    std::string library_filename;
    fs::path parent_dir;
    fs::path single_file;
    fs::path directory;
};

bool compute_output(const std::string &output, output_info &out,
                    std::string &error) {
    fs::path requested(output);
    while (requested.filename().empty() && requested.has_parent_path())
        requested = requested.parent_path();
    const std::string requested_name = requested.filename().string();
    if (requested_name.empty() || requested_name == "." ||
        requested_name == "..") {
        error = "invalid output path: " + output;
        return false;
    }
    const std::string suffix = "-" + target_platform_tag();
    std::string base = requested_name;
    if (base.size() >= suffix.size() &&
        base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0)
        base.resize(base.size() - suffix.size());
    if (base.empty()) {
        error = "invalid output name: " + output;
        return false;
    }
    out = output_info{};
    out.product = base;
    out.tagged_name = base + suffix;
    out.parent_dir = requested.parent_path();
    if (out.parent_dir.empty())
        out.parent_dir = fs::path(".");
#if defined(_WIN32)
    out.library_filename = out.tagged_name + ".dll";
#elif defined(__APPLE__)
    out.library_filename = "lib" + out.tagged_name + ".dylib";
#else
    out.library_filename = "lib" + out.tagged_name + ".so";
#endif
    out.single_file = out.parent_dir / out.library_filename;
    out.directory = out.parent_dir / out.tagged_name;
    return true;
}

struct sdk_manifest_info {
    std::string package;
    std::string include_dir;
    std::string library;
    std::string import_library;
    std::string pkgconfig;
    std::string cmake_config;
    std::string cmake_version;
    std::string license;
};

struct sdk_paths {
    fs::path root;
    fs::path include_dir;
    fs::path header;
    fs::path library_dir;
    fs::path library;
    fs::path import_library;
    fs::path deps_dir;
    std::string deps_rel;
    fs::path pkgconfig;
    fs::path cmake_dir;
    fs::path cmake_config;
    fs::path cmake_version;
    fs::path license;
    sdk_manifest_info info;
};

bool valid_sdk_product_name(const std::string &name) {
    if (name.empty())
        return false;
    for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.' ||
              c == '+'))
            return false;
    }
    return true;
}

std::string rel_slash(const fs::path &path) {
    return slash_path(path.generic_string());
}

sdk_paths compute_sdk_paths(const output_info &out) {
    sdk_paths sdk;
    sdk.root = out.directory;
    sdk.include_dir = sdk.root / "include";
    sdk.header = sdk.include_dir / "ski" / "ski_engine.h";
#if defined(_WIN32)
    sdk.library_dir = sdk.root / "bin";
    sdk.library = sdk.library_dir / out.library_filename;
    sdk.import_library =
        sdk.root / "lib" / (out.tagged_name + ".dll.a");
    sdk.deps_dir = sdk.root / "bin";
    sdk.deps_rel = "bin";
#else
    sdk.library_dir = sdk.root / "lib";
    sdk.library = sdk.library_dir / out.library_filename;
    sdk.deps_dir = sdk.root / "lib" / "ski";
    sdk.deps_rel = "lib/ski";
#endif
    sdk.pkgconfig =
        sdk.root / "lib" / "pkgconfig" / (out.product + ".pc");
    sdk.cmake_dir = sdk.root / "lib" / "cmake" / out.product;
    sdk.cmake_config =
        sdk.cmake_dir / (out.product + "Config.cmake");
    sdk.cmake_version =
        sdk.cmake_dir / (out.product + "ConfigVersion.cmake");
    sdk.license = sdk.root / "share" / "doc" / "ski" / "LICENSE";
    sdk.info.package = out.product;
    sdk.info.include_dir = "include";
    sdk.info.library = rel_slash(fs::path(
#if defined(_WIN32)
        "bin"
#else
        "lib"
#endif
        ) / out.library_filename);
#if defined(_WIN32)
    sdk.info.import_library = "lib/" + out.tagged_name + ".dll.a";
#endif
    sdk.info.pkgconfig =
        "lib/pkgconfig/" + out.product + ".pc";
    sdk.info.cmake_config =
        "lib/cmake/" + out.product + "/" + out.product + "Config.cmake";
    sdk.info.cmake_version = "lib/cmake/" + out.product + "/" +
                             out.product + "ConfigVersion.cmake";
    sdk.info.license = "share/doc/ski/LICENSE";
    return sdk;
}

std::string cmake_quote_text(const std::string &text) {
    std::string out;
    for (char c : text) {
        if (c == '\\' || c == '"')
            out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

bool write_sdk_pkgconfig(const sdk_paths &sdk,
                         const output_info &out,
                         const std::string &version,
                         const std::string &level, std::string &error) {
    std::string text;
    text += "prefix=${pcfiledir}/../..\n";
    text += "exec_prefix=${prefix}\n";
    text += "libdir=${prefix}/lib\n";
    text += "includedir=${prefix}/include\n\n";
    text += "Name: " + out.product + "\n";
    text += "Description: Ski embedded " + level + " library (" +
            out.product + ")\n";
    text += "Version: " + version + "\n";
    text += "Cflags: -I${includedir}";
#if defined(_WIN32)
    text += " -DSKI_ENGINE_SHARED";
#endif
    text += "\n";
    text += "Libs: -L${libdir} ";
#if defined(_WIN32)
    text += "-l:" + out.tagged_name + ".dll.a";
#else
    text += "-l" + out.tagged_name + " -Wl,-rpath,${libdir}";
#endif
    text += "\n";
    return platform_write_file(sdk.pkgconfig.string(), text, false, error);
}

bool write_sdk_cmake_config(const sdk_paths &sdk,
                            const output_info &out, std::string &error) {
    const std::string target = out.product + "::" + out.product;
    std::string text;
    text +=
        "get_filename_component(_ski_sdk_prefix "
        "\"${CMAKE_CURRENT_LIST_DIR}/../../..\" ABSOLUTE)\n";
    text += "if(NOT TARGET " + target + ")\n";
    text += "  add_library(" + target + " SHARED IMPORTED)\n";
    text += "  set_target_properties(" + target + " PROPERTIES\n";
    text += "    IMPORTED_LOCATION \"${_ski_sdk_prefix}/" +
            sdk.info.library + "\"\n";
#if defined(_WIN32)
    text += "    IMPORTED_IMPLIB \"${_ski_sdk_prefix}/" +
            sdk.info.import_library + "\"\n";
#endif
    text +=
        "    INTERFACE_INCLUDE_DIRECTORIES "
        "\"${_ski_sdk_prefix}/include\"\n";
#if defined(_WIN32)
    text +=
        "    INTERFACE_COMPILE_DEFINITIONS \"SKI_ENGINE_SHARED\"\n";
#endif
    text += "  )\n";
    text += "endif()\n";
    text += "set(" + out.product + "_FOUND TRUE)\n";
    text += "set(" + out.product +
            "_INCLUDE_DIRS \"${_ski_sdk_prefix}/include\")\n";
    text += "set(" + out.product + "_LIBRARIES " + target + ")\n";
    text += "unset(_ski_sdk_prefix)\n";
    return platform_write_file(sdk.cmake_config.string(), text, false,
                               error);
}

bool write_sdk_cmake_version(const sdk_paths &sdk,
                             const std::string &version,
                             std::string &error) {
    std::string text;
    text += "set(PACKAGE_VERSION \"" + cmake_quote_text(version) + "\")\n";
    text += "if(NOT PACKAGE_FIND_VERSION)\n";
    text += "  set(PACKAGE_VERSION_COMPATIBLE TRUE)\n";
    text += "elseif(PACKAGE_FIND_VERSION VERSION_GREATER PACKAGE_VERSION)\n";
    text += "  set(PACKAGE_VERSION_COMPATIBLE FALSE)\n";
    text += "else()\n";
    text += "  set(PACKAGE_VERSION_COMPATIBLE TRUE)\n";
    text += "  if(PACKAGE_FIND_VERSION VERSION_EQUAL PACKAGE_VERSION)\n";
    text += "    set(PACKAGE_VERSION_EXACT TRUE)\n";
    text += "  endif()\n";
    text += "endif()\n";
    return platform_write_file(sdk.cmake_version.string(), text, false,
                               error);
}

bool write_embed_manifest(const fs::path &directory,
                          const runtime_payload &payload,
                          const std::string &cli_version,
                          const std::string &level,
                          const ski::bc::store::embed_image &image,
                          const std::string &image_bytes,
                          const std::string &library_filename,
                          const std::string &import_library_field,
                          const std::string &dependency_rel_dir,
                          const std::vector<linked_dependency> &deps,
                          const std::vector<std::string> &exports,
                          const sdk_manifest_info *sdk,
                          std::string &error) {
    std::string out = "{\n";
    out += "  \"format_version\": 1,\n";
    out += "  \"product\": \"ski-embed\",\n";
    out += "  \"cli_version\": " + json_escape(cli_version) + ",\n";
    out += "  \"runtime\": {\n";
    out += "    \"version\": " + json_escape(payload.runtime_version) + ",\n";
    out += "    \"runtime_abi_hash\": " +
           std::to_string(payload.runtime_abi_hash) + ",\n";
    out += "    \"bytecode_ir_codec_version\": " +
           std::to_string(payload.bytecode_ir_codec_version) + ",\n";
    out += "    \"std_fingerprint\": " +
           std::to_string(payload.std_fingerprint) + ",\n";
    out += "    \"helper_table_version\": " +
           std::to_string(payload.helper_table_version) + ",\n";
    out += "    \"entry_table_version\": " +
           std::to_string(payload.entry_table_version) + ",\n";
    out += "    \"manifest_version\": " +
           std::to_string(payload.aot_manifest_version) + "\n";
    out += "  },\n";
    out += "  \"target\": {\n";
    out += "    \"os\": " + json_escape(payload.os) + ",\n";
    out += "    \"arch\": " + json_escape(payload.arch) + ",\n";
    out += "    \"platform_tag\": " + json_escape(payload.platform_tag) + ",\n";
    out += "    \"toolchain\": " + json_escape(payload.toolchain) + "\n";
    out += "  },\n";
    out += "  \"profile\": " + json_escape(payload.profile) + ",\n";
    out += "  \"level\": " + json_escape(level) + ",\n";
    out += "  \"entry\": {\n";
    out += "    \"default\": " + json_escape(image.entry_name) + ",\n";
    out += "    \"source_name\": " + json_escape(image.source_name) + "\n";
    out += "  },\n";
    out += "  \"image\": {\n";
    out += "    \"format_version\": " +
           std::to_string((unsigned)image.format_version) + ",\n";
    out += "    \"sha256\": " + json_escape(hex_sha256(image_bytes)) + ",\n";
    out += "    \"compressed\": ";
    out += image.compressed ? "true" : "false";
    out += ",\n";
    out += "    \"module_count\": " +
           std::to_string(image.modules.size()) + ",\n";
    out += "    \"entry_ir_count\": " +
           std::to_string(image.entry_irs.size()) + "\n";
    out += "  },\n";
    out += "  \"library\": {\n";
    out += "    \"file\": " + json_escape(library_filename) + ",\n";
    out += "    \"import_library\": " +
           json_escape(import_library_field) + ",\n";
    out += "    \"header\": \"include/ski/ski_engine.h\"\n";
    out += "  },\n";
    if (sdk) {
        out += "  \"sdk\": {\n";
        out += "    \"package\": " + json_escape(sdk->package) + ",\n";
        out += "    \"include_dir\": " + json_escape(sdk->include_dir) +
               ",\n";
        out += "    \"library\": " + json_escape(sdk->library) + ",\n";
        out += "    \"import_library\": " +
               json_escape(sdk->import_library) + ",\n";
        out += "    \"pkgconfig\": " + json_escape(sdk->pkgconfig) + ",\n";
        out += "    \"cmake_config\": " +
               json_escape(sdk->cmake_config) + ",\n";
        out += "    \"cmake_version\": " +
               json_escape(sdk->cmake_version) + ",\n";
        out += "    \"license\": " + json_escape(sdk->license) + "\n";
        out += "  },\n";
    }
    const fs::path dependency_directory =
        directory / fs::path(dependency_rel_dir);
    out += "  \"dependencies\": [";
    for (std::size_t i = 0; i < deps.size(); ++i) {
        std::string dep_bytes;
        std::string read_error;
        if (!platform_read_file(
                (dependency_directory / deps[i].name).string(), dep_bytes,
                read_error)) {
            error = "cannot hash dependency " + deps[i].name + ": " +
                    read_error;
            return false;
        }
        out += i == 0 ? "\n" : ",\n";
        out += "    {\"name\": " + json_escape(deps[i].name) +
               ", \"path\": " +
               json_escape(dependency_rel_dir + "/" + deps[i].name) +
               ", \"sha256\": " +
               json_escape(hex_sha256(dep_bytes)) + "}";
    }
    out += deps.empty() ? "],\n" : "\n  ],\n";
    out += "  \"exports\": [";
    for (std::size_t i = 0; i < exports.size(); ++i) {
        out += i == 0 ? "" : ", ";
        out += json_escape(exports[i]);
    }
    out += "]\n";
    out += "}\n";
    return platform_write_file((directory / "share" / "ski" /
                                "embed-manifest.json")
                                   .string(),
                               out, false, error);
}

void report_pack_error(const std::string &program,
                       ski::bc::store::embed_error_kind kind,
                       const std::string &message) {
    std::fprintf(stderr, "%s: %s: %s\n", program.c_str(),
                 ski::bc::store::embed_error_kind_name(kind),
                 message.c_str());
}

bool validate_runtime_metadata(const runtime_payload &payload,
                               const std::string &profile_name,
                               std::string &error) {
    const ski::bc::store::embed_runtime_profile runtime_profile =
        ski::bc::store::current_embed_runtime_profile();
    const ski::bc::store::runtime_profile abi_profile =
        ski::bc::store::current_runtime_profile();
    if (payload.runtime_version != SKI_BUILD_VERSION) {
        error = "runtime payload version '" + payload.runtime_version +
                "' does not match CLI version '" + SKI_BUILD_VERSION + "'";
        return false;
    }
    if (payload.runtime_abi_hash != abi_profile.runtime_abi_hash) {
        error = "runtime payload ABI hash does not match this CLI";
        return false;
    }
    if (payload.bytecode_ir_codec_version != runtime_profile.bytecode_ir_codec_version ||
        payload.bytecode_ir_codec_version !=
            (std::uint64_t)ski::bc::store::kProtoAbiVersion) {
        error = "runtime payload BytecodeIr codec version does not match this CLI";
        return false;
    }
    if (payload.std_fingerprint != runtime_profile.std_fingerprint) {
        error = "runtime payload std fingerprint does not match this CLI";
        return false;
    }
    if (payload.helper_table_version != kSkiAotHelpersVersion ||
        payload.entry_table_version != kSkiAotEntryTableVersion ||
        payload.aot_manifest_version != kSkiAotManifestVersion) {
        error = "runtime payload AOT table versions do not match this CLI";
        return false;
    }
    if (payload.profile != profile_name) {
        error = "runtime payload profile does not match the requested profile";
        return false;
    }
    if (payload.platform_tag != target_platform_tag() ||
        payload.os != target_os() || payload.arch != target_arch()) {
        error = "runtime payload target does not match this host platform";
        return false;
    }
    if (SKI_BUILD_TOOLCHAIN[0] != '\0' &&
        payload.toolchain != SKI_BUILD_TOOLCHAIN) {
        error = "runtime payload toolchain '" + payload.toolchain +
                "' does not match CLI toolchain '" +
                SKI_BUILD_TOOLCHAIN + "'";
        return false;
    }
    if (payload.engine_api_version != SKI_ENGINE_IMAGE_INFO_VERSION) {
        error = "runtime payload engine API version does not match this CLI";
        return false;
    }
    return true;
}

struct temp_directory {
    fs::path path;
    ~temp_directory() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

int pack_impl(const std::vector<std::string> &args,
              const std::string &program) {
    std::string input;
    std::string output;
    std::string entry_override;
    std::string level = "bytecode";
    std::string profile_arg;
    std::string target_arg = "host";
    std::string runtime_arg;
    std::string layout = "standalone";
    std::string version_arg;

    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "-o" || arg == "--output") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for %s\n",
                             program.c_str(), arg.c_str());
                return 2;
            }
            output = args[++i];
        } else if (arg == "--entry") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for --entry\n",
                             program.c_str());
                return 2;
            }
            entry_override = args[++i];
        } else if (arg == "--runtime") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for --runtime\n",
                             program.c_str());
                return 2;
            }
            runtime_arg = args[++i];
        } else if (arg == "--version") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for --version\n",
                             program.c_str());
                return 2;
            }
            version_arg = args[++i];
        } else if (arg.rfind("--level=", 0) == 0) {
            level = arg.substr(8);
            if (level != "bytecode" && level != "native") {
                std::fprintf(stderr, "%s: unknown level '%s'\n",
                             program.c_str(), level.c_str());
                return 2;
            }
        } else if (arg.rfind("--profile=", 0) == 0) {
            profile_arg = arg.substr(10);
            if (profile_arg != "embed" && profile_arg != "app" &&
                profile_arg != "full") {
                std::fprintf(stderr, "%s: unknown profile '%s'\n",
                             program.c_str(), profile_arg.c_str());
                return 2;
            }
        } else if (arg.rfind("--target=", 0) == 0) {
            target_arg = arg.substr(9);
            if (target_arg.empty()) {
                std::fprintf(stderr, "%s: empty --target\n",
                             program.c_str());
                return 2;
            }
        } else if (arg.rfind("--layout=", 0) == 0) {
            layout = arg.substr(9);
            if (layout != "standalone" && layout != "sdk") {
                std::fprintf(stderr, "%s: unknown layout '%s'\n",
                             program.c_str(), layout.c_str());
                return 2;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "%s: unknown option '%s'\n",
                         program.c_str(), arg.c_str());
            return 2;
        } else if (input.empty()) {
            input = arg;
        } else {
            std::fprintf(stderr, "%s: unexpected argument '%s'\n",
                         program.c_str(), arg.c_str());
            return 2;
        }
    }
    if (input.empty() || output.empty()) {
        std::fprintf(stderr,
                     "usage: %s embed pack <entry.ski|image.skie> -o <name> "
                     "[--entry <name>] [--level=bytecode|native] "
                     "[--profile=embed|app|full] "
                     "[--target=host|<os>-<arch>] "
                     "[--runtime <embed-runtime-payload>] "
                     "[--layout=standalone|sdk] [--version <version>]\n",
                     program.c_str());
        return 2;
    }
    const bool sdk_layout = layout == "sdk";
    const std::string host_tag = target_platform_tag();
    if (target_arg != "host" && target_arg != host_tag) {
        std::string target = target_arg;
        if (target != "linux-x86_64" && target != "macos-arm64" &&
            target != "windows-x86_64") {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Toolchain,
                              "unsupported target: " + target);
            return 1;
        }
        report_pack_error(program, ski::bc::store::embed_error_kind::Toolchain,
                          "cross-target packaging is not supported for '" +
                              target + "' on '" + host_tag + "'");
        return 1;
    }

    std::string input_bytes;
    std::string read_error;
    if (!platform_read_file(input, input_bytes, read_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot read input '" + input + "': " + read_error);
        return 1;
    }
    const bool image_input =
        input_bytes.size() >= 6 &&
        std::memcmp(input_bytes.data(), "SKIEMB", 6) == 0;

    ski::bc::store::embed_image image;
    std::string image_bytes;
    if (image_input) {
        ski::bc::store::embed_error error;
        const ski::bc::store::embed_runtime_profile expected =
            ski::bc::store::current_embed_runtime_profile();
        if (!ski::bc::store::decode_embed_image(
                std::string_view(input_bytes.data(), input_bytes.size()),
                expected, image, error, true)) {
            report_pack_error(program, error.kind, error.message);
            return 1;
        }
        if (!entry_override.empty() &&
            entry_override != image.entry_name) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Format,
                "--entry '" + entry_override +
                    "' conflicts with the image default entry '" +
                    image.entry_name + "'");
            return 1;
        }
        image_bytes = input_bytes;
    } else {
        if (fs::path(input).extension() == ski::bc::store::kEmbedImageExtension) {
            ski::bc::store::embed_error error;
            const ski::bc::store::embed_runtime_profile expected =
                ski::bc::store::current_embed_runtime_profile();
            if (!ski::bc::store::decode_embed_image(
                    std::string_view(input_bytes.data(), input_bytes.size()),
                    expected, image, error, true)) {
                report_pack_error(program, error.kind, error.message);
                return 1;
            }
        } else {
            ski::embed::build_image_result built;
            const int status = ski::embed::build_image_memory(
                input, entry_override, false, ski::typecheck::mode(), {},
                built);
            if (status != 0) {
                if (built.error.kind !=
                    ski::bc::store::embed_error_kind::None)
                    report_pack_error(program, built.error.kind,
                                      built.error.message);
                return status == 2 ? 2 : 1;
            }
            image = std::move(built.image);
            image_bytes = std::move(built.bytes);
        }
    }

    const std::string profile_name =
        image.profile == (std::uint8_t)ski::bc::store::embed_profile::Embed
            ? "embed"
            : image.profile == (std::uint8_t)ski::bc::store::embed_profile::App
                  ? "app"
                  : "full";
    if (!profile_arg.empty() && profile_arg != profile_name) {
        report_pack_error(
            program, ski::bc::store::embed_error_kind::Fingerprint,
            "requested profile '" + profile_arg +
                "' does not match image profile '" + profile_name + "'");
        return 1;
    }

    fs::path payload_dir;
    std::string runtime_error;
    if (!find_runtime_payload(runtime_arg, profile_name, host_tag,
                              payload_dir, runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Runtime,
                          runtime_error);
        return 1;
    }
    runtime_payload payload;
    if (!load_runtime_payload(payload_dir, profile_name, payload,
                              runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Runtime,
                          runtime_error);
        return 1;
    }
    if (!validate_runtime_metadata(payload, profile_name, runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Runtime,
                          runtime_error);
        return 1;
    }

    const bool native_level = level == "native";
    ski::aot::native_compile_result compiled;
    if (native_level) {
        std::string compile_error;
        if (!ski::aot::compile_embed_image_to_native(image, compiled,
                                                      compile_error)) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Toolchain,
                              compile_error);
            return 1;
        }
    }

    output_info out_info;
    if (!compute_output(output, out_info, runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          runtime_error);
        return 1;
    }
    if (sdk_layout && !valid_sdk_product_name(out_info.product)) {
        report_pack_error(
            program, ski::bc::store::embed_error_kind::Output,
            "invalid SDK package name '" + out_info.product +
                "' (use letters, digits, '_', '-', '.' or '+')");
        return 1;
    }
    std::error_code ec;
    if (fs::exists(out_info.directory, ec) && !ec &&
        !fs::is_directory(out_info.directory, ec)) {
        report_pack_error(
            program, ski::bc::store::embed_error_kind::Output,
            "output directory path is not a directory: " +
                out_info.directory.string());
        return 1;
    }
    if (fs::exists(out_info.single_file, ec) && !ec &&
        fs::is_directory(out_info.single_file, ec)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "output file path is a directory: " +
                              out_info.single_file.string());
        return 1;
    }

    temp_directory temp;
    temp.path = fs::temp_directory_path() /
                ("ski-embed-pack-" + unique_suffix());
    fs::create_directories(temp.path, ec);
    if (ec) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot create temporary directory: " +
                              ec.message());
        return 1;
    }

    const std::string binding_source =
        generate_binding_source(image_bytes, image, native_level,
                                native_level ? &compiled : nullptr);
    const fs::path binding_cpp = temp.path / "binding.cpp";
    const fs::path binding_obj = temp.path / "binding.o";
    if (!platform_write_file(binding_cpp.string(), binding_source, false,
                             runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write generated binding: " + runtime_error);
        return 1;
    }
    const fs::path provider_obj = temp.path / "provider.o";
    if (native_level) {
        if (!platform_write_file(provider_obj.string(), compiled.object_bytes,
                                 false, runtime_error)) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot write native provider object: " +
                                  runtime_error);
            return 1;
        }
    }

    const std::string compiler = choose_compiler();
    std::string compile_command = quote_arg(compiler);
#if !defined(_WIN32)
    compile_command += " -fPIC";
#endif
    compile_command += " -std=c++17 -O2 -c " +
                       quote_arg(binding_cpp.string()) + " -o " +
                       quote_arg(binding_obj.string());
    int compile_status = -1;
    if (!platform_run_command_status(compile_command, {}, compile_status) ||
        compile_status != 0) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Toolchain,
                          "failed to compile generated image binding with " +
                              compiler);
        return 1;
    }

    const fs::path temp_library = temp.path / out_info.library_filename;
    const fs::path version_script = temp.path / "exports.map";
    const fs::path exports_list = temp.path / "exports.list";
    const fs::path import_library = temp.path / "import.dll.a";
    const fs::path response_file = temp.path / "link.rsp";
    if (!platform_write_file(
            version_script.string(),
            "SKI_ENGINE_1 {\n  global:\n    ski_engine_*;\n  local:\n    *;\n};\n",
            false, runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write linker version script: " +
                              runtime_error);
        return 1;
    }
    if (!platform_write_file(exports_list.string(), "_ski_engine_*\n", false,
                             runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write linker export list: " +
                              runtime_error);
        return 1;
    }

    std::vector<std::string> archives;
    std::vector<std::string> other_link;
    const std::vector<std::string> &link_plan =
        native_level ? payload.link_native : payload.link_bytecode;
    for (const std::string &token : link_plan) {
        if (token.rfind("private:", 0) == 0) {
            const std::string name = token.substr(8);
            if (!payload.private_files.count(name)) {
                report_pack_error(
                    program, ski::bc::store::embed_error_kind::Runtime,
                    "runtime link plan references missing private file: " +
                        name);
                return 1;
            }
            const fs::path path = payload.dir / name;
            std::string lib_bytes_path = path.string();
#if defined(_WIN32)
            if (name.size() >= 4 &&
                name.compare(name.size() - 4, 4, ".dll") == 0) {
                report_pack_error(
                    program, ski::bc::store::embed_error_kind::Runtime,
                    "Windows embedded runtime requires static archives; "
                    "found dynamic payload " + name);
                return 1;
            }
#endif
            if (is_shared_library_name(name))
                other_link.push_back(lib_bytes_path);
            else
                archives.push_back(lib_bytes_path);
        } else {
            other_link.push_back(token);
        }
    }

    std::vector<std::string> link_args;
    link_args.push_back("-shared");
    link_args.push_back("-o");
    link_args.push_back(slash_path(temp_library.string()));
#if defined(_WIN32)
    link_args.push_back("-static");
    link_args.push_back("-Wl,--exclude-all-symbols");
    link_args.push_back("-Wl,--out-implib," +
                        slash_path(import_library.string()));
#elif defined(__APPLE__)
    link_args.push_back(
        "-Wl,-install_name,@rpath/" + out_info.library_filename);
    link_args.push_back(
        "-Wl,-exported_symbols_list," + slash_path(exports_list.string()));
    link_args.push_back("-Wl,-rpath,@loader_path/ski");
    link_args.push_back("-Wl,-dead_strip");
#else
    link_args.push_back(
        "-Wl,--version-script=" + slash_path(version_script.string()));
    link_args.push_back("-Wl,--disable-new-dtags");
    link_args.push_back("-Wl,-rpath,$ORIGIN/ski");
    link_args.push_back("-Wl,--gc-sections");
#endif
    link_args.push_back(slash_path(binding_obj.string()));
    if (native_level)
        link_args.push_back(slash_path(provider_obj.string()));
#if !defined(__APPLE__)
    if (!archives.empty()) {
        link_args.push_back("-Wl,--start-group");
        for (const std::string &archive : archives)
            link_args.push_back(slash_path(archive));
        link_args.push_back("-Wl,--end-group");
    }
#else
    for (const std::string &archive : archives)
        link_args.push_back(slash_path(archive));
#endif
    for (const std::string &arg : other_link)
        link_args.push_back(slash_path(arg));
    if (!write_response_file(response_file, link_args, runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write linker response file: " +
                              runtime_error);
        return 1;
    }
    const std::string link_command =
        quote_arg(compiler) + " @" + quote_arg(response_file.string());
    int link_status = -1;
    if (!platform_run_command_status(link_command, {}, link_status) ||
        link_status != 0) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Link,
                          "failed to link final embedded library");
        return 1;
    }

    std::vector<std::string> exports;
    std::string inspect_error;
    if (!inspect_exports(temp_library, inspect_error, exports)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Link,
                          inspect_error);
        return 1;
    }
    dependency_result deps;
    if (!bundle_dependencies(temp_library, payload, temp.path, deps,
                             inspect_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Deps,
                          inspect_error);
        return 1;
    }

    const std::string cli_version =
        version_arg.empty() ? SKI_BUILD_VERSION : version_arg;
    if (sdk_layout) {
        sdk_paths sdk = compute_sdk_paths(out_info);
        std::error_code sdk_ec;
        if (fs::exists(sdk.root, sdk_ec) && !sdk_ec &&
            !fs::is_directory(sdk.root, sdk_ec)) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Output,
                "output path is not a directory: " + sdk.root.string());
            return 1;
        }
        fs::remove_all(sdk.root, sdk_ec);
        if (sdk_ec) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot replace SDK directory: " +
                                  sdk_ec.message());
            return 1;
        }
        auto create_dir = [&](const fs::path &path) -> bool {
            std::error_code mk_ec;
            fs::create_directories(path, mk_ec);
            if (mk_ec) {
                report_pack_error(
                    program, ski::bc::store::embed_error_kind::Output,
                    "cannot create " + path.string() + ": " +
                        mk_ec.message());
                return false;
            }
            return true;
        };
        if (!create_dir(sdk.include_dir / "ski") ||
            !create_dir(sdk.library_dir) ||
            !create_dir(sdk.root / "lib" / "pkgconfig") ||
            !create_dir(sdk.cmake_dir) ||
            !create_dir(sdk.root / "share" / "ski") ||
            !create_dir(sdk.license.parent_path()) ||
            !create_dir(sdk.deps_dir))
            return 1;
#if defined(_WIN32)
        if (!create_dir(sdk.import_library.parent_path()))
            return 1;
#endif
        std::error_code copy_ec;
        fs::copy_file(temp_library, sdk.library,
                      fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot write " + sdk.library.string() + ": " +
                                  copy_ec.message());
            return 1;
        }
#if defined(_WIN32)
        if (!fs::is_regular_file(import_library)) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Link,
                "Windows linker did not produce the SDK import library");
            return 1;
        }
        copy_ec.clear();
        fs::copy_file(import_library, sdk.import_library,
                      fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Output,
                "cannot write " + sdk.import_library.string() + ": " +
                    copy_ec.message());
            return 1;
        }
#endif
        for (const linked_dependency &dep : deps.deps) {
            copy_ec.clear();
            fs::copy_file(temp.path / "ski" / dep.name,
                          sdk.deps_dir / dep.name,
                          fs::copy_options::overwrite_existing, copy_ec);
            if (copy_ec) {
                report_pack_error(
                    program, ski::bc::store::embed_error_kind::Deps,
                    "cannot write dependency " + dep.name + ": " +
                        copy_ec.message());
                return 1;
            }
        }
        if (!platform_write_file(sdk.header.string(),
                                 kSkiEnginePublicHeader, false,
                                 runtime_error)) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot write SDK header: " + runtime_error);
            return 1;
        }
        if (!platform_write_file(sdk.license.string(),
                                 kSkiEmbeddedLicenseText, false,
                                 runtime_error)) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot write SDK license: " + runtime_error);
            return 1;
        }
        if (!write_sdk_pkgconfig(sdk, out_info, cli_version, level,
                                 runtime_error) ||
            !write_sdk_cmake_config(sdk, out_info, runtime_error) ||
            !write_sdk_cmake_version(sdk, cli_version, runtime_error)) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Output,
                "cannot write SDK package metadata: " + runtime_error);
            return 1;
        }
        std::string import_field;
#if defined(_WIN32)
        import_field = sdk.info.import_library;
#endif
        if (!write_embed_manifest(sdk.root, payload, cli_version, level,
                                  image, image_bytes,
                                  out_info.library_filename, import_field,
                                  sdk.deps_rel, deps.deps, exports,
                                  &sdk.info, runtime_error)) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Output,
                "cannot write embed-manifest.json: " + runtime_error);
            return 1;
        }
        std::printf(
            "packed %s embedded SDK into %s (%s; %zu dependencies)\n",
            level.c_str(), sdk.root.string().c_str(),
            sdk.info.library.c_str(), deps.deps.size());
        return 0;
    }
    if (deps.deps.empty()) {
        std::error_code copy_ec;
        if (!out_info.parent_dir.empty())
            fs::create_directories(out_info.parent_dir, copy_ec);
        if (copy_ec) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot create output directory: " +
                                  copy_ec.message());
            return 1;
        }
        fs::copy_file(temp_library, out_info.single_file,
                      fs::copy_options::overwrite_existing, copy_ec);
        if (copy_ec) {
            report_pack_error(program,
                              ski::bc::store::embed_error_kind::Output,
                              "cannot write " + out_info.single_file.string() +
                                  ": " + copy_ec.message());
            return 1;
        }
        std::printf("packed %s embedded library into %s (%s)\n",
                    level.c_str(), out_info.single_file.string().c_str(),
                    out_info.library_filename.c_str());
        return 0;
    }

    std::error_code dir_ec;
    fs::create_directories(out_info.directory / "share" / "ski", dir_ec);
    if (dir_ec) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot create output directory: " +
                              dir_ec.message());
        return 1;
    }
    fs::remove_all(out_info.directory / "ski", dir_ec);
    dir_ec.clear();
    fs::create_directories(out_info.directory / "ski", dir_ec);
    if (dir_ec) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot create dependency directory: " +
                              dir_ec.message());
        return 1;
    }
    fs::copy_file(temp_library, out_info.directory / out_info.library_filename,
                  fs::copy_options::overwrite_existing, dir_ec);
    if (dir_ec) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write " + out_info.library_filename + ": " +
                              dir_ec.message());
        return 1;
    }
    for (const linked_dependency &dep : deps.deps) {
        dir_ec.clear();
        fs::copy_file(temp.path / "ski" / dep.name,
                      out_info.directory / "ski" / dep.name,
                      fs::copy_options::overwrite_existing, dir_ec);
        if (dir_ec) {
            report_pack_error(
                program, ski::bc::store::embed_error_kind::Deps,
                "cannot write dependency " + dep.name + ": " +
                    dir_ec.message());
            return 1;
        }
    }
    if (!write_embed_manifest(out_info.directory, payload, cli_version, level,
                              image, image_bytes, out_info.library_filename,
                              "", "ski", deps.deps, exports, nullptr,
                              runtime_error)) {
        report_pack_error(program, ski::bc::store::embed_error_kind::Output,
                          "cannot write embed-manifest.json: " +
                              runtime_error);
        return 1;
    }
    std::printf("packed %s embedded library into %s (%s; %zu dependencies)\n",
                level.c_str(), out_info.directory.string().c_str(),
                out_info.library_filename.c_str(), deps.deps.size());
    return 0;
}

} // namespace


int run_embed_append(const std::vector<std::string> &args,
                     const std::string &program) {
    std::string input;
    std::string runtime;
    std::string output;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--runtime") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for --runtime\n",
                             program.c_str());
                return 2;
            }
            runtime = args[++i];
        } else if (arg == "-o" || arg == "--output") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: missing value for %s\n",
                             program.c_str(), arg.c_str());
                return 2;
            }
            output = args[++i];
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "%s: unknown embed append option: %s\n",
                         program.c_str(), arg.c_str());
            return 2;
        } else if (input.empty()) {
            input = arg;
        } else {
            std::fprintf(stderr, "%s: unexpected argument: %s\n",
                         program.c_str(), arg.c_str());
            return 2;
        }
    }
    if (input.empty() || output.empty()) {
        std::fprintf(stderr,
                     "usage: %s embed append <image.skie|image.skim> [-o <output>] [--runtime <prebuilt-runtime>]\n",
                     program.c_str());
        return 2;
    }

    std::string image_bytes;
    std::string error;
    if (!platform_read_file(input, image_bytes, error)) {
        std::fprintf(stderr, "%s: image: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    if (image_bytes.empty()) {
        std::fprintf(stderr, "%s: image is empty: %s\n", program.c_str(), input.c_str());
        return 1;
    }

    const bool is_skie = image_bytes.size() >= 6 &&
        std::memcmp(image_bytes.data(), ski::bc::store::kEmbedImageMagic, 6) == 0;
    const bool is_skim = image_bytes.size() >= 5 &&
        std::memcmp(image_bytes.data(), "SKIIMG", 5) == 0;
    if (!is_skie && !is_skim) {
        std::fprintf(stderr,
                     "%s: format: unsupported image (expected .skie or .skim): %s\n",
                     program.c_str(), input.c_str());
        return 1;
    }

    if (runtime.empty()) {
        const std::filesystem::path exe =
            std::filesystem::path(platform_executable_path());
        const std::filesystem::path dir = exe.parent_path();
        std::vector<std::filesystem::path> candidates;
        if (is_skie) {
            std::vector<std::string> profiles = {"app", "embed"};
            // Prefer profile matching the image when possible.
            ski::bc::store::embed_image probe;
            ski::bc::store::embed_error perr;
            if (ski::bc::store::decode_embed_image(
                    std::string_view(image_bytes.data(), image_bytes.size()),
                    ski::bc::store::current_embed_runtime_profile(), probe, perr,
                    false)) {
                profiles = {ski::bc::store::embed_profile_name(probe.profile)};
            } else {
                // If current profile didn't match, still try to infer by header name: try both.
            }
#if defined(_WIN32)
            for (const auto &p : profiles) {
                candidates.push_back(dir / ("libski_embed_bytecode_runtime-" + p + ".dll"));
                candidates.push_back(dir / ("ski_embed_bytecode_runtime-" + p + ".dll"));
                candidates.push_back(dir / ".." / "lib" / ("libski_embed_bytecode_runtime-" + p + ".dll"));
            }
            candidates.push_back(dir / "libski_embed_bytecode_runtime.dll");
            candidates.push_back(dir / ".." / "lib" / "libski_embed_bytecode_runtime.dll");
#else
            for (const auto &p : profiles) {
                candidates.push_back(dir / ("libski_embed_bytecode_runtime-" + p + ".so"));
                candidates.push_back(dir / ("libski_embed_bytecode_runtime-" + p + ".dylib"));
                candidates.push_back(dir / ".." / "lib" / ("libski_embed_bytecode_runtime-" + p + ".so"));
                candidates.push_back(dir / ".." / "lib" / ("libski_embed_bytecode_runtime-" + p + ".dylib"));
            }
            candidates.push_back(dir / "libski_embed_bytecode_runtime.so");
            candidates.push_back(dir / "libski_embed_bytecode_runtime.dylib");
            candidates.push_back(dir / ".." / "lib" / "libski_embed_bytecode_runtime.so");
            candidates.push_back(dir / ".." / "lib" / "libski_embed_bytecode_runtime.dylib");
#endif
        } else {
#if defined(_WIN32)
            candidates.push_back(dir / "ski_bytecode_runtime.exe");
#else
            candidates.push_back(dir / "ski_bytecode_runtime");
#endif
        }
        for (const auto &c : candidates) {
            std::error_code ec;
            if (std::filesystem::exists(c, ec) && !ec) {
                runtime = ski::path_to_utf8(c.lexically_normal());
                break;
            }
        }
        if (runtime.empty()) {
            std::fprintf(stderr,
                         "%s: runtime: no default prebuilt runtime found (pass --runtime)\n",
                         program.c_str());
            return 1;
        }
    }

    std::string runtime_bytes;
    if (!platform_read_file(runtime, runtime_bytes, error)) {
        std::fprintf(stderr, "%s: runtime: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    if (runtime_bytes.empty()) {
        std::fprintf(stderr, "%s: runtime is empty: %s\n", program.c_str(), runtime.c_str());
        return 1;
    }

    // Strip existing appended payload of the same kind (allows re-packing).
    const char *magic = is_skie ? ski::bc::store::kPackedSkiEmbedMagic
                                : ski::bc::store::kPackedMagic;
    const std::size_t trailer_size = ski::bc::store::kPackedSkiEmbedTrailerSize;
    if (runtime_bytes.size() >= trailer_size) {
        const unsigned char *trailer = reinterpret_cast<const unsigned char *>(
            runtime_bytes.data() + runtime_bytes.size() - trailer_size);
        if (std::memcmp(trailer + 8, magic, 8) == 0) {
            std::uint64_t old_size = 0;
            for (int i = 0; i < 8; ++i)
                old_size |= (std::uint64_t)trailer[i] << (8 * i);
            if (old_size <= (std::uint64_t)(runtime_bytes.size() - trailer_size)) {
                runtime_bytes.resize(runtime_bytes.size() - trailer_size -
                                     (std::size_t)old_size);
            }
        }
    }

    std::string out_bytes;
    out_bytes.reserve(runtime_bytes.size() + image_bytes.size() + 16);
    out_bytes.append(runtime_bytes);
    out_bytes.append(image_bytes);
    // trailer: u64 size LE + 8-byte magic
    const std::uint64_t payload_size = static_cast<std::uint64_t>(image_bytes.size());
    for (int i = 0; i < 8; ++i)
        out_bytes.push_back(static_cast<char>((payload_size >> (8 * i)) & 0xff));
    out_bytes.append(magic, 8);

    {
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(output).parent_path(), ec);
    }
    if (!platform_write_file(output, out_bytes, false, error)) {
        std::fprintf(stderr, "%s: output: %s\n", program.c_str(), error.c_str());
        return 1;
    }
#ifndef _WIN32
    std::error_code perm_ec;
    std::filesystem::permissions(output,
        std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
            std::filesystem::perms::others_exec,
        std::filesystem::perm_options::add, perm_ec);
#endif
    std::fprintf(stdout, "appended %s payload to %s (%zu bytes)\n",
                 is_skie ? ".skie" : ".skim", output.c_str(), image_bytes.size());
    return 0;
}
int run_embed_pack(const std::vector<std::string> &args,
                   const std::string &program) {
    return pack_impl(args, program);
}
