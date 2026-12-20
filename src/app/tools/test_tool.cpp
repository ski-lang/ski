#include "test_tool.h"

#include "path.h"
#include "platform.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

struct test_options {
    std::vector<std::string> paths;
    std::string filter;
    std::string format = "text";
    long long timeout_ms = 60000;
    long long jobs = 1;
    bool list = false;
};

void print_test_usage(const std::string &program) {
    std::fprintf(
        stderr,
        "usage: %s test [options] [path ...]\n"
        "  --filter PATTERN   only run files whose path contains PATTERN\n"
        "  --timeout MS       per-file execution budget (default 60000)\n"
        "  --jobs N           accepted for compatibility; runs sequentially\n"
        "  --format text|tap  output format (default text)\n"
        "  --list             list discovered test files and exit\n",
        program.c_str());
}

bool starts_with(const std::string &text, const std::string &prefix) {
    return text.size() >= prefix.size() &&
           text.compare(0, prefix.size(), prefix) == 0;
}

bool ends_with(const std::string &text, const std::string &suffix) {
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(),
                        suffix) == 0;
}

bool is_test_file(const fs::path &path) {
    const std::string name = ski::path_to_utf8(path.filename());
    return ends_with(name, "_test.ski") || starts_with(name, "test_");
}

void collect_tests(const fs::path &root, std::vector<std::string> &out) {
    std::error_code ec;
    if (!fs::exists(root, ec))
        return;
    if (fs::is_regular_file(root, ec)) {
        out.push_back(ski::path_to_utf8(root));
        return;
    }
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        const fs::path entry = it->path();
        if (it->is_directory(ec)) {
            const std::string name = ski::path_to_utf8(entry.filename());
            if (name == ".git" || name == ".cache" ||
                starts_with(name, "build"))
                it.disable_recursion_pending();
        } else if (it->is_regular_file(ec) && is_test_file(entry)) {
            out.push_back(ski::path_to_utf8(entry));
        }
        it.increment(ec);
    }
}

std::string shell_quote(const std::string &value) {
#ifdef _WIN32
    std::string quoted = "\"";
    for (char c : value) {
        if (c == '"')
            quoted += "\\\"";
        else
            quoted.push_back(c);
    }
    quoted += "\"";
    return quoted;
#else
    std::string quoted = "'";
    for (char c : value) {
        if (c == '\'')
            quoted += "'\\''";
        else
            quoted.push_back(c);
    }
    quoted += "'";
    return quoted;
#endif
}

bool run_test_file(const std::string &file, long long timeout_ms,
                   std::string &output, int &status, std::string &error) {
    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = "ski";
    std::string command = shell_quote(executable) + " " + shell_quote(file);
    /* Keep the child's diagnostics with its report. */
    command += " 2>&1";

    std::vector<std::pair<std::string, std::string>> env;
    if (timeout_ms > 0)
        env.emplace_back("SKI_EXEC_BUDGET_MS", std::to_string(timeout_ms));
    if (!platform_run_command(command, env, output, status)) {
        error = "cannot run " + file;
        return false;
    }
    return true;
}

bool reports_result(const std::string &output) {
    return output.find("ok: ") != std::string::npos ||
           output.find("failed: ") != std::string::npos;
}

} // namespace

int run_test_tool(const std::vector<std::string> &args,
                  const std::string &program) {
    test_options options;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string &arg = args[i];
        auto next_value = [&](std::string &value) {
            if (i + 1 >= args.size())
                return false;
            value = args[++i];
            return true;
        };
        if (arg == "--list") {
            options.list = true;
        } else if (arg == "--filter") {
            if (!next_value(options.filter)) {
                print_test_usage(program);
                return 2;
            }
        } else if (starts_with(arg, "--filter=")) {
            options.filter = arg.substr(9);
        } else if (arg == "--timeout") {
            std::string value;
            if (!next_value(value)) {
                print_test_usage(program);
                return 2;
            }
            options.timeout_ms = std::atoll(value.c_str());
        } else if (starts_with(arg, "--timeout=")) {
            options.timeout_ms = std::atoll(arg.c_str() + 10);
        } else if (arg == "--jobs") {
            std::string value;
            if (!next_value(value)) {
                print_test_usage(program);
                return 2;
            }
            options.jobs = std::atoll(value.c_str());
        } else if (starts_with(arg, "--jobs=")) {
            options.jobs = std::atoll(arg.c_str() + 7);
        } else if (arg == "--format") {
            if (!next_value(options.format)) {
                print_test_usage(program);
                return 2;
            }
        } else if (starts_with(arg, "--format=")) {
            options.format = arg.substr(9);
        } else if (arg == "-h" || arg == "--help") {
            print_test_usage(program);
            return 0;
        } else if (starts_with(arg, "-")) {
            std::fprintf(stderr, "%s: unknown test option: %s\n",
                         program.c_str(), arg.c_str());
            print_test_usage(program);
            return 2;
        } else {
            options.paths.push_back(arg);
        }
    }
    if (options.format != "text" && options.format != "tap") {
        std::fprintf(stderr, "%s: unsupported test format: %s\n",
                     program.c_str(), options.format.c_str());
        return 2;
    }
    if (options.jobs > 1)
        std::fprintf(stderr,
                     "%s: --jobs is accepted but tests run sequentially\n",
                     program.c_str());

    std::vector<fs::path> roots;
    if (options.paths.empty()) {
        const fs::path tests = ski::path_from_utf8("tests");
        std::error_code ec;
        roots.push_back(fs::exists(tests, ec) ? tests
                                             : ski::path_from_utf8("."));
    } else {
        for (const std::string &path : options.paths)
            roots.push_back(ski::path_from_utf8(path));
    }

    std::vector<std::string> files;
    for (const fs::path &root : roots)
        collect_tests(root, files);
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    if (!options.filter.empty()) {
        files.erase(
            std::remove_if(files.begin(), files.end(),
                           [&](const std::string &file) {
                               return file.find(options.filter) ==
                                      std::string::npos;
                           }),
            files.end());
    }
    if (files.empty()) {
        std::fprintf(stderr, "%s: no test files found\n", program.c_str());
        return 2;
    }
    if (options.list) {
        for (const std::string &file : files)
            std::printf("%s\n", file.c_str());
        return 0;
    }

    const bool tap = options.format == "tap";
    if (tap)
        std::printf("TAP version 13\n");
    std::size_t passed = 0;
    std::size_t failed = 0;
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::string &file = files[i];
        std::string output;
        int status = -1;
        std::string error;
        if (!run_test_file(file, options.timeout_ms, output, status, error)) {
            std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
            return 2;
        }
        const bool ok = status == 0 && reports_result(output);
        if (ok)
            ++passed;
        else
            ++failed;
        if (tap) {
            std::printf("%s %zu - %s\n", ok ? "ok" : "not ok", i + 1,
                        file.c_str());
        } else if (ok) {
            std::printf("ok   %s\n", file.c_str());
        } else {
            std::printf("FAIL %s (exit %d)\n", file.c_str(), status);
        }
        if (!ok && !output.empty()) {
            if (!tap)
                std::printf("%s\n", output.c_str());
        }
        if (ok && !tap && !output.empty())
            std::printf("     %s\n", output.c_str());
    }
    if (tap)
        std::printf("1..%zu\n", files.size());
    std::printf("%zu passed, %zu failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
