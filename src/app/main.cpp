#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "parser.hpp"
#include "parser_lock.h"
#include "builtins.h"
#include "compiler.h"
#include "ffi_bindgen.h"
#ifdef SKI_ENABLE_FFI
#include "ffi_check.h"
#endif
#include "diagnostics.h"
#include "error_report.h"
#include "eval.h"
#include "eval_context.h"
#include "eval_helpers.h"
#include "event_loop.h"
#include "fiber.h"
#include "gc.h"
#include "http.h"
#include "http2.h"
#include "log.h"
#include "native_async.h"
#include "net.h"
#include "package.h"
#include "path.h"
#include "platform.h"
#include "image_store.h"
#include "native_provider.h"
#include "packed_image.h"
#include "process_spawn.h"
#include "refvalue.h"
#include "repl.h"
#include "runtime_context.h"
#include "runtime_state.h"
#include "scalar_contract.h"
#include "opt_stats.h"
#include "scopestack.h"
#include "source_encoding.h"
#include "startup_profile.h"
#include "structtype.h"
#include "task.h"
#include "thread_channel.h"
#include "typecheck.h"
#include "user_macros.h"
#include "vm.h"
#include "vm_internal.h"
#include "watch.h"

#include "tools/build_tool.h"
#include "tools/format_tool.h"
#include "tools/get_tool.h"
#include "tools/lex_tool.h"
#include "tools/lint_tool.h"
#include "tools/image_tool.h"
#include "tools/seed_frontend.h"
#include "tools/embed_tool.h"
#include "tools/lsp_tool.h"
#include "tools/test_tool.h"

#include <cstring>
#include <fstream>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

extern FILE *yyin;
extern int indent_count;

namespace {

/* Flush the shared startup profile when main returns, including early exits. */
struct startup_profile_guard {
    ~startup_profile_guard() { ski::startup_profile::finish(); }
};

#ifndef SKI_BUILD_VERSION
#define SKI_BUILD_VERSION "0.1.0"
#endif
#ifndef SKI_BUILD_JIT
#define SKI_BUILD_JIT 0
#endif

void print_version() {
#if defined(_WIN32)
  const char *os_name = "windows";
#elif defined(__APPLE__)
  const char *os_name = "macos";
#elif defined(__linux__)
  const char *os_name = "linux";
#else
  const char *os_name = "unknown";
#endif
#if defined(__x86_64__) || defined(_M_X64)
  const char *arch_name = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  const char *arch_name = "arm64";
#else
  const char *arch_name = "unknown";
#endif
  std::printf("ski %s (%s-%s, jit=%s)\n", SKI_BUILD_VERSION, os_name,
              arch_name, SKI_BUILD_JIT ? "on" : "off");
}

} // namespace

static struct value_t *runtime_call(struct value_t *callee,
                                    std::vector<struct value_t *> args) {
    return call_value_args(callee, std::move(args));
}

static struct value_t *runtime_call_builtin(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin(functype, args);
}

static struct value_t *runtime_call_builtin_raw(
    int functype, const std::vector<struct value_t *> &args) {
    return call_builtin_raw(functype, args);
}

static std::string seed_temp_suffix() {
    static std::atomic<unsigned long long> counter{0};
    const auto now = std::chrono::steady_clock::now()
                         .time_since_epoch()
                         .count();
    return std::to_string(now) + "-" +
           std::to_string(counter.fetch_add(1));
}

