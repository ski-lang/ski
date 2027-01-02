#include "lint_tool.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "path.h"
#include "platform.h"
#include "seed_frontend.h"
#include "source_encoding.h"
#include "tool_analysis.h"
#include "typecheck.h"

namespace {

void print_usage(const std::string &program) {
    std::fprintf(stderr,
                 "usage: %s lint [--format=text|json] "
                 "[--frontend=cpp|seed] "
                 "[--typecheck=off|loose|warn|strict] "
                 "[-k|--keep-going] [--no-keep-going] "
                 "[-I dir] [--encoding name] <file|->\n",
                 program.c_str());
}

std::string json_escape(const std::string &text) {
    std::string out;
    out.reserve(text.size() + 2);
    for (unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    return out;
}

const char *severity_name(DiagnosticSeverity severity) {
    switch (severity) {
        case DiagnosticSeverity::Error: return "error";
        case DiagnosticSeverity::Warning: return "warning";
        case DiagnosticSeverity::Information: return "information";
        case DiagnosticSeverity::Hint: return "hint";
    }
    return "error";
}

void print_json(const std::vector<diagnostic_record> &records) {
    std::fputs("{\"diagnostics\":[", stdout);
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (i)
            std::fputc(',', stdout);
        const diagnostic_record &d = records[i];
        std::fprintf(stdout,
                     "{\"file\":\"%s\",\"line\":%d,\"column\":%d,"
                     "\"byteOffset\":%zu,\"utf16Offset\":%zu,"
                     "\"severity\":\"%s\",\"code\":\"%s\","
                     "\"category\":\"%s\",\"message\":\"%s\","
                     "\"related\":[",
                     json_escape(d.source).c_str(), d.line, d.column,
                     d.byte_offset, d.utf16_offset,
                     severity_name(d.severity),
                     json_escape(d.code).c_str(),
                     json_escape(d.category).c_str(),
                     json_escape(d.message).c_str());
        for (std::size_t j = 0; j < d.related.size(); ++j) {
            if (j)
                std::fputc(',', stdout);
            const diagnostic_related &r = d.related[j];
            std::fprintf(stdout,
                         "{\"file\":\"%s\",\"line\":%d,\"column\":%d,"
                         "\"byteOffset\":%zu,\"utf16Offset\":%zu,"
                         "\"message\":\"%s\"}",
                         json_escape(r.source).c_str(), r.line, r.column,
                         r.byte_offset, r.utf16_offset,
                         json_escape(r.message).c_str());
        }
        std::fputs("]}", stdout);
    }
    std::fputs("]}\n", stdout);
    std::fflush(stdout);
}

struct lint_options {
    std::string source;
    std::string encoding;
    std::vector<std::string> package_dirs;
    ski::typecheck::Mode typecheck_mode = ski::typecheck::Mode::Warn;
    frontend_kind frontend = frontend_kind::cpp;
    bool json = false;
    bool keep_going = true;
    bool have_source = false;
};

bool parse_mode_value(const std::string &program, const std::string &value,
                      ski::typecheck::Mode &mode) {
    if (!ski::typecheck::parse_mode(value.c_str(), mode)) {
        std::fprintf(stderr, "%s: invalid --typecheck value '%s'\n",
                     program.c_str(), value.c_str());
        return false;
    }
    return true;
}

bool parse_options(const std::vector<std::string> &args,
                   const std::string &program, lint_options &options) {
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "-I" || arg == "--package-path") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return false;
            }
            options.package_dirs.push_back(args[++i]);
        } else if (arg.starts_with("-I") && arg.size() > 2) {
            options.package_dirs.push_back(arg.substr(2));
        } else if (arg.starts_with("--package-path=")) {
            options.package_dirs.push_back(arg.substr(15));
        } else if (arg == "--encoding") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                print_usage(program);
                return false;
            }
            options.encoding = args[++i];
        } else if (arg.starts_with("--encoding=")) {
            options.encoding = arg.substr(11);
            if (options.encoding.empty()) {
                print_usage(program);
                return false;
            }
        } else if (arg == "--frontend") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return false;
            }
            std::string error;
            if (!frontend_parse_kind(args[++i], options.frontend, error)) {
                std::fprintf(stderr, "%s: %s\n", program.c_str(),
                             error.c_str());
                return false;
            }
        } else if (arg.starts_with("--frontend=")) {
            std::string error;
            if (!frontend_parse_kind(arg.substr(11), options.frontend,
                                     error)) {
                std::fprintf(stderr, "%s: %s\n", program.c_str(),
                             error.c_str());
                return false;
            }
        } else if (arg == "--typecheck") {
            if (i + 1 >= args.size() ||
                !parse_mode_value(program, args[++i],
                                  options.typecheck_mode)) {
                print_usage(program);
                return false;
            }
        } else if (arg.starts_with("--typecheck=")) {
            if (!parse_mode_value(program, arg.substr(12),
                                  options.typecheck_mode))
                return false;
        } else if (arg == "--format") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return false;
            }
            const std::string value = args[++i];
            if (value == "json")
                options.json = true;
            else if (value == "text")
                options.json = false;
            else {
                std::fprintf(stderr, "%s: invalid --format value '%s'\n",
                             program.c_str(), value.c_str());
                return false;
            }
        } else if (arg.starts_with("--format=")) {
            const std::string value = arg.substr(9);
            if (value == "json")
                options.json = true;
            else if (value == "text")
                options.json = false;
            else {
                std::fprintf(stderr, "%s: invalid --format value '%s'\n",
                             program.c_str(), value.c_str());
                return false;
            }
        } else if (arg == "-k" || arg == "--keep-going") {
            options.keep_going = true;
        } else if (arg == "--no-keep-going") {
            options.keep_going = false;
        } else if (arg == "-" || (!arg.empty() && arg[0] != '-')) {
            if (options.have_source) {
                print_usage(program);
                return false;
            }
            options.source = arg;
            options.have_source = true;
        } else {
            print_usage(program);
            return false;
        }
    }
    if (!options.have_source) {
        print_usage(program);
        return false;
    }
    return true;
}

