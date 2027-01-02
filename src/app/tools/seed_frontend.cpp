#include "seed_frontend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "json.h"
#include "lsp/lsp_json.h"
#include "path.h"
#include "platform.h"
#include "sha256.h"
#include "valuetype.h"

namespace {

namespace fs = std::filesystem;

std::string lowercase(std::string text) {
    for (char &c : text)
        c = (char)std::tolower((unsigned char)c);
    return text;
}

std::string unique_suffix() {
    static std::atomic<unsigned long long> counter{0};
    const auto now = std::chrono::steady_clock::now()
                         .time_since_epoch()
                         .count();
    return std::to_string(now) + "-" +
           std::to_string(counter.fetch_add(1));
}

std::string path_text(const fs::path &path) {
    return ski::path_to_utf8(path.lexically_normal());
}

std::string slash_path(std::string text) {
    for (char &c : text) {
        if (c == '\\')
            c = '/';
    }
    return text;
}

std::string quote_arg(const std::string &value) {
#ifdef _WIN32
    std::string quoted = "\"";
    for (char c : slash_path(value)) {
        if (c == '"')
            quoted += "\\\"";
        else
            quoted += c;
    }
    quoted += "\"";
    return quoted;
#else
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'')
            quoted += "'\\''";
        else
            quoted += c;
    }
    quoted += "'";
    return quoted;
#endif
}

std::string executable_path() {
    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = "ski";
    return executable;
}

bool search_upward(const fs::path &start, const fs::path &relative,
                   std::string &found) {
    fs::path dir = start;
    for (int depth = 0; depth < 256; ++depth) {
        std::error_code ec;
        const fs::path candidate = dir / relative;
        if (fs::is_regular_file(candidate, ec)) {
            found = path_text(fs::absolute(candidate, ec));
            if (ec)
                found = path_text(candidate);
            return true;
        }
        const fs::path parent = dir.parent_path();
        if (parent.empty() || parent == dir)
            break;
        dir = parent;
    }
    return false;
}

bool resolve_driver(std::string &driver, std::string &error) {
    std::string configured;
    if (platform_get_env("SKI_FRONTEND_DRIVER", configured) &&
        !configured.empty()) {
        std::error_code ec;
        fs::path path = ski::path_from_utf8(configured);
        if (!fs::is_regular_file(path, ec)) {
            error = "seed frontend driver not found: " + configured;
            return false;
        }
        driver = path_text(fs::absolute(path, ec));
        if (ec)
            driver = path_text(path);
        return true;
    }
    const fs::path candidates[] = {
        fs::path("tools") / "ski_frontend_stage1.ski",
        fs::path("tools") / "ski_frontend_stage1.skim",
        fs::path("share") / "ski" / "ski_frontend_stage1.ski",
        fs::path("share") / "ski" / "ski_frontend_stage1.skim",
    };
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec) {
        for (const fs::path &candidate : candidates) {
            if (search_upward(cwd, candidate, driver))
                return true;
        }
    }
    const std::string executable = platform_executable_path();
    if (!executable.empty()) {
        fs::path exe_dir = ski::path_from_utf8(executable).parent_path();
        if (!exe_dir.empty()) {
            for (const fs::path &candidate : candidates) {
                if (search_upward(exe_dir, candidate, driver))
                    return true;
            }
            const fs::path sibling =
                exe_dir.parent_path() / "tools" / "ski_frontend_stage1.ski";
            if (fs::is_regular_file(sibling, ec)) {
                driver = path_text(fs::absolute(sibling, ec));
                if (ec)
                    driver = path_text(sibling);
                return true;
            }
        }
    }
    error = "seed frontend driver not found; set SKI_FRONTEND_DRIVER to "
            "tools/ski_frontend_stage1.ski (or a compiled stage1 .skim image)";
    return false;
}