static std::string seed_shell_quote(const std::string &value) {
#ifdef _WIN32
    const bool needs_quotes =
        value.empty() ||
        value.find_first_of(" \t\"") != std::string::npos;
    if (!needs_quotes)
        return value;
    std::string quoted = "\"";
    std::size_t backslashes = 0;
    for (char c : value) {
        if (c == '\\') {
            ++backslashes;
        } else if (c == '"') {
            quoted.append(backslashes * 2 + 1, '\\');
            quoted.push_back('"');
            backslashes = 0;
        } else {
            quoted.append(backslashes, '\\');
            backslashes = 0;
            quoted.push_back(c);
        }
    }
    quoted.append(backslashes * 2, '\\');
    quoted.push_back('"');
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

static bool script_path_is_image(const std::string &path) {
    if (path.empty() || path == "-")
        return false;
    std::ifstream probe(ski::path_from_utf8(path), std::ios::binary);
    char magic[6] = {};
    return probe.read(magic, sizeof(magic)) &&
           std::memcmp(magic, "SKIIMG", sizeof(magic)) == 0;
}

static int run_seed_frontend_script(const std::string &script_path,
                             const std::vector<std::string> &script_args,
                             const std::vector<std::string> &package_dirs,
                             const std::string &encoding,
                             const std::string &program) {
    namespace fs = std::filesystem;
    std::string source_path = script_path;
    fs::path temp_source;
    std::string source_from;
    std::string source_to;
    bool remove_source = false;
    std::error_code ec;
    if (script_path == "-") {
        std::string source;
        char buffer[8192];
        for (;;) {
            const std::size_t count =
                std::fread(buffer, 1, sizeof(buffer), stdin);
            source.append(buffer, count);
            if (count < sizeof(buffer))
                break;
        }
        fs::path base = fs::current_path(ec);
        if (ec)
            base = fs::path(".");
        temp_source = base /
                      (".ski-seed-stdin-" + seed_temp_suffix() + ".ski");
        std::string write_error;
        if (!platform_write_file(ski::path_to_utf8(temp_source), source,
                                 false, write_error)) {
            std::fprintf(stderr, "%s: cannot write temporary source: %s\n",
                         program.c_str(), write_error.c_str());
            return 2;
        }
        remove_source = true;
        source_path = ski::path_to_utf8(temp_source);
        source_from = source_path;
        source_to = "-";
    } else if (!encoding.empty()) {
        std::string converted;
        std::string read_error;
        if (!load_source_file(script_path, encoding, converted, read_error)) {
            std::fprintf(stderr, "%s: %s: %s\n", program.c_str(),
                         script_path.c_str(), read_error.c_str());
            return 2;
        }
        fs::path base = ski::path_from_utf8(script_path).parent_path();
        if (base.empty()) {
            base = fs::current_path(ec);
            if (ec)
                base = fs::path(".");
        }
        temp_source = base /
                      (".ski-seed-source-" + seed_temp_suffix() + ".ski");
        std::string write_error;
        if (!platform_write_file(ski::path_to_utf8(temp_source), converted,
                                 false, write_error)) {
            std::fprintf(stderr, "%s: cannot write temporary source: %s\n",
                         program.c_str(), write_error.c_str());
            return 2;
        }
        remove_source = true;
        source_path = ski::path_to_utf8(temp_source);
        source_from = source_path;
        source_to = script_path;
    }

    fs::path temp_dir = fs::temp_directory_path(ec);
    if (ec)
        temp_dir = fs::current_path(ec);
    const fs::path temp_image =
        temp_dir / ("ski-seed-run-" + seed_temp_suffix() + ".skim");
    const std::string temp_image_path = ski::path_to_utf8(temp_image);

    seed_frontend_run_result run;
    std::vector<std::string> driver_args = {source_path, temp_image_path};
    const bool ran = seed_frontend_run(driver_args, "build", package_dirs,
                                       run);
    if (remove_source) {
        fs::remove(temp_source, ec);
    }
    if (!ran) {
        fs::remove(temp_image, ec);
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     run.error.c_str());
        return 2;
    }
    seed_frontend_diagnostics parsed;
    std::string parse_error;
    const bool parsed_ok = seed_frontend_parse_diagnostics(
        run.stdout_text, source_from, source_to, parsed, parse_error);
    if (!parsed_ok) {
        fs::remove(temp_image, ec);
        if (!run.stderr_text.empty())
            std::fprintf(stderr, "%s\n", run.stderr_text.c_str());
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     parse_error.c_str());
        return run.status == 0 ? 2 : 1;
    }
    if (!parsed.records.empty())
        print_seed_diagnostics_text(parsed.records);
    if (parsed.error_count > 0 || run.status != 0) {
        if (!run.stderr_text.empty())
            std::fprintf(stderr, "%s\n", run.stderr_text.c_str());
        fs::remove(temp_image, ec);
        return 1;
    }

    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = program;
    std::string command = seed_shell_quote(executable);
    for (const std::string &dir : package_dirs) {
        command += " -I " + seed_shell_quote(dir);
    }
    command += " " + seed_shell_quote(temp_image_path);
    for (const std::string &arg : script_args)
        command += " " + seed_shell_quote(arg);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"SKI_FRONTEND", "cpp"},
    };
    int status = -1;
    const bool started =
        platform_run_command_status(command, env, status);
    fs::remove(temp_image, ec);
    if (!started) {
        std::fprintf(stderr, "%s: cannot start script process\n",
                     program.c_str());
        return 2;
    }
    return status;
}

