#include "image_tool.h"

#include "image_store.h"
#include "ipc_native_protocol.h"
#include "aot_compile.h"
#include "binding_registry.h"
#include "native_artifact.h"
#include "lint_tool.h"
#include "modfile.h"
#include "package.h"
#include "path.h"
#include "sha256.h"
#include "vm.h"
#include "vm_internal.h"
#include "platform.h"
#include "bytecode_ir_store.h"
#include "seed_frontend.h"
#include "source_encoding.h"
#include "typecheck.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <unordered_set>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

/* Unique suffix for temporary files and directories: concurrent builds must
 * never share (and delete) each other's scratch space. */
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

std::string target_platform_tag() {
#if defined(_WIN32)
    const char *os = "windows";
#elif defined(__APPLE__)
    const char *os = "macos";
#elif defined(__linux__)
    const char *os = "linux";
#elif defined(__FreeBSD__)
    const char *os = "freebsd";
#elif defined(__OpenBSD__)
    const char *os = "openbsd";
#elif defined(__NetBSD__)
    const char *os = "netbsd";
#else
    const char *os = "other";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    const char *arch = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    const char *arch = "arm64";
#elif defined(__i386__) || defined(_M_IX86)
    const char *arch = "x86";
#else
    const char *arch = "unknown";
#endif
    return std::string(os) + "-" + arch;
}

std::string native_image_path(const std::string &requested) {
    fs::path path(requested);
    if (path.extension().empty())
        path += ski::bc::store::kImageExtension;
    const std::string suffix = "-" + target_platform_tag();
    const std::string stem = path.stem().string();
    if (stem.size() >= suffix.size() &&
        stem.compare(stem.size() - suffix.size(), suffix.size(), suffix) == 0)
        return path.string();
    return (path.parent_path() /
            (stem + suffix + path.extension().string()))
        .string();
}

bool bundle_runtime_libraries(const std::string &runtime,
                              const std::string &output_dir,
                              std::string &error);

bool standalone_pack_build() {
    return std::getenv("SKI_IMAGE_STANDALONE") &&
           std::strcmp(std::getenv("SKI_IMAGE_STANDALONE"), "0") != 0;
}

struct native_module_dependency {
    std::string module_path;
    std::string version;
    std::string artifact;
    std::string artifact_error;
    std::string sha256;
};

bool collect_project_native_dependencies(
    const std::string &entry,
    std::vector<native_module_dependency> &dependencies,
    std::string &error) {
    dependencies.clear();
    error.clear();
    std::error_code ec;
    fs::path entry_dir = fs::absolute(fs::path(entry), ec).parent_path();
    if (ec || entry_dir.empty())
        return true;
    const std::string root =
        ski::modfile::find_root(ski::path_to_utf8(entry_dir));
    if (root.empty())
        return true;
    ski::modfile::mod_file mod;
    if (!ski::modfile::load(root, mod, error))
        return false;
    for (const ski::modfile::require_spec &req : mod.requirements) {
        module_native_spec spec;
        std::string spec_error;
        if (!load_cached_module_native(req.path, req.version, spec,
                                       spec_error)) {
            continue;
        }
        if (!spec.present)
            continue;
        native_module_dependency dependency;
        dependency.module_path = req.path;
        dependency.version = req.version;
        std::string artifact;
        std::string artifact_error;
        if (validate_native_artifact(req.path, req.version, spec.output,
                                     artifact, artifact_error)) {
            dependency.artifact = artifact;
            std::string data;
            if (!platform_read_file(artifact, data, artifact_error)) {
                dependency.artifact_error = artifact_error;
            } else {
                dependency.sha256 =
                    ski_hex_encode(ski_sha256_bytes(data));
            }
        } else {
            dependency.artifact_error = artifact_error;
        }
        dependencies.push_back(std::move(dependency));
    }
    return true;
}

bool copy_native_module_artifact(
    const native_module_dependency &dependency, const fs::path &output_dir,
    std::string &error) {
    if (dependency.artifact.empty()) {
        error = "cannot collect native module " + dependency.module_path +
                ": " + dependency.artifact_error;
        return false;
    }
    const fs::path source(dependency.artifact);
    const fs::path destination =
        output_dir / source.filename();
    std::error_code ec;
    fs::copy_file(source, destination, fs::copy_options::overwrite_existing,
                  ec);
    if (ec) {
        error = "cannot copy native module " + dependency.module_path +
                ": " + ec.message();
        return false;
    }
    if (!bundle_runtime_libraries(dependency.artifact, ski::path_to_utf8(output_dir),
                                  error))
        return false;
    return true;
}

bool write_native_module_manifest(
    const std::vector<native_module_dependency> &dependencies,
    const fs::path &output_dir, std::string &error) {
    const fs::path manifest = output_dir / "ski-native-modules.txt";
    if (dependencies.empty()) {
        std::error_code remove_ec;
        fs::remove(manifest, remove_ec);
        return true;
    }
    std::string text;
    for (const native_module_dependency &dependency : dependencies) {
        const std::string filename =
            fs::path(dependency.artifact).filename().string();
        text += dependency.module_path;
        text += '\t';
        text += dependency.version;
        text += '\t';
        text += filename;
        text += '\t';
        text += dependency.sha256;
        text += '\n';
    }
    return platform_write_file(ski::path_to_utf8(manifest), text, false, error);
}

void print_usage(const std::string &program) {
    std::fprintf(stderr,
                 "usage: %s image build [--compress] [--strip-source] [--allow-source] "
                 "[--level=bytecode|native] [--frontend=cpp|seed] "
                 "[--typecheck=off|loose|warn|strict] [-I dir]... "
                 "<entry.ski> -o <image.skim>\n"
                 "       %s image inspect [--json] [--typecheck=...] <image>\n"
                 "       %s image verify [--typecheck=...] <image>\n"
                 "       %s image run <image> [args...]\n"
                 "       %s image pack <entry|image> -o <output-directory> "
                 "[--level=bytecode|native] [--runtime <executable>]\n",
                 program.c_str(), program.c_str(), program.c_str(),
                 program.c_str(), program.c_str());
}