bool run_command(const std::vector<std::string> &command,
                 const std::vector<std::pair<std::string, std::string>> &env,
                 seed_frontend_run_result &result) {
    std::error_code temp_ec;
    fs::path temp_dir = fs::temp_directory_path(temp_ec);
    if (temp_ec)
        temp_dir = fs::current_path(temp_ec);
    if (temp_ec)
        temp_dir = fs::path(".");
    const fs::path stderr_path =
        temp_dir / ("ski-seed-frontend-" + unique_suffix() + ".err");
    const std::string stderr_text_path = path_text(stderr_path);

    std::string line;
    for (std::size_t i = 0; i < command.size(); ++i) {
        if (i)
            line += ' ';
        line += quote_arg(command[i]);
    }
    line += " 2> " + quote_arg(stderr_text_path);

    std::string output;
    int status = -1;
    result.status = -1;
    result.stdout_text.clear();
    result.stderr_text.clear();
    result.error.clear();
    const bool started = platform_run_command(line, env, output, status);
    std::string stderr_data;
    std::string read_error;
    platform_read_file(stderr_text_path, stderr_data, read_error);
    std::error_code ec;
    fs::remove(stderr_path, ec);
    if (!started) {
        result.error = "cannot start seed frontend process: " + line;
        return false;
    }
    result.status = status;
    result.stdout_text = std::move(output);
    result.stderr_text = std::move(stderr_data);
    // platform_run_command strips trailing CR/LF from captured stdout; the
    // stderr file keeps the child's diagnostics as-is.
    while (!result.stderr_text.empty() &&
           (result.stderr_text.back() == '\n' ||
            result.stderr_text.back() == '\r')) {
        result.stderr_text.pop_back();
    }
    return true;
}

bool compute_seed_sources_hash(const fs::path &driver, std::string &hash,
                               std::string &error) {
    const fs::path seed_dir = driver.parent_path() / "seed_frontend";
    std::error_code ec;
    if (!fs::is_directory(seed_dir, ec))
        return false;

    std::vector<fs::path> files;
    files.push_back(driver);
    for (fs::recursive_directory_iterator it(
             seed_dir, fs::directory_options::skip_permission_denied, ec),
         end;
         it != end; it.increment(ec)) {
        if (ec)
            break;
        if (!it->is_regular_file(ec))
            continue;
        if (it->path().extension() != ".ski")
            continue;
        files.push_back(it->path());
    }
    std::sort(files.begin(), files.end(), [&](const fs::path &a,
                                              const fs::path &b) {
        return path_text(a) < path_text(b);
    });

    std::string material;
    for (const fs::path &file : files) {
        std::string data;
        std::string read_error;
        if (!platform_read_file(path_text(file), data, read_error)) {
            error = "cannot read seed frontend source " + path_text(file) +
                    ": " + read_error;
            return false;
        }
        material += path_text(file);
        material.push_back('\0');
        material += std::to_string(data.size());
        material.push_back('\0');
        material += data;
        material.push_back('\0');
    }
    hash = ski_hex_encode(ski_sha256_bytes(material));
    return true;
}

bool cached_stage1_image(const fs::path &driver, std::string &image_path,
                         std::string &error) {
    image_path.clear();
    error.clear();
    std::string cache_setting;
    if (platform_get_env("SKI_SEED_FRONTEND_CACHE", cache_setting)) {
        const std::string lowered = lowercase(cache_setting);
        if (lowered == "0" || lowered == "off" || lowered == "false" ||
            lowered == "no")
            return false;
    }
    std::string hash;
    if (!compute_seed_sources_hash(driver, hash, error)) {
        // No adjacent source package: the driver itself may be a standalone
        // source file or an installed image; run it directly.
        return false;
    }
    fs::path cache_dir;
    std::string configured_cache;
    if (platform_get_env("SKI_SEED_FRONTEND_CACHE", configured_cache) &&
        !configured_cache.empty()) {
        cache_dir = ski::path_from_utf8(configured_cache);
    } else {
        std::error_code ec;
        cache_dir = fs::temp_directory_path(ec);
        if (ec)
            return false;
        cache_dir /= "ski-seed-frontend-cache";
    }
    std::error_code ec;
    fs::create_directories(cache_dir, ec);
    if (ec) {
        error = "cannot create seed frontend cache directory " +
                path_text(cache_dir) + ": " + ec.message();
        return false;
    }
    const fs::path final_image =
        cache_dir / ("stage1-" + hash + ".skim");
    if (fs::is_regular_file(final_image, ec)) {
        image_path = path_text(final_image);
        return true;
    }

    const fs::path temp_image =
        cache_dir / ("tmp-" + unique_suffix() + ".skim");
    seed_frontend_run_result build_result;
    const std::vector<std::string> command = {
        executable_path(), path_text(driver), path_text(driver),
        path_text(temp_image)};
    const std::vector<std::pair<std::string, std::string>> env = {
        {"SKI_FRONTEND", "cpp"},
        {"SKI_SEED_FRONTEND_MODE", "build"},
    };
    if (!run_command(command, env, build_result)) {
        error = build_result.error;
        return false;
    }
    if (build_result.status != 0 ||
        !fs::is_regular_file(temp_image, ec)) {
        fs::remove(temp_image, ec);
        error = "cannot build seed frontend stage1 image";
        if (!build_result.stderr_text.empty())
            error += ": " + build_result.stderr_text;
        else if (!build_result.stdout_text.empty())
            error += ": " + build_result.stdout_text;
        return false;
    }
    fs::rename(temp_image, final_image, ec);
    if (ec) {
        if (fs::is_regular_file(final_image, ec)) {
            fs::remove(temp_image, ec);
        } else {
            fs::remove(temp_image, ec);
            error = "cannot install seed frontend stage1 image: " +
                    ec.message();
            return false;
        }
    }
    image_path = path_text(final_image);
    return true;
}