void print_usage(const char *program) {
    std::fprintf(stderr,
                 "usage: %s [-i] [--vm|--no-vm] [--vm-stats] [--log-level trace|debug|info|warn|error] [--debug] [-I dir] "
                 "[--package-path dir] [--encoding name] "
                 "[--typecheck=off|loose|warn|strict] [--frontend=cpp|seed] "
                 "[--watch [--watch-dir dir]] "
                 "[-k|--keep-going] [script|-]\n"
                 "       %s lint [--format=text|json] [--frontend=cpp|seed] [options] <file|->\n"
                 "       %s image build [--compress] [--frontend=cpp|seed] [options] <entry> -o <image>\n"
                 "       %s image inspect [options] <image>\n"
                 "       %s image run <image> [args...]\n"
                 "       %s embed build [--entry <name>] [--compress] [options] <entry.ski> -o <image.skie>\n"
                 "       %s embed inspect [--json] <file.skie>\n"
                 "       %s embed pack <entry.ski|image.skie> -o <name> [--level=bytecode|native] [options]\n"
                 "       %s embed sdk <entry.ski|image.skie> -o <name> [--level=bytecode|native] [options]\n"
                 "       %s pack <entry|image> -o <executable>\n"
                 "       %s fmt [--check|-w|--write] [options] <file...|->\n"
                 "       %s lsp --stdio [--typecheck=off|loose|warn|strict] "
                 "[options]\n"
                 "       %s test [--filter pat] [--timeout ms] "
                 "[--format text|tap|json|junit] [--list] [path ...]\n"
                 "       %s get [-C dir] [--cache dir] [--offline] [--force] "
                 "<module/path>[@ver] ...\n"
                 "       %s build [-C dir] [--cache dir] "
                 "[<module/path>[@ver] ...]\n"
                 "       %s mod init [-C dir] [--force] [module/path]\n"
                 "       %s mod clean [-C dir] [--cache dir] [--dry-run] "
                 "[--force]\n"
                 "       %s mod download [-C dir] [--cache dir] [--offline] "
                 "[--force]\n"
                 "       %s mod verify [-C dir] [--cache dir]\n"
                 "       %s mod tidy [-C dir] [--cache dir] [--offline] "
                 "[--force]\n"
                 "       %s mod prune [-C dir] [--cache dir] [--dry-run] "
                 "[--all]\n"
                 "       the bytecode VM is enabled by default; "
                 "--no-vm selects the AST backend\n"
                 "       %s --version\n",
                 program, program, program, program, program, program, program,
                 program, program, program, program, program, program, program,
                 program, program, program, program, program, program, program,
                 program);
}

