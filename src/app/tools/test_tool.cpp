#include "test_tool.h"

#include "path.h"
#include "platform.h"

#include <uv.h>

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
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
    bool update_snapshots = false;
};

void print_test_usage(const std::string &program) {
    std::fprintf(
        stderr,
        "usage: %s test [options] [path ...]\n"
        "  --filter PATTERN   only run files whose path contains PATTERN\n"
        "  --timeout MS       hard per-file timeout, kills the child "
        "(default 60000)\n"
        "  --jobs N           run up to N test files concurrently "
        "(default 1)\n"
        "  --format FMT       text, tap, json or junit (default text)\n"
        "  --update-snapshots let tests rewrite their snapshot files\n"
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

constexpr std::size_t kMaxOutput = 8u * 1024u * 1024u;

struct process_run {
    uv_process_t process{};
    uv_pipe_t out{};
    uv_pipe_t err{};
    uv_timer_t timer{};
    std::string output;
    std::size_t index = 0;
    int exit_status = -1;
    int term_signal = 0;
    bool exited = false;
    bool timed_out = false;
    bool done = false;
    bool accounted = false;
    bool timer_closed = false;
    bool out_closed = false;
    bool err_closed = false;
    /* 0: waiting for exit or the main deadline; 1: grace after exit/kill. */
    int timer_stage = 0;
#ifdef _WIN32
    HANDLE job = nullptr;
#endif
};

bool pipes_open(const process_run *run) {
    return !run->out_closed || !run->err_closed;
}

void alloc_buffer(uv_handle_t *, std::size_t suggested, uv_buf_t *buf) {
    const std::size_t size = suggested ? suggested : 4096;
    char *data = (char *)std::malloc(size);
    *buf = uv_buf_init(data, (unsigned)size);
}

void close_timer(process_run *run);
void maybe_finish(process_run *run);

void close_pipe(uv_stream_t *stream, process_run *run) {
    if (stream == (uv_stream_t *)&run->out) {
        if (run->out_closed)
            return;
        run->out_closed = true;
    } else {
        if (run->err_closed)
            return;
        run->err_closed = true;
    }
    uv_close((uv_handle_t *)stream, nullptr);
    if (!pipes_open(run))
        maybe_finish(run);
}

void on_read(uv_stream_t *stream, ssize_t nread, const uv_buf_t *buf) {
    process_run *run = (process_run *)stream->data;
    if (nread > 0 && run->output.size() < kMaxOutput) {
        const std::size_t room = kMaxOutput - run->output.size();
        run->output.append(buf->base,
                           std::min((std::size_t)nread, room));
    }
    if (nread < 0)
        close_pipe(stream, run);
    if (buf->base)
        std::free(buf->base);
}

void close_timer(process_run *run) {
    if (run->timer_closed)
        return;
    uv_timer_stop(&run->timer);
    uv_close((uv_handle_t *)&run->timer, nullptr);
    run->timer_closed = true;
}

void kill_run(process_run *run) {
#ifdef _WIN32
    if (run->job) {
        TerminateJobObject(run->job, 1);
        return;
    }
    uv_process_kill(&run->process, SIGKILL);
#else
    const int pid = (int)run->process.pid;
    if (pid > 0) {
        /* The child made itself a process-group leader, so this also reaches
         * anything it spawned. */
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
    }
#endif
}

void on_timer(uv_timer_t *timer) {
    process_run *run = (process_run *)timer->data;
    if (run->timer_stage == 0) {
        if (!run->exited) {
            run->timed_out = true;
            kill_run(run);
        }
        run->timer_stage = 1;
        uv_timer_start(timer, on_timer, 1000, 0);
        return;
    }
    /* Grace expired: a descendant may still hold the inherited pipe ends. */
    if (!run->out_closed)
        close_pipe((uv_stream_t *)&run->out, run);
    if (!run->err_closed)
        close_pipe((uv_stream_t *)&run->err, run);
    maybe_finish(run);
    close_timer(run);
}

void on_exit(uv_process_t *process, int64_t exit_status, int term_signal) {
    process_run *run = (process_run *)process->data;
    run->exit_status = (int)exit_status;
    run->term_signal = term_signal;
    run->exited = true;
    uv_close((uv_handle_t *)process, nullptr);
    if (pipes_open(run)) {
        if (!run->timer_closed && run->timer_stage == 0) {
            run->timer_stage = 1;
            uv_timer_start(&run->timer, on_timer, 1000, 0);
        }
    } else {
        maybe_finish(run);
    }
}

void maybe_finish(process_run *run) {
    if (run->done || !run->exited || pipes_open(run))
        return;
    run->done = true;
    close_timer(run);
#ifdef _WIN32
    if (run->job) {
        /* Kill-on-close reaps any descendant that outlived the child. */
        CloseHandle(run->job);
        run->job = nullptr;
    }
#endif
}

bool start_run(uv_loop_t *loop, process_run *run, const std::string &file,
               long long timeout_ms, bool update_snapshots,
               std::string &error) {
    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = "ski";

    run->process.data = run;
    run->out.data = run;
    run->err.data = run;
    run->timer.data = run;
    uv_pipe_init(loop, &run->out, 0);
    uv_pipe_init(loop, &run->err, 0);
    uv_timer_init(loop, &run->timer);

    std::vector<std::string> storage = {executable, "--test-isolate"};
    if (update_snapshots)
        storage.push_back("--test-update-snapshots");
    storage.push_back(file);
    std::vector<char *> argv;
    argv.reserve(storage.size() + 1);
    for (std::string &item : storage)
        argv.push_back(item.data());
    argv.push_back(nullptr);

    uv_stdio_container_t stdio[3];
    stdio[0].flags = UV_IGNORE;
    stdio[1].flags = (uv_stdio_flags)(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
    stdio[1].data.stream = (uv_stream_t *)&run->out;
    stdio[2].flags = (uv_stdio_flags)(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
    stdio[2].data.stream = (uv_stream_t *)&run->err;

    uv_process_options_t options = {};
    options.file = executable.c_str();
    options.args = argv.data();
    options.exit_cb = on_exit;
    options.stdio_count = 3;
    options.stdio = stdio;

    if (uv_spawn(loop, &run->process, &options) != 0) {
        uv_close((uv_handle_t *)&run->out, nullptr);
        uv_close((uv_handle_t *)&run->err, nullptr);
        uv_close((uv_handle_t *)&run->timer, nullptr);
        run->out_closed = true;
        run->err_closed = true;
        run->timer_closed = true;
        run->done = true;
        error = "cannot run " + file;
        return false;
    }
#ifdef _WIN32
    run->job = CreateJobObjectW(nullptr, nullptr);
    if (run->job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
        info.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(run->job, JobObjectExtendedLimitInformation,
                                &info, sizeof info);
        HANDLE process_handle =
            OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE,
                        (DWORD)run->process.pid);
        if (process_handle) {
            AssignProcessToJobObject(run->job, process_handle);
            CloseHandle(process_handle);
        }
    }
#endif
    uv_read_start((uv_stream_t *)&run->out, alloc_buffer, on_read);
    uv_read_start((uv_stream_t *)&run->err, alloc_buffer, on_read);
    if (timeout_ms > 0)
        uv_timer_start(&run->timer, on_timer, (uint64_t)timeout_ms, 0);
    return true;
}

bool reports_result(const std::string &output) {
    return output.find("ok: ") != std::string::npos ||
           output.find("failed: ") != std::string::npos;
}

std::string json_escape(const std::string &text) {
    std::string out;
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
                    std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                    out += buffer;
                } else {
                    out.push_back((char)c);
                }
                break;
        }
    }
    return out;
}

