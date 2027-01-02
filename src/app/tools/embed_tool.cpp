#include "embed_tool.h"
#include "embed_pack.h"

#include "embed_image.h"
#include "lint_tool.h"
#include "modfile.h"
#include "package.h"
#include "path.h"
#include "platform.h"
#include "bytecode_ir_store.h"
#include "typecheck.h"
#include "vm.h"
#include "vm_internal.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <random>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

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

void print_usage(const std::string &program) {
    std::fprintf(
        stderr,
        "usage: %s embed build [--entry <name>] [--compress] "
        "[--typecheck=off|loose|warn|strict] [-I <dir>|--package-path <dir>]... "
        "[--encoding <name>] <entry.ski> -o <image.skie>\n"
        "       %s embed inspect [--json] <file.skie>\n"
        "       %s embed append <image.skie|image.skim> -o <output> [--runtime <prebuilt-runtime>]\n"
        "       %s embed pack <entry.ski|image.skie> -o <name> "
        "[--entry <name>] [--level=bytecode|native] "
        "[--profile=embed|app|full] [--target=host|<os>-<arch>] "
        "[--runtime <embed-runtime-payload>] [--layout=standalone|sdk] "
        "[--version <version>]\n"
        "       %s embed sdk <entry.ski|image.skie> -o <name> "
        "[--entry <name>] [--level=bytecode|native] "
        "[--profile=embed|app|full] [--target=host|<os>-<arch>] "
        "[--runtime <embed-runtime-payload>] [--version <version>]\n",
        program.c_str(), program.c_str(), program.c_str(), program.c_str(),
        program.c_str());
}

bool parse_typecheck(const std::string &flag, ski::typecheck::Mode &mode) {
    const std::string prefix = "--typecheck=";
    if (flag.rfind(prefix, 0) != 0)
        return false;
    return ski::typecheck::parse_mode(flag.c_str() + prefix.size(), mode);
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
                break;
        }
    }
    out += "\"";
    return out;
}

void report_error(const std::string &program,
                  const ski::bc::store::embed_error &error) {
    std::fprintf(stderr, "%s: %s: %s\n", program.c_str(),
                 ski::bc::store::embed_error_kind_name(error.kind),
                 error.message.c_str());
}

bool reject_native_modules(const std::string &entry, std::string &error) {
    std::error_code ec;
    const fs::path entry_dir = fs::absolute(fs::path(entry), ec).parent_path();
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
                                       spec_error))
            continue;
        if (!spec.present)
            continue;
        error = "module '" + req.path +
                "' declares a native module; .skie images are bytecode-only "
                "(use 'ski embed pack --level=native' later)";
        return false;
    }
    return true;
}

int embed_build(const std::vector<std::string> &args,
                const std::string &program) {
    std::string entry;
    std::string output;
    std::string entry_name;
    bool compress = false;
    ski::typecheck::Mode mode = ski::typecheck::mode();
    std::vector<std::string> forwarded;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--compress") {
            compress = true;
        } else if (arg == "--entry") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            entry_name = args[++i];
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
        } else if (arg == "-o" || arg == "--output") {
            if (i + 1 >= args.size()) {
                print_usage(program);
                return 2;
            }
            output = args[++i];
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
    if (fs::path(output).extension().empty())
        output += ski::bc::store::kEmbedImageExtension;

    ski::embed::build_image_result result;
    const int status =
        ski::embed::build_image_memory(entry, entry_name, compress, mode,
                                       forwarded, result);
    if (status != 0) {
        if (result.error.kind != ski::bc::store::embed_error_kind::None)
            report_error(program, result.error);
        return status == 2 ? 2 : 1;
    }

    ski::bc::store::embed_error error;
    if (!ski::bc::store::write_embed_image_file(output, result.bytes, error)) {
        report_error(program, error);
        return 1;
    }
    std::printf("packed %zu module(s) into %s (%zu bytes%s)\n",
                result.image.modules.size(), output.c_str(),
                result.bytes.size(), compress ? ", compressed" : "");
    return 0;
}