int main(int argc, char **argv) {
    ski::startup_profile::begin();
    startup_profile_guard startup;

    platform_init();
    platform_install_interrupt_handler();
    ski::startup_profile::mark("platform_init");

    ski::typecheck::Mode typecheck_mode = ski::typecheck::Mode::Warn;
    if (const char *env_mode = std::getenv("SKI_TYPECHECK")) {
        ski::typecheck::Mode parsed;
        if (ski::typecheck::parse_mode(env_mode, parsed))
            typecheck_mode = parsed;
        else
            std::fprintf(stderr,
                         "ski: invalid SKI_TYPECHECK value '%s'; "
                         "using warn\n",
                         env_mode);
    }
    ski::typecheck::set_mode(typecheck_mode);
    ski::startup_profile::mark("typecheck_setup");

    struct ski_context runtime_hooks = {runtime_call,
                                          runtime_call_builtin,
                                          runtime_call_builtin_raw,
                                          runtime_error_report};
    ski::native_async::install(&runtime_hooks);
    ski_context_set(&runtime_hooks);
    /* The exec host calls the compiler through a seam; this CLI links the
     * frontend, so install its entry points. */
    install_frontend_source_hooks();
    ski::startup_profile::mark("runtime_hooks");

    std::string module_error;
    if (!builtins_register_modules(module_error)) {
        std::fprintf(stderr, "ski: %s\n", module_error.c_str());
        return 1;
    }
    ski::startup_profile::mark("builtin_modules");

    std::vector<std::string> args = platform_command_line_args(argc, argv);
    ski::startup_profile::mark("command_line");

    /* A packed executable ignores the command line as a CLI; its arguments
     * belong to the embedded script. */
    ski::app::packed_image packed_image;
    const bool packed = packed_image.open();
    const bool native_ipc_worker =
        args.size() > 1 && args[1] == "--ipc-native-worker";
    std::vector<std::string> packed_args;
    if (packed) {
        for (std::size_t i = 1; i < args.size(); ++i)
            packed_args.push_back(args[i]);
        args.resize(1);
    }
    if (args.size() > 1 &&
        (args[1] == "--version" || args[1] == "-V")) {
        print_version();
        return 0;
    }

    /* FFI flags need normalized UTF-8 argv on Windows, so handle them after
     * platform_command_line_args() rather than from the raw narrow argv. */
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--check-ffi") {
#ifdef SKI_ENABLE_FFI
            if (i + 2 >= args.size()) {
                std::fprintf(stderr,
                             "usage: ski --check-ffi <library> <manifest>\n");
                return 2;
            }
            std::string check_error;
            int check_code = ffi_check::run_check(args[i + 1], args[i + 2],
                                                  check_error);
            if (check_code != 0 && !check_error.empty())
                std::fprintf(stderr, "ski: %s\n", check_error.c_str());
            return check_code;
#else
            std::fprintf(stderr, "ski: built without FFI support\n");
            return 2;
#endif
        }
        if (args[i] == "--ffi-gen") {
            std::vector<std::string> gen_args;
            for (std::size_t j = i + 1; j < args.size(); ++j)
                gen_args.push_back(args[j]);
            std::string gen_error;
            int code = ski::run_ffi_gen(gen_args, gen_error);
            if (code != 0 && !gen_error.empty())
                std::fprintf(stderr, "ski: %s\n", gen_error.c_str());
            return code;
        }
    }
    ski::startup_profile::mark("pre_scan");

    const char *program =
        args.empty() || args[0].empty() ? "ski" : args[0].c_str();

    /* Global `--frontend=cpp|seed` selects the opt-in seed frontend for the
     * tool subcommands (and overrides SKI_FRONTEND).  Per-tool flags and the
     * environment variable are handled by the tools themselves as well. */
    for (std::size_t i = 1; i < args.size();) {
        const std::string &arg = args[i];
        std::string value;
        bool matched = false;
        if (arg == "--frontend") {
            if (i + 1 >= args.size()) {
                std::fprintf(stderr, "%s: --frontend requires a value\n",
                             program);
                return 2;
            }
            value = args[i + 1];
            matched = true;
        } else if (arg.rfind("--frontend=", 0) == 0) {
            value = arg.substr(11);
            matched = true;
        }
        if (!matched)
            break;
        frontend_kind kind = frontend_kind::cpp;
        std::string error;
        if (!frontend_parse_kind(value, kind, error)) {
            std::fprintf(stderr, "%s: %s\n", program, error.c_str());
            return 2;
        }
        platform_set_env("SKI_FRONTEND", frontend_kind_name(kind));
        const bool separate_value = (arg == "--frontend");
        args.erase(args.begin() + (std::ptrdiff_t)i,
                   args.begin() +
                       (std::ptrdiff_t)(i + (separate_value ? 2 : 1)));
    }

    if (native_ipc_worker) {
        std::unique_ptr<ski::bc::store::application_image> worker_image;
        std::unique_ptr<ski::aot::native_provider> worker_provider;
        if (packed) {
            std::string image_error;
            worker_image =
                std::make_unique<ski::bc::store::application_image>();
            ski::bc::store::artifact_header expected;
            ski::bc::store::apply_runtime_profile(expected);
            expected.typecheck_mode =
                static_cast<std::uint32_t>(ski::typecheck::mode());
            if (!ski::bc::store::decode_image(
                    packed_image.view(), expected, *worker_image,
                    image_error)) {
                std::fprintf(stderr, "ski: %s\n", image_error.c_str());
                return 2;
            }
            ski::bc::store::install_active_image(*worker_image);
            ski::bc::store::set_active_image_path(std::string());
            if (!worker_image->native_provider.empty()) {
                worker_provider =
                    std::make_unique<ski::aot::native_provider>();
                if (!worker_provider->load_from_bytes(
                        worker_image->native_provider, image_error)) {
                    std::fprintf(stderr,
                                 "ski: cannot load native provider: %s\n",
                                 image_error.c_str());
                    return 2;
                }
                ski::aot::set_active_native_provider(worker_provider.get());
            }
        }
        std::string worker_error;
        const bool worker_ok =
            thread_native_worker_run(worker_error);
        ski_vm_shutdown();
        ski::aot::set_active_native_provider(nullptr);
        ski::bc::store::uninstall_active_image();
        if (!worker_ok) {
            std::fprintf(stderr, "ski: %s\n", worker_error.c_str());
            return 1;
        }
        return 0;
    }

    if (args.size() > 1 && args[1] == "get")
        return run_get_tool(args, program);
    if (args.size() > 1 && args[1] == "pack") {
        std::vector<std::string> pack_args{args[0], "image", "pack"};
        pack_args.insert(pack_args.end(), args.begin() + 2, args.end());
        return run_image_tool(pack_args, program);
    }
    if (args.size() > 1 && args[1] == "build")
        return run_build_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "init")
        return run_mod_init_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "clean")
        return run_mod_clean_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "download")
        return run_mod_download_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "verify")
        return run_mod_verify_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "tidy")
        return run_mod_tidy_tool(args, program);
    if (args.size() > 2 && args[1] == "mod" && args[2] == "prune")
        return run_mod_prune_tool(args, program);
    if (args.size() > 1 && args[1] == "mod") {
        print_usage(program);
        return 2;
    }
    if (args.size() > 1 && args[1] == "embed")
        return run_embed_tool(args, program);
    if (args.size() > 1 && args[1] == "lint")
        return run_lint_tool(args, program);
    if (args.size() > 1 && args[1] == "lex")
        return run_lex_tool(args, program);
    if (args.size() > 2 && args[1] == "image" && args[2] == "run") {
        /* `image run <file>` is the ordinary script path with an image
         * argument; drop the two words and fall through. */
        args.erase(args.begin() + 1, args.begin() + 3);
    } else if (args.size() > 1 && args[1] == "image") {
        return run_image_tool(args, program);
    }
    if (args.size() > 1 && args[1] == "fmt")
        return run_format_tool(args, program);
    if (args.size() > 1 && args[1] == "lsp")
        return run_lsp_tool(args, program);
    if (args.size() > 1 && args[1] == "test")
        return run_test_tool(args, program);

    std::string script_path;
    std::vector<std::string> package_dirs;
    std::vector<std::string> script_args;
    std::vector<std::string> watch_dirs;
    std::string source_encoding;
    std::string log_level;
    bool debug_logging = false;
    bool force_interactive = false;
    bool watch_mode = false;
    bool run_entry = false;
    std::size_t script_arg_index = args.size();

    for (size_t i = 1; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "-I" || arg == "--package-path") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            package_dirs.push_back(args[++i]);
        } else if (arg.starts_with("-I") && arg.size() > 2) {
            package_dirs.push_back(arg.substr(2));
        } else if (arg.starts_with("--package-path=")) {
            package_dirs.push_back(arg.substr(15));
        } else if (arg == "--watch") {
            watch_mode = true;
        } else if (arg == "--watch-dir") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            watch_dirs.push_back(args[++i]);
        } else if (arg.starts_with("--watch-dir=")) {
            const std::string dir = arg.substr(12);
            if (dir.empty()) {
                print_usage(program);
                return 2;
            }
            watch_dirs.push_back(dir);
        } else if (arg == "--encoding") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                print_usage(program);
                return 2;
            }
            source_encoding = args[++i];
        } else if (arg.starts_with("--encoding=")) {
            source_encoding = arg.substr(11);
            if (source_encoding.empty()) {
                print_usage(program);
                return 2;
            }
        } else if (arg == "-i") {
            force_interactive = true;
        } else if (arg == "--typecheck") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            ski::typecheck::Mode parsed;
            if (!ski::typecheck::parse_mode(args[++i].c_str(), parsed)) {
                std::fprintf(stderr,
                             "%s: invalid --typecheck value '%s'\n",
                             program, args[i].c_str());
                return 2;
            }
            typecheck_mode = parsed;
            ski::typecheck::set_mode(typecheck_mode);
        } else if (arg.starts_with("--typecheck=")) {
            std::string value = arg.substr(12);
            ski::typecheck::Mode parsed;
            if (!ski::typecheck::parse_mode(value.c_str(), parsed)) {
                std::fprintf(stderr,
                             "%s: invalid --typecheck value '%s'\n",
                             program, value.c_str());
                return 2;
            }
            typecheck_mode = parsed;
            ski::typecheck::set_mode(typecheck_mode);
        } else if (arg == "--vm") {
            ski_vm_set_enabled(true);
        } else if (arg == "--no-vm") {
#ifdef SKI_VM_ONLY
            std::fprintf(stderr,
                         "%s: --no-vm is unavailable in VM-only builds\n",
                         program);
            return 2;
#else
            ski_vm_set_enabled(false);
#endif
        } else if (arg == "--vm-stats") {
            ski_vm_set_stats(true);
        } else if (arg == "--debug") {
            debug_logging = true;
        } else if (arg == "--log-level") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                print_usage(program);
                return 2;
            }
            log_level = args[++i];
        } else if (arg.starts_with("--log-level=")) {
            log_level = arg.substr(12);
            if (log_level.empty()) {
                print_usage(program);
                return 2;
            }
        } else if (arg == "-k" || arg == "--keep-going") {
            g_keep_going = true;
        } else if (arg == "--run-entry") {
            run_entry = true;
        } else if (arg == "--test-isolate") {
            /* `ski test` runs each file in its own process group so a
             * timeout can terminate the whole tree. */
#ifndef _WIN32
            setpgid(0, 0);
#endif
        } else if (arg == "--test-update-snapshots") {
            thread_env_set("SKI_UPDATE_SNAPSHOTS", "1");
        } else if (arg == "-" || (!arg.empty() && arg[0] != '-')) {
            if (!script_path.empty()) {
                print_usage(program);
                return 2;
            }
            script_path = arg;
            script_arg_index = i;
            /* Everything after the script path belongs to the script. */
            for (size_t j = i + 1; j < args.size(); ++j)
                script_args.push_back(args[j]);
            break;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (packed) {
        script_path = platform_executable_path();
        script_args = std::move(packed_args);
    }
    ski::startup_profile::mark("arg_parse");

    if (!run_entry && !packed && !watch_mode) {
        frontend_kind selected = frontend_kind::cpp;
        std::string frontend_error;
        if (!frontend_default_kind(selected, frontend_error)) {
            std::fprintf(stderr, "%s: %s\n", program,
                         frontend_error.c_str());
            return 2;
        }
        if (selected == frontend_kind::seed) {
            if (script_path.empty()) {
                std::fprintf(stderr,
                             "%s: seed frontend does not support REPL yet\n",
                             program);
                return 2;
            }
            if (!script_path_is_image(script_path)) {
                return run_seed_frontend_script(
                    script_path, script_args, package_dirs,
                    source_encoding, program);
            }
        }
    }

    /* --log-level wins regardless of argument order; --debug is a shortcut
     * for --log-level debug.  Scripts can still override the level later. */
    if (!log_level.empty() || debug_logging) {
        const char *initial_level = log_level.empty() ? "debug"
                                                      : log_level.c_str();
        if (!log_set_default_level(initial_level)) {
            std::fprintf(stderr, "%s: invalid --log-level value '%s'\n",
                         program, initial_level);
            return 2;
        }
    }

    std::string executable = platform_executable_path();
    if (executable.empty())
        executable = program;

    if (watch_mode) {
        if (run_entry) {
            std::fprintf(stderr,
                         "%s: --watch cannot be combined with --run-entry\n",
                         program);
            return 2;
        }
        if (script_path.empty() || script_path == "-") {
            std::fprintf(stderr, "%s: --watch requires a script file\n",
                         program);
            return 2;
        }

        namespace fs = std::filesystem;
        auto absolute_path = [](const std::string &path) {
            std::error_code error;
            const fs::path result =
                fs::absolute(ski::path_from_utf8(path), error);
            return error ? ski::path_from_utf8(path) : result;
        };

        std::vector<std::string> watch_roots;
        auto add_root = [&watch_roots](const fs::path &path) {
            const std::string text =
                ski::path_to_utf8(path.lexically_normal());
            for (const std::string &existing : watch_roots) {
                if (existing == text)
                    return;
            }
            watch_roots.push_back(text);
        };

        fs::path script_dir = absolute_path(script_path).parent_path();
        if (script_dir.empty())
            script_dir = fs::current_path();
        add_root(script_dir);
        for (const std::string &dir : watch_dirs)
            add_root(absolute_path(dir));
        for (const std::string &dir : package_dirs) {
            std::error_code error;
            const fs::path path = absolute_path(dir);
            if (fs::is_directory(path, error))
                add_root(path);
        }

        std::vector<std::string> child_args;
        child_args.reserve(args.size());
        for (std::size_t i = 0; i < script_arg_index; ++i) {
            const std::string &arg = args[i];
            if (arg == "--watch")
                continue;
            if (arg == "--watch-dir") {
                ++i;
                continue;
            }
            if (arg.starts_with("--watch-dir="))
                continue;
            child_args.push_back(arg);
        }
        for (std::size_t i = script_arg_index; i < args.size(); ++i)
            child_args.push_back(args[i]);

        watch_options options;
        options.executable = executable;
        options.command = std::move(child_args);
        options.roots = std::move(watch_roots);
        const int watch_status = run_watch_mode(options);
        drain_finish();
        return watch_status;
    }

    sys_invocation_set(std::move(script_args), script_path,
                       std::move(executable));
    ski::startup_profile::mark("sys_invocation");

    source_encoding_set(source_encoding);
    if (run_entry) {
        if (!script_path.empty()) {
            print_usage(program);
            return 2;
        }
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        std::string request;
        char buffer[65536];
        for (;;) {
            std::size_t count = std::fread(buffer, 1, sizeof(buffer), stdin);
            if (count == 0)
                break;
            request.append(buffer, count);
        }
        std::string result;
        std::string error;
        const bool entry_ok =
            thread_run_entry_request(request, result, error);
        ski_vm_shutdown();
        if (!entry_ok) {
            std::fprintf(stderr, "ski: %s\n", error.c_str());
            return 1;
        }
        std::fwrite(result.data(), 1, result.size(), stdout);
        std::fflush(stdout);
        return 0;
    }
    package_configure(script_path, package_dirs);
    ski::startup_profile::mark("package_configure");
    diag_set_package_name("main");
    diag_set_module_name("");
    if (!script_path.empty() && script_path != "-")
        diag_set_source_name(script_path);
    ski::startup_profile::mark("runtime_config");

    std::string script_source;
    bool script_in_memory = false;
    ski::bc::store::application_image image_holder;
    std::unique_ptr<ski::aot::native_provider> native_holder;
    bool image_installed = false;
    bool stdin_is_tty = false;
    if (!script_path.empty()) {
        g_interactive = false;
    } else {
        stdin_is_tty = platform_stdin_is_tty();
        g_show_prompt = force_interactive || stdin_is_tty;
    }
    if (!script_path.empty()) {
        if (script_path != "-") {
            std::string source_error;
            bool is_image = packed;
            std::string image_storage;
            std::string_view image_bytes;
            if (packed) {
                image_bytes = packed_image.view();
            } else {
                std::ifstream probe(ski::path_from_utf8(script_path),
                                    std::ios::binary);
                char magic[6] = {};
                is_image = probe.read(magic, sizeof(magic)) &&
                           std::memcmp(magic, "SKIIMG", sizeof(magic)) == 0;
                if (is_image &&
                    !platform_read_file(script_path, image_storage,
                                        source_error)) {
                    std::fprintf(stderr, "%s: %s\n", script_path.c_str(),
                                 source_error.c_str());
                    return 2;
                }
                image_bytes = image_storage;
            }
            if (is_image) {
                ski::bc::store::artifact_header expected;
                ski::bc::store::apply_runtime_profile(expected);
                expected.typecheck_mode =
                    (std::uint32_t)ski::typecheck::mode();
                if (!ski::bc::store::decode_image(image_bytes, expected,
                                                 image_holder,
                                                 source_error)) {
                    std::fprintf(stderr, "%s: %s\n", script_path.c_str(),
                                 source_error.c_str());
                    return 2;
                }
                ski::bc::store::install_active_image(image_holder);
                ski::bc::store::set_active_image_path(
                    packed ? std::string() : script_path);
                image_installed = true;
                if (!image_holder.native_provider.empty()) {
                    native_holder =
                        std::make_unique<ski::aot::native_provider>();
                    std::string native_error;
                    const bool native_loaded = native_holder->load_from_bytes(
                        image_holder.native_provider, native_error);
                    if (std::getenv("SKI_AOT_DEBUG"))
                        std::fprintf(stderr,
                                     "[aot] provider %zu bytes loaded=%d%s%s\n",
                                     image_holder.native_provider.size(),
                                     (int)native_loaded,
                                     native_loaded ? "" : ": ",
                                     native_loaded ? ""
                                                   : native_error.c_str());
                    if (!native_loaded) {
                        std::fprintf(stderr,
                                     "%s: cannot load native provider: %s\n",
                                     script_path.c_str(),
                                     native_error.c_str());
                        return 2;
                    }
                    ski::aot::set_active_native_provider(
                        native_holder.get());
                }
                if (image_holder.entry.irs.empty() &&
                    image_holder.entry.source.empty()) {
                    std::fprintf(stderr,
                                 "%s: image has no entry payload\n",
                                 script_path.c_str());
                    return 2;
                }
                script_source = image_holder.entry.source;
                script_in_memory = true;
                diag_set_source_name(image_holder.entry.source_name);
            } else if (!load_source_file(script_path, source_encoding_get(),
                                         script_source, source_error)) {
                std::fprintf(stderr, "%s: %s\n", script_path.c_str(),
                             source_error.c_str());
                return 2;
            } else {
                script_in_memory = true;
            }
        }
    }
    ski::startup_profile::mark("source_load");

    eval_context context;
    set_active_eval_context(&context);
    eval_begin_root_defers();
    initscope();
    package_install_default_std();
    if (g_show_prompt)
        repl_history_load();
    if (script_in_memory)
        reset_scanner_state_memory(script_source.data(),
                                   script_source.size());
    ski::startup_profile::mark("eval_init");

    int status = 0;
    if (image_installed && !image_holder.entry.irs.empty()) {
        /* Entry statements recorded at image build time run in order. */
        for (std::string_view payload : image_holder.entry.irs) {
            std::shared_ptr<ski::bc::BytecodeIr> ir;
            std::string decode_error;
            if (!ski_vm_decode_ir_payload(payload, ir, decode_error)) {
                std::fprintf(stderr, "%s: %s\n", script_path.c_str(),
                             decode_error.c_str());
                status = 1;
                break;
            }
            if (native_holder) {
                const std::uint64_t entry_hash =
                    ski::aot::bytecode_ir_fingerprint(*ir);
                if (const ski_aot_entry *entry =
                        native_holder->find(entry_hash)) {
                    using entry_type = value_t *(*)(void *, value_t **);
                    if (std::getenv("SKI_AOT_DEBUG"))
                        std::fprintf(stderr, "[aot] entry native\n");
                    ski::aot::native_call_scope scope(ir.get(), nullptr, true);
                    value_t *native_value =
                        ((entry_type)entry->entry)(
                            native_holder->helpers(), nullptr);
                    freeval(native_value);
                    if (eval_control_pending())
                        eval_finish_statement_control();
                    maybe_collect_cycles();
                    if (diag_error_count() > 0 ||
                        context.runtime_error_count > 0 ||
                        sys_exit_requested())
                        break;
                    continue;
                }
                std::fprintf(stderr,
                             "%s: image entry has no native implementation\n",
                             script_path.c_str());
                status = 1;
                break;
            }
            value_t *value = ski_vm_execute_ir(*ir);
            freeval(value);
            if (eval_control_pending())
                eval_finish_statement_control();
            maybe_collect_cycles();
            if (diag_error_count() > 0 ||
                context.runtime_error_count > 0 ||
                sys_exit_requested())
                break;
        }
    } else {
    for (;;) {
        g_interrupted = 0;
        user_macros_reset();
        user_macros_clear_exports();
        {
            /* Serialize the process-global scanner/parser state with worker
             * script parsing.  Blocking runtime waits suspend these locks via
             * parser_lock_suspend so workers can load or reload scripts. */
            std::lock_guard<std::recursive_timed_mutex> parse_gate(
                package_parse_gate());
            std::lock_guard<std::recursive_mutex> parse_lock(parser_mutex());
            parser_lock_depth_guard depth_guard;
            status = yyparse();

            if (!g_interrupted || g_stdin_eof)
                break;
            if (!g_interactive)
                break;

            /* Ctrl-C: drop the current line/block and start a fresh statement. */
            g_interrupted = 0;
            indent_count = 0;
            reset_scanner_state(yyin ? yyin : stdin);
        }
    }
    }
    ski::startup_profile::mark("parse_eval");

    if (g_show_prompt)
        repl_history_save();
    eval_run_root_defers();
    fiber_disable_generator_warnings();
    task_shutdown();
    fiber_shutdown();
#ifdef SKI_ENABLE_HTTP
    http_shutdown();
#endif
#ifdef SKI_ENABLE_HTTP2
    http2_shutdown();
#endif
#ifdef SKI_ENABLE_NET
    net_shutdown();
#endif
    donescope();
    ski::aot::set_active_native_provider(nullptr);
    native_holder.reset();
    if (image_installed)
        ski::bc::store::uninstall_active_image();
    package_clear_import_seeds();
    ref_shutdown();
    ast_thread_shutdown();
    process_spawn_shutdown();
    ski_vm_shutdown();
    structtype_shutdown();
    event_loop_shutdown();
    process_spawn_finish();
    set_active_eval_context(NULL);
    value_runtime_thread_shutdown();
    ski::startup_profile::mark("shutdown");

    ski_vm_stats_report();
    ski::scalar::scalar_stats_report();
    ski::optstats::report();

    if (sys_exit_requested()) {
        status = sys_exit_code();
    } else if (g_interactive && stdin_is_tty) {
        /* A terminal REPL always exits cleanly; a piped script reports its
         * errors through the exit status. */
        status = 0;
    } else if (g_interrupted) {
        status = 130;
    } else if (drain_requested()) {
        /* A SIGTERM drain is a controlled shutdown, not a crash. */
        status = 0;
    } else if (g_interactive && !stdin_is_tty) {
        /* Piped REPL input: recovered diagnostics are expected (continued
         * lines), so only the last parse status and uncaught runtime errors
         * fail the session. */
        status = (status != 0 || context.runtime_error_count > 0) ? 1 : 0;
    } else if (diag_error_count() > 0 || context.runtime_error_count > 0) {
        status = 1;
    } else if (status != 0) {
        status = 1;
    }
    drain_finish();
    ski::startup_profile::mark("finalize");
    return status;
}