bool parse_typecheck(const std::string &flag, ski::typecheck::Mode &mode) {
    const std::string prefix = "--typecheck=";
    if (flag.rfind(prefix, 0) != 0)
        return false;
    return ski::typecheck::parse_mode(flag.c_str() + prefix.size(), mode);
}


bool collect_manifests(const fs::path &root,
                       std::vector<ski::bc::store::image_module> &modules,
                       std::string &error);

bool collect_search_path(const std::string &value,
                         std::vector<ski::bc::store::image_module> &modules,
                         std::string &error) {
#ifdef _WIN32
    const char separator = ';';
#else
    const char separator = ':';
#endif
    std::size_t start = 0;
    for (;;) {
        const std::size_t end = value.find(separator, start);
        const std::string dir =
            end == std::string::npos ? value.substr(start)
                                    : value.substr(start, end - start);
        if (!dir.empty() && !collect_manifests(dir, modules, error))
            return false;
        if (end == std::string::npos)
            return true;
        start = end + 1;
    }
}

bool collect_manifests(const fs::path &root,
                       std::vector<ski::bc::store::image_module> &modules,
                       std::string &error) {
    std::error_code ec;
    if (!fs::is_directory(root, ec))
        return true;
    std::unordered_set<std::string> known;
    known.reserve(modules.size());
    for (const ski::bc::store::image_module &module : modules)
        known.insert(module.path);
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec)
            break;
        const fs::directory_entry &entry = *it;
        if (entry.is_directory(ec)) {
            const std::string name = entry.path().filename().string();
            if (!name.empty() && name[0] == '.')
                it.disable_recursion_pending();
            continue;
        }
        if (!entry.is_regular_file(ec) ||
            entry.path().filename() != "module.ski")
            continue;
        const fs::path relative =
            fs::relative(entry.path().parent_path(), root, ec);
        if (ec)
            continue;
        std::string dotted;
        for (const fs::path &part : relative) {
            if (part == ".")
                continue;
            if (!dotted.empty())
                dotted += '.';
            dotted += part.string();
        }
        if (dotted.empty())
            continue;
        if (!known.insert(dotted).second)
            continue;
        ski::bc::store::image_module module;
        module.path = dotted;
        module.version = "source";
        module.source_name = entry.path().string();
        if (!platform_read_file(entry.path().string(), module.source,
                                error))
            return false;
        modules.push_back(std::move(module));
    }
    return true;
}

std::uint32_t count_lines(const std::string &text) {
    std::uint32_t lines = 0;
    std::size_t start = 0;
    while (start < text.size()) {
        ++lines;
        const std::size_t newline = text.find('\n', start);
        if (newline == std::string::npos)
            break;
        start = newline + 1;
    }
    return lines;
}

void append_u64_le(std::string &out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i)
        out.push_back((char)((value >> (8 * i)) & 0xFF));
}

std::uint64_t read_u64_le(const char *data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= (std::uint64_t)(unsigned char)data[i] << (8 * i);
    return value;
}

#if defined(__linux__) || defined(__APPLE__)
std::string shell_quote(const std::string &value) {
    std::string quoted = "\"";
    for (char c : value) {
        if (c == '\\')
            quoted += '/';
        else if (c == '"')
            quoted += "\\\"";
        else
            quoted += c;
    }
    quoted += "\"";
    return quoted;
}
#endif