std::string join_package_dirs(const std::vector<std::string> &dirs) {
    std::string out;
    for (std::size_t i = 0; i < dirs.size(); ++i) {
        if (i)
            out.push_back('\n');
        out += dirs[i];
    }
    return out;
}

} // namespace

bool frontend_parse_kind(const std::string &value, frontend_kind &kind,
                         std::string &error) {
    const std::string lowered = lowercase(value);
    if (lowered.empty() || lowered == "cpp" || lowered == "c++" ||
        lowered == "native" || lowered == "default") {
        kind = frontend_kind::cpp;
        return true;
    }
    if (lowered == "seed" || lowered == "ski" || lowered == "sli") {
        kind = frontend_kind::seed;
        return true;
    }
    error = "invalid frontend value '" + value +
            "' (expected cpp or seed)";
    return false;
}

bool frontend_default_kind(frontend_kind &kind, std::string &error) {
    kind = frontend_kind::cpp;
    std::string configured;
    if (!platform_get_env("SKI_FRONTEND", configured) ||
        configured.empty())
        return true;
    return frontend_parse_kind(configured, kind, error);
}

const char *frontend_kind_name(frontend_kind kind) {
    return kind == frontend_kind::seed ? "seed" : "cpp";
}

bool seed_frontend_run(const std::vector<std::string> &args,
                       const std::string &mode,
                       const std::vector<std::string> &package_dirs,
                       seed_frontend_run_result &result) {
    result = seed_frontend_run_result{};
    std::string driver;
    std::string resolve_error;
    if (!resolve_driver(driver, resolve_error)) {
        result.error = resolve_error;
        return false;
    }
    std::string stage1_image;
    std::string cache_error;
    fs::path driver_path = ski::path_from_utf8(driver);
    if (driver_path.extension() == ".ski" &&
        cached_stage1_image(driver_path, stage1_image, cache_error)) {
        driver = stage1_image;
    } else if (!cache_error.empty()) {
        result.error = cache_error;
        return false;
    }

    std::vector<std::string> command;
    command.push_back(executable_path());
    command.push_back(driver);
    command.insert(command.end(), args.begin(), args.end());
    std::vector<std::pair<std::string, std::string>> env = {
        {"SKI_FRONTEND", "cpp"},
        {"SKI_SEED_FRONTEND_MODE", mode},
        {"SKI_SEED_FRONTEND_PACKAGE_DIRS",
         join_package_dirs(package_dirs)},
    };
    if (!run_command(command, env, result)) {
        if (result.error.empty())
            result.error = "cannot run seed frontend";
        return false;
    }
    return true;
}

std::string seed_frontend_category(const std::string &code,
                                   DiagnosticSeverity severity) {
    if (code == "LEX0001")
        return "lexical error";
    if (code == "PAR0001")
        return "syntax error";
    if (code == "TYP0001")
        return "type error";
    if (code == "TYP0002")
        return "type warning";
    if (code == "RNT0001")
        return "runtime error";
    if (severity == DiagnosticSeverity::Warning)
        return "warning";
    return "type error";
}