std::string xml_escape(const std::string &text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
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
        } else if (arg == "--update-snapshots") {
            options.update_snapshots = true;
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
    if (options.format != "text" && options.format != "tap" &&
        options.format != "json" && options.format != "junit") {
        std::fprintf(stderr, "%s: unsupported test format: %s\n",
                     program.c_str(), options.format.c_str());
        return 2;
    }
    if (options.jobs < 1) {
        std::fprintf(stderr, "%s: --jobs must be at least 1\n",
                     program.c_str());
        return 2;
    }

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

    struct test_result {
        std::string path;
        bool ok = false;
        bool timed_out = false;
        int status = -1;
        std::string output;
    };
    uv_loop_t loop;
    if (uv_loop_init(&loop) != 0) {
        std::fprintf(stderr, "%s: cannot initialize event loop\n",
                     program.c_str());
        return 2;
    }
    std::vector<test_result> results(files.size());
    for (std::size_t i = 0; i < files.size(); ++i)
        results[i].path = files[i];

    /* At most `jobs` child processes run at once on one event loop. */
    std::vector<std::unique_ptr<process_run>> runs;
    runs.reserve(files.size());
    const std::size_t jobs = (std::size_t)options.jobs;
    std::size_t next = 0;
    std::size_t active = 0;
    std::size_t finished = 0;
    while (finished < files.size()) {
        while (active < jobs && next < files.size()) {
            auto run = std::make_unique<process_run>();
            run->index = next;
            std::string error;
            if (!start_run(&loop, run.get(), files[next],
                           options.timeout_ms, options.update_snapshots,
                           error)) {
                results[next].status = -1;
                results[next].output = error;
                run->done = true;
            }
            runs.push_back(std::move(run));
            ++next;
            ++active;
        }
        for (auto &run : runs) {
            if (!run->done || run->accounted)
                continue;
            run->accounted = true;
            if (active > 0)
                --active;
            ++finished;
            test_result &result = results[run->index];
            result.output = std::move(run->output);
            result.timed_out = run->timed_out;
            if (run->timed_out)
                result.status = 124;
            else if (run->exit_status >= 0)
                result.status = run->exit_status;
            else if (run->term_signal != 0)
                result.status = 128 + run->term_signal;
            else
                result.status = -1;
            result.ok = result.status == 0 && reports_result(result.output);
        }
        if (finished == files.size())
            break;
        uv_run(&loop, UV_RUN_ONCE);
    }
    uv_run(&loop, UV_RUN_DEFAULT);
    uv_loop_close(&loop);

    std::size_t passed = 0;
    std::size_t failed = 0;
    for (const test_result &result : results) {
        if (result.ok)
            ++passed;
        else
            ++failed;
    }

    if (options.format == "json") {
        std::printf("{\"passed\":%zu,\"failed\":%zu,\"files\":[", passed,
                    failed);
        for (std::size_t i = 0; i < results.size(); ++i) {
            const test_result &result = results[i];
            if (i)
                std::printf(",");
            std::printf(
                "{\"path\":\"%s\",\"ok\":%s,\"timeout\":%s,\"exit\":%d,"
                "\"output\":\"%s\"}",
                json_escape(result.path).c_str(),
                result.ok ? "true" : "false",
                result.timed_out ? "true" : "false", result.status,
                json_escape(result.output).c_str());
        }
        std::printf("]}\n");
        return failed == 0 ? 0 : 1;
    }
    if (options.format == "junit") {
        std::printf("<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n");
        std::printf("<testsuites><testsuite name=\"ski\" tests=\"%zu\" "
                    "failures=\"%zu\">\n",
                    results.size(), failed);
        for (const test_result &result : results) {
            std::printf("  <testcase classname=\"ski\" name=\"%s\">",
                        xml_escape(result.path).c_str());
            if (result.ok) {
                std::printf("</testcase>\n");
                continue;
            }
            if (result.timed_out) {
                std::printf("<failure message=\"timeout\">%s</failure>"
                            "</testcase>\n",
                            xml_escape(result.output).c_str());
            } else {
                std::printf("<failure message=\"exit %d\">%s</failure>"
                            "</testcase>\n",
                            result.status,
                            xml_escape(result.output).c_str());
            }
        }
        std::printf("</testsuite></testsuites>\n");
        return failed == 0 ? 0 : 1;
    }

    const bool tap = options.format == "tap";
    if (tap)
        std::printf("TAP version 13\n");
    for (std::size_t i = 0; i < results.size(); ++i) {
        const test_result &result = results[i];
        if (tap) {
            std::printf("%s %zu - %s\n", result.ok ? "ok" : "not ok", i + 1,
                        result.path.c_str());
        } else if (result.ok) {
            std::printf("ok   %s\n", result.path.c_str());
        } else if (result.timed_out) {
            std::printf("FAIL %s (timeout)\n", result.path.c_str());
        } else {
            std::printf("FAIL %s (exit %d)\n", result.path.c_str(),
                        result.status);
        }
        if (!result.ok && !result.output.empty() && !tap)
            std::printf("%s\n", result.output.c_str());
        if (result.ok && !tap && !result.output.empty())
            std::printf("     %s\n", result.output.c_str());
    }
    if (tap)
        std::printf("1..%zu\n", results.size());
    std::printf("%zu passed, %zu failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