int embed_inspect(const std::vector<std::string> &args,
                  const std::string &program) {
    std::string path;
    bool json = false;
    for (std::size_t i = 3; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--json") {
            json = true;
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
    ski::bc::store::embed_image image;
    ski::bc::store::embed_error error;
    const ski::bc::store::embed_runtime_profile expected =
        ski::bc::store::current_embed_runtime_profile();
    if (!ski::bc::store::read_embed_image_file(path, expected, image, error)) {
        report_error(program, error);
        return 1;
    }
    if (json) {
        std::printf("{\n");
        std::printf("  \"image\": %s,\n", json_escape(path).c_str());
        std::printf("  \"format_version\": %u,\n",
                    (unsigned)image.format_version);
        std::printf("  \"profile\": %s,\n",
                    json_escape(ski::bc::store::embed_profile_name(
                                    image.profile))
                        .c_str());
        std::printf("  \"compressed\": %s,\n",
                    image.compressed ? "true" : "false");
        std::printf("  \"runtime_abi_hash\": %u,\n",
                    (unsigned)image.runtime_abi_hash);
        std::printf("  \"bytecode_ir_codec_version\": %u,\n",
                    (unsigned)image.bytecode_ir_codec_version);
        std::printf("  \"std_fingerprint\": %u,\n",
                    (unsigned)image.std_fingerprint);
        std::printf("  \"typecheck_mode\": %u,\n",
                    (unsigned)image.typecheck_mode);
        std::printf("  \"build_id\": %llu,\n",
                    (unsigned long long)image.build_id);
        std::printf("  \"source_name\": %s,\n",
                    json_escape(image.source_name).c_str());
        std::printf("  \"entry_name\": %s,\n",
                    json_escape(image.entry_name).c_str());
        std::printf("  \"line_count\": %u,\n",
                    (unsigned)image.line_count);
        std::printf("  \"entry_ir_count\": %zu,\n",
                    image.entry_irs.size());
        std::printf("  \"module_count\": %zu,\n", image.modules.size());
        std::printf("  \"modules\": [");
        for (std::size_t i = 0; i < image.modules.size(); ++i) {
            const ski::bc::store::embed_image_module &module =
                image.modules[i];
            std::printf(
                "%s\n    {\"path\": %s, \"version\": %s, \"key\": %s, "
                "\"source_name\": %s, \"size\": %zu}",
                i == 0 ? "" : ",",
                json_escape(module.path).c_str(),
                json_escape(module.version).c_str(),
                json_escape(module.key).c_str(),
                json_escape(module.source_name).c_str(),
                module.payload.size());
        }
        std::printf("%s]\n}\n", image.modules.empty() ? "" : "\n  ");
        return 0;
    }
    std::printf("image: %s\n", path.c_str());
    std::printf("format: %u\n", (unsigned)image.format_version);
    std::printf("profile: %s\n",
                ski::bc::store::embed_profile_name(image.profile));
    std::printf("compressed: %s\n", image.compressed ? "yes" : "no");
    std::printf("runtime abi: %u\n", (unsigned)image.runtime_abi_hash);
    std::printf("ir codec: %u\n", (unsigned)image.bytecode_ir_codec_version);
    std::printf("std fingerprint: %u\n", (unsigned)image.std_fingerprint);
    std::printf("build id: %llu\n", (unsigned long long)image.build_id);
    std::printf("source: %s\n", image.source_name.c_str());
    std::printf("entry name: %s\n", image.entry_name.c_str());
    std::printf("entry irs: %zu\n", image.entry_irs.size());
    std::printf("entry lines: %u\n", (unsigned)image.line_count);
    std::printf("modules: %zu\n", image.modules.size());
    for (const ski::bc::store::embed_image_module &module : image.modules) {
        std::printf("  %s@%s %s %zu bytes\n", module.path.c_str(),
                    module.version.c_str(), module.key.c_str(),
                    module.payload.size());
    }
    return 0;
}

} // namespace