bool read_source(const lint_options &options, std::string &source,
                 std::string &error) {
    if (options.source == "-") {
        char buffer[8192];
        while (true) {
            std::size_t count = std::fread(buffer, 1, sizeof(buffer), stdin);
            source.append(buffer, count);
            if (count < sizeof(buffer))
                return !std::ferror(stdin);
        }
    }
    return load_source_file(options.source, options.encoding, source, error);
}

std::string unique_temp_suffix() {
    static std::atomic<unsigned long long> counter{0};
    const auto now = std::chrono::steady_clock::now()
                         .time_since_epoch()
                         .count();
    return std::to_string(now) + "-" +
           std::to_string(counter.fetch_add(1));
}

bool filtered_diagnostics(
    const seed_frontend_diagnostics &diags,
    ski::typecheck::Mode mode,
    std::vector<diagnostic_record> &records, int &error_count) {
    records.clear();
    error_count = 0;
    for (const diagnostic_record &record : diags.records) {
        if (mode == ski::typecheck::Mode::Off) {
            const bool hard_parse_error =
                record.code.rfind("LEX", 0) == 0 ||
                record.code.rfind("PAR", 0) == 0 ||
                record.code.rfind("RNT", 0) == 0;
            if (!hard_parse_error)
                continue;
        }
        records.push_back(record);
        if (record.severity == DiagnosticSeverity::Error)
            ++error_count;
    }
    return true;
}

int run_seed_lint(const lint_options &options, const std::string &source,
                  const std::string &program) {
    namespace fs = std::filesystem;
    std::string input_path = options.source;
    fs::path temp_path;
    std::string source_from;
    bool remove_temp = false;
    const bool needs_temp =
        options.source == "-" || !options.encoding.empty();
    if (needs_temp) {
        fs::path base_dir;
        if (options.source != "-") {
            base_dir = ski::path_from_utf8(options.source).parent_path();
        }
        if (base_dir.empty()) {
            std::error_code ec;
            base_dir = fs::current_path(ec);
            if (ec)
                base_dir = fs::path(".");
        }
        temp_path = base_dir /
                    (".ski-seed-lint-" + unique_temp_suffix() + ".ski");
        std::string write_error;
        if (!platform_write_file(ski::path_to_utf8(temp_path), source,
                                 false, write_error)) {
            std::fprintf(stderr, "%s: cannot write temporary source: %s\n",
                         program.c_str(), write_error.c_str());
            return 2;
        }
        remove_temp = true;
        input_path = ski::path_to_utf8(temp_path);
        source_from = input_path;
    }

    seed_frontend_run_result run;
    std::vector<std::string> driver_args = {input_path};
    const bool ran = seed_frontend_run(driver_args, "lint",
                                       options.package_dirs, run);
    if (remove_temp) {
        std::error_code ec;
        fs::remove(temp_path, ec);
    }
    if (!ran) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     run.error.c_str());
        return 2;
    }

    seed_frontend_diagnostics parsed;
    std::string parse_error;
    if (!seed_frontend_parse_diagnostics(
            run.stdout_text, source_from,
            source_from.empty() ? std::string() : options.source, parsed,
            parse_error)) {
        if (!run.stderr_text.empty())
            std::fprintf(stderr, "%s\n", run.stderr_text.c_str());
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     parse_error.c_str());
        return 2;
    }

    std::vector<diagnostic_record> records;
    int error_count = 0;
    filtered_diagnostics(parsed, options.typecheck_mode, records,
                         error_count);
    if (options.json)
        print_json(records);
    else
        print_seed_diagnostics_text(records);
    return error_count > 0 ? 1 : 0;
}

} // namespace

int run_lint_tool(const std::vector<std::string> &args,
                  const std::string &program) {
    lint_options options;
    std::string frontend_error;
    if (!frontend_default_kind(options.frontend, frontend_error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     frontend_error.c_str());
        return 2;
    }
    if (!parse_options(args, program, options))
        return 2;

    std::string source;
    std::string read_error;
    if (!read_source(options, source, read_error)) {
        std::fprintf(stderr, "%s: %s\n", options.source.c_str(),
                     read_error.c_str());
        return 2;
    }
    if (options.frontend == frontend_kind::seed)
        return run_seed_lint(options, source, program);

    analysis_options analysis;
    analysis.source_name = options.source;
    analysis.encoding = options.encoding;
    analysis.package_dirs = options.package_dirs;
    analysis.typecheck_mode = options.typecheck_mode;
    analysis.keep_going = options.keep_going;
    analysis.suppress_text = options.json;
    analysis.collect_symbols = false;
    analysis.collect_types = false;

    analysis_result result = analyze_source_text(source, analysis);

    if (options.json)
        print_json(result.diagnostics);

    if (result.error_count == 2)
        return 2;
    return result.error_count > 0 ? 1 : 0;
}