bool seed_frontend_parse_diagnostics(
    const std::string &json, const std::string &source_from,
    const std::string &source_to, seed_frontend_diagnostics &out,
    std::string &error) {
    out = seed_frontend_diagnostics{};
    error.clear();
    std::string trimmed = json;
    while (!trimmed.empty() &&
           (trimmed.back() == '\n' || trimmed.back() == '\r' ||
            trimmed.back() == ' ' || trimmed.back() == '\t')) {
        trimmed.pop_back();
    }
    std::size_t start = 0;
    while (start < trimmed.size() &&
           (trimmed[start] == '\n' || trimmed[start] == '\r' ||
            trimmed[start] == ' ' || trimmed[start] == '\t')) {
        ++start;
    }
    if (start > 0)
        trimmed.erase(0, start);
    if (trimmed.empty()) {
        error = "seed frontend produced no diagnostic JSON";
        return false;
    }

    std::string parse_error;
    struct value_t *root = json_parse_text(trimmed, parse_error);
    if (!root) {
        error = "invalid seed frontend diagnostic JSON: " + parse_error;
        return false;
    }
    if (root->type != T_list) {
        error = "seed frontend diagnostic JSON is not an array";
        freeval(root);
        return false;
    }
    const auto *list = (const struct list_value_t *)root;
    for (std::size_t i = 0; i < list->payload->items.size(); ++i) {
        const struct value_t *item = list->payload->items[i];
        if (!item || item->type != T_dict) {
            error = "seed frontend diagnostic entry is not an object";
            freeval(root);
            return false;
        }
        const struct value_t *severity_value =
            ski::lsp::json::member(item, "severity");
        const std::string severity =
            ski::lsp::json::string_value(severity_value, "error");
        DiagnosticSeverity diag_severity = DiagnosticSeverity::Error;
        if (severity == "warning")
            diag_severity = DiagnosticSeverity::Warning;
        else if (severity == "information" || severity == "info")
            diag_severity = DiagnosticSeverity::Information;
        else if (severity == "hint")
            diag_severity = DiagnosticSeverity::Hint;

        const struct value_t *span_value =
            ski::lsp::json::member(item, "span");
        if (!span_value || span_value->type != T_dict) {
            error = "seed frontend diagnostic is missing a span";
            freeval(root);
            return false;
        }
        diagnostic_record record;
        record.severity = diag_severity;
        record.code = ski::lsp::json::string_value(
            ski::lsp::json::member(item, "code"));
        record.message = ski::lsp::json::string_value(
            ski::lsp::json::member(item, "message"));
        record.source = ski::lsp::json::string_value(
            ski::lsp::json::member(span_value, "file"));
        if (!source_from.empty() &&
            slash_path(record.source) == slash_path(source_from))
            record.source = source_to;
        record.line = (int)ski::lsp::json::int_value(
            ski::lsp::json::member(span_value, "startLine"), 1);
        record.column = (int)ski::lsp::json::int_value(
            ski::lsp::json::member(span_value, "startCol"), 1);
        const long long offset = ski::lsp::json::int_value(
            ski::lsp::json::member(span_value, "startOffset"), 0);
        record.byte_offset = offset > 0 ? (std::size_t)offset : 0;
        record.utf16_offset = record.byte_offset;
        record.category =
            seed_frontend_category(record.code, record.severity);
        if (record.severity == DiagnosticSeverity::Warning)
            ++out.warning_count;
        else if (record.severity == DiagnosticSeverity::Error)
            ++out.error_count;
        out.records.push_back(std::move(record));
    }
    freeval(root);
    return true;
}

void print_seed_diagnostics_text(
    const std::vector<diagnostic_record> &records) {
    for (const diagnostic_record &record : records) {
        const char *category = record.category.empty()
                                   ? "error"
                                   : record.category.c_str();
        std::fflush(stdout);
        if (!record.source.empty()) {
            if (record.column > 0) {
                std::fprintf(stderr, "%s:%d:%d: %s: %s\n",
                             record.source.c_str(), record.line,
                             record.column, category,
                             record.message.c_str());
            } else {
                std::fprintf(stderr, "%s:%d: %s: %s\n",
                             record.source.c_str(), record.line, category,
                             record.message.c_str());
            }
        } else if (record.column > 0) {
            std::fprintf(stderr, "%d:%d: %s: %s\n", record.line,
                         record.column, category, record.message.c_str());
        } else {
            std::fprintf(stderr, "%d: %s: %s\n", record.line, category,
                         record.message.c_str());
        }
    }
    std::fflush(stderr);
}