std::string trim_copy(const std::string &text) {
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const std::size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool is_system_library(const std::string &name) {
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

/* macOS ships most libraries inside the dyld shared cache: otool lists them
 * under /usr/lib or /System/Library, but the paths are stubs that do not
 * exist on disk.  They are system libraries and must never be bundled. */
bool is_system_library_path(const std::string &path) {
#if defined(__APPLE__)
    return path.rfind("/usr/lib/", 0) == 0 ||
           path.rfind("/System/Library/", 0) == 0;
#else
    (void)path;
    return false;
#endif
}

int build_image(const std::vector<std::string> &args,
                const std::string &program);
/* Copy the runtime's non-system shared libraries into the same directory as
 * the packed executable.  An installed runtime already carries them in
 * lib/ski; a development build falls back to inspecting dynamic deps. */
bool bundle_runtime_libraries(const std::string &runtime,
                              const std::string &output_dir,
                              std::string &error) {
    const fs::path libdir(output_dir);
#if defined(_WIN32)
    const bool dll_only = true;
#else
    const bool dll_only = false;
#endif
    std::error_code ec;
    fs::create_directories(libdir, ec);
    if (ec) {
        error = "cannot create " + libdir.string() + ": " + ec.message();
        return false;
    }

    auto copy_directory = [&](const fs::path &source_dir) -> bool {
        std::error_code dir_ec;
        if (!fs::is_directory(source_dir, dir_ec))
            return false;
        std::size_t copied = 0;
        for (const fs::directory_entry &entry :
             fs::directory_iterator(source_dir, dir_ec)) {
            if (dir_ec || !entry.is_regular_file(dir_ec))
                continue;
            const std::string name = entry.path().filename().string();
            if (dll_only &&
                (name.size() < 4 ||
                 name.compare(name.size() - 4, 4, ".dll") != 0))
                continue;
            const fs::path destination = libdir / name;
            if (fs::absolute(entry.path()) == fs::absolute(destination))
                continue;
            fs::copy_file(entry.path(), destination,
                          fs::copy_options::overwrite_existing, dir_ec);
            if (dir_ec)
                continue;
            ++copied;
        }
        if (copied > 0) {
            std::printf("bundled %zu runtime library(ies) from %s into %s\n",
                        copied, source_dir.string().c_str(),
                        libdir.string().c_str());
        }
        /* The directory exists: everything is either copied or already in
         * place next to the executable. */
        return true;
    };

    const fs::path runtime_dir = fs::path(runtime).parent_path();
#if defined(_WIN32)
    if (copy_directory(runtime_dir))
        return true;
#else
    if (copy_directory((runtime_dir / ".." / "lib" / "ski")
                           .lexically_normal()))
        return true;
#endif

    std::string command;
#if defined(__linux__)
    command = "ldd " + shell_quote(runtime);
#elif defined(__APPLE__)
    command = "otool -L " + shell_quote(runtime);
#else
    (void)runtime;
    error = "library bundling is not implemented on this platform";
    return false;
#endif
    std::string listing;
    int status = -1;
    if (!platform_run_command(command, {}, listing, status) || status != 0) {
        error = "cannot inspect the runtime's shared libraries";
        return false;
    }
    std::size_t copied = 0;
    std::size_t start = 0;
    bool first_line = true;
    while (start <= listing.size()) {
        const std::size_t end = listing.find('\n', start);
        std::string line = trim_copy(listing.substr(
            start, end == std::string::npos ? std::string::npos
                                           : end - start));
        start = end == std::string::npos ? listing.size() + 1 : end + 1;
        if (line.empty())
            continue;
        if (first_line) {
            first_line = false;
#if defined(__APPLE__)
            continue;
#endif
        }
        std::string name;
        std::string path;
#if defined(__linux__)
        const std::size_t arrow = line.find("=>");
        if (arrow == std::string::npos)
            continue;
        name = trim_copy(line.substr(0, arrow));
        const std::string rest = trim_copy(line.substr(arrow + 2));
        if (rest.rfind("not found", 0) == 0) {
            error = "missing runtime library " + name;
            return false;
        }
        const std::size_t space = rest.find(' ');
        path = space == std::string::npos ? rest : rest.substr(0, space);
#else
        const std::size_t space = line.find(" (");
        path = space == std::string::npos ? line : line.substr(0, space);
        name = fs::path(path).filename().string();
#endif
        if (path.empty() || is_system_library(name) ||
            is_system_library_path(path))
            continue;
        /* otool lists dyld-cache stubs that do not exist on disk; a missing
         * optional library is not a bundling failure. */
        std::error_code exists_ec;
        if (!fs::is_regular_file(path, exists_ec))
            continue;
        const fs::path destination = libdir / fs::path(name).filename();
        if (fs::absolute(fs::path(path)) == fs::absolute(destination))
            continue;
        fs::copy_file(path, destination,
                      fs::copy_options::overwrite_existing, ec);
        if (ec) {
            error = "cannot bundle " + path + ": " + ec.message();
            return false;
        }
        ++copied;
    }
    std::printf("bundled %zu runtime library(ies) into %s\n", copied,
                libdir.string().c_str());
    return true;
}

/* Build a standalone directory: copy the selected runtime, append the image,
 * and place required non-system shared libraries next to the executable. */
int pack_image(const std::vector<std::string> &args,
               const std::string &program) {
    std::string input;
    std::string output;
    std::string runtime;
    bool level_set = false;
    bool native_level = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "-o" || arg == "--output") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            output = args[++i];
        } else if (arg == "--runtime") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            runtime = args[++i];
        } else if (arg.rfind("--level=", 0) == 0) {
            const std::string level = arg.substr(8);
            if (level == "bytecode") {
                native_level = false;
                level_set = true;
            } else if (level == "native") {
                native_level = true;
                level_set = true;
            } else {
                std::fprintf(stderr, "%s: unknown level '%s'\n",
                             program.c_str(), level.c_str());
                return 2;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            print_usage(program);
            return 2;
        } else if (input.empty()) {
            input = arg;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (input.empty() || output.empty()) {
        print_usage(program);
        return 2;
    }

    std::string image_bytes;
    std::string error;
    if (!platform_read_file(input, image_bytes, error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    bool source_input = false;
    if (image_bytes.size() < 6 ||
        std::memcmp(image_bytes.data(), "SKIIMG", 6) != 0) {
        /* A source entry: build the image first.  Keep the platform tag in
         * the temporary name so native builds do not rename it again. */
        source_input = true;
        const fs::path temporary =
            fs::temp_directory_path() /
            ("ski-pack-" + unique_suffix() + "-" + target_platform_tag() +
             ski::bc::store::kImageExtension);
        std::vector<std::string> build_args{
            program, "image", "build", input, "-o", temporary.string()};
        if (level_set)
            build_args.push_back(native_level ? "--level=native"
                                              : "--level=bytecode");
        std::string saved_standalone;
        const bool had_standalone =
            platform_get_env("SKI_IMAGE_STANDALONE", saved_standalone);
        platform_set_env("SKI_IMAGE_STANDALONE", "1");
        const int status = build_image(build_args, program);
        if (had_standalone)
            platform_set_env("SKI_IMAGE_STANDALONE", saved_standalone.c_str());
        else
            platform_unset_env("SKI_IMAGE_STANDALONE");
        if (status != 0)
            return status;
        if (!platform_read_file(temporary.string(), image_bytes, error)) {
            std::fprintf(stderr, "%s: %s\n", program.c_str(),
                         error.c_str());
            return 1;
        }
        std::error_code ec;
        fs::remove(temporary, ec);
    }

    const bool image_native =
        ski::bc::store::image_has_native_provider(image_bytes);
    if (level_set && native_level && !image_native) {
        std::fprintf(stderr,
                     "%s: --level=native requires a native image; build it "
                     "from source with --level=native or build the image "
                     "with 'ski image build --level=native'\n",
                     program.c_str());
        return 1;
    }
    const bool target_native = level_set ? native_level : image_native;
    const std::string executable_suffix =
#if defined(_WIN32)
        ".exe";
#else
        "";
#endif

    /* Prefer the matching CLI-free runtime next to this executable.
     * Unspecified --level keeps the image-derived host; explicit --level
     * requires the matching runtime sibling. */
    std::string executable = runtime;
    if (executable.empty()) {
        const std::string current = platform_executable_path();
        const fs::path directory = fs::path(current).parent_path();
        auto sibling = [&](const char *name) -> std::string {
            std::error_code probe_ec;
            const fs::path candidate =
                directory / (std::string(name) + executable_suffix);
            if (fs::is_regular_file(candidate, probe_ec))
                return candidate.string();
            return std::string();
        };
        const char *preferred =
            target_native ? "ski_native_runtime" : "ski_bytecode_runtime";
        executable = sibling(preferred);
        if (executable.empty() && !level_set && image_native)
            executable = sibling("ski_bytecode_runtime");
        if (executable.empty()) {
            if (level_set) {
                std::fprintf(stderr,
                             "%s: cannot find runtime %s next to %s\n",
                             program.c_str(), preferred, current.c_str());
                return 1;
            }
            executable = current;
        }
    }

    std::error_code path_ec;
    fs::path output_dir(output);
    while (output_dir.filename().empty() && output_dir.has_parent_path())
        output_dir = output_dir.parent_path();
    if (output_dir.filename().empty() || output_dir.filename() == "." ||
        output_dir.filename() == "..") {
        std::fprintf(stderr,
                     "%s: invalid output directory: %s\n",
                     program.c_str(), output.c_str());
        return 1;
    }
    const std::string requested_name = output_dir.filename().string();
    const std::string platform_suffix = "-" + target_platform_tag();
    if (requested_name.size() < platform_suffix.size() ||
        requested_name.compare(requested_name.size() - platform_suffix.size(),
                               platform_suffix.size(), platform_suffix) != 0) {
        output_dir = output_dir.parent_path() /
                     (requested_name + platform_suffix);
    }
    if (fs::exists(output_dir, path_ec) && !path_ec &&
        !fs::is_directory(output_dir, path_ec)) {
        std::fprintf(stderr,
                     "%s: output path is not a directory: %s\n",
                     program.c_str(), output_dir.string().c_str());
        return 1;
    }
    fs::create_directories(output_dir, path_ec);
    if (path_ec) {
        std::fprintf(stderr, "%s: cannot create %s: %s\n",
                     program.c_str(), output_dir.string().c_str(),
                     path_ec.message().c_str());
        return 1;
    }
    const fs::path destination =
        output_dir / (requested_name + executable_suffix);
    {
        /* Writing the output would truncate the runtime while it is still
         * being copied. */
        std::error_code alias_ec;
        if (fs::exists(destination, alias_ec) && !alias_ec &&
            fs::equivalent(destination, executable, alias_ec) && !alias_ec) {
            std::fprintf(
                stderr,
                "%s: output must differ from the runtime executable\n",
                program.c_str());
            return 1;
        }
    }
    std::ifstream source(executable, std::ios::binary);
    if (!source) {
        std::fprintf(stderr, "%s: cannot read the running executable\n",
                     program.c_str());
        return 1;
    }
    source.seekg(0, std::ios::end);
    const std::streamoff total = source.tellg();
    if (total < 0) {
        std::fprintf(stderr, "%s: cannot size the running executable\n",
                     program.c_str());
        return 1;
    }
    std::size_t payload_size = (std::size_t)total;
    if (total >= (std::streamoff)ski::bc::store::kPackedTrailerSize) {
        char trailer[ski::bc::store::kPackedTrailerSize] = {};
        source.seekg(total - (std::streamoff)ski::bc::store::kPackedTrailerSize);
        if (source.read(trailer, sizeof(trailer)) &&
            std::memcmp(trailer + 8, ski::bc::store::kPackedMagic, 8) == 0) {
            const std::uint64_t embedded = read_u64_le(trailer);
            if (embedded <=
                (std::uint64_t)(total -
                                (std::streamoff)ski::bc::store::kPackedTrailerSize))
                payload_size = (std::size_t)(
                    total - (std::streamoff)ski::bc::store::kPackedTrailerSize -
                    (std::streamoff)embedded);
        }
    }
    source.clear();
    source.seekg(0);

    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::fprintf(stderr, "%s: cannot write %s\n", program.c_str(),
                     destination.string().c_str());
        return 1;
    }
    std::vector<char> buffer(1 << 20);
    std::size_t remaining = payload_size;
    while (remaining > 0 && source) {
        const std::size_t chunk = std::min(remaining, buffer.size());
        source.read(buffer.data(), (std::streamsize)chunk);
        if ((std::size_t)source.gcount() != chunk)
            break;
        out.write(buffer.data(), (std::streamsize)chunk);
        remaining -= chunk;
    }
    if (remaining != 0) {
        std::fprintf(stderr, "%s: failed to copy the runtime\n",
                     program.c_str());
        return 1;
    }
    out.write(image_bytes.data(), (std::streamsize)image_bytes.size());
    std::string trailer;
    append_u64_le(trailer, image_bytes.size());
    trailer.append(ski::bc::store::kPackedMagic, 8);
    out.write(trailer.data(), (std::streamsize)trailer.size());
    out.flush();
    if (!out) {
        std::fprintf(stderr, "%s: failed to write %s\n", program.c_str(),
                     destination.string().c_str());
        return 1;
    }
    out.close();
#ifndef _WIN32
    std::error_code ec;
    fs::permissions(destination,
                    fs::perms::owner_exec | fs::perms::group_exec |
                        fs::perms::others_exec,
                    fs::perm_options::add, ec);
#endif
    if (!bundle_runtime_libraries(executable, output_dir.string(), error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    std::vector<native_module_dependency> native_dependencies;
    if (source_input) {
        std::string native_error;
        if (!collect_project_native_dependencies(input, native_dependencies,
                                                 native_error)) {
            std::fprintf(stderr, "%s: %s\n", program.c_str(),
                         native_error.c_str());
            return 1;
        }
        for (const native_module_dependency &dependency :
             native_dependencies) {
            if (!copy_native_module_artifact(dependency, output_dir,
                                             native_error)) {
                std::fprintf(stderr, "%s: %s\n", program.c_str(),
                             native_error.c_str());
                return 1;
            }
        }
    }
    if (!write_native_module_manifest(native_dependencies, output_dir,
                                      error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    std::printf("packed %s into %s (%zu bytes)\n", input.c_str(),
                destination.string().c_str(),
                payload_size + image_bytes.size() + trailer.size());
    return 0;
}

int build_image_seed(const std::string &entry, const std::string &output,
                     bool compress, bool strip_source, bool hermetic,
                     bool native, ski::typecheck::Mode mode,
                     const std::vector<std::string> &package_dirs,
                     const std::string &encoding, const std::string &program) {
    namespace fs_local = std::filesystem;
    std::error_code temp_ec;
    fs_local::path temp_dir = fs_local::temp_directory_path(temp_ec);
    if (temp_ec)
        temp_dir = fs_local::current_path(temp_ec);
    const fs_local::path temp_image =
        temp_dir / ("ski-seed-build-" + unique_suffix() + ".skim");
    const std::string temp_image_text = ski::path_to_utf8(temp_image);
    std::string input_path = entry;
    fs_local::path temp_source;
    bool remove_temp_source = false;
    if (!encoding.empty()) {
        std::string converted;
        std::string read_error;
        if (!load_source_file(entry, encoding, converted, read_error)) {
            std::fprintf(stderr, "%s: %s: %s\n", program.c_str(),
                         entry.c_str(), read_error.c_str());
            return 2;
        }
        fs_local::path base_dir = ski::path_from_utf8(entry).parent_path();
        if (base_dir.empty())
            base_dir = fs_local::current_path(temp_ec);
        temp_source = base_dir /
                      (".ski-seed-source-" + unique_suffix() + ".ski");
        std::string write_error;
        if (!platform_write_file(ski::path_to_utf8(temp_source), converted,
                                 false, write_error)) {
            std::fprintf(stderr, "%s: cannot write temporary source: %s\n",
                         program.c_str(), write_error.c_str());
            return 2;
        }
        remove_temp_source = true;
        input_path = ski::path_to_utf8(temp_source);
    }

    seed_frontend_run_result run;
    std::vector<std::string> driver_args = {input_path, temp_image_text};
    const bool ran = seed_frontend_run(driver_args, "build", package_dirs,
                                       run);
    if (!ran) {
        if (remove_temp_source) {
            std::error_code ec;
            fs_local::remove(temp_source, ec);
        }
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     run.error.c_str());
        return 2;
    }
    seed_frontend_diagnostics parsed;
    std::string parse_error;
    const bool parsed_ok = seed_frontend_parse_diagnostics(
        run.stdout_text, remove_temp_source ? input_path : std::string(),
        entry, parsed, parse_error);
    if (remove_temp_source) {
        std::error_code ec;
        fs_local::remove(temp_source, ec);
    }
    if (!parsed_ok) {
        std::error_code ec;
        fs_local::remove(temp_image, ec);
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
        std::error_code ec;
        fs_local::remove(temp_image, ec);
        return 1;
    }

    std::string image_bytes;
    std::string read_error;
    if (!platform_read_file(temp_image_text, image_bytes, read_error)) {
        std::fprintf(stderr, "%s: cannot read generated image: %s\n",
                     program.c_str(), read_error.c_str());
        std::error_code ec;
        fs_local::remove(temp_image, ec);
        return 1;
    }
    std::error_code remove_ec;
    fs_local::remove(temp_image, remove_ec);

    ski::bc::store::artifact_header expected;
    ski::bc::store::apply_runtime_profile(expected);
    expected.typecheck_mode = (std::uint32_t)mode;
    ski::bc::store::application_image image;
    std::string decode_error;
    if (!ski::bc::store::decode_image(image_bytes, expected, image,
                                      decode_error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     decode_error.c_str());
        return 1;
    }
    ski::bc::store::apply_runtime_profile(image.fingerprint);
    image.fingerprint.typecheck_mode = (std::uint32_t)mode;
    image.hermetic = hermetic;
    image.entry.source_name = entry;
    std::string entry_source;
    if (!platform_read_file(entry, entry_source, read_error)) {
        std::fprintf(stderr, "%s: %s: %s\n", program.c_str(), entry.c_str(),
                     read_error.c_str());
        return 1;
    }
    image.entry.line_count = count_lines(entry_source);
    if (strip_source)
        image.entry.source = std::string_view();
    else
        image.entry.source = entry_source;
    if (native) {
        std::string native_error;
        ski::aot::native_compile_result compiled;
        if (!ski::aot::compile_application_image_to_native(image, compiled,
                                                           native_error)) {
            std::fprintf(stderr, "%s: %s\n", program.c_str(),
                         native_error.c_str());
            return 1;
        }
        image.native_provider = std::move(compiled.object_bytes);
        image.entry.native_code_ids = std::move(compiled.entry_ids);
        for (std::size_t i = 0; i < image.modules.size(); ++i) {
            if (image.modules[i].payload.empty())
                continue;
            image.modules[i].native_code_id = compiled.module_ids[i];
            image.modules[i].has_native_code_id = true;
        }
    }
    ski::bc::store::image_encode_options options;
    options.compress = compress;
    std::string bytes;
    std::string encode_error;
    if (!ski::bc::store::encode_image(image, options, bytes, encode_error) ||
        !ski::bc::store::write_image_file(output, bytes, encode_error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     encode_error.c_str());
        return 1;
    }
    std::printf("packed %zu module(s) into %s (%zu bytes%s)\n",
                image.modules.size(), output.c_str(), bytes.size(),
                compress ? ", compressed" : "");
    return 0;
}

int build_image(const std::vector<std::string> &args,
                const std::string &program) {
    std::string entry;
    std::string output;
    std::string encoding;
    bool compress = false;
    bool strip_source = false;
    bool hermetic = true;
    bool native = false;
    ski::typecheck::Mode mode = ski::typecheck::mode();
    frontend_kind frontend = frontend_kind::cpp;
    std::string frontend_error;
    if (!frontend_default_kind(frontend, frontend_error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     frontend_error.c_str());
        return 2;
    }
    std::vector<std::string> forwarded;
    std::vector<std::string> package_dirs;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--compress") {
            compress = true;
        } else if (arg == "--strip-source") {
            strip_source = true;
        } else if (arg == "--allow-source") {
            hermetic = false;
        } else if (arg == "--frontend") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            std::string error;
            if (!frontend_parse_kind(args[++i], frontend, error)) {
                std::fprintf(stderr, "%s: %s\n", program.c_str(),
                             error.c_str());
                return 2;
            }
        } else if (arg.rfind("--frontend=", 0) == 0) {
            std::string error;
            if (!frontend_parse_kind(arg.substr(11), frontend, error)) {
                std::fprintf(stderr, "%s: %s\n", program.c_str(),
                             error.c_str());
                return 2;
            }
        } else if (arg.rfind("--level=", 0) == 0) {
            const std::string level = arg.substr(8);
            if (level == "bytecode") {
                native = false;
            } else if (level == "native") {
                native = true;
            } else {
                std::fprintf(stderr, "%s: unknown level '%s'\n",
                             program.c_str(), level.c_str());
                return 2;
            }
        } else if (arg == "-o" || arg == "--output") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            output = args[++i];
        } else if (arg.rfind("--typecheck=", 0) == 0) {
            if (!parse_typecheck(arg, mode)) {
                std::fprintf(stderr, "%s: invalid typecheck mode\n",
                             program.c_str());
                return 2;
            }
            forwarded.push_back(arg);
        } else if (arg == "-I" || arg == "--package-path" ||
                   arg == "--encoding") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            forwarded.push_back(arg);
            forwarded.push_back(args[++i]);
            if (arg == "-I" || arg == "--package-path")
                package_dirs.push_back(forwarded.back());
            else if (arg == "--encoding")
                encoding = forwarded.back();
        } else if (!arg.empty() && arg[0] == '-') {
            print_usage(program);
            return 2;
        } else if (entry.empty()) {
            entry = arg;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (entry.empty() || output.empty()) {
        print_usage(program);
        return 2;
    }
    if (native)
        output = native_image_path(output);
    else if (fs::path(output).extension().empty())
        output += ski::bc::store::kImageExtension;

    /* Image builds always compile and record bytecode, even when the CLI was
     * started with --no-vm / SKI_VM=0 for source execution. */
    struct vm_enable_guard {
        bool previous;
        vm_enable_guard() : previous(ski_vm_enabled()) {
            ski_vm_set_enabled(true);
        }
        ~vm_enable_guard() { ski_vm_set_enabled(previous); }
    } vm_guard;

    std::vector<native_module_dependency> native_dependencies;
    std::string native_dependency_error;
    if (!collect_project_native_dependencies(entry, native_dependencies,
                                             native_dependency_error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(),
                     native_dependency_error.c_str());
        return 1;
    }
    if (!standalone_pack_build() && !native_dependencies.empty()) {
        std::fprintf(stderr,
                     "%s: cannot build a portable .skim image: module '%s' "
                     "declares a native module; use 'ski image pack' to "
                     "build a platform standalone directory\n",
                     program.c_str(),
                     native_dependencies.front().module_path.c_str());
        return 1;
    }
    if (standalone_pack_build()) {
        for (const native_module_dependency &dependency :
             native_dependencies) {
            if (dependency.artifact.empty()) {
                std::fprintf(stderr, "%s: native module %s: %s\n",
                             program.c_str(),
                             dependency.module_path.c_str(),
                             dependency.artifact_error.c_str());
                return 1;
            }
        }
    }
    if (frontend == frontend_kind::seed) {
        return build_image_seed(entry, output, compress, strip_source,
                                hermetic, native, mode, package_dirs,
                                encoding, program);
    }

    const fs::path cache =
        fs::temp_directory_path() / ("ski-image-" + unique_suffix());
    std::error_code ec;

    const std::string original_module_cache = ski::modfile::cache_dir();
    /* External source packages live in the user's module cache.  Stage their
     * source trees into the temporary build cache so the compiler can resolve
     * imports while still keeping generated artifacts out of the real cache. */
    {
        fs::path entry_dir = fs::path(entry).parent_path();
        if (entry_dir.empty())
            entry_dir = fs::current_path();
        const std::string module_root =
            ski::modfile::find_root(ski::path_to_utf8(entry_dir));
        ski::modfile::mod_file project_mod;
        std::string module_error;
        if (!module_root.empty() &&
            ski::modfile::load(module_root, project_mod, module_error)) {
            for (const ski::modfile::require_spec &req :
                 project_mod.requirements) {
                const fs::path source(
                    ski::modfile::cache_path(req.path, req.version));
                std::error_code copy_ec;
                if (!fs::is_directory(source, copy_ec))
                    continue;
                const fs::path base(original_module_cache);
                std::error_code rel_ec;
                const fs::path relative =
                    fs::relative(fs::absolute(source), fs::absolute(base),
                                 rel_ec);
                if (rel_ec || relative.empty() ||
                    ski::path_to_utf8_generic(relative).rfind("..", 0) == 0)
                    continue;
                const fs::path destination = cache / relative;
                fs::create_directories(destination.parent_path(), copy_ec);
                if (copy_ec)
                    continue;
                fs::copy(source, destination,
                         fs::copy_options::recursive |
                             fs::copy_options::overwrite_existing,
                         copy_ec);
                const fs::path native_source(
                    ski::modfile::native_build_dir(req.path, req.version));
                if (fs::is_directory(native_source, copy_ec)) {
                    std::error_code native_rel_ec;
                    const fs::path native_relative = fs::relative(
                        fs::absolute(native_source), fs::absolute(base),
                        native_rel_ec);
                    if (!native_rel_ec && !native_relative.empty() &&
                        ski::path_to_utf8_generic(native_relative).rfind("..", 0) != 0) {
                        const fs::path native_destination =
                            cache / native_relative;
                        fs::create_directories(
                            native_destination.parent_path(), copy_ec);
                        if (!copy_ec)
                            fs::copy(native_source, native_destination,
                                     fs::copy_options::recursive |
                                         fs::copy_options::overwrite_existing,
                                     copy_ec);
                    }
                }
            }
        }
    }

    struct image_env_guard {
        std::vector<std::pair<std::string, std::pair<bool, std::string>>>
            saved;
        explicit image_env_guard(std::initializer_list<const char *> names) {
            for (const char *name : names) {
                std::string value;
                const bool had = platform_get_env(name, value);
                saved.push_back({name, {had, value}});
            }
        }
        ~image_env_guard() {
            for (const auto &item : saved) {
                if (item.second.first)
                    platform_set_env(item.first.c_str(),
                                     item.second.second.c_str());
                else
                    platform_unset_env(item.first.c_str());
            }
        }
    } env_guard{"SKIMODCACHE", "SKI_BC_CACHE", "SKI_BC_CACHE_STD",
                "SKI_IMAGE_BUILD", "SKI_IMAGE_PRELOAD_STD",
                "SKI_KEEP_AST", "SKI_IMAGE_STANDALONE"};

    platform_set_env("SKIMODCACHE", cache.string().c_str());
    platform_set_env("SKI_BC_CACHE", "readwrite");
    /* Pack the embedded std modules the application actually uses. */
    platform_set_env("SKI_BC_CACHE_STD", "1");
    /* No native compilation while packing: use installed artifacts only. */
    platform_set_env("SKI_IMAGE_BUILD", "1");
    /* Recording compiles statements while deferred type checks still walk
     * their AST; keep function bodies alive until the lint pass is done. */
    platform_set_env("SKI_KEEP_AST", "1");
    if (native)
        platform_set_env("SKI_IMAGE_PRELOAD_STD", "1");
    else
        platform_set_env("SKI_IMAGE_PRELOAD_STD", "0");

    ski::bc::store::application_image image;
    ski::bc::store::apply_runtime_profile(image.fingerprint);
    image.fingerprint.typecheck_mode = (std::uint32_t)mode;
    image.entry.source_name = entry;
    image.hermetic = hermetic;
    std::string error;
    fs::path entry_dir = fs::path(entry).parent_path();
    if (entry_dir.empty())
        entry_dir = fs::current_path();
    bool manifests_ok = collect_manifests(entry_dir, image.modules, error);
    for (const std::string &dir : package_dirs) {
        if (!manifests_ok)
            break;
        manifests_ok = collect_manifests(dir, image.modules, error);
    }
    if (manifests_ok) {
        if (const char *search = std::getenv("SKI_PACKAGE_PATH"))
            manifests_ok = collect_search_path(search, image.modules, error);
    }
    if (!manifests_ok) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        fs::remove_all(cache, ec);
        return 1;
    }

    /* Collect compiled modules in memory while linting instead of writing
     * and rescanning .skibc files.  Payloads are slices of these owners. */
    std::deque<std::string> payload_owners;
    std::unordered_set<std::string> collected;
    for (const ski::bc::store::image_module &module : image.modules)
        collected.insert(module.path);
    ski::bc::store::set_artifact_sink(
        [&](const std::string &module_path, const std::string &version,
            const std::string &source_name,
            const ski::bc::store::artifact_header &header,
            std::string irs) {
            if (!collected.insert(module_path).second)
                return;
            ski::bc::store::image_module module;
            module.path = module_path;
            module.version = version;
            module.key = ski::bc::store::artifact_key(header);
            module.source_name = source_name;
            payload_owners.push_back(std::move(irs));
            module.payload = payload_owners.back();
            image.modules.push_back(std::move(module));
        });
    struct artifact_sink_guard {
        ~artifact_sink_guard() { ski::bc::store::set_artifact_sink({}); }
    } sink_guard;

    if (standalone_pack_build()) {
        for (const native_module_dependency &dependency :
             native_dependencies) {
            std::string import_path;
            std::string load_error;
            if (!ski::load_dynamic_module(dependency.artifact, import_path,
                                          load_error)) {
                std::fprintf(stderr,
                             "%s: cannot load native module %s for image: %s\n",
                             program.c_str(),
                             dependency.module_path.c_str(),
                             load_error.c_str());
                fs::remove_all(cache, ec);
                return 1;
            }
        }
    }

    std::vector<std::string> lint_args;
    lint_args.push_back(program);
    lint_args.push_back("lint");
    lint_args.push_back("--frontend=cpp");
    for (const std::string &flag : forwarded)
        lint_args.push_back(flag);
    lint_args.push_back(entry);
    std::vector<std::string> entry_irs;
    ski_vm_begin_statement_record(entry_irs);
    const int status = run_lint_tool(lint_args, program);
    ski_vm_end_statement_record();
    if (status != 0) {
        fs::remove_all(cache, ec);
        return status;
    }

    /* Entry IR payloads are slices of these owners as well.  A deque never
     * relocates its elements, so the views stay valid for the whole build. */
    std::deque<std::string> entry_ir_owners;
    for (std::string &payload : entry_irs)
        entry_ir_owners.push_back(std::move(payload));
    for (const std::string &payload : entry_ir_owners)
        image.entry.irs.push_back(payload);
    std::string entry_source;
    if (!platform_read_file(entry, entry_source, error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        fs::remove_all(cache, ec);
        return 1;
    }
    image.entry.source = entry_source;
    image.entry.line_count = count_lines(entry_source);
    if (strip_source)
        image.entry.source = std::string_view();
    if (native) {
        std::string native_error;
        ski::aot::native_compile_result compiled;
        if (!ski::aot::compile_application_image_to_native(
                image, compiled, native_error)) {
            std::fprintf(stderr, "%s: %s\n", program.c_str(),
                         native_error.c_str());
            fs::remove_all(cache, ec);
            return 1;
        }
        image.native_provider = std::move(compiled.object_bytes);
        image.entry.native_code_ids = std::move(compiled.entry_ids);
        for (std::size_t i = 0; i < image.modules.size(); ++i) {
            if (image.modules[i].payload.empty())
                continue;
            image.modules[i].native_code_id = compiled.module_ids[i];
            image.modules[i].has_native_code_id = true;
        }
    }
    fs::remove_all(cache, ec);

    ski::bc::store::image_encode_options options;
    options.compress = compress;
    std::string bytes;
    if (!ski::bc::store::encode_image(image, options, bytes, error) ||
        !ski::bc::store::write_image_file(output, bytes, error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    std::printf("packed %zu module(s) into %s (%zu bytes%s)\n",
                image.modules.size(), output.c_str(), bytes.size(),
                compress ? ", compressed" : "");
    return 0;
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
                    out.push_back((char)c);
                }
        }
    }
    out += "\"";
    return out;
}

int inspect_image(const std::vector<std::string> &args,
                  const std::string &program) {
    std::string path;
    bool json = false;
    ski::typecheck::Mode mode = ski::typecheck::mode();
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--json") {
            json = true;
        } else if (arg.rfind("--typecheck=", 0) == 0) {
            if (!parse_typecheck(arg, mode)) {
                std::fprintf(stderr, "%s: invalid typecheck mode\n",
                             program.c_str());
                return 2;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            print_usage(program);
            return 2;
        } else if (path.empty()) {
            path = arg;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (path.empty()) {
        print_usage(program);
        return 2;
    }
    ski::bc::store::artifact_header expected;
    ski::bc::store::apply_runtime_profile(expected);
    expected.typecheck_mode = std::uint32_t(mode);
    ski::bc::store::application_image image;
    std::string error;
    ski::bc::store::image_decode_options decode_options;
    decode_options.load_payloads = false;
    if (!ski::bc::store::read_image_file(path, expected, image, error,
                                         decode_options)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    if (json) {
        std::printf("{\n  \"image\": %s,\n", json_escape(path).c_str());
        std::printf("  \"platform\": %s,\n",
                    json_escape(image.fingerprint.platform_key).c_str());
        std::printf("  \"compressed\": %s,\n",
                    image.compressed ? "true" : "false");
        std::printf("  \"hermetic\": %s,\n",
                    image.hermetic ? "true" : "false");
        std::printf("  \"entry\": {\"source\": %s, \"lines\": %u, "
                    "\"source_embedded\": %s, \"irs\": %u},\n",
                    json_escape(image.entry.source_name).c_str(),
                    image.entry.line_count,
                    image.entry.source_size > 0 ? "true" : "false",
                    (unsigned)image.entry.ir_count);
        std::printf("  \"modules\": [");
        for (std::size_t i = 0; i < image.modules.size(); ++i) {
            const ski::bc::store::image_module &module = image.modules[i];
            std::printf("%s\n    {\"path\": %s, \"version\": %s, "
                        "\"key\": %s, \"kind\": \"%s\", \"size\": %u}",
                        i == 0 ? "" : ",",
                        json_escape(module.path).c_str(),
                        json_escape(module.version).c_str(),
                        json_escape(module.key).c_str(),
                        module.stored_kind == 2 ? "source" : "ir",
                        (unsigned)module.stored_size);
        }
        std::printf("%s]\n}\n", image.modules.empty() ? "" : "\n  ");
        return 0;
    }
    std::printf("image: %s\n", path.c_str());
    std::printf("platform: %s\n", image.fingerprint.platform_key.c_str());
    std::printf("compressed: %s\n", image.compressed ? "yes" : "no");
    std::printf("hermetic: %s\n", image.hermetic ? "yes" : "no");
    std::printf("entry: %s\n", image.entry.source_name.c_str());
    std::printf("entry irs: %u\n", (unsigned)image.entry.ir_count);
    std::printf("entry lines: %u\n", image.entry.line_count);
    std::printf("entry source: %s\n",
                image.entry.source_size > 0 ? "embedded" : "stripped");
    if (!image.native_provider.empty())
        std::printf("native provider: %zu bytes\n",
                    image.native_provider.size());
    std::printf("modules: %zu\n", image.modules.size());
    for (const ski::bc::store::image_module &module : image.modules) {
        if (module.stored_kind == 2)
            std::printf("  %s@source %u bytes\n", module.path.c_str(),
                        (unsigned)module.stored_size);
        else
            std::printf("  %s@%s %s %u bytes\n", module.path.c_str(),
                        module.version.c_str(), module.key.c_str(),
                        (unsigned)module.stored_size);
    }
    return 0;
}

} // namespace

int verify_image(const std::vector<std::string> &args,
                 const std::string &program) {
    std::string path;
    ski::typecheck::Mode mode = ski::typecheck::mode();
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg.rfind("--typecheck=", 0) == 0) {
            if (!parse_typecheck(arg, mode)) {
                std::fprintf(stderr, "%s: invalid typecheck mode\n",
                             program.c_str());
                return 2;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            print_usage(program);
            return 2;
        } else if (path.empty()) {
            path = arg;
        } else {
            print_usage(program);
            return 2;
        }
    }
    if (path.empty()) {
        print_usage(program);
        return 2;
    }
    ski::bc::store::artifact_header expected;
    ski::bc::store::apply_runtime_profile(expected);
    expected.typecheck_mode = (std::uint32_t)mode;
    ski::bc::store::application_image image;
    std::string error;
    if (!ski::bc::store::read_image_file(path, expected, image, error)) {
        std::fprintf(stderr, "%s: %s\n", program.c_str(), error.c_str());
        return 1;
    }
    std::size_t entry_irs = 0;
    for (std::string_view payload : image.entry.irs) {
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        if (!ski_vm_decode_ir_payload(payload, ir, error)) {
            std::fprintf(stderr, "%s: entry: %s\n", program.c_str(),
                         error.c_str());
            return 1;
        }
        ++entry_irs;
    }
    std::size_t module_irs = 0;
    for (const ski::bc::store::image_module &module : image.modules) {
        if (module.payload.empty())
            continue;
        std::shared_ptr<ski::bc::BytecodeIr> ir;
        if (!ski_vm_decode_ir_payload(module.payload, ir, error)) {
            std::fprintf(stderr, "%s: %s: %s\n", program.c_str(),
                         module.path.c_str(), error.c_str());
            return 1;
        }
        ++module_irs;
    }
    std::printf("verified %zu entry BytecodeIr(s), %zu module BytecodeIr(s)\n",
                entry_irs, module_irs);
    return 0;
}

int run_image_tool(const std::vector<std::string> &args,
                   const std::string &program) {
    /* Tool commands return before the normal runtime shutdown; clear the
     * VM caches while their owners are still alive. */
    struct vm_shutdown_guard {
        ~vm_shutdown_guard() { ski_vm_shutdown(); }
    } shutdown_guard;
    if (args.size() < 3) {
        print_usage(program);
        return 2;
    }
    if (args[2] == "build")
        return build_image(args, program);
    if (args[2] == "inspect")
        return inspect_image(args, program);
    if (args[2] == "verify")
        return verify_image(args, program);
    if (args[2] == "pack")
        return pack_image(args, program);
    print_usage(program);
    return 2;
}