namespace ski {
namespace embed {

int build_image_memory(const std::string &entry, const std::string &entry_name,
                       bool compress, ski::typecheck::Mode mode,
                       const std::vector<std::string> &forwarded,
                       build_image_result &out) {
    out = build_image_result{};
    struct vm_enable_guard {
        bool previous;
        vm_enable_guard() : previous(ski_vm_enabled()) {
            ski_vm_set_enabled(true);
        }
        ~vm_enable_guard() { ski_vm_set_enabled(previous); }
    } vm_guard;

    std::string native_error;
    if (!reject_native_modules(entry, native_error)) {
        out.status = 1;
        out.error.kind =
            ski::bc::store::embed_error_kind::NativeUnsupported;
        out.error.message = native_error;
        return 1;
    }

    const fs::path cache =
        fs::temp_directory_path() / ("ski-embed-" + unique_suffix());
    std::error_code ec;
    struct cache_cleanup {
        fs::path path;
        ~cache_cleanup() {
            std::error_code cleanup_ec;
            fs::remove_all(path, cleanup_ec);
        }
    } cleanup{cache};
    const std::string original_module_cache = ski::modfile::cache_dir();

    /* Stage project module sources like `image build`, so imports resolve
     * while keeping generated artifacts out of the user module cache. */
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
                    const fs::path native_relative = fs::relative(
                        fs::absolute(native_source), fs::absolute(base),
                        rel_ec);
                    if (!rel_ec && !native_relative.empty() &&
                        ski::path_to_utf8_generic(native_relative)
                                .rfind("..", 0) != 0) {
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

    struct env_guard {
        std::vector<std::pair<std::string, std::pair<bool, std::string>>>
            saved;
        explicit env_guard(std::initializer_list<const char *> names) {
            for (const char *name : names) {
                std::string value;
                const bool had = platform_get_env(name, value);
                saved.push_back({name, {had, value}});
            }
        }
        ~env_guard() {
            for (const auto &item : saved) {
                if (item.second.first)
                    platform_set_env(item.first.c_str(),
                                     item.second.second.c_str());
                else
                    platform_unset_env(item.first.c_str());
            }
        }
    } guard{"SKIMODCACHE", "SKI_BC_CACHE", "SKI_BC_CACHE_STD",
            "SKI_IMAGE_BUILD", "SKI_IMAGE_PRELOAD_STD", "SKI_KEEP_AST"};
    platform_set_env("SKIMODCACHE", cache.string().c_str());
    platform_set_env("SKI_BC_CACHE", "readwrite");
    platform_set_env("SKI_BC_CACHE_STD", "1");
    platform_set_env("SKI_IMAGE_BUILD", "1");
    platform_set_env("SKI_IMAGE_PRELOAD_STD", "0");
    platform_set_env("SKI_KEEP_AST", "1");

    ski::bc::store::embed_image image;
    ski::bc::store::apply_embed_runtime_profile(image);
    image.typecheck_mode = (std::uint32_t)mode;
    image.source_name = entry;
    image.entry_name = entry_name;

    /* Capture compiled module Protos in memory.  Source-only manifest entries
     * are deliberately not collected: .skie carries bytecode modules only. */
    std::deque<std::string> payload_owners;
    std::unordered_set<std::string> collected;
    ski::bc::store::set_artifact_sink(
        [&](const std::string &module_path, const std::string &version,
            const std::string &source_name,
            const ski::bc::store::artifact_header &header,
            std::string irs) {
            if (!collected.insert(module_path).second)
                return;
            ski::bc::store::embed_image_module module;
            module.path = module_path;
            module.version = version;
            module.key = ski::bc::store::artifact_key(header);
            module.source_name = source_name;
            payload_owners.push_back(std::move(irs));
            module.payload = payload_owners.back();
            image.modules.push_back(std::move(module));
        });
    struct sink_guard {
        ~sink_guard() { ski::bc::store::set_artifact_sink({}); }
    } sink_guard;

    std::vector<std::string> lint_args;
    lint_args.push_back("ski");
    lint_args.push_back("lint");
    lint_args.push_back("--frontend=cpp");
    for (const std::string &flag : forwarded)
        lint_args.push_back(flag);
    lint_args.push_back(entry);
    std::vector<std::string> entry_irs;
    ski_vm_begin_statement_record(entry_irs);
    const int status = run_lint_tool(lint_args, "ski");
    ski_vm_end_statement_record();
    if (status != 0) {
        out.status = status;
        return status;
    }
    image.entry_irs = std::move(entry_irs);

    std::string entry_source;
    std::string read_error;
    if (!platform_read_file(entry, entry_source, read_error)) {
        out.status = 1;
        out.error.kind = ski::bc::store::embed_error_kind::Output;
        out.error.message = read_error;
        return 1;
    }
    image.line_count = count_lines(entry_source);

    std::string bytes;
    ski::bc::store::embed_error error;
    if (!ski::bc::store::encode_embed_image(image, compress, bytes, error)) {
        out.status = 1;
        out.error = error;
        return 1;
    }
    /* Module payloads in the capture image are views into the local
     * payload_owners deque.  Re-decode the encoded bytes so the returned
     * image owns its payload storage and stays valid for native compilation. */
    ski::bc::store::embed_image owned;
    if (!ski::bc::store::decode_embed_image(
            std::string_view(bytes.data(), bytes.size()),
            ski::bc::store::current_embed_runtime_profile(), owned, error,
            false)) {
        out.status = 1;
        out.error = error;
        return 1;
    }
    out.status = 0;
    out.image = std::move(owned);
    out.bytes = std::move(bytes);
    return 0;
}

} // namespace embed
} // namespace ski

int run_embed_tool(const std::vector<std::string> &args,
                   const std::string &program) {
    struct vm_shutdown_guard {
        ~vm_shutdown_guard() { ski_vm_shutdown(); }
    } shutdown_guard;
    if (args.size() < 3) {
        print_usage(program);
        return 2;
    }
    if (args[2] == "build")
        return embed_build(args, program);
    if (args[2] == "inspect")
        return embed_inspect(args, program);
    if (args[2] == "pack")
        return run_embed_pack(args, program);
    if (args[2] == "append")
        return run_embed_append(args, program);
    if (args[2] == "sdk") {
        std::vector<std::string> pack_args;
        pack_args.reserve(args.size() + 1);
        pack_args.push_back(args[0]);
        pack_args.push_back(args[1]);
        pack_args.push_back("pack");
        for (std::size_t i = 3; i < args.size(); ++i)
            pack_args.push_back(args[i]);
        pack_args.push_back("--layout=sdk");
        return run_embed_pack(pack_args, program);
    }
    print_usage(program);
    return 2;
}
